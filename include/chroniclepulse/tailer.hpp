#pragma once

#include "chroniclepulse/config.hpp"
#include "chroniclepulse/types.hpp"

#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <string_view>
#include <type_traits>
#include <vector>

namespace chroniclepulse {

using ConstByteSpan = ByteSpan;

struct BorrowedRecord {
    Sequence sequence = 0;
    SegmentId segment_id = 0;
    ConstByteSpan payload{};

    [[nodiscard]] std::string_view payload_as_string() const noexcept {
        return std::string_view(reinterpret_cast<const char*>(payload.data()), payload.size());
    }
    [[nodiscard]] size_t size() const noexcept { return payload.size(); }
};

namespace detail {
class QueueImpl;
class Segment;
struct SegmentPin;
struct TailerState;

struct DrainBatchItem {
    Sequence sequence = 0;
    const std::byte* data = nullptr;
    size_t size = 0;
};
}  // namespace detail

class ReadView {
public:
    ReadView() noexcept = default;
    ReadView(ReadView&& other) noexcept;
    ReadView& operator=(ReadView&& other) noexcept;
    ReadView(const ReadView&) = delete;
    ReadView& operator=(const ReadView&) = delete;
    ~ReadView() noexcept {
        if (segment_pin_ != nullptr || tailer_state_ != nullptr) [[likely]] {
            destroy_slow();
        }
    }

    [[nodiscard]] bool valid() const noexcept { return valid_; }
    [[nodiscard]] explicit operator bool() const noexcept { return valid_; }

    [[nodiscard]] Sequence sequence() const noexcept { return sequence_; }
    [[nodiscard]] SegmentId segment_id() const noexcept { return segment_id_; }
    [[nodiscard]] ByteSpan payload() const noexcept { return payload_; }
    [[nodiscard]] std::string_view payload_as_string() const noexcept {
        return std::string_view(reinterpret_cast<const char*>(payload_.data()), payload_.size());
    }
    [[nodiscard]] size_t size() const noexcept { return payload_.size(); }

    // Explicitly advance the owning Tailer cursor to sequence() + 1 and release the view lock.
    void advance() noexcept;

private:
    friend class Tailer;
    friend class Result<ReadView>;

    void destroy_slow() noexcept;

    ReadView(detail::SegmentPin* pin,
             detail::TailerState* st,
             Sequence seq,
             SegmentId seg_id,
             uint64_t next_off,
             ByteSpan data) noexcept
        : segment_pin_(pin),
          tailer_state_(st),
          sequence_(seq),
          segment_id_(seg_id),
          next_offset_(next_off),
          payload_(data),
          valid_(true),
          advanced_(false) {}

    detail::SegmentPin* segment_pin_ = nullptr;
    detail::TailerState* tailer_state_ = nullptr;
    Sequence sequence_ = kInvalidSequence;
    SegmentId segment_id_ = kInvalidSegmentId;
    uint64_t next_offset_ = 0;
    ByteSpan payload_{};
    bool valid_ = false;
    bool advanced_ = false;
};

class Tailer {
public:
    Tailer() noexcept = default;
    Tailer(Tailer&& other) noexcept;
    Tailer& operator=(Tailer&& other) noexcept;
    Tailer(const Tailer&) = delete;
    Tailer& operator=(const Tailer&) = delete;
    ~Tailer();

    [[nodiscard]] bool valid() const noexcept;
    [[nodiscard]] explicit operator bool() const noexcept { return valid(); }

    // Non-blocking zero-copy borrowed poll. Returns ErrorCode::NoData when caught up.
    [[nodiscard]] Result<ReadView> poll();

    // High-throughput zero-copy batch drain: invokes `fn(const BorrowedRecord&)` for up to
    // `max_records` contiguous committed records, amortizing pin/validation/cursor/metrics across
    // the burst via a mini-batch trampoline (1 indirect call per up to 16 verified records).
    // Callback may return `void` (continue) or `bool` (`false` stops early after advancing past
    // the current record). Returns count drained (0 when caught up) or error Status.
    template <typename Fn>
    [[nodiscard]] Result<size_t> drain(Fn&& fn, size_t max_records = 64) {
        using FnRef = std::remove_reference_t<Fn>;
        auto* fn_ptr = std::addressof(fn);
        auto batch_trampoline = [](void* ctx, SegmentId seg_id,
                                   const detail::DrainBatchItem* items,
                                   size_t count,
                                   size_t* out_consumed) -> bool {
            auto& f = *static_cast<FnRef*>(ctx);
            for (size_t i = 0; i < count; ++i) {
                const BorrowedRecord rec{items[i].sequence, seg_id,
                                         ConstByteSpan(items[i].data, items[i].size)};
                if constexpr (std::is_same_v<std::invoke_result_t<FnRef&, const BorrowedRecord&>, bool>) {
                    const bool keep_going = f(rec);
                    *out_consumed = i + 1;
                    if (!keep_going) {
                        return false;
                    }
                } else {
                    f(rec);
                    *out_consumed = i + 1;
                }
            }
            return true;
        };
        return drain_impl(batch_trampoline,
                          static_cast<void*>(const_cast<std::remove_const_t<FnRef>*>(fn_ptr)),
                          max_records);
    }

    // Non-blocking copy poll (copies payload into caller buffer and advances cursor on success).
    [[nodiscard]] Result<Sequence> poll_copy(std::vector<std::byte>& out_payload);

    // Blocking poll using configured WaitStrategy up to timeout.
    [[nodiscard]] Result<ReadView> poll_wait(std::chrono::nanoseconds timeout);

    // Positioning (anonymous tailers only; fails without modifying cursor on error).
    [[nodiscard]] Status seek(Sequence target_sequence);
    [[nodiscard]] Status seek_to_start();
    [[nodiscard]] Status seek_to_end();

    // Named subscription explicit durable checkpoint (saves next_sequence()).
    [[nodiscard]] Status checkpoint();

    [[nodiscard]] Sequence next_sequence() const noexcept;
    [[nodiscard]] std::optional<Sequence> last_checkpointed_sequence() const noexcept;
    [[nodiscard]] bool is_named() const noexcept;
    [[nodiscard]] std::string_view name() const noexcept;
    [[nodiscard]] QueueId queue_id() const noexcept;

private:
    friend class Queue;
    Tailer(std::shared_ptr<detail::QueueImpl> queue, detail::TailerState* state) noexcept;

    [[nodiscard]] Result<size_t> drain_impl(
        bool (*batch_cb)(void*, SegmentId, const detail::DrainBatchItem*, size_t, size_t*),
        void* ctx,
        size_t max_records);

    std::shared_ptr<detail::QueueImpl> queue_;
    detail::TailerState* state_ = nullptr;
};

}  // namespace chroniclepulse
