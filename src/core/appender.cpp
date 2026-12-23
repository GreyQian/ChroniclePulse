#include "chroniclepulse/appender.hpp"
#include "core/queue_impl.hpp"
#include "recovery/fault_injection.hpp"
#include "storage/crc32c.hpp"

#include <array>
#include <bit>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#include <x86intrin.h>
#endif

namespace chroniclepulse {

namespace {

#if !CHRONICLEPULSE_ENABLE_FAULT_INJECTION

inline void fc_pause() noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    _mm_pause();
#elif defined(__aarch64__)
    asm volatile("yield" ::: "memory");
#endif
}

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && !defined(__SANITIZE_THREAD__)
bool detect_appender_waitpkg() noexcept {
    __builtin_cpu_init();
    return __builtin_cpu_supports("waitpkg") != 0;
}

const bool g_appender_has_waitpkg = detect_appender_waitpkg();

__attribute__((target("waitpkg")))
inline void umwait_slot_c01(const uint32_t* state_ptr, uint32_t expected_state) noexcept {
    _umonitor(const_cast<uint32_t*>(state_ptr));
    if (std::atomic_ref<uint32_t>(*const_cast<uint32_t*>(state_ptr))
            .load(std::memory_order_acquire) != expected_state) {
        return;
    }
    // C0.1 (ctrl = 1) delivers ~25-40ns wakeup while yielding SMT bandwidth to Combiner/Readers.
    (void)_umwait(1U, __rdtsc() + 1500ULL);
}
#endif

inline void fc_wait_step(const uint32_t* state_ptr, uint32_t expected_state, int spin_iter) noexcept {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && !defined(__SANITIZE_THREAD__)
    if (g_appender_has_waitpkg && spin_iter >= 16) {
        umwait_slot_c01(state_ptr, expected_state);
        return;
    }
#else
    (void)state_ptr;
    (void)expected_state;
    (void)spin_iter;
#endif
    fc_pause();
}

#if CHRONICLEPULSE_ENABLE_BATCH
inline void record_batch_index_anchors(detail::QueueImpl& queue,
                                       const detail::Segment& seg,
                                       Sequence first_seq,
                                       uint64_t first_offset,
                                       std::span<const ByteSpan> payloads,
                                       size_t count,
                                       std::shared_ptr<detail::SparseIndex>& cached_idx,
                                       SegmentId& cached_idx_seg_id) noexcept {
    if (!queue.config().enable_sparse_index || count == 0) {
        return;
    }
    const Sequence base = seg.base_sequence();
    if (first_seq < base) [[unlikely]] {
        return;
    }
    const uint32_t spacing = queue.config().index_spacing;
    const uint64_t mask = queue.index_spacing_mask();
    const uint64_t rel0 = first_seq - base;
    const uint64_t rem = (mask != 0ULL) ? (rel0 & mask) : (rel0 % spacing);
    // O(1) fast skip: 87.5% of b=8 batches (spacing=64) do not cross any anchor boundary!
    if (rem != 0ULL && (spacing - rem) >= count) [[likely]] {
        return;
    }
    uint64_t off = first_offset;
    for (size_t i = 0; i < count; ++i) {
        queue.maybe_record_index_anchor_fast(seg, first_seq + i, off, cached_idx, cached_idx_seg_id);
        const uint64_t padded = (payloads[i].size() + 7ULL) & ~7ULL;
        off += kRecordHeaderSize + padded;
    }
}
#endif

// Combiner sweep executed while holding write_mutex. Sweeps both Level-1 in-process FcSlots
// (single Pending + PendingBatch) and Level-2 cross-process ControlBlock::ipc_fc_slots,
// commits all fitting peer records into `cur`, updates control.shm tail hints ONCE, runs Group
// Commit fdatasync if required, signals IPC-FC peers BEFORE unlock_write(), unlocks write_mutex,
// signals local peers, and checks waiter notifications!
struct CombinerSweepOutcome {
    bool self_sync_failed = false;
    int self_sync_errno = 0;
};

inline CombinerSweepOutcome run_combiner_sweep_and_unlock(
    detail::QueueImpl& queue,
    detail::AppenderState& state,
    detail::TailCursor& cur,
    bool use_local_fc,
    bool sweep_ipc_fc,
    size_t my_ipc_slot,
    bool self_needs_fsync) noexcept {
    CombinerSweepOutcome outcome{};
    const bool use_crc = (queue.config().checksum_mode == ChecksumMode::Crc32c);
    uint64_t cur_off = cur.offset;
    Sequence cur_seq = cur.next_sequence;
    uint64_t prev_off = cur.prev_record_offset;
    detail::Segment* const seg = cur.segment;
    uint8_t* const seg_base = cur.segment_base;

    std::array<uint32_t, detail::QueueImpl::kMaxFcSlots> completed_local{};
    size_t local_done_count = 0;
    std::array<uint32_t, detail::kMaxIpcFcSlots> completed_ipc{};
    std::array<bool, detail::kMaxIpcFcSlots> completed_ipc_fsync{};
    size_t ipc_done_count = 0;
    bool any_fsync_needed = self_needs_fsync;

    // 1. Level-1 In-Process Flat Combining Sweep (zero-copy pointers; single + batch)
    if (use_local_fc) {
        const uint32_t bound = queue.fc_slot_bound();
        const uint32_t expected_peers =
            (queue.active_appenders() > 1U) ? (queue.active_appenders() - 1U) : 0U;
        for (int pass = 0; pass < 2; ++pass) {
            bool any_in_pass = false;
            for (uint32_t s = 0; s < bound; ++s) {
                if (s == state.fc_slot) {
                    continue;
                }
                auto& peer = queue.fc_slot(s);
                const uint32_t st = peer.state.load(std::memory_order_acquire);
                if (st == static_cast<uint32_t>(detail::FcSlotState::Pending)) {
                    uint32_t expected = static_cast<uint32_t>(detail::FcSlotState::Pending);
                    if (!peer.state.compare_exchange_strong(
                            expected, static_cast<uint32_t>(detail::FcSlotState::Claimed),
                            std::memory_order_acq_rel, std::memory_order_relaxed)) {
                        continue;
                    }
                    uint64_t padded = 0;
                    uint64_t total = 0;
                    if (cur_seq == kInvalidSequence ||
                        !detail::record_total_size_checked(peer.payload_len, padded, total) ||
                        !seg->can_fit_record_fast(cur_off, total)) [[unlikely]] {
                        peer.state.store(static_cast<uint32_t>(detail::FcSlotState::Fallback),
                                         std::memory_order_release);
                        continue;
                    }

                    const uint64_t next_off = detail::Segment::write_and_commit_unchecked(
                        seg_base, cur_off, cur_seq, peer.payload_data, peer.payload_len,
                        padded, total, use_crc, peer.precomputed_crc);

                    peer.result_seq = cur_seq;
                    peer.result_seg_id = cur.segment_id;
                    peer.result_offset = cur_off;
                    peer.result_count = 1;
                    completed_local[local_done_count++] = s;

                    prev_off = cur_off;
                    cur_off = next_off;
                    cur_seq += 1;
                    any_in_pass = true;
                }
#if CHRONICLEPULSE_ENABLE_BATCH
                else if (st == static_cast<uint32_t>(detail::FcSlotState::PendingBatch)) {
                    uint32_t expected = static_cast<uint32_t>(detail::FcSlotState::PendingBatch);
                    if (!peer.state.compare_exchange_strong(
                            expected, static_cast<uint32_t>(detail::FcSlotState::Claimed),
                            std::memory_order_acq_rel, std::memory_order_relaxed)) {
                        continue;
                    }
                    const size_t cnt = peer.batch_count;
                    if (cnt == 0 || cur_seq == kInvalidSequence ||
                        (kInvalidSequence - cur_seq) < cnt ||
                        !seg->can_fit_record_fast(cur_off, peer.batch_total_disk_bytes)) [[unlikely]] {
                        peer.state.store(static_cast<uint32_t>(detail::FcSlotState::Fallback),
                                         std::memory_order_release);
                        continue;
                    }

                    const Sequence batch_first_seq = cur_seq;
                    const uint64_t batch_first_off = cur_off;
                    const ByteSpan* items = peer.batch_payloads;
                    const uint32_t* crcs = peer.batch_crcs;
                    for (size_t i = 0; i < cnt; ++i) {
                        const size_t plen = items[i].size();
                        const uint64_t padded = (plen + 7ULL) & ~7ULL;
                        const uint64_t total = kRecordHeaderSize + padded;
                        const uint32_t pcrc = use_crc ? crcs[i] : 0U;
                        const uint64_t next_off = detail::Segment::write_and_commit_unchecked(
                            seg_base, cur_off, cur_seq, items[i].data(), plen,
                            padded, total, use_crc, pcrc);
                        prev_off = cur_off;
                        cur_off = next_off;
                        cur_seq += 1;
                    }
                    peer.result_seq = batch_first_seq;
                    peer.result_seg_id = cur.segment_id;
                    peer.result_offset = batch_first_off;
                    peer.result_count = cnt;
                    completed_local[local_done_count++] = s;
                    any_in_pass = true;
                }
#endif
            }
            // Early-exit single-pass optimization: skip pass 1 once all active peers are served!
            if (!any_in_pass || local_done_count >= expected_peers ||
                local_done_count >= completed_local.size()) {
                break;
            }
        }
    }

    // 2. Level-2 Cross-Process Shared-Memory Flat Combining Sweep (inside control.shm)
    if (sweep_ipc_fc) {
        detail::ControlBlock* cb = queue.control().mutable_block();
        if (cb != nullptr) {
            const uint32_t self_bit =
                (my_ipc_slot < detail::kMaxIpcFcSlots)
                    ? (1U << static_cast<unsigned>(my_ipc_slot))
                    : 0U;
            const uint32_t peers_mask =
                std::atomic_ref<uint32_t>(cb->ipc_fc_header.active_slots_mask)
                    .load(std::memory_order_acquire) &
                ~self_bit & ((1U << detail::kMaxIpcFcSlots) - 1U);
            uint32_t mask = peers_mask;
            while (mask != 0U) {
                const uint32_t s = static_cast<uint32_t>(std::countr_zero(mask));
                mask &= (mask - 1U);
                auto& slot = cb->ipc_fc_slots[s];
                auto st_ref = std::atomic_ref<uint32_t>(slot.state);
                if (st_ref.load(std::memory_order_acquire) !=
                    static_cast<uint32_t>(detail::IpcFcState::Pending)) {
                    continue;
                }
                uint32_t expected = static_cast<uint32_t>(detail::IpcFcState::Pending);
                if (!st_ref.compare_exchange_strong(
                        expected, static_cast<uint32_t>(detail::IpcFcState::Claimed),
                        std::memory_order_acq_rel, std::memory_order_relaxed)) {
                    continue;
                }

                const uint32_t plen = slot.payload_len;
                uint64_t padded = 0;
                uint64_t total = 0;
                if (plen > detail::kIpcFcMaxInlineBytes || cur_seq == kInvalidSequence ||
                    !detail::record_total_size_checked(plen, padded, total) ||
                    !seg->can_fit_record_fast(cur_off, total)) [[unlikely]] {
                    st_ref.store(static_cast<uint32_t>(detail::IpcFcState::Fallback),
                                 std::memory_order_release);
                    continue;
                }

                // CRITICAL EOWNERDEAD INVARIANT: publish (result_seg_id, result_offset, result_seq)
                // BEFORE committing record to segment so 3-case recovery knows exact disposition!
                slot.result_seg_id = cur.segment_id;
                slot.result_offset = cur_off;
                std::atomic_ref<uint64_t>(slot.result_seq).store(cur_seq, std::memory_order_release);

                const bool peer_use_crc = use_crc && ((slot.flags & detail::kIpcFcFlagUseCrc) != 0U);
                const bool peer_fsync = ((slot.flags & detail::kIpcFcFlagFsyncEveryRecord) != 0U);
                const uint64_t next_off = detail::Segment::write_and_commit_unchecked(
                    seg_base, cur_off, cur_seq, slot.payload, plen,
                    padded, total, peer_use_crc, slot.precomputed_crc);

                completed_ipc[ipc_done_count] = s;
                completed_ipc_fsync[ipc_done_count] = peer_fsync;
                ++ipc_done_count;
                if (peer_fsync) {
                    any_fsync_needed = true;
                }

                prev_off = cur_off;
                cur_off = next_off;
                cur_seq += 1;
            }
        }
    }

    // 3. Publish tail hints ONCE for the entire combined batch
    queue.control().store_tail_hints(cur.segment_id, cur_off, cur_seq, prev_off);
    if (cur.segment_id == 0) {
        queue.maybe_wake_preheater_on_seg0(cur_off);
    }

    // 4. Group Commit fdatasync ONCE if Combiner or any combined peer requires FsyncEveryRecord
    bool sync_ok = true;
    int sync_errno = 0;
    if (any_fsync_needed) [[unlikely]] {
        auto sync_st = seg->sync_data();
        if (!sync_st.ok()) {
            sync_ok = false;
            sync_errno = sync_st.sys_errno;
            if (self_needs_fsync) {
                outcome.self_sync_failed = true;
                outcome.self_sync_errno = sync_errno;
            }
        }
    }

    // 5. CRITICAL SIGKILL INVARIANT: transition all IPC-FC Claimed slots to Done/SyncError
    //    BEFORE releasing write_mutex so `unlocked => no IPC slot in Claimed` ALWAYS holds!
    if (ipc_done_count > 0) {
        detail::ControlBlock* cb = queue.control().mutable_block();
        for (size_t i = 0; i < ipc_done_count; ++i) {
            auto& slot = cb->ipc_fc_slots[completed_ipc[i]];
            if (completed_ipc_fsync[i] && !sync_ok) [[unlikely]] {
                slot.sync_errno = sync_errno;
                std::atomic_ref<uint32_t>(slot.state)
                    .store(static_cast<uint32_t>(detail::IpcFcState::SyncError),
                           std::memory_order_release);
            } else {
                std::atomic_ref<uint32_t>(slot.state)
                    .store(static_cast<uint32_t>(detail::IpcFcState::Done),
                           std::memory_order_release);
            }
        }
    }

    // 6. Release write_mutex ONCE, then wake in-process peers & notify waiting readers
    queue.release_write_lock();

    for (size_t i = 0; i < local_done_count; ++i) {
        auto& peer = queue.fc_slot(completed_local[i]);
        if (self_needs_fsync && !sync_ok) [[unlikely]] {
            peer.sync_errno = sync_errno;
            peer.state.store(static_cast<uint32_t>(detail::FcSlotState::SyncError),
                             std::memory_order_release);
        } else {
            peer.state.store(static_cast<uint32_t>(detail::FcSlotState::Done),
                             std::memory_order_release);
        }
    }

    queue.control().notify_waiters_if_needed(/*after_seq_cst_unlock=*/true);
    cur.offset = cur_off;
    cur.next_sequence = cur_seq;
    cur.prev_record_offset = prev_off;
    return outcome;
}
#endif

}  // namespace

WriteReservation::WriteReservation(WriteReservation&& other) noexcept
    : queue_(std::move(other.queue_)),
      appender_state_(std::move(other.appender_state_)),
      segment_(std::move(other.segment_)),
      record_offset_(other.record_offset_),
      sequence_(other.sequence_),
      buffer_(other.buffer_),
      lock_held_(other.lock_held_),
      active_(other.active_) {
    other.lock_held_ = false;
    other.active_ = false;
    other.sequence_ = kInvalidSequence;
    other.buffer_ = {};
}

WriteReservation& WriteReservation::operator=(WriteReservation&& other) noexcept {
    if (this != &other) {
        abort();
        queue_ = std::move(other.queue_);
        appender_state_ = std::move(other.appender_state_);
        segment_ = std::move(other.segment_);
        record_offset_ = other.record_offset_;
        sequence_ = other.sequence_;
        buffer_ = other.buffer_;
        lock_held_ = other.lock_held_;
        active_ = other.active_;
        other.lock_held_ = false;
        other.active_ = false;
        other.sequence_ = kInvalidSequence;
        other.buffer_ = {};
    }
    return *this;
}

WriteReservation::~WriteReservation() {
    abort();
}

bool WriteReservation::valid() const noexcept {
    return active_ && segment_ != nullptr;
}

void WriteReservation::abort() noexcept {
    if (!active_) {
        return;
    }
    if (segment_) {
        segment_->abort_write(record_offset_);
    }
    if (queue_) {
        const size_t ws = appender_state_ ? appender_state_->metrics_stripe : 0;
        queue_->metrics().inc_reserve_aborts(ws);
        if (lock_held_) {
            queue_->release_write_lock();
            lock_held_ = false;
        }
    }
    if (appender_state_) {
        appender_state_->has_active_reservation = false;
    }
    segment_.reset();
    buffer_ = {};
    sequence_ = kInvalidSequence;
    active_ = false;
}

Result<Sequence> WriteReservation::commit() {
    return commit(buffer_.size());
}

Result<Sequence> WriteReservation::commit(size_t actual_size) {
    if (!active_ || !segment_ || !queue_) {
        return Status::Error(ErrorCode::InvalidArgument, "WriteReservation is no longer active");
    }
    if (actual_size != buffer_.size()) {
        abort();
        return Status::Error(ErrorCode::InvalidLength,
                             "commit length does not match reserved payload size");
    }

    auto commit_res = segment_->finish_in_place_commit(
        record_offset_, sequence_, actual_size, queue_->config().checksum_mode);
    if (!commit_res) {
        abort();
        return commit_res.status();
    }
    const uint64_t next_offset = commit_res.value();
    const Sequence committed_seq = sequence_;
    const bool was_lock_held = lock_held_;

    auto cleanup_after_commit = [&]() noexcept {
        if (lock_held_ && queue_) {
            queue_->release_write_lock();
            lock_held_ = false;
        }
        if (appender_state_) {
            appender_state_->has_active_reservation = false;
        }
        segment_.reset();
        buffer_ = {};
        sequence_ = kInvalidSequence;
        active_ = false;
    };

    {
        auto fp = fault::trigger_fault_point(fault::FaultPoint::WriteAfterCommitBeforeHint);
        if (!fp.ok()) {
            cleanup_after_commit();
            return fp;
        }
    }

    queue_->control().store_tail_hints(segment_->segment_id(), next_offset,
                                       committed_seq + 1, record_offset_);
    if (segment_->segment_id() == 0) {
        queue_->maybe_wake_preheater_on_seg0(next_offset);
    }

    if (appender_state_ && appender_state_->is_exclusive) {
        appender_state_->excl_segment_id = segment_->segment_id();
        appender_state_->excl_offset = next_offset;
        appender_state_->excl_next_sequence = committed_seq + 1;
        appender_state_->excl_prev_offset = record_offset_;
        appender_state_->excl_tail_loaded = true;
    }

    if (queue_->config().sync_mode == SyncMode::FsyncEveryRecord) {
        auto s = segment_->sync_data();
        if (!s.ok()) {
            cleanup_after_commit();
            return Status::Error(ErrorCode::OutcomeUnknown,
                                 "record committed to page cache but fdatasync failed: " +
                                     s.to_string(),
                                 s.sys_errno, OutcomeCertainty::Unknown);
        }
    }

    {
        auto fp = fault::trigger_fault_point(fault::FaultPoint::WriteAfterHintBeforeReturn);
        if (!fp.ok()) {
            cleanup_after_commit();
            return fp;
        }
    }

    auto committed_seg = segment_;
    const uint64_t committed_off = record_offset_;
    auto q_ref = queue_;
    auto st_ref = appender_state_;
    if (st_ref) {
        st_ref->last_appended = committed_seq;
        if (st_ref->cached_segment.get() != committed_seg.get()) {
            st_ref->cached_segment = committed_seg;
        }
    }
    const size_t ws = st_ref ? st_ref->metrics_stripe : 0;
    q_ref->metrics().inc_append_success(ws, actual_size);
    cleanup_after_commit();
    q_ref->control().notify_waiters_if_needed(/*after_seq_cst_unlock=*/was_lock_held);
    if (st_ref && committed_seg) {
        q_ref->maybe_record_index_anchor_fast(
            *committed_seg, committed_seq, committed_off,
            st_ref->cached_index, st_ref->cached_index_seg_id);
    }
    return committed_seq;
}

Appender::Appender(std::shared_ptr<detail::QueueImpl> queue)
    : queue_(std::move(queue)),
      state_(std::make_shared<detail::AppenderState>(queue_.get(), false)) {}

Appender::Appender(Appender&& other) noexcept = default;
Appender& Appender::operator=(Appender&& other) noexcept = default;
Appender::~Appender() = default;

bool Appender::valid() const noexcept {
    return queue_ != nullptr && state_ != nullptr;
}

Result<Sequence> Appender::append(std::string_view payload) {
    return append(ByteSpan(reinterpret_cast<const std::byte*>(payload.data()), payload.size()));
}

Result<Sequence> Appender::append(ByteSpan payload) {
    if (!valid()) [[unlikely]] {
        return Status::Error(ErrorCode::InvalidArgument, "appender is not valid");
    }
    const size_t ws = state_->metrics_stripe;
    queue_->metrics().inc_append_calls(ws);

    if (state_->has_active_reservation) [[unlikely]] {
        queue_->metrics().inc_append_errors(ws);
        return Status::Error(ErrorCode::ActiveReservation,
                             "cannot append while a WriteReservation is active on this Appender");
    }

    const uint64_t max_len = queue_->config().max_message_size;
    uint64_t padded = 0;
    uint64_t total = 0;
    if (payload.size() > max_len ||
        !detail::record_total_size_checked(payload.size(), padded, total)) [[unlikely]] {
        queue_->metrics().inc_append_errors(ws);
        return Status::Error(ErrorCode::MessageTooLarge,
                             "payload length " + std::to_string(payload.size()) +
                                 " exceeds max_message_size " + std::to_string(max_len));
    }

    const bool use_crc = (queue_->config().checksum_mode == ChecksumMode::Crc32c);
    const bool is_fsync_every = (queue_->config().sync_mode == SyncMode::FsyncEveryRecord);

    // =========================================================================
    // Fast Path 0: Opt-In ExclusiveAppender (ZERO pthread_mutex_lock/unlock,
    // single-pass fused copy+CRC32C, single-XCHG seq_cst commit + Dekker fence!)
    // =========================================================================
    if (state_->is_exclusive) [[unlikely]] {
        if (queue_->control().is_corrupted()) [[unlikely]] {
            queue_->metrics().inc_append_errors(ws);
            return Status::Error(ErrorCode::CorruptedData,
                                 "queue is marked corrupted; writes disabled");
        }
        if (!state_->excl_tail_loaded || !state_->cached_segment ||
            state_->cached_segment->segment_id() != state_->excl_segment_id) [[unlikely]] {
            auto resolved = queue_->resolve_tail_slow_locked(state_->cached_segment);
            if (!resolved) [[unlikely]] {
                queue_->metrics().inc_append_errors(ws);
                return resolved.status();
            }
            const auto& r = resolved.value();
            state_->excl_segment_id = r.segment_id;
            state_->excl_offset = r.offset;
            state_->excl_next_sequence = r.next_sequence;
            state_->excl_prev_offset = r.prev_record_offset;
            state_->excl_tail_loaded = true;
        }

        if (state_->excl_next_sequence == kInvalidSequence) [[unlikely]] {
            queue_->metrics().inc_append_errors(ws);
            return Status::Error(ErrorCode::SequenceExhausted, "64-bit sequence space exhausted");
        }

        detail::Segment* seg = state_->cached_segment.get();
        if (!seg->can_fit_record_fast(state_->excl_offset, total)) [[unlikely]] {
            detail::TailCursor cur{state_->excl_segment_id, state_->excl_offset,
                                   state_->excl_next_sequence, state_->excl_prev_offset,
                                   seg, seg->mutable_data()};
            auto rolled = queue_->roll_segment_locked(cur, state_->cached_segment);
            if (!rolled) [[unlikely]] {
                queue_->metrics().inc_append_errors(ws);
                return rolled.status();
            }
            const auto& r = rolled.value();
            state_->excl_segment_id = r.segment_id;
            state_->excl_offset = r.offset;
            state_->excl_next_sequence = r.next_sequence;
            state_->excl_prev_offset = r.prev_record_offset;
            seg = r.segment;
        }

        const Sequence committed_seq = state_->excl_next_sequence;
        const uint64_t rec_off = state_->excl_offset;
#if !CHRONICLEPULSE_ENABLE_FAULT_INJECTION
        const uint64_t next_off = detail::Segment::write_and_commit_exclusive_unchecked(
            seg->mutable_data(), rec_off, committed_seq, payload.data(), payload.size(),
            padded, total, use_crc, /*seq_cst_commit=*/true);
        const bool after_seq_cst = true;
#else
        const uint32_t pre_crc =
            use_crc ? detail::crc32c_inline(payload.data(), payload.size()) : 0U;
        auto next_res = seg->write_and_commit(
            rec_off, committed_seq, payload, queue_->config().checksum_mode, pre_crc, use_crc);
        if (!next_res) [[unlikely]] {
            seg->abort_write(rec_off);
            queue_->metrics().inc_append_errors(ws);
            return next_res.status();
        }
        const uint64_t next_off = next_res.value();
        const bool after_seq_cst = false;
#endif

        state_->excl_prev_offset = rec_off;
        state_->excl_offset = next_off;
        state_->excl_next_sequence = committed_seq + 1;

        queue_->control().store_tail_hints(
            state_->excl_segment_id, next_off, committed_seq + 1, rec_off);
        if (state_->excl_segment_id == 0) {
            queue_->maybe_wake_preheater_on_seg0(next_off);
        }

        if (is_fsync_every) [[unlikely]] {
            auto s = seg->sync_data();
            if (!s.ok()) {
                queue_->metrics().inc_append_errors(ws);
                return Status::Error(ErrorCode::OutcomeUnknown,
                                     "record committed to page cache but fdatasync failed: " +
                                         s.to_string(),
                                     s.sys_errno, OutcomeCertainty::Unknown);
            }
        }

        queue_->control().notify_waiters_if_needed(/*after_seq_cst_unlock=*/after_seq_cst);
        queue_->maybe_record_index_anchor_fast(
            *seg, committed_seq, rec_off, state_->cached_index, state_->cached_index_seg_id);
        state_->last_appended = committed_seq;
        queue_->metrics().inc_append_success(ws, payload.size());
        return committed_seq;
    }

    // Compute payload CRC32C OUTSIDE the write lock using inline <=64B / VPCLMULQDQ fast path!
    const uint32_t precomputed_crc =
        use_crc ? detail::crc32c_inline(payload.data(), payload.size()) : 0U;

#if !CHRONICLEPULSE_ENABLE_FAULT_INJECTION
    const bool use_local_fc = (state_->fc_slot < detail::QueueImpl::kMaxFcSlots) &&
                              (queue_->active_appenders() > 1U);
    const size_t my_ipc_slot = queue_->ipc_fc_slot();
    const bool ipc_slot_ready =
        (my_ipc_slot < detail::kMaxIpcFcSlots) && queue_->ipc_fc_slot_activated();
    const bool has_ipc_peers = ipc_slot_ready && queue_->control().has_ipc_fc_peers(my_ipc_slot);
    const bool can_submit_ipc = has_ipc_peers && (payload.size() <= detail::kIpcFcMaxInlineBytes);

    bool pre_locked = false;

    auto finish_combined_peer = [&](Sequence committed_seq,
                                    SegmentId seg_id,
                                    uint64_t rec_off) -> Sequence {
        if (!state_->cached_segment || state_->cached_segment->segment_id() != seg_id) [[unlikely]] {
            auto seg_res = queue_->get_or_open_segment(seg_id, true);
            if (seg_res.ok()) {
                state_->cached_segment = seg_res.value();
            }
        }
        if (state_->cached_segment && state_->cached_segment->segment_id() == seg_id) [[likely]] {
            queue_->maybe_record_index_anchor_fast(
                *state_->cached_segment, committed_seq, rec_off,
                state_->cached_index, state_->cached_index_seg_id);
        }
        state_->last_appended = committed_seq;
        queue_->metrics().inc_append_success(ws, payload.size());
        return committed_seq;
    };

    // =========================================================================
    // Level-1 (Intra-Process) & Level-2 (Cross-Process SHM) Flat Combining Wait
    // =========================================================================
    if (use_local_fc || can_submit_ipc) {
        int sys_err = 0;
        const ErrorCode try_ec = queue_->try_acquire_write_lock_fast(pre_locked, sys_err);
        if (try_ec != ErrorCode::Ok) [[unlikely]] {
            queue_->metrics().inc_append_errors(ws);
            return queue_->status_from_lock_error(try_ec, sys_err);
        }

        if (!pre_locked) {
            if (use_local_fc) {
                // Level-1 In-Process zero-copy combining slot
                auto& my_slot = queue_->fc_slot(state_->fc_slot);
                my_slot.payload_data = payload.data();
                my_slot.payload_len = payload.size();
                my_slot.precomputed_crc = precomputed_crc;
                my_slot.sync_errno = 0;
                my_slot.state.store(static_cast<uint32_t>(detail::FcSlotState::Pending),
                                    std::memory_order_release);

                const auto* st_ptr = reinterpret_cast<const uint32_t*>(&my_slot.state);
                for (int spin = 0; spin < 256; ++spin) {
                    const uint32_t st = my_slot.state.load(std::memory_order_acquire);
                    if (st == static_cast<uint32_t>(detail::FcSlotState::Done)) [[likely]] {
                        const Sequence cseq = my_slot.result_seq;
                        const SegmentId cseg = my_slot.result_seg_id;
                        const uint64_t coff = my_slot.result_offset;
                        my_slot.state.store(static_cast<uint32_t>(detail::FcSlotState::Idle),
                                            std::memory_order_relaxed);
                        return finish_combined_peer(cseq, cseg, coff);
                    }
                    if (st == static_cast<uint32_t>(detail::FcSlotState::SyncError)) [[unlikely]] {
                        const int serr = my_slot.sync_errno;
                        my_slot.state.store(static_cast<uint32_t>(detail::FcSlotState::Idle),
                                            std::memory_order_relaxed);
                        queue_->metrics().inc_append_errors(ws);
                        return Status::Error(ErrorCode::OutcomeUnknown,
                                             "combined record committed to page cache but fdatasync failed",
                                             serr, OutcomeCertainty::Unknown);
                    }
                    if (st == static_cast<uint32_t>(detail::FcSlotState::Fallback)) [[unlikely]] {
                        my_slot.state.store(static_cast<uint32_t>(detail::FcSlotState::Idle),
                                            std::memory_order_relaxed);
                        break;
                    }
                    // Poll lock word only every 32 spins to avoid MESI S-state interference on Combiner!
                    if (st == static_cast<uint32_t>(detail::FcSlotState::Pending) &&
                        ((spin & 31) == 31) && !queue_->control().is_lock_busy_hint()) {
                        uint32_t expected = static_cast<uint32_t>(detail::FcSlotState::Pending);
                        if (my_slot.state.compare_exchange_strong(
                                expected, static_cast<uint32_t>(detail::FcSlotState::Idle),
                                std::memory_order_acq_rel, std::memory_order_acquire)) {
                            const ErrorCode retry_ec =
                                queue_->try_acquire_write_lock_fast(pre_locked, sys_err);
                            if (retry_ec != ErrorCode::Ok) [[unlikely]] {
                                queue_->metrics().inc_append_errors(ws);
                                return queue_->status_from_lock_error(retry_ec, sys_err);
                            }
                            break;
                        }
                        continue;
                    }
                    fc_wait_step(st_ptr, st, spin);
                }

                // Withdraw Pending request safely before leaving stack frame
                uint32_t cur_st = my_slot.state.load(std::memory_order_acquire);
                if (cur_st != static_cast<uint32_t>(detail::FcSlotState::Idle)) {
                    uint32_t expected = static_cast<uint32_t>(detail::FcSlotState::Pending);
                    if (!my_slot.state.compare_exchange_strong(
                            expected, static_cast<uint32_t>(detail::FcSlotState::Idle),
                            std::memory_order_acq_rel, std::memory_order_acquire)) {
                        while ((expected = my_slot.state.load(std::memory_order_acquire)) ==
                               static_cast<uint32_t>(detail::FcSlotState::Claimed)) {
                            fc_pause();
                        }
                        const Sequence cseq = my_slot.result_seq;
                        const SegmentId cseg = my_slot.result_seg_id;
                        const uint64_t coff = my_slot.result_offset;
                        const int serr = my_slot.sync_errno;
                        my_slot.state.store(static_cast<uint32_t>(detail::FcSlotState::Idle),
                                            std::memory_order_relaxed);
                        if (expected == static_cast<uint32_t>(detail::FcSlotState::Done)) {
                            return finish_combined_peer(cseq, cseg, coff);
                        }
                        if (expected == static_cast<uint32_t>(detail::FcSlotState::SyncError)) {
                            queue_->metrics().inc_append_errors(ws);
                            return Status::Error(ErrorCode::OutcomeUnknown,
                                                 "combined record committed to page cache but fdatasync failed",
                                                 serr, OutcomeCertainty::Unknown);
                        }
                    }
                }
            } else if (can_submit_ipc && queue_->try_acquire_local_ipc_slot()) {
                // Level-2 Cross-Process SHM Flat Combining inside control.shm
                detail::ControlBlock* cb = queue_->control().mutable_block();
                auto& ipc_slot = cb->ipc_fc_slots[my_ipc_slot];
                auto st_ref = std::atomic_ref<uint32_t>(ipc_slot.state);

                detail::copy_payload_fast(ipc_slot.payload, payload.data(), payload.size());
                ipc_slot.payload_len = static_cast<uint32_t>(payload.size());
                ipc_slot.precomputed_crc = precomputed_crc;
                ipc_slot.flags = (use_crc ? detail::kIpcFcFlagUseCrc : 0U) |
                                 (is_fsync_every ? detail::kIpcFcFlagFsyncEveryRecord : 0U);
                ipc_slot.sync_errno = 0;
                ipc_slot.req_gen += 1U;
                std::atomic_ref<uint64_t>(ipc_slot.result_seq)
                    .store(kInvalidSequence, std::memory_order_relaxed);
                st_ref.store(static_cast<uint32_t>(detail::IpcFcState::Pending),
                             std::memory_order_release);

                bool ipc_completed = false;
                bool ipc_sync_failed = false;
                int ipc_sync_errno = 0;
                Sequence cseq = kInvalidSequence;
                SegmentId cseg = 0;
                uint64_t coff = 0;

                for (int spin = 0; spin < 256; ++spin) {
                    const uint32_t st = st_ref.load(std::memory_order_acquire);
                    if (st == static_cast<uint32_t>(detail::IpcFcState::Done)) [[likely]] {
                        cseq = ipc_slot.result_seq;
                        cseg = ipc_slot.result_seg_id;
                        coff = ipc_slot.result_offset;
                        st_ref.store(static_cast<uint32_t>(detail::IpcFcState::Idle),
                                     std::memory_order_relaxed);
                        ipc_completed = true;
                        break;
                    }
                    if (st == static_cast<uint32_t>(detail::IpcFcState::SyncError)) [[unlikely]] {
                        ipc_sync_errno = ipc_slot.sync_errno;
                        st_ref.store(static_cast<uint32_t>(detail::IpcFcState::Idle),
                                     std::memory_order_relaxed);
                        ipc_sync_failed = true;
                        break;
                    }
                    if (st == static_cast<uint32_t>(detail::IpcFcState::Fallback)) [[unlikely]] {
                        st_ref.store(static_cast<uint32_t>(detail::IpcFcState::Idle),
                                     std::memory_order_relaxed);
                        break;
                    }
                    if (st == static_cast<uint32_t>(detail::IpcFcState::Pending) &&
                        ((spin & 31) == 31) && !queue_->control().is_lock_busy_hint()) {
                        uint32_t expected = static_cast<uint32_t>(detail::IpcFcState::Pending);
                        if (st_ref.compare_exchange_strong(
                                expected, static_cast<uint32_t>(detail::IpcFcState::Idle),
                                std::memory_order_acq_rel, std::memory_order_acquire)) {
                            const ErrorCode retry_ec =
                                queue_->try_acquire_write_lock_fast(pre_locked, sys_err);
                            if (retry_ec != ErrorCode::Ok) [[unlikely]] {
                                queue_->release_local_ipc_slot();
                                queue_->metrics().inc_append_errors(ws);
                                return queue_->status_from_lock_error(retry_ec, sys_err);
                            }
                            break;
                        }
                        continue;
                    }
                    fc_wait_step(&ipc_slot.state, st, spin);
                }

                if (!ipc_completed && !ipc_sync_failed) {
                    const uint32_t cur_st = st_ref.load(std::memory_order_acquire);
                    if (cur_st != static_cast<uint32_t>(detail::IpcFcState::Idle)) {
                        uint32_t expected = static_cast<uint32_t>(detail::IpcFcState::Pending);
                        if (!st_ref.compare_exchange_strong(
                                expected, static_cast<uint32_t>(detail::IpcFcState::Idle),
                                std::memory_order_acq_rel, std::memory_order_acquire)) {
                            // If Combiner claimed our slot, spin briefly; if still Claimed (e.g.,
                            // Combiner preempted or SIGKILLed), acquire write_mutex which guarantees
                            // either live Combiner finishes OR EOWNERDEAD 3-case recovery resolves it!
                            if (expected == static_cast<uint32_t>(detail::IpcFcState::Claimed)) {
                                for (int w = 0; w < 64; ++w) {
                                    expected = st_ref.load(std::memory_order_acquire);
                                    if (expected != static_cast<uint32_t>(detail::IpcFcState::Claimed)) {
                                        break;
                                    }
                                    fc_pause();
                                }
                                if (expected == static_cast<uint32_t>(detail::IpcFcState::Claimed)) {
                                    const ErrorCode lock_ec = queue_->acquire_write_lock_fast(sys_err);
                                    if (lock_ec != ErrorCode::Ok) [[unlikely]] {
                                        queue_->release_local_ipc_slot();
                                        queue_->metrics().inc_append_errors(ws);
                                        return queue_->status_from_lock_error(lock_ec, sys_err);
                                    }
                                    pre_locked = true;
                                    expected = st_ref.load(std::memory_order_acquire);
                                }
                            }
                            if (expected == static_cast<uint32_t>(detail::IpcFcState::Done)) {
                                cseq = ipc_slot.result_seq;
                                cseg = ipc_slot.result_seg_id;
                                coff = ipc_slot.result_offset;
                                st_ref.store(static_cast<uint32_t>(detail::IpcFcState::Idle),
                                             std::memory_order_relaxed);
                                ipc_completed = true;
                                if (pre_locked) {
                                    queue_->release_write_lock();
                                    queue_->control().notify_waiters_if_needed(/*after_seq_cst_unlock=*/true);
                                    pre_locked = false;
                                }
                            } else if (expected == static_cast<uint32_t>(detail::IpcFcState::SyncError)) {
                                ipc_sync_errno = ipc_slot.sync_errno;
                                st_ref.store(static_cast<uint32_t>(detail::IpcFcState::Idle),
                                             std::memory_order_relaxed);
                                ipc_sync_failed = true;
                                if (pre_locked) {
                                    queue_->release_write_lock();
                                    queue_->control().notify_waiters_if_needed(/*after_seq_cst_unlock=*/true);
                                    pre_locked = false;
                                }
                            } else {
                                // Fallback (or unexpected Idle): reset to Idle and write directly
                                st_ref.store(static_cast<uint32_t>(detail::IpcFcState::Idle),
                                             std::memory_order_relaxed);
                            }
                        }
                    }
                }

                queue_->release_local_ipc_slot();
                if (ipc_completed) [[likely]] {
                    return finish_combined_peer(cseq, cseg, coff);
                }
                if (ipc_sync_failed) [[unlikely]] {
                    queue_->metrics().inc_append_errors(ws);
                    return Status::Error(ErrorCode::OutcomeUnknown,
                                         "IPC combined record committed to page cache but fdatasync failed",
                                         ipc_sync_errno, OutcomeCertainty::Unknown);
                }
            }
        }
    }

    if (!pre_locked) {
        int sys_err = 0;
        const ErrorCode lock_ec = queue_->acquire_write_lock_fast(sys_err);
        if (lock_ec != ErrorCode::Ok) [[unlikely]] {
            queue_->metrics().inc_append_errors(ws);
            return queue_->status_from_lock_error(lock_ec, sys_err);
        }
    }

    // Lazily activate our leased IPC-FC slot on the very first write_mutex acquisition!
    if (my_ipc_slot < detail::kMaxIpcFcSlots && !ipc_slot_ready) [[unlikely]] {
        queue_->activate_ipc_fc_slot_locked();
    }

    // Zero-refcount fast tail resolution (0 shared_ptr ops on steady state!)
    detail::TailCursor cur{};
    if (!queue_->current_tail_fast_locked(state_->cached_segment, cur)) [[unlikely]] {
        auto resolved = queue_->resolve_tail_slow_locked(state_->cached_segment);
        if (!resolved) [[unlikely]] {
            queue_->release_write_lock();
            queue_->metrics().inc_append_errors(ws);
            return resolved.status();
        }
        cur = resolved.value();
    }

    if (cur.next_sequence == kInvalidSequence) [[unlikely]] {
        queue_->release_write_lock();
        queue_->metrics().inc_append_errors(ws);
        return Status::Error(ErrorCode::SequenceExhausted, "64-bit sequence space exhausted");
    }

    if (!cur.segment->can_fit_record_fast(cur.offset, total)) [[unlikely]] {
        auto rolled = queue_->roll_segment_locked(cur, state_->cached_segment);
        if (!rolled) [[unlikely]] {
            queue_->release_write_lock();
            queue_->metrics().inc_append_errors(ws);
            return rolled.status();
        }
        cur = rolled.value();
    }

    const Sequence committed_seq = cur.next_sequence;
    const uint64_t rec_off = cur.offset;
    const uint64_t next_off = detail::Segment::write_and_commit_unchecked(
        cur.segment_base, rec_off, committed_seq, payload.data(), payload.size(),
        padded, total, use_crc, precomputed_crc);

    const bool sweep_ipc_now =
        (my_ipc_slot < detail::kMaxIpcFcSlots) && queue_->control().has_ipc_fc_peers(my_ipc_slot);
    if (use_local_fc || sweep_ipc_now) {
        cur.prev_record_offset = rec_off;
        cur.offset = next_off;
        cur.next_sequence = committed_seq + 1;
        auto sweep_out = run_combiner_sweep_and_unlock(
            *queue_, *state_, cur, use_local_fc, sweep_ipc_now, my_ipc_slot, is_fsync_every);
        if (sweep_out.self_sync_failed) [[unlikely]] {
            queue_->metrics().inc_append_errors(ws);
            return Status::Error(ErrorCode::OutcomeUnknown,
                                 "record committed to page cache but fdatasync failed",
                                 sweep_out.self_sync_errno, OutcomeCertainty::Unknown);
        }
        queue_->maybe_record_index_anchor_fast(
            *cur.segment, committed_seq, rec_off,
            state_->cached_index, state_->cached_index_seg_id);
        state_->last_appended = committed_seq;
        queue_->metrics().inc_append_success(ws, payload.size());
        return committed_seq;
    }

    // Sole-writer fast exit (ZERO FC scan, ZERO shared_ptr copy, ZERO DIVQ!)
    queue_->control().store_tail_hints(cur.segment_id, next_off, committed_seq + 1, rec_off);
    if (cur.segment_id == 0) {
        queue_->maybe_wake_preheater_on_seg0(next_off);
    }

    if (is_fsync_every) [[unlikely]] {
        auto s = cur.segment->sync_data();
        if (!s.ok()) {
            queue_->release_write_lock();
            queue_->metrics().inc_append_errors(ws);
            return Status::Error(ErrorCode::OutcomeUnknown,
                                 "record committed to page cache but fdatasync failed: " +
                                     s.to_string(),
                                 s.sys_errno, OutcomeCertainty::Unknown);
        }
    }

    queue_->release_write_lock();
    queue_->control().notify_waiters_if_needed(/*after_seq_cst_unlock=*/true);

    queue_->maybe_record_index_anchor_fast(
        *cur.segment, committed_seq, rec_off,
        state_->cached_index, state_->cached_index_seg_id);
    state_->last_appended = committed_seq;
    queue_->metrics().inc_append_success(ws, payload.size());
    return committed_seq;
#else
    auto lock_st = queue_->acquire_write_lock_and_recover();
    if (!lock_st.ok()) [[unlikely]] {
        queue_->metrics().inc_append_errors(ws);
        return lock_st;
    }

    bool lock_held = true;
    auto unlock_if_held = [&]() noexcept {
        if (lock_held) {
            queue_->release_write_lock();
            lock_held = false;
        }
    };

    auto tail_res = queue_->current_tail_locked(state_->cached_segment);
    if (!tail_res) [[unlikely]] {
        unlock_if_held();
        queue_->metrics().inc_append_errors(ws);
        return tail_res.status();
    }
    detail::TailLocation tail = std::move(tail_res.value());

    if (tail.next_sequence == kInvalidSequence) [[unlikely]] {
        unlock_if_held();
        queue_->metrics().inc_append_errors(ws);
        return Status::Error(ErrorCode::SequenceExhausted, "64-bit sequence space exhausted");
    }

    auto ready_res = queue_->ensure_space_for_record_locked(tail, payload.size());
    if (!ready_res) [[unlikely]] {
        unlock_if_held();
        queue_->metrics().inc_append_errors(ws);
        return ready_res.status();
    }
    tail = std::move(ready_res.value());

    auto next_off_res = tail.segment->write_and_commit(
        tail.offset, tail.next_sequence, payload, queue_->config().checksum_mode,
        precomputed_crc, use_crc);
    if (!next_off_res) [[unlikely]] {
        tail.segment->abort_write(tail.offset);
        unlock_if_held();
        queue_->metrics().inc_append_errors(ws);
        return next_off_res.status();
    }

    const Sequence committed_seq = tail.next_sequence;
    const uint64_t next_offset = next_off_res.value();

    {
        auto fp = fault::trigger_fault_point(fault::FaultPoint::WriteAfterCommitBeforeHint);
        if (!fp.ok()) {
            unlock_if_held();
            return fp;
        }
    }

    queue_->control().store_tail_hints(tail.segment_id, next_offset,
                                       committed_seq + 1, tail.offset);
    if (tail.segment_id == 0) {
        queue_->maybe_wake_preheater_on_seg0(next_offset);
    }

    if (tail.segment_id > 0 && tail.offset == kSegmentHeaderSize) [[unlikely]] {
        auto fp = fault::trigger_fault_point(fault::FaultPoint::RollAfterFirstRecordInNewSeg);
        if (!fp.ok()) {
            unlock_if_held();
            return fp;
        }
    }

    if (is_fsync_every) [[unlikely]] {
        auto s = tail.segment->sync_data();
        if (!s.ok()) {
            unlock_if_held();
            queue_->metrics().inc_append_errors(ws);
            return Status::Error(ErrorCode::OutcomeUnknown,
                                 "record committed to page cache but fdatasync failed: " +
                                     s.to_string(),
                                 s.sys_errno, OutcomeCertainty::Unknown);
        }
    }

    {
        auto fp = fault::trigger_fault_point(fault::FaultPoint::WriteAfterHintBeforeReturn);
        if (!fp.ok()) {
            unlock_if_held();
            return fp;
        }
    }

    unlock_if_held();
    queue_->control().notify_waiters_if_needed(/*after_seq_cst_unlock=*/true);

    queue_->maybe_record_index_anchor_fast(
        *tail.segment, committed_seq, tail.offset,
        state_->cached_index, state_->cached_index_seg_id);

    state_->last_appended = committed_seq;
    state_->cached_segment = tail.segment;
    queue_->metrics().inc_append_success(ws, payload.size());
    return committed_seq;
#endif
}

Result<WriteReservation> Appender::reserve(size_t payload_size) {
    if (!valid()) {
        return Status::Error(ErrorCode::InvalidArgument, "appender is not valid");
    }
    const size_t ws = state_->metrics_stripe;
    queue_->metrics().inc_append_calls(ws);

    if (state_->has_active_reservation) {
        queue_->metrics().inc_append_errors(ws);
        return Status::Error(ErrorCode::ActiveReservation,
                             "cannot nest reserve() on the same Appender");
    }

    const uint64_t max_len = queue_->config().max_message_size;
    uint64_t padded = 0;
    uint64_t total = 0;
    if (payload_size > max_len ||
        !detail::record_total_size_checked(payload_size, padded, total)) {
        queue_->metrics().inc_append_errors(ws);
        return Status::Error(ErrorCode::MessageTooLarge,
                             "reserved size exceeds max_message_size");
    }

    bool acquired_lock = false;
    if (!state_->is_exclusive) {
        auto lock_st = queue_->acquire_write_lock_and_recover();
        if (!lock_st.ok()) {
            queue_->metrics().inc_append_errors(ws);
            return lock_st;
        }
        acquired_lock = true;
    } else if (queue_->control().is_corrupted()) {
        queue_->metrics().inc_append_errors(ws);
        return Status::Error(ErrorCode::CorruptedData,
                             "queue is marked corrupted; writes disabled");
    }

    auto tail_res = queue_->current_tail_locked(state_->cached_segment);
    if (!tail_res) {
        if (acquired_lock) {
            queue_->release_write_lock();
        }
        queue_->metrics().inc_append_errors(ws);
        return tail_res.status();
    }
    detail::TailLocation tail = std::move(tail_res.value());
    if (tail.next_sequence == kInvalidSequence) {
        if (acquired_lock) {
            queue_->release_write_lock();
        }
        queue_->metrics().inc_append_errors(ws);
        return Status::Error(ErrorCode::SequenceExhausted, "sequence space exhausted");
    }

    auto ready_res = queue_->ensure_space_for_record_locked(tail, payload_size);
    if (!ready_res) {
        if (acquired_lock) {
            queue_->release_write_lock();
        }
        queue_->metrics().inc_append_errors(ws);
        return ready_res.status();
    }
    tail = std::move(ready_res.value());
    if (state_->is_exclusive) {
        state_->excl_segment_id = tail.segment_id;
        state_->excl_offset = tail.offset;
        state_->excl_next_sequence = tail.next_sequence;
        state_->excl_prev_offset = tail.prev_record_offset;
        state_->excl_tail_loaded = true;
        if (state_->cached_segment.get() != tail.segment.get()) {
            state_->cached_segment = tail.segment;
        }
    }

    MutableByteSpan buf = tail.segment->begin_in_place_write(tail.offset, payload_size);

    WriteReservation res;
    res.queue_ = queue_;
    res.appender_state_ = state_;
    res.segment_ = tail.segment;
    res.record_offset_ = tail.offset;
    res.sequence_ = tail.next_sequence;
    res.buffer_ = buf;
    res.lock_held_ = acquired_lock;
    res.active_ = true;
    state_->has_active_reservation = true;
    return res;
}

#if CHRONICLEPULSE_ENABLE_BATCH
BatchResult Appender::append_batch(std::span<const ByteSpan> payloads,
                                   const BatchOptions& options) {
    BatchResult out;
    if (!valid()) [[unlikely]] {
        out.status = Status::Error(ErrorCode::InvalidArgument, "appender is not valid");
        return out;
    }
    if (state_->has_active_reservation) [[unlikely]] {
        out.status = Status::Error(ErrorCode::ActiveReservation,
                                   "cannot append_batch while WriteReservation is active");
        return out;
    }
    if (options.max_messages == 0) [[unlikely]] {
        out.status = Status::Error(ErrorCode::InvalidArgument, "max_messages must be >= 1");
        return out;
    }
    if (payloads.empty()) [[unlikely]] {
        out.status = Status::Ok();
        return out;
    }

    // Validate batch bounds, accumulate exact on-disk size, and precompute CRCs OUTSIDE lock.
    const size_t limit = std::min(payloads.size(), options.max_messages);
    const uint64_t max_len = queue_->config().max_message_size;
    const bool use_crc = (queue_->config().checksum_mode == ChecksumMode::Crc32c);
    const bool is_fsync_every = (queue_->config().sync_mode == SyncMode::FsyncEveryRecord);
    const size_t ws = state_->metrics_stripe;

    const bool precompute_crcs_now = use_crc && !state_->is_exclusive;
    std::array<uint32_t, 64> stack_crcs{};
    std::vector<uint32_t> heap_crcs;
    uint32_t* crcs_ptr = stack_crcs.data();
    if (precompute_crcs_now && limit > stack_crcs.size()) {
        heap_crcs.resize(limit);
        crcs_ptr = heap_crcs.data();
    }

    size_t valid_count = 0;
    size_t total_payload_bytes = 0;
    [[maybe_unused]] uint64_t total_disk_bytes = 0;
    [[maybe_unused]] bool has_invalid_item = false;
    bool crcs_precomputed = precompute_crcs_now;

    for (size_t i = 0; i < limit; ++i) {
        const size_t plen = payloads[i].size();
        if (i > 0 && total_payload_bytes + plen > options.max_bytes) {
            break;
        }
        uint64_t padded = 0;
        uint64_t total = 0;
        if (plen > max_len || !detail::record_total_size_checked(plen, padded, total)) {
            has_invalid_item = true;
            break;
        }
        total_payload_bytes += plen;
        total_disk_bytes += total;
        if (precompute_crcs_now) {
            crcs_ptr[i] = detail::crc32c_inline(payloads[i].data(), plen);
        }
        valid_count = i + 1;
    }

#if !CHRONICLEPULSE_ENABLE_FAULT_INJECTION
    auto account_batch_metrics = [&](size_t count, size_t bytes) noexcept {
        for (size_t i = 0; i < count; ++i) {
            queue_->metrics().inc_append_calls(ws);
        }
        queue_->metrics().inc_append_batch_success(ws, count, bytes);
    };

    // =========================================================================
    // Fast Path A: ExclusiveAppender batch (ZERO mutex, fused copy+CRC, 1 XCHG!)
    // =========================================================================
    if (state_->is_exclusive && !has_invalid_item && valid_count > 0) [[unlikely]] {
        if (queue_->control().is_corrupted()) [[unlikely]] {
            out.status = Status::Error(ErrorCode::CorruptedData,
                                       "queue is marked corrupted; writes disabled");
            return out;
        }
        if (!state_->excl_tail_loaded || !state_->cached_segment ||
            state_->cached_segment->segment_id() != state_->excl_segment_id) [[unlikely]] {
            auto resolved = queue_->resolve_tail_slow_locked(state_->cached_segment);
            if (!resolved) [[unlikely]] {
                out.status = resolved.status();
                return out;
            }
            const auto& r = resolved.value();
            state_->excl_segment_id = r.segment_id;
            state_->excl_offset = r.offset;
            state_->excl_next_sequence = r.next_sequence;
            state_->excl_prev_offset = r.prev_record_offset;
            state_->excl_tail_loaded = true;
        }

        detail::Segment* seg = state_->cached_segment.get();
        if (state_->excl_next_sequence != kInvalidSequence &&
            (kInvalidSequence - state_->excl_next_sequence) >= valid_count &&
            seg->can_fit_record_fast(state_->excl_offset, total_disk_bytes)) [[likely]] {
            uint8_t* const base = seg->mutable_data();
            const Sequence first_seq = state_->excl_next_sequence;
            const uint64_t first_off = state_->excl_offset;
            uint64_t cur_off = first_off;
            Sequence cur_seq = first_seq;
            uint64_t prev_off = state_->excl_prev_offset;

            for (size_t i = 0; i < valid_count; ++i) {
                const size_t plen = payloads[i].size();
                const uint64_t padded = (plen + 7ULL) & ~7ULL;
                const uint64_t total = kRecordHeaderSize + padded;
                const bool is_last = (i + 1 == valid_count);
                const uint64_t next_off = detail::Segment::write_and_commit_exclusive_unchecked(
                    base, cur_off, cur_seq, payloads[i].data(), plen,
                    padded, total, use_crc, /*seq_cst_commit=*/is_last);
                prev_off = cur_off;
                cur_off = next_off;
                cur_seq += 1;
            }

            state_->excl_prev_offset = prev_off;
            state_->excl_offset = cur_off;
            state_->excl_next_sequence = cur_seq;
            queue_->control().store_tail_hints(state_->excl_segment_id, cur_off, cur_seq, prev_off);
            if (state_->excl_segment_id == 0) {
                queue_->maybe_wake_preheater_on_seg0(cur_off);
            }
            if (is_fsync_every) [[unlikely]] {
                auto s = seg->sync_data();
                if (!s.ok()) {
                    out.first_sequence = first_seq;
                    out.committed_count = valid_count;
                    out.status = Status::Error(ErrorCode::OutcomeUnknown,
                                               "batch committed to page cache but fdatasync failed",
                                               s.sys_errno, OutcomeCertainty::Unknown);
                    account_batch_metrics(valid_count, total_payload_bytes);
                    return out;
                }
            }
            queue_->control().notify_waiters_if_needed(/*after_seq_cst_unlock=*/true);
            record_batch_index_anchors(*queue_, *seg, first_seq, first_off, payloads, valid_count,
                                       state_->cached_index, state_->cached_index_seg_id);
            state_->last_appended = cur_seq - 1;
            account_batch_metrics(valid_count, total_payload_bytes);
            out.first_sequence = first_seq;
            out.committed_count = valid_count;
            out.status = Status::Ok();
            return out;
        }
        // Segment roll / exhaustion fallback on exclusive appender: precompute CRCs for slow loop
        if (use_crc) {
            if (limit > stack_crcs.size()) {
                heap_crcs.resize(limit);
                crcs_ptr = heap_crcs.data();
            }
            for (size_t i = 0; i < valid_count; ++i) {
                crcs_ptr[i] = detail::crc32c_inline(payloads[i].data(), payloads[i].size());
            }
            crcs_precomputed = true;
        }
    }

    // =========================================================================
    // Fast Path B: Normal Multi-Writer Batch Flat Combining + Unchecked Loop
    // =========================================================================
    if (!state_->is_exclusive && !has_invalid_item && valid_count > 0) [[likely]] {
        const bool use_local_fc = (state_->fc_slot < detail::QueueImpl::kMaxFcSlots) &&
                                  (queue_->active_appenders() > 1U);
        const size_t my_ipc_slot = queue_->ipc_fc_slot();
        const bool ipc_slot_ready =
            (my_ipc_slot < detail::kMaxIpcFcSlots) && queue_->ipc_fc_slot_activated();
        bool pre_locked = false;

        auto finish_combined_batch = [&](Sequence first_seq,
                                         SegmentId seg_id,
                                         uint64_t first_off,
                                         size_t count) -> BatchResult {
            if (!state_->cached_segment || state_->cached_segment->segment_id() != seg_id) [[unlikely]] {
                auto seg_res = queue_->get_or_open_segment(seg_id, true);
                if (seg_res.ok()) {
                    state_->cached_segment = seg_res.value();
                }
            }
            if (state_->cached_segment && state_->cached_segment->segment_id() == seg_id) [[likely]] {
                record_batch_index_anchors(*queue_, *state_->cached_segment, first_seq, first_off,
                                           payloads, count, state_->cached_index,
                                           state_->cached_index_seg_id);
            }
            state_->last_appended = first_seq + count - 1;
            account_batch_metrics(count, total_payload_bytes);
            BatchResult r;
            r.first_sequence = first_seq;
            r.committed_count = count;
            r.status = Status::Ok();
            return r;
        };

        if (use_local_fc) {
            int sys_err = 0;
            const ErrorCode try_ec = queue_->try_acquire_write_lock_fast(pre_locked, sys_err);
            if (try_ec != ErrorCode::Ok) [[unlikely]] {
                out.status = queue_->status_from_lock_error(try_ec, sys_err);
                return out;
            }
            if (!pre_locked) {
                auto& my_slot = queue_->fc_slot(state_->fc_slot);
                my_slot.batch_payloads = payloads.data();
                my_slot.batch_crcs = crcs_ptr;
                my_slot.batch_count = valid_count;
                my_slot.batch_total_disk_bytes = total_disk_bytes;
                my_slot.sync_errno = 0;
                my_slot.state.store(static_cast<uint32_t>(detail::FcSlotState::PendingBatch),
                                    std::memory_order_release);

                const auto* st_ptr = reinterpret_cast<const uint32_t*>(&my_slot.state);
                for (int spin = 0; spin < 512; ++spin) {
                    const uint32_t st = my_slot.state.load(std::memory_order_acquire);
                    if (st == static_cast<uint32_t>(detail::FcSlotState::Done)) [[likely]] {
                        const Sequence fseq = my_slot.result_seq;
                        const SegmentId fseg = my_slot.result_seg_id;
                        const uint64_t foff = my_slot.result_offset;
                        const size_t fcnt = my_slot.result_count;
                        my_slot.state.store(static_cast<uint32_t>(detail::FcSlotState::Idle),
                                            std::memory_order_relaxed);
                        return finish_combined_batch(fseq, fseg, foff, fcnt);
                    }
                    if (st == static_cast<uint32_t>(detail::FcSlotState::SyncError)) [[unlikely]] {
                        const Sequence fseq = my_slot.result_seq;
                        const size_t fcnt = my_slot.result_count;
                        const int serr = my_slot.sync_errno;
                        my_slot.state.store(static_cast<uint32_t>(detail::FcSlotState::Idle),
                                            std::memory_order_relaxed);
                        out.first_sequence = fseq;
                        out.committed_count = fcnt;
                        out.status = Status::Error(
                            ErrorCode::OutcomeUnknown,
                            "combined batch committed to page cache but fdatasync failed",
                            serr, OutcomeCertainty::Unknown);
                        return out;
                    }
                    if (st == static_cast<uint32_t>(detail::FcSlotState::Fallback)) [[unlikely]] {
                        my_slot.state.store(static_cast<uint32_t>(detail::FcSlotState::Idle),
                                            std::memory_order_relaxed);
                        break;
                    }
                    if (st == static_cast<uint32_t>(detail::FcSlotState::PendingBatch) &&
                        ((spin & 31) == 31) && !queue_->control().is_lock_busy_hint()) {
                        uint32_t expected =
                            static_cast<uint32_t>(detail::FcSlotState::PendingBatch);
                        if (my_slot.state.compare_exchange_strong(
                                expected, static_cast<uint32_t>(detail::FcSlotState::Idle),
                                std::memory_order_acq_rel, std::memory_order_acquire)) {
                            const ErrorCode retry_ec =
                                queue_->try_acquire_write_lock_fast(pre_locked, sys_err);
                            if (retry_ec != ErrorCode::Ok) [[unlikely]] {
                                out.status = queue_->status_from_lock_error(retry_ec, sys_err);
                                return out;
                            }
                            break;
                        }
                        continue;
                    }
                    fc_wait_step(st_ptr, st, spin);
                }

                // Withdraw PendingBatch safely before leaving stack frame
                uint32_t cur_st = my_slot.state.load(std::memory_order_acquire);
                if (cur_st != static_cast<uint32_t>(detail::FcSlotState::Idle)) {
                    uint32_t expected = static_cast<uint32_t>(detail::FcSlotState::PendingBatch);
                    if (!my_slot.state.compare_exchange_strong(
                            expected, static_cast<uint32_t>(detail::FcSlotState::Idle),
                            std::memory_order_acq_rel, std::memory_order_acquire)) {
                        while ((expected = my_slot.state.load(std::memory_order_acquire)) ==
                               static_cast<uint32_t>(detail::FcSlotState::Claimed)) {
                            fc_pause();
                        }
                        const Sequence fseq = my_slot.result_seq;
                        const SegmentId fseg = my_slot.result_seg_id;
                        const uint64_t foff = my_slot.result_offset;
                        const size_t fcnt = my_slot.result_count;
                        const int serr = my_slot.sync_errno;
                        my_slot.state.store(static_cast<uint32_t>(detail::FcSlotState::Idle),
                                            std::memory_order_relaxed);
                        if (expected == static_cast<uint32_t>(detail::FcSlotState::Done)) {
                            return finish_combined_batch(fseq, fseg, foff, fcnt);
                        }
                        if (expected == static_cast<uint32_t>(detail::FcSlotState::SyncError)) {
                            out.first_sequence = fseq;
                            out.committed_count = fcnt;
                            out.status = Status::Error(
                                ErrorCode::OutcomeUnknown,
                                "combined batch committed to page cache but fdatasync failed",
                                serr, OutcomeCertainty::Unknown);
                            return out;
                        }
                    }
                }
            }
        }

        if (!pre_locked) {
            int sys_err = 0;
            const ErrorCode lock_ec = queue_->acquire_write_lock_fast(sys_err);
            if (lock_ec != ErrorCode::Ok) [[unlikely]] {
                out.status = queue_->status_from_lock_error(lock_ec, sys_err);
                return out;
            }
        }

        if (my_ipc_slot < detail::kMaxIpcFcSlots && !ipc_slot_ready) [[unlikely]] {
            queue_->activate_ipc_fc_slot_locked();
        }

        detail::TailCursor cur{};
        if (!queue_->current_tail_fast_locked(state_->cached_segment, cur)) [[unlikely]] {
            auto resolved = queue_->resolve_tail_slow_locked(state_->cached_segment);
            if (!resolved) [[unlikely]] {
                queue_->release_write_lock();
                out.status = resolved.status();
                return out;
            }
            cur = resolved.value();
        }

        if (cur.next_sequence != kInvalidSequence &&
            (kInvalidSequence - cur.next_sequence) >= valid_count &&
            cur.segment->can_fit_record_fast(cur.offset, total_disk_bytes)) [[likely]] {
            const Sequence first_seq = cur.next_sequence;
            const uint64_t first_off = cur.offset;
            uint64_t cur_off = first_off;
            Sequence cur_seq = first_seq;
            uint64_t prev_off = cur.prev_record_offset;
            uint8_t* const base = cur.segment_base;

            for (size_t i = 0; i < valid_count; ++i) {
                const size_t plen = payloads[i].size();
                const uint64_t padded = (plen + 7ULL) & ~7ULL;
                const uint64_t total = kRecordHeaderSize + padded;
                const uint32_t pcrc = use_crc ? crcs_ptr[i] : 0U;
                const uint64_t next_off = detail::Segment::write_and_commit_unchecked(
                    base, cur_off, cur_seq, payloads[i].data(), plen,
                    padded, total, use_crc, pcrc);
                prev_off = cur_off;
                cur_off = next_off;
                cur_seq += 1;
            }

            const bool sweep_ipc_now = (my_ipc_slot < detail::kMaxIpcFcSlots) &&
                                       queue_->control().has_ipc_fc_peers(my_ipc_slot);
            if (use_local_fc || sweep_ipc_now) {
                cur.prev_record_offset = prev_off;
                cur.offset = cur_off;
                cur.next_sequence = cur_seq;
                auto sweep_out = run_combiner_sweep_and_unlock(
                    *queue_, *state_, cur, use_local_fc, sweep_ipc_now, my_ipc_slot, is_fsync_every);
                if (sweep_out.self_sync_failed) [[unlikely]] {
                    out.first_sequence = first_seq;
                    out.committed_count = valid_count;
                    out.status = Status::Error(
                        ErrorCode::OutcomeUnknown,
                        "batch committed to page cache but fdatasync failed",
                        sweep_out.self_sync_errno, OutcomeCertainty::Unknown);
                    account_batch_metrics(valid_count, total_payload_bytes);
                    return out;
                }
            } else {
                queue_->control().store_tail_hints(cur.segment_id, cur_off, cur_seq, prev_off);
                if (cur.segment_id == 0) {
                    queue_->maybe_wake_preheater_on_seg0(cur_off);
                }
                if (is_fsync_every) [[unlikely]] {
                    auto s = cur.segment->sync_data();
                    if (!s.ok()) {
                        queue_->release_write_lock();
                        out.first_sequence = first_seq;
                        out.committed_count = valid_count;
                        out.status = Status::Error(
                            ErrorCode::OutcomeUnknown,
                            "batch committed to page cache but fdatasync failed",
                            s.sys_errno, OutcomeCertainty::Unknown);
                        account_batch_metrics(valid_count, total_payload_bytes);
                        return out;
                    }
                }
                queue_->release_write_lock();
                queue_->control().notify_waiters_if_needed(/*after_seq_cst_unlock=*/true);
            }

            record_batch_index_anchors(*queue_, *cur.segment, first_seq, first_off, payloads,
                                       valid_count, state_->cached_index,
                                       state_->cached_index_seg_id);
            state_->last_appended = cur_seq - 1;
            account_batch_metrics(valid_count, total_payload_bytes);
            out.first_sequence = first_seq;
            out.committed_count = valid_count;
            out.status = Status::Ok();
            return out;
        }

        // Batch crosses segment boundary or hits sequence exhaustion: release lock and use per-item path.
        queue_->release_write_lock();
    }
#endif

    // Slow / Rolling / Error-Item / Fault-Injection Per-Item Batch Path
    bool acquired_lock = false;
    if (!state_->is_exclusive) {
        auto lock_st = queue_->acquire_write_lock_and_recover();
        if (!lock_st.ok()) {
            out.status = lock_st;
            return out;
        }
        acquired_lock = true;
    }

    auto tail_res = queue_->current_tail_locked(state_->cached_segment);
    if (!tail_res) {
        if (acquired_lock) {
            queue_->release_write_lock();
        }
        out.status = tail_res.status();
        return out;
    }
    detail::TailLocation tail = std::move(tail_res.value());

    size_t batch_bytes = 0;
    for (size_t i = 0; i < limit; ++i) {
        const ByteSpan payload = payloads[i];
        if (i > 0 && batch_bytes + payload.size() > options.max_bytes) {
            break;
        }
        queue_->metrics().inc_append_calls(ws);

        uint64_t padded = 0;
        uint64_t total = 0;
        if (payload.size() > max_len ||
            !detail::record_total_size_checked(payload.size(), padded, total)) {
            out.failed_index = i;
            out.status = Status::Error(ErrorCode::MessageTooLarge,
                                       "batch item exceeds max_message_size");
            queue_->metrics().inc_append_errors(ws);
            break;
        }
        if (tail.next_sequence == kInvalidSequence) {
            out.failed_index = i;
            out.status = Status::Error(ErrorCode::SequenceExhausted, "sequence space exhausted");
            queue_->metrics().inc_append_errors(ws);
            break;
        }

        auto ready_res = queue_->ensure_space_for_record_locked(tail, payload.size());
        if (!ready_res) {
            out.failed_index = i;
            out.status = ready_res.status();
            queue_->metrics().inc_append_errors(ws);
            break;
        }
        tail = std::move(ready_res.value());

        const bool has_pre_crc = crcs_precomputed && (i < valid_count);
        const uint32_t pre_crc = has_pre_crc ? crcs_ptr[i] : 0U;
        auto next_off_res = tail.segment->write_and_commit(
            tail.offset, tail.next_sequence, payload, queue_->config().checksum_mode,
            pre_crc, has_pre_crc);
        if (!next_off_res) {
            tail.segment->abort_write(tail.offset);
            out.failed_index = i;
            out.status = next_off_res.status();
            queue_->metrics().inc_append_errors(ws);
            break;
        }

        if (out.committed_count == 0) {
            out.first_sequence = tail.next_sequence;
        }
        ++out.committed_count;
        batch_bytes += payload.size();

        queue_->maybe_record_index_anchor_fast(
            *tail.segment, tail.next_sequence, tail.offset,
            state_->cached_index, state_->cached_index_seg_id);
        tail.prev_record_offset = tail.offset;
        tail.offset = next_off_res.value();
        tail.next_sequence += 1;

        state_->last_appended = tail.next_sequence - 1;
        if (state_->cached_segment.get() != tail.segment.get()) {
            state_->cached_segment = tail.segment;
        }
        queue_->metrics().inc_append_success(ws, payload.size());
    }

    if (out.committed_count > 0) {
        queue_->control().store_tail_hints(tail.segment_id, tail.offset,
                                           tail.next_sequence, tail.prev_record_offset);
        if (tail.segment_id == 0) {
            queue_->maybe_wake_preheater_on_seg0(tail.offset);
        }
        if (state_->is_exclusive) {
            state_->excl_segment_id = tail.segment_id;
            state_->excl_offset = tail.offset;
            state_->excl_next_sequence = tail.next_sequence;
            state_->excl_prev_offset = tail.prev_record_offset;
            state_->excl_tail_loaded = true;
        }
        if (is_fsync_every) {
            auto s = tail.segment->sync_data();
            if (!s.ok()) {
                out.status = Status::Error(ErrorCode::OutcomeUnknown,
                                           "batch committed to page cache but fdatasync failed",
                                           s.sys_errno, OutcomeCertainty::Unknown);
            }
        }
    }

    if (acquired_lock) {
        queue_->release_write_lock();
    }
    if (out.committed_count > 0) {
        queue_->control().notify_waiters_if_needed(/*after_seq_cst_unlock=*/acquired_lock);
    }
    return out;
}
#endif

std::optional<Sequence> Appender::last_appended_sequence() const noexcept {
    return state_ ? state_->last_appended : std::nullopt;
}

}  // namespace chroniclepulse
