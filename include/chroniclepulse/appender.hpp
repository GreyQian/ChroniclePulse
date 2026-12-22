#pragma once

#include "chroniclepulse/config.hpp"
#include "chroniclepulse/types.hpp"

#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

namespace chroniclepulse {

namespace detail {
class QueueImpl;
struct AppenderState;
class Segment;
}  // namespace detail

struct BatchResult {
    Sequence first_sequence = kInvalidSequence;
    size_t committed_count = 0;
    size_t failed_index = 0;
    Status status = Status::Ok();
};

class WriteReservation {
public:
    WriteReservation() noexcept = default;
    WriteReservation(WriteReservation&& other) noexcept;
    WriteReservation& operator=(WriteReservation&& other) noexcept;
    WriteReservation(const WriteReservation&) = delete;
    WriteReservation& operator=(const WriteReservation&) = delete;
    ~WriteReservation();

    [[nodiscard]] bool valid() const noexcept;
    [[nodiscard]] explicit operator bool() const noexcept { return valid(); }

    [[nodiscard]] Sequence sequence() const noexcept { return sequence_; }
    [[nodiscard]] MutableByteSpan buffer() noexcept { return buffer_; }
    [[nodiscard]] size_t size() const noexcept { return buffer_.size(); }

    [[nodiscard]] Result<Sequence> commit();
    [[nodiscard]] Result<Sequence> commit(size_t actual_size);
    void abort() noexcept;

private:
    friend class Appender;
    struct LockGuard;

    std::shared_ptr<detail::QueueImpl> queue_;
    std::shared_ptr<detail::AppenderState> appender_state_;
    std::shared_ptr<detail::Segment> segment_;
    std::unique_ptr<LockGuard> lock_guard_;
    uint64_t record_offset_ = 0;
    Sequence sequence_ = kInvalidSequence;
    MutableByteSpan buffer_{};
    bool active_ = false;
};

class Appender {
public:
    Appender() noexcept = default;
    Appender(Appender&& other) noexcept;
    Appender& operator=(Appender&& other) noexcept;
    Appender(const Appender&) = delete;
    Appender& operator=(const Appender&) = delete;
    ~Appender();

    [[nodiscard]] bool valid() const noexcept;
    [[nodiscard]] explicit operator bool() const noexcept { return valid(); }

    // Copy payload and atomically commit one variable-length record.
    [[nodiscard]] Result<Sequence> append(ByteSpan payload);
    [[nodiscard]] Result<Sequence> append(std::string_view payload);

    // Reserve in-place buffer in mapped segment; explicit commit() publishes, abort()/dtor rolls back.
    [[nodiscard]] Result<WriteReservation> reserve(size_t payload_size);

#if CHRONICLEPULSE_ENABLE_BATCH
    // Publish a batch of payloads sequentially under one write lock acquisition.
    // Preserves per-record atomicity (non-transactional batch); stops at first error.
    [[nodiscard]] BatchResult append_batch(std::span<const ByteSpan> payloads,
                                           const BatchOptions& options = {});
#endif

    [[nodiscard]] std::optional<Sequence> last_appended_sequence() const noexcept;

private:
    friend class Queue;
    explicit Appender(std::shared_ptr<detail::QueueImpl> queue);

    std::shared_ptr<detail::QueueImpl> queue_;
    std::shared_ptr<detail::AppenderState> state_;
};

}  // namespace chroniclepulse
