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

#include <array>
#include <atomic>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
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

// Zero-refcount raw hot cursor pinned by AppenderState::cached_segment.
struct TailCursor {
    SegmentId segment_id = 0;
    uint64_t offset = kSegmentHeaderSize;
    Sequence next_sequence = 0;
    uint64_t prev_record_offset = 0;
    Segment* segment = nullptr;
    uint8_t* segment_base = nullptr;
};

[[nodiscard]] inline uint64_t current_thread_token() noexcept {
    static std::atomic<uint64_t> g_next_token{1};
    thread_local const uint64_t t_token =
        g_next_token.fetch_add(1, std::memory_order_relaxed);
    return t_token;
}

// Biased split reference counter (Linux page_frag_cache / percpu_ref technique):
// Zero atomic `LOCK XADD` instructions on same-thread borrow/release (`Tailer::poll` + `~ReadView`),
// while preserving 100% thread-safe lifetime across cross-thread ReadView destruction, segment
// rolling, Tailer destruction, and Queue::close().
template <typename Derived>
struct BiasedRefBase {
    static constexpr uint64_t kRefBias = 1ULL << 32;

    std::atomic<uint64_t> owner_thread_token{0};
    std::atomic<bool> owner_detached{false};
    uint64_t local_credit = kRefBias - 1ULL;
    alignas(kCacheLineSize) std::atomic<uint64_t> shared_refs{kRefBias};

    explicit BiasedRefBase(uint64_t initial_owner_token = 0) noexcept
        : owner_thread_token(initial_owner_token) {}

    [[gnu::noinline, gnu::cold]] void acquire_borrowed_slow(uint64_t tok) noexcept {
        uint64_t owner = owner_thread_token.load(std::memory_order_relaxed);
        const bool detached = owner_detached.load(std::memory_order_relaxed);
        if (owner == 0 && !detached) {
            owner_thread_token.store(tok, std::memory_order_relaxed);
            owner = tok;
        }
        if (tok == owner && !detached) {
            if (local_credit == 0) {
                shared_refs.fetch_add(kRefBias, std::memory_order_relaxed);
                local_credit += kRefBias;
            }
            --local_credit;
            return;
        }
        shared_refs.fetch_add(1, std::memory_order_relaxed);
    }

    [[gnu::noinline, gnu::cold]] void release_borrowed_slow() noexcept {
        if (shared_refs.fetch_sub(1, std::memory_order_acq_rel) == 1ULL) {
            delete static_cast<Derived*>(this);
        }
    }

    inline void acquire_borrowed_with_token(uint64_t tok) noexcept {
        if (tok == owner_thread_token.load(std::memory_order_relaxed) &&
            !owner_detached.load(std::memory_order_relaxed) &&
            local_credit != 0) [[likely]] {
            --local_credit;
            return;
        }
        acquire_borrowed_slow(tok);
    }

    inline void release_borrowed_with_token(uint64_t tok) noexcept {
        if (tok == owner_thread_token.load(std::memory_order_relaxed) &&
            !owner_detached.load(std::memory_order_relaxed)) [[likely]] {
            ++local_credit;
            return;
        }
        release_borrowed_slow();
    }

    void acquire_borrowed_from_owner() noexcept {
        acquire_borrowed_with_token(current_thread_token());
    }

    void release_borrowed() noexcept {
        release_borrowed_with_token(current_thread_token());
    }

    // Flush thread-local credit before moving an already-bound owner handle across threads.
    void flush_bias_before_owner_move() noexcept {
        const uint64_t owner = owner_thread_token.load(std::memory_order_relaxed);
        if (owner == 0 || owner_detached.load(std::memory_order_relaxed)) {
            return;
        }
        if (current_thread_token() == owner) {
            owner_detached.store(true, std::memory_order_relaxed);
            const uint64_t credit = local_credit;
            local_credit = 0;
            if (credit > 0) {
                shared_refs.fetch_sub(credit, std::memory_order_acq_rel);
            }
        }
    }

    void release_owner() noexcept {
        uint64_t return_count = 1ULL;
        if (!owner_detached.load(std::memory_order_relaxed)) {
            owner_detached.store(true, std::memory_order_release);
            return_count += local_credit;
            local_credit = 0;
        }
        if (shared_refs.fetch_sub(return_count, std::memory_order_acq_rel) == return_count) {
            delete static_cast<Derived*>(this);
        }
    }
};

struct SegmentPin : BiasedRefBase<SegmentPin> {
    std::shared_ptr<Segment> segment;

    explicit SegmentPin(std::shared_ptr<Segment> seg,
                        uint64_t owner_tok = current_thread_token()) noexcept
        : BiasedRefBase<SegmentPin>(owner_tok), segment(std::move(seg)) {}
};

// Per-Appender publication slot for Lock-Owned Zero-CAS in-process Flat Combining
// (supports single append(), append_batch(), and FsyncEveryRecord Group Commit).
enum class FcSlotState : uint32_t {
    Idle = 0,
    Pending = 1,
    // Value 2 (legacy Claimed) removed in P05 Lock-Owned Zero-CAS protocol.
    Done = 3,
    Fallback = 4,
    PendingBatch = 5,
    SyncError = 6,
};

struct alignas(kCacheLineSize) FcSlot {
    // Line 0 (64 B): Peer -> Combiner request metadata + state.
    // Combiner NEVER writes CL0 until final Done/Fallback/SyncError release store!
    std::atomic<bool> claimed{false};
    std::atomic<uint32_t> state{static_cast<uint32_t>(FcSlotState::Idle)};
    const std::byte* payload_data = nullptr;
    size_t payload_len = 0;
    uint32_t precomputed_crc = 0;
    const ByteSpan* batch_payloads = nullptr;
    const uint32_t* batch_crcs = nullptr;
    size_t batch_count = 0;
    uint64_t batch_total_disk_bytes = 0;

    // Line 1 (64 B): Combiner -> Peer result metadata (isolated from CL0 to eliminate RFO bounce!).
    alignas(kCacheLineSize) Sequence result_seq = kInvalidSequence;
    SegmentId result_seg_id = 0;
    uint64_t result_offset = 0;
    size_t result_count = 0;
    int32_t sync_errno = 0;
};

struct AppenderState {
    static constexpr size_t kNoFcSlot = static_cast<size_t>(-1);

    QueueImpl* metrics_owner = nullptr;
    ControlBlock* cached_cb = nullptr;
    size_t metrics_stripe = 0;
    size_t fc_slot = kNoFcSlot;
    bool has_active_reservation = false;
    bool is_exclusive = false;
    bool excl_tail_loaded = false;
    bool use_excl_membarrier = false;
    std::optional<Sequence> last_appended;
    std::shared_ptr<Segment> cached_segment;
    std::shared_ptr<SparseIndex> cached_index;
    SegmentId cached_index_seg_id = kInvalidSegmentId;

    // Exclusive-writer local tail cursor (eliminates control.shm reload on steady-state appends)
    SegmentId excl_segment_id = 0;
    uint64_t excl_offset = kSegmentHeaderSize;
    Sequence excl_next_sequence = 0;
    uint64_t excl_prev_offset = 0;

    AppenderState() noexcept = default;
    explicit AppenderState(QueueImpl* owner, bool exclusive = false) noexcept;
    ~AppenderState();
};

// Cache-packed TailerState: all 10 hot poll()/drain() fields fit in ONE 64 B cache line (62 B)!
struct TailerState : BiasedRefBase<TailerState> {
    alignas(kCacheLineSize) SegmentId current_segment_id = 0;
    uint64_t current_offset = kSegmentHeaderSize;
    Sequence next_sequence = 0;
    SegmentPin* cached_pin = nullptr;
    const uint8_t* cached_seg_base = nullptr;
    uint64_t cached_seg_cap = 0;
    QueueImpl* metrics_owner = nullptr;
    uint32_t metrics_stripe = 0;
    std::atomic<bool> has_active_view{false};
    bool is_named = false;

    // Warm fields (segment ownership & wait strategy)
    std::shared_ptr<Segment> cached_segment;
    WaitStrategy wait_strategy;

    // Cold fields (named subscriptions & checkpoints only)
    std::string name;
    FlockGuard named_lock;
    uint64_t checkpoint_generation = 0;
    std::optional<Sequence> last_checkpointed;

    explicit TailerState(QueueImpl* owner) noexcept;
    ~TailerState();

    void reset_cached_pin(std::shared_ptr<Segment> new_seg) {
        if (cached_pin != nullptr) {
            cached_pin->release_owner();
            cached_pin = nullptr;
        }
        cached_segment = std::move(new_seg);
        if (cached_segment) {
            cached_seg_base = cached_segment->data();
            cached_seg_cap = cached_segment->segment_capacity();
            cached_pin = new SegmentPin(cached_segment, current_thread_token());
        } else {
            cached_seg_base = nullptr;
            cached_seg_cap = 0;
        }
    }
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
    [[nodiscard]] uint64_t index_spacing_mask() const noexcept { return index_spacing_mask_; }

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
    void record_index_anchor_slow(const Segment& seg,
                                  Sequence seq,
                                  uint64_t record_offset,
                                  std::shared_ptr<SparseIndex>& cached_idx,
                                  SegmentId& cached_idx_seg_id) noexcept;

    // Zero-DIVQ inlined sparse index check: 1-cycle AND when index_spacing is a power of 2!
    inline void maybe_record_index_anchor_fast(const Segment& seg,
                                               Sequence seq,
                                               uint64_t record_offset,
                                               std::shared_ptr<SparseIndex>& cached_idx,
                                               SegmentId& cached_idx_seg_id) noexcept {
        if (!config_.enable_sparse_index) [[unlikely]] {
            return;
        }
        const Sequence base = seg.base_sequence();
        if (seq < base) [[unlikely]] {
            return;
        }
        const uint64_t rel = seq - base;
        const bool is_anchor = (index_spacing_mask_ != 0ULL)
                                   ? ((rel & index_spacing_mask_) == 0ULL)
                                   : ((rel % config_.index_spacing) == 0ULL);
        if (!is_anchor) [[likely]] {
            return;
        }
        record_index_anchor_slow(seg, seq, record_offset, cached_idx, cached_idx_seg_id);
    }

    // Locate the exact (segment, offset) for target_sequence using segment chain + verified sparse index.
    [[nodiscard]] Result<TailLocation> locate_sequence_lockfree(Sequence target_sequence);

    // Control block & metrics
    [[nodiscard]] ControlBlockHandle& control() noexcept { return control_; }
    [[nodiscard]] const ControlBlockHandle& control() const noexcept { return control_; }
    [[nodiscard]] MetricsCounters& metrics() noexcept { return metrics_; }
    [[nodiscard]] const MetricsCounters& metrics() const noexcept { return metrics_; }
    [[nodiscard]] uint64_t segment_rolls() const noexcept {
#if CHRONICLEPULSE_ENABLE_METRICS
        return metrics_.segment_rolls.load(std::memory_order_relaxed);
#else
        return 0;
#endif
    }

    // Writer registration (cross-process LOCK_SH vs LOCK_EX writer.lock + exclusive crash recovery)
    [[nodiscard]] Status register_appender(bool exclusive);
    void unregister_appender(bool exclusive) noexcept;
    [[nodiscard]] bool exclusive_membarrier_enabled() const noexcept {
        return exclusive_membarrier_enabled_.load(std::memory_order_acquire);
    }

    // Cold EOWNERDEAD handler (out-of-line so hot lock acquisition has zero stack canary!)
    [[gnu::noinline, gnu::cold]] ErrorCode handle_owner_dead_fast(int& out_sys_errno) noexcept;

    // Inlined fast register-returned write lock acquisition using cached ControlBlock*
    // (zero cross-TU call, zero redundant is_read_only/mutable_block/double is_corrupted checks).
    [[nodiscard]] inline ErrorCode acquire_write_lock_fast_cb(ControlBlock* cb,
                                                              int& out_sys_errno) noexcept {
        bool owner_dead = false;
        const ErrorCode ec = ControlBlockHandle::lock_write_inline(cb, owner_dead, out_sys_errno);
        if (ec != ErrorCode::Ok) [[unlikely]] {
            return ec;
        }
        if (owner_dead) [[unlikely]] {
            const ErrorCode rec_ec = handle_owner_dead_fast(out_sys_errno);
            if (rec_ec != ErrorCode::Ok) {
                return rec_ec;
            }
        }
        if (ControlBlockHandle::is_corrupted_ptr(cb)) [[unlikely]] {
            ControlBlockHandle::unlock_write_ptr(cb);
            return ErrorCode::CorruptedData;
        }
        return ErrorCode::Ok;
    }

    [[nodiscard]] inline ErrorCode try_acquire_write_lock_fast_cb(ControlBlock* cb,
                                                                  bool& out_acquired,
                                                                  int& out_sys_errno) noexcept {
        bool owner_dead = false;
        const ErrorCode ec =
            ControlBlockHandle::try_lock_write_inline(cb, out_acquired, owner_dead, out_sys_errno);
        if (ec != ErrorCode::Ok || !out_acquired) {
            return ec;
        }
        if (owner_dead) [[unlikely]] {
            const ErrorCode rec_ec = handle_owner_dead_fast(out_sys_errno);
            if (rec_ec != ErrorCode::Ok) {
                out_acquired = false;
                return rec_ec;
            }
        }
        if (ControlBlockHandle::is_corrupted_ptr(cb)) [[unlikely]] {
            ControlBlockHandle::unlock_write_ptr(cb);
            out_acquired = false;
            return ErrorCode::CorruptedData;
        }
        return ErrorCode::Ok;
    }

    [[nodiscard]] ErrorCode acquire_write_lock_fast(int& out_sys_errno) noexcept;
    [[nodiscard]] ErrorCode try_acquire_write_lock_fast(bool& out_acquired,
                                                        int& out_sys_errno) noexcept;
    [[nodiscard]] Status status_from_lock_error(ErrorCode ec, int sys_errno) const;

    // Acquire write lock; if EOWNERDEAD, automatically runs tail recovery & marks consistent.
    [[nodiscard]] Status acquire_write_lock_and_recover();
    [[nodiscard]] Status try_acquire_write_lock_and_recover(bool& out_acquired);
    inline void release_write_lock() noexcept { control_.unlock_write(); }
    static inline void release_write_lock_cb(ControlBlock* cb) noexcept {
        ControlBlockHandle::unlock_write_ptr(cb);
    }

    // Level-1 In-Process Flat Combining registration & slot accessors
    static constexpr size_t kMaxFcSlots = 16;
    [[nodiscard]] size_t acquire_fc_slot() noexcept;
    void release_fc_slot(size_t slot_idx) noexcept;
    [[nodiscard]] uint32_t active_appenders() const noexcept {
        return active_appenders_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint32_t fc_slot_bound() const noexcept {
        return fc_slot_bound_.load(std::memory_order_acquire);
    }
    [[nodiscard]] FcSlot& fc_slot(size_t idx) noexcept { return fc_slots_[idx]; }

    // Level-2 Cross-Process Shared-Memory Flat Combining (IPC-FC) slot accessors
    [[nodiscard]] size_t ipc_fc_slot() const noexcept {
        return ipc_fc_slot_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool ipc_fc_slot_activated() const noexcept {
        return ipc_fc_slot_activated_.load(std::memory_order_acquire);
    }
    void activate_ipc_fc_slot_locked() noexcept;
    [[nodiscard]] bool try_acquire_local_ipc_slot() noexcept {
        bool expected = false;
        return local_ipc_slot_busy_.compare_exchange_strong(
            expected, true, std::memory_order_acquire, std::memory_order_relaxed);
    }
    void release_local_ipc_slot() noexcept {
        local_ipc_slot_busy_.store(false, std::memory_order_release);
    }

    inline void maybe_wake_preheater_on_seg0(uint64_t next_offset) noexcept {
        if (preheater_ && !seg0_preheat_notified_.load(std::memory_order_relaxed) &&
            next_offset >= preheat_trigger_offset_) [[unlikely]] {
            seg0_preheat_notified_.store(true, std::memory_order_relaxed);
            preheater_->notify_hint();
        }
    }

    // Zero-refcount fast tail load while holding write_mutex (returns true if cached_seg matched!).
    [[nodiscard]] static inline bool current_tail_fast_locked_cb(
        const ControlBlock* cb,
        const std::shared_ptr<Segment>& appender_cached_seg,
        TailCursor& out) noexcept {
        const SegmentId seg_id = cb->active_segment_id;
        Segment* seg = appender_cached_seg.get();
        if (seg != nullptr && seg->segment_id() == seg_id && seg->writable()) [[likely]] {
            out.segment_id = seg_id;
            out.offset = cb->tail_offset;
            out.next_sequence = cb->published_seq_end;
            out.prev_record_offset = cb->prev_record_offset;
            out.segment = seg;
            out.segment_base = seg->mutable_data();
            return true;
        }
        return false;
    }

    [[nodiscard]] inline bool current_tail_fast_locked(
        const std::shared_ptr<Segment>& appender_cached_seg,
        TailCursor& out) noexcept {
        return current_tail_fast_locked_cb(control_.block(), appender_cached_seg, out);
    }

    // Slow-path segment switch / roll helpers (update appender_cached_seg in place, zero hot copies!)
    [[nodiscard]] Result<TailCursor> resolve_tail_slow_locked(
        std::shared_ptr<Segment>& appender_cached_seg);
    [[nodiscard]] Result<TailCursor> roll_segment_locked(
        const TailCursor& tail,
        std::shared_ptr<Segment>& appender_cached_seg);

    // Compatibility helpers (used by reserve() and fallback paths)
    [[nodiscard]] Result<TailLocation> current_tail_locked(
        std::shared_ptr<Segment>& appender_cached_seg);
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
    [[nodiscard]] Status recover_tail_locked(bool need_mark_consistent);
    [[nodiscard]] Status recover_tail_after_owner_dead_locked();
    void cleanup_orphan_files_after_tail(SegmentId tail_seg_id) noexcept;
    void release_ipc_fc_slot_if_held() noexcept;

    std::filesystem::path dir_;
    std::filesystem::path locks_dir_;
    std::filesystem::path runtime_dir_;
    std::filesystem::path segments_dir_;
    std::filesystem::path indexes_dir_;
    std::filesystem::path subscriptions_dir_;

    QueueId queue_id_{};
    QueueConfig config_{};
    uint64_t index_spacing_mask_ = 0;
    FlockGuard alive_lock_;
    ControlBlockHandle control_;
    MetricsCounters metrics_;

    std::mutex preheater_mu_;
    std::unique_ptr<SegmentPreheater> preheater_;
    uint64_t preheat_trigger_offset_ = std::numeric_limits<uint64_t>::max();
    std::atomic<bool> seg0_preheat_notified_{false};

    // Process-level writer mode lock & Level-2 IPC-FC lease
    std::mutex writer_lock_mu_;
    FlockGuard writer_lock_;
    size_t normal_writer_refs_ = 0;
    bool exclusive_writer_held_ = false;
    std::atomic<bool> exclusive_membarrier_enabled_{false};
    std::atomic<size_t> ipc_fc_slot_{AppenderState::kNoFcSlot};
    std::atomic<bool> ipc_fc_slot_activated_{false};
    alignas(kCacheLineSize) std::atomic<bool> local_ipc_slot_busy_{false};

    // Level-1 In-Process Flat Combining table
    alignas(kCacheLineSize) std::atomic<uint32_t> active_appenders_{0};
    std::atomic<uint32_t> fc_slot_bound_{0};
    std::array<FcSlot, kMaxFcSlots> fc_slots_{};

    mutable std::shared_mutex seg_cache_mu_;
    std::unordered_map<SegmentId, std::shared_ptr<Segment>> seg_cache_;
    std::unordered_map<SegmentId, std::shared_ptr<SparseIndex>> idx_cache_;
    std::unordered_map<SegmentId, Sequence> sealed_next_base_cache_;
    std::atomic<bool> closed_{false};
};

}  // namespace chroniclepulse::detail
