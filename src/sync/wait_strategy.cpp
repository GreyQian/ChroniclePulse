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
#include <x86intrin.h>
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

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && !defined(__SANITIZE_THREAD__)

bool detect_waitpkg() noexcept {
    __builtin_cpu_init();
    return __builtin_cpu_supports("waitpkg") != 0;
}

const bool g_has_waitpkg = detect_waitpkg();

// Intel Alder Lake+ WAITPKG hardware cache-line monitor wait:
// Suspends the core in Ring-3 C0.1 (ctrl=1, ~118ns cross-core wake) or C0.2 (ctrl=0, ~171ns wake,
// deeper power & SMT savings) watching `monitored_state_word` physical cache line.
__attribute__((target("waitpkg")))
void umwait_on_slot(const uint64_t* monitored_state_word,
                    uint32_t c_state_ctrl,
                    uint64_t delta_tsc) noexcept {
    if (monitored_state_word != nullptr) {
        _umonitor(const_cast<uint64_t*>(monitored_state_word));
        // Re-check after arming UMONITOR so a store before _umonitor is never missed!
        const uint64_t cur =
            std::atomic_ref<uint64_t>(*const_cast<uint64_t*>(monitored_state_word))
                .load(std::memory_order_acquire);
        // Upper 4 bits: 0x2 = Committed, 0x3 = Sealed => wake immediately without entering UMWAIT!
        const uint8_t state_nibble = static_cast<uint8_t>((cur >> 60U) & 0xFU);
        if (state_nibble >= 0x2U) {
            return;
        }
        const uint64_t deadline = __rdtsc() + delta_tsc;
        (void)_umwait(c_state_ctrl, deadline);
    } else {
        const uint64_t deadline = __rdtsc() + delta_tsc;
        (void)_tpause(c_state_ctrl, deadline);
    }
}

#else
const bool g_has_waitpkg = false;
#endif

}  // namespace

bool WaitStrategy::has_waitpkg_support() noexcept {
    return g_has_waitpkg;
}

WaitStrategy::WaitStrategy(WaitStrategyConfig config) noexcept : config_(config) {}

void WaitStrategy::reset() noexcept {
    iter_ = 0;
}

bool WaitStrategy::step_nonblocking(const uint64_t* monitored_state_word,
                                    uint64_t remaining_ns) noexcept {
    switch (config_.type) {
        case WaitStrategyType::BusySpin:
            ++iter_;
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
                const uint32_t sub = iter_ - config_.spin_iterations;
                ++iter_;
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && !defined(__SANITIZE_THREAD__)
                if (g_has_waitpkg) [[likely]] {
                    // Calibrated to Linux IA32_UMWAIT_CONTROL default quantum (100,000 TSC cyc ≈ 27us):
                    // Phase 2: 4x C0.1 (ctrl=1, ~108us window, ~118ns hardware wake, frees SMT sibling)
                    // Phase 3: remaining C0.2 (ctrl=0, ~216us+ window, ~171ns true C0.2 power savings)
                    // Avoids Golden Cove <4000-cycle C0.2 demotion and 407-950ns timeout-rearm churn!
                    constexpr uint64_t kWaitpkgQuantumCyc = 100'000ULL;
                    const uint32_t c01_steps =
                        (config_.yield_iterations >= 4U) ? 4U : config_.yield_iterations;
                    const uint32_t ctrl = (sub < c01_steps) ? 1U : 0U;
                    uint64_t cycles = kWaitpkgQuantumCyc;
                    if (remaining_ns > 0ULL && remaining_ns < 40'000ULL) {
                        // Conservative ~3 GHz clamp so short poll_wait() timeouts never overshoot.
                        const uint64_t clamped = remaining_ns * 3ULL;
                        if (clamped < cycles) {
                            cycles = (clamped > 500ULL) ? clamped : 500ULL;
                        }
                    }
                    umwait_on_slot(monitored_state_word, ctrl, cycles);
                    return false;
                }
#else
                (void)monitored_state_word;
                (void)remaining_ns;
#endif
                // Fallback when WAITPKG is unavailable (or under TSan): progressive user-space pause
                // without surrendering Linux EEVDF scheduler quantum via sched_yield().
                const uint32_t pauses = (sub < 4U) ? 8U : 16U;
                for (uint32_t p = 0; p < pauses; ++p) {
                    cpu_relax();
                }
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
