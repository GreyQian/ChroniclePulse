#include "index/sparse_index.hpp"
#include "storage/filesystem.hpp"

#include <atomic>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace chroniclepulse::detail {

namespace {
std::atomic<uint64_t> g_idx_nonce{1};
}

uint64_t SparseIndex::max_entries_for_segment(uint64_t segment_capacity,
                                              uint32_t index_spacing) noexcept {
    if (segment_capacity <= kSegmentHeaderSize + kSealReserveSize || index_spacing == 0) {
        return 1;
    }
    const uint64_t usable = segment_capacity - kSegmentHeaderSize - kSealReserveSize;
    const uint64_t max_records = usable / kRecordHeaderSize;
    return (max_records / index_spacing) + 1;
}

uint64_t SparseIndex::file_size_for_segment(uint64_t segment_capacity,
                                            uint32_t index_spacing) noexcept {
    const uint64_t entries = max_entries_for_segment(segment_capacity, index_spacing);
    return sizeof(SparseIndexHeader) + entries * sizeof(SparseIndexEntry);
}

Result<std::shared_ptr<SparseIndex>> SparseIndex::create_new(
    const std::filesystem::path& indexes_dir,
    const QueueId& queue_id,
    SegmentId segment_id,
    Sequence base_sequence,
    uint64_t segment_capacity,
    uint32_t index_spacing) {
    const uint64_t max_entries = max_entries_for_segment(segment_capacity, index_spacing);
    const uint64_t file_size = file_size_for_segment(segment_capacity, index_spacing);

    const uint64_t nonce = g_idx_nonce.fetch_add(1, std::memory_order_relaxed);
    auto tmp_path = indexes_dir / ("idx_" + std::to_string(cached_pid()) + "_" +
                                   std::to_string(nonce) + ".tmp");
    auto final_path = indexes_dir / index_filename(segment_id);

    auto fd_res = open_cloexec(tmp_path, O_CREAT | O_EXCL | O_RDWR, 0644);
    if (!fd_res) {
        return fd_res.status();
    }
    auto alloc = fallocate_full(fd_res.value().get(), file_size);
    if (!alloc.ok()) {
        fd_res.value().reset();
        ::unlink(tmp_path.c_str());
        return alloc;
    }

    auto map_res = FileMapping::map_fd(std::move(fd_res.value()), file_size, true);
    if (!map_res) {
        ::unlink(tmp_path.c_str());
        return map_res.status();
    }
    FileMapping mapping = std::move(map_res.value());

    SparseIndexHeader hdr{};
    std::memcpy(hdr.magic, kIndexMagic, sizeof(kIndexMagic));
    hdr.format_version = kFormatVersion;
    hdr.index_spacing = index_spacing;
    std::memcpy(hdr.queue_id, queue_id.bytes.data(), 16);
    hdr.segment_id = segment_id;
    hdr.base_sequence = base_sequence;
    hdr.header_crc32c = compute_index_header_crc(hdr);

    std::memcpy(mapping.mutable_data(), &hdr, sizeof(hdr));
    // Note: freshly fallocated O_EXCL files are guaranteed zero-filled on Linux ext4/xfs/btrfs/tmpfs;
    // avoid memset across the entire index file to eliminate unnecessary minor page faults during roll.

    if (::rename(tmp_path.c_str(), final_path.c_str()) != 0) {
        int err = errno;
        mapping.reset();
        ::unlink(tmp_path.c_str());
        return Status::Error(errno_to_error_code(err), "rename sparse index failed", err);
    }

    return std::shared_ptr<SparseIndex>(new SparseIndex(hdr, std::move(mapping), max_entries));
}

Result<std::shared_ptr<SparseIndex>> SparseIndex::adopt_preheated(
    const std::filesystem::path& indexes_dir,
    const std::filesystem::path& cand_path,
    FileMapping pre_mapped,
    const QueueId& queue_id,
    SegmentId segment_id,
    Sequence base_sequence,
    uint64_t segment_capacity,
    uint32_t index_spacing) {
    const uint64_t max_entries = max_entries_for_segment(segment_capacity, index_spacing);
    const uint64_t file_size = file_size_for_segment(segment_capacity, index_spacing);
    if (!pre_mapped.valid() || !pre_mapped.writable() || pre_mapped.size() != file_size) {
        ::unlink(cand_path.c_str());
        return Status::Error(ErrorCode::CorruptedIndex, "invalid preheated index mapping");
    }

    SparseIndexHeader hdr{};
    std::memcpy(hdr.magic, kIndexMagic, sizeof(kIndexMagic));
    hdr.format_version = kFormatVersion;
    hdr.index_spacing = index_spacing;
    std::memcpy(hdr.queue_id, queue_id.bytes.data(), 16);
    hdr.segment_id = segment_id;
    hdr.base_sequence = base_sequence;
    hdr.header_crc32c = compute_index_header_crc(hdr);

    std::memcpy(pre_mapped.mutable_data(), &hdr, sizeof(hdr));

    auto final_path = indexes_dir / index_filename(segment_id);
    if (::rename(cand_path.c_str(), final_path.c_str()) != 0) {
        int err = errno;
        pre_mapped.reset();
        ::unlink(cand_path.c_str());
        return Status::Error(errno_to_error_code(err), "rename preheated sparse index failed", err);
    }

    return std::shared_ptr<SparseIndex>(new SparseIndex(hdr, std::move(pre_mapped), max_entries));
}

Result<std::shared_ptr<SparseIndex>> SparseIndex::open_existing(
    const std::filesystem::path& idx_path,
    const QueueId& expected_queue_id,
    SegmentId expected_segment_id,
    Sequence expected_base_sequence,
    uint64_t segment_capacity,
    uint32_t expected_index_spacing,
    bool writable) {
    const uint64_t max_entries = max_entries_for_segment(segment_capacity, expected_index_spacing);
    const uint64_t expected_size = file_size_for_segment(segment_capacity, expected_index_spacing);

    auto map_res = FileMapping::open_existing(idx_path, expected_size, writable);
    if (!map_res) {
        if (map_res.error_code() == ErrorCode::NotFound) {
            return Status::Error(ErrorCode::NotFound, "sparse index missing: " + idx_path.string());
        }
        return Status::Error(ErrorCode::CorruptedIndex,
                             "sparse index open failed: " + map_res.status().to_string());
    }
    FileMapping mapping = std::move(map_res.value());

    SparseIndexHeader hdr{};
    std::memcpy(&hdr, mapping.data(), sizeof(hdr));

    if (std::memcmp(hdr.magic, kIndexMagic, sizeof(kIndexMagic)) != 0 ||
        hdr.format_version != kFormatVersion ||
        hdr.header_crc32c != compute_index_header_crc(hdr) ||
        hdr.index_spacing != expected_index_spacing ||
        std::memcmp(hdr.queue_id, expected_queue_id.bytes.data(), 16) != 0 ||
        hdr.segment_id != expected_segment_id ||
        hdr.base_sequence != expected_base_sequence) {
        return Status::Error(ErrorCode::CorruptedIndex,
                             "sparse index header validation failed: " + idx_path.string());
    }

    return std::shared_ptr<SparseIndex>(new SparseIndex(hdr, std::move(mapping), max_entries));
}

Result<std::shared_ptr<SparseIndex>> SparseIndex::rebuild_from_segment(
    const std::filesystem::path& indexes_dir,
    const QueueId& queue_id,
    const Segment& segment,
    uint32_t index_spacing,
    uint64_t max_message_size,
    bool verify_payload_crc) {
    const uint64_t max_entries = max_entries_for_segment(segment.capacity(), index_spacing);
    const uint64_t file_size = file_size_for_segment(segment.capacity(), index_spacing);

    const uint64_t nonce = g_idx_nonce.fetch_add(1, std::memory_order_relaxed);
    auto tmp_path = indexes_dir / ("idx_rebuild_" + std::to_string(cached_pid()) + "_" +
                                   std::to_string(nonce) + ".tmp");
    auto final_path = indexes_dir / index_filename(segment.segment_id());

    auto fd_res = open_cloexec(tmp_path, O_CREAT | O_EXCL | O_RDWR, 0644);
    if (!fd_res) {
        return fd_res.status();
    }
    auto alloc = fallocate_full(fd_res.value().get(), file_size);
    if (!alloc.ok()) {
        fd_res.value().reset();
        ::unlink(tmp_path.c_str());
        return alloc;
    }

    auto map_res = FileMapping::map_fd(std::move(fd_res.value()), file_size, true);
    if (!map_res) {
        ::unlink(tmp_path.c_str());
        return map_res.status();
    }
    FileMapping mapping = std::move(map_res.value());

    SparseIndexHeader hdr{};
    std::memcpy(hdr.magic, kIndexMagic, sizeof(kIndexMagic));
    hdr.format_version = kFormatVersion;
    hdr.index_spacing = index_spacing;
    std::memcpy(hdr.queue_id, queue_id.bytes.data(), 16);
    hdr.segment_id = segment.segment_id();
    hdr.base_sequence = segment.base_sequence();
    hdr.header_crc32c = compute_index_header_crc(hdr);

    std::memcpy(mapping.mutable_data(), &hdr, sizeof(hdr));
    // Note: freshly fallocated O_EXCL files are guaranteed zero-filled on Linux ext4/xfs/btrfs/tmpfs;
    // avoid memset across the entire index file to eliminate unnecessary minor page faults during roll.

    auto* entries_ptr =
        reinterpret_cast<SparseIndexEntry*>(mapping.mutable_data() + sizeof(SparseIndexHeader));

    uint64_t offset = kSegmentHeaderSize;
    Sequence expected_seq = segment.base_sequence();
    while (true) {
        auto slot = segment.inspect_slot(offset, expected_seq, max_message_size, verify_payload_crc);
        if (slot.kind == ReadRecordResult::Kind::Committed) {
            const uint64_t rel = slot.sequence - segment.base_sequence();
            if ((rel % index_spacing) == 0) {
                const uint64_t idx = rel / index_spacing;
                if (idx < max_entries) {
                    entries_ptr[idx].expected_seq = slot.sequence;
                    entries_ptr[idx].offset = offset;
                }
            }
            offset = slot.next_offset;
            expected_seq = slot.sequence + 1;
            continue;
        }
        if (slot.kind == ReadRecordResult::Kind::Sealed ||
            slot.kind == ReadRecordResult::Kind::NoData) {
            break;
        }
        // Corrupted data segment encountered while rebuilding index
        mapping.reset();
        ::unlink(tmp_path.c_str());
        return slot.to_error_status();
    }

    auto sync = mapping.sync_all();
    if (!sync.ok()) {
        mapping.reset();
        ::unlink(tmp_path.c_str());
        return sync;
    }

    if (::rename(tmp_path.c_str(), final_path.c_str()) != 0) {
        int err = errno;
        mapping.reset();
        ::unlink(tmp_path.c_str());
        return Status::Error(errno_to_error_code(err), "rename rebuilt index failed", err);
    }

    return std::shared_ptr<SparseIndex>(new SparseIndex(hdr, std::move(mapping), max_entries));
}

void SparseIndex::maybe_record_anchor(Sequence seq, uint64_t record_offset) noexcept {
    if (!writable() || seq < header_.base_sequence) {
        return;
    }
    const uint64_t rel = seq - header_.base_sequence;
    if ((rel % header_.index_spacing) != 0) {
        return;
    }
    const uint64_t idx = rel / header_.index_spacing;
    if (idx >= max_entries_) {
        return;
    }
    SparseIndexEntry* e = &mutable_entries()[idx];
    std::atomic_ref<uint64_t>(e->expected_seq).store(seq, std::memory_order_relaxed);
    // Release store on non-zero offset publishes expected_seq to concurrent readers.
    std::atomic_ref<uint64_t>(e->offset).store(record_offset, std::memory_order_release);
}

std::optional<IndexAnchor> SparseIndex::lookup_floor(Sequence target_sequence) const noexcept {
    if (target_sequence < header_.base_sequence || max_entries_ == 0) {
        return std::nullopt;
    }
    const uint64_t rel = target_sequence - header_.base_sequence;
    uint64_t idx = rel / header_.index_spacing;
    if (idx >= max_entries_) {
        idx = max_entries_ - 1;
    }

    const SparseIndexEntry* base = entries();
    while (true) {
        uint64_t off = std::atomic_ref<uint64_t>(const_cast<uint64_t&>(base[idx].offset))
                           .load(std::memory_order_acquire);
        if (off != 0) {
            uint64_t seq = std::atomic_ref<uint64_t>(const_cast<uint64_t&>(base[idx].expected_seq))
                               .load(std::memory_order_relaxed);
            const Sequence expected = header_.base_sequence + idx * header_.index_spacing;
            if (seq == expected && off >= kSegmentHeaderSize && (off % kRecordAlignment) == 0) {
                return IndexAnchor{expected, off};
            }
            // Entry appears corrupt; step down to an earlier anchor or fall back to segment start.
        }
        if (idx == 0) {
            break;
        }
        --idx;
    }
    return std::nullopt;
}

}  // namespace chroniclepulse::detail
