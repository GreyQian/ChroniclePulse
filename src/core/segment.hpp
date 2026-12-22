#pragma once

#include "chroniclepulse/config.hpp"
#include "chroniclepulse/types.hpp"
#include "core/record_format.hpp"
#include "storage/file_mapping.hpp"

#include <filesystem>
#include <memory>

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

    [[nodiscard]] SegmentId segment_id() const noexcept { return header_.segment_id; }
    [[nodiscard]] Sequence base_sequence() const noexcept { return header_.base_sequence; }
    [[nodiscard]] uint64_t capacity() const noexcept { return header_.segment_capacity; }
    [[nodiscard]] bool writable() const noexcept { return mapping_.writable(); }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

    // Atomic state_word accessors (must be 8-byte aligned and in [kSegmentHeaderSize, capacity - 32]).
    [[nodiscard]] uint64_t load_state_acquire(uint64_t offset) const noexcept;
    [[nodiscard]] const uint64_t* state_word_ptr(uint64_t offset) const noexcept {
        if (offset < kSegmentHeaderSize || (offset % kRecordAlignment) != 0 ||
            offset + sizeof(RecordHeader) > header_.segment_capacity) [[unlikely]] {
            return nullptr;
        }
        return &header_at(offset)->state_word;
    }
    void store_state_release(uint64_t offset, uint64_t word) noexcept;
    void store_state_relaxed(uint64_t offset, uint64_t word) noexcept;

    // Check whether a record of payload_len + seal reserve fits starting at offset.
    [[nodiscard]] bool can_fit_record(uint64_t offset, uint64_t payload_len) const noexcept;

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
    Segment(std::filesystem::path path, SegmentHeader header, FileMapping mapping)
        : path_(std::move(path)), header_(header), mapping_(std::move(mapping)) {}

    [[nodiscard]] RecordHeader* mutable_header_at(uint64_t offset) noexcept {
        return reinterpret_cast<RecordHeader*>(mapping_.mutable_data() + offset);
    }
    [[nodiscard]] const RecordHeader* header_at(uint64_t offset) const noexcept {
        return reinterpret_cast<const RecordHeader*>(mapping_.data() + offset);
    }

    std::filesystem::path path_;
    SegmentHeader header_{};
    FileMapping mapping_;
};

}  // namespace chroniclepulse::detail
