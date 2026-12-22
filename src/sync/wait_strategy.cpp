#include "chroniclepulse/wait_strategy.hpp"

#include <climits>
#include <linux/futex.h>
#include <sched.h>
#include <sys/syscall.h>
#include <thread>
#include <time.h>
#include <unistd.h>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

namespace chroniclepulse {

namespace {

inline void cpu_relax() noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    _mm_pause();
#elif defined(__aarch64__)
    asm volatile("yield" ::: "memory");
#else
    std::this_thread::yield();
#endif
}

}  // namespace

WaitStrategy::WaitStrategy(WaitStrategyConfig config) noexcept : config_(config) {}

void WaitStrategy::reset() noexcept {
    iter_ = 0;
}

bool WaitStrategy::step_nonblocking() noexcept {
    switch (config_.type) {
        case WaitStrategyType::BusySpin:
            cpu_relax();
            return false;

        case WaitStrategyType::Yield:
            ::sched_yield();
            return false;

        case WaitStrategyType::Hybrid:
            if (iter_ < config_.spin_iterations) {
                ++iter_;
                cpu_relax();
                return false;
            }
            if (iter_ < config_.spin_iterations + config_.yield_iterations) {
                ++iter_;
                ::sched_yield();
                return false;
            }
            return true;

        case WaitStrategyType::Futex:
            return true;
    }
    return false;
}

void WaitStrategy::futex_wait(std::atomic<uint32_t>* futex_word,
                              uint32_t expected,
                              std::chrono::nanoseconds timeout) noexcept {
    if (futex_word == nullptr || timeout.count() <= 0) {
        return;
    }
    struct timespec ts{};
    ts.tv_sec = static_cast<time_t>(timeout.count() / 1'000'000'000LL);
    ts.tv_nsec = static_cast<long>(timeout.count() % 1'000'000'000LL);
    // Use FUTEX_WAIT (NOT FUTEX_WAIT_PRIVATE) for cross-process IPC wakeups.
    ::syscall(SYS_futex, reinterpret_cast<uint32_t*>(futex_word),
              FUTEX_WAIT, expected, &ts, nullptr, 0);
}

void WaitStrategy::futex_wake_all(std::atomic<uint32_t>* futex_word) noexcept {
    if (futex_word == nullptr) {
        return;
    }
    ::syscall(SYS_futex, reinterpret_cast<uint32_t*>(futex_word),
              FUTEX_WAKE, INT_MAX, nullptr, nullptr, 0);
}

}  // namespace chroniclepulse
