#pragma once

#include "chroniclepulse/appender.hpp"
#include "chroniclepulse/config.hpp"
#include "chroniclepulse/metrics.hpp"
#include "chroniclepulse/tailer.hpp"
#include "chroniclepulse/types.hpp"

#include <filesystem>
#include <memory>
#include <optional>

namespace chroniclepulse {

namespace detail {
class QueueImpl;
}

class Queue {
public:
    Queue() noexcept = default;
    Queue(Queue&& other) noexcept;
    Queue& operator=(Queue&& other) noexcept;
    Queue(const Queue&) = delete;
    Queue& operator=(const Queue&) = delete;
    ~Queue();

    [[nodiscard]] static Result<Queue> open(const std::filesystem::path& dir,
                                            const QueueConfig& config = {});

    [[nodiscard]] Result<Appender> create_appender();
    [[nodiscard]] Result<Appender> create_exclusive_appender();
    [[nodiscard]] Result<Tailer> subscribe(
        const SubscribeOptions& options = SubscribeOptions::Anonymous());

    [[nodiscard]] bool is_open() const noexcept { return impl_ != nullptr; }
    [[nodiscard]] explicit operator bool() const noexcept { return is_open(); }
    void close() noexcept;

    [[nodiscard]] QueueId queue_id() const noexcept;
    [[nodiscard]] const std::filesystem::path& directory() const noexcept;
    [[nodiscard]] const QueueConfig& config() const noexcept;
    [[nodiscard]] bool is_read_only() const noexcept;

    // Next uncommitted sequence (0 when empty; N when [0..N-1] committed).
    [[nodiscard]] Sequence tail_sequence() const noexcept;
    [[nodiscard]] std::optional<Sequence> last_sequence() const noexcept;

    [[nodiscard]] Status flush();
    [[nodiscard]] Status rebuild_index(SegmentId segment_id);
    [[nodiscard]] Status rebuild_all_indexes();
    [[nodiscard]] MetricsSnapshot metrics() const noexcept;
    [[nodiscard]] uint64_t segment_rolls() const noexcept;

private:
    explicit Queue(std::shared_ptr<detail::QueueImpl> impl);
    std::shared_ptr<detail::QueueImpl> impl_;
};

}  // namespace chroniclepulse
