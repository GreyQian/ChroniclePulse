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

    // Zero-syscall reset on message hit: records activity flag without calling steady_clock::now().
    void reset_on_hit() noexcept {
        iter_ = 0;
        adaptive_futex_us_ = 0;
        entered_futex_ = false;
        had_message_ = true;
    }

    // Called once when transitioning from active/ready into poll_wait() waiting loop.
    void begin_wait(uint64_t now_ns) noexcept {
        if (had_message_) {
            last_activity_ns_ = now_ns;
            had_message_ = false;
        }
    }

    // Computes the next bounded futex sleep duration using either static futex_timeout_us (>0)
    // or adaptive keep-warm backoff (500us for 50ms -> exponential decay -> unbounded deep sleep).
    [[nodiscard]] std::chrono::nanoseconds next_futex_timeout(
        std::chrono::nanoseconds remaining,
        uint64_t now_ns) noexcept;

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

    // Cross-process global memory barrier when ExclusiveAppender uses asymmetric
    // MEMBARRIER_CMD_GLOBAL_EXPEDITED (orders writer release MOV vs waiter_count load across IPC).
    static void membarrier_global_expedited_if_active(
        const uint32_t* exclusive_membarrier_flag) noexcept;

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
    uint32_t adaptive_futex_us_ = 0;
    uint64_t last_activity_ns_ = 0;
    bool entered_futex_ = false;
    bool had_message_ = true;
};

}  // namespace chroniclepulse
