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

// 5. P04 Heavy Batch-FC + Single-FC + Reserve Strict Linearizability & FsyncEveryRecord Group Commit
CP_TEST(V03_BatchFcSingleFcReserveLinearizabilityAndGroupCommit) {
    auto verify_sweep_line = [](const std::vector<std::vector<RecordedWriteOp>>& ops_per_prod) {
        std::vector<RecordedWriteOp> by_ret;
        std::vector<RecordedWriteOp> by_inv;
        for (const auto& po : ops_per_prod) {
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
                                << " >= b.first_seq=" << b.first_seq);
                CP_VERIFY(max_completed_seq < b.first_seq);
            }
        }
    };

    // Part A: 6 producers heavily mixing Batch-FC append_batch() + Single-FC append() + reserve()/commit()
    {
        TempDir dir("v03_p04_batch_fc_lin");
        QueueConfig cfg;
        cfg.segment_size = 128ULL * 1024ULL;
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
        constexpr size_t kOpsPerProducer = 300;
#else
        constexpr size_t kOpsPerProducer = 1200;
#endif

        std::vector<std::vector<RecordedWriteOp>> prod_ops(kProducers);
        std::vector<std::vector<ProducedLedgerEntry>> prod_records(kProducers);
        std::atomic<bool> producers_finished{false};
        std::atomic<uint64_t> total_committed{0};
        std::atomic<bool> failed{false};
        std::mutex err_mu;
        std::string first_err;
        auto report_err = [&](const std::string& msg) {
            std::lock_guard<std::mutex> lk(err_mu);
            if (!failed.exchange(true)) first_err = msg;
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
                std::mt19937_64 rng(global_seed() ^ (p * 0x517CC1B727220A95ULL));
                uint64_t local_idx = 0;
                start_barrier.arrive_and_wait();

                for (size_t op = 0; op < kOpsPerProducer && !failed.load(std::memory_order_relaxed); ++op) {
                    const uint32_t kind = static_cast<uint32_t>(op % 10);
#if CHRONICLEPULSE_ENABLE_BATCH
                    if (kind < 5) {
                        // 50% Batch-FC append_batch with variable batch sizes 1..8!
                        const size_t kB = 1 + static_cast<size_t>(rng() % 8);
                        std::vector<std::vector<std::byte>> bufs(kB);
                        std::vector<ByteSpan> spans(kB);
                        std::vector<uint32_t> crcs(kB);
                        for (size_t b = 0; b < kB; ++b) {
                            const size_t len = (b == 0 && op % 19 == 0)
                                                   ? 0
                                                   : (1 + static_cast<size_t>(rng() % 180));
                            bufs[b] = generate_test_payload(
                                {static_cast<uint32_t>(p), local_idx + b, global_seed() + 11, len});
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
                            static_cast<uint32_t>(p), op, t0, t1, br.first_sequence,
                            static_cast<uint32_t>(kB)});
                        for (size_t b = 0; b < kB; ++b) {
                            prod_records[p].push_back(ProducedLedgerEntry{
                                br.first_sequence + b, static_cast<uint32_t>(p), local_idx++,
                                static_cast<uint32_t>(bufs[b].size()), crcs[b]});
                        }
                        total_committed.fetch_add(kB, std::memory_order_relaxed);
                        continue;
                    }
#endif
                    if (kind == 9) {
                        const size_t len = 16 + static_cast<size_t>(rng() % 200);
                        auto payload = generate_test_payload(
                            {static_cast<uint32_t>(p), local_idx, global_seed() + 11, len});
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
                            s.value(), static_cast<uint32_t>(p), local_idx++,
                            static_cast<uint32_t>(len), crc});
                        total_committed.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        const size_t len = 1 + static_cast<size_t>(rng() % 180);
                        auto payload = generate_test_payload(
                            {static_cast<uint32_t>(p), local_idx, global_seed() + 11, len});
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
                            s.value(), static_cast<uint32_t>(p), local_idx++,
                            static_cast<uint32_t>(len), crc});
                        total_committed.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            });
        }

        // 2 consumers use Tailer::drain(), 2 use Tailer::poll_wait()
        std::vector<std::vector<ConsumedLedgerEntry>> cons_records(kConsumers);
        std::vector<std::thread> c_threads;
        for (size_t c = 0; c < kConsumers; ++c) {
            c_threads.emplace_back([&, c]() {
                auto opt = SubscribeOptions::Anonymous(StartPosition::Earliest());
                opt.wait_strategy.type = (c % 2 == 0) ? WaitStrategyType::Hybrid
                                                      : WaitStrategyType::BusySpin;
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
                    if (c < 2) {
                        auto dr = tailer.drain(
                            [&](const BorrowedRecord& rec) {
                                const uint32_t crc =
                                    detail::crc32c(rec.payload.data(), rec.payload.size());
                                cons_records[c].push_back(ConsumedLedgerEntry{
                                    rec.sequence, static_cast<uint32_t>(rec.payload.size()), crc});
                            },
                            64);
                        if (!dr) {
                            report_err("drain error: " + dr.status().to_string());
                            return;
                        }
                        if (dr.value() == 0) {
                            if (producers_finished.load(std::memory_order_acquire) &&
                                cons_records[c].size() ==
                                    total_committed.load(std::memory_order_acquire)) {
                                break;
                            }
                            if (std::chrono::steady_clock::now() > deadline) {
                                report_err("drain consumer timed out");
                                return;
                            }
                            std::this_thread::yield();
                        }
                    } else {
                        auto v = tailer.poll_wait(std::chrono::milliseconds(10));
                        if (v.error_code() == ErrorCode::NoData) {
                            if (producers_finished.load(std::memory_order_acquire) &&
                                cons_records[c].size() ==
                                    total_committed.load(std::memory_order_acquire)) {
                                break;
                            }
                            if (std::chrono::steady_clock::now() > deadline) {
                                report_err("poll_wait consumer timed out");
                                return;
                            }
                            continue;
                        }
                        if (!v) {
                            report_err("poll_wait error: " + v.status().to_string());
                            return;
                        }
                        const uint32_t crc =
                            detail::crc32c(v.value().payload().data(), v.value().size());
                        cons_records[c].push_back(ConsumedLedgerEntry{
                            v.value().sequence(), static_cast<uint32_t>(v.value().size()), crc});
                        v.value().advance();
                    }
                }
            });
        }

        for (auto& t : p_threads) t.join();
        producers_finished.store(true, std::memory_order_release);
        for (auto& t : c_threads) t.join();
        if (failed.load()) throw TestFailure(first_err);

        const uint64_t expected_total = total_committed.load();
        CP_VERIFY_EQ(q.tail_sequence(), expected_total);

        std::vector<ProducedLedgerEntry> global_records;
        global_records.reserve(expected_total);
        for (size_t p = 0; p < kProducers; ++p) {
            for (size_t i = 1; i < prod_records[p].size(); ++i) {
                CP_VERIFY(prod_records[p][i - 1].queue_seq < prod_records[p][i].queue_seq);
            }
            global_records.insert(global_records.end(), prod_records[p].begin(),
                                  prod_records[p].end());
        }
        std::sort(global_records.begin(), global_records.end(),
                  [](const ProducedLedgerEntry& a, const ProducedLedgerEntry& b) {
                      return a.queue_seq < b.queue_seq;
                  });
        CP_VERIFY_EQ(global_records.size(), expected_total);
        for (size_t i = 0; i < global_records.size(); ++i) {
            CP_VERIFY_EQ(global_records[i].queue_seq, i);
        }

        verify_sweep_line(prod_ops);
        for (size_t c = 0; c < kConsumers; ++c) {
            auto rep = verify_consumer_against_global(global_records, cons_records[c], 0);
            if (!rep.ok) {
                throw TestFailure("Batch-FC consumer " + std::to_string(c) + ": " + rep.first_error);
            }
        }
        q.close();
        auto audit = audit_queue_directory_on_disk(dir.path(), true, false);
        CP_VERIFY(audit.ok);
        CP_VERIFY_EQ(audit.total_records, expected_total);
    }

    // Part B: Group Commit under SyncMode::FsyncEveryRecord (4 concurrent writers)
    {
        TempDir dir("v03_p04_group_commit_fsync");
        QueueConfig cfg;
        cfg.segment_size = 65536;
        cfg.max_message_size = 512;
        cfg.sync_mode = SyncMode::FsyncEveryRecord;

        auto q_res = Queue::open(dir.path(), cfg);
        CP_VERIFY_OK(q_res);
        auto& q = q_res.value();

        constexpr size_t kWriters = 4;
        constexpr size_t kOps = 20;
        std::vector<std::vector<RecordedWriteOp>> ops(kWriters);
        std::atomic<uint64_t> total{0};
        std::atomic<bool> failed{false};
        std::barrier bar(static_cast<std::ptrdiff_t>(kWriters));
        std::vector<std::thread> writers;

        for (size_t w = 0; w < kWriters; ++w) {
            writers.emplace_back([&, w]() {
                auto app_res = q.create_appender();
                if (!app_res) {
                    failed.store(true);
                    bar.arrive_and_wait();
                    return;
                }
                auto& app = app_res.value();
                bar.arrive_and_wait();
                for (size_t i = 0; i < kOps; ++i) {
#if CHRONICLEPULSE_ENABLE_BATCH
                    if (i % 4 == 0) {
                        std::string a = "gc-b0-" + std::to_string(w) + "-" + std::to_string(i);
                        std::string b = "gc-b1-" + std::to_string(w) + "-" + std::to_string(i);
                        ByteSpan spans[2] = {
                            ByteSpan(reinterpret_cast<const std::byte*>(a.data()), a.size()),
                            ByteSpan(reinterpret_cast<const std::byte*>(b.data()), b.size()),
                        };
                        const uint64_t t0 = mono_ns();
                        auto br = app.append_batch(spans);
                        const uint64_t t1 = mono_ns();
                        if (!br.status.ok() || br.committed_count != 2) {
                            failed.store(true);
                            return;
                        }
                        ops[w].push_back(RecordedWriteOp{
                            static_cast<uint32_t>(w), i, t0, t1, br.first_sequence, 2U});
                        total.fetch_add(2, std::memory_order_relaxed);
                        continue;
                    }
#endif
                    std::string msg = "gc-s-" + std::to_string(w) + "-" + std::to_string(i);
                    const uint64_t t0 = mono_ns();
                    auto s = app.append(msg);
                    const uint64_t t1 = mono_ns();
                    if (!s) {
                        failed.store(true);
                        return;
                    }
                    ops[w].push_back(RecordedWriteOp{
                        static_cast<uint32_t>(w), i, t0, t1, s.value(), 1U});
                    total.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }
        for (auto& th : writers) th.join();
        CP_VERIFY(!failed.load());
        CP_VERIFY_EQ(q.tail_sequence(), total.load());
        verify_sweep_line(ops);

        auto t = q.subscribe(SubscribeOptions::Anonymous(StartPosition::Earliest()));
        CP_VERIFY_OK(t);
        uint64_t seen = 0;
        while (seen < total.load()) {
            auto dr = t.value().drain(
                [&](const BorrowedRecord& rec) {
                    CP_VERIFY_EQ(rec.sequence, seen);
                    ++seen;
                },
                32);
            CP_VERIFY_OK(dr);
            CP_VERIFY(dr.value() > 0);
        }
        CP_VERIFY_EQ(seen, total.load());
        q.close();
        auto audit = audit_queue_directory_on_disk(dir.path(), true, false);
        CP_VERIFY(audit.ok);
        CP_VERIFY_EQ(audit.total_records, total.load());
    }
}

// 6. P04 Tailer::drain() Exhaustive Equivalence, Early-Stop, ActiveView, Exception Safety & Bounded Metrics
CP_TEST(V03_TailerDrainEquivalenceEarlyStopActiveViewExceptionAndBoundedMetrics) {
    TempDir dir("v03_p04_drain_safety");
    QueueConfig cfg;
    cfg.segment_size = 65536;  // Small segment -> guaranteed 3+ segment rolls!
    cfg.max_message_size = 2048;
    cfg.index_spacing = 16;

    auto q_res = Queue::open(dir.path(), cfg);
    CP_VERIFY_OK(q_res);
    auto& q = q_res.value();

    // Populate records spanning 3+ segments across all CRC dispatch sizes (0, 1..31, 32..128 ILP, 129..900 VPCLMUL)
    constexpr size_t kRecords = 840;
    std::vector<std::vector<std::byte>> expected_payloads(kRecords);
    uint64_t expected_payload_bytes = 0;
    {
        auto app = q.create_appender();
        CP_VERIFY_OK(app);
        std::mt19937_64 rng(global_seed() ^ 0xABCDEF0123456789ULL);
        for (size_t i = 0; i < kRecords; ++i) {
            size_t len = 0;
            switch (i % 7) {
                case 0: len = 0; break;
                case 1: len = 1 + (i % 31); break;        // < 32B inline
                case 2: len = 32 + (i % 33); break;       // 32..64B ILP
                case 3: len = 65 + (i % 64); break;       // 65..128B ILP
                case 4: len = 129 + (i % 128); break;     // 129..256B VPCLMUL
                default: len = 400 + static_cast<size_t>(rng() % 500); break;
            }
            expected_payloads[i].resize(len);
            for (size_t b = 0; b < len; ++b) {
                expected_payloads[i][b] = static_cast<std::byte>((i * 29 + b * 7 + 0x51) & 0xFFU);
            }
            auto s = app.value().append(ByteSpan(expected_payloads[i]));
            CP_VERIFY_OK(s);
            CP_VERIFY_EQ(s.value(), i);
            expected_payload_bytes += len;
        }
    }

    CP_VERIFY(count_segment_files(dir.path()) >= 3ULL);
#if CHRONICLEPULSE_ENABLE_METRICS
    const uint64_t rolls_fast = q.segment_rolls();
    CP_VERIFY(rolls_fast >= 2ULL);
    CP_VERIFY_EQ(rolls_fast, q.metrics().segment_rolls);
#else
    CP_VERIFY_EQ(q.segment_rolls(), 0ULL);
#endif

    // A. Byte-for-byte equivalence: Tailer A (poll) vs Tailer B (drain with void callback, varied max_records)
    auto ta = q.subscribe(SubscribeOptions::Anonymous(StartPosition::Earliest()));
    auto tb = q.subscribe(SubscribeOptions::Anonymous(StartPosition::Earliest()));
    CP_VERIFY_OK(ta);
    CP_VERIFY_OK(tb);

    std::vector<SegmentId> poll_seg_ids(kRecords, 0);
    for (size_t i = 0; i < kRecords; ++i) {
        auto v = ta.value().poll();
        CP_VERIFY_OK(v);
        CP_VERIFY_EQ(v.value().sequence(), i);
        CP_VERIFY_EQ(v.value().size(), expected_payloads[i].size());
        if (!expected_payloads[i].empty()) {
            CP_VERIFY_EQ(std::memcmp(v.value().payload().data(), expected_payloads[i].data(),
                                     expected_payloads[i].size()),
                         0);
        }
        poll_seg_ids[i] = v.value().segment_id();
        v.value().advance();
    }
    CP_VERIFY_ERR(ta.value().poll(), ErrorCode::NoData);

    // drain(..., 0) must return 0 cleanly without advancing
    {
        auto z = tb.value().drain([](const BorrowedRecord&) {}, 0);
        CP_VERIFY_OK(z);
        CP_VERIFY_EQ(z.value(), 0ULL);
        CP_VERIFY_EQ(tb.value().next_sequence(), 0ULL);
    }

    size_t b_idx = 0;
    const size_t kStepSizes[] = {1, 7, 13, 64, 512};
    size_t step_pos = 0;
    while (b_idx < kRecords) {
        const size_t lim = kStepSizes[step_pos++ % 5];
        auto dr = tb.value().drain(
            [&](const BorrowedRecord& rec) {
                CP_VERIFY_EQ(rec.sequence, b_idx);
                CP_VERIFY_EQ(rec.segment_id, poll_seg_ids[b_idx]);
                CP_VERIFY_EQ(rec.size(), expected_payloads[b_idx].size());
                if (!expected_payloads[b_idx].empty()) {
                    CP_VERIFY_EQ(std::memcmp(rec.payload.data(), expected_payloads[b_idx].data(),
                                             expected_payloads[b_idx].size()),
                                 0);
                }
                ++b_idx;
            },
            lim);
        CP_VERIFY_OK(dr);
        CP_VERIFY(dr.value() > 0 && dr.value() <= lim);
    }
    CP_VERIFY_EQ(b_idx, kRecords);
    CP_VERIFY_EQ(tb.value().next_sequence(), kRecords);
    {
        auto empty_dr = tb.value().drain([](const BorrowedRecord&) {}, 64);
        CP_VERIFY_OK(empty_dr);
        CP_VERIFY_EQ(empty_dr.value(), 0ULL);
    }

    // B. bool callback early-stop (`return false`) + seamless resume
    auto tc = q.subscribe(SubscribeOptions::Anonymous(StartPosition::Earliest()));
    CP_VERIFY_OK(tc);
    size_t early_seen = 0;
    auto early_dr = tc.value().drain(
        [&](const BorrowedRecord& rec) -> bool {
            CP_VERIFY_EQ(rec.sequence, early_seen);
            ++early_seen;
            return early_seen < 17;  // Stop after delivering sequence 16 (17 records total)
        },
        64);
    CP_VERIFY_OK(early_dr);
    CP_VERIFY_EQ(early_dr.value(), 17ULL);
    CP_VERIFY_EQ(tc.value().next_sequence(), 17ULL);

    // Resume from sequence 17 and check no gap or duplicate
    auto resume_dr = tc.value().drain(
        [&](const BorrowedRecord& rec) -> bool {
            CP_VERIFY_EQ(rec.sequence, early_seen);
            ++early_seen;
            return true;
        },
        10);
    CP_VERIFY_OK(resume_dr);
    CP_VERIFY_EQ(resume_dr.value(), 10ULL);
    CP_VERIFY_EQ(tc.value().next_sequence(), 27ULL);

    // C. ActiveView enforcement: re-entrant calls inside drain() AND drain() while ReadView held
    {
        auto held = tc.value().poll();
        CP_VERIFY_OK(held);
        CP_VERIFY_ERR(tc.value().drain([](const BorrowedRecord&) {}, 8), ErrorCode::ActiveView);
        held.value().advance();
    }
    CP_VERIFY_EQ(tc.value().next_sequence(), 28ULL);

    bool checked_reentrant = false;
    auto reent_dr = tc.value().drain(
        [&](const BorrowedRecord& rec) -> bool {
            CP_VERIFY_EQ(rec.sequence, 28ULL);
            std::vector<std::byte> tmp;
            CP_VERIFY_ERR(tc.value().poll(), ErrorCode::ActiveView);
            CP_VERIFY_ERR(tc.value().poll_copy(tmp), ErrorCode::ActiveView);
            CP_VERIFY_ERR(tc.value().seek(0), ErrorCode::ActiveView);
            CP_VERIFY_ERR(tc.value().seek_to_end(), ErrorCode::ActiveView);
            CP_VERIFY_ERR(tc.value().drain([](const BorrowedRecord&) {}, 4), ErrorCode::ActiveView);
            checked_reentrant = true;
            return false;
        },
        8);
    CP_VERIFY_OK(reent_dr);
    CP_VERIFY(checked_reentrant);
    CP_VERIFY_EQ(reent_dr.value(), 1ULL);
    CP_VERIFY_EQ(tc.value().next_sequence(), 29ULL);

    // D. Exception thrown inside drain() callback safely restores has_active_view=false & cursor!
    struct DrainTestException {};
    size_t pre_throw_count = 0;
    bool caught_exc = false;
    try {
        (void)tc.value().drain(
            [&](const BorrowedRecord& rec) {
                CP_VERIFY_EQ(rec.sequence, 29ULL + pre_throw_count);
                if (pre_throw_count == 5) {
                    throw DrainTestException{};
                }
                ++pre_throw_count;
            },
            32);
    } catch (const DrainTestException&) {
        caught_exc = true;
    }
    CP_VERIFY(caught_exc);
    CP_VERIFY_EQ(pre_throw_count, 5ULL);
    // Cursor MUST have committed the 5 delivered records (29..33) and point right at 34 (throwing record)!
    CP_VERIFY_EQ(tc.value().next_sequence(), 34ULL);
    // has_active_view MUST be false -> poll() and drain() immediately succeed starting at 34!
    {
        auto after_exc_v = tc.value().poll();
        CP_VERIFY_OK(after_exc_v);
        CP_VERIFY_EQ(after_exc_v.value().sequence(), 34ULL);
        after_exc_v.value().advance();
    }
    size_t c_rem = 35;
    while (c_rem < kRecords) {
        auto dr = tc.value().drain(
            [&](const BorrowedRecord& rec) {
                CP_VERIFY_EQ(rec.sequence, c_rem);
                ++c_rem;
            },
            128);
        CP_VERIFY_OK(dr);
        CP_VERIFY(dr.value() > 0);
    }
    CP_VERIFY_EQ(c_rem, kRecords);

    // E. Bounded MetricsCounters::snapshot() exactness across poll() + drain() + exception path
#if CHRONICLEPULSE_ENABLE_METRICS
    const MetricsSnapshot m = q.metrics();
    CP_VERIFY_EQ(m.segment_rolls, q.segment_rolls());
    // All 3 tailers (ta, tb, tc) each consumed all kRecords exactly once!
    CP_VERIFY_EQ(m.poll_hits, 3ULL * kRecords);
    CP_VERIFY_EQ(m.poll_bytes, 3ULL * expected_payload_bytes);
    // ta hit 1 empty poll, tb hit 1 empty drain -> exact 2 poll_empty!
    CP_VERIFY_EQ(m.poll_empty, 2ULL);
#endif
}

// 7. P04 Intra-Process Queue::create_exclusive_appender() Mutual Exclusion, Rolls & Dekker Wakeup
CP_TEST(V03_IntraProcessExclusiveAppenderMutualExclusionRollsAndDekkerWakeup) {
    TempDir dir("v03_p04_exclusive_intra");
    QueueConfig cfg;
    cfg.segment_size = 65536;  // Small segment -> multiple rolls!
    cfg.max_message_size = 2048;
    cfg.index_spacing = 8;

    auto q_res = Queue::open(dir.path(), cfg);
    CP_VERIFY_OK(q_res);
    auto& q = q_res.value();

    std::vector<std::string> expected;
    {
        auto excl_res = q.create_exclusive_appender();
        CP_VERIFY_OK(excl_res);
        auto& excl = excl_res.value();

        // Mutual exclusion: neither another exclusive nor a normal appender can coexist!
        CP_VERIFY_ERR(q.create_exclusive_appender(), ErrorCode::SubscriptionBusy);
        CP_VERIFY_ERR(q.create_appender(), ErrorCode::SubscriptionBusy);

        // Exercise append(), append_batch(), reserve()+commit(), reserve()+abort() across 3+ rolls!
        for (size_t i = 0; i < 500; ++i) {
            if (i % 17 == 0) {
                auto rsv = excl.reserve(64);
                CP_VERIFY_OK(rsv);
                rsv.value().abort();
            }
            if (i % 7 == 0) {
                std::string p(420 + (i % 8), static_cast<char>('a' + (i % 26)));
                auto rsv = excl.reserve(p.size());
                CP_VERIFY_OK(rsv);
                std::memcpy(rsv.value().buffer().data(), p.data(), p.size());
                auto s = rsv.value().commit();
                CP_VERIFY_OK(s);
                CP_VERIFY_EQ(s.value(), expected.size());
                expected.push_back(std::move(p));
#if CHRONICLEPULSE_ENABLE_BATCH
            } else if (i % 5 == 0) {
                std::string p0(300 + (i % 8), static_cast<char>('A' + (i % 26)));
                std::string p1(11 + (i % 55), static_cast<char>('0' + (i % 10)));
                std::string p2;  // 0-byte empty payload in batch
                ByteSpan spans[3] = {
                    ByteSpan(reinterpret_cast<const std::byte*>(p0.data()), p0.size()),
                    ByteSpan(reinterpret_cast<const std::byte*>(p1.data()), p1.size()),
                    ByteSpan(reinterpret_cast<const std::byte*>(p2.data()), p2.size()),
                };
                auto br = excl.append_batch(spans);
                CP_VERIFY(br.status.ok());
                CP_VERIFY_EQ(br.committed_count, 3ULL);
                CP_VERIFY_EQ(br.first_sequence, expected.size());
                expected.push_back(std::move(p0));
                expected.push_back(std::move(p1));
                expected.push_back(std::move(p2));
#endif
            } else {
                std::string p(350 + (i % 13), static_cast<char>('K' + (i % 15)));
                auto s = excl.append(p);
                CP_VERIFY_OK(s);
                CP_VERIFY_EQ(s.value(), expected.size());
                expected.push_back(std::move(p));
            }
        }

        CP_VERIFY(count_segment_files(dir.path()) >= 3ULL);
#if CHRONICLEPULSE_ENABLE_METRICS
        CP_VERIFY(q.segment_rolls() >= 2ULL);
#endif

        // Dekker wakeup test: Hybrid + Futex readers (with P04 default futex_timeout_us=0!) sleep
        // deeply across 15 ms idle gaps and MUST be woken by ExclusiveAppender's XCHG + notify!
        const Sequence start_wake_seq = expected.size();
        constexpr size_t kWakeMsgs = 12;
        std::atomic<bool> wake_ok{true};
        std::barrier ready_bar(3);
        std::vector<std::thread> wake_readers;
        for (WaitStrategyType wt : {WaitStrategyType::Hybrid, WaitStrategyType::Futex}) {
            wake_readers.emplace_back([&, wt]() {
                auto opt = SubscribeOptions::Anonymous(StartPosition::AtSequence(start_wake_seq));
                opt.wait_strategy.type = wt;  // Uses default futex_timeout_us = 0!
                auto tr = q.subscribe(opt);
                ready_bar.arrive_and_wait();
                if (!tr) {
                    wake_ok.store(false);
                    return;
                }
                for (size_t k = 0; k < kWakeMsgs; ++k) {
                    auto v = tr.value().poll_wait(std::chrono::seconds(5));
                    if (!v.ok() || v.value().sequence() != start_wake_seq + k) {
                        wake_ok.store(false);
                        return;
                    }
                    v.value().advance();
                }
            });
        }
        ready_bar.arrive_and_wait();

        for (size_t burst = 0; burst < 3; ++burst) {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            for (size_t j = 0; j < 4; ++j) {
                std::string msg = "excl-wake-" + std::to_string(burst) + "-" + std::to_string(j);
                if (j == 3) {
                    auto rsv = excl.reserve(msg.size());
                    CP_VERIFY_OK(rsv);
                    std::memcpy(rsv.value().buffer().data(), msg.data(), msg.size());
                    auto s = rsv.value().commit();
                    CP_VERIFY_OK(s);
                } else {
                    auto s = excl.append(msg);
                    CP_VERIFY_OK(s);
                }
                expected.push_back(std::move(msg));
            }
        }
        for (auto& th : wake_readers) th.join();
        CP_VERIFY(wake_ok.load());
    }  // ~Appender() releases exclusive writer lock & clears exclusive_writer_active!

    // Clean handback to regular Appender (which blocks exclusive while alive)
    {
        auto reg_res = q.create_appender();
        CP_VERIFY_OK(reg_res);
        CP_VERIFY_ERR(q.create_exclusive_appender(), ErrorCode::SubscriptionBusy);
        for (int i = 0; i < 10; ++i) {
            std::string msg = "post-excl-regular-" + std::to_string(i);
            auto s = reg_res.value().append(msg);
            CP_VERIFY_OK(s);
            CP_VERIFY_EQ(s.value(), expected.size());
            expected.push_back(std::move(msg));
        }
    }

    // Re-acquire a fresh exclusive appender cleanly after regular appender closes
    {
        auto excl2 = q.create_exclusive_appender();
        CP_VERIFY_OK(excl2);
        std::string tail_msg = "reacquired-exclusive-tail";
        auto s = excl2.value().append(tail_msg);
        CP_VERIFY_OK(s);
        CP_VERIFY_EQ(s.value(), expected.size());
        expected.push_back(std::move(tail_msg));
    }

    // Full end-to-end verification via Tailer::drain() + raw on-disk byte audit!
    auto tr = q.subscribe(SubscribeOptions::Anonymous(StartPosition::Earliest()));
    CP_VERIFY_OK(tr);
    size_t idx = 0;
    while (idx < expected.size()) {
        auto dr = tr.value().drain(
            [&](const BorrowedRecord& rec) {
                CP_VERIFY_EQ(rec.sequence, idx);
                CP_VERIFY_EQ(rec.payload_as_string(), expected[idx]);
                ++idx;
            },
            64);
        CP_VERIFY_OK(dr);
        CP_VERIFY(dr.value() > 0);
    }
    CP_VERIFY_EQ(idx, expected.size());

    q.close();
    auto audit = audit_queue_directory_on_disk(dir.path(), true, true);
    if (!audit.ok) {
        throw TestFailure("ExclusiveAppender on-disk audit failed: " + audit.error_detail);
    }
    CP_VERIFY_EQ(audit.total_records, expected.size());
}

// 8. P05 Concurrent Mixed-Size K=4 Tailer::drain() TSan Guard & DrainGuard Early-Stop/Exception
CP_TEST(V03_P05ConcurrentMixedSizeK4DrainTsanGuardAndDrainGuardSafety) {
    TempDir dir("v03_p05_k4_drain_tsan");
    QueueConfig cfg;
    cfg.segment_size = 65536;  // Forces multiple segment rolls during concurrent drain!
    cfg.max_message_size = 2048;
    cfg.index_spacing = 16;

    auto q_res = Queue::open(dir.path(), cfg);
    CP_VERIFY_OK(q_res);
    auto& q = q_res.value();

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    constexpr size_t kPhase1 = 120;  // Alternating 256B + 1024B
    constexpr size_t kPhase2 = 120;  // Alternating 64B + 256B + 512B
    constexpr size_t kPhase3 = 128;  // Uniform 64B (64) + 256B (64) bursts
#else
    constexpr size_t kPhase1 = 240;
    constexpr size_t kPhase2 = 240;
    constexpr size_t kPhase3 = 256;
#endif
    constexpr size_t kTotal = kPhase1 + kPhase2 + kPhase3;

    auto expected_len_for = [](size_t idx) -> size_t {
        if (idx < kPhase1) {
            return (idx % 2 == 0) ? 256U : 1024U;
        }
        if (idx < kPhase1 + kPhase2) {
            const size_t r = (idx - kPhase1) % 3;
            return (r == 0) ? 64U : (r == 1) ? 256U : 512U;
        }
        return ((idx - kPhase1 - kPhase2) < (kPhase3 / 2)) ? 64U : 256U;
    };

    std::atomic<bool> failed{false};
    std::mutex err_mu;
    std::string first_err;
    auto report_err = [&](const std::string& msg) {
        std::lock_guard<std::mutex> lk(err_mu);
        if (!failed.exchange(true)) {
            first_err = msg;
        }
    };

    std::barrier start_bar(3);  // 1 producer + 2 concurrent drain() readers
    std::vector<std::thread> readers;
    for (size_t r = 0; r < 2; ++r) {
        readers.emplace_back([&, r]() {
            auto tr = q.subscribe(SubscribeOptions::Anonymous(StartPosition::Earliest()));
            if (!tr) {
                report_err("subscribe failed");
                start_bar.arrive_and_wait();
                return;
            }
            auto& tailer = tr.value();
            start_bar.arrive_and_wait();

            size_t next_idx = 0;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
            while (next_idx < kTotal && !failed.load(std::memory_order_relaxed)) {
                auto dr = tailer.drain(
                    [&](const BorrowedRecord& rec) {
                        if (rec.sequence != next_idx) {
                            report_err("seq mismatch on reader " + std::to_string(r));
                            return;
                        }
                        const size_t want_len = expected_len_for(next_idx);
                        if (rec.size() != want_len) {
                            report_err("len mismatch at seq " + std::to_string(next_idx));
                            return;
                        }
                        const uint8_t tag = static_cast<uint8_t>((next_idx * 31 + 7) & 0xFFU);
                        if (static_cast<uint8_t>(rec.payload[0]) != tag ||
                            static_cast<uint8_t>(rec.payload[want_len - 1]) !=
                                static_cast<uint8_t>(tag ^ 0x5AU)) {
                            report_err("payload corruption at seq " + std::to_string(next_idx));
                            return;
                        }
                        ++next_idx;
                    },
                    64);
                if (!dr) {
                    report_err("drain failed: " + dr.status().to_string());
                    return;
                }
                if (dr.value() == 0) {
                    if (std::chrono::steady_clock::now() > deadline) {
                        report_err("reader timed out at " + std::to_string(next_idx));
                        return;
                    }
                    std::this_thread::yield();
                }
            }
        });
    }

    std::thread producer([&]() {
        auto app = q.create_appender();
        if (!app) {
            report_err("create_appender failed");
            start_bar.arrive_and_wait();
            return;
        }
        start_bar.arrive_and_wait();
        std::vector<std::byte> buf(1024);
        for (size_t i = 0; i < kTotal && !failed.load(std::memory_order_relaxed); ++i) {
            const size_t len = expected_len_for(i);
            const uint8_t tag = static_cast<uint8_t>((i * 31 + 7) & 0xFFU);
            std::memset(buf.data(), tag, len);
            buf[len - 1] = static_cast<std::byte>(tag ^ 0x5AU);
            auto s = app.value().append(ByteSpan(buf.data(), len));
            if (!s || s.value() != i) {
                report_err("append failed at " + std::to_string(i));
                return;
            }
        }
    });

    producer.join();
    for (auto& th : readers) th.join();
    if (failed.load()) {
        throw TestFailure(first_err);
    }
    CP_VERIFY(count_segment_files(dir.path()) >= 3ULL);

    // DrainGuard early-stop & exception safety specifically inside uniform K=4 64B/256B bursts!
    const Sequence kUniformStart = kPhase1 + kPhase2;
    auto td = q.subscribe(SubscribeOptions::Anonymous(StartPosition::AtSequence(kUniformStart)));
    CP_VERIFY_OK(td);

    // Early-stop at item 5 inside a 16-item K=4 mini-batch (64B uniform burst)
    size_t early_cnt = 0;
    auto es = td.value().drain(
        [&](const BorrowedRecord& rec) -> bool {
            CP_VERIFY_EQ(rec.sequence, kUniformStart + early_cnt);
            CP_VERIFY_EQ(rec.size(), 64ULL);
            ++early_cnt;
            return early_cnt < 5;
        },
        32);
    CP_VERIFY_OK(es);
    CP_VERIFY_EQ(es.value(), 5ULL);
    CP_VERIFY_EQ(td.value().next_sequence(), kUniformStart + 5ULL);

    // Exception thrown at item 7 inside a 16-item K=4 mini-batch -> exact 7 items committed!
    struct K4DrainExc {};
    size_t before_throw = 0;
    bool caught = false;
    try {
        (void)td.value().drain(
            [&](const BorrowedRecord& rec) {
                CP_VERIFY_EQ(rec.sequence, kUniformStart + 5ULL + before_throw);
                if (before_throw == 7) {
                    throw K4DrainExc{};
                }
                ++before_throw;
            },
            32);
    } catch (const K4DrainExc&) {
        caught = true;
    }
    CP_VERIFY(caught);
    CP_VERIFY_EQ(before_throw, 7ULL);
    CP_VERIFY_EQ(td.value().next_sequence(), kUniformStart + 12ULL);

    // Resume cleanly through remaining 64B & 256B K=4 bursts to end!
    Sequence cur = kUniformStart + 12ULL;
    while (cur < kTotal) {
        auto dr = td.value().drain(
            [&](const BorrowedRecord& rec) {
                CP_VERIFY_EQ(rec.sequence, cur);
                CP_VERIFY_EQ(rec.size(), expected_len_for(cur));
                ++cur;
            },
            64);
        CP_VERIFY_OK(dr);
        CP_VERIFY(dr.value() > 0);
    }
    CP_VERIFY_EQ(cur, kTotal);
}

// 9. P05 Adaptive Keep-Warm Futex Decay & WaitStrategyConfig Modes
CP_TEST(V03_P05AdaptiveKeepWarmFutexDecayAndConfigModes) {
    TempDir dir("v03_p05_keepwarm_futex");
    QueueConfig cfg;
    cfg.segment_size = 65536;
    cfg.max_message_size = 256;

    auto q_res = Queue::open(dir.path(), cfg);
    CP_VERIFY_OK(q_res);
    auto& q = q_res.value();

    // Part A: Default adaptive keep-warm (futex_timeout_us=0, window=50ms, interval=500us)
    // Tests both active keep-warm bursts (5ms gaps) AND post-window deep-sleep wakeup (110ms gap)!
    {
        auto opt = SubscribeOptions::Anonymous(StartPosition::Earliest());
        opt.wait_strategy.type = WaitStrategyType::Hybrid;
        opt.wait_strategy.futex_timeout_us = 0;
        opt.wait_strategy.futex_keepwarm_window_ms = 50;
        opt.wait_strategy.futex_keepwarm_interval_us = 500;
        auto tr = q.subscribe(opt);
        CP_VERIFY_OK(tr);

        constexpr size_t kKeepWarmMsgs = 5;
        constexpr size_t kDeepSleepMsgs = 2;
        constexpr size_t kTotalA = kKeepWarmMsgs + kDeepSleepMsgs;
        std::atomic<bool> ok{true};
        std::barrier bar(2);

        std::thread reader([&]() {
            bar.arrive_and_wait();
            for (Sequence i = 0; i < kTotalA; ++i) {
                auto v = tr.value().poll_wait(std::chrono::seconds(5));
                if (!v.ok() || v.value().sequence() != i) {
                    ok.store(false);
                    return;
                }
                v.value().advance();
            }
        });

        auto app = q.create_appender();
        CP_VERIFY_OK(app);
        bar.arrive_and_wait();

        for (size_t i = 0; i < kKeepWarmMsgs; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            CP_VERIFY_OK(app.value().append("kw-" + std::to_string(i)));
        }
        // Sleep > 50ms keep-warm window + exponential decay (~32ms) so reader enters unbounded futex!
        std::this_thread::sleep_for(std::chrono::milliseconds(110));
        for (size_t i = 0; i < kDeepSleepMsgs; ++i) {
            CP_VERIFY_OK(app.value().append("deep-" + std::to_string(i)));
        }
        reader.join();
        CP_VERIFY(ok.load());
    }

    // Part B: Immediate deep sleep (futex_keepwarm_window_ms=0) & static bounded timeout (2000us)
    {
        const Sequence base_seq = q.tail_sequence();
        auto opt_imm = SubscribeOptions::Anonymous(StartPosition::AtSequence(base_seq));
        opt_imm.wait_strategy.type = WaitStrategyType::Hybrid;
        opt_imm.wait_strategy.futex_timeout_us = 0;
        opt_imm.wait_strategy.futex_keepwarm_window_ms = 0;

        auto opt_static = SubscribeOptions::Anonymous(StartPosition::AtSequence(base_seq));
        opt_static.wait_strategy.type = WaitStrategyType::Hybrid;
        opt_static.wait_strategy.futex_timeout_us = 2000;

        auto t_imm = q.subscribe(opt_imm);
        auto t_static = q.subscribe(opt_static);
        CP_VERIFY_OK(t_imm);
        CP_VERIFY_OK(t_static);

        std::atomic<bool> ok{true};
        std::barrier bar(3);
        auto run_reader = [&](Tailer& t) {
            bar.arrive_and_wait();
            for (Sequence k = 0; k < 4; ++k) {
                auto v = t.poll_wait(std::chrono::seconds(5));
                if (!v.ok() || v.value().sequence() != base_seq + k) {
                    ok.store(false);
                    return;
                }
                v.value().advance();
            }
        };
        std::thread r1(run_reader, std::ref(t_imm.value()));
        std::thread r2(run_reader, std::ref(t_static.value()));

        auto app = q.create_appender();
        CP_VERIFY_OK(app);
        bar.arrive_and_wait();
        for (size_t k = 0; k < 4; ++k) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            CP_VERIFY_OK(app.value().append("mode-" + std::to_string(k)));
        }
        r1.join();
        r2.join();
        CP_VERIFY(ok.load());
    }
}

// 10. P05 ExclusiveAppender + MEMBARRIER Dekker Multi-Reader Wakeup Stress (0 Lost Wakeups)
CP_TEST(V03_P05ExclusiveAppenderMembarrierDekkerMultiReaderWakeupStress) {
    TempDir dir("v03_p05_excl_membarrier_stress");
    QueueConfig cfg;
    cfg.segment_size = 65536;
    cfg.max_message_size = 512;

    auto q_res = Queue::open(dir.path(), cfg);
    CP_VERIFY_OK(q_res);
    auto& q = q_res.value();

    auto excl_res = q.create_exclusive_appender();
    CP_VERIFY_OK(excl_res);
    auto& excl = excl_res.value();

    constexpr size_t kReaders = 4;
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    constexpr size_t kOps = 80;
#else
    constexpr size_t kOps = 150;
#endif
    std::atomic<uint64_t> expected_total{0};
    std::atomic<bool> prod_done{false};
    std::atomic<bool> ok{true};
    std::barrier bar(static_cast<std::ptrdiff_t>(kReaders + 1));

    std::vector<std::thread> readers;
    for (size_t r = 0; r < kReaders; ++r) {
        readers.emplace_back([&, r]() {
            auto opt = SubscribeOptions::Anonymous(StartPosition::Earliest());
            opt.wait_strategy.type =
                (r < 2) ? WaitStrategyType::Futex : WaitStrategyType::Hybrid;
            opt.wait_strategy.futex_timeout_us = 0;  // Unbounded futex -> relies on Dekker wakeup!
            opt.wait_strategy.spin_iterations = 16;
            opt.wait_strategy.yield_iterations = 8;
            auto tr = q.subscribe(opt);
            bar.arrive_and_wait();
            if (!tr) {
                ok.store(false);
                return;
            }
            Sequence next_seq = 0;
            while (true) {
                auto v = tr.value().poll_wait(std::chrono::seconds(5));
                if (!v.ok()) {
                    ok.store(false);
                    return;
                }
                if (v.value().sequence() != next_seq) {
                    ok.store(false);
                    return;
                }
                v.value().advance();
                ++next_seq;
                if (prod_done.load(std::memory_order_acquire) &&
                    next_seq == expected_total.load(std::memory_order_acquire)) {
                    break;
                }
            }
        });
    }

    bar.arrive_and_wait();
    std::mt19937_64 rng(global_seed() ^ 0x4D454D42415252ULL);
    uint64_t total = 0;
    for (size_t i = 0; i < kOps; ++i) {
        if (i % 25 == 24) {
            std::this_thread::sleep_for(std::chrono::milliseconds(6));
        } else if (i % 3 == 0) {
            std::this_thread::sleep_for(std::chrono::microseconds(20 + (rng() % 200)));
        }
#if CHRONICLEPULSE_ENABLE_BATCH
        if (i % 7 == 0) {
            std::string a = "mb-b0-" + std::to_string(i);
            std::string b = "mb-b1-" + std::to_string(i);
            ByteSpan spans[2] = {
                ByteSpan(reinterpret_cast<const std::byte*>(a.data()), a.size()),
                ByteSpan(reinterpret_cast<const std::byte*>(b.data()), b.size()),
            };
            auto br = excl.append_batch(spans);
            CP_VERIFY(br.status.ok());
            CP_VERIFY_EQ(br.committed_count, 2ULL);
            total += 2;
            continue;
        }
#endif
        if (i % 5 == 0) {
            std::string msg = "mb-rsv-" + std::to_string(i);
            auto rsv = excl.reserve(msg.size());
            CP_VERIFY_OK(rsv);
            std::memcpy(rsv.value().buffer().data(), msg.data(), msg.size());
            CP_VERIFY_OK(rsv.value().commit());
            ++total;
        } else {
            CP_VERIFY_OK(excl.append("mb-app-" + std::to_string(i)));
            ++total;
        }
    }

    const uint64_t final_total = total + 1;
    expected_total.store(final_total, std::memory_order_release);
    prod_done.store(true, std::memory_order_release);
    CP_VERIFY_OK(excl.append("mb-final"));

    for (auto& th : readers) th.join();
    CP_VERIFY(ok.load());
}

CP_DEEP_TEST_MAIN()
