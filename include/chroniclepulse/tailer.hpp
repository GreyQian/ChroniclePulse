#pragma once

#include "chroniclepulse/config.hpp"
#include "chroniclepulse/types.hpp"

#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

namespace chroniclepulse {

namespace detail {
class QueueImpl;
class Segment;
struct SegmentPin;
struct TailerState;
}  // namespace detail

class ReadView {
public:
    ReadView() noexcept = default;
    ReadView(ReadView&& other) noexcept;
    ReadView& operator=(ReadView&& other) noexcept;
    ReadView(const ReadView&) = delete;
    ReadView& operator=(const ReadView&) = delete;
    ~ReadView();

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

    std::shared_ptr<detail::SegmentPin> segment_pin_;
    std::shared_ptr<detail::TailerState> tailer_state_;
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
    Tailer(std::shared_ptr<detail::QueueImpl> queue, std::shared_ptr<detail::TailerState> state);

    std::shared_ptr<detail::QueueImpl> queue_;
    std::shared_ptr<detail::TailerState> state_;
};

}  // namespace chroniclepulse
