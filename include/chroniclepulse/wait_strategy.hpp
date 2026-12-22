#pragma once

#include "chroniclepulse/config.hpp"
#include "chroniclepulse/types.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>

namespace chroniclepulse {

class WaitStrategy {
public:
    explicit WaitStrategy(WaitStrategyConfig config = {}) noexcept;

    void reset() noexcept;

    // Spin or yield step. Returns true if the caller should proceed to futex sleep.
    [[nodiscard]] bool step_nonblocking() noexcept;

    // Cross-process Linux FUTEX_WAIT with bounded timeout.
    static void futex_wait(std::atomic<uint32_t>* futex_word,
                           uint32_t expected,
                           std::chrono::nanoseconds timeout) noexcept;

    // Cross-process Linux FUTEX_WAKE (wakes all sleepers).
    static void futex_wake_all(std::atomic<uint32_t>* futex_word) noexcept;

    [[nodiscard]] const WaitStrategyConfig& config() const noexcept { return config_; }

private:
    WaitStrategyConfig config_;
    uint32_t iter_ = 0;
};

}  // namespace chroniclepulse
