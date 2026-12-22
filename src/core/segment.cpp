#include "core/segment.hpp"
#include "recovery/fault_injection.hpp"
#include "storage/crc32c.hpp"
#include "storage/filesystem.hpp"

#include <atomic>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace chroniclepulse::detail {

namespace {

std::atomic<uint64_t> g_cand_nonce{1};

}  // namespace

Result<std::shared_ptr<Segment>> Segment::create_new(
    const std::filesystem::path& segments_dir,
    const QueueId& queue_id,
    SegmentId segment_id,
    Sequence base_sequence,
    uint64_t segment_capacity,
    SyncMode sync_mode,
    bool prefault_pages,
    const std::filesystem::path* preheated_candidate) {
    std::filesystem::path cand_path;
    UniqueFd fd;

    if (preheated_candidate != nullptr && !preheated_candidate->empty()) {
        cand_path = *preheated_candidate;
        auto open_res = open_cloexec(cand_path, O_RDWR);
        if (!open_res) {
            return open_res.status();
        }
        auto sz_res = file_size_fd(open_res.value().get());
        if (!sz_res || sz_res.value() != segment_capacity) {
            return Status::Error(ErrorCode::CorruptedData, "preheated candidate size mismatch");
        }
        fd = std::move(open_res.value());
    } else {
        uint64_t nonce = g_cand_nonce.fetch_add(1, std::memory_order_relaxed);
        cand_path = segments_dir / ("cand_" + std::to_string(cached_pid()) + "_" +
                                    std::to_string(nonce) + ".tmp");
        auto open_res = open_cloexec(cand_path, O_CREAT | O_EXCL | O_RDWR, 0644);
        if (!open_res) {
            return open_res.status();
        }
        fd = std::move(open_res.value());
        auto alloc = fallocate_full(fd.get(), segment_capacity);
        if (!alloc.ok()) {
            fd.reset();
            ::unlink(cand_path.c_str());
            return alloc;
        }
    }

    CP_FAULT_POINT(RollAfterCandidateCreated);

    auto map_res = FileMapping::map_fd(std::move(fd), segment_capacity, true);
    if (!map_res) {
        ::unlink(cand_path.c_str());
        return map_res.status();
    }
    FileMapping mapping = std::move(map_res.value());

    // Format SegmentHeader
    SegmentHeader hdr{};
    std::memcpy(hdr.magic, kSegmentMagic, sizeof(kSegmentMagic));
    hdr.format_version = kFormatVersion;
    hdr.header_size = sizeof(SegmentHeader);
    std::memcpy(hdr.queue_id, queue_id.bytes.data(), 16);
    hdr.segment_id = segment_id;
    hdr.base_sequence = base_sequence;
    hdr.segment_capacity = segment_capacity;
    hdr.flags = 0;
    hdr.header_crc32c = compute_segment_header_crc(hdr);

    std::memcpy(mapping.mutable_data(), &hdr, sizeof(hdr));
    // Guarantee first record slot is cleanly Empty (0).
    std::memset(mapping.mutable_data() + kSegmentHeaderSize, 0, sizeof(RecordHeader));

    if (prefault_pages && (preheated_candidate == nullptr || preheated_candidate->empty())) {
        mapping.prefault_zero_pages(kSegmentHeaderSize);
    }

    if (sync_mode == SyncMode::FsyncSegment || sync_mode == SyncMode::FsyncEveryRecord) {
        auto s = mapping.sync_all();
        if (!s.ok()) {
            mapping.reset();
            ::unlink(cand_path.c_str());
            return s;
        }
    }

    auto final_path = segments_dir / segment_filename(segment_id);
    if (::rename(cand_path.c_str(), final_path.c_str()) != 0) {
        int err = errno;
        mapping.reset();
        ::unlink(cand_path.c_str());
        return Status::Error(errno_to_error_code(err),
                             "failed to rename candidate segment to " + final_path.string(), err);
    }

    if (sync_mode == SyncMode::FsyncSegment || sync_mode == SyncMode::FsyncEveryRecord) {
        auto ds = fsync_dir(segments_dir);
        if (!ds.ok()) {
            return ds;
        }
    }

    return std::shared_ptr<Segment>(new Segment(std::move(final_path), hdr, std::move(mapping)));
}

Result<std::shared_ptr<Segment>> Segment::adopt_preheated(
    const std::filesystem::path& segments_dir,
    const std::filesystem::path& cand_path,
    FileMapping pre_mapped,
    const QueueId& queue_id,
    SegmentId segment_id,
    Sequence base_sequence,
    uint64_t segment_capacity,
    SyncMode sync_mode) {
    if (!pre_mapped.valid() || !pre_mapped.writable() || pre_mapped.size() != segment_capacity) {
        ::unlink(cand_path.c_str());
        return Status::Error(ErrorCode::CorruptedData, "invalid preheated mapping");
    }

    CP_FAULT_POINT(RollAfterCandidateCreated);

    SegmentHeader hdr{};
    std::memcpy(hdr.magic, kSegmentMagic, sizeof(kSegmentMagic));
    hdr.format_version = kFormatVersion;
    hdr.header_size = sizeof(SegmentHeader);
    std::memcpy(hdr.queue_id, queue_id.bytes.data(), 16);
    hdr.segment_id = segment_id;
    hdr.base_sequence = base_sequence;
    hdr.segment_capacity = segment_capacity;
    hdr.flags = 0;
    hdr.header_crc32c = compute_segment_header_crc(hdr);

    std::memcpy(pre_mapped.mutable_data(), &hdr, sizeof(hdr));
    std::memset(pre_mapped.mutable_data() + kSegmentHeaderSize, 0, sizeof(RecordHeader));

    if (sync_mode == SyncMode::FsyncSegment || sync_mode == SyncMode::FsyncEveryRecord) {
        auto s = pre_mapped.sync_all();
        if (!s.ok()) {
            pre_mapped.reset();
            ::unlink(cand_path.c_str());
            return s;
        }
    }

    auto final_path = segments_dir / segment_filename(segment_id);
    if (::rename(cand_path.c_str(), final_path.c_str()) != 0) {
        int err = errno;
        pre_mapped.reset();
        ::unlink(cand_path.c_str());
        return Status::Error(errno_to_error_code(err),
                             "failed to rename preheated segment to " + final_path.string(), err);
    }

    if (sync_mode == SyncMode::FsyncSegment || sync_mode == SyncMode::FsyncEveryRecord) {
        auto ds = fsync_dir(segments_dir);
        if (!ds.ok()) {
            return ds;
        }
    }

    return std::shared_ptr<Segment>(new Segment(std::move(final_path), hdr, std::move(pre_mapped)));
}

Result<std::shared_ptr<Segment>> Segment::open_existing(
    const std::filesystem::path& seg_path,
    const QueueId& expected_queue_id,
    SegmentId expected_segment_id,
    uint64_t expected_capacity,
    bool writable) {
    auto map_res = FileMapping::open_existing(seg_path, expected_capacity, writable);
    if (!map_res) {
        if (map_res.error_code() == ErrorCode::NotFound) {
            return Status::Error(ErrorCode::MissingSegment,
                                 "segment file missing: " + seg_path.string(),
                                 map_res.status().sys_errno);
        }
        return map_res.status();
    }
    FileMapping mapping = std::move(map_res.value());

    SegmentHeader hdr{};
    std::memcpy(&hdr, mapping.data(), sizeof(hdr));

    if (std::memcmp(hdr.magic, kSegmentMagic, sizeof(kSegmentMagic)) != 0) {
        return Status::Error(ErrorCode::CorruptedData,
                             "segment header magic mismatch: " + seg_path.string());
    }
    if (hdr.format_version != kFormatVersion) {
        return Status::Error(ErrorCode::UnsupportedFormatVersion,
                             "unsupported segment format_version=" +
                                 std::to_string(hdr.format_version));
    }
    if (hdr.header_size != sizeof(SegmentHeader)) {
        return Status::Error(ErrorCode::CorruptedData, "segment header_size mismatch");
    }
    if (hdr.header_crc32c != compute_segment_header_crc(hdr)) {
        return Status::Error(ErrorCode::CorruptedData,
                             "segment header CRC32C mismatch: " + seg_path.string());
    }
    if (std::memcmp(hdr.queue_id, expected_queue_id.bytes.data(), 16) != 0) {
        return Status::Error(ErrorCode::QueueIdMismatch,
                             "segment queue_id mismatch: " + seg_path.string());
    }
    if (hdr.segment_id != expected_segment_id) {
        return Status::Error(ErrorCode::CorruptedData,
                             "segment_id mismatch in " + seg_path.string());
    }
    if (hdr.segment_capacity != expected_capacity || mapping.size() < expected_capacity) {
        return Status::Error(ErrorCode::CorruptedData,
                             "segment capacity mismatch in " + seg_path.string());
    }

    return std::shared_ptr<Segment>(new Segment(seg_path, hdr, std::move(mapping)));
}

uint64_t Segment::load_state_acquire(uint64_t offset) const noexcept {
    auto* ptr = const_cast<uint64_t*>(&header_at(offset)->state_word);
    return std::atomic_ref<uint64_t>(*ptr).load(std::memory_order_acquire);
}

void Segment::store_state_release(uint64_t offset, uint64_t word) noexcept {
    std::atomic_ref<uint64_t>(mutable_header_at(offset)->state_word)
        .store(word, std::memory_order_release);
}

void Segment::store_state_relaxed(uint64_t offset, uint64_t word) noexcept {
    std::atomic_ref<uint64_t>(mutable_header_at(offset)->state_word)
        .store(word, std::memory_order_relaxed);
}

bool Segment::can_fit_record(uint64_t offset, uint64_t payload_len) const noexcept {
    if (offset < kSegmentHeaderSize || (offset % kRecordAlignment) != 0 ||
        offset > header_.segment_capacity) {
        return false;
    }
    uint64_t padded = 0;
    uint64_t total = 0;
    if (!record_total_size_checked(payload_len, padded, total)) {
        return false;
    }
    if (total > header_.segment_capacity - offset) {
        return false;
    }
    uint64_t after = offset + total;
    return (header_.segment_capacity - after) >= kSealReserveSize;
}

Result<uint64_t> Segment::write_and_commit(uint64_t offset,
                                           Sequence sequence,
                                           ByteSpan payload,
                                           ChecksumMode checksum_mode,
                                           uint32_t precomputed_crc,
                                           bool has_precomputed_crc) {
    uint64_t padded_len = 0;
    uint64_t total_size = 0;
    if (!record_total_size_checked(payload.size(), padded_len, total_size) ||
        !can_fit_record(offset, payload.size())) {
        return Status::Error(ErrorCode::NoSpace, "record does not fit in segment");
    }

    uint64_t next_offset = offset + total_size;
    RecordHeader* hdr = mutable_header_at(offset);

    const bool use_crc = (checksum_mode == ChecksumMode::Crc32c);
    const uint8_t flags = use_crc ? kRecordFlagHasCrc32c : 0U;
    const uint32_t payload_crc =
        use_crc ? (has_precomputed_crc ? precomputed_crc : crc32c(payload.data(), payload.size()))
                : 0U;
    const uint64_t committed_word =
        make_state_word(RecordState::Committed, flags, payload.size());
    const uint32_t header_crc = compute_record_header_crc(committed_word, sequence, payload_crc, 0);

#if CHRONICLEPULSE_ENABLE_FAULT_INJECTION
    // 1. Mark slot as Writing (invisible to readers; exercises X01-a fault pause hooks).
    store_state_relaxed(offset, make_state_word(RecordState::Writing, 0, 0));
    CP_FAULT_POINT(WriteStart);

    // 2. Write payload (split mid-way when fault injection is enabled for X01-a testing).
    uint8_t* dst = mapping_.mutable_data() + offset + kRecordHeaderSize;
    if (!payload.empty()) {
        size_t half = payload.size() / 2;
        if (half > 0) {
            std::memcpy(dst, payload.data(), half);
        }
        CP_FAULT_POINT(WriteHalfPayload);
        if (payload.size() > half) {
            std::memcpy(dst + half, payload.data() + half, payload.size() - half);
        }
        if (padded_len > payload.size()) {
            std::memset(dst + payload.size(), 0, static_cast<size_t>(padded_len - payload.size()));
        }
    }

    // 3. Populate non-state header fields.
    hdr->sequence = sequence;
    hdr->payload_crc32c = payload_crc;
    hdr->aux = 0;
    hdr->header_crc32c = header_crc;

    // 4. ANTI-GHOST SENTINEL (X01-b): clear next slot's 8-byte state_word to Empty BEFORE releasing
    //    current slot as Committed. Guaranteed safe because can_fit_record reserved kSealReserveSize.
    store_state_relaxed(next_offset, make_state_word(RecordState::Empty, 0, 0));

    CP_FAULT_POINT(WriteBeforeCommit);

    // 5. UNIQUE ATOMIC COMMIT POINT: release-store Committed state_word.
    store_state_release(offset, committed_word);
#else
    // Production single-RFO commit burst:
    // Keep `[offset, offset + 32)` untouched (state_word == Empty, MESI Shared across spinning
    // readers) while writing payload bytes and next_offset anti-ghost sentinel, then write all
    // 32 bytes of RecordHeader + release state_word in one contiguous 5-store burst (1 RFO instead of 3).
    uint8_t* dst = mapping_.mutable_data() + offset + kRecordHeaderSize;
    if (!payload.empty()) [[likely]] {
        if (padded_len > payload.size()) {
            const uint64_t zero64 = 0ULL;
            std::memcpy(dst + padded_len - sizeof(uint64_t), &zero64, sizeof(uint64_t));
        }
        std::memcpy(dst, payload.data(), payload.size());
    }

    // Clear next slot's 8-byte state_word to Empty BEFORE touching/releasing current RecordHeader (X01-b).
    store_state_relaxed(next_offset, make_state_word(RecordState::Empty, 0, 0));

    hdr->sequence = sequence;
    hdr->payload_crc32c = payload_crc;
    hdr->header_crc32c = header_crc;
    hdr->aux = 0;
    store_state_release(offset, committed_word);
#endif

    return next_offset;
}

MutableByteSpan Segment::begin_in_place_write(uint64_t offset, size_t payload_len) noexcept {
    store_state_relaxed(offset, make_state_word(RecordState::Writing, 0, 0));
    auto* dst = reinterpret_cast<std::byte*>(mapping_.mutable_data() + offset + kRecordHeaderSize);
    return MutableByteSpan(dst, payload_len);
}

Result<uint64_t> Segment::finish_in_place_commit(uint64_t offset,
                                                 Sequence sequence,
                                                 size_t payload_len,
                                                 ChecksumMode checksum_mode) {
    uint64_t padded_len = 0;
    uint64_t total_size = 0;
    if (!record_total_size_checked(payload_len, padded_len, total_size) ||
        !can_fit_record(offset, payload_len)) {
        return Status::Error(ErrorCode::NoSpace, "in-place record does not fit in segment");
    }

    uint64_t next_offset = offset + total_size;
    uint8_t* dst = mapping_.mutable_data() + offset + kRecordHeaderSize;
    if (padded_len > payload_len) {
        std::memset(dst + payload_len, 0, static_cast<size_t>(padded_len - payload_len));
    }

    const bool use_crc = (checksum_mode == ChecksumMode::Crc32c);
    const uint8_t flags = use_crc ? kRecordFlagHasCrc32c : 0U;
    const uint32_t payload_crc = use_crc ? crc32c(dst, payload_len) : 0U;
    const uint64_t committed_word = make_state_word(RecordState::Committed, flags, payload_len);

    RecordHeader* hdr = mutable_header_at(offset);
    hdr->sequence = sequence;
    hdr->payload_crc32c = payload_crc;
    hdr->aux = 0;
    hdr->header_crc32c = compute_record_header_crc(committed_word, sequence, payload_crc, 0);

    // Clear next slot sentinel before release commit (X01-b)
    store_state_relaxed(next_offset, make_state_word(RecordState::Empty, 0, 0));

    CP_FAULT_POINT(WriteBeforeCommit);

    store_state_release(offset, committed_word);
    return next_offset;
}

void Segment::abort_write(uint64_t offset) noexcept {
    store_state_relaxed(offset, make_state_word(RecordState::Empty, 0, 0));
}

Status Segment::write_seal(uint64_t offset,
                           SegmentId next_segment_id,
                           Sequence next_base_seq) {
    if (offset < kSegmentHeaderSize || (offset % kRecordAlignment) != 0 ||
        offset + kSealReserveSize > header_.segment_capacity) {
        return Status::Error(ErrorCode::CorruptedData, "invalid offset for segment seal");
    }
    const uint64_t sealed_word = make_state_word(RecordState::Sealed, 0, 0);
    RecordHeader* hdr = mutable_header_at(offset);
    hdr->sequence = next_base_seq;
    hdr->payload_crc32c = 0;
    hdr->aux = next_segment_id;
    hdr->header_crc32c = compute_record_header_crc(sealed_word, next_base_seq, 0, next_segment_id);

    // Atomic release publish of Seal/EOF marker
    store_state_release(offset, sealed_word);
    return Status::Ok();
}

ReadRecordResult Segment::inspect_slot(uint64_t offset,
                                       std::optional<Sequence> expected_seq,
                                       uint64_t max_message_size,
                                       bool verify_payload_crc) const noexcept {
    ReadRecordResult res;
    if (offset < kSegmentHeaderSize || (offset % kRecordAlignment) != 0 ||
        offset + sizeof(RecordHeader) > header_.segment_capacity) [[unlikely]] {
        res.kind = ReadRecordResult::Kind::Corrupted;
        res.error_code = ErrorCode::CorruptedData;
        res.error_msg = "slot offset out of segment bounds";
        return res;
    }

    // Acquire load on state_word synchronizes-with writer's release store.
    const uint64_t word = load_state_acquire(offset);
    const uint8_t state_raw = decode_state_raw(word);
    if (!is_valid_state_raw(state_raw)) [[unlikely]] {
        res.kind = ReadRecordResult::Kind::Corrupted;
        res.error_code = ErrorCode::CorruptedData;
        res.error_msg = "illegal record state nibble";
        return res;
    }

    const RecordState state = static_cast<RecordState>(state_raw);
    if (state == RecordState::Empty || state == RecordState::Writing) {
        res.kind = ReadRecordResult::Kind::NoData;
        return res;
    }

    const RecordHeader* hdr = header_at(offset);
    if (state == RecordState::Sealed) [[unlikely]] {
        if (decode_flags(word) != 0 || decode_payload_length(word) != 0) {
            res.kind = ReadRecordResult::Kind::Corrupted;
            res.error_code = ErrorCode::CorruptedData;
            res.error_msg = "corrupted sealed state word";
            return res;
        }
        const uint64_t next_seg = hdr->aux;
        const uint64_t next_seq = hdr->sequence;
        const uint32_t expected_hcrc = compute_record_header_crc(word, next_seq, hdr->payload_crc32c, next_seg);
        if (hdr->payload_crc32c != 0 || hdr->header_crc32c != expected_hcrc ||
            next_seg != header_.segment_id + 1) {
            res.kind = ReadRecordResult::Kind::Corrupted;
            res.error_code = ErrorCode::CorruptedData;
            res.error_msg = "corrupted sealed header";
            return res;
        }
        if (expected_seq.has_value() && next_seq != *expected_seq) {
            res.kind = ReadRecordResult::Kind::Corrupted;
            res.error_code = ErrorCode::CorruptedData;
            res.error_msg = "sealed next_base_sequence mismatch";
            return res;
        }
        res.kind = ReadRecordResult::Kind::Sealed;
        res.sealed.next_segment_id = next_seg;
        res.sealed.next_base_sequence = next_seq;
        return res;
    }

    // Committed record validation: strict bounds & overflow checks BEFORE accessing payload!
    const uint8_t flags = decode_flags(word);
    if ((flags & ~kRecordFlagHasCrc32c) != 0U) [[unlikely]] {
        res.kind = ReadRecordResult::Kind::Corrupted;
        res.error_code = ErrorCode::CorruptedData;
        res.error_msg = "unknown record flags";
        return res;
    }
    const uint64_t payload_len = decode_payload_length(word);
    if (payload_len > max_message_size) [[unlikely]] {
        res.kind = ReadRecordResult::Kind::Corrupted;
        res.error_code = ErrorCode::CorruptedData;
        res.error_msg = "record payload_len exceeds max_message_size";
        return res;
    }

    uint64_t padded_len = 0;
    uint64_t total_size = 0;
    if (!record_total_size_checked(payload_len, padded_len, total_size) ||
        total_size > header_.segment_capacity - offset ||
        (header_.segment_capacity - (offset + total_size)) < kSealReserveSize) [[unlikely]] {
        res.kind = ReadRecordResult::Kind::Corrupted;
        res.error_code = ErrorCode::CorruptedData;
        res.error_msg = "record length overflows segment bounds";
        return res;
    }

    const uint64_t seq = hdr->sequence;
    const uint32_t payload_crc = hdr->payload_crc32c;
    const uint64_t aux = hdr->aux;
    const uint32_t expected_hcrc = compute_record_header_crc(word, seq, payload_crc, aux);
    if (aux != 0 || hdr->header_crc32c != expected_hcrc) [[unlikely]] {
        res.kind = ReadRecordResult::Kind::Corrupted;
        res.error_code = ErrorCode::CorruptedData;
        res.error_msg = "record header CRC32C mismatch";
        return res;
    }

    if (expected_seq.has_value() && seq != *expected_seq) [[unlikely]] {
        res.kind = ReadRecordResult::Kind::Corrupted;
        res.error_code = ErrorCode::CorruptedData;
        res.error_msg = "record sequence mismatch";
        return res;
    }

    const auto* payload_ptr =
        reinterpret_cast<const std::byte*>(mapping_.data() + offset + kRecordHeaderSize);
    if (verify_payload_crc && (flags & kRecordFlagHasCrc32c) != 0U) {
        const uint32_t actual_crc = crc32c(payload_ptr, static_cast<size_t>(payload_len));
        if (actual_crc != payload_crc) [[unlikely]] {
            res.kind = ReadRecordResult::Kind::Corrupted;
            res.error_code = ErrorCode::CorruptedData;
            res.error_msg = "record payload CRC32C mismatch";
            return res;
        }
    }

    res.kind = ReadRecordResult::Kind::Committed;
    res.sequence = seq;
    res.payload = ByteSpan(payload_ptr, static_cast<size_t>(payload_len));
    res.next_offset = offset + total_size;
    return res;
}

ReadRecordResult Segment::verify_committed_at(uint64_t offset,
                                              Sequence expected_seq,
                                              uint64_t max_message_size,
                                              bool verify_payload_crc) const noexcept {
    auto res = inspect_slot(offset, expected_seq, max_message_size, verify_payload_crc);
    if (res.kind != ReadRecordResult::Kind::Committed) {
        res.kind = ReadRecordResult::Kind::Corrupted;
        if (res.error_code == ErrorCode::Ok) {
            res.error_code = ErrorCode::CorruptedData;
            res.error_msg = "expected committed record at verified offset";
        }
    }
    return res;
}

}  // namespace chroniclepulse::detail
