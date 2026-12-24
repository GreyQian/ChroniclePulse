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

    // Spin, hardware UMONITOR/UMWAIT/TPAUSE, or yield step.
    // `monitored_state_word` optionally points to the target 64-bit state_word being awaited.
    // `remaining_ns` optionally caps hardware UMWAIT deadline (0 = full default quantum).
    // Returns true if the caller should proceed to futex sleep.
    [[nodiscard]] bool step_nonblocking(const uint64_t* monitored_state_word = nullptr,
                                        uint64_t remaining_ns = 0) noexcept;

    [[nodiscard]] bool in_spin_phase() const noexcept {
        return config_.type == WaitStrategyType::BusySpin ||
               (config_.type == WaitStrategyType::Hybrid && iter_ < config_.spin_iterations);
    }

    [[nodiscard]] static bool has_waitpkg_support() noexcept;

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
