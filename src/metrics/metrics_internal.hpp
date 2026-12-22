#pragma once

#include "chroniclepulse/metrics.hpp"
#include "chroniclepulse/version.hpp"

#include <array>
#include <atomic>

namespace chroniclepulse::detail {

struct MetricsCounters {
#if CHRONICLEPULSE_ENABLE_METRICS
    static constexpr size_t kReaderStripes = 16;

    // Cache line 0: producer hot counters (isolated from readers and control counters)
    alignas(kCacheLineSize) std::atomic<uint64_t> append_calls{0};
    std::atomic<uint64_t> append_success{0};
    std::atomic<uint64_t> append_bytes{0};
    std::atomic<uint64_t> append_errors{0};
    std::atomic<uint64_t> reserve_aborts{0};

    // Cache line 1: rare / lifecycle / index / preheat counters
    alignas(kCacheLineSize) std::atomic<uint64_t> segment_rolls{0};
    std::atomic<uint64_t> preheat_hits{0};
    std::atomic<uint64_t> preheat_misses{0};
    std::atomic<uint64_t> lock_recoveries{0};
    std::atomic<uint64_t> index_hits{0};
    std::atomic<uint64_t> index_fallbacks{0};
    std::atomic<uint64_t> checkpoint_saves{0};
    std::atomic<uint64_t> next_reader_stripe{0};

    // Cache lines 2..17: per-reader isolated stripes (zero false sharing across readers & writers!)
    struct alignas(kCacheLineSize) ReaderStripe {
        std::atomic<uint64_t> poll_hits{0};
        std::atomic<uint64_t> poll_empty{0};
        std::atomic<uint64_t> poll_bytes{0};
    };
    std::array<ReaderStripe, kReaderStripes> reader_stripes{};

    [[nodiscard]] size_t alloc_reader_stripe() noexcept {
        return static_cast<size_t>(
            next_reader_stripe.fetch_add(1, std::memory_order_relaxed) % kReaderStripes);
    }

    void inc_append_calls() noexcept { append_calls.fetch_add(1, std::memory_order_relaxed); }
    void inc_append_success(uint64_t bytes) noexcept {
        append_success.fetch_add(1, std::memory_order_relaxed);
        append_bytes.fetch_add(bytes, std::memory_order_relaxed);
    }
    void inc_append_errors() noexcept { append_errors.fetch_add(1, std::memory_order_relaxed); }
    void inc_reserve_aborts() noexcept { reserve_aborts.fetch_add(1, std::memory_order_relaxed); }
    void inc_poll_hits(size_t stripe, uint64_t bytes) noexcept {
        auto& st = reader_stripes[stripe % kReaderStripes];
        st.poll_hits.fetch_add(1, std::memory_order_relaxed);
        st.poll_bytes.fetch_add(bytes, std::memory_order_relaxed);
    }
    void inc_poll_empty(size_t stripe) noexcept {
        reader_stripes[stripe % kReaderStripes].poll_empty.fetch_add(1, std::memory_order_relaxed);
    }
    void inc_segment_rolls() noexcept { segment_rolls.fetch_add(1, std::memory_order_relaxed); }
    void inc_preheat_hits() noexcept { preheat_hits.fetch_add(1, std::memory_order_relaxed); }
    void inc_preheat_misses() noexcept { preheat_misses.fetch_add(1, std::memory_order_relaxed); }
    void inc_lock_recoveries() noexcept { lock_recoveries.fetch_add(1, std::memory_order_relaxed); }
    void inc_index_hits() noexcept { index_hits.fetch_add(1, std::memory_order_relaxed); }
    void inc_index_fallbacks() noexcept { index_fallbacks.fetch_add(1, std::memory_order_relaxed); }
    void inc_checkpoint_saves() noexcept { checkpoint_saves.fetch_add(1, std::memory_order_relaxed); }

    [[nodiscard]] MetricsSnapshot snapshot() const noexcept {
        MetricsSnapshot s;
        s.append_calls = append_calls.load(std::memory_order_relaxed);
        s.append_success = append_success.load(std::memory_order_relaxed);
        s.append_bytes = append_bytes.load(std::memory_order_relaxed);
        s.append_errors = append_errors.load(std::memory_order_relaxed);
        s.reserve_aborts = reserve_aborts.load(std::memory_order_relaxed);
        for (const auto& st : reader_stripes) {
            s.poll_hits += st.poll_hits.load(std::memory_order_relaxed);
            s.poll_empty += st.poll_empty.load(std::memory_order_relaxed);
            s.poll_bytes += st.poll_bytes.load(std::memory_order_relaxed);
        }
        s.segment_rolls = segment_rolls.load(std::memory_order_relaxed);
        s.preheat_hits = preheat_hits.load(std::memory_order_relaxed);
        s.preheat_misses = preheat_misses.load(std::memory_order_relaxed);
        s.lock_recoveries = lock_recoveries.load(std::memory_order_relaxed);
        s.index_hits = index_hits.load(std::memory_order_relaxed);
        s.index_fallbacks = index_fallbacks.load(std::memory_order_relaxed);
        s.checkpoint_saves = checkpoint_saves.load(std::memory_order_relaxed);
        return s;
    }
#else
    [[nodiscard]] size_t alloc_reader_stripe() noexcept { return 0; }
    void inc_append_calls() noexcept {}
    void inc_append_success(uint64_t) noexcept {}
    void inc_append_errors() noexcept {}
    void inc_reserve_aborts() noexcept {}
    void inc_poll_hits(size_t, uint64_t) noexcept {}
    void inc_poll_empty(size_t) noexcept {}
    void inc_segment_rolls() noexcept {}
    void inc_preheat_hits() noexcept {}
    void inc_preheat_misses() noexcept {}
    void inc_lock_recoveries() noexcept {}
    void inc_index_hits() noexcept {}
    void inc_index_fallbacks() noexcept {}
    void inc_checkpoint_saves() noexcept {}
    [[nodiscard]] MetricsSnapshot snapshot() const noexcept { return MetricsSnapshot{}; }
#endif
};

}  // namespace chroniclepulse::detail
