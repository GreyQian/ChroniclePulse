#include "chroniclepulse/chroniclepulse.hpp"
#include "framework/deep_test_framework.hpp"
#include "framework/verifier.hpp"
#include "storage/crc32c.hpp"

#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <random>
#include <thread>
#include <time.h>
#include <vector>

using namespace chroniclepulse;
using namespace chroniclepulse::test;
using namespace chroniclepulse::test::deep;

namespace {

[[nodiscard]] inline uint64_t mono_ns() noexcept {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
           static_cast<uint64_t>(ts.tv_nsec);
}

struct RecordedWriteOp {
    uint32_t producer_id = 0;
    uint64_t local_order = 0;
    uint64_t t_invoke_ns = 0;
    uint64_t t_return_ns = 0;
    Sequence first_seq = 0;
    uint32_t count = 1;
};

}  // namespace

// 1. Exact O(N log N) Sweep-Line Real-Time Linearizability Checker under 6-Producer Flat Combining!
CP_TEST(V03_StrictRealTimeLinearizabilitySweepLine_FlatCombiningAndMixedOps) {
    TempDir dir("v03_linearizability");
    QueueConfig cfg;
    cfg.segment_size = 128ULL * 1024ULL;  // Frequent rolling under 6-way contention
    cfg.max_message_size = 2048;
    cfg.index_spacing = 16;
    cfg.preheater.enabled = true;
    cfg.preheater.trigger_ratio = 0.25;

    auto q_res = Queue::open(dir.path(), cfg);
    CP_VERIFY_OK(q_res);
    auto& q = q_res.value();

    constexpr size_t kProducers = 6;
    constexpr size_t kConsumers = 4;
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    constexpr size_t kOpsPerProducer = 600;
#else
    constexpr size_t kOpsPerProducer = 3000;
#endif

    std::vector<std::vector<RecordedWriteOp>> prod_ops(kProducers);
    std::vector<std::vector<ProducedLedgerEntry>> prod_records(kProducers);
    std::atomic<bool> producers_finished{false};
    std::atomic<uint64_t> total_committed_records{0};
    std::atomic<bool> failed{false};
    std::mutex err_mu;
    std::string first_err;

    auto report_err = [&](const std::string& msg) {
        std::lock_guard<std::mutex> lk(err_mu);
        if (!failed.exchange(true)) {
            first_err = msg;
        }
    };

    std::barrier start_barrier(static_cast<std::ptrdiff_t>(kProducers + kConsumers));

    std::vector<std::thread> p_threads;
    for (size_t p = 0; p < kProducers; ++p) {
        p_threads.emplace_back([&, p]() {
            auto app_res = q.create_appender();
            if (!app_res) {
                report_err("create_appender failed");
                start_barrier.arrive_and_wait();
                return;
            }
            auto& app = app_res.value();
            prod_ops[p].reserve(kOpsPerProducer);
            prod_records[p].reserve(kOpsPerProducer * 2);
            std::mt19937_64 rng(global_seed() ^ (p * 0x9E3779B97F4A7C15ULL));
            uint64_t local_rec_idx = 0;

            start_barrier.arrive_and_wait();

            for (size_t op = 0; op < kOpsPerProducer && !failed.load(std::memory_order_relaxed); ++op) {
                const uint32_t mode = static_cast<uint32_t>(op % 20);
                if (mode == 7) {
                    // Mix in reserve() + commit() alongside Flat Combining append()!
                    const size_t len = 32 + static_cast<size_t>(rng() % 256);
                    auto payload = generate_test_payload({static_cast<uint32_t>(p), local_rec_idx, global_seed(), len});
                    const uint32_t crc = detail::crc32c(payload.data(), payload.size());

                    const uint64_t t0 = mono_ns();
                    auto rsv = app.reserve(len);
                    if (!rsv) {
                        report_err("reserve failed: " + rsv.status().to_string());
                        return;
                    }
                    std::memcpy(rsv.value().buffer().data(), payload.data(), len);
                    auto s = rsv.value().commit();
                    const uint64_t t1 = mono_ns();
                    if (!s) {
                        report_err("commit failed: " + s.status().to_string());
                        return;
                    }

                    prod_ops[p].push_back(RecordedWriteOp{
                        static_cast<uint32_t>(p), op, t0, t1, s.value(), 1U});
                    prod_records[p].push_back(ProducedLedgerEntry{
                        s.value(), static_cast<uint32_t>(p), local_rec_idx++,
                        static_cast<uint32_t>(len), crc});
                    total_committed_records.fetch_add(1, std::memory_order_relaxed);
#if CHRONICLEPULSE_ENABLE_BATCH
                } else if (mode == 15) {
                    // Mix in 3-item append_batch()!
                    constexpr size_t kB = 3;
                    std::vector<std::vector<std::byte>> bufs(kB);
                    std::vector<ByteSpan> spans(kB);
                    uint32_t crcs[kB]{};
                    for (size_t b = 0; b < kB; ++b) {
                        const size_t len = 16 + static_cast<size_t>(rng() % 120);
                        bufs[b] = generate_test_payload(
                            {static_cast<uint32_t>(p), local_rec_idx + b, global_seed(), len});
                        crcs[b] = detail::crc32c(bufs[b].data(), bufs[b].size());
                        spans[b] = ByteSpan(bufs[b]);
                    }
                    const uint64_t t0 = mono_ns();
                    auto br = app.append_batch(spans);
                    const uint64_t t1 = mono_ns();
                    if (!br.status.ok() || br.committed_count != kB) {
                        report_err("append_batch failed: " + br.status.to_string());
                        return;
                    }
                    prod_ops[p].push_back(RecordedWriteOp{
                        static_cast<uint32_t>(p), op, t0, t1, br.first_sequence, kB});
                    for (size_t b = 0; b < kB; ++b) {
                        prod_records[p].push_back(ProducedLedgerEntry{
                            br.first_sequence + b, static_cast<uint32_t>(p), local_rec_idx++,
                            static_cast<uint32_t>(bufs[b].size()), crcs[b]});
                    }
                    total_committed_records.fetch_add(kB, std::memory_order_relaxed);
#endif
                } else {
                    // Hot Flat-Combining append() path!
                    const size_t len = (op % 47 == 0) ? 0 : static_cast<size_t>(1 + (rng() % 200));
                    auto payload = generate_test_payload({static_cast<uint32_t>(p), local_rec_idx, global_seed(), len});
                    const uint32_t crc = detail::crc32c(payload.data(), payload.size());

                    const uint64_t t0 = mono_ns();
                    auto s = app.append(ByteSpan(payload));
                    const uint64_t t1 = mono_ns();
                    if (!s) {
                        report_err("append failed: " + s.status().to_string());
                        return;
                    }
                    prod_ops[p].push_back(RecordedWriteOp{
                        static_cast<uint32_t>(p), op, t0, t1, s.value(), 1U});
                    prod_records[p].push_back(ProducedLedgerEntry{
                        s.value(), static_cast<uint32_t>(p), local_rec_idx++,
                        static_cast<uint32_t>(len), crc});
                    total_committed_records.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }

    std::vector<std::vector<ConsumedLedgerEntry>> cons_records(kConsumers);
    std::vector<std::thread> c_threads;
    for (size_t c = 0; c < kConsumers; ++c) {
        c_threads.emplace_back([&, c]() {
            auto opt = SubscribeOptions::Anonymous(StartPosition::Earliest());
            opt.wait_strategy.type = (c == 0) ? WaitStrategyType::BusySpin
                                   : (c == 1) ? WaitStrategyType::Hybrid
                                   : (c == 2) ? WaitStrategyType::Futex
                                              : WaitStrategyType::Yield;
            auto tr = q.subscribe(opt);
            if (!tr) {
                report_err("subscribe failed");
                start_barrier.arrive_and_wait();
                return;
            }
            auto& tailer = tr.value();
            start_barrier.arrive_and_wait();

            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
            while (!failed.load(std::memory_order_relaxed)) {
                auto v = tailer.poll_wait(std::chrono::milliseconds(10));
                if (v.error_code() == ErrorCode::NoData) {
                    if (producers_finished.load(std::memory_order_acquire) &&
                        cons_records[c].size() == total_committed_records.load(std::memory_order_acquire)) {
                        break;
                    }
                    if (std::chrono::steady_clock::now() > deadline) {
                        report_err("consumer timed out");
                        return;
                    }
                    continue;
                }
                if (!v) {
                    report_err("consumer poll error: " + v.status().to_string());
                    return;
                }
                const uint32_t crc = detail::crc32c(v.value().payload().data(), v.value().size());
                cons_records[c].push_back(ConsumedLedgerEntry{
                    v.value().sequence(), static_cast<uint32_t>(v.value().size()), crc});
                v.value().advance();
            }
        });
    }

    for (auto& t : p_threads) t.join();
    producers_finished.store(true, std::memory_order_release);
    for (auto& t : c_threads) t.join();

    if (failed.load()) {
        throw TestFailure(first_err);
    }

    const uint64_t expected_total = total_committed_records.load();
    CP_VERIFY_EQ(q.tail_sequence(), expected_total);

    // A. Verify global bijection onto [0 .. expected_total - 1] & per-producer monotonic sequence!
    std::vector<ProducedLedgerEntry> global_records;
    global_records.reserve(expected_total);
    for (size_t p = 0; p < kProducers; ++p) {
        for (size_t i = 1; i < prod_records[p].size(); ++i) {
            CP_VERIFY(prod_records[p][i - 1].queue_seq < prod_records[p][i].queue_seq);
            CP_VERIFY_EQ(prod_records[p][i].local_seq, i);
        }
        global_records.insert(global_records.end(), prod_records[p].begin(), prod_records[p].end());
    }
    std::sort(global_records.begin(), global_records.end(),
              [](const ProducedLedgerEntry& a, const ProducedLedgerEntry& b) {
                  return a.queue_seq < b.queue_seq;
              });
    CP_VERIFY_EQ(global_records.size(), expected_total);
    for (size_t i = 0; i < global_records.size(); ++i) {
        CP_VERIFY_EQ(global_records[i].queue_seq, i);
    }

    // B. Exact O(N log N) Sweep-Line Real-Time Linearizability Verification across ALL threads!
    // Theorem: An execution of total-order atomic appends/batches is linearizable iff for every
    // pair of operations A and B with t_return_ns(A) < t_invoke_ns(B), last_seq(A) < first_seq(B).
    std::vector<RecordedWriteOp> by_ret;
    std::vector<RecordedWriteOp> by_inv;
    for (const auto& po : prod_ops) {
        by_ret.insert(by_ret.end(), po.begin(), po.end());
        by_inv.insert(by_inv.end(), po.begin(), po.end());
    }
    std::sort(by_ret.begin(), by_ret.end(),
              [](const RecordedWriteOp& a, const RecordedWriteOp& b) {
                  return a.t_return_ns < b.t_return_ns;
              });
    std::sort(by_inv.begin(), by_inv.end(),
              [](const RecordedWriteOp& a, const RecordedWriteOp& b) {
                  return a.t_invoke_ns < b.t_invoke_ns;
              });

    size_t ret_cursor = 0;
    bool has_completed_op = false;
    Sequence max_completed_seq = 0;

    for (const auto& b : by_inv) {
        while (ret_cursor < by_ret.size() && by_ret[ret_cursor].t_return_ns < b.t_invoke_ns) {
            const Sequence a_last = by_ret[ret_cursor].first_seq + by_ret[ret_cursor].count - 1;
            if (!has_completed_op || a_last > max_completed_seq) {
                max_completed_seq = a_last;
                has_completed_op = true;
            }
            ++ret_cursor;
        }
        if (has_completed_op) {
            CP_SCOPED_TRACE("Linearizability violation: max_completed_seq=" << max_completed_seq
                            << " >= b.first_seq=" << b.first_seq
                            << " (b.producer=" << b.producer_id << ")");
            CP_VERIFY(max_completed_seq < b.first_seq);
        }
    }

    // C. Verify all 4 consumers match exact linearizable order!
    for (size_t c = 0; c < kConsumers; ++c) {
        auto rep = verify_consumer_against_global(global_records, cons_records[c], 0);
        if (!rep.ok) {
            throw TestFailure("Consumer " + std::to_string(c) + " mismatch: " + rep.first_error);
        }
    }

    q.close();
    auto audit = audit_queue_directory_on_disk(dir.path(), true, false);
    CP_VERIFY(audit.ok);
    CP_VERIFY_EQ(audit.total_records, expected_total);
}

// 2. BiasedPin Zero-Atomic ReadView Cross-Thread Transfer, Tailer Move, & Post-Close Torture
CP_TEST(V03_BiasedPinCrossThreadReadViewHandoffTailerMoveAndCloseTorture) {
    // Warm up allocator/thread caches first so FD/VMA delta check is exact
    {
        TempDir warm("v03_warm");
        auto q = Queue::open(warm.path());
        CP_VERIFY_OK(q);
    }
    const size_t fds_before = count_process_fds();
    CP_VERIFY_EQ(count_queue_vmas(), 0ULL);

    {
        TempDir dir("v03_biased_pin");
        QueueConfig cfg;
        cfg.segment_size = 65536;  // 64 KiB -> 15+ segment rolls while ReadViews fly across threads!
        cfg.max_message_size = 2048;

        auto q_res = Queue::open(dir.path(), cfg);
        CP_VERIFY_OK(q_res);
        Queue q = std::move(q_res.value());

        // Subscribe on Main Thread T0, then MOVE Tailer into Consumer Thread T1!
        auto sub_on_main = q.subscribe(SubscribeOptions::Anonymous(StartPosition::Earliest()));
        CP_VERIFY_OK(sub_on_main);

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
        constexpr size_t kTotal = 800;
#else
        constexpr size_t kTotal = 2500;
#endif

        struct CrossThreadPacket {
            ReadView view;
            Sequence expected_seq = 0;
            uint8_t expected_fill = 0;
            size_t expected_len = 0;
        };

        std::mutex work_mu;
        std::condition_variable work_cv;
        std::deque<CrossThreadPacket> work_q;
        bool poller_done = false;
        std::atomic<size_t> verified_on_workers{0};

        // 3 Worker Threads destroy ReadViews on FOREIGN threads (even after Tailer & Queue close!)
        std::vector<std::thread> workers;
        for (int w = 0; w < 3; ++w) {
            workers.emplace_back([&, w]() {
                while (true) {
                    CrossThreadPacket pkt;
                    {
                        std::unique_lock<std::mutex> lk(work_mu);
                        work_cv.wait(lk, [&]() { return !work_q.empty() || poller_done; });
                        if (work_q.empty()) {
                            break;
                        }
                        pkt = std::move(work_q.front());
                        work_q.pop_front();
                    }
                    // Delay worker 0 slightly on early views so segment 0 is uncached by Queue::close()
                    // while ReadView is still alive on worker 0!
                    if (w == 0 && (pkt.expected_seq % 400 == 0)) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(3));
                    }
                    CP_VERIFY(pkt.view.valid());
                    CP_VERIFY_EQ(pkt.view.sequence(), pkt.expected_seq);
                    CP_VERIFY_EQ(pkt.view.size(), pkt.expected_len);
                    for (size_t i = 0; i < pkt.expected_len; ++i) {
                        if (static_cast<uint8_t>(pkt.view.payload()[i]) != pkt.expected_fill) {
                            std::abort();
                        }
                    }
                    verified_on_workers.fetch_add(1, std::memory_order_relaxed);
                    // ~ReadView() runs HERE on foreign worker thread!
                }
            });
        }

        std::thread producer([&]() {
            auto app = q.create_appender();
            CP_VERIFY_OK(app);
            for (size_t i = 0; i < kTotal; ++i) {
                const size_t len = 200 + (i % 400);
                std::vector<std::byte> buf(len, static_cast<std::byte>((i * 19 + 3) & 0xFFU));
                CP_VERIFY_OK(app.value().append(ByteSpan(buf)));
            }
        });

        // Poller thread T1 takes moved Tailer, polls half, then HANDS Tailer via move to T2 for second half!
        Tailer mid_handoff_tailer;
        std::thread poller1([&, t1 = std::move(sub_on_main.value())]() mutable {
            for (size_t i = 0; i < kTotal / 2; ++i) {
                auto v = t1.poll_wait(std::chrono::seconds(10));
                CP_VERIFY_OK(v);
                // Advance cursor before shipping ReadView to foreign worker thread!
                v.value().advance();
                {
                    std::lock_guard<std::mutex> lk(work_mu);
                    work_q.push_back(CrossThreadPacket{
                        std::move(v.value()), i,
                        static_cast<uint8_t>((i * 19 + 3) & 0xFFU),
                        200 + (i % 400)});
                }
                work_cv.notify_one();
            }
            // Move already-bound Tailer from T1 to mid_handoff_tailer!
            mid_handoff_tailer = std::move(t1);
        });
        poller1.join();

        std::thread poller2([&, t2 = std::move(mid_handoff_tailer)]() mutable {
            for (size_t i = kTotal / 2; i < kTotal; ++i) {
                auto v = t2.poll_wait(std::chrono::seconds(10));
                CP_VERIFY_OK(v);
                v.value().advance();
                {
                    std::lock_guard<std::mutex> lk(work_mu);
                    work_q.push_back(CrossThreadPacket{
                        std::move(v.value()), i,
                        static_cast<uint8_t>((i * 19 + 3) & 0xFFU),
                        200 + (i % 400)});
                }
                work_cv.notify_one();
            }
            // t2 (~Tailer) is destroyed HERE while worker threads STILL hold un-destroyed ReadViews!
        });

        producer.join();
        poller2.join();

        // Close Queue BEFORE signalling workers to finish draining remaining ReadViews!
        q.close();

        {
            std::lock_guard<std::mutex> lk(work_mu);
            poller_done = true;
        }
        work_cv.notify_all();
        for (auto& w : workers) w.join();

        CP_VERIFY_EQ(verified_on_workers.load(), kTotal);
    }

    // Exact ZERO leaked FDs and EXACT ZERO leaked ChroniclePulse mmap VMAs (.cpq/.idx/control.shm)!
    const size_t fds_after = count_process_fds();
    CP_VERIFY_EQ(fds_after, fds_before);
    CP_VERIFY_EQ(count_queue_vmas(), 0ULL);
}

// 3. Metrics Stripe Overflow (>32 concurrent Appenders & Tailers) and Exact Counter Accounting
CP_TEST(V03_MetricsStripeOverflow40HandlesAndExactAccounting) {
#if CHRONICLEPULSE_ENABLE_METRICS
    TempDir dir("v03_metrics_overflow");
    QueueConfig cfg;
    cfg.segment_size = 256ULL * 1024ULL;
    cfg.max_message_size = 256;

    auto q_res = Queue::open(dir.path(), cfg);
    CP_VERIFY_OK(q_res);
    auto& q = q_res.value();

    // Open 40 concurrent Appenders (> kWriterStripes = 32) and 40 concurrent Tailers (> kReaderStripes = 32)!
    constexpr size_t kHandles = 40;
    std::vector<Appender> appenders;
    std::vector<Tailer> tailers;
    appenders.reserve(kHandles);
    tailers.reserve(kHandles);

    for (size_t i = 0; i < kHandles; ++i) {
        auto a = q.create_appender();
        CP_VERIFY_OK(a);
        appenders.push_back(std::move(a.value()));

        auto t = q.subscribe(SubscribeOptions::Anonymous(StartPosition::Earliest()));
        CP_VERIFY_OK(t);
        tailers.push_back(std::move(t.value()));
    }

    // Each of the 40 appenders appends 3 valid 10-byte records + 1 oversized error + 1 aborted reservation
    const std::string msg10(10, 'M');
    const std::string oversize(300, 'E');
    for (size_t i = 0; i < kHandles; ++i) {
        for (int k = 0; k < 3; ++k) {
            CP_VERIFY_OK(appenders[i].append(msg10));
        }
        CP_VERIFY_ERR(appenders[i].append(oversize), ErrorCode::MessageTooLarge);
        auto rsv = appenders[i].reserve(32);
        CP_VERIFY_OK(rsv);
        rsv.value().abort();
    }

    // Close half the appenders and open 10 fresh ones (exercising stripe release & reuse without losing history!)
    appenders.resize(20);
    for (size_t i = 0; i < 10; ++i) {
        auto a = q.create_appender();
        CP_VERIFY_OK(a);
        CP_VERIFY_OK(a.value().append(msg10));
        appenders.push_back(std::move(a.value()));
    }

    const uint64_t expected_success = kHandles * 3 + 10;  // 130 records
    const uint64_t expected_errors = kHandles;            // 40 errors
    const uint64_t expected_aborts = kHandles;            // 40 aborts
    const uint64_t expected_calls = expected_success + expected_errors + expected_aborts;

    // Drain all 130 records across all 40 tailers + 1 empty poll per tailer
    for (size_t i = 0; i < kHandles; ++i) {
        for (uint64_t r = 0; r < expected_success; ++r) {
            auto v = tailers[i].poll();
            CP_VERIFY_OK(v);
            v.value().advance();
        }
        CP_VERIFY_ERR(tailers[i].poll(), ErrorCode::NoData);
    }

    const MetricsSnapshot m = q.metrics();
    CP_VERIFY_EQ(m.append_calls, expected_calls);
    CP_VERIFY_EQ(m.append_success, expected_success);
    CP_VERIFY_EQ(m.append_bytes, expected_success * 10ULL);
    CP_VERIFY_EQ(m.append_errors, expected_errors);
    CP_VERIFY_EQ(m.reserve_aborts, expected_aborts);
    CP_VERIFY_EQ(m.poll_hits, kHandles * expected_success);
    CP_VERIFY_EQ(m.poll_bytes, kHandles * expected_success * 10ULL);
    CP_VERIFY_EQ(m.poll_empty, kHandles);
#else
    CP_VERIFY(true);
#endif
}

// 4. Jittered Micro-Sleep Stress Across Spin / UMWAIT (WAITPKG) / Dekker / Futex Transitions
CP_TEST(V03_WaitStrategyJitteredTransitionStress_ZeroLostWakeup) {
    TempDir dir("v03_wait_jitter");
    QueueConfig cfg;
    cfg.segment_size = 65536;
    cfg.max_message_size = 512;

    auto q_res = Queue::open(dir.path(), cfg);
    CP_VERIFY_OK(q_res);
    auto& q = q_res.value();

    constexpr size_t kMessages = 350;
    std::atomic<bool> ok{true};
    std::vector<std::thread> readers;

    for (WaitStrategyType wt : {WaitStrategyType::BusySpin, WaitStrategyType::Hybrid,
                                WaitStrategyType::Futex, WaitStrategyType::Yield}) {
        readers.emplace_back([&, wt]() {
            auto opt = SubscribeOptions::Anonymous(StartPosition::Earliest());
            opt.wait_strategy.type = wt;
            opt.wait_strategy.spin_iterations = 32;
            opt.wait_strategy.yield_iterations = 16;
            opt.wait_strategy.futex_timeout_us = 2000;
            auto tr = q.subscribe(opt);
            if (!tr) { ok.store(false); return; }
            for (Sequence i = 0; i < kMessages; ++i) {
                auto v = tr.value().poll_wait(std::chrono::seconds(5));
                if (!v.ok() || v.value().sequence() != i) {
                    ok.store(false);
                    return;
                }
                v.value().advance();
            }
        });
    }

    auto app = q.create_appender();
    CP_VERIFY_OK(app);
    std::mt19937_64 rng(global_seed() + 555);
    for (size_t i = 0; i < kMessages; ++i) {
        // Sweep delay across 0 us (spin), 10 us (UMWAIT C0.1/C0.2), 40 us (Dekker transition), 400 us (futex sleep)!
        const uint32_t delay_us = static_cast<uint32_t>(rng() % 250);
        if (delay_us > 0 && (i % 3 == 0)) {
            std::this_thread::sleep_for(std::chrono::microseconds(delay_us));
        }
        CP_VERIFY_OK(app.value().append("w-" + std::to_string(i)));
    }

    for (auto& r : readers) r.join();
    CP_VERIFY(ok.load());
}

CP_DEEP_TEST_MAIN()
