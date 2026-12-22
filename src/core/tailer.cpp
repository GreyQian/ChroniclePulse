#include "chroniclepulse/tailer.hpp"
#include "core/queue_impl.hpp"

#include <chrono>
#include <cstring>
#include <thread>

namespace chroniclepulse {

ReadView::ReadView(ReadView&& other) noexcept
    : segment_(std::move(other.segment_)),
      tailer_state_(std::move(other.tailer_state_)),
      sequence_(other.sequence_),
      segment_id_(other.segment_id_),
      next_offset_(other.next_offset_),
      payload_(other.payload_),
      valid_(other.valid_),
      advanced_(other.advanced_) {
    other.valid_ = false;
    other.advanced_ = true;
    other.payload_ = {};
}

ReadView& ReadView::operator=(ReadView&& other) noexcept {
    if (this != &other) {
        if (valid_ && !advanced_ && tailer_state_) {
            tailer_state_->has_active_view = false;
        }
        segment_ = std::move(other.segment_);
        tailer_state_ = std::move(other.tailer_state_);
        sequence_ = other.sequence_;
        segment_id_ = other.segment_id_;
        next_offset_ = other.next_offset_;
        payload_ = other.payload_;
        valid_ = other.valid_;
        advanced_ = other.advanced_;
        other.valid_ = false;
        other.advanced_ = true;
        other.payload_ = {};
    }
    return *this;
}

ReadView::~ReadView() {
    if (valid_ && !advanced_ && tailer_state_) {
        // Released without advance(): cursor intentionally stays at sequence_ so next poll rereads!
        tailer_state_->has_active_view = false;
    }
}

void ReadView::advance() noexcept {
    if (!valid_ || advanced_) {
        return;
    }
    if (tailer_state_) {
        tailer_state_->current_offset = next_offset_;
        tailer_state_->next_sequence = sequence_ + 1;
        tailer_state_->has_active_view = false;
    }
    advanced_ = true;
}

Tailer::Tailer(std::shared_ptr<detail::QueueImpl> queue,
               std::shared_ptr<detail::TailerState> state)
    : queue_(std::move(queue)), state_(std::move(state)) {}

Tailer::Tailer(Tailer&& other) noexcept = default;
Tailer& Tailer::operator=(Tailer&& other) noexcept = default;

Tailer::~Tailer() {
    // Intentionally does NOT auto-checkpoint named subscriptions!
    if (state_) {
        state_->named_lock.unlock();
    }
}

bool Tailer::valid() const noexcept {
    return queue_ != nullptr && state_ != nullptr;
}

Result<ReadView> Tailer::poll() {
    if (!valid()) {
        return Status::Error(ErrorCode::InvalidArgument, "tailer is not valid");
    }
    if (state_->has_active_view) {
        return Status::Error(ErrorCode::ActiveView,
                             "cannot poll while a previous ReadView is still active");
    }

    const bool verify_crc = (queue_->config().checksum_mode == ChecksumMode::Crc32c);
    const uint64_t max_len = queue_->config().max_message_size;

    while (true) {
        if (!state_->cached_segment ||
            state_->cached_segment->segment_id() != state_->current_segment_id) {
            auto seg_res = queue_->get_or_open_segment(state_->current_segment_id, false);
            if (!seg_res) {
                return seg_res.status();
            }
            state_->cached_segment = seg_res.value();
        }

        auto slot = state_->cached_segment->inspect_slot(
            state_->current_offset, state_->next_sequence, max_len, verify_crc);

        if (slot.kind == detail::ReadRecordResult::Kind::Committed) {
            ReadView view;
            view.segment_ = state_->cached_segment;
            view.tailer_state_ = state_;
            view.sequence_ = slot.sequence;
            view.segment_id_ = state_->current_segment_id;
            view.next_offset_ = slot.next_offset;
            view.payload_ = slot.payload;
            view.valid_ = true;
            view.advanced_ = false;
            state_->has_active_view = true;
            queue_->metrics().inc_poll_hits(slot.payload.size());
            return view;
        }

        if (slot.kind == detail::ReadRecordResult::Kind::Sealed) {
            auto next_seg = queue_->get_or_open_segment(slot.sealed.next_segment_id, false);
            if (!next_seg) {
                return next_seg.status();
            }
            if (next_seg.value()->base_sequence() != slot.sealed.next_base_sequence) {
                return Status::Error(ErrorCode::CorruptedData,
                                     "sealed next_base_sequence does not match next segment header");
            }
            state_->cached_segment = next_seg.value();
            state_->current_segment_id = slot.sealed.next_segment_id;
            state_->current_offset = kSegmentHeaderSize;
            continue;
        }

        if (slot.kind == detail::ReadRecordResult::Kind::NoData) {
            queue_->metrics().inc_poll_empty();
            return Status::Error(ErrorCode::NoData);
        }

        return slot.error;
    }
}

Result<Sequence> Tailer::poll_copy(std::vector<std::byte>& out_payload) {
    auto view_res = poll();
    if (!view_res) {
        return view_res.status();
    }
    ReadView view = std::move(view_res.value());
    out_payload.resize(view.size());
    if (!out_payload.empty()) {
        std::memcpy(out_payload.data(), view.payload().data(), view.size());
    }
    const Sequence seq = view.sequence();
    view.advance();
    return seq;
}

Result<ReadView> Tailer::poll_wait(std::chrono::nanoseconds timeout) {
    if (!valid()) {
        return Status::Error(ErrorCode::InvalidArgument, "tailer is not valid");
    }

    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (true) {
        auto res = poll();
        if (res.ok()) {
            state_->wait_strategy.reset();
            return res;
        }
        if (res.error_code() != ErrorCode::NoData) {
            return res;
        }

        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return Status::Error(ErrorCode::NoData);
        }

        if (!state_->wait_strategy.step_nonblocking()) {
            continue;
        }

        auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now);
        auto cap = std::chrono::microseconds(state_->wait_strategy.config().futex_timeout_us);
        auto wait_ns = std::min(remaining, std::chrono::duration_cast<std::chrono::nanoseconds>(cap));

        auto* notify_ptr = queue_->control().notify_seq_ptr();
        auto* waiters_ptr = queue_->control().waiter_count_ptr();
        if (notify_ptr != nullptr && waiters_ptr != nullptr && wait_ns.count() > 0) {
            uint32_t observed = notify_ptr->load(std::memory_order_acquire);
            waiters_ptr->fetch_add(1, std::memory_order_seq_cst);
            // Dekker re-check AFTER seq_cst waiter_count++ prevents lost wakeups!
            auto recheck = poll();
            if (recheck.ok() || recheck.error_code() != ErrorCode::NoData) {
                waiters_ptr->fetch_sub(1, std::memory_order_release);
                if (recheck.ok()) {
                    state_->wait_strategy.reset();
                }
                return recheck;
            }
            WaitStrategy::futex_wait(notify_ptr, observed, wait_ns);
            waiters_ptr->fetch_sub(1, std::memory_order_release);
        } else if (wait_ns.count() > 0) {
            std::this_thread::sleep_for(
                std::min(wait_ns, std::chrono::nanoseconds(50'000)));
        }
    }
}

Status Tailer::seek(Sequence target_sequence) {
    if (!valid()) {
        return Status::Error(ErrorCode::InvalidArgument, "tailer is not valid");
    }
    if (state_->has_active_view) {
        return Status::Error(ErrorCode::ActiveView,
                             "cannot seek while a ReadView is active");
    }
    if (state_->is_named) {
        return Status::Error(ErrorCode::Unsupported,
                             "seek() is restricted to anonymous tailers; open an anonymous tailer for ad-hoc replay");
    }

    // M2 linear scan from seg 0 (M3 upgrades to sparse index lookup).
    auto seg0 = queue_->get_or_open_segment(0, false);
    if (!seg0) {
        return seg0.status();
    }
    auto seg = seg0.value();
    uint64_t off = kSegmentHeaderSize;
    Sequence cur_seq = 0;
    const bool verify_crc = (queue_->config().checksum_mode == ChecksumMode::Crc32c);
    const uint64_t max_len = queue_->config().max_message_size;

    while (cur_seq < target_sequence) {
        auto slot = seg->inspect_slot(off, cur_seq, max_len, verify_crc);
        if (slot.kind == detail::ReadRecordResult::Kind::Committed) {
            off = slot.next_offset;
            cur_seq = slot.sequence + 1;
            continue;
        }
        if (slot.kind == detail::ReadRecordResult::Kind::Sealed) {
            auto next_seg = queue_->get_or_open_segment(slot.sealed.next_segment_id, false);
            if (!next_seg) {
                return next_seg.status();
            }
            seg = next_seg.value();
            off = kSegmentHeaderSize;
            continue;
        }
        if (slot.kind == detail::ReadRecordResult::Kind::NoData) {
            return Status::Error(ErrorCode::OutOfRange,
                                 "seek target sequence exceeds committed tail");
        }
        return slot.error;
    }

    state_->cached_segment = seg;
    state_->current_segment_id = seg->segment_id();
    state_->current_offset = off;
    state_->next_sequence = target_sequence;
    return Status::Ok();
}

Status Tailer::seek_to_start() {
    return seek(0);
}

Status Tailer::seek_to_end() {
    if (!valid()) {
        return Status::Error(ErrorCode::InvalidArgument, "tailer is not valid");
    }
    if (state_->has_active_view) {
        return Status::Error(ErrorCode::ActiveView,
                             "cannot seek_to_end while a ReadView is active");
    }
    if (state_->is_named) {
        return Status::Error(ErrorCode::Unsupported,
                             "seek_to_end() is restricted to anonymous tailers");
    }
    auto tail = queue_->scan_committed_tail_lockfree();
    if (!tail) {
        return tail.status();
    }
    state_->cached_segment = tail.value().segment;
    state_->current_segment_id = tail.value().segment_id;
    state_->current_offset = tail.value().offset;
    state_->next_sequence = tail.value().next_sequence;
    return Status::Ok();
}

Status Tailer::checkpoint() {
    if (!valid()) {
        return Status::Error(ErrorCode::InvalidArgument, "tailer is not valid");
    }
    if (!state_->is_named) {
        return Status::Error(ErrorCode::Unsupported,
                             "checkpoint() is only supported for named subscriptions");
    }
    return Status::Error(ErrorCode::Unsupported, "named checkpointing enabled in M5");
}

Sequence Tailer::next_sequence() const noexcept {
    return state_ ? state_->next_sequence : 0;
}

std::optional<Sequence> Tailer::last_checkpointed_sequence() const noexcept {
    return state_ ? state_->last_checkpointed : std::nullopt;
}

bool Tailer::is_named() const noexcept {
    return state_ ? state_->is_named : false;
}

std::string_view Tailer::name() const noexcept {
    return state_ ? std::string_view(state_->name) : std::string_view{};
}

QueueId Tailer::queue_id() const noexcept {
    return queue_ ? queue_->queue_id() : QueueId{};
}

}  // namespace chroniclepulse
