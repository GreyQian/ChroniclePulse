#pragma once

#include "chroniclepulse/appender.hpp"
#include "chroniclepulse/config.hpp"
#include "chroniclepulse/metrics.hpp"
#include "chroniclepulse/queue.hpp"
#include "chroniclepulse/tailer.hpp"
#include "chroniclepulse/types.hpp"
#include "chroniclepulse/wait_strategy.hpp"
#include "core/segment.hpp"
#include "index/sparse_index.hpp"
#include "metrics/metrics_internal.hpp"
#include "preheat/preheater.hpp"
#include "sync/ipc_lock.hpp"

#include <atomic>
#include <filesystem>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>

namespace chroniclepulse::detail {

struct TailLocation {
    SegmentId segment_id = 0;
    uint64_t offset = kSegmentHeaderSize;
    Sequence next_sequence = 0;
    uint64_t prev_record_offset = 0;
    std::shared_ptr<Segment> segment;
};

struct SegmentPin {
    std::shared_ptr<Segment> segment;
};

struct AppenderState {
    bool has_active_reservation = false;
    std::optional<Sequence> last_appended;
    std::shared_ptr<Segment> cached_segment;
    std::shared_ptr<SparseIndex> cached_index;
    SegmentId cached_index_seg_id = kInvalidSegmentId;
};

struct TailerState {
    bool is_named = false;
    std::string name;
    FlockGuard named_lock;
    uint64_t checkpoint_generation = 0;
    std::optional<Sequence> last_checkpointed;

    SegmentId current_segment_id = 0;
    uint64_t current_offset = kSegmentHeaderSize;
    Sequence next_sequence = 0;
    std::shared_ptr<Segment> cached_segment;
    std::shared_ptr<SegmentPin> cached_pin;
    size_t metrics_stripe = 0;

    bool has_active_view = false;
    WaitStrategy wait_strategy;
};

class QueueImpl : public std::enable_shared_from_this<QueueImpl> {
public:
    static Result<std::shared_ptr<QueueImpl>> open(const std::filesystem::path& dir,
                                                   const QueueConfig& config);
    ~QueueImpl();

    QueueImpl(const QueueImpl&) = delete;
    QueueImpl& operator=(const QueueImpl&) = delete;

    [[nodiscard]] const QueueId& queue_id() const noexcept { return queue_id_; }
    [[nodiscard]] const std::filesystem::path& directory() const noexcept { return dir_; }
    [[nodiscard]] const std::filesystem::path& segments_dir() const noexcept { return segments_dir_; }
    [[nodiscard]] const std::filesystem::path& indexes_dir() const noexcept { return indexes_dir_; }
    [[nodiscard]] const std::filesystem::path& subscriptions_dir() const noexcept {
        return subscriptions_dir_;
    }
    [[nodiscard]] const QueueConfig& config() const noexcept { return config_; }
    [[nodiscard]] bool is_read_only() const noexcept {
        return config_.open_mode == OpenMode::ReadOnly;
    }

    // Segment cache access
    [[nodiscard]] Result<std::shared_ptr<Segment>> get_or_open_segment(SegmentId id, bool writable);
    void cache_segment(const std::shared_ptr<Segment>& seg);

    // Sparse index access & maintenance (auxiliary, never authoritative)
    [[nodiscard]] std::shared_ptr<SparseIndex> get_or_open_index(const Segment& seg, bool writable);
    void maybe_record_index_anchor(const Segment& seg, Sequence seq, uint64_t record_offset) noexcept;
    void maybe_record_index_anchor_cached(const Segment& seg,
                                          Sequence seq,
                                          uint64_t record_offset,
                                          std::shared_ptr<SparseIndex>& cached_idx,
                                          SegmentId& cached_idx_seg_id) noexcept;

    // Locate the exact (segment, offset) for target_sequence using segment chain + verified sparse index.
    // Valid for 0 <= target_sequence <= committed_tail_sequence (target == tail positions at next empty slot).
    [[nodiscard]] Result<TailLocation> locate_sequence_lockfree(Sequence target_sequence);

    // Control block & write locking
    [[nodiscard]] ControlBlockHandle& control() noexcept { return control_; }
    [[nodiscard]] const ControlBlockHandle& control() const noexcept { return control_; }
    [[nodiscard]] MetricsCounters& metrics() noexcept { return metrics_; }
    [[nodiscard]] const MetricsCounters& metrics() const noexcept { return metrics_; }

    // Acquire write lock; if EOWNERDEAD, automatically runs tail recovery & marks consistent.
    // On failure (e.g. CorruptedData), lock is unlocked (marked ENOTRECOVERABLE if recovery failed)
    // and error status is returned.
    [[nodiscard]] Status acquire_write_lock_and_recover();
    void release_write_lock() noexcept;

    // Must be called while holding write_mutex! Returns current verified tail location,
    // using appender's thread-local cached_segment on hot path (zero shared_mutex lookup).
    [[nodiscard]] Result<TailLocation> current_tail_locked(
        std::shared_ptr<Segment>& appender_cached_seg);

    // Ensure current segment fits payload_len; rolls to next segment when enabled (M3).
    [[nodiscard]] Result<TailLocation> ensure_space_for_record_locked(const TailLocation& tail,
                                                                      size_t payload_len);

    // Compute authoritative committed end location lock-free (for tail_sequence / Latest / seek).
    [[nodiscard]] Result<TailLocation> scan_committed_tail_lockfree();

    [[nodiscard]] Sequence tail_sequence() const noexcept;
    [[nodiscard]] Status flush();
    [[nodiscard]] Status rebuild_index(SegmentId segment_id);
    [[nodiscard]] Status rebuild_all_indexes();

    void ensure_preheater_started() noexcept;
    void close() noexcept;

private:
    QueueImpl() = default;

    [[nodiscard]] Result<TailLocation> cold_start_recover_segments(bool create_seg0_if_missing);
    [[nodiscard]] Status recover_tail_after_owner_dead_locked();
    void cleanup_orphan_files_after_tail(SegmentId tail_seg_id) noexcept;

    std::filesystem::path dir_;
    std::filesystem::path locks_dir_;
    std::filesystem::path runtime_dir_;
    std::filesystem::path segments_dir_;
    std::filesystem::path indexes_dir_;
    std::filesystem::path subscriptions_dir_;

    QueueId queue_id_{};
    QueueConfig config_{};
    FlockGuard alive_lock_;
    ControlBlockHandle control_;
    MetricsCounters metrics_;
    std::mutex preheater_mu_;
    std::unique_ptr<SegmentPreheater> preheater_;

    mutable std::shared_mutex seg_cache_mu_;
    std::unordered_map<SegmentId, std::shared_ptr<Segment>> seg_cache_;
    std::unordered_map<SegmentId, std::shared_ptr<SparseIndex>> idx_cache_;
    std::unordered_map<SegmentId, Sequence> sealed_next_base_cache_;
    std::atomic<bool> closed_{false};
};

}  // namespace chroniclepulse::detail
