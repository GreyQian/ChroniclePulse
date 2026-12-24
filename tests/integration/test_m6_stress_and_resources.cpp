#include "chroniclepulse/chroniclepulse.hpp"
#include "framework/test_framework.hpp"
#include "framework/verifier.hpp"
#include "storage/crc32c.hpp"

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>

using namespace chroniclepulse;
using namespace chroniclepulse::test;

namespace {

size_t count_open_fds() {
    size_t count = 0;
    std::error_code ec;
    for (const auto& _ : std::filesystem::directory_iterator("/proc/self/fd", ec)) {
        (void)_;
        ++count;
    }
    return count;
}

size_t count_vmas() {
    std::ifstream ifs("/proc/self/maps");
    size_t lines = 0;
    std::string line;
    while (std::getline(ifs, line)) {
        ++lines;
    }
    return lines;
}

}  // namespace

CP_TEST(M6_MultiSeedRandomStressWithRollingNamedAndAnonymousReplay) {
    const uint64_t base_seed = global_seed();
    // Run 3 fixed seeds as recommended by docs/acceptance.md
    for (uint64_t s_idx = 0; s_idx < 3; ++s_idx) {
        const uint64_t seed = base_seed + s_idx * 1009ULL;
        TempDir dir("m6_stress");
        QueueConfig cfg;
        cfg.segment_size = 128ULL * 1024ULL;  // Frequent rolling
        cfg.max_message_size = 4096;
        cfg.index_spacing = 16;

        constexpr size_t kProducers = 3;
        constexpr size_t kMsgsPerProd = 2500;
        constexpr size_t kTotal = kProducers * kMsgsPerProd;

        std::vector<std::vector<ProducedLedgerEntry>> prod_ledgers(kProducers);
        std::vector<ConsumedLedgerEntry> live_anon_ledger;
        std::vector<ConsumedLedgerEntry> named_ledger;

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
                    std::mt19937_64 rng(seed ^ (p * 0xBF58476D1CE4E5B9ULL));
                    prod_ledgers[p].reserve(kMsgsPerProd);
                    for (size_t i = 0; i < kMsgsPerProd; ++i) {
                        size_t len = (i % 37 == 0) ? 0
                                   : (i % 97 == 0) ? 4096
                                                   : static_cast<size_t>(1 + (rng() % 512));
                        auto payload = generate_test_payload({static_cast<uint32_t>(p), i, seed, len});
                        uint32_t crc = detail::crc32c(payload.data(), payload.size());
                        auto seq_res = app.value().append(ByteSpan(payload));
                        if (!seq_res) { failed.store(true); return; }
                        prod_ledgers[p].push_back(ProducedLedgerEntry{
                            seq_res.value(), static_cast<uint32_t>(p), i,
                            static_cast<uint32_t>(len), crc});
                    }
                });
            }

            // Live anonymous reader
            threads.emplace_back([&]() {
                auto t = q.subscribe(SubscribeOptions::Anonymous(StartPosition::Earliest()));
                if (!t) { failed.store(true); return; }
                live_anon_ledger.reserve(kTotal);
                auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
                while (live_anon_ledger.size() < kTotal && !failed.load()) {
                    auto v = t.value().poll_wait(std::chrono::milliseconds(20));
                    if (v.error_code() == ErrorCode::NoData) {
                        if (std::chrono::steady_clock::now() > deadline) { failed.store(true); return; }
                        continue;
                    }
                    if (!v) { failed.store(true); return; }
                    uint32_t crc = detail::crc32c(v.value().payload().data(), v.value().size());
                    live_anon_ledger.push_back(ConsumedLedgerEntry{
                        v.value().sequence(), static_cast<uint32_t>(v.value().size()), crc});
                    v.value().advance();
                }
            });

            // Named reader that reads half, checkpoints, disconnects, then reconnects & finishes!
            threads.emplace_back([&]() {
                auto t1 = q.subscribe(SubscribeOptions::Named("stress_named", StartPosition::Earliest()));
                if (!t1) { failed.store(true); return; }
                named_ledger.reserve(kTotal);
                auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
                while (named_ledger.size() < kTotal / 2 && !failed.load()) {
                    auto v = t1.value().poll_wait(std::chrono::milliseconds(20));
                    if (v.error_code() == ErrorCode::NoData) {
                        if (std::chrono::steady_clock::now() > deadline) { failed.store(true); return; }
                        continue;
                    }
                    if (!v) { failed.store(true); return; }
                    uint32_t crc = detail::crc32c(v.value().payload().data(), v.value().size());
                    named_ledger.push_back(ConsumedLedgerEntry{
                        v.value().sequence(), static_cast<uint32_t>(v.value().size()), crc});
                    v.value().advance();
                    if ((named_ledger.size() % 500) == 0) {
                        if (!t1.value().checkpoint().ok()) { failed.store(true); return; }
                    }
                }
                if (!t1.value().checkpoint().ok()) { failed.store(true); return; }
                // Destroy t1 and reopen same named subscription
                t1.value() = Tailer{};

                auto t2 = q.subscribe(SubscribeOptions::Named("stress_named", StartPosition::Earliest(),
                                                              NamedOpenPolicy::ResumeOnly));
                if (!t2) { failed.store(true); return; }
                if (t2.value().next_sequence() != named_ledger.size()) { failed.store(true); return; }
                while (named_ledger.size() < kTotal && !failed.load()) {
                    auto v = t2.value().poll_wait(std::chrono::milliseconds(20));
                    if (v.error_code() == ErrorCode::NoData) {
                        if (std::chrono::steady_clock::now() > deadline) { failed.store(true); return; }
                        continue;
                    }
                    if (!v) { failed.store(true); return; }
                    uint32_t crc = detail::crc32c(v.value().payload().data(), v.value().size());
                    named_ledger.push_back(ConsumedLedgerEntry{
                        v.value().sequence(), static_cast<uint32_t>(v.value().size()), crc});
                    v.value().advance();
                }
                if (!t2.value().checkpoint().ok()) { failed.store(true); return; }
            });

            for (auto& th : threads) th.join();
            CP_REQUIRE(!failed.load());
        }

        std::vector<ProducedLedgerEntry> global;
        global.reserve(kTotal);
        for (const auto& pl : prod_ledgers) {
            global.insert(global.end(), pl.begin(), pl.end());
        }
        auto g_rep = verify_producer_global_order(global, kProducers, kMsgsPerProd);
        CP_REQUIRE(g_rep.ok);
        CP_REQUIRE(verify_consumer_against_global(global, live_anon_ledger, 0).ok);
        CP_REQUIRE(verify_consumer_against_global(global, named_ledger, 0).ok);
    }
}

CP_TEST(M6_ResourceLeakCheck_FdsAndMmapsAcrossRepeatedOpenRollCloseCycles) {
    TempDir root("m6_resource_leak");

    // Warm up allocator / glibc caches with 1 cycle first
    {
        QueueConfig cfg;
        cfg.segment_size = 65536;
        cfg.max_message_size = 1024;
        auto q = Queue::open(root.path() / "warmup", cfg);
        CP_REQUIRE_OK(q);
        auto app = q.value().create_appender();
        CP_REQUIRE_OK(app);
        for (int i = 0; i < 100; ++i) {
            CP_REQUIRE_OK(app.value().append(std::string(800, 'W')));
        }
        auto t = q.value().subscribe(SubscribeOptions::Named("warm"));
        CP_REQUIRE_OK(t);
        while (true) {
            auto v = t.value().poll();
            if (v.error_code() == ErrorCode::NoData) break;
            CP_REQUIRE_OK(v);
            v.value().advance();
        }
        CP_REQUIRE_OK(t.value().checkpoint());
    }

    const size_t fds_before = count_open_fds();
    const size_t vmas_before = count_vmas();

    for (int cycle = 0; cycle < 25; ++cycle) {
        auto qdir = root.path() / ("q_" + std::to_string(cycle));
        QueueConfig cfg;
        cfg.segment_size = 65536;
        cfg.max_message_size = 1024;
        cfg.index_spacing = 8;

        auto q = Queue::open(qdir, cfg);
        CP_REQUIRE_OK(q);
        auto app = q.value().create_appender();
        CP_REQUIRE_OK(app);
        for (int i = 0; i < 200; ++i) {
            CP_REQUIRE_OK(app.value().append(std::string(500, 'R')));
        }
        auto t_anon = q.value().subscribe();
        CP_REQUIRE_OK(t_anon);
        auto t_named = q.value().subscribe(SubscribeOptions::Named("leak_chk"));
        CP_REQUIRE_OK(t_named);
        for (int i = 0; i < 200; ++i) {
            auto v1 = t_anon.value().poll();
            CP_REQUIRE_OK(v1);
            v1.value().advance();
            auto v2 = t_named.value().poll();
            CP_REQUIRE_OK(v2);
            v2.value().advance();
        }
        CP_REQUIRE_OK(t_named.value().checkpoint());
        q.value().close();
    }

    const size_t fds_after = count_open_fds();
    const size_t vmas_after = count_vmas();

    // Must have ZERO leaked file descriptors (exact match!) and no VMA growth leak!
    CP_REQUIRE_EQ(fds_after, fds_before);
    CP_REQUIRE(vmas_after <= vmas_before + 4);  // Allow tiny glibc arena variance; zero segment leaks
}

CP_TEST(F05_CoreOnlyExportInterfaceAndOldViewSurvivalAcrossRoll) {
    TempDir dir("f05_trim_view");
    QueueConfig cfg;
    cfg.segment_size = 65536;
    cfg.max_message_size = 1024;
    cfg.preheater.enabled = false;

    auto q_res = Queue::open(dir.path(), cfg);
    CP_REQUIRE_OK(q_res);
    auto& q = q_res.value();
    auto app = q.create_appender();
    CP_REQUIRE_OK(app);
    CP_REQUIRE_OK(app.value().append("export-record-0"));

    // Hold ReadView on segment 0 while rolling across 4+ segments and closing Queue!
    auto t = q.subscribe(SubscribeOptions::Anonymous(StartPosition::Earliest()));
    CP_REQUIRE_OK(t);
    auto v0 = t.value().poll();
    CP_REQUIRE_OK(v0);

    // Public forwarder-decoupling contract: QueueId + Sequence + ByteSpan via public API only!
    QueueId exported_qid = t.value().queue_id();
    CP_REQUIRE(exported_qid == q.queue_id());
    CP_REQUIRE(!exported_qid.is_zero());

    // Conflicting operations on same cursor MUST fail cleanly with ActiveView!
    CP_REQUIRE_ERR(t.value().poll(), ErrorCode::ActiveView);
    CP_REQUIRE_ERR(t.value().seek(0), ErrorCode::ActiveView);
    std::vector<std::byte> tmp;
    CP_REQUIRE_ERR(t.value().poll_copy(tmp), ErrorCode::ActiveView);

    // Roll 4 segments while v0 is still held!
    for (int i = 1; i <= 300; ++i) {
        CP_REQUIRE_OK(app.value().append(std::string(600, 'X')));
    }
    CP_REQUIRE(count_segment_files(dir.path()) >= 4ULL);
#if CHRONICLEPULSE_ENABLE_METRICS
    CP_REQUIRE(q.metrics().segment_rolls >= 3);
#endif

    // Close Queue handle while v0 is still held!
    q.close();

    // v0 MUST remain 100% readable and valid!
    CP_REQUIRE_EQ(v0.value().sequence(), 0ULL);
    CP_REQUIRE_EQ(v0.value().segment_id(), 0ULL);
    CP_REQUIRE_EQ(v0.value().payload_as_string(), "export-record-0");
    v0.value().advance();
}

CP_TEST_MAIN()
