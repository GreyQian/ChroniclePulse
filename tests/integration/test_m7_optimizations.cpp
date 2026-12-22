#include "chroniclepulse/chroniclepulse.hpp"
#include "framework/test_framework.hpp"
#include "recovery/fault_injection.hpp"

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace chroniclepulse;
using namespace chroniclepulse::test;

CP_TEST(M7_1_PreheaterHitsFallbackMultiWriterAndNoSpace) {
    // 1. Preheater hit path + multi-writer concurrent rolling -> strictly ONE segment chain!
    {
        TempDir dir("m7_preheat_multi");
        QueueConfig cfg;
        cfg.segment_size = 65536;
        cfg.max_message_size = 2048;
        cfg.index_spacing = 8;
        cfg.preheater.enabled = true;
        cfg.preheater.trigger_ratio = 0.25;
        cfg.preheater.prefault_pages = true;
        cfg.preheater.poll_interval_us = 1000;

        constexpr size_t kProducers = 3;
        constexpr size_t kPerProd = 400;
        {
            auto q_res = Queue::open(dir.path(), cfg);
            CP_REQUIRE_OK(q_res);
            auto& q = q_res.value();

            std::atomic<bool> failed{false};
            std::vector<std::thread> threads;
            for (size_t p = 0; p < kProducers; ++p) {
                threads.emplace_back([&, p]() {
                    auto app = q.create_appender();
                    if (!app) { failed.store(true); return; }
                    std::string body(500, static_cast<char>('A' + p));
                    for (size_t i = 0; i < kPerProd; ++i) {
                        auto s = app.value().append(body);
                        if (!s) { failed.store(true); return; }
                        if (i % 50 == 0) {
                            std::this_thread::sleep_for(std::chrono::milliseconds(1));
                        }
                    }
                });
            }
            for (auto& th : threads) th.join();
            CP_REQUIRE(!failed.load());
            CP_REQUIRE(count_segment_files(dir.path()) >= 6ULL);
#if CHRONICLEPULSE_ENABLE_METRICS
            CP_REQUIRE(q.metrics().segment_rolls >= 5);
#if CHRONICLEPULSE_ENABLE_PREHEATER
            CP_REQUIRE(q.metrics().preheat_hits + q.metrics().preheat_misses ==
                       q.metrics().segment_rolls);
            CP_REQUIRE(q.metrics().preheat_hits > 0);
#endif
#endif
            q.close();
        }

        // Verify zero leftover cand_preheat_*.tmp after clean close and 100% intact history on reopen!
        for (const auto& entry : std::filesystem::directory_iterator(dir.path() / "segments")) {
            CP_REQUIRE(entry.path().filename().string().find(".tmp") == std::string::npos);
        }

        cfg.open_mode = OpenMode::OpenExisting;
        cfg.preheater.enabled = false;
        auto q2 = Queue::open(dir.path(), cfg);
        CP_REQUIRE_OK(q2);
        CP_REQUIRE_EQ(q2.value().tail_sequence(), kProducers * kPerProd);
        auto t = q2.value().subscribe();
        CP_REQUIRE_OK(t);
        for (Sequence i = 0; i < kProducers * kPerProd; ++i) {
            auto v = t.value().poll();
            CP_REQUIRE_OK(v);
            CP_REQUIRE_EQ(v.value().sequence(), i);
            CP_REQUIRE_EQ(v.value().size(), 500ULL);
            v.value().advance();
        }
        CP_REQUIRE_ERR(t.value().poll(), ErrorCode::NoData);
    }

#if CHRONICLEPULSE_ENABLE_FAULT_INJECTION
    // 2. Counter-example: preheater hits ENOSPC -> graceful fallback without crash, recovery works!
    {
        TempDir dir("m7_preheat_nospace");
        QueueConfig cfg;
        cfg.segment_size = 65536;
        cfg.max_message_size = 2048;
        cfg.preheater.enabled = true;
        cfg.preheater.trigger_ratio = 0.20;

        auto q_res = Queue::open(dir.path(), cfg);
        CP_REQUIRE_OK(q_res);
        auto& q = q_res.value();
        auto app = q.create_appender();
        CP_REQUIRE_OK(app);

        // Inject ENOSPC for both preheater and foreground roll
        fault::set_fault_handler(fault::FaultPoint::StoragePreallocFailNoSpace, []() -> Status {
            return Status::Error(ErrorCode::NoSpace, "injected preheat ENOSPC", ENOSPC);
        });

        std::string body(968, 'N');
        for (Sequence i = 0; i < 61; ++i) {
            CP_REQUIRE_OK(app.value().append(body));
        }
        // Trigger roll while ENOSPC active -> MUST fail cleanly with NoSpace and preserve 0..60!
        CP_REQUIRE_ERR(app.value().append(body), ErrorCode::NoSpace);
        CP_REQUIRE_EQ(q.tail_sequence(), 61ULL);

        // Restore space -> roll succeeds cleanly!
        fault::clear_all_fault_handlers();
        auto s61 = app.value().append(body);
        CP_REQUIRE_OK(s61);
        CP_REQUIRE_EQ(s61.value(), 61ULL);
    }
#endif
}

CP_TEST(M7_2_InPlaceWriteExceptionUnwindAndRollBoundary) {
    TempDir dir("m7_inplace");
    QueueConfig cfg;
    cfg.segment_size = 65536;
    cfg.max_message_size = 2048;

    auto q_res = Queue::open(dir.path(), cfg);
    CP_REQUIRE_OK(q_res);
    auto& q = q_res.value();
    auto app = q.create_appender();
    CP_REQUIRE_OK(app);

    // Fill seg 0 up to roll boundary (61 * 1000 B)
    for (Sequence i = 0; i < 61; ++i) {
        auto rsv = app.value().reserve(968);
        CP_REQUIRE_OK(rsv);
        std::memset(rsv.value().buffer().data(), static_cast<int>('0' + (i % 10)), 968);
        auto seq = rsv.value().commit();
        CP_REQUIRE_OK(seq);
        CP_REQUIRE_EQ(seq.value(), i);
    }
    CP_REQUIRE_EQ(count_segment_files(dir.path()), 1ULL);
#if CHRONICLEPULSE_ENABLE_METRICS
    CP_REQUIRE_EQ(q.metrics().segment_rolls, 0ULL);
#endif

    // Simulate C++ exception thrown while holding WriteReservation (on rolled segment 1!):
    // RAII destructor MUST abort slot & release write lock without committing partial record!
    try {
        auto rsv = app.value().reserve(968);  // Triggers roll to seg 1!
        CP_REQUIRE_OK(rsv);
        CP_REQUIRE_EQ(rsv.value().sequence(), 61ULL);
        std::memset(rsv.value().buffer().data(), 'E', 100);
        throw std::runtime_error("simulated user encoder exception");
    } catch (const std::runtime_error&) {
    }
    CP_REQUIRE_EQ(count_segment_files(dir.path()), 2ULL);
#if CHRONICLEPULSE_ENABLE_METRICS
    CP_REQUIRE_EQ(q.metrics().segment_rolls, 1ULL);
#endif
    CP_REQUIRE_EQ(q.tail_sequence(), 61ULL);

    // Next reservation reuses exact sequence 61 on seg 1!
    auto rsv2 = app.value().reserve(128);
    CP_REQUIRE_OK(rsv2);
    CP_REQUIRE_EQ(rsv2.value().sequence(), 61ULL);
    std::memset(rsv2.value().buffer().data(), 'K', 128);
    CP_REQUIRE_OK(rsv2.value().commit());

    auto t = q.subscribe(SubscribeOptions::Anonymous(StartPosition::AtSequence(61)));
    CP_REQUIRE_OK(t);
    auto v = t.value().poll();
    CP_REQUIRE_OK(v);
    CP_REQUIRE_EQ(v.value().sequence(), 61ULL);
    CP_REQUIRE_EQ(v.value().segment_id(), 1ULL);
    CP_REQUIRE_EQ(v.value().size(), 128ULL);
    CP_REQUIRE_EQ(static_cast<char>(v.value().payload()[0]), 'K');
    v.value().advance();
}

#if CHRONICLEPULSE_ENABLE_BATCH
CP_TEST(M7_3_BatchCounterExamples_Size1_MidOversize_CrossSegment_And_NoSpace) {
    TempDir dir("m7_batch");
    QueueConfig cfg;
    cfg.segment_size = 65536;
    cfg.max_message_size = 1024;

    auto q_res = Queue::open(dir.path(), cfg);
    CP_REQUIRE_OK(q_res);
    auto& q = q_res.value();
    auto app = q.create_appender();
    CP_REQUIRE_OK(app);

    // 1. Batch of size 0 and size 1
    {
        auto b0 = app.value().append_batch({});
        CP_REQUIRE_OK(b0.status);
        CP_REQUIRE_EQ(b0.committed_count, 0ULL);

        std::string s = "one";
        ByteSpan sp(reinterpret_cast<const std::byte*>(s.data()), s.size());
        auto b1 = app.value().append_batch(std::span<const ByteSpan>(&sp, 1));
        CP_REQUIRE_OK(b1.status);
        CP_REQUIRE_EQ(b1.first_sequence, 0ULL);
        CP_REQUIRE_EQ(b1.committed_count, 1ULL);
    }

    // 2. Mid-batch oversized item: prefix [0..2] MUST commit and be readable, failed_index == 3!
    {
        std::string ok1(100, 'a'), ok2(100, 'b'), ok3(100, 'c'), bad(1025, 'X'), after(100, 'z');
        std::vector<ByteSpan> items = {
            ByteSpan(reinterpret_cast<const std::byte*>(ok1.data()), ok1.size()),
            ByteSpan(reinterpret_cast<const std::byte*>(ok2.data()), ok2.size()),
            ByteSpan(reinterpret_cast<const std::byte*>(ok3.data()), ok3.size()),
            ByteSpan(reinterpret_cast<const std::byte*>(bad.data()), bad.size()),
            ByteSpan(reinterpret_cast<const std::byte*>(after.data()), after.size()),
        };
        auto br = app.value().append_batch(items);
        CP_REQUIRE_ERR(br.status, ErrorCode::MessageTooLarge);
        CP_REQUIRE_EQ(br.first_sequence, 1ULL);
        CP_REQUIRE_EQ(br.committed_count, 3ULL);
        CP_REQUIRE_EQ(br.failed_index, 3ULL);
        CP_REQUIRE_EQ(q.tail_sequence(), 4ULL);
    }

    // 3. Batch crossing a segment boundary cleanly (80 items * 1000 B = 80 KiB > 64 KiB!)
    {
        std::vector<std::string> bufs(80, std::string(968, 'M'));
        std::vector<ByteSpan> spans;
        for (const auto& s : bufs) {
            spans.emplace_back(reinterpret_cast<const std::byte*>(s.data()), s.size());
        }
        auto br = app.value().append_batch(spans);
        CP_REQUIRE_OK(br.status);
        CP_REQUIRE_EQ(br.first_sequence, 4ULL);
        CP_REQUIRE_EQ(br.committed_count, 80ULL);
        CP_REQUIRE_EQ(count_segment_files(dir.path()), 2ULL);
#if CHRONICLEPULSE_ENABLE_METRICS
        CP_REQUIRE_EQ(q.metrics().segment_rolls, 1ULL);
#endif
        CP_REQUIRE_EQ(q.tail_sequence(), 84ULL);
    }

#if CHRONICLEPULSE_ENABLE_FAULT_INJECTION
    // 4. Mid-batch ENOSPC on segment roll -> prefix before roll commits cleanly, failed_index reported!
    {
        fault::set_fault_handler(fault::FaultPoint::StoragePreallocFailNoSpace, []() -> Status {
            return Status::Error(ErrorCode::NoSpace, "batch roll ENOSPC", ENOSPC);
        });
        std::vector<std::string> bufs(80, std::string(968, 'Q'));
        std::vector<ByteSpan> spans;
        for (const auto& s : bufs) {
            spans.emplace_back(reinterpret_cast<const std::byte*>(s.data()), s.size());
        }
        auto br = app.value().append_batch(spans);
        CP_REQUIRE_ERR(br.status, ErrorCode::NoSpace);
        CP_REQUIRE(br.committed_count > 0);
        CP_REQUIRE_EQ(br.failed_index, br.committed_count);
        const Sequence expected_tail = 84ULL + br.committed_count;
        CP_REQUIRE_EQ(q.tail_sequence(), expected_tail);
        fault::clear_all_fault_handlers();

        // Retry remaining suffix after space restored -> succeeds contiguously!
        auto br2 = app.value().append_batch(
            std::span<const ByteSpan>(spans.data() + br.failed_index, spans.size() - br.failed_index));
        CP_REQUIRE_OK(br2.status);
        CP_REQUIRE_EQ(br2.first_sequence, expected_tail);
        CP_REQUIRE_EQ(br2.committed_count, spans.size() - br.failed_index);
        CP_REQUIRE_EQ(q.tail_sequence(), 164ULL);
    }
#endif

    // Verify all committed records are strictly contiguous and readable
    auto t = q.subscribe();
    CP_REQUIRE_OK(t);
    for (Sequence i = 0; i < q.tail_sequence(); ++i) {
        auto v = t.value().poll();
        CP_REQUIRE_OK(v);
        CP_REQUIRE_EQ(v.value().sequence(), i);
        v.value().advance();
    }
    CP_REQUIRE_ERR(t.value().poll(), ErrorCode::NoData);
}
#endif

CP_TEST(M7_4_WaitStrategyLongIdleBurstNoLostWakeup) {
    for (WaitStrategyType wt : {WaitStrategyType::BusySpin, WaitStrategyType::Yield,
                                WaitStrategyType::Hybrid, WaitStrategyType::Futex}) {
        TempDir dir("m7_wait");
        QueueConfig cfg;
        cfg.segment_size = 65536;
        cfg.max_message_size = 1024;

        auto q_res = Queue::open(dir.path(), cfg);
        CP_REQUIRE_OK(q_res);
        auto& q = q_res.value();

        constexpr size_t kBursts = 5;
        constexpr size_t kPerBurst = 20;
        constexpr size_t kTotal = kBursts * kPerBurst;

        auto opt = SubscribeOptions::Anonymous(StartPosition::Earliest());
        opt.wait_strategy.type = wt;
        opt.wait_strategy.futex_timeout_us = 2000;
        auto tail_res = q.subscribe(opt);
        CP_REQUIRE_OK(tail_res);

        std::atomic<bool> ok{true};
        std::thread reader([&]() {
            auto& tailer = tail_res.value();
            for (Sequence i = 0; i < kTotal; ++i) {
                auto v = tailer.poll_wait(std::chrono::seconds(5));
                if (!v.ok() || v.value().sequence() != i) {
                    ok.store(false);
                    return;
                }
                v.value().advance();
            }
        });

        auto app = q.create_appender();
        CP_REQUIRE_OK(app);
        for (size_t b = 0; b < kBursts; ++b) {
            // Long idle gap before each sudden burst!
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            for (size_t j = 0; j < kPerBurst; ++j) {
                CP_REQUIRE_OK(app.value().append("burst-msg"));
            }
        }

        reader.join();
        CP_REQUIRE(ok.load());
    }
}

CP_TEST_MAIN()
