#include "chroniclepulse/appender.hpp"
#include "core/queue_impl.hpp"
#include "recovery/fault_injection.hpp"
#include "storage/crc32c.hpp"

#include <array>
#include <bit>
#include <cstring>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#include <x86intrin.h>
#endif

namespace chroniclepulse {

namespace {

// Cold out-of-line error builders: eliminate std::string / std::to_string temporaries and
// stack canaries (`%fs:0x28`) from hot Appender::append() and Appender::append_batch() frames!
[[gnu::noinline, gnu::cold]] Status make_invalid_appender_status() {
    return Status::Error(ErrorCode::InvalidArgument, "appender is not valid");
}

[[gnu::noinline, gnu::cold]] Status make_active_reservation_status() {
    return Status::Error(ErrorCode::ActiveReservation,
                         "cannot append while a WriteReservation is active on this Appender");
}

[[gnu::noinline, gnu::cold]] Status make_msg_too_large_status(size_t len, uint64_t max_len) {
    return Status::Error(ErrorCode::MessageTooLarge,
                         "payload length " + std::to_string(len) +
                             " exceeds max_message_size " + std::to_string(max_len));
}

[[gnu::noinline, gnu::cold]] Status make_corrupted_status() {
    return Status::Error(ErrorCode::CorruptedData, "queue is marked corrupted; writes disabled");
}

[[gnu::noinline, gnu::cold]] Status make_seq_exhausted_status() {
    return Status::Error(ErrorCode::SequenceExhausted, "64-bit sequence space exhausted");
}

[[maybe_unused]] [[gnu::noinline, gnu::cold]] Status make_fsync_unknown_status(
    const char* msg, int sys_err) {
    return Status::Error(ErrorCode::OutcomeUnknown, msg, sys_err, OutcomeCertainty::Unknown);
}

[[gnu::noinline, gnu::cold]] Status make_fsync_unknown_detail_status(const char* prefix,
                                                                     const Status& s) {
    return Status::Error(ErrorCode::OutcomeUnknown, std::string(prefix) + s.to_string(),
                         s.sys_errno, OutcomeCertainty::Unknown);
}

// Direct Result<Sequence> cold builders: guaranteed copy-elision into caller's sret slot
// eliminates local Status/std::string temporaries and drops %fs:0x28 stack canary from append()!
[[gnu::noinline, gnu::cold]] Result<Sequence> make_invalid_appender_res() {
    return make_invalid_appender_status();
}

[[gnu::noinline, gnu::cold]] Result<Sequence> make_active_reservation_res() {
    return make_active_reservation_status();
}

[[gnu::noinline, gnu::cold]] Result<Sequence> make_msg_too_large_res(size_t len, uint64_t max_len) {
    return make_msg_too_large_status(len, max_len);
}

#if !CHRONICLEPULSE_ENABLE_FAULT_INJECTION

[[gnu::noinline, gnu::cold]] Status make_lock_error_status(const detail::QueueImpl& q,
                                                           ErrorCode ec,
                                                           int sys_err) {
    return q.status_from_lock_error(ec, sys_err);
}

[[gnu::noinline, gnu::cold]] Result<Sequence> make_lock_error_res(const detail::QueueImpl& q,
                                                                  ErrorCode ec,
                                                                  int sys_err) {
    return make_lock_error_status(q, ec, sys_err);
}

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
    // C0.1 (ctrl = 1) yields SMT bandwidth to Combiner/Readers after short pause phase.
    (void)_umwait(1U, __rdtsc() + 1500ULL);
}
#endif

inline void fc_wait_step(const uint32_t* state_ptr, uint32_t expected_state, int spin_iter) noexcept {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && !defined(__SANITIZE_THREAD__)
    // Empirically tuned threshold (64 pauses): avoids ~118ns C0.1 exit penalty during normal
    // ~250ns combiner sweeps while still yielding SMT on long waits / stalls.
    if (g_appender_has_waitpkg && spin_iter >= 64) {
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

[[gnu::noinline, gnu::cold]] void refresh_cached_segment_cold(detail::QueueImpl& queue,
                                                              detail::AppenderState& state,
                                                              SegmentId seg_id) noexcept {
    auto seg_res = queue.get_or_open_segment(seg_id, true);
    if (seg_res.ok()) {
        state.cached_segment = seg_res.value();
    }
}

[[gnu::noinline, gnu::cold]] Result<Sequence> append_exclusive_slow(
    detail::QueueImpl& queue,
    detail::AppenderState& state,
    detail::ControlBlock* cb,
    ByteSpan payload,
    uint64_t padded,
    uint64_t total,
    bool use_crc,
    bool is_fsync_every) {
    const size_t ws = state.metrics_stripe;
    if (detail::ControlBlockHandle::is_corrupted_ptr(cb)) [[unlikely]] {
        queue.metrics().inc_append_errors(ws);
        return make_corrupted_status();
    }
    if (!state.excl_tail_loaded || !state.cached_segment ||
        state.cached_segment->segment_id() != state.excl_segment_id) {
        auto resolved = queue.resolve_tail_slow_locked(state.cached_segment);
        if (!resolved) {
            queue.metrics().inc_append_errors(ws);
            return resolved.status();
        }
        const auto& r = resolved.value();
        state.excl_segment_id = r.segment_id;
        state.excl_offset = r.offset;
        state.excl_next_sequence = r.next_sequence;
        state.excl_prev_offset = r.prev_record_offset;
        state.excl_tail_loaded = true;
    }
    if (state.excl_next_sequence == kInvalidSequence) {
        queue.metrics().inc_append_errors(ws);
        return make_seq_exhausted_status();
    }
    detail::Segment* seg = state.cached_segment.get();
    if (!seg->can_fit_record_fast(state.excl_offset, total)) {
        detail::TailCursor cur{state.excl_segment_id, state.excl_offset,
                               state.excl_next_sequence, state.excl_prev_offset,
                               seg, seg->mutable_data()};
        auto rolled = queue.roll_segment_locked(cur, state.cached_segment);
        if (!rolled) {
            queue.metrics().inc_append_errors(ws);
            return rolled.status();
        }
        const auto& r = rolled.value();
        state.excl_segment_id = r.segment_id;
        state.excl_offset = r.offset;
        state.excl_next_sequence = r.next_sequence;
        state.excl_prev_offset = r.prev_record_offset;
        seg = r.segment;
    }

    const Sequence committed_seq = state.excl_next_sequence;
    const uint64_t rec_off = state.excl_offset;
    const bool use_mb = state.use_excl_membarrier;
    const uint64_t next_off = detail::Segment::write_and_commit_exclusive_unchecked(
        seg->mutable_data(), rec_off, committed_seq, payload.data(), payload.size(),
        padded, total, use_crc, /*seq_cst_commit=*/!use_mb);

    state.excl_prev_offset = rec_off;
    state.excl_offset = next_off;
    state.excl_next_sequence = committed_seq + 1;

    detail::ControlBlockHandle::store_tail_hints_ptr(
        cb, state.excl_segment_id, next_off, committed_seq + 1, rec_off);
    if (state.excl_segment_id == 0) {
        queue.maybe_wake_preheater_on_seg0(next_off);
    }
    if (is_fsync_every) {
        auto s = seg->sync_data();
        if (!s.ok()) {
            queue.metrics().inc_append_errors(ws);
            return make_fsync_unknown_detail_status(
                "record committed to page cache but fdatasync failed: ", s);
        }
    }
    if (use_mb) {
        queue.control().notify_waiters_asymmetric_ptr(cb);
    } else {
        queue.control().notify_waiters_if_needed_ptr(cb, /*after_seq_cst_unlock=*/true);
    }
    queue.maybe_record_index_anchor_fast(
        *seg, committed_seq, rec_off, state.cached_index, state.cached_index_seg_id);
    state.last_appended = committed_seq;
    queue.metrics().inc_append_success(ws, payload.size());
    return committed_seq;
}

[[gnu::noinline, gnu::cold]] Result<Sequence> append_sole_locked_slow(
    detail::QueueImpl& queue,
    detail::AppenderState& state,
    detail::ControlBlock* cb,
    ByteSpan payload,
    uint64_t padded,
    uint64_t total,
    bool use_crc,
    bool is_fsync_every,
    size_t my_ipc_slot);

[[gnu::noinline]] Result<Sequence> append_contended_fc(
    detail::QueueImpl& queue,
    detail::AppenderState& state,
    detail::ControlBlock* cb,
    ByteSpan payload,
    uint64_t padded,
    uint64_t total,
    bool use_crc,
    bool is_fsync_every,
    bool use_local_fc,
    size_t my_ipc_slot,
    bool ipc_slot_ready,
    bool has_ipc_peers);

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

constexpr size_t kMaxCombinerStaged = 128;

// Lock-Owned Zero-CAS Two-Phase Deferred-Commit Combiner Sweep (executed while holding write_mutex):
// 1. Combiner's own record(s) are ALREADY staged in staged_commits[0..staged_count-1] with
//    Rec[0].state_word == Empty(0) (zero consumer RFOs during copies!).
// 2. Sweeps L1 in-process FcSlots (Pending + PendingBatch) & L2 SHM IpcFcSlots (single + batch)
//    with ZERO per-peer LOCK CMPXCHG, staging all fitting peer records into staged_commits and
//    writing peer results to isolated CL1.
// 3. Publishes Rec[0..N-1] in ONE strict forward Phase-2 commit sweep after writing Rec[N]=Empty.
// 4. Updates control.shm tail hints ONCE and runs Group Commit fdatasync ONCE if required.
// 5. CRITICAL ZERO-CAS INVARIANT: wakes ALL L1 & L2 peers (Done/SyncError) BEFORE unlock_write()!
// 6. Unlocks write_mutex ONCE and checks reader futex waiters.
struct CombinerSweepOutcome {
    bool self_sync_failed = false;
    int self_sync_errno = 0;
};

inline CombinerSweepOutcome run_combiner_sweep_and_unlock(
    detail::QueueImpl& queue,
    detail::ControlBlock* cb,
    detail::AppenderState& state,
    detail::TailCursor& cur,
    detail::Segment::StagedCommit* staged_commits,
    size_t staged_count,
    size_t max_staged,
    bool use_local_fc,
    bool sweep_ipc_fc,
    size_t my_ipc_slot,
    bool self_needs_fsync,
    bool two_pass) noexcept {
    CombinerSweepOutcome outcome{};
    const bool use_crc = (queue.config().checksum_mode == ChecksumMode::Crc32c);
    uint64_t cur_off = cur.offset;
    Sequence cur_seq = cur.next_sequence;
    uint64_t prev_off = cur.prev_record_offset;
    detail::Segment* const seg = cur.segment;
    uint8_t* const seg_base = cur.segment_base;

    // Deliberately uninitialized stack arrays (avoid unconditional YMM zeroing on every sweep!).
    uint32_t completed_local[detail::QueueImpl::kMaxFcSlots];
    size_t local_done_count = 0;
    uint32_t completed_ipc[detail::kMaxIpcFcSlots];
    bool completed_ipc_fsync[detail::kMaxIpcFcSlots];
    size_t ipc_done_count = 0;
    bool any_fsync_needed = self_needs_fsync;
    const int max_passes = two_pass ? 2 : 1;

    // 1. Level-1 In-Process Lock-Owned Zero-CAS Flat Combining Sweep
    if (use_local_fc) {
        const uint32_t bound = queue.fc_slot_bound();
        const uint32_t active_app = queue.active_appenders();
        const uint32_t expected_peers = (active_app > 1U) ? (active_app - 1U) : 0U;
        uint32_t local_taken = (state.fc_slot < detail::QueueImpl::kMaxFcSlots)
                                   ? (1U << static_cast<unsigned>(state.fc_slot))
                                   : 0U;
        for (int pass = 0; pass < max_passes; ++pass) {
            bool any_in_pass = false;
            for (uint32_t s = 0; s < bound; ++s) {
                if ((local_taken & (1U << s)) != 0U) {
                    continue;
                }
                auto& peer = queue.fc_slot(s);
                const uint32_t st = peer.state.load(std::memory_order_acquire);
                if (st == static_cast<uint32_t>(detail::FcSlotState::Pending)) {
                    if (staged_count + 1 > max_staged) [[unlikely]] {
                        continue;
                    }
                    uint64_t padded = 0;
                    uint64_t total = 0;
                    if (cur_seq == kInvalidSequence ||
                        !detail::record_total_size_checked(peer.payload_len, padded, total) ||
                        !seg->can_fit_record_fast(cur_off, total)) [[unlikely]] {
                        peer.state.store(static_cast<uint32_t>(detail::FcSlotState::Fallback),
                                         std::memory_order_release);
                        local_taken |= (1U << s);
                        continue;
                    }

                    const uint64_t next_off = detail::Segment::stage_record_deferred_unchecked(
                        seg_base, cur_off, cur_seq, peer.payload_data, peer.payload_len,
                        padded, total, use_crc, peer.precomputed_crc,
                        /*clear_own_state_empty=*/(staged_count > 0),
                        staged_commits[staged_count]);
                    ++staged_count;

                    // Write isolated CL1 results (zero mid-sweep CL0 bounce with spinning peer!)
                    peer.result_seq = cur_seq;
                    peer.result_seg_id = cur.segment_id;
                    peer.result_offset = cur_off;
                    peer.result_count = 1;
                    completed_local[local_done_count++] = s;
                    local_taken |= (1U << s);

                    prev_off = cur_off;
                    cur_off = next_off;
                    cur_seq += 1;
                    any_in_pass = true;
                }
#if CHRONICLEPULSE_ENABLE_BATCH
                else if (st == static_cast<uint32_t>(detail::FcSlotState::PendingBatch)) {
                    const size_t cnt = peer.batch_count;
                    if (cnt == 0 || cur_seq == kInvalidSequence ||
                        (kInvalidSequence - cur_seq) < cnt ||
                        !seg->can_fit_record_fast(cur_off, peer.batch_total_disk_bytes)) [[unlikely]] {
                        peer.state.store(static_cast<uint32_t>(detail::FcSlotState::Fallback),
                                         std::memory_order_release);
                        local_taken |= (1U << s);
                        continue;
                    }
                    if (staged_count + cnt > max_staged) [[unlikely]] {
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
                        const uint64_t next_off = detail::Segment::stage_record_deferred_unchecked(
                            seg_base, cur_off, cur_seq, items[i].data(), plen,
                            padded, total, use_crc, pcrc,
                            /*clear_own_state_empty=*/(staged_count > 0),
                            staged_commits[staged_count]);
                        ++staged_count;
                        prev_off = cur_off;
                        cur_off = next_off;
                        cur_seq += 1;
                    }
                    peer.result_seq = batch_first_seq;
                    peer.result_seg_id = cur.segment_id;
                    peer.result_offset = batch_first_off;
                    peer.result_count = cnt;
                    completed_local[local_done_count++] = s;
                    local_taken |= (1U << s);
                    any_in_pass = true;
                }
#endif
            }
            if (!any_in_pass || local_done_count >= expected_peers ||
                local_done_count >= detail::QueueImpl::kMaxFcSlots) {
                break;
            }
        }
    }

    // 2. Level-2 Cross-Process Lock-Owned Zero-CAS SHM Flat Combining Sweep (Single + Batch)
    if (sweep_ipc_fc && cb != nullptr) {
        const uint32_t self_bit =
            (my_ipc_slot < detail::kMaxIpcFcSlots)
                ? (1U << static_cast<unsigned>(my_ipc_slot))
                : 0U;
        const uint32_t active_peers =
            detail::ControlBlockHandle::load_ipc_fc_active_mask_ptr(cb) &
            ~self_bit & ((1U << detail::kMaxIpcFcSlots) - 1U);
        uint32_t ipc_taken = self_bit;

        for (int pass = 0; pass < max_passes; ++pass) {
            bool any_ipc_in_pass = false;
            uint32_t mask = active_peers & ~ipc_taken;
            while (mask != 0U) {
                const uint32_t s = static_cast<uint32_t>(std::countr_zero(mask));
                mask &= (mask - 1U);
                auto& slot = cb->ipc_fc_slots[s];
                auto st_ref = std::atomic_ref<uint32_t>(slot.state);
                if (st_ref.load(std::memory_order_acquire) !=
                    static_cast<uint32_t>(detail::IpcFcState::Pending)) {
                    continue;
                }

                const uint32_t flags = slot.flags;
                const uint32_t req_gen = slot.req_gen;
                const bool peer_use_crc = use_crc && ((flags & detail::kIpcFcFlagUseCrc) != 0U);
                const bool peer_fsync = ((flags & detail::kIpcFcFlagFsyncEveryRecord) != 0U);

#if CHRONICLEPULSE_ENABLE_BATCH
                if ((flags & detail::kIpcFcFlagBatch) != 0U) {
                    const uint16_t cnt = slot.item_count;
                    if (req_gen == 0U || cnt == 0U || cnt > detail::kIpcFcMaxBatchItems) [[unlikely]] {
                        st_ref.store(static_cast<uint32_t>(detail::IpcFcState::Fallback),
                                     std::memory_order_release);
                        ipc_taken |= (1U << s);
                        continue;
                    }
                    if (staged_count + cnt > max_staged) [[unlikely]] {
                        continue;
                    }
                    size_t pay_sum = 0;
                    uint64_t disk_sum = 0;
                    for (uint16_t j = 0; j < cnt; ++j) {
                        const uint16_t ilen = slot.item_lens[j];
                        pay_sum += ilen;
                        disk_sum += kRecordHeaderSize + ((static_cast<uint64_t>(ilen) + 7ULL) & ~7ULL);
                    }
                    if (pay_sum > detail::kIpcFcMaxBatchPayloadBytes ||
                        cur_seq == kInvalidSequence || (kInvalidSequence - cur_seq) < cnt ||
                        !seg->can_fit_record_fast(cur_off, disk_sum)) [[unlikely]] {
                        st_ref.store(static_cast<uint32_t>(detail::IpcFcState::Fallback),
                                     std::memory_order_release);
                        ipc_taken |= (1U << s);
                        continue;
                    }

                    // CRITICAL EOWNERDEAD INVARIANT: publish CL1 results + result_gen = req_gen
                    // BEFORE Phase-2 commit so 4-case recovery knows exact disposition!
                    slot.result_seg_id = cur.segment_id;
                    slot.result_offset = cur_off;
                    slot.result_count = cnt;
                    std::atomic_ref<uint64_t>(slot.result_seq)
                        .store(cur_seq, std::memory_order_relaxed);
                    std::atomic_ref<uint32_t>(slot.result_gen)
                        .store(req_gen, std::memory_order_release);

                    uint32_t item_crcs[detail::kIpcFcMaxBatchItems];
                    if (peer_use_crc) {
                        std::memcpy(item_crcs, slot.payload, cnt * sizeof(uint32_t));
                    }
                    const uint8_t* pay_ptr = slot.payload + detail::kIpcFcBatchHeaderBytes;
                    for (uint16_t j = 0; j < cnt; ++j) {
                        const uint16_t ilen = slot.item_lens[j];
                        const uint64_t padded = (static_cast<uint64_t>(ilen) + 7ULL) & ~7ULL;
                        const uint64_t total = kRecordHeaderSize + padded;
                        const uint32_t pcrc = peer_use_crc ? item_crcs[j] : 0U;
                        const uint64_t next_off = detail::Segment::stage_record_deferred_unchecked(
                            seg_base, cur_off, cur_seq, pay_ptr, ilen,
                            padded, total, peer_use_crc, pcrc,
                            /*clear_own_state_empty=*/(staged_count > 0),
                            staged_commits[staged_count]);
                        ++staged_count;
                        pay_ptr += ilen;
                        prev_off = cur_off;
                        cur_off = next_off;
                        cur_seq += 1;
                    }

                    completed_ipc[ipc_done_count] = s;
                    completed_ipc_fsync[ipc_done_count] = peer_fsync;
                    ++ipc_done_count;
                    if (peer_fsync) {
                        any_fsync_needed = true;
                    }
                    ipc_taken |= (1U << s);
                    any_ipc_in_pass = true;
                    continue;
                }
#endif

                if (staged_count + 1 > max_staged) [[unlikely]] {
                    continue;
                }
                const uint32_t plen = slot.payload_len;
                uint64_t padded = 0;
                uint64_t total = 0;
                if (req_gen == 0U || plen > detail::kIpcFcMaxInlineBytes ||
                    cur_seq == kInvalidSequence ||
                    !detail::record_total_size_checked(plen, padded, total) ||
                    !seg->can_fit_record_fast(cur_off, total)) [[unlikely]] {
                    st_ref.store(static_cast<uint32_t>(detail::IpcFcState::Fallback),
                                 std::memory_order_release);
                    ipc_taken |= (1U << s);
                    continue;
                }

                // Publish isolated CL1 results + result_gen = req_gen BEFORE Phase-2 commit!
                slot.result_seg_id = cur.segment_id;
                slot.result_offset = cur_off;
                slot.result_count = 1U;
                std::atomic_ref<uint64_t>(slot.result_seq)
                    .store(cur_seq, std::memory_order_relaxed);
                std::atomic_ref<uint32_t>(slot.result_gen)
                    .store(req_gen, std::memory_order_release);

                const uint64_t next_off = detail::Segment::stage_record_deferred_unchecked(
                    seg_base, cur_off, cur_seq, slot.payload, plen,
                    padded, total, peer_use_crc, slot.precomputed_crc,
                    /*clear_own_state_empty=*/(staged_count > 0),
                    staged_commits[staged_count]);
                ++staged_count;

                completed_ipc[ipc_done_count] = s;
                completed_ipc_fsync[ipc_done_count] = peer_fsync;
                ++ipc_done_count;
                if (peer_fsync) {
                    any_fsync_needed = true;
                }
                ipc_taken |= (1U << s);
                prev_off = cur_off;
                cur_off = next_off;
                cur_seq += 1;
                any_ipc_in_pass = true;
            }
            if (!any_ipc_in_pass || (active_peers & ~ipc_taken) == 0U) {
                break;
            }
        }
    }

    // 3. Phase 2: Publish final anti-ghost sentinel at cur_off + strict forward commit sweep!
    detail::Segment::publish_deferred_commits_unchecked(
        seg_base, cur_off, staged_commits, staged_count, /*seq_cst_last=*/false);

    // 4. Publish tail hints ONCE for the entire combined burst
    detail::ControlBlockHandle::store_tail_hints_ptr(cb, cur.segment_id, cur_off, cur_seq, prev_off);
    if (cur.segment_id == 0) {
        queue.maybe_wake_preheater_on_seg0(cur_off);
    }

    // 5. Group Commit fdatasync ONCE if Combiner or any combined peer requires FsyncEveryRecord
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

    // 6. CRITICAL LOCK-OWNED ZERO-CAS INVARIANT (WAKE-BEFORE-UNLOCK):
    //    Transition ALL combined L2 IPC & L1 Local slots to Done/SyncError BEFORE releasing
    //    write_mutex! Eliminates both duplicate-append races (without Claimed CAS) and phantom
    //    lock-steal grabs by waking peers while write_mutex is still marked held!
    if (ipc_done_count > 0) {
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
    if (local_done_count > 0) {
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
    }

    // 7. Release write_mutex ONCE & notify any futex-sleeping readers
    detail::QueueImpl::release_write_lock_cb(cb);
    queue.control().notify_waiters_if_needed_ptr(cb, /*after_seq_cst_unlock=*/true);

    cur.offset = cur_off;
    cur.next_sequence = cur_seq;
    cur.prev_record_offset = prev_off;
    return outcome;
}

[[gnu::noinline, gnu::cold]] Result<Sequence> append_sole_locked_slow(
    detail::QueueImpl& queue,
    detail::AppenderState& state,
    detail::ControlBlock* cb,
    ByteSpan payload,
    uint64_t padded,
    uint64_t total,
    bool use_crc,
    bool is_fsync_every,
    size_t my_ipc_slot) {
    const size_t ws = state.metrics_stripe;
    detail::TailCursor cur;
    if (!detail::QueueImpl::current_tail_fast_locked_cb(cb, state.cached_segment, cur)) {
        auto resolved = queue.resolve_tail_slow_locked(state.cached_segment);
        if (!resolved) {
            detail::QueueImpl::release_write_lock_cb(cb);
            queue.metrics().inc_append_errors(ws);
            return resolved.status();
        }
        cur = resolved.value();
    }
    if (cur.next_sequence == kInvalidSequence) {
        detail::QueueImpl::release_write_lock_cb(cb);
        queue.metrics().inc_append_errors(ws);
        return make_seq_exhausted_status();
    }
    if (!cur.segment->can_fit_record_fast(cur.offset, total)) {
        auto rolled = queue.roll_segment_locked(cur, state.cached_segment);
        if (!rolled) {
            detail::QueueImpl::release_write_lock_cb(cb);
            queue.metrics().inc_append_errors(ws);
            return rolled.status();
        }
        cur = rolled.value();
    }

    const Sequence committed_seq = cur.next_sequence;
    const uint64_t rec_off = cur.offset;
    const bool sweep_ipc_now =
        (my_ipc_slot < detail::kMaxIpcFcSlots) &&
        detail::ControlBlockHandle::has_ipc_fc_peers_ptr(cb, my_ipc_slot);

    if (!sweep_ipc_now) {
        const uint64_t next_off = detail::Segment::write_and_commit_fused_unchecked(
            cur.segment_base, rec_off, committed_seq, payload.data(), payload.size(),
            padded, total, use_crc);
        detail::ControlBlockHandle::store_tail_hints_ptr(
            cb, cur.segment_id, next_off, committed_seq + 1, rec_off);
        if (cur.segment_id == 0) {
            queue.maybe_wake_preheater_on_seg0(next_off);
        }
        if (is_fsync_every) {
            auto s = cur.segment->sync_data();
            if (!s.ok()) {
                detail::QueueImpl::release_write_lock_cb(cb);
                queue.metrics().inc_append_errors(ws);
                return make_fsync_unknown_detail_status(
                    "record committed to page cache but fdatasync failed: ", s);
            }
        }
        detail::QueueImpl::release_write_lock_cb(cb);
        queue.control().notify_waiters_if_needed_ptr(cb, /*after_seq_cst_unlock=*/true);
    } else {
        detail::Segment::StagedCommit staged[kMaxCombinerStaged];
        const uint64_t next_off = detail::Segment::stage_record_fused_deferred_unchecked(
            cur.segment_base, rec_off, committed_seq, payload.data(), payload.size(),
            padded, total, use_crc, /*clear_own_state_empty=*/false, staged[0]);
        cur.prev_record_offset = rec_off;
        cur.offset = next_off;
        cur.next_sequence = committed_seq + 1;
        auto sweep_out = run_combiner_sweep_and_unlock(
            queue, cb, state, cur, staged, 1, kMaxCombinerStaged,
            /*use_local_fc=*/false, /*sweep_ipc_fc=*/true, my_ipc_slot,
            is_fsync_every, /*two_pass=*/false);
        if (sweep_out.self_sync_failed) {
            queue.metrics().inc_append_errors(ws);
            return make_fsync_unknown_status(
                "record committed to page cache but fdatasync failed", sweep_out.self_sync_errno);
        }
    }

    queue.maybe_record_index_anchor_fast(
        *cur.segment, committed_seq, rec_off, state.cached_index, state.cached_index_seg_id);
    state.last_appended = committed_seq;
    queue.metrics().inc_append_success(ws, payload.size());
    return committed_seq;
}

[[gnu::noinline]] Result<Sequence> append_contended_fc(
    detail::QueueImpl& queue,
    detail::AppenderState& state,
    detail::ControlBlock* cb,
    ByteSpan payload,
    uint64_t padded,
    uint64_t total,
    bool use_crc,
    bool is_fsync_every,
    bool use_local_fc,
    size_t my_ipc_slot,
    bool ipc_slot_ready,
    bool has_ipc_peers) {
    const size_t ws = state.metrics_stripe;
    const uint32_t precomputed_crc =
        use_crc ? detail::crc32c_inline(payload.data(), payload.size()) : 0U;
    const bool can_submit_ipc = has_ipc_peers &&
                                (payload.size() <= detail::kIpcFcMaxInlineBytes) &&
                                (state.fc_slot < detail::QueueImpl::kMaxFcSlots);

    auto finish_combined_peer = [&](Sequence committed_seq,
                                    SegmentId seg_id,
                                    uint64_t rec_off) -> Sequence {
        if (!state.cached_segment || state.cached_segment->segment_id() != seg_id) [[unlikely]] {
            refresh_cached_segment_cold(queue, state, seg_id);
        }
        if (state.cached_segment && state.cached_segment->segment_id() == seg_id) [[likely]] {
            queue.maybe_record_index_anchor_fast(
                *state.cached_segment, committed_seq, rec_off,
                state.cached_index, state.cached_index_seg_id);
        }
        state.last_appended = committed_seq;
        queue.metrics().inc_append_success(ws, payload.size());
        return committed_seq;
    };

    bool pre_locked = false;
    if (use_local_fc || can_submit_ipc) {
        int sys_err = 0;
        const ErrorCode try_ec = queue.try_acquire_write_lock_fast_cb(cb, pre_locked, sys_err);
        if (try_ec != ErrorCode::Ok) [[unlikely]] {
            queue.metrics().inc_append_errors(ws);
            return make_lock_error_status(queue, try_ec, sys_err);
        }

        if (!pre_locked) {
            if (use_local_fc) {
                auto& my_slot = queue.fc_slot(state.fc_slot);
                my_slot.payload_data = payload.data();
                my_slot.payload_len = payload.size();
                my_slot.precomputed_crc = precomputed_crc;
                my_slot.state.store(static_cast<uint32_t>(detail::FcSlotState::Pending),
                                    std::memory_order_release);

                const auto* st_ptr = reinterpret_cast<const uint32_t*>(&my_slot.state);
                bool saw_fallback = false;
                for (int spin = 0; spin < 256; ++spin) {
                    const uint32_t st = my_slot.state.load(std::memory_order_acquire);
                    if (st == static_cast<uint32_t>(detail::FcSlotState::Done)) [[likely]] {
                        return finish_combined_peer(
                            my_slot.result_seq, my_slot.result_seg_id, my_slot.result_offset);
                    }
                    if (st == static_cast<uint32_t>(detail::FcSlotState::SyncError)) [[unlikely]] {
                        const int serr = my_slot.sync_errno;
                        queue.metrics().inc_append_errors(ws);
                        return make_fsync_unknown_status(
                            "combined record committed to page cache but fdatasync failed", serr);
                    }
                    if (st == static_cast<uint32_t>(detail::FcSlotState::Fallback)) [[unlikely]] {
                        saw_fallback = true;
                        break;
                    }
                    if ((((spin & 31) == 31) || spin >= 64) &&
                        !detail::ControlBlockHandle::is_lock_busy_hint_ptr(cb)) {
                        const ErrorCode retry_ec =
                            queue.try_acquire_write_lock_fast_cb(cb, pre_locked, sys_err);
                        if (retry_ec != ErrorCode::Ok) [[unlikely]] {
                            queue.metrics().inc_append_errors(ws);
                            return make_lock_error_status(queue, retry_ec, sys_err);
                        }
                        if (pre_locked) {
                            break;
                        }
                    }
                    fc_wait_step(st_ptr, st, spin);
                }

                if (!pre_locked && !saw_fallback) {
                    const uint32_t st = my_slot.state.load(std::memory_order_acquire);
                    if (st == static_cast<uint32_t>(detail::FcSlotState::Done)) [[likely]] {
                        return finish_combined_peer(
                            my_slot.result_seq, my_slot.result_seg_id, my_slot.result_offset);
                    }
                    if (st == static_cast<uint32_t>(detail::FcSlotState::SyncError)) [[unlikely]] {
                        const int serr = my_slot.sync_errno;
                        queue.metrics().inc_append_errors(ws);
                        return make_fsync_unknown_status(
                            "combined record committed to page cache but fdatasync failed", serr);
                    }
                    if (st != static_cast<uint32_t>(detail::FcSlotState::Fallback)) {
                        const ErrorCode lock_ec = queue.acquire_write_lock_fast_cb(cb, sys_err);
                        if (lock_ec != ErrorCode::Ok) [[unlikely]] {
                            queue.metrics().inc_append_errors(ws);
                            return make_lock_error_status(queue, lock_ec, sys_err);
                        }
                        pre_locked = true;
                    }
                }

                if (pre_locked) {
                    const uint32_t st = my_slot.state.load(std::memory_order_relaxed);
                    if (st == static_cast<uint32_t>(detail::FcSlotState::Done)) {
                        const Sequence cseq = my_slot.result_seq;
                        const SegmentId cseg = my_slot.result_seg_id;
                        const uint64_t coff = my_slot.result_offset;
                        detail::QueueImpl::release_write_lock_cb(cb);
                        queue.control().notify_waiters_if_needed_ptr(cb, /*after_seq_cst_unlock=*/true);
                        return finish_combined_peer(cseq, cseg, coff);
                    }
                    if (st == static_cast<uint32_t>(detail::FcSlotState::SyncError)) {
                        const int serr = my_slot.sync_errno;
                        detail::QueueImpl::release_write_lock_cb(cb);
                        queue.control().notify_waiters_if_needed_ptr(cb, /*after_seq_cst_unlock=*/true);
                        queue.metrics().inc_append_errors(ws);
                        return make_fsync_unknown_status(
                            "combined record committed to page cache but fdatasync failed", serr);
                    }
                    if (st == static_cast<uint32_t>(detail::FcSlotState::Pending)) {
                        my_slot.state.store(static_cast<uint32_t>(detail::FcSlotState::Idle),
                                            std::memory_order_relaxed);
                    }
                }
            } else if (can_submit_ipc) {
                auto& ipc_slot = cb->ipc_fc_slots[my_ipc_slot];
                auto st_ref = std::atomic_ref<uint32_t>(ipc_slot.state);

                detail::copy_payload_fast(ipc_slot.payload, payload.data(), payload.size());
                ipc_slot.payload_len = static_cast<uint32_t>(payload.size());
                ipc_slot.precomputed_crc = precomputed_crc;
                ipc_slot.flags = (use_crc ? detail::kIpcFcFlagUseCrc : 0U) |
                                 (is_fsync_every ? detail::kIpcFcFlagFsyncEveryRecord : 0U);
                ipc_slot.item_count = 1U;
                uint32_t next_gen = ipc_slot.req_gen + 1U;
                if (next_gen == 0U) {
                    next_gen = 1U;
                }
                ipc_slot.req_gen = next_gen;
                st_ref.store(static_cast<uint32_t>(detail::IpcFcState::Pending),
                             std::memory_order_release);

                bool saw_fallback = false;
                for (int spin = 0; spin < 256; ++spin) {
                    const uint32_t st = st_ref.load(std::memory_order_acquire);
                    if (st == static_cast<uint32_t>(detail::IpcFcState::Done)) [[likely]] {
                        return finish_combined_peer(
                            ipc_slot.result_seq, ipc_slot.result_seg_id, ipc_slot.result_offset);
                    }
                    if (st == static_cast<uint32_t>(detail::IpcFcState::SyncError)) [[unlikely]] {
                        const int serr = ipc_slot.sync_errno;
                        queue.metrics().inc_append_errors(ws);
                        return make_fsync_unknown_status(
                            "IPC combined record committed to page cache but fdatasync failed", serr);
                    }
                    if (st == static_cast<uint32_t>(detail::IpcFcState::Fallback)) [[unlikely]] {
                        saw_fallback = true;
                        break;
                    }
                    if ((((spin & 31) == 31) || spin >= 64) &&
                        !detail::ControlBlockHandle::is_lock_busy_hint_ptr(cb)) {
                        const ErrorCode retry_ec =
                            queue.try_acquire_write_lock_fast_cb(cb, pre_locked, sys_err);
                        if (retry_ec != ErrorCode::Ok) [[unlikely]] {
                            queue.metrics().inc_append_errors(ws);
                            return make_lock_error_status(queue, retry_ec, sys_err);
                        }
                        if (pre_locked) {
                            break;
                        }
                    }
                    fc_wait_step(&ipc_slot.state, st, spin);
                }

                if (!pre_locked && !saw_fallback) {
                    const uint32_t st = st_ref.load(std::memory_order_acquire);
                    if (st == static_cast<uint32_t>(detail::IpcFcState::Done)) [[likely]] {
                        return finish_combined_peer(
                            ipc_slot.result_seq, ipc_slot.result_seg_id, ipc_slot.result_offset);
                    }
                    if (st == static_cast<uint32_t>(detail::IpcFcState::SyncError)) [[unlikely]] {
                        const int serr = ipc_slot.sync_errno;
                        queue.metrics().inc_append_errors(ws);
                        return make_fsync_unknown_status(
                            "IPC combined record committed to page cache but fdatasync failed", serr);
                    }
                    if (st != static_cast<uint32_t>(detail::IpcFcState::Fallback)) {
                        const ErrorCode lock_ec = queue.acquire_write_lock_fast_cb(cb, sys_err);
                        if (lock_ec != ErrorCode::Ok) [[unlikely]] {
                            queue.metrics().inc_append_errors(ws);
                            return make_lock_error_status(queue, lock_ec, sys_err);
                        }
                        pre_locked = true;
                    }
                }

                if (pre_locked) {
                    const uint32_t st = st_ref.load(std::memory_order_relaxed);
                    if (st == static_cast<uint32_t>(detail::IpcFcState::Done)) {
                        const Sequence cseq = ipc_slot.result_seq;
                        const SegmentId cseg = ipc_slot.result_seg_id;
                        const uint64_t coff = ipc_slot.result_offset;
                        detail::QueueImpl::release_write_lock_cb(cb);
                        queue.control().notify_waiters_if_needed_ptr(cb, /*after_seq_cst_unlock=*/true);
                        return finish_combined_peer(cseq, cseg, coff);
                    }
                    if (st == static_cast<uint32_t>(detail::IpcFcState::SyncError)) {
                        const int serr = ipc_slot.sync_errno;
                        detail::QueueImpl::release_write_lock_cb(cb);
                        queue.control().notify_waiters_if_needed_ptr(cb, /*after_seq_cst_unlock=*/true);
                        queue.metrics().inc_append_errors(ws);
                        return make_fsync_unknown_status(
                            "IPC combined record committed to page cache but fdatasync failed", serr);
                    }
                    if (st == static_cast<uint32_t>(detail::IpcFcState::Pending)) {
                        st_ref.store(static_cast<uint32_t>(detail::IpcFcState::Idle),
                                     std::memory_order_relaxed);
                    }
                }
            }
        }
    }

    if (!pre_locked) {
        int sys_err = 0;
        const ErrorCode lock_ec = queue.acquire_write_lock_fast_cb(cb, sys_err);
        if (lock_ec != ErrorCode::Ok) [[unlikely]] {
            queue.metrics().inc_append_errors(ws);
            return make_lock_error_status(queue, lock_ec, sys_err);
        }
    }

    if (my_ipc_slot < detail::kMaxIpcFcSlots && !ipc_slot_ready) [[unlikely]] {
        queue.activate_ipc_fc_slot_locked();
    }

    detail::TailCursor cur;
    if (!detail::QueueImpl::current_tail_fast_locked_cb(cb, state.cached_segment, cur)) [[unlikely]] {
        auto resolved = queue.resolve_tail_slow_locked(state.cached_segment);
        if (!resolved) [[unlikely]] {
            detail::QueueImpl::release_write_lock_cb(cb);
            queue.metrics().inc_append_errors(ws);
            return resolved.status();
        }
        cur = resolved.value();
    }

    if (cur.next_sequence == kInvalidSequence) [[unlikely]] {
        detail::QueueImpl::release_write_lock_cb(cb);
        queue.metrics().inc_append_errors(ws);
        return make_seq_exhausted_status();
    }

    if (!cur.segment->can_fit_record_fast(cur.offset, total)) [[unlikely]] {
        auto rolled = queue.roll_segment_locked(cur, state.cached_segment);
        if (!rolled) [[unlikely]] {
            detail::QueueImpl::release_write_lock_cb(cb);
            queue.metrics().inc_append_errors(ws);
            return rolled.status();
        }
        cur = rolled.value();
    }

    const Sequence committed_seq = cur.next_sequence;
    const uint64_t rec_off = cur.offset;

    detail::Segment::StagedCommit staged[kMaxCombinerStaged];
    const uint64_t next_off = detail::Segment::stage_record_deferred_unchecked(
        cur.segment_base, rec_off, committed_seq, payload.data(), payload.size(),
        padded, total, use_crc, precomputed_crc, /*clear_own_state_empty=*/false, staged[0]);

    const bool sweep_ipc_now =
        (my_ipc_slot < detail::kMaxIpcFcSlots) &&
        detail::ControlBlockHandle::has_ipc_fc_peers_ptr(cb, my_ipc_slot);
    cur.prev_record_offset = rec_off;
    cur.offset = next_off;
    cur.next_sequence = committed_seq + 1;
    auto sweep_out = run_combiner_sweep_and_unlock(
        queue, cb, state, cur, staged, 1, kMaxCombinerStaged,
        use_local_fc, sweep_ipc_now, my_ipc_slot, is_fsync_every, /*two_pass=*/false);
    if (sweep_out.self_sync_failed) [[unlikely]] {
        queue.metrics().inc_append_errors(ws);
        return make_fsync_unknown_status(
            "record committed to page cache but fdatasync failed", sweep_out.self_sync_errno);
    }
    queue.maybe_record_index_anchor_fast(
        *cur.segment, committed_seq, rec_off,
        state.cached_index, state.cached_index_seg_id);
    state.last_appended = committed_seq;
    queue.metrics().inc_append_success(ws, payload.size());
    return committed_seq;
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

    const bool use_excl_mb = appender_state_ && appender_state_->is_exclusive &&
                             appender_state_->use_excl_membarrier;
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
            return make_fsync_unknown_detail_status(
                "record committed to page cache but fdatasync failed: ", s);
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
    detail::ControlBlock* cb = st_ref ? st_ref->cached_cb : q_ref->control().mutable_block();
    if (st_ref) {
        st_ref->last_appended = committed_seq;
        if (st_ref->cached_segment.get() != committed_seg.get()) {
            st_ref->cached_segment = committed_seg;
        }
    }
    const size_t ws = st_ref ? st_ref->metrics_stripe : 0;
    q_ref->metrics().inc_append_success(ws, actual_size);
    cleanup_after_commit();
    if (use_excl_mb && cb != nullptr) {
        q_ref->control().notify_waiters_asymmetric_ptr(cb);
    } else if (cb != nullptr) {
        q_ref->control().notify_waiters_if_needed_ptr(cb, /*after_seq_cst_unlock=*/was_lock_held);
    } else {
        q_ref->control().notify_waiters_if_needed(/*after_seq_cst_unlock=*/was_lock_held);
    }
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
        return make_invalid_appender_res();
    }
    const size_t ws = state_->metrics_stripe;
    queue_->metrics().inc_append_calls(ws);

    if (state_->has_active_reservation) [[unlikely]] {
        queue_->metrics().inc_append_errors(ws);
        return make_active_reservation_res();
    }

    const uint64_t max_len = queue_->config().max_message_size;
    uint64_t padded = 0;
    uint64_t total = 0;
    if (payload.size() > max_len ||
        !detail::record_total_size_checked(payload.size(), padded, total)) [[unlikely]] {
        queue_->metrics().inc_append_errors(ws);
        return make_msg_too_large_res(payload.size(), max_len);
    }

    const bool use_crc = (queue_->config().checksum_mode == ChecksumMode::Crc32c);
    const bool is_fsync_every = (queue_->config().sync_mode == SyncMode::FsyncEveryRecord);
    detail::ControlBlock* const cb = state_->cached_cb;

    // =========================================================================
    // Fast Path 0: Opt-In ExclusiveAppender (ZERO pthread_mutex_lock/unlock,
    // ZERO stack canary, inline <=64B fused copy+CRC32C, asymmetric
    // MEMBARRIER_CMD_GLOBAL_EXPEDITED plain MOV release commit!)
    // =========================================================================
    if (state_->is_exclusive) [[unlikely]] {
#if !CHRONICLEPULSE_ENABLE_FAULT_INJECTION
        detail::Segment* const seg = state_->cached_segment.get();
        if (detail::ControlBlockHandle::is_corrupted_ptr(cb) || !state_->excl_tail_loaded ||
            seg == nullptr || seg->segment_id() != state_->excl_segment_id ||
            state_->excl_next_sequence == kInvalidSequence ||
            !seg->can_fit_record_fast(state_->excl_offset, total) || is_fsync_every) [[unlikely]] {
            return append_exclusive_slow(
                *queue_, *state_, cb, payload, padded, total, use_crc, is_fsync_every);
        }

        const Sequence committed_seq = state_->excl_next_sequence;
        const uint64_t rec_off = state_->excl_offset;
        const bool use_mb = state_->use_excl_membarrier;
        const uint64_t next_off = detail::Segment::write_and_commit_exclusive_unchecked(
            seg->mutable_data(), rec_off, committed_seq, payload.data(), payload.size(),
            padded, total, use_crc, /*seq_cst_commit=*/!use_mb);

        state_->excl_prev_offset = rec_off;
        state_->excl_offset = next_off;
        state_->excl_next_sequence = committed_seq + 1;

        detail::ControlBlockHandle::store_tail_hints_ptr(
            cb, state_->excl_segment_id, next_off, committed_seq + 1, rec_off);
        if (state_->excl_segment_id == 0) [[unlikely]] {
            queue_->maybe_wake_preheater_on_seg0(next_off);
        }
        if (use_mb) {
            queue_->control().notify_waiters_asymmetric_ptr(cb);
        } else {
            queue_->control().notify_waiters_if_needed_ptr(cb, /*after_seq_cst_unlock=*/true);
        }
        queue_->maybe_record_index_anchor_fast(
            *seg, committed_seq, rec_off, state_->cached_index, state_->cached_index_seg_id);
        state_->last_appended = committed_seq;
        queue_->metrics().inc_append_success(ws, payload.size());
        return committed_seq;
#else
        if (detail::ControlBlockHandle::is_corrupted_ptr(cb)) [[unlikely]] {
            queue_->metrics().inc_append_errors(ws);
            return make_corrupted_status();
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
            return make_seq_exhausted_status();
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
        state_->excl_prev_offset = rec_off;
        state_->excl_offset = next_off;
        state_->excl_next_sequence = committed_seq + 1;
        detail::ControlBlockHandle::store_tail_hints_ptr(
            cb, state_->excl_segment_id, next_off, committed_seq + 1, rec_off);
        if (state_->excl_segment_id == 0) {
            queue_->maybe_wake_preheater_on_seg0(next_off);
        }
        if (is_fsync_every) [[unlikely]] {
            auto s = seg->sync_data();
            if (!s.ok()) {
                queue_->metrics().inc_append_errors(ws);
                return make_fsync_unknown_detail_status(
                    "record committed to page cache but fdatasync failed: ", s);
            }
        }
        queue_->control().notify_waiters_if_needed_ptr(cb, /*after_seq_cst_unlock=*/false);
        queue_->maybe_record_index_anchor_fast(
            *seg, committed_seq, rec_off, state_->cached_index, state_->cached_index_seg_id);
        state_->last_appended = committed_seq;
        queue_->metrics().inc_append_success(ws, payload.size());
        return committed_seq;
#endif
    }

#if !CHRONICLEPULSE_ENABLE_FAULT_INJECTION
    const uint32_t active_app = queue_->active_appenders();
    const bool use_local_fc = (state_->fc_slot < detail::QueueImpl::kMaxFcSlots) &&
                              (active_app > 1U);
    const size_t my_ipc_slot = queue_->ipc_fc_slot();
    const bool ipc_slot_ready =
        (my_ipc_slot < detail::kMaxIpcFcSlots) && queue_->ipc_fc_slot_activated();
    const bool has_ipc_peers =
        ipc_slot_ready && detail::ControlBlockHandle::has_ipc_fc_peers_ptr(cb, my_ipc_slot);

    // Multi-writer path (L1 or L2 Flat Combining): tail-call out-of-line so Fast Path 0 & 1
    // keep a tiny stack frame with ZERO stack canary (`%fs:0x28`) and ZERO array overhead!
    if (use_local_fc || has_ipc_peers) {
        return append_contended_fc(*queue_, *state_, cb, payload, padded, total, use_crc,
                                   is_fsync_every, use_local_fc, my_ipc_slot, ipc_slot_ready,
                                   has_ipc_peers);
    }

    // =========================================================================
    // Fast Path 1: Sole-Writer Uncontended Regular Appender (ZERO stack canary,
    // inlined trylock, cached ControlBlock*, single-pass fused copy+CRC32C!)
    // =========================================================================
    int sys_err = 0;
    const ErrorCode lock_ec = queue_->acquire_write_lock_fast_cb(cb, sys_err);
    if (lock_ec != ErrorCode::Ok) [[unlikely]] {
        queue_->metrics().inc_append_errors(ws);
        return make_lock_error_res(*queue_, lock_ec, sys_err);
    }

    if (my_ipc_slot < detail::kMaxIpcFcSlots && !ipc_slot_ready) [[unlikely]] {
        queue_->activate_ipc_fc_slot_locked();
    }

    detail::TailCursor cur;
    if (!detail::QueueImpl::current_tail_fast_locked_cb(cb, state_->cached_segment, cur) ||
        cur.next_sequence == kInvalidSequence ||
        !cur.segment->can_fit_record_fast(cur.offset, total) || is_fsync_every ||
        ((my_ipc_slot < detail::kMaxIpcFcSlots) &&
         detail::ControlBlockHandle::has_ipc_fc_peers_ptr(cb, my_ipc_slot))) [[unlikely]] {
        return append_sole_locked_slow(
            *queue_, *state_, cb, payload, padded, total, use_crc, is_fsync_every, my_ipc_slot);
    }

    const Sequence committed_seq = cur.next_sequence;
    const uint64_t rec_off = cur.offset;
    const uint64_t next_off = detail::Segment::write_and_commit_fused_unchecked(
        cur.segment_base, rec_off, committed_seq, payload.data(), payload.size(),
        padded, total, use_crc);

    detail::ControlBlockHandle::store_tail_hints_ptr(
        cb, cur.segment_id, next_off, committed_seq + 1, rec_off);
    if (cur.segment_id == 0) [[unlikely]] {
        queue_->maybe_wake_preheater_on_seg0(next_off);
    }

    detail::QueueImpl::release_write_lock_cb(cb);
    queue_->control().notify_waiters_if_needed_ptr(cb, /*after_seq_cst_unlock=*/true);

    queue_->maybe_record_index_anchor_fast(
        *cur.segment, committed_seq, rec_off,
        state_->cached_index, state_->cached_index_seg_id);
    state_->last_appended = committed_seq;
    queue_->metrics().inc_append_success(ws, payload.size());
    return committed_seq;
#else
    const uint32_t precomputed_crc =
        use_crc ? detail::crc32c_inline(payload.data(), payload.size()) : 0U;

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
        return make_seq_exhausted_status();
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
            return make_fsync_unknown_detail_status(
                "record committed to page cache but fdatasync failed: ", s);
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
        return make_invalid_appender_status();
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
        return make_corrupted_status();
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
        return make_seq_exhausted_status();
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
        out.status = make_invalid_appender_status();
        return out;
    }
    if (state_->has_active_reservation) [[unlikely]] {
        out.status = make_active_reservation_status();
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

    const size_t limit = std::min(payloads.size(), options.max_messages);
    const uint64_t max_len = queue_->config().max_message_size;
    const bool use_crc = (queue_->config().checksum_mode == ChecksumMode::Crc32c);
    const bool is_fsync_every = (queue_->config().sync_mode == SyncMode::FsyncEveryRecord);
    const size_t ws = state_->metrics_stripe;
    detail::ControlBlock* const cb = state_->cached_cb;

#if !CHRONICLEPULSE_ENABLE_FAULT_INJECTION
    const bool use_local_fc = !state_->is_exclusive &&
                              (state_->fc_slot < detail::QueueImpl::kMaxFcSlots) &&
                              (queue_->active_appenders() > 1U);
    const size_t my_ipc_slot = queue_->ipc_fc_slot();
    const bool ipc_slot_ready =
        !state_->is_exclusive && (my_ipc_slot < detail::kMaxIpcFcSlots) &&
        queue_->ipc_fc_slot_activated();
    const bool has_ipc_peers =
        ipc_slot_ready && detail::ControlBlockHandle::has_ipc_fc_peers_ptr(cb, my_ipc_slot);
    // Only precompute CRCs outside lock when multiple producers contend; sole writers fuse
    // copy+CRC directly inside Phase-1 staging!
    const bool precompute_crcs_now = use_crc && !state_->is_exclusive && (use_local_fc || has_ipc_peers);
#else
    const bool precompute_crcs_now = use_crc && !state_->is_exclusive;
#endif

    // Deliberately uninitialized stack buffer (eliminates 256 B YMM zeroing on every batch call!).
    uint32_t stack_crcs[64];
    std::vector<uint32_t> heap_crcs;
    uint32_t* crcs_ptr = stack_crcs;
    if (precompute_crcs_now && limit > 64) {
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
        queue_->metrics().add_append_calls(ws, count);
        queue_->metrics().inc_append_batch_success(ws, count, bytes);
    };

    // =========================================================================
    // Fast Path A: ExclusiveAppender batch (ZERO mutex, Two-Phase Deferred-Commit
    // fused copy+CRC32C, asymmetric MEMBARRIER_CMD_GLOBAL_EXPEDITED!)
    // =========================================================================
    if (state_->is_exclusive && !has_invalid_item && valid_count > 0) [[unlikely]] {
        if (detail::ControlBlockHandle::is_corrupted_ptr(cb)) [[unlikely]] {
            out.status = make_corrupted_status();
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
            const bool use_mb = state_->use_excl_membarrier;

            detail::Segment::StagedCommit staged[kMaxCombinerStaged];
            size_t idx = 0;
            while (idx < valid_count) {
                const size_t chunk = std::min(valid_count - idx, kMaxCombinerStaged);
                for (size_t j = 0; j < chunk; ++j) {
                    const size_t plen = payloads[idx + j].size();
                    const uint64_t padded = (plen + 7ULL) & ~7ULL;
                    const uint64_t total = kRecordHeaderSize + padded;
                    const uint64_t next_off = detail::Segment::stage_record_fused_deferred_unchecked(
                        base, cur_off, cur_seq, payloads[idx + j].data(), plen,
                        padded, total, use_crc, /*clear_own_state_empty=*/(j > 0), staged[j]);
                    prev_off = cur_off;
                    cur_off = next_off;
                    cur_seq += 1;
                }
                idx += chunk;
                const bool is_last_chunk = (idx == valid_count);
                detail::Segment::publish_deferred_commits_unchecked(
                    base, cur_off, staged, chunk, /*seq_cst_last=*/(!use_mb && is_last_chunk));
            }

            state_->excl_prev_offset = prev_off;
            state_->excl_offset = cur_off;
            state_->excl_next_sequence = cur_seq;
            detail::ControlBlockHandle::store_tail_hints_ptr(
                cb, state_->excl_segment_id, cur_off, cur_seq, prev_off);
            if (state_->excl_segment_id == 0) {
                queue_->maybe_wake_preheater_on_seg0(cur_off);
            }
            if (is_fsync_every) [[unlikely]] {
                auto s = seg->sync_data();
                if (!s.ok()) {
                    out.first_sequence = first_seq;
                    out.committed_count = valid_count;
                    out.status = make_fsync_unknown_status(
                        "batch committed to page cache but fdatasync failed", s.sys_errno);
                    account_batch_metrics(valid_count, total_payload_bytes);
                    return out;
                }
            }
            if (use_mb) {
                queue_->control().notify_waiters_asymmetric_ptr(cb);
            } else {
                queue_->control().notify_waiters_if_needed_ptr(cb, /*after_seq_cst_unlock=*/true);
            }
            record_batch_index_anchors(*queue_, *seg, first_seq, first_off, payloads, valid_count,
                                       state_->cached_index, state_->cached_index_seg_id);
            state_->last_appended = cur_seq - 1;
            account_batch_metrics(valid_count, total_payload_bytes);
            out.first_sequence = first_seq;
            out.committed_count = valid_count;
            out.status = Status::Ok();
            return out;
        }
    }

    // =========================================================================
    // Fast Path B: Normal Multi-Writer Batch (Two-Phase Deferred-Commit +
    // L1 Lock-Owned Zero-CAS Batch-FC + L2 Batch SHM IPC-FC!)
    // =========================================================================
    if (!state_->is_exclusive && !has_invalid_item && valid_count > 0) [[likely]] {
        const bool can_submit_ipc_batch =
            has_ipc_peers &&
            (state_->fc_slot < detail::QueueImpl::kMaxFcSlots) &&
            (valid_count <= detail::kIpcFcMaxBatchItems) &&
            (total_payload_bytes <= detail::kIpcFcMaxBatchPayloadBytes);
        bool pre_locked = false;

        auto finish_combined_batch = [&](Sequence first_seq,
                                         SegmentId seg_id,
                                         uint64_t first_off,
                                         size_t count) -> BatchResult {
            if (!state_->cached_segment || state_->cached_segment->segment_id() != seg_id) [[unlikely]] {
                refresh_cached_segment_cold(*queue_, *state_, seg_id);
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

        if (use_local_fc || can_submit_ipc_batch) {
            int sys_err = 0;
            const ErrorCode try_ec = queue_->try_acquire_write_lock_fast_cb(cb, pre_locked, sys_err);
            if (try_ec != ErrorCode::Ok) [[unlikely]] {
                out.status = make_lock_error_status(*queue_, try_ec, sys_err);
                return out;
            }
            if (!pre_locked) {
                if (use_local_fc) {
                    // Level-1 In-Process Lock-Owned Zero-CAS Batch-FC
                    auto& my_slot = queue_->fc_slot(state_->fc_slot);
                    my_slot.batch_payloads = payloads.data();
                    my_slot.batch_crcs = crcs_ptr;
                    my_slot.batch_count = valid_count;
                    my_slot.batch_total_disk_bytes = total_disk_bytes;
                    my_slot.state.store(static_cast<uint32_t>(detail::FcSlotState::PendingBatch),
                                        std::memory_order_release);

                    const auto* st_ptr = reinterpret_cast<const uint32_t*>(&my_slot.state);
                    bool saw_fallback = false;
                    for (int spin = 0; spin < 512; ++spin) {
                        const uint32_t st = my_slot.state.load(std::memory_order_acquire);
                        if (st == static_cast<uint32_t>(detail::FcSlotState::Done)) [[likely]] {
                            return finish_combined_batch(
                                my_slot.result_seq, my_slot.result_seg_id,
                                my_slot.result_offset, my_slot.result_count);
                        }
                        if (st == static_cast<uint32_t>(detail::FcSlotState::SyncError)) [[unlikely]] {
                            out.first_sequence = my_slot.result_seq;
                            out.committed_count = my_slot.result_count;
                            out.status = make_fsync_unknown_status(
                                "combined batch committed to page cache but fdatasync failed",
                                my_slot.sync_errno);
                            return out;
                        }
                        if (st == static_cast<uint32_t>(detail::FcSlotState::Fallback)) [[unlikely]] {
                            saw_fallback = true;
                            break;
                        }
                        if ((((spin & 31) == 31) || spin >= 64) &&
                        !detail::ControlBlockHandle::is_lock_busy_hint_ptr(cb)) {
                            const ErrorCode retry_ec =
                                queue_->try_acquire_write_lock_fast_cb(cb, pre_locked, sys_err);
                            if (retry_ec != ErrorCode::Ok) [[unlikely]] {
                                out.status = make_lock_error_status(*queue_, retry_ec, sys_err);
                                return out;
                            }
                            if (pre_locked) {
                                break;
                            }
                        }
                        fc_wait_step(st_ptr, st, spin);
                    }

                    if (!pre_locked && !saw_fallback) {
                        const uint32_t st = my_slot.state.load(std::memory_order_acquire);
                        if (st == static_cast<uint32_t>(detail::FcSlotState::Done)) [[likely]] {
                            return finish_combined_batch(
                                my_slot.result_seq, my_slot.result_seg_id,
                                my_slot.result_offset, my_slot.result_count);
                        }
                        if (st == static_cast<uint32_t>(detail::FcSlotState::SyncError)) [[unlikely]] {
                            out.first_sequence = my_slot.result_seq;
                            out.committed_count = my_slot.result_count;
                            out.status = make_fsync_unknown_status(
                                "combined batch committed to page cache but fdatasync failed",
                                my_slot.sync_errno);
                            return out;
                        }
                        if (st != static_cast<uint32_t>(detail::FcSlotState::Fallback)) {
                            const ErrorCode lock_ec = queue_->acquire_write_lock_fast_cb(cb, sys_err);
                            if (lock_ec != ErrorCode::Ok) [[unlikely]] {
                                out.status = make_lock_error_status(*queue_, lock_ec, sys_err);
                                return out;
                            }
                            pre_locked = true;
                        }
                    }

                    if (pre_locked) {
                        const uint32_t st = my_slot.state.load(std::memory_order_relaxed);
                        if (st == static_cast<uint32_t>(detail::FcSlotState::Done)) {
                            const Sequence fseq = my_slot.result_seq;
                            const SegmentId fseg = my_slot.result_seg_id;
                            const uint64_t foff = my_slot.result_offset;
                            const size_t fcnt = my_slot.result_count;
                            detail::QueueImpl::release_write_lock_cb(cb);
                            queue_->control().notify_waiters_if_needed_ptr(cb, /*after_seq_cst_unlock=*/true);
                            return finish_combined_batch(fseq, fseg, foff, fcnt);
                        }
                        if (st == static_cast<uint32_t>(detail::FcSlotState::SyncError)) {
                            out.first_sequence = my_slot.result_seq;
                            out.committed_count = my_slot.result_count;
                            const int serr = my_slot.sync_errno;
                            detail::QueueImpl::release_write_lock_cb(cb);
                            queue_->control().notify_waiters_if_needed_ptr(cb, /*after_seq_cst_unlock=*/true);
                            out.status = make_fsync_unknown_status(
                                "combined batch committed to page cache but fdatasync failed", serr);
                            return out;
                        }
                        if (st == static_cast<uint32_t>(detail::FcSlotState::PendingBatch)) {
                            my_slot.state.store(static_cast<uint32_t>(detail::FcSlotState::Idle),
                                                std::memory_order_relaxed);
                        }
                    }
                } else if (can_submit_ipc_batch) {
                    // Level-2 Cross-Process Batch SHM IPC-FC (Lock-Owned Zero-CAS!)
                    auto& ipc_slot = cb->ipc_fc_slots[my_ipc_slot];
                    auto st_ref = std::atomic_ref<uint32_t>(ipc_slot.state);

                    if (use_crc) {
                        std::memcpy(ipc_slot.payload, crcs_ptr, valid_count * sizeof(uint32_t));
                    }
                    uint8_t* dst = ipc_slot.payload + detail::kIpcFcBatchHeaderBytes;
                    for (size_t i = 0; i < valid_count; ++i) {
                        const size_t plen = payloads[i].size();
                        ipc_slot.item_lens[i] = static_cast<uint16_t>(plen);
                        detail::copy_payload_fast(dst, payloads[i].data(), plen);
                        dst += plen;
                    }
                    ipc_slot.payload_len = static_cast<uint32_t>(total_payload_bytes);
                    ipc_slot.item_count = static_cast<uint16_t>(valid_count);
                    ipc_slot.flags = detail::kIpcFcFlagBatch |
                                     (use_crc ? detail::kIpcFcFlagUseCrc : 0U) |
                                     (is_fsync_every ? detail::kIpcFcFlagFsyncEveryRecord : 0U);
                    uint32_t next_gen = ipc_slot.req_gen + 1U;
                    if (next_gen == 0U) {
                        next_gen = 1U;
                    }
                    ipc_slot.req_gen = next_gen;
                    st_ref.store(static_cast<uint32_t>(detail::IpcFcState::Pending),
                                 std::memory_order_release);

                    bool saw_fallback = false;
                    for (int spin = 0; spin < 512; ++spin) {
                        const uint32_t st = st_ref.load(std::memory_order_acquire);
                        if (st == static_cast<uint32_t>(detail::IpcFcState::Done)) [[likely]] {
                            return finish_combined_batch(
                                ipc_slot.result_seq, ipc_slot.result_seg_id,
                                ipc_slot.result_offset, ipc_slot.result_count);
                        }
                        if (st == static_cast<uint32_t>(detail::IpcFcState::SyncError)) [[unlikely]] {
                            out.first_sequence = ipc_slot.result_seq;
                            out.committed_count = ipc_slot.result_count;
                            out.status = make_fsync_unknown_status(
                                "IPC combined batch committed to page cache but fdatasync failed",
                                ipc_slot.sync_errno);
                            return out;
                        }
                        if (st == static_cast<uint32_t>(detail::IpcFcState::Fallback)) [[unlikely]] {
                            saw_fallback = true;
                            break;
                        }
                        if ((((spin & 31) == 31) || spin >= 64) &&
                        !detail::ControlBlockHandle::is_lock_busy_hint_ptr(cb)) {
                            const ErrorCode retry_ec =
                                queue_->try_acquire_write_lock_fast_cb(cb, pre_locked, sys_err);
                            if (retry_ec != ErrorCode::Ok) [[unlikely]] {
                                out.status = make_lock_error_status(*queue_, retry_ec, sys_err);
                                return out;
                            }
                            if (pre_locked) {
                                break;
                            }
                        }
                        fc_wait_step(&ipc_slot.state, st, spin);
                    }

                    if (!pre_locked && !saw_fallback) {
                        const uint32_t st = st_ref.load(std::memory_order_acquire);
                        if (st == static_cast<uint32_t>(detail::IpcFcState::Done)) [[likely]] {
                            return finish_combined_batch(
                                ipc_slot.result_seq, ipc_slot.result_seg_id,
                                ipc_slot.result_offset, ipc_slot.result_count);
                        }
                        if (st == static_cast<uint32_t>(detail::IpcFcState::SyncError)) [[unlikely]] {
                            out.first_sequence = ipc_slot.result_seq;
                            out.committed_count = ipc_slot.result_count;
                            out.status = make_fsync_unknown_status(
                                "IPC combined batch committed to page cache but fdatasync failed",
                                ipc_slot.sync_errno);
                            return out;
                        }
                        if (st != static_cast<uint32_t>(detail::IpcFcState::Fallback)) {
                            const ErrorCode lock_ec = queue_->acquire_write_lock_fast_cb(cb, sys_err);
                            if (lock_ec != ErrorCode::Ok) [[unlikely]] {
                                out.status = make_lock_error_status(*queue_, lock_ec, sys_err);
                                return out;
                            }
                            pre_locked = true;
                        }
                    }

                    if (pre_locked) {
                        const uint32_t st = st_ref.load(std::memory_order_relaxed);
                        if (st == static_cast<uint32_t>(detail::IpcFcState::Done)) {
                            const Sequence fseq = ipc_slot.result_seq;
                            const SegmentId fseg = ipc_slot.result_seg_id;
                            const uint64_t foff = ipc_slot.result_offset;
                            const size_t fcnt = ipc_slot.result_count;
                            detail::QueueImpl::release_write_lock_cb(cb);
                            queue_->control().notify_waiters_if_needed_ptr(cb, /*after_seq_cst_unlock=*/true);
                            return finish_combined_batch(fseq, fseg, foff, fcnt);
                        }
                        if (st == static_cast<uint32_t>(detail::IpcFcState::SyncError)) {
                            out.first_sequence = ipc_slot.result_seq;
                            out.committed_count = ipc_slot.result_count;
                            const int serr = ipc_slot.sync_errno;
                            detail::QueueImpl::release_write_lock_cb(cb);
                            queue_->control().notify_waiters_if_needed_ptr(cb, /*after_seq_cst_unlock=*/true);
                            out.status = make_fsync_unknown_status(
                                "IPC combined batch committed to page cache but fdatasync failed", serr);
                            return out;
                        }
                        if (st == static_cast<uint32_t>(detail::IpcFcState::Pending)) {
                            st_ref.store(static_cast<uint32_t>(detail::IpcFcState::Idle),
                                         std::memory_order_relaxed);
                        }
                    }
                }
            }
        }

        if (!pre_locked) {
            int sys_err = 0;
            const ErrorCode lock_ec = queue_->acquire_write_lock_fast_cb(cb, sys_err);
            if (lock_ec != ErrorCode::Ok) [[unlikely]] {
                out.status = make_lock_error_status(*queue_, lock_ec, sys_err);
                return out;
            }
        }

        if (my_ipc_slot < detail::kMaxIpcFcSlots && !ipc_slot_ready) [[unlikely]] {
            queue_->activate_ipc_fc_slot_locked();
        }

        detail::TailCursor cur;
        if (!detail::QueueImpl::current_tail_fast_locked_cb(cb, state_->cached_segment, cur)) [[unlikely]] {
            auto resolved = queue_->resolve_tail_slow_locked(state_->cached_segment);
            if (!resolved) [[unlikely]] {
                detail::QueueImpl::release_write_lock_cb(cb);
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

            detail::Segment::StagedCommit staged[kMaxCombinerStaged];
            size_t idx = 0;
            size_t final_staged_count = 0;
            while (idx < valid_count) {
                const size_t chunk = std::min(valid_count - idx, kMaxCombinerStaged);
                for (size_t j = 0; j < chunk; ++j) {
                    const size_t plen = payloads[idx + j].size();
                    const uint64_t padded = (plen + 7ULL) & ~7ULL;
                    const uint64_t total = kRecordHeaderSize + padded;
                    uint64_t next_off = 0;
                    if (crcs_precomputed) {
                        const uint32_t pcrc = use_crc ? crcs_ptr[idx + j] : 0U;
                        next_off = detail::Segment::stage_record_deferred_unchecked(
                            base, cur_off, cur_seq, payloads[idx + j].data(), plen,
                            padded, total, use_crc, pcrc, /*clear_own_state_empty=*/(j > 0),
                            staged[j]);
                    } else {
                        next_off = detail::Segment::stage_record_fused_deferred_unchecked(
                            base, cur_off, cur_seq, payloads[idx + j].data(), plen,
                            padded, total, use_crc, /*clear_own_state_empty=*/(j > 0),
                            staged[j]);
                    }
                    prev_off = cur_off;
                    cur_off = next_off;
                    cur_seq += 1;
                }
                idx += chunk;
                if (idx < valid_count) {
                    detail::Segment::publish_deferred_commits_unchecked(
                        base, cur_off, staged, chunk, /*seq_cst_last=*/false);
                } else {
                    final_staged_count = chunk;
                }
            }

            const bool sweep_ipc_now =
                (my_ipc_slot < detail::kMaxIpcFcSlots) &&
                detail::ControlBlockHandle::has_ipc_fc_peers_ptr(cb, my_ipc_slot);
            if (use_local_fc || sweep_ipc_now) {
                cur.prev_record_offset = prev_off;
                cur.offset = cur_off;
                cur.next_sequence = cur_seq;
                auto sweep_out = run_combiner_sweep_and_unlock(
                    *queue_, cb, *state_, cur, staged, final_staged_count, kMaxCombinerStaged,
                    use_local_fc, sweep_ipc_now, my_ipc_slot, is_fsync_every,
                    /*two_pass=*/(valid_count >= 4));
                if (sweep_out.self_sync_failed) [[unlikely]] {
                    out.first_sequence = first_seq;
                    out.committed_count = valid_count;
                    out.status = make_fsync_unknown_status(
                        "batch committed to page cache but fdatasync failed",
                        sweep_out.self_sync_errno);
                    account_batch_metrics(valid_count, total_payload_bytes);
                    return out;
                }
            } else {
                detail::Segment::publish_deferred_commits_unchecked(
                    base, cur_off, staged, final_staged_count, /*seq_cst_last=*/false);
                detail::ControlBlockHandle::store_tail_hints_ptr(
                    cb, cur.segment_id, cur_off, cur_seq, prev_off);
                if (cur.segment_id == 0) {
                    queue_->maybe_wake_preheater_on_seg0(cur_off);
                }
                if (is_fsync_every) [[unlikely]] {
                    auto s = cur.segment->sync_data();
                    if (!s.ok()) {
                        detail::QueueImpl::release_write_lock_cb(cb);
                        out.first_sequence = first_seq;
                        out.committed_count = valid_count;
                        out.status = make_fsync_unknown_status(
                            "batch committed to page cache but fdatasync failed", s.sys_errno);
                        account_batch_metrics(valid_count, total_payload_bytes);
                        return out;
                    }
                }
                detail::QueueImpl::release_write_lock_cb(cb);
                queue_->control().notify_waiters_if_needed_ptr(cb, /*after_seq_cst_unlock=*/true);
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
        detail::QueueImpl::release_write_lock_cb(cb);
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
    } else if (queue_->control().is_corrupted()) {
        out.status = make_corrupted_status();
        return out;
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
            out.status = make_seq_exhausted_status();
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
                out.status = make_fsync_unknown_status(
                    "batch committed to page cache but fdatasync failed", s.sys_errno);
            }
        }
    }

    if (acquired_lock) {
        queue_->release_write_lock();
    }
    if (out.committed_count > 0) {
        if (state_->is_exclusive && state_->use_excl_membarrier && cb != nullptr) {
            queue_->control().notify_waiters_asymmetric_ptr(cb);
        } else {
            queue_->control().notify_waiters_if_needed(/*after_seq_cst_unlock=*/acquired_lock);
        }
    }
    return out;
}
#endif

std::optional<Sequence> Appender::last_appended_sequence() const noexcept {
    return state_ ? state_->last_appended : std::nullopt;
}

}  // namespace chroniclepulse
