#pragma once

#include "chroniclepulse/config.hpp"
#include "chroniclepulse/types.hpp"
#include "core/record_format.hpp"
#include "storage/crc32c.hpp"
#include "storage/file_mapping.hpp"

#include <atomic>
#include <cstring>
#include <filesystem>
#include <memory>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

namespace chroniclepulse::detail {

struct SealedInfo {
    SegmentId next_segment_id = kInvalidSegmentId;
    Sequence next_base_sequence = kInvalidSequence;
};

struct ReadRecordResult {
    enum class Kind : uint8_t {
        Committed = 0,
        NoData = 1,
        Sealed = 2,
        Corrupted = 3,
    };

    Kind kind = Kind::NoData;
    ErrorCode error_code = ErrorCode::Ok;
    Sequence sequence = kInvalidSequence;
    ByteSpan payload{};
    uint64_t next_offset = 0;
    SealedInfo sealed{};
    const char* error_msg = nullptr;

    [[nodiscard]] Status to_error_status() const {
        return Status::Error(error_code, error_msg ? std::string(error_msg) : std::string{});
    }
};
static_assert(std::is_trivially_destructible_v<ReadRecordResult>);

// Inline overlapping copy for <= 64 B payloads (zero memcpy@plt call / zero register spill);
// delegates > 64 B to libc memcpy.
inline void copy_payload_fast(uint8_t* __restrict dst,
                              const void* __restrict src,
                              size_t len) noexcept {
    if (len == 0) {
        return;
    }
#if defined(__AVX2__) && (defined(__x86_64__) || defined(_M_X64))
    if (len <= 64) {
        const auto* s = static_cast<const uint8_t*>(src);
        if (len >= 32) {
            const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s));
            const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + len - 32));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst), v0);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + len - 32), v1);
            return;
        }
        if (len >= 16) {
            const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s));
            const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s + len - 16));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst), v0);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + len - 16), v1);
            return;
        }
        if (len >= 8) {
            uint64_t a = 0;
            uint64_t b = 0;
            std::memcpy(&a, s, 8);
            std::memcpy(&b, s + len - 8, 8);
            std::memcpy(dst, &a, 8);
            std::memcpy(dst + len - 8, &b, 8);
            return;
        }
        if (len >= 4) {
            uint32_t a = 0;
            uint32_t b = 0;
            std::memcpy(&a, s, 4);
            std::memcpy(&b, s + len - 4, 4);
            std::memcpy(dst, &a, 4);
            std::memcpy(dst + len - 4, &b, 4);
            return;
        }
        dst[0] = s[0];
        if (len >= 2) {
            dst[len >> 1U] = s[len >> 1U];
            dst[len - 1] = s[len - 1];
        }
        return;
    }
#elif defined(__SSE2__) && (defined(__x86_64__) || defined(_M_X64))
    if (len <= 64) {
        const auto* s = static_cast<const uint8_t*>(src);
        if (len >= 32) {
            const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s));
            const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s + 16));
            const __m128i c = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s + len - 32));
            const __m128i d = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s + len - 16));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst), a);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 16), b);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + len - 32), c);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + len - 16), d);
            return;
        }
        if (len >= 16) {
            const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s));
            const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s + len - 16));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst), v0);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + len - 16), v1);
            return;
        }
        if (len >= 8) {
            uint64_t a = 0;
            uint64_t b = 0;
            std::memcpy(&a, s, 8);
            std::memcpy(&b, s + len - 8, 8);
            std::memcpy(dst, &a, 8);
            std::memcpy(dst + len - 8, &b, 8);
            return;
        }
        if (len >= 4) {
            uint32_t a = 0;
            uint32_t b = 0;
            std::memcpy(&a, s, 4);
            std::memcpy(&b, s + len - 4, 4);
            std::memcpy(dst, &a, 4);
            std::memcpy(dst + len - 4, &b, 4);
            return;
        }
        dst[0] = s[0];
        if (len >= 2) {
            dst[len >> 1U] = s[len >> 1U];
            dst[len - 1] = s[len - 1];
        }
        return;
    }
#endif
    std::memcpy(dst, src, len);
}

// Slim Segment (~112 B instead of 4,168 B): all hot metadata (`segment_id_`, `base_sequence_`,
// `segment_capacity_`, and `mapping_`) fit inside Cache Line 0!
class Segment {
public:
    // Create a fresh candidate segment, fallocate, format header, atomically rename to seg_<id>.cpq,
    // and map it writable.
    [[nodiscard]] static Result<std::shared_ptr<Segment>> create_new(
        const std::filesystem::path& segments_dir,
        const QueueId& queue_id,
        SegmentId segment_id,
        Sequence base_sequence,
        uint64_t segment_capacity,
        SyncMode sync_mode,
        bool prefault_pages = false,
        const std::filesystem::path* preheated_candidate = nullptr);

    // Adopt an already fallocated, mapped, and prefaulted private candidate from SegmentPreheater.
    [[nodiscard]] static Result<std::shared_ptr<Segment>> adopt_preheated(
        const std::filesystem::path& segments_dir,
        const std::filesystem::path& cand_path,
        FileMapping pre_mapped,
        const QueueId& queue_id,
        SegmentId segment_id,
        Sequence base_sequence,
        uint64_t segment_capacity,
        SyncMode sync_mode);

    // Open and validate an existing segment file (read-write or read-only).
    [[nodiscard]] static Result<std::shared_ptr<Segment>> open_existing(
        const std::filesystem::path& seg_path,
        const QueueId& expected_queue_id,
        SegmentId expected_segment_id,
        uint64_t expected_capacity,
        bool writable);

    [[nodiscard]] SegmentId segment_id() const noexcept { return segment_id_; }
    [[nodiscard]] Sequence base_sequence() const noexcept { return base_sequence_; }
    [[nodiscard]] uint64_t capacity() const noexcept { return segment_capacity_; }
    [[nodiscard]] uint64_t segment_capacity() const noexcept { return segment_capacity_; }
    [[nodiscard]] bool writable() const noexcept { return mapping_.writable(); }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
    [[nodiscard]] const FileMapping& mapping() const noexcept { return mapping_; }
    [[nodiscard]] const uint8_t* data() const noexcept { return mapping_.data(); }
    [[nodiscard]] uint8_t* mutable_data() noexcept { return mapping_.mutable_data(); }
    [[nodiscard]] uint64_t record_count_hint() const noexcept { return 0; }

    [[nodiscard]] SegmentHeader header() const noexcept {
        SegmentHeader hdr{};
        if (mapping_.data() != nullptr && mapping_.size() >= sizeof(SegmentHeader)) {
            std::memcpy(&hdr, mapping_.data(), sizeof(hdr));
        }
        return hdr;
    }

    // Atomic state_word accessors (must be 8-byte aligned and in [kSegmentHeaderSize, capacity - 32]).
    [[nodiscard]] uint64_t load_state_acquire(uint64_t offset) const noexcept;
    [[nodiscard]] const uint64_t* state_word_ptr(uint64_t offset) const noexcept {
        if (offset < kSegmentHeaderSize || (offset % kRecordAlignment) != 0 ||
            offset + sizeof(RecordHeader) > segment_capacity_) [[unlikely]] {
            return nullptr;
        }
        return &header_at(offset)->state_word;
    }
    void store_state_release(uint64_t offset, uint64_t word) noexcept;
    void store_state_relaxed(uint64_t offset, uint64_t word) noexcept;

    // Check whether a record of payload_len + seal reserve fits starting at offset.
    [[nodiscard]] bool can_fit_record(uint64_t offset, uint64_t payload_len) const noexcept;

    // Fast pre-checked fit predicate: caller guarantees offset is aligned >= kSegmentHeaderSize
    // and total_bytes was computed via record_total_size_checked().
    [[nodiscard]] bool can_fit_record_fast(uint64_t offset, uint64_t total_bytes) const noexcept {
        return (offset <= segment_capacity_) &&
               (total_bytes <= segment_capacity_ - offset) &&
               ((segment_capacity_ - offset - total_bytes) >= kSealReserveSize);
    }

    // Ultra-fast inlined single-RFO commit burst (production build only, caller verified fit & base).
    [[nodiscard]] static inline uint64_t write_and_commit_unchecked(
        uint8_t* base,
        uint64_t offset,
        Sequence sequence,
        const void* payload_data,
        size_t payload_len,
        uint64_t padded_len,
        uint64_t total_size,
        bool use_crc,
        uint32_t precomputed_crc) noexcept {
        const uint64_t next_offset = offset + total_size;
        uint8_t* dst = base + offset + kRecordHeaderSize;
        if (payload_len > 0) [[likely]] {
            if (padded_len > payload_len) {
                const uint64_t zero64 = 0ULL;
                std::memcpy(dst + padded_len - sizeof(uint64_t), &zero64, sizeof(uint64_t));
            }
            copy_payload_fast(dst, payload_data, payload_len);
        }

        const uint8_t flags = use_crc ? kRecordFlagHasCrc32c : 0U;
        const uint32_t payload_crc = use_crc ? precomputed_crc : 0U;
        const uint64_t committed_word =
            make_state_word(RecordState::Committed, flags, payload_len);
        const uint32_t header_crc =
            compute_record_header_crc(committed_word, sequence, payload_crc, 0);

        // Anti-ghost sentinel (X01-b) BEFORE touching/releasing current RecordHeader.
        auto* next_hdr = reinterpret_cast<RecordHeader*>(base + next_offset);
        std::atomic_ref<uint64_t>(next_hdr->state_word)
            .store(make_state_word(RecordState::Empty, 0, 0), std::memory_order_relaxed);

        auto* hdr = reinterpret_cast<RecordHeader*>(base + offset);
        hdr->sequence = sequence;
        hdr->payload_crc32c = payload_crc;
        hdr->header_crc32c = header_crc;
        hdr->aux = 0;
        std::atomic_ref<uint64_t>(hdr->state_word)
            .store(committed_word, std::memory_order_release);
        return next_offset;
    }

    struct StagedCommit {
        uint64_t offset;
        uint64_t committed_word;
    };

    // Exclusive-writer single-pass fused copy+pad+CRC32C commit with optional seq_cst XCHG
    // (when seq_cst_commit == false, caller relies on asymmetric MEMBARRIER_CMD_GLOBAL_EXPEDITED).
    [[nodiscard]] static inline uint64_t write_and_commit_exclusive_unchecked(
        uint8_t* base,
        uint64_t offset,
        Sequence sequence,
        const void* payload_data,
        size_t payload_len,
        uint64_t padded_len,
        uint64_t total_size,
        bool use_crc,
        bool seq_cst_commit) noexcept {
        const uint64_t next_offset = offset + total_size;
        uint8_t* dst = base + offset + kRecordHeaderSize;
        uint32_t payload_crc = 0U;
        if (payload_len > 0) [[likely]] {
            if (use_crc) {
                payload_crc = copy_and_crc32c_inline(
                    dst, payload_data, payload_len, static_cast<size_t>(padded_len));
            } else {
                if (padded_len > payload_len) {
                    const uint64_t zero64 = 0ULL;
                    std::memcpy(dst + padded_len - sizeof(uint64_t), &zero64, sizeof(uint64_t));
                }
                copy_payload_fast(dst, payload_data, payload_len);
            }
        }

        const uint8_t flags = use_crc ? kRecordFlagHasCrc32c : 0U;
        const uint64_t committed_word =
            make_state_word(RecordState::Committed, flags, payload_len);
        const uint32_t header_crc =
            compute_record_header_crc(committed_word, sequence, payload_crc, 0);

        auto* next_hdr = reinterpret_cast<RecordHeader*>(base + next_offset);
        std::atomic_ref<uint64_t>(next_hdr->state_word)
            .store(make_state_word(RecordState::Empty, 0, 0), std::memory_order_relaxed);

        auto* hdr = reinterpret_cast<RecordHeader*>(base + offset);
        hdr->sequence = sequence;
        hdr->payload_crc32c = payload_crc;
        hdr->header_crc32c = header_crc;
        hdr->aux = 0;
        if (seq_cst_commit) {
            (void)std::atomic_ref<uint64_t>(hdr->state_word)
                .exchange(committed_word, std::memory_order_seq_cst);
        } else {
            std::atomic_ref<uint64_t>(hdr->state_word)
                .store(committed_word, std::memory_order_release);
        }
        return next_offset;
    }

    // Sole-writer uncontended single-pass fused copy+pad+CRC32C commit (regular Appender fast path).
    [[nodiscard]] static inline uint64_t write_and_commit_fused_unchecked(
        uint8_t* base,
        uint64_t offset,
        Sequence sequence,
        const void* payload_data,
        size_t payload_len,
        uint64_t padded_len,
        uint64_t total_size,
        bool use_crc) noexcept {
        return write_and_commit_exclusive_unchecked(
            base, offset, sequence, payload_data, payload_len, padded_len, total_size,
            use_crc, /*seq_cst_commit=*/false);
    }

    // Two-Phase Deferred-Commit Phase 1 (precomputed CRC):
    // Stages payload + non-state header fields without publishing state_word, keeping Rec[0]
    // Empty(0) so spinning readers generate zero RFO snoops during copies. For Rec[1..N-1],
    // explicitly zeroes own state_word = Empty(0) (same CL as header) for X01-b anti-ghost safety.
    [[nodiscard]] static inline uint64_t stage_record_deferred_unchecked(
        uint8_t* base,
        uint64_t offset,
        Sequence sequence,
        const void* payload_data,
        size_t payload_len,
        uint64_t padded_len,
        uint64_t total_size,
        bool use_crc,
        uint32_t precomputed_crc,
        bool clear_own_state_empty,
        StagedCommit& out_commit) noexcept {
        const uint64_t next_offset = offset + total_size;
        uint8_t* dst = base + offset + kRecordHeaderSize;
        if (payload_len > 0) [[likely]] {
            if (padded_len > payload_len) {
                const uint64_t zero64 = 0ULL;
                std::memcpy(dst + padded_len - sizeof(uint64_t), &zero64, sizeof(uint64_t));
            }
            copy_payload_fast(dst, payload_data, payload_len);
        }

        const uint8_t flags = use_crc ? kRecordFlagHasCrc32c : 0U;
        const uint32_t payload_crc = use_crc ? precomputed_crc : 0U;
        const uint64_t committed_word =
            make_state_word(RecordState::Committed, flags, payload_len);
        const uint32_t header_crc =
            compute_record_header_crc(committed_word, sequence, payload_crc, 0);

        auto* hdr = reinterpret_cast<RecordHeader*>(base + offset);
        if (clear_own_state_empty) {
            std::atomic_ref<uint64_t>(hdr->state_word)
                .store(make_state_word(RecordState::Empty, 0, 0), std::memory_order_relaxed);
        }
        hdr->sequence = sequence;
        hdr->payload_crc32c = payload_crc;
        hdr->header_crc32c = header_crc;
        hdr->aux = 0;

        out_commit.offset = offset;
        out_commit.committed_word = committed_word;
        return next_offset;
    }

    // Two-Phase Deferred-Commit Phase 1 (fused copy+pad+CRC32C for ExclusiveAppender batch).
    [[nodiscard]] static inline uint64_t stage_record_fused_deferred_unchecked(
        uint8_t* base,
        uint64_t offset,
        Sequence sequence,
        const void* payload_data,
        size_t payload_len,
        uint64_t padded_len,
        uint64_t total_size,
        bool use_crc,
        bool clear_own_state_empty,
        StagedCommit& out_commit) noexcept {
        const uint64_t next_offset = offset + total_size;
        uint8_t* dst = base + offset + kRecordHeaderSize;
        uint32_t payload_crc = 0U;
        if (payload_len > 0) [[likely]] {
            if (use_crc) {
                payload_crc = copy_and_crc32c_inline(
                    dst, payload_data, payload_len, static_cast<size_t>(padded_len));
            } else {
                if (padded_len > payload_len) {
                    const uint64_t zero64 = 0ULL;
                    std::memcpy(dst + padded_len - sizeof(uint64_t), &zero64, sizeof(uint64_t));
                }
                copy_payload_fast(dst, payload_data, payload_len);
            }
        }

        const uint8_t flags = use_crc ? kRecordFlagHasCrc32c : 0U;
        const uint64_t committed_word =
            make_state_word(RecordState::Committed, flags, payload_len);
        const uint32_t header_crc =
            compute_record_header_crc(committed_word, sequence, payload_crc, 0);

        auto* hdr = reinterpret_cast<RecordHeader*>(base + offset);
        if (clear_own_state_empty) {
            std::atomic_ref<uint64_t>(hdr->state_word)
                .store(make_state_word(RecordState::Empty, 0, 0), std::memory_order_relaxed);
        }
        hdr->sequence = sequence;
        hdr->payload_crc32c = payload_crc;
        hdr->header_crc32c = header_crc;
        hdr->aux = 0;

        out_commit.offset = offset;
        out_commit.committed_word = committed_word;
        return next_offset;
    }

    // Two-Phase Deferred-Commit Phase 2:
    // Writes final anti-ghost sentinel at sentinel_offset (Rec[N].state_word = Empty(0)),
    // then sweeps Rec[0..count-1].state_word = Committed in strict forward order (100% X01-a/b/c).
    static inline void publish_deferred_commits_unchecked(
        uint8_t* base,
        uint64_t sentinel_offset,
        const StagedCommit* commits,
        size_t count,
        bool seq_cst_last = false) noexcept {
        if (count == 0) [[unlikely]] {
            return;
        }
        auto* sentinel_hdr = reinterpret_cast<RecordHeader*>(base + sentinel_offset);
        std::atomic_ref<uint64_t>(sentinel_hdr->state_word)
            .store(make_state_word(RecordState::Empty, 0, 0), std::memory_order_relaxed);

        if (seq_cst_last) {
            const size_t last = count - 1;
            for (size_t i = 0; i < last; ++i) {
                auto* hdr = reinterpret_cast<RecordHeader*>(base + commits[i].offset);
                std::atomic_ref<uint64_t>(hdr->state_word)
                    .store(commits[i].committed_word, std::memory_order_release);
            }
            auto* last_hdr = reinterpret_cast<RecordHeader*>(base + commits[last].offset);
            (void)std::atomic_ref<uint64_t>(last_hdr->state_word)
                .exchange(commits[last].committed_word, std::memory_order_seq_cst);
        } else {
            for (size_t i = 0; i < count; ++i) {
                auto* hdr = reinterpret_cast<RecordHeader*>(base + commits[i].offset);
                std::atomic_ref<uint64_t>(hdr->state_word)
                    .store(commits[i].committed_word, std::memory_order_release);
            }
        }
    }

    // Copy-path write and atomic release commit (with fault injection hooks).
    [[nodiscard]] Result<uint64_t> write_and_commit(uint64_t offset,
                                                    Sequence sequence,
                                                    ByteSpan payload,
                                                    ChecksumMode checksum_mode,
                                                    uint32_t precomputed_crc,
                                                    bool has_precomputed_crc);

    // Reserve-path helpers for in-place write.
    [[nodiscard]] MutableByteSpan begin_in_place_write(uint64_t offset, size_t payload_len) noexcept;
    [[nodiscard]] Result<uint64_t> finish_in_place_commit(uint64_t offset,
                                                          Sequence sequence,
                                                          size_t payload_len,
                                                          ChecksumMode checksum_mode);
    void abort_write(uint64_t offset) noexcept;

    // Atomically publish a Seal/EOF record at offset pointing to (next_segment_id, next_base_seq).
    [[nodiscard]] Status write_seal(uint64_t offset,
                                    SegmentId next_segment_id,
                                    Sequence next_base_seq);

    // Lock-free reader inspection of slot at offset.
    [[nodiscard]] ReadRecordResult inspect_slot(uint64_t offset,
                                                std::optional<Sequence> expected_seq,
                                                uint64_t max_message_size,
                                                bool verify_payload_crc) const noexcept;

    // Verify a previously committed record header (used for O(1) tail recovery & index anchor check).
    [[nodiscard]] ReadRecordResult verify_committed_at(uint64_t offset,
                                                       Sequence expected_seq,
                                                       uint64_t max_message_size,
                                                       bool verify_payload_crc) const noexcept;

    [[nodiscard]] Status sync_data() const { return mapping_.sync_data(); }
    [[nodiscard]] Status sync_all() const { return mapping_.sync_all(); }

private:
    Segment(std::filesystem::path path, const SegmentHeader& header, FileMapping mapping)
        : segment_id_(header.segment_id),
          base_sequence_(header.base_sequence),
          segment_capacity_(header.segment_capacity),
          mapping_(std::move(mapping)),
          flags_(header.flags),
          path_(std::move(path)) {}

    [[nodiscard]] RecordHeader* mutable_header_at(uint64_t offset) noexcept {
        return reinterpret_cast<RecordHeader*>(mapping_.mutable_data() + offset);
    }
    [[nodiscard]] const RecordHeader* header_at(uint64_t offset) const noexcept {
        return reinterpret_cast<const RecordHeader*>(mapping_.data() + offset);
    }

    // Hot Cache Line 0 (~56 bytes): segment identity, capacity, and mapping pointer/flags together!
    SegmentId segment_id_ = 0;
    Sequence base_sequence_ = 0;
    uint64_t segment_capacity_ = 0;
    FileMapping mapping_;
    // Cold fields on Cache Line 1+:
    uint32_t flags_ = 0;
    std::filesystem::path path_;
};

}  // namespace chroniclepulse::detail
