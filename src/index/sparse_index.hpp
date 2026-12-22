#pragma once

#include "chroniclepulse/types.hpp"
#include "core/record_format.hpp"
#include "core/segment.hpp"
#include "storage/file_mapping.hpp"

#include <filesystem>
#include <memory>
#include <optional>

namespace chroniclepulse::detail {

struct IndexAnchor {
    Sequence sequence = 0;
    uint64_t offset = kSegmentHeaderSize;
};

class SparseIndex {
public:
    [[nodiscard]] static uint64_t max_entries_for_segment(uint64_t segment_capacity,
                                                          uint32_t index_spacing) noexcept;
    [[nodiscard]] static uint64_t file_size_for_segment(uint64_t segment_capacity,
                                                        uint32_t index_spacing) noexcept;

    // Create (or overwrite via atomic rename) a fresh empty sparse index file for a segment.
    [[nodiscard]] static Result<std::shared_ptr<SparseIndex>> create_new(
        const std::filesystem::path& indexes_dir,
        const QueueId& queue_id,
        SegmentId segment_id,
        Sequence base_sequence,
        uint64_t segment_capacity,
        uint32_t index_spacing);

    // Adopt a preallocated & prefaulted sparse index candidate from SegmentPreheater.
    [[nodiscard]] static Result<std::shared_ptr<SparseIndex>> adopt_preheated(
        const std::filesystem::path& indexes_dir,
        const std::filesystem::path& cand_path,
        FileMapping pre_mapped,
        const QueueId& queue_id,
        SegmentId segment_id,
        Sequence base_sequence,
        uint64_t segment_capacity,
        uint32_t index_spacing);

    // Open and validate an existing sparse index file.
    [[nodiscard]] static Result<std::shared_ptr<SparseIndex>> open_existing(
        const std::filesystem::path& idx_path,
        const QueueId& expected_queue_id,
        SegmentId expected_segment_id,
        Sequence expected_base_sequence,
        uint64_t segment_capacity,
        uint32_t expected_index_spacing,
        bool writable);

    // Rebuild index cleanly by scanning authoritative data segment from offset kSegmentHeaderSize.
    [[nodiscard]] static Result<std::shared_ptr<SparseIndex>> rebuild_from_segment(
        const std::filesystem::path& indexes_dir,
        const QueueId& queue_id,
        const Segment& segment,
        uint32_t index_spacing,
        uint64_t max_message_size,
        bool verify_payload_crc);

    // Lock-free write of anchor if (seq - base_sequence) % index_spacing == 0.
    void maybe_record_anchor(Sequence seq, uint64_t record_offset) noexcept;

    // Lock-free lookup of largest populated anchor <= target_sequence.
    [[nodiscard]] std::optional<IndexAnchor> lookup_floor(Sequence target_sequence) const noexcept;

    [[nodiscard]] SegmentId segment_id() const noexcept { return header_.segment_id; }
    [[nodiscard]] Sequence base_sequence() const noexcept { return header_.base_sequence; }
    [[nodiscard]] uint32_t index_spacing() const noexcept { return header_.index_spacing; }
    [[nodiscard]] bool writable() const noexcept { return mapping_.writable(); }

private:
    SparseIndex(SparseIndexHeader header, FileMapping mapping, uint64_t max_entries)
        : header_(header), mapping_(std::move(mapping)), max_entries_(max_entries) {}

    [[nodiscard]] SparseIndexEntry* mutable_entries() noexcept {
        return reinterpret_cast<SparseIndexEntry*>(mapping_.mutable_data() + sizeof(SparseIndexHeader));
    }
    [[nodiscard]] const SparseIndexEntry* entries() const noexcept {
        return reinterpret_cast<const SparseIndexEntry*>(mapping_.data() + sizeof(SparseIndexHeader));
    }

    SparseIndexHeader header_{};
    FileMapping mapping_;
    uint64_t max_entries_ = 0;
};

}  // namespace chroniclepulse::detail
