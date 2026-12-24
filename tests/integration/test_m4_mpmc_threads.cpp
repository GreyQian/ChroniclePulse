#include "chroniclepulse/chroniclepulse.hpp"
#include "framework/test_framework.hpp"
#include "framework/verifier.hpp"
#include "storage/crc32c.hpp"

#include <atomic>
#include <barrier>
#include <chrono>
#include <cstring>
#include <thread>
#include <vector>

using namespace chroniclepulse;
using namespace chroniclepulse::test;

namespace {

void run_mpmc_matrix_case(size_t num_producers,
                          size_t num_consumers,
                          size_t msgs_per_producer,
                          uint64_t seed) {
    TempDir dir("c01_mpmc");
    QueueConfig cfg;
    cfg.segment_size = 256ULL * 1024ULL;  // 256 KiB => frequent concurrent segment rolling!
    cfg.max_message_size = 2048;
    cfg.index_spacing = 32;

    auto q_res = Queue::open(dir.path(), cfg);
    CP_REQUIRE_OK(q_res);
    auto& q = q_res.value();

    const size_t total_msgs = num_producers * msgs_per_producer;
    std::vector<std::vector<ProducedLedgerEntry>> producer_ledgers(num_producers);
    std::vector<std::vector<ConsumedLedgerEntry>> consumer_ledgers(num_consumers);

    std::barrier start_barrier(static_cast<std::ptrdiff_t>(num_producers + num_consumers));
    std::atomic<bool> any_error{false};
    std::string error_msg;
    std::mutex err_mu;

    auto record_err = [&](const std::string& msg) {
        std::lock_guard<std::mutex> lk(err_mu);
        if (!any_error.exchange(true)) {
            error_msg = msg;
        }
    };

    std::vector<std::thread> producers;
    for (size_t p = 0; p < num_producers; ++p) {
        producers.emplace_back([&, p]() {
            auto app_res = q.create_appender();
            if (!app_res) {
                record_err("create_appender failed: " + app_res.status().to_string());
                start_barrier.arrive_and_wait();
                return;
            }
            auto& app = app_res.value();
            auto& ledger = producer_ledgers[p];
            ledger.reserve(msgs_per_producer);
            std::mt19937_64 rng(seed ^ (p * 0x9E3779B97F4A7C15ULL));

            start_barrier.arrive_and_wait();

            for (size_t i = 0; i < msgs_per_producer; ++i) {
                // Mix of empty, small, aligned, unaligned, and larger payloads
                size_t len = (i % 53 == 0) ? 0 : static_cast<size_t>(1 + (rng() % 300));
                auto payload = generate_test_payload({static_cast<uint32_t>(p), i, seed, len});
                uint32_t crc = detail::crc32c(payload.data(), payload.size());

                auto seq_res = app.append(ByteSpan(payload));
                if (!seq_res) {
                    record_err("append failed: " + seq_res.status().to_string());
                    return;
                }
                ledger.push_back(ProducedLedgerEntry{
                    seq_res.value(), static_cast<uint32_t>(p), i,
                    static_cast<uint32_t>(len), crc});

                if ((i & 0x1FFU) == 0U && (rng() & 1U)) {
                    std::this_thread::yield();
                }
            }
        });
    }

    std::vector<std::thread> consumers;
    for (size_t c = 0; c < num_consumers; ++c) {
        consumers.emplace_back([&, c]() {
            auto opt = SubscribeOptions::Anonymous(StartPosition::Earliest());
            // Exercise multiple wait strategies across consumers!
            if (c % 3 == 0) opt.wait_strategy.type = WaitStrategyType::BusySpin;
            else if (c % 3 == 1) opt.wait_strategy.type = WaitStrategyType::Hybrid;
            else opt.wait_strategy.type = WaitStrategyType::Futex;

            auto tail_res = q.subscribe(opt);
            if (!tail_res) {
                record_err("subscribe failed: " + tail_res.status().to_string());
                start_barrier.arrive_and_wait();
                return;
            }
            auto& tailer = tail_res.value();
            auto& ledger = consumer_ledgers[c];
            ledger.reserve(total_msgs);

            start_barrier.arrive_and_wait();

            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
            while (ledger.size() < total_msgs && !any_error.load(std::memory_order_acquire)) {
                auto v = tailer.poll_wait(std::chrono::milliseconds(50));
                if (v.error_code() == ErrorCode::NoData) {
                    if (std::chrono::steady_clock::now() > deadline) {
                        record_err("consumer " + std::to_string(c) + " timed out at " +
                                   std::to_string(ledger.size()) + "/" + std::to_string(total_msgs));
                        return;
                    }
                    continue;
                }
                if (!v) {
                    record_err("consumer poll failed: " + v.status().to_string());
                    return;
                }
                uint32_t crc = detail::crc32c(v.value().payload().data(), v.value().size());
                ledger.push_back(ConsumedLedgerEntry{
                    v.value().sequence(), static_cast<uint32_t>(v.value().size()), crc});
                v.value().advance();
            }
        });
    }

    for (auto& t : producers) t.join();
    for (auto& t : consumers) t.join();

    if (any_error.load()) {
        throw TestFailure(error_msg);
    }

    // Merge and verify global total order + per-producer ordering
    std::vector<ProducedLedgerEntry> global;
    global.reserve(total_msgs);
    for (const auto& pl : producer_ledgers) {
        global.insert(global.end(), pl.begin(), pl.end());
    }
    auto g_rep = verify_producer_global_order(global, num_producers, msgs_per_producer);
    CP_REQUIRE(g_rep.ok);
    CP_REQUIRE(count_segment_files(dir.path()) >= 3ULL);
#if CHRONICLEPULSE_ENABLE_METRICS
    CP_REQUIRE(q.metrics().segment_rolls >= 2);
#endif

    // Verify EVERY SINGLE CONSUMER independently against the exact global order!
    for (size_t c = 0; c < num_consumers; ++c) {
        auto c_rep = verify_consumer_against_global(global, consumer_ledgers[c], 0);
        if (!c_rep.ok) {
            throw TestFailure("consumer " + std::to_string(c) + " failed: " + c_rep.first_error);
        }
    }
}

}  // namespace

CP_TEST(C01_SingleProcessMatrix_1x1_1x4_4x1_4x4) {
    // Under sanitizers use moderate counts for fast turnaround while still triggering many segment rolls;
    // release/stress tests run higher scale in M6.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    constexpr size_t kPerProd = 4000;
#else
    constexpr size_t kPerProd = 15000;
#endif
    const uint64_t base = global_seed();
    run_mpmc_matrix_case(1, 1, kPerProd, base + 1);
    run_mpmc_matrix_case(1, 4, kPerProd, base + 2);
    run_mpmc_matrix_case(4, 1, kPerProd, base + 3);
    run_mpmc_matrix_case(4, 4, kPerProd, base + 4);
}

CP_TEST(C01_HappensBeforeOrderingAcrossThreads) {
    TempDir dir("c01_hb");
    QueueConfig cfg;
    cfg.segment_size = 128ULL * 1024ULL;
    cfg.max_message_size = 1024;

    auto q_res = Queue::open(dir.path(), cfg);
    CP_REQUIRE_OK(q_res);
    auto& q = q_res.value();

    constexpr int kRounds = 500;
    std::atomic<int> turn{0};
    std::atomic<Sequence> last_seq_a{0};
    std::atomic<bool> failed{false};

    std::thread tA([&]() {
        auto app = q.create_appender();
        CP_REQUIRE_OK(app);
        for (int r = 0; r < kRounds; ++r) {
            while (turn.load(std::memory_order_acquire) != 2 * r) {
                std::this_thread::yield();
            }
            auto s = app.value().append("from-A");
            CP_REQUIRE_OK(s);
            last_seq_a.store(s.value(), std::memory_order_release);
            turn.store(2 * r + 1, std::memory_order_release);
        }
    });

    std::thread tB([&]() {
        auto app = q.create_appender();
        CP_REQUIRE_OK(app);
        for (int r = 0; r < kRounds; ++r) {
            while (turn.load(std::memory_order_acquire) != 2 * r + 1) {
                std::this_thread::yield();
            }
            Sequence a_seq = last_seq_a.load(std::memory_order_acquire);
            auto s = app.value().append("from-B");
            CP_REQUIRE_OK(s);
            // B started strictly after A returned -> MUST satisfy seq(A) < seq(B)!
            if (!(a_seq < s.value())) {
                failed.store(true, std::memory_order_release);
            }
            turn.store(2 * r + 2, std::memory_order_release);
        }
    });

    tA.join();
    tB.join();
    CP_REQUIRE(!failed.load());
    CP_REQUIRE_EQ(q.tail_sequence(), static_cast<Sequence>(2 * kRounds));
}

CP_TEST(C03_ProducerFirstAndSlowReaderIsolation) {
    TempDir dir("c03_producer_first");
    QueueConfig cfg;
    cfg.segment_size = 65536;  // 64 KiB => many segment rolls!
    cfg.max_message_size = 1024;

    auto q_res = Queue::open(dir.path(), cfg);
    CP_REQUIRE_OK(q_res);
    auto& q = q_res.value();

    // Phase 1: Write 500 records with ZERO readers attached (must cross multiple segments cleanly!)
    constexpr size_t kZeroReaderCount = 500;
    {
        auto app = q.create_appender();
        CP_REQUIRE_OK(app);
        for (size_t i = 0; i < kZeroReaderCount; ++i) {
            auto p = generate_test_payload({0, i, global_seed(), 256});
            CP_REQUIRE_OK(app.value().append(ByteSpan(p)));
        }
    }
    CP_REQUIRE_EQ(q.tail_sequence(), kZeroReaderCount);
    CP_REQUIRE(count_segment_files(dir.path()) >= 3ULL);
#if CHRONICLEPULSE_ENABLE_METRICS
    CP_REQUIRE(q.metrics().segment_rolls >= 2);
#endif

    // Phase 2: Slow reader opens at Earliest, holds ReadView at seq=0 (in segment 0!)
    // while producers write 2000 more records across 8+ additional segments and fast reader consumes all!
    auto slow_res = q.subscribe(SubscribeOptions::Anonymous(StartPosition::Earliest()));
    CP_REQUIRE_OK(slow_res);
    auto& slow_tailer = slow_res.value();

    auto held_v0 = slow_tailer.poll();
    CP_REQUIRE_OK(held_v0);
    CP_REQUIRE_EQ(held_v0.value().sequence(), 0ULL);
    CP_REQUIRE_EQ(held_v0.value().segment_id(), 0ULL);

    constexpr size_t kMoreCount = 2000;
    const size_t total_expected = kZeroReaderCount + kMoreCount;

    auto fast_res = q.subscribe(SubscribeOptions::Anonymous(StartPosition::Earliest()));
    CP_REQUIRE_OK(fast_res);
    auto& fast_tailer = fast_res.value();

    std::atomic<bool> producer_done{false};
    std::thread producer([&]() {
        auto app = q.create_appender();
        CP_REQUIRE_OK(app);
        for (size_t i = 0; i < kMoreCount; ++i) {
            auto p = generate_test_payload({1, i, global_seed(), 300});
            CP_REQUIRE_OK(app.value().append(ByteSpan(p)));
        }
        producer_done.store(true, std::memory_order_release);
    });

    // Fast reader drains ALL 2500 records while slow reader is STILL paused on segment 0!
    size_t fast_count = 0;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (fast_count < total_expected) {
        auto v = fast_tailer.poll();
        if (v.error_code() == ErrorCode::NoData) {
            CP_REQUIRE(std::chrono::steady_clock::now() < deadline);
            std::this_thread::yield();
            continue;
        }
        CP_REQUIRE_OK(v);
        CP_REQUIRE_EQ(v.value().sequence(), fast_count);
        v.value().advance();
        ++fast_count;
    }

    producer.join();
    CP_REQUIRE(producer_done.load());
    CP_REQUIRE(count_segment_files(dir.path()) >= 11ULL);
#if CHRONICLEPULSE_ENABLE_METRICS
    CP_REQUIRE(q.metrics().segment_rolls >= 10);
#endif

    // Slow reader STILL holds valid view on segment 0 after 10+ segment rolls!
    auto expected_0 = generate_test_payload({0, 0, global_seed(), 256});
    CP_REQUIRE_EQ(held_v0.value().size(), expected_0.size());
    CP_REQUIRE_EQ(std::memcmp(held_v0.value().payload().data(), expected_0.data(), expected_0.size()), 0);
    held_v0.value().advance();

    // Now slow reader catches up across all segments and verifies every single message 1..2499!
    size_t slow_count = 1;
    while (slow_count < total_expected) {
        auto v = slow_tailer.poll();
        CP_REQUIRE_OK(v);
        CP_REQUIRE_EQ(v.value().sequence(), slow_count);
        size_t expected_len = (slow_count < kZeroReaderCount) ? 256 : 300;
        uint32_t expected_pid = (slow_count < kZeroReaderCount) ? 0 : 1;
        size_t expected_local = (slow_count < kZeroReaderCount) ? slow_count
                                                                : (slow_count - kZeroReaderCount);
        auto exp_payload = generate_test_payload({expected_pid, expected_local, global_seed(), expected_len});
        CP_REQUIRE_EQ(v.value().size(), exp_payload.size());
        CP_REQUIRE_EQ(std::memcmp(v.value().payload().data(), exp_payload.data(), exp_payload.size()), 0);
        v.value().advance();
        ++slow_count;
    }
    CP_REQUIRE_ERR(slow_tailer.poll(), ErrorCode::NoData);
}

CP_TEST_MAIN()
