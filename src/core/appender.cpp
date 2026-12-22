#include "chroniclepulse/appender.hpp"
#include "core/queue_impl.hpp"
#include "recovery/fault_injection.hpp"
#include "storage/crc32c.hpp"

#include <array>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

namespace chroniclepulse {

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
        st_ref->cached_segment = committed_seg;
    }
    const size_t ws = st_ref ? st_ref->metrics_stripe : 0;
    q_ref->metrics().inc_append_success(ws, actual_size);
    cleanup_after_commit();
    q_ref->control().notify_waiters_if_needed(/*after_seq_cst_unlock=*/true);
    if (st_ref && committed_seg) {
        q_ref->maybe_record_index_anchor_cached(
            *committed_seg, committed_seq, committed_off,
            st_ref->cached_index, st_ref->cached_index_seg_id);
    }
    return committed_seq;
}

Appender::Appender(std::shared_ptr<detail::QueueImpl> queue)
    : queue_(std::move(queue)),
      state_(std::make_shared<detail::AppenderState>(queue_.get())) {}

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
    if (!valid()) {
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

    // Compute payload CRC32C OUTSIDE the write lock to minimize critical section time!
    const bool use_crc = (queue_->config().checksum_mode == ChecksumMode::Crc32c);
    const uint32_t precomputed_crc =
        use_crc ? detail::crc32c(payload.data(), payload.size()) : 0U;

#if !CHRONICLEPULSE_ENABLE_FAULT_INJECTION
    const bool use_fc = (state_->fc_slot < detail::QueueImpl::kMaxFcSlots) &&
                        (queue_->active_appenders() > 1U) &&
                        (queue_->config().sync_mode == SyncMode::None);
    bool pre_locked = false;

    auto finish_combined_peer = [&](Sequence committed_seq,
                                    SegmentId seg_id,
                                    uint64_t rec_off) -> Sequence {
        if (!state_->cached_segment || state_->cached_segment->segment_id() != seg_id) {
            auto seg_res = queue_->get_or_open_segment(seg_id, true);
            if (seg_res.ok()) {
                state_->cached_segment = seg_res.value();
            }
        }
        if (state_->cached_segment && state_->cached_segment->segment_id() == seg_id) {
            queue_->maybe_record_index_anchor_cached(
                *state_->cached_segment, committed_seq, rec_off,
                state_->cached_index, state_->cached_index_seg_id);
        }
        state_->last_appended = committed_seq;
        queue_->metrics().inc_append_success(ws, payload.size());
        return committed_seq;
    };

    if (use_fc) {
        auto try_st = queue_->try_acquire_write_lock_and_recover(pre_locked);
        if (!try_st.ok()) [[unlikely]] {
            queue_->metrics().inc_append_errors(ws);
            return try_st;
        }
        if (!pre_locked) {
            // Another writer holds write_mutex: publish request to our private Flat Combining slot!
            auto& my_slot = queue_->fc_slot(state_->fc_slot);
            my_slot.payload_data = payload.data();
            my_slot.payload_len = payload.size();
            my_slot.precomputed_crc = precomputed_crc;
            my_slot.state.store(static_cast<uint32_t>(detail::FcSlotState::Pending),
                                std::memory_order_release);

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
                if (st == static_cast<uint32_t>(detail::FcSlotState::Fallback)) [[unlikely]] {
                    my_slot.state.store(static_cast<uint32_t>(detail::FcSlotState::Idle),
                                        std::memory_order_relaxed);
                    break;
                }
                if (st == static_cast<uint32_t>(detail::FcSlotState::Pending) &&
                    !queue_->control().is_lock_busy_hint()) {
                    uint32_t expected = static_cast<uint32_t>(detail::FcSlotState::Pending);
                    if (my_slot.state.compare_exchange_strong(
                            expected, static_cast<uint32_t>(detail::FcSlotState::Idle),
                            std::memory_order_acq_rel, std::memory_order_acquire)) {
                        auto retry_st = queue_->try_acquire_write_lock_and_recover(pre_locked);
                        if (!retry_st.ok()) [[unlikely]] {
                            queue_->metrics().inc_append_errors(ws);
                            return retry_st;
                        }
                        break;
                    }
                    continue;
                }
#if defined(__x86_64__) || defined(_M_X64)
                _mm_pause();
#endif
            }

            // Ensure our Pending request is withdrawn or awaited before leaving stack frame!
            uint32_t cur_st = my_slot.state.load(std::memory_order_acquire);
            if (cur_st != static_cast<uint32_t>(detail::FcSlotState::Idle)) {
                uint32_t expected = static_cast<uint32_t>(detail::FcSlotState::Pending);
                if (!my_slot.state.compare_exchange_strong(
                        expected, static_cast<uint32_t>(detail::FcSlotState::Idle),
                        std::memory_order_acq_rel, std::memory_order_acquire)) {
                    while ((expected = my_slot.state.load(std::memory_order_acquire)) ==
                           static_cast<uint32_t>(detail::FcSlotState::Claimed)) {
#if defined(__x86_64__) || defined(_M_X64)
                        _mm_pause();
#endif
                    }
                    my_slot.state.store(static_cast<uint32_t>(detail::FcSlotState::Idle),
                                        std::memory_order_relaxed);
                    if (expected == static_cast<uint32_t>(detail::FcSlotState::Done)) {
                        return finish_combined_peer(my_slot.result_seq, my_slot.result_seg_id,
                                                    my_slot.result_offset);
                    }
                }
            }
        }
    }

    if (!pre_locked) {
        auto lock_st = queue_->acquire_write_lock_and_recover();
        if (!lock_st.ok()) [[unlikely]] {
            queue_->metrics().inc_append_errors(ws);
            return lock_st;
        }
    }
#else
    auto lock_st = queue_->acquire_write_lock_and_recover();
    if (!lock_st.ok()) [[unlikely]] {
        queue_->metrics().inc_append_errors(ws);
        return lock_st;
    }
#endif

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
        // Fault before commit -> reset slot to Empty before unlocking.
        tail.segment->abort_write(tail.offset);
        unlock_if_held();
        queue_->metrics().inc_append_errors(ws);
        return next_off_res.status();
    }

    const Sequence committed_seq = tail.next_sequence;
    const uint64_t next_offset = next_off_res.value();

#if !CHRONICLEPULSE_ENABLE_FAULT_INJECTION
    if (use_fc) {
        // Combiner Sweep: commit any waiting in-process peer records directly in our hot L1 cache,
        // update control.shm tail hints ONCE, release write_mutex ONCE, THEN signal Done to peers!
        uint64_t cur_off = next_offset;
        Sequence cur_seq = committed_seq + 1;
        uint64_t prev_off = tail.offset;
        const auto checksum_mode = queue_->config().checksum_mode;
        const uint32_t bound = queue_->fc_slot_bound();
        std::array<uint32_t, detail::QueueImpl::kMaxFcSlots> completed_peers{};
        size_t completed_count = 0;

        for (int pass = 0; pass < 2; ++pass) {
            bool any_in_pass = false;
            for (uint32_t s = 0; s < bound; ++s) {
                if (s == state_->fc_slot) {
                    continue;
                }
                auto& peer = queue_->fc_slot(s);
                if (peer.state.load(std::memory_order_acquire) !=
                    static_cast<uint32_t>(detail::FcSlotState::Pending)) {
                    continue;
                }
                uint32_t expected = static_cast<uint32_t>(detail::FcSlotState::Pending);
                if (!peer.state.compare_exchange_strong(
                        expected, static_cast<uint32_t>(detail::FcSlotState::Claimed),
                        std::memory_order_acq_rel, std::memory_order_relaxed)) {
                    continue;
                }

                if (cur_seq == kInvalidSequence ||
                    !tail.segment->can_fit_record(cur_off, peer.payload_len)) [[unlikely]] {
                    peer.state.store(static_cast<uint32_t>(detail::FcSlotState::Fallback),
                                     std::memory_order_release);
                    continue;
                }

                auto peer_next = tail.segment->write_and_commit(
                    cur_off, cur_seq, ByteSpan(peer.payload_data, peer.payload_len),
                    checksum_mode, peer.precomputed_crc, use_crc);
                if (!peer_next) [[unlikely]] {
                    tail.segment->abort_write(cur_off);
                    peer.state.store(static_cast<uint32_t>(detail::FcSlotState::Fallback),
                                     std::memory_order_release);
                    continue;
                }

                peer.result_seq = cur_seq;
                peer.result_seg_id = tail.segment_id;
                peer.result_offset = cur_off;
                if (completed_count < completed_peers.size()) {
                    completed_peers[completed_count++] = s;
                } else {
                    // Safety valve if >16 peers across 2 passes: store hints before waking early peer.
                    queue_->control().store_tail_hints(tail.segment_id, peer_next.value(),
                                                       cur_seq + 1, cur_off);
                    peer.state.store(static_cast<uint32_t>(detail::FcSlotState::Done),
                                     std::memory_order_release);
                }

                prev_off = cur_off;
                cur_off = peer_next.value();
                cur_seq += 1;
                any_in_pass = true;
            }
            if (!any_in_pass) {
                break;
            }
        }

        queue_->control().store_tail_hints(tail.segment_id, cur_off, cur_seq, prev_off);
        if (tail.segment_id == 0) {
            queue_->maybe_wake_preheater_on_seg0(cur_off);
        }
        unlock_if_held();

        for (size_t i = 0; i < completed_count; ++i) {
            queue_->fc_slot(completed_peers[i])
                .state.store(static_cast<uint32_t>(detail::FcSlotState::Done),
                             std::memory_order_release);
        }
        queue_->control().notify_waiters_if_needed(/*after_seq_cst_unlock=*/true);

        queue_->maybe_record_index_anchor_cached(
            *tail.segment, committed_seq, tail.offset,
            state_->cached_index, state_->cached_index_seg_id);
        state_->last_appended = committed_seq;
        state_->cached_segment = tail.segment;
        queue_->metrics().inc_append_success(ws, payload.size());
        return committed_seq;
    }
#endif

    // Post-commit pause point (record is ALREADY visible to readers!)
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

    if (queue_->config().sync_mode == SyncMode::FsyncEveryRecord) [[unlikely]] {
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

    // Record auxiliary sparse index anchor OUTSIDE the global write lock using thread-cached SparseIndex!
    queue_->maybe_record_index_anchor_cached(
        *tail.segment, committed_seq, tail.offset,
        state_->cached_index, state_->cached_index_seg_id);

    state_->last_appended = committed_seq;
    state_->cached_segment = tail.segment;
    queue_->metrics().inc_append_success(ws, payload.size());
    return committed_seq;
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

    auto lock_st = queue_->acquire_write_lock_and_recover();
    if (!lock_st.ok()) {
        queue_->metrics().inc_append_errors(ws);
        return lock_st;
    }

    auto tail_res = queue_->current_tail_locked(state_->cached_segment);
    if (!tail_res) {
        queue_->release_write_lock();
        queue_->metrics().inc_append_errors(ws);
        return tail_res.status();
    }
    detail::TailLocation tail = std::move(tail_res.value());
    if (tail.next_sequence == kInvalidSequence) {
        queue_->release_write_lock();
        queue_->metrics().inc_append_errors(ws);
        return Status::Error(ErrorCode::SequenceExhausted, "sequence space exhausted");
    }

    auto ready_res = queue_->ensure_space_for_record_locked(tail, payload_size);
    if (!ready_res) {
        queue_->release_write_lock();
        queue_->metrics().inc_append_errors(ws);
        return ready_res.status();
    }
    tail = std::move(ready_res.value());

    MutableByteSpan buf = tail.segment->begin_in_place_write(tail.offset, payload_size);

    WriteReservation res;
    res.queue_ = queue_;
    res.appender_state_ = state_;
    res.segment_ = tail.segment;
    res.record_offset_ = tail.offset;
    res.sequence_ = tail.next_sequence;
    res.buffer_ = buf;
    res.lock_held_ = true;
    res.active_ = true;
    state_->has_active_reservation = true;
    return res;
}

#if CHRONICLEPULSE_ENABLE_BATCH
BatchResult Appender::append_batch(std::span<const ByteSpan> payloads,
                                   const BatchOptions& options) {
    BatchResult out;
    if (!valid()) {
        out.status = Status::Error(ErrorCode::InvalidArgument, "appender is not valid");
        return out;
    }
    if (state_->has_active_reservation) {
        out.status = Status::Error(ErrorCode::ActiveReservation,
                                   "cannot append_batch while WriteReservation is active");
        return out;
    }
    if (options.max_messages == 0) {
        out.status = Status::Error(ErrorCode::InvalidArgument, "max_messages must be >= 1");
        return out;
    }
    if (payloads.empty()) {
        out.status = Status::Ok();
        return out;
    }

    // Validate batch bounds & precompute CRCs OUTSIDE the write lock (stack buffer for <= 64).
    const size_t limit = std::min(payloads.size(), options.max_messages);
    const bool use_crc = (queue_->config().checksum_mode == ChecksumMode::Crc32c);
    std::array<uint32_t, 64> stack_crcs{};
    std::vector<uint32_t> heap_crcs;
    uint32_t* crcs_ptr = stack_crcs.data();
    if (use_crc) {
        if (limit > stack_crcs.size()) {
            heap_crcs.resize(limit);
            crcs_ptr = heap_crcs.data();
        }
        size_t total_bytes = 0;
        for (size_t i = 0; i < limit; ++i) {
            if (payloads[i].size() > queue_->config().max_message_size) {
                break;
            }
            if (i > 0 && total_bytes + payloads[i].size() > options.max_bytes) {
                break;
            }
            total_bytes += payloads[i].size();
            crcs_ptr[i] = detail::crc32c(payloads[i].data(), payloads[i].size());
        }
    }

    auto lock_st = queue_->acquire_write_lock_and_recover();
    if (!lock_st.ok()) {
        out.status = lock_st;
        return out;
    }

    auto tail_res = queue_->current_tail_locked(state_->cached_segment);
    if (!tail_res) {
        queue_->release_write_lock();
        out.status = tail_res.status();
        return out;
    }
    detail::TailLocation tail = std::move(tail_res.value());

    const size_t ws = state_->metrics_stripe;
    size_t batch_bytes = 0;
    for (size_t i = 0; i < limit; ++i) {
        const ByteSpan payload = payloads[i];
        if (i > 0 && batch_bytes + payload.size() > options.max_bytes) {
            break;
        }
        queue_->metrics().inc_append_calls(ws);

        uint64_t padded = 0;
        uint64_t total = 0;
        if (payload.size() > queue_->config().max_message_size ||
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

        uint32_t pre_crc = use_crc ? crcs_ptr[i] : 0U;
        auto next_off_res = tail.segment->write_and_commit(
            tail.offset, tail.next_sequence, payload, queue_->config().checksum_mode,
            pre_crc, use_crc);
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

        queue_->maybe_record_index_anchor_cached(
            *tail.segment, tail.next_sequence, tail.offset,
            state_->cached_index, state_->cached_index_seg_id);
        tail.prev_record_offset = tail.offset;
        tail.offset = next_off_res.value();
        tail.next_sequence += 1;

        state_->last_appended = tail.next_sequence - 1;
        state_->cached_segment = tail.segment;
        queue_->metrics().inc_append_success(ws, payload.size());
    }

    if (out.committed_count > 0) {
        queue_->control().store_tail_hints(tail.segment_id, tail.offset,
                                           tail.next_sequence, tail.prev_record_offset);
        if (queue_->config().sync_mode == SyncMode::FsyncEveryRecord) {
            auto s = tail.segment->sync_data();
            if (!s.ok()) {
                out.status = Status::Error(ErrorCode::OutcomeUnknown,
                                           "batch committed to page cache but fdatasync failed",
                                           s.sys_errno, OutcomeCertainty::Unknown);
            }
        }
    }

    queue_->release_write_lock();
    if (out.committed_count > 0) {
        queue_->control().notify_waiters_if_needed(/*after_seq_cst_unlock=*/true);
    }
    return out;
}
#endif

std::optional<Sequence> Appender::last_appended_sequence() const noexcept {
    return state_ ? state_->last_appended : std::nullopt;
}

}  // namespace chroniclepulse
