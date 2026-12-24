#include "chroniclepulse/tailer.hpp"
#include "checkpoint/checkpoint_store.hpp"
#include "core/queue_impl.hpp"
#include "storage/crc32c.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#if defined(__SSE4_2__)
#include <nmmintrin.h>
#endif
#endif

namespace chroniclepulse {

namespace {

template <typename T>
inline void acquire_borrowed_with_token(detail::BiasedRefBase<T>& ref, uint64_t tok) noexcept {
    uint64_t owner = ref.owner_thread_token.load(std::memory_order_relaxed);
    if (owner == 0 && !ref.owner_detached.load(std::memory_order_relaxed)) [[unlikely]] {
        ref.owner_thread_token.store(tok, std::memory_order_relaxed);
        owner = tok;
    }
    if (tok == owner && !ref.owner_detached.load(std::memory_order_relaxed)) [[likely]] {
        if (ref.local_credit == 0) [[unlikely]] {
            ref.shared_refs.fetch_add(detail::BiasedRefBase<T>::kRefBias,
                                      std::memory_order_relaxed);
            ref.local_credit += detail::BiasedRefBase<T>::kRefBias;
        }
        --ref.local_credit;
        return;
    }
    ref.shared_refs.fetch_add(1, std::memory_order_relaxed);
}

template <typename T>
inline void release_borrowed_with_token(detail::BiasedRefBase<T>& ref, uint64_t tok) noexcept {
    if (tok == ref.owner_thread_token.load(std::memory_order_relaxed) &&
        !ref.owner_detached.load(std::memory_order_relaxed)) [[likely]] {
        ++ref.local_credit;
        return;
    }
    if (ref.shared_refs.fetch_sub(1, std::memory_order_acq_rel) == 1ULL) {
        delete static_cast<T*>(&ref);
    }
}

// Bounds (offset + kRecordHeaderSize + padded_len + kSealReserveSize <= seg_cap) MUST ALREADY
// be validated before invoking this helper.
// On x86_64 SSE4.2, interleaves the 4-op RecordHeader CRC32C chain with the independent
// small-payload (32..128B) CRC32C chain so both execute concurrently on the 1/cycle (3-cycle lat)
// hardware CRC32 unit, hiding header CRC latency completely.
[[nodiscard]] inline bool verify_header_and_payload_crc_ilp(
    uint64_t word,
    uint64_t seq,
    uint32_t stored_payload_crc,
    uint32_t stored_header_crc,
    uint64_t aux,
    const std::byte* payload_ptr,
    size_t payload_len,
    bool verify_payload) noexcept {
#if defined(__SSE4_2__) && (defined(__x86_64__) || defined(_M_X64))
    if (verify_payload && payload_len >= 32 && payload_len <= 128) [[likely]] {
        const auto* p = reinterpret_cast<const uint8_t*>(payload_ptr);
        uint64_t v0 = 0;
        uint64_t v1 = 0;
        uint64_t v2 = 0;
        uint64_t v3 = 0;
        std::memcpy(&v0, p + 0, 8);
        std::memcpy(&v1, p + 8, 8);
        std::memcpy(&v2, p + 16, 8);
        std::memcpy(&v3, p + 24, 8);

        uint64_t hcrc = 0xFFFFFFFFULL;
        uint64_t pcrc = 0xFFFFFFFFULL;

        hcrc = _mm_crc32_u64(hcrc, word);
        pcrc = _mm_crc32_u64(pcrc, v0);
        hcrc = _mm_crc32_u64(hcrc, seq);
        pcrc = _mm_crc32_u64(pcrc, v1);
        hcrc = _mm_crc32_u32(static_cast<uint32_t>(hcrc), stored_payload_crc);
        pcrc = _mm_crc32_u64(pcrc, v2);
        hcrc = _mm_crc32_u64(hcrc, aux);
        pcrc = _mm_crc32_u64(pcrc, v3);

        if (aux != 0 || stored_header_crc != static_cast<uint32_t>(~hcrc)) [[unlikely]] {
            return false;
        }

        size_t i = 32;
        for (; i + 8 <= payload_len; i += 8) {
            uint64_t v = 0;
            std::memcpy(&v, p + i, 8);
            pcrc = _mm_crc32_u64(pcrc, v);
        }
        if (i + 4 <= payload_len) {
            uint32_t v = 0;
            std::memcpy(&v, p + i, 4);
            pcrc = _mm_crc32_u32(static_cast<uint32_t>(pcrc), v);
            i += 4;
        }
        if (i + 2 <= payload_len) {
            uint16_t v = 0;
            std::memcpy(&v, p + i, 2);
            pcrc = _mm_crc32_u16(static_cast<uint32_t>(pcrc), v);
            i += 2;
        }
        if (i < payload_len) {
            pcrc = _mm_crc32_u8(static_cast<uint32_t>(pcrc), p[i]);
        }
        return static_cast<uint32_t>(~pcrc) == stored_payload_crc;
    }
#endif
    const uint32_t expected_hcrc =
        detail::compute_record_header_crc(word, seq, stored_payload_crc, aux);
    if (aux != 0 || stored_header_crc != expected_hcrc) [[unlikely]] {
        return false;
    }
    if (verify_payload) {
        const uint32_t actual_crc = detail::crc32c_inline(payload_ptr, payload_len);
        if (actual_crc != stored_payload_crc) [[unlikely]] {
            return false;
        }
    }
    return true;
}

}  // namespace

ReadView::ReadView(ReadView&& other) noexcept
    : segment_pin_(other.segment_pin_),
      tailer_state_(other.tailer_state_),
      sequence_(other.sequence_),
      segment_id_(other.segment_id_),
      next_offset_(other.next_offset_),
      payload_(other.payload_),
      valid_(other.valid_),
      advanced_(other.advanced_) {
    other.segment_pin_ = nullptr;
    other.tailer_state_ = nullptr;
    other.valid_ = false;
    other.advanced_ = true;
    other.payload_ = {};
}

ReadView& ReadView::operator=(ReadView&& other) noexcept {
    if (this != &other) {
        if (valid_ && !advanced_ && tailer_state_ != nullptr) {
            tailer_state_->has_active_view.store(false, std::memory_order_release);
        }
        if (segment_pin_ != nullptr || tailer_state_ != nullptr) {
            const uint64_t tok = detail::current_thread_token();
            if (segment_pin_ != nullptr) {
                release_borrowed_with_token(*segment_pin_, tok);
            }
            if (tailer_state_ != nullptr) {
                release_borrowed_with_token(*tailer_state_, tok);
            }
        }

        segment_pin_ = other.segment_pin_;
        tailer_state_ = other.tailer_state_;
        sequence_ = other.sequence_;
        segment_id_ = other.segment_id_;
        next_offset_ = other.next_offset_;
        payload_ = other.payload_;
        valid_ = other.valid_;
        advanced_ = other.advanced_;

        other.segment_pin_ = nullptr;
        other.tailer_state_ = nullptr;
        other.valid_ = false;
        other.advanced_ = true;
        other.payload_ = {};
    }
    return *this;
}

ReadView::~ReadView() {
    if (valid_ && !advanced_ && tailer_state_ != nullptr) {
        // Released without advance(): cursor intentionally stays at sequence_ so next poll rereads!
        tailer_state_->has_active_view.store(false, std::memory_order_release);
    }
    if (segment_pin_ != nullptr || tailer_state_ != nullptr) [[likely]] {
        const uint64_t tok = detail::current_thread_token();
        if (segment_pin_ != nullptr) [[likely]] {
            release_borrowed_with_token(*segment_pin_, tok);
        }
        if (tailer_state_ != nullptr) [[likely]] {
            release_borrowed_with_token(*tailer_state_, tok);
        }
    }
}

void ReadView::advance() noexcept {
    if (!valid_ || advanced_) {
        return;
    }
    if (tailer_state_ != nullptr) [[likely]] {
        tailer_state_->current_offset = next_offset_;
        tailer_state_->next_sequence = sequence_ + 1;
        tailer_state_->has_active_view.store(false, std::memory_order_release);
    }
    advanced_ = true;
}

Tailer::Tailer(std::shared_ptr<detail::QueueImpl> queue,
               detail::TailerState* state) noexcept
    : queue_(std::move(queue)), state_(state) {}

Tailer::Tailer(Tailer&& other) noexcept
    : queue_(std::move(other.queue_)), state_(other.state_) {
    if (state_ != nullptr) {
        state_->flush_bias_before_owner_move();
        if (state_->cached_pin != nullptr) {
            state_->cached_pin->flush_bias_before_owner_move();
        }
    }
    other.state_ = nullptr;
}

Tailer& Tailer::operator=(Tailer&& other) noexcept {
    if (this != &other) {
        if (state_ != nullptr) {
            state_->named_lock.unlock();
            state_->metrics_owner = nullptr;
            if (queue_) {
                queue_->metrics().release_reader_stripe(state_->metrics_stripe);
            }
            state_->release_owner();
        }
        queue_ = std::move(other.queue_);
        state_ = other.state_;
        if (state_ != nullptr) {
            state_->flush_bias_before_owner_move();
            if (state_->cached_pin != nullptr) {
                state_->cached_pin->flush_bias_before_owner_move();
            }
        }
        other.state_ = nullptr;
    }
    return *this;
}

Tailer::~Tailer() {
    // Intentionally does NOT auto-checkpoint named subscriptions!
    if (state_ != nullptr) {
        state_->named_lock.unlock();
        // Release metrics stripe while QueueImpl is guaranteed still alive via queue_!
        state_->metrics_owner = nullptr;
        if (queue_) {
            queue_->metrics().release_reader_stripe(state_->metrics_stripe);
        }
        state_->release_owner();
        state_ = nullptr;
    }
}

bool Tailer::valid() const noexcept {
    return queue_ != nullptr && state_ != nullptr;
}

// Cold path split out of Tailer::poll() so the hot path has zero ReadRecordResult 64B stack init,
// zero vzeroupper, zero std::shared_ptr temporaries, and no stack protector overhead.
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static Result<ReadView> poll_slow_path(detail::QueueImpl* queue,
                                       detail::TailerState* state,
                                       ReadView (*make_view)(detail::SegmentPin*,
                                                             detail::TailerState*,
                                                             Sequence,
                                                             SegmentId,
                                                             uint64_t,
                                                             ByteSpan) noexcept) {
    const bool verify_crc = (queue->config().checksum_mode == ChecksumMode::Crc32c);
    const uint64_t max_len = queue->config().max_message_size;

    while (true) {
        if (!state->cached_segment ||
            state->cached_segment->segment_id() != state->current_segment_id) {
            auto seg_res = queue->get_or_open_segment(state->current_segment_id, false);
            if (!seg_res) {
                return seg_res.status();
            }
            state->reset_cached_pin(seg_res.value());
        } else if (state->cached_pin == nullptr ||
                   state->cached_pin->segment != state->cached_segment) {
            state->reset_cached_pin(state->cached_segment);
        }

        auto slot = state->cached_segment->inspect_slot(
            state->current_offset, state->next_sequence, max_len, verify_crc);

        if (slot.kind == detail::ReadRecordResult::Kind::Committed) {
            const uint64_t tok = detail::current_thread_token();
            acquire_borrowed_with_token(*state->cached_pin, tok);
            acquire_borrowed_with_token(*state, tok);
            state->has_active_view.store(true, std::memory_order_relaxed);
            queue->metrics().inc_poll_hits(state->metrics_stripe, slot.payload.size());
            return make_view(state->cached_pin, state, slot.sequence,
                             state->current_segment_id, slot.next_offset, slot.payload);
        }

        if (slot.kind == detail::ReadRecordResult::Kind::NoData) {
            queue->metrics().inc_poll_empty(state->metrics_stripe);
            return Status::Error(ErrorCode::NoData);
        }

        if (slot.kind == detail::ReadRecordResult::Kind::Sealed) {
            auto next_seg = queue->get_or_open_segment(slot.sealed.next_segment_id, false);
            if (!next_seg) {
                return next_seg.status();
            }
            if (next_seg.value()->base_sequence() != slot.sealed.next_base_sequence) [[unlikely]] {
                return Status::Error(ErrorCode::CorruptedData,
                                     "sealed next_base_sequence does not match next segment header");
            }
            state->reset_cached_pin(next_seg.value());
            state->current_segment_id = slot.sealed.next_segment_id;
            state->current_offset = kSegmentHeaderSize;
            continue;
        }

        return slot.to_error_status();
    }
}

Result<ReadView> Tailer::poll() {
    if (!valid()) [[unlikely]] {
        return Status::Error(ErrorCode::InvalidArgument, "tailer is not valid");
    }
    detail::TailerState* st = state_;
    if (st->has_active_view.load(std::memory_order_acquire)) [[unlikely]] {
        return Status::Error(ErrorCode::ActiveView,
                             "cannot poll while a previous ReadView is still active");
    }

    auto make_view = [](detail::SegmentPin* pin, detail::TailerState* s, Sequence seq,
                        SegmentId seg_id, uint64_t next_off, ByteSpan data) noexcept -> ReadView {
        return ReadView(pin, s, seq, seg_id, next_off, data);
    };

    detail::Segment* seg = st->cached_segment.get();
    detail::SegmentPin* pin = st->cached_pin;
    const SegmentId cur_seg_id = st->current_segment_id;
    if (seg == nullptr || seg->segment_id() != cur_seg_id ||
        pin == nullptr || pin->segment.get() != seg) [[unlikely]] {
        return poll_slow_path(queue_.get(), st, make_view);
    }

    const uint64_t off = st->current_offset;
    const uint64_t* sw_ptr = seg->state_word_ptr(off);
    if (sw_ptr == nullptr) [[unlikely]] {
        return poll_slow_path(queue_.get(), st, make_view);
    }

    const uint64_t word =
        std::atomic_ref<uint64_t>(*const_cast<uint64_t*>(sw_ptr)).load(std::memory_order_acquire);
    const uint8_t state_raw = detail::decode_state_raw(word);

    if (state_raw == static_cast<uint8_t>(detail::RecordState::Committed)) [[likely]] {
        const uint8_t flags = detail::decode_flags(word);
        const uint64_t payload_len = detail::decode_payload_length(word);
        const auto& cfg = queue_->config();
        const uint64_t max_len = cfg.max_message_size;
        const uint64_t seg_cap = seg->capacity();

        if ((flags & ~detail::kRecordFlagHasCrc32c) == 0U && payload_len <= max_len) [[likely]] {
            const uint64_t padded_len = (payload_len + (kRecordAlignment - 1ULL)) &
                                        ~(kRecordAlignment - 1ULL);
            const uint64_t total_size = kRecordHeaderSize + padded_len;
            if (total_size <= seg_cap - off &&
                (seg_cap - (off + total_size)) >= kSealReserveSize) [[likely]] {
                const auto* hdr = reinterpret_cast<const detail::RecordHeader*>(sw_ptr);
                const uint64_t rseq = hdr->sequence;
                const uint32_t pcrc = hdr->payload_crc32c;
                const uint32_t hcrc = hdr->header_crc32c;
                const uint64_t aux = hdr->aux;
                const auto* payload_ptr =
                    reinterpret_cast<const std::byte*>(hdr) + kRecordHeaderSize;
                const bool do_payload_crc =
                    (cfg.checksum_mode == ChecksumMode::Crc32c) &&
                    ((flags & detail::kRecordFlagHasCrc32c) != 0U);

                if (rseq == st->next_sequence &&
                    verify_header_and_payload_crc_ilp(
                        word, rseq, pcrc, hcrc, aux, payload_ptr,
                        static_cast<size_t>(payload_len), do_payload_crc)) [[likely]] {
                    const uint64_t tok = detail::current_thread_token();
                    acquire_borrowed_with_token(*pin, tok);
                    acquire_borrowed_with_token(*st, tok);
                    st->has_active_view.store(true, std::memory_order_relaxed);
                    queue_->metrics().inc_poll_hits(st->metrics_stripe, payload_len);
                    return ReadView(pin, st, rseq, cur_seg_id, off + total_size,
                                    ByteSpan(payload_ptr, static_cast<size_t>(payload_len)));
                }
            }
        }
        return poll_slow_path(queue_.get(), st, make_view);
    }

    if (state_raw <= static_cast<uint8_t>(detail::RecordState::Writing)) [[likely]] {
        queue_->metrics().inc_poll_empty(st->metrics_stripe);
        return Status::Error(ErrorCode::NoData);
    }

    return poll_slow_path(queue_.get(), st, make_view);
}

Result<size_t> Tailer::drain_impl(
    bool (*cb)(void*, Sequence, SegmentId, const std::byte*, size_t),
    void* ctx,
    size_t max_records) {
    if (!valid()) [[unlikely]] {
        return Status::Error(ErrorCode::InvalidArgument, "tailer is not valid");
    }
    detail::TailerState* st = state_;
    if (st->has_active_view.load(std::memory_order_acquire)) [[unlikely]] {
        return Status::Error(ErrorCode::ActiveView,
                             "cannot drain while a previous ReadView is still active");
    }
    if (max_records == 0) [[unlikely]] {
        return size_t{0};
    }

    const auto& cfg = queue_->config();
    const bool verify_crc = (cfg.checksum_mode == ChecksumMode::Crc32c);
    const uint64_t max_len = cfg.max_message_size;

    if (!st->cached_segment || st->cached_segment->segment_id() != st->current_segment_id)
        [[unlikely]] {
        auto seg_res = queue_->get_or_open_segment(st->current_segment_id, false);
        if (!seg_res) {
            return seg_res.status();
        }
        st->reset_cached_pin(seg_res.value());
    }

    detail::Segment* seg = st->cached_segment.get();
    SegmentId cur_seg_id = st->current_segment_id;
    uint64_t off = st->current_offset;
    Sequence seq = st->next_sequence;
    size_t drained = 0;
    uint64_t drained_bytes = 0;

    st->has_active_view.store(true, std::memory_order_relaxed);
    struct DrainGuard {
        detail::TailerState* state_ptr;
        detail::QueueImpl* queue_ptr;
        SegmentId& seg_id;
        uint64_t& cur_off;
        Sequence& next_seq;
        size_t& count;
        uint64_t& bytes;
        ~DrainGuard() noexcept {
            state_ptr->current_segment_id = seg_id;
            state_ptr->current_offset = cur_off;
            state_ptr->next_sequence = next_seq;
            state_ptr->has_active_view.store(false, std::memory_order_release);
            if (count > 0) {
                queue_ptr->metrics().inc_poll_hits_batch(state_ptr->metrics_stripe, count, bytes);
            }
        }
    } guard{st, queue_.get(), cur_seg_id, off, seq, drained, drained_bytes};

    while (drained < max_records) {
        const uint64_t seg_cap = seg->capacity();
        const uint64_t* first_word = seg->state_word_ptr(kSegmentHeaderSize);
        if (first_word == nullptr) [[unlikely]] {
            if (drained > 0) {
                return drained;
            }
            return Status::Error(ErrorCode::CorruptedData, "invalid segment mapping");
        }
        const uint8_t* base =
            reinterpret_cast<const uint8_t*>(first_word) - kSegmentHeaderSize;

        bool rolled = false;
        while (drained < max_records) {
            if (off < kSegmentHeaderSize || (off & (kRecordAlignment - 1ULL)) != 0 ||
                off + sizeof(detail::RecordHeader) > seg_cap) [[unlikely]] {
                if (drained > 0) {
                    return drained;
                }
                return seg->inspect_slot(off, seq, max_len, verify_crc).to_error_status();
            }

            const auto* hdr = reinterpret_cast<const detail::RecordHeader*>(base + off);
            const uint64_t word =
                std::atomic_ref<uint64_t>(const_cast<uint64_t&>(hdr->state_word))
                    .load(std::memory_order_acquire);
            const uint8_t state_raw = detail::decode_state_raw(word);

            if (state_raw == static_cast<uint8_t>(detail::RecordState::Committed)) [[likely]] {
                const uint8_t flags = detail::decode_flags(word);
                const uint64_t payload_len = detail::decode_payload_length(word);
                if ((flags & ~detail::kRecordFlagHasCrc32c) != 0U ||
                    payload_len > max_len) [[unlikely]] {
                    if (drained > 0) {
                        return drained;
                    }
                    return seg->inspect_slot(off, seq, max_len, verify_crc).to_error_status();
                }

                const uint64_t padded_len = (payload_len + (kRecordAlignment - 1ULL)) &
                                            ~(kRecordAlignment - 1ULL);
                const uint64_t total_size = kRecordHeaderSize + padded_len;
                if (total_size > seg_cap - off ||
                    (seg_cap - (off + total_size)) < kSealReserveSize) [[unlikely]] {
                    if (drained > 0) {
                        return drained;
                    }
                    return seg->inspect_slot(off, seq, max_len, verify_crc).to_error_status();
                }

                const uint64_t next_off = off + total_size;
#if defined(__x86_64__) || defined(_M_X64)
                // Selective T0 prefetch of next record header only (NEVER _MM_HINT_NTA!).
                _mm_prefetch(reinterpret_cast<const char*>(base + next_off), _MM_HINT_T0);
#endif
                const uint64_t rseq = hdr->sequence;
                const uint32_t pcrc = hdr->payload_crc32c;
                const uint32_t hcrc = hdr->header_crc32c;
                const uint64_t aux = hdr->aux;
                const auto* payload_ptr =
                    reinterpret_cast<const std::byte*>(base + off + kRecordHeaderSize);
                const bool do_payload_crc =
                    verify_crc && ((flags & detail::kRecordFlagHasCrc32c) != 0U);

                if (rseq != seq ||
                    !verify_header_and_payload_crc_ilp(
                        word, rseq, pcrc, hcrc, aux, payload_ptr,
                        static_cast<size_t>(payload_len), do_payload_crc)) [[unlikely]] {
                    if (drained > 0) {
                        return drained;
                    }
                    return seg->inspect_slot(off, seq, max_len, verify_crc).to_error_status();
                }

                const bool keep_going = cb(ctx, rseq, cur_seg_id, payload_ptr,
                                           static_cast<size_t>(payload_len));
                off = next_off;
                ++seq;
                ++drained;
                drained_bytes += payload_len;
                if (!keep_going) {
                    return drained;
                }
                continue;
            }

            if (state_raw <= static_cast<uint8_t>(detail::RecordState::Writing)) [[likely]] {
                if (drained == 0) {
                    queue_->metrics().inc_poll_empty(st->metrics_stripe);
                }
                return drained;
            }

            if (state_raw == static_cast<uint8_t>(detail::RecordState::Sealed)) {
                auto slot = seg->inspect_slot(off, seq, max_len, false);
                if (slot.kind != detail::ReadRecordResult::Kind::Sealed) [[unlikely]] {
                    if (drained > 0) {
                        return drained;
                    }
                    return slot.to_error_status();
                }
                auto next_seg = queue_->get_or_open_segment(slot.sealed.next_segment_id, false);
                if (!next_seg) {
                    if (drained > 0) {
                        return drained;
                    }
                    return next_seg.status();
                }
                if (next_seg.value()->base_sequence() != slot.sealed.next_base_sequence)
                    [[unlikely]] {
                    if (drained > 0) {
                        return drained;
                    }
                    return Status::Error(
                        ErrorCode::CorruptedData,
                        "sealed next_base_sequence does not match next segment header");
                }
                st->reset_cached_pin(next_seg.value());
                seg = st->cached_segment.get();
                cur_seg_id = slot.sealed.next_segment_id;
                off = kSegmentHeaderSize;
                rolled = true;
                break;
            }

            if (drained > 0) {
                return drained;
            }
            return seg->inspect_slot(off, seq, max_len, verify_crc).to_error_status();
        }
        if (!rolled) {
            break;
        }
    }
    return drained;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static Result<Sequence> poll_copy_slow_path(detail::QueueImpl* queue,
                                            detail::TailerState* state,
                                            std::vector<std::byte>& out_payload) {
    const bool verify_crc = (queue->config().checksum_mode == ChecksumMode::Crc32c);
    const uint64_t max_len = queue->config().max_message_size;

    while (true) {
        if (!state->cached_segment ||
            state->cached_segment->segment_id() != state->current_segment_id) {
            auto seg_res = queue->get_or_open_segment(state->current_segment_id, false);
            if (!seg_res) {
                return seg_res.status();
            }
            state->reset_cached_pin(seg_res.value());
        }

        auto slot = state->cached_segment->inspect_slot(
            state->current_offset, state->next_sequence, max_len, verify_crc);

        if (slot.kind == detail::ReadRecordResult::Kind::Committed) {
            out_payload.resize(slot.payload.size());
            if (!slot.payload.empty()) {
                std::memcpy(out_payload.data(), slot.payload.data(), slot.payload.size());
            }
            state->current_offset = slot.next_offset;
            state->next_sequence = slot.sequence + 1;
            queue->metrics().inc_poll_hits(state->metrics_stripe, slot.payload.size());
            return slot.sequence;
        }

        if (slot.kind == detail::ReadRecordResult::Kind::NoData) {
            queue->metrics().inc_poll_empty(state->metrics_stripe);
            return Status::Error(ErrorCode::NoData);
        }

        if (slot.kind == detail::ReadRecordResult::Kind::Sealed) {
            auto next_seg = queue->get_or_open_segment(slot.sealed.next_segment_id, false);
            if (!next_seg) {
                return next_seg.status();
            }
            if (next_seg.value()->base_sequence() != slot.sealed.next_base_sequence) [[unlikely]] {
                return Status::Error(ErrorCode::CorruptedData,
                                     "sealed next_base_sequence does not match next segment header");
            }
            state->reset_cached_pin(next_seg.value());
            state->current_segment_id = slot.sealed.next_segment_id;
            state->current_offset = kSegmentHeaderSize;
            continue;
        }

        return slot.to_error_status();
    }
}

Result<Sequence> Tailer::poll_copy(std::vector<std::byte>& out_payload) {
    if (!valid()) [[unlikely]] {
        return Status::Error(ErrorCode::InvalidArgument, "tailer is not valid");
    }
    detail::TailerState* st = state_;
    if (st->has_active_view.load(std::memory_order_acquire)) [[unlikely]] {
        return Status::Error(ErrorCode::ActiveView,
                             "cannot poll_copy while a previous ReadView is still active");
    }

    detail::Segment* seg = st->cached_segment.get();
    if (seg == nullptr || seg->segment_id() != st->current_segment_id) [[unlikely]] {
        return poll_copy_slow_path(queue_.get(), st, out_payload);
    }

    const uint64_t off = st->current_offset;
    const uint64_t* sw_ptr = seg->state_word_ptr(off);
    if (sw_ptr == nullptr) [[unlikely]] {
        return poll_copy_slow_path(queue_.get(), st, out_payload);
    }

    const uint64_t word =
        std::atomic_ref<uint64_t>(*const_cast<uint64_t*>(sw_ptr)).load(std::memory_order_acquire);
    const uint8_t state_raw = detail::decode_state_raw(word);

    if (state_raw == static_cast<uint8_t>(detail::RecordState::Committed)) [[likely]] {
        const uint8_t flags = detail::decode_flags(word);
        const uint64_t payload_len = detail::decode_payload_length(word);
        const auto& cfg = queue_->config();
        const uint64_t max_len = cfg.max_message_size;
        const uint64_t seg_cap = seg->capacity();

        if ((flags & ~detail::kRecordFlagHasCrc32c) == 0U && payload_len <= max_len) [[likely]] {
            const uint64_t padded_len = (payload_len + (kRecordAlignment - 1ULL)) &
                                        ~(kRecordAlignment - 1ULL);
            const uint64_t total_size = kRecordHeaderSize + padded_len;
            if (total_size <= seg_cap - off &&
                (seg_cap - (off + total_size)) >= kSealReserveSize) [[likely]] {
                const auto* hdr = reinterpret_cast<const detail::RecordHeader*>(sw_ptr);
                const uint64_t rseq = hdr->sequence;
                const uint32_t pcrc = hdr->payload_crc32c;
                const uint32_t hcrc = hdr->header_crc32c;
                const uint64_t aux = hdr->aux;
                const auto* payload_ptr =
                    reinterpret_cast<const std::byte*>(hdr) + kRecordHeaderSize;
                const bool do_payload_crc =
                    (cfg.checksum_mode == ChecksumMode::Crc32c) &&
                    ((flags & detail::kRecordFlagHasCrc32c) != 0U);

                if (rseq == st->next_sequence &&
                    verify_header_and_payload_crc_ilp(
                        word, rseq, pcrc, hcrc, aux, payload_ptr,
                        static_cast<size_t>(payload_len), do_payload_crc)) [[likely]] {
                    const size_t sz = static_cast<size_t>(payload_len);
                    out_payload.resize(sz);
                    if (sz > 0) {
                        std::memcpy(out_payload.data(), payload_ptr, sz);
                    }
                    st->current_offset = off + total_size;
                    st->next_sequence = rseq + 1;
                    queue_->metrics().inc_poll_hits(st->metrics_stripe, payload_len);
                    return rseq;
                }
            }
        }
        return poll_copy_slow_path(queue_.get(), st, out_payload);
    }

    if (state_raw <= static_cast<uint8_t>(detail::RecordState::Writing)) [[likely]] {
        queue_->metrics().inc_poll_empty(st->metrics_stripe);
        return Status::Error(ErrorCode::NoData);
    }

    return poll_copy_slow_path(queue_.get(), st, out_payload);
}

Result<ReadView> Tailer::poll_wait(std::chrono::nanoseconds timeout) {
    if (!valid()) [[unlikely]] {
        return Status::Error(ErrorCode::InvalidArgument, "tailer is not valid");
    }

    // Fast path: try poll() ONCE BEFORE calling steady_clock::now() (-16.25 ns when ready)!
    {
        auto first = poll();
        if (first.ok() || first.error_code() != ErrorCode::NoData) [[likely]] {
            if (first.ok()) {
                state_->wait_strategy.reset();
            }
            return first;
        }
    }

    if (timeout.count() <= 0) {
        return Status::Error(ErrorCode::NoData);
    }

    const auto start_now = std::chrono::steady_clock::now();
    const auto deadline = start_now + timeout;
    const uint32_t clock_check_stride =
        (timeout < std::chrono::microseconds(10)) ? 4U : 32U;
    uint32_t spins_since_clock = 0;

    while (true) {
        const uint64_t* slot_ptr =
            (state_->cached_segment &&
             state_->cached_segment->segment_id() == state_->current_segment_id)
                ? state_->cached_segment->state_word_ptr(state_->current_offset)
                : nullptr;

        // Spin / WAITPKG UMWAIT directly on state_word_ptr without constructing Result<ReadView>
        // or calling steady_clock::now() on every iteration!
        bool need_futex = false;
        while (true) {
            if (slot_ptr != nullptr) {
                const uint64_t word =
                    std::atomic_ref<uint64_t>(*const_cast<uint64_t*>(slot_ptr))
                        .load(std::memory_order_acquire);
                if (detail::decode_state_raw(word) >=
                    static_cast<uint8_t>(detail::RecordState::Committed)) {
                    break;
                }
            }

            uint64_t remaining_ns = 0;
            const bool check_clock =
                !state_->wait_strategy.in_spin_phase() ||
                (++spins_since_clock >= clock_check_stride);
            if (check_clock) {
                spins_since_clock = 0;
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline) {
                    return Status::Error(ErrorCode::NoData);
                }
                remaining_ns = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now).count());
            }

            if (state_->wait_strategy.step_nonblocking(slot_ptr, remaining_ns)) {
                need_futex = true;
                break;
            }
            if (slot_ptr == nullptr) {
                break;
            }
        }

        if (!need_futex) {
            auto res = poll();
            if (res.ok()) {
                state_->wait_strategy.reset();
                return res;
            }
            if (res.error_code() != ErrorCode::NoData) {
                return res;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                return Status::Error(ErrorCode::NoData);
            }
            continue;
        }

        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return Status::Error(ErrorCode::NoData);
        }

        const auto remaining =
            std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now);
        const uint32_t cap_us = state_->wait_strategy.config().futex_timeout_us;
        const auto wait_ns =
            (cap_us > 0U)
                ? std::min(remaining, std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::microseconds(cap_us)))
                : remaining;

        auto* notify_ptr = queue_->control().notify_seq_ptr();
        auto* waiters_ptr = queue_->control().waiter_count_ptr();
        if (notify_ptr != nullptr && waiters_ptr != nullptr && wait_ns.count() > 0) {
            const uint32_t observed = notify_ptr->load(std::memory_order_acquire);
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

        auto after_wake = poll();
        if (after_wake.ok()) {
            state_->wait_strategy.reset();
            return after_wake;
        }
        if (after_wake.error_code() != ErrorCode::NoData) {
            return after_wake;
        }
    }
}

Status Tailer::seek(Sequence target_sequence) {
    if (!valid()) {
        return Status::Error(ErrorCode::InvalidArgument, "tailer is not valid");
    }
    if (state_->has_active_view.load(std::memory_order_acquire)) {
        return Status::Error(ErrorCode::ActiveView,
                             "cannot seek while a ReadView is active");
    }
    if (state_->is_named) {
        return Status::Error(ErrorCode::Unsupported,
                             "seek() is restricted to anonymous tailers; open an anonymous tailer for ad-hoc replay");
    }

    auto loc = queue_->locate_sequence_lockfree(target_sequence);
    if (!loc) {
        return loc.status();
    }

    state_->reset_cached_pin(loc.value().segment);
    state_->current_segment_id = loc.value().segment_id;
    state_->current_offset = loc.value().offset;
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
    if (state_->has_active_view.load(std::memory_order_acquire)) {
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
    state_->reset_cached_pin(tail.value().segment);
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
    if (state_->has_active_view.load(std::memory_order_acquire)) {
        return Status::Error(ErrorCode::ActiveView,
                             "cannot checkpoint while a ReadView is active; process and advance() first");
    }

    const uint64_t next_gen = state_->checkpoint_generation + 1;
    const Sequence target_next = state_->next_sequence;
    auto st = detail::CheckpointStore::save(
        queue_->subscriptions_dir(), state_->name, queue_->queue_id(), target_next, next_gen);
    if (!st.ok()) {
        return st;
    }
    state_->checkpoint_generation = next_gen;
    state_->last_checkpointed = target_next;
    queue_->metrics().inc_checkpoint_saves();
    return Status::Ok();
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
