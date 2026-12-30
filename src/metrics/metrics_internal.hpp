#pragma once

#include "chroniclepulse/metrics.hpp"
#include "chroniclepulse/version.hpp"

#include <array>
#include <atomic>
#include <cstddef>

namespace chroniclepulse::detail {

struct MetricsCounters {
#if CHRONICLEPULSE_ENABLE_METRICS
    static constexpr size_t kWriterStripes = 32;
    static constexpr size_t kReaderStripes = 32;

    // Exclusive per-Appender stripes: when exclusively claimed (idx < kWriterStripes), the single
    // owning Appender updates counters with relaxed load+store (zero `LOCK` instructions on x86_64,
    // zero cross-producer cache-line contention, 100% TSan-clean std::atomic).
    struct alignas(kCacheLineSize) WriterStripe {
        std::atomic<bool> claimed{false};
        std::atomic<uint64_t> append_calls{0};
        std::atomic<uint64_t> append_success{0};
        std::atomic<uint64_t> append_bytes{0};
        std::atomic<uint64_t> append_errors{0};
        std::atomic<uint64_t> reserve_aborts{0};
    };

    // Exclusive per-Tailer stripes: eliminates `LOCK ADDQ` on both poll() hits and empty spins.
    struct alignas(kCacheLineSize) ReaderStripe {
        std::atomic<bool> claimed{false};
        std::atomic<uint64_t> poll_hits{0};
        std::atomic<uint64_t> poll_empty{0};
        std::atomic<uint64_t> poll_bytes{0};
    };

    std::array<WriterStripe, kWriterStripes> writer_stripes{};
    alignas(kCacheLineSize) WriterStripe writer_overflow{};

    std::array<ReaderStripe, kReaderStripes> reader_stripes{};
    alignas(kCacheLineSize) ReaderStripe reader_overflow{};

    // Rare / lifecycle / index / preheat counters
    alignas(kCacheLineSize) std::atomic<uint64_t> segment_rolls{0};
    std::atomic<uint64_t> preheat_hits{0};
    std::atomic<uint64_t> preheat_misses{0};
    std::atomic<uint64_t> lock_recoveries{0};
    std::atomic<uint64_t> index_hits{0};
    std::atomic<uint64_t> index_fallbacks{0};
    std::atomic<uint64_t> checkpoint_saves{0};

    // High-water-mark active stripe bounds so snapshot() scans only [0, bound) lines instead of 67.
    alignas(kCacheLineSize) std::atomic<size_t> writer_stripe_bound_{0};
    std::atomic<size_t> reader_stripe_bound_{0};

    [[nodiscard]] size_t acquire_writer_stripe() noexcept {
        for (size_t i = 0; i < kWriterStripes; ++i) {
            bool expected = false;
            if (writer_stripes[i].claimed.compare_exchange_strong(
                    expected, true, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                const size_t need = i + 1;
                size_t prev = writer_stripe_bound_.load(std::memory_order_relaxed);
                while (need > prev &&
                       !writer_stripe_bound_.compare_exchange_weak(
                           prev, need, std::memory_order_release, std::memory_order_relaxed)) {
                }
                return i;
            }
        }
        writer_stripe_bound_.store(kWriterStripes, std::memory_order_release);
        return kWriterStripes;  // Shared overflow stripe
    }

    void release_writer_stripe(size_t idx) noexcept {
        if (idx < kWriterStripes) {
            writer_stripes[idx].claimed.store(false, std::memory_order_release);
        }
    }

    [[nodiscard]] size_t acquire_reader_stripe() noexcept {
        for (size_t i = 0; i < kReaderStripes; ++i) {
            bool expected = false;
            if (reader_stripes[i].claimed.compare_exchange_strong(
                    expected, true, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                const size_t need = i + 1;
                size_t prev = reader_stripe_bound_.load(std::memory_order_relaxed);
                while (need > prev &&
                       !reader_stripe_bound_.compare_exchange_weak(
                           prev, need, std::memory_order_release, std::memory_order_relaxed)) {
                }
                return i;
            }
        }
        reader_stripe_bound_.store(kReaderStripes, std::memory_order_release);
        return kReaderStripes;  // Shared overflow stripe
    }

    void release_reader_stripe(size_t idx) noexcept {
        if (idx < kReaderStripes) {
            reader_stripes[idx].claimed.store(false, std::memory_order_release);
        }
    }

    static inline void add_single_writer(std::atomic<uint64_t>& counter, uint64_t delta) noexcept {
        const uint64_t cur = counter.load(std::memory_order_relaxed);
        counter.store(cur + delta, std::memory_order_relaxed);
    }

    void inc_append_calls(size_t stripe) noexcept {
        if (stripe < kWriterStripes) [[likely]] {
            add_single_writer(writer_stripes[stripe].append_calls, 1);
        } else {
            writer_overflow.append_calls.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void add_append_calls(size_t stripe, uint64_t count) noexcept {
        if (stripe < kWriterStripes) [[likely]] {
            add_single_writer(writer_stripes[stripe].append_calls, count);
        } else {
            writer_overflow.append_calls.fetch_add(count, std::memory_order_relaxed);
        }
    }

    void inc_append_success(size_t stripe, uint64_t bytes) noexcept {
        if (stripe < kWriterStripes) [[likely]] {
            auto& ws = writer_stripes[stripe];
            add_single_writer(ws.append_success, 1);
            add_single_writer(ws.append_bytes, bytes);
        } else {
            writer_overflow.append_success.fetch_add(1, std::memory_order_relaxed);
            writer_overflow.append_bytes.fetch_add(bytes, std::memory_order_relaxed);
        }
    }

    void inc_append_batch_success(size_t stripe, uint64_t count, uint64_t bytes) noexcept {
        if (stripe < kWriterStripes) [[likely]] {
            auto& ws = writer_stripes[stripe];
            add_single_writer(ws.append_success, count);
            add_single_writer(ws.append_bytes, bytes);
        } else {
            writer_overflow.append_success.fetch_add(count, std::memory_order_relaxed);
            writer_overflow.append_bytes.fetch_add(bytes, std::memory_order_relaxed);
        }
    }

    void inc_append_errors(size_t stripe) noexcept {
        if (stripe < kWriterStripes) [[likely]] {
            add_single_writer(writer_stripes[stripe].append_errors, 1);
        } else {
            writer_overflow.append_errors.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void inc_reserve_aborts(size_t stripe) noexcept {
        if (stripe < kWriterStripes) [[likely]] {
            add_single_writer(writer_stripes[stripe].reserve_aborts, 1);
        } else {
            writer_overflow.reserve_aborts.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void inc_poll_hits(size_t stripe, uint64_t bytes) noexcept {
        if (stripe < kReaderStripes) [[likely]] {
            auto& rs = reader_stripes[stripe];
            add_single_writer(rs.poll_hits, 1);
            add_single_writer(rs.poll_bytes, bytes);
        } else {
            reader_overflow.poll_hits.fetch_add(1, std::memory_order_relaxed);
            reader_overflow.poll_bytes.fetch_add(bytes, std::memory_order_relaxed);
        }
    }

    void inc_poll_hits_batch(size_t stripe, uint64_t count, uint64_t bytes) noexcept {
        if (stripe < kReaderStripes) [[likely]] {
            auto& rs = reader_stripes[stripe];
            add_single_writer(rs.poll_hits, count);
            add_single_writer(rs.poll_bytes, bytes);
        } else {
            reader_overflow.poll_hits.fetch_add(count, std::memory_order_relaxed);
            reader_overflow.poll_bytes.fetch_add(bytes, std::memory_order_relaxed);
        }
    }

    void inc_poll_empty(size_t stripe) noexcept {
        if (stripe < kReaderStripes) [[likely]] {
            add_single_writer(reader_stripes[stripe].poll_empty, 1);
        } else {
            reader_overflow.poll_empty.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void inc_segment_rolls() noexcept { segment_rolls.fetch_add(1, std::memory_order_relaxed); }
    [[nodiscard]] uint64_t segment_rolls_fast() const noexcept {
        return segment_rolls.load(std::memory_order_relaxed);
    }
    void inc_preheat_hits() noexcept { preheat_hits.fetch_add(1, std::memory_order_relaxed); }
    void inc_preheat_misses() noexcept { preheat_misses.fetch_add(1, std::memory_order_relaxed); }
    void inc_lock_recoveries() noexcept { lock_recoveries.fetch_add(1, std::memory_order_relaxed); }
    void inc_index_hits() noexcept { index_hits.fetch_add(1, std::memory_order_relaxed); }
    void inc_index_fallbacks() noexcept { index_fallbacks.fetch_add(1, std::memory_order_relaxed); }
    void inc_checkpoint_saves() noexcept { checkpoint_saves.fetch_add(1, std::memory_order_relaxed); }

    [[nodiscard]] MetricsSnapshot snapshot() const noexcept {
        MetricsSnapshot s;
        auto acc_writer = [&](const WriterStripe& ws) noexcept {
            s.append_calls += ws.append_calls.load(std::memory_order_relaxed);
            s.append_success += ws.append_success.load(std::memory_order_relaxed);
            s.append_bytes += ws.append_bytes.load(std::memory_order_relaxed);
            s.append_errors += ws.append_errors.load(std::memory_order_relaxed);
            s.reserve_aborts += ws.reserve_aborts.load(std::memory_order_relaxed);
        };
        const size_t w_bound = writer_stripe_bound_.load(std::memory_order_acquire);
        const size_t w_limit = (w_bound < kWriterStripes) ? w_bound : kWriterStripes;
        for (size_t i = 0; i < w_limit; ++i) {
            acc_writer(writer_stripes[i]);
        }
        if (w_limit == kWriterStripes) {
            acc_writer(writer_overflow);
        }

        auto acc_reader = [&](const ReaderStripe& rs) noexcept {
            s.poll_hits += rs.poll_hits.load(std::memory_order_relaxed);
            s.poll_empty += rs.poll_empty.load(std::memory_order_relaxed);
            s.poll_bytes += rs.poll_bytes.load(std::memory_order_relaxed);
        };
        const size_t r_bound = reader_stripe_bound_.load(std::memory_order_acquire);
        const size_t r_limit = (r_bound < kReaderStripes) ? r_bound : kReaderStripes;
        for (size_t i = 0; i < r_limit; ++i) {
            acc_reader(reader_stripes[i]);
        }
        if (r_limit == kReaderStripes) {
            acc_reader(reader_overflow);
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
    [[nodiscard]] size_t acquire_writer_stripe() noexcept { return 0; }
    void release_writer_stripe(size_t) noexcept {}
    [[nodiscard]] size_t acquire_reader_stripe() noexcept { return 0; }
    void release_reader_stripe(size_t) noexcept {}
    void inc_append_calls(size_t) noexcept {}
    void add_append_calls(size_t, uint64_t) noexcept {}
    void inc_append_success(size_t, uint64_t) noexcept {}
    void inc_append_batch_success(size_t, uint64_t, uint64_t) noexcept {}
    void inc_append_errors(size_t) noexcept {}
    void inc_reserve_aborts(size_t) noexcept {}
    void inc_poll_hits(size_t, uint64_t) noexcept {}
    void inc_poll_hits_batch(size_t, uint64_t, uint64_t) noexcept {}
    void inc_poll_empty(size_t) noexcept {}
    void inc_segment_rolls() noexcept {}
    [[nodiscard]] uint64_t segment_rolls_fast() const noexcept { return 0; }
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
