#include "chroniclepulse/chroniclepulse.hpp"
#include "framework/test_framework.hpp"
#include "framework/verifier.hpp"
#include "storage/crc32c.hpp"

#include <chrono>
#include <fstream>
#include <thread>
#include <vector>

using namespace chroniclepulse;
using namespace chroniclepulse::test;

namespace {

template <typename T>
std::vector<T> read_ledger(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    CP_REQUIRE(ifs.good());
    auto sz = ifs.tellg();
    CP_REQUIRE(sz >= 0);
    CP_REQUIRE_EQ(static_cast<size_t>(sz) % sizeof(T), 0ULL);
    ifs.seekg(0);
    std::vector<T> out(static_cast<size_t>(sz) / sizeof(T));
    if (!out.empty()) {
        ifs.read(reinterpret_cast<char*>(out.data()), sz);
        CP_REQUIRE(ifs.good());
    }
    return out;
}

void run_ipc_scenario(size_t prod_procs,
                      size_t prod_threads_per_proc,
                      size_t cons_procs,
                      size_t cons_threads_per_proc,
                      size_t msgs_per_prod_thread,
                      bool start_readers_first,
                      bool spawn_late_joiner,
                      uint64_t seed) {
    TempDir root("c02_ipc");
    auto qdir = root.path() / "queue";
    auto ldir = root.path() / "ledgers";
    std::filesystem::create_directories(ldir);
    const std::string lprefix = (ldir / "run").string();

    constexpr uint64_t kSegSize = 256ULL * 1024ULL;  // 256 KiB => many IPC segment rolls!
    const size_t total_producers = prod_procs * prod_threads_per_proc;
    const size_t total_msgs = total_producers * msgs_per_prod_thread;

    std::vector<ChildProcess> producers;
    std::vector<ChildProcess> consumers;

    auto launch_consumers = [&](size_t count, uint32_t cid_offset) {
        for (size_t i = 0; i < count; ++i) {
            uint32_t cid_base = cid_offset + static_cast<uint32_t>(i * cons_threads_per_proc);
            std::string mode = (i % 3 == 0) ? "hybrid" : (i % 3 == 1 ? "futex" : "spin");
            consumers.push_back(spawn_exec(
                CP_M4_IPC_WORKER_PATH,
                {"consumer", qdir.string(), std::to_string(cid_base),
                 std::to_string(cons_threads_per_proc), std::to_string(total_msgs),
                 std::to_string(kSegSize), mode, lprefix}));
        }
    };

    auto launch_producers = [&]() {
        for (size_t i = 0; i < prod_procs; ++i) {
            uint32_t pid_base = static_cast<uint32_t>(i * prod_threads_per_proc);
            producers.push_back(spawn_exec(
                CP_M4_IPC_WORKER_PATH,
                {"producer", qdir.string(), std::to_string(pid_base),
                 std::to_string(prod_threads_per_proc), std::to_string(msgs_per_prod_thread),
                 std::to_string(seed), std::to_string(kSegSize), lprefix}));
        }
    };

    if (start_readers_first) {
        launch_consumers(cons_procs, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        launch_producers();
    } else {
        // Simultaneous launch to stress concurrent first-open on brand-new directory!
        launch_producers();
        launch_consumers(cons_procs, 0);
    }

    size_t total_consumers = cons_procs * cons_threads_per_proc;
    if (spawn_late_joiner) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        launch_consumers(1, static_cast<uint32_t>(total_consumers));
        total_consumers += cons_threads_per_proc;
    }

    for (auto& p : producers) {
        CP_REQUIRE_EQ(p.wait_exit(), 0);
    }
    for (auto& c : consumers) {
        CP_REQUIRE_EQ(c.wait_exit(), 0);
    }

    // Verify merged global producer ledger
    std::vector<ProducedLedgerEntry> global;
    global.reserve(total_msgs);
    for (size_t pid = 0; pid < total_producers; ++pid) {
        auto pl = read_ledger<ProducedLedgerEntry>(lprefix + "_p" + std::to_string(pid) + ".bin");
        CP_REQUIRE_EQ(pl.size(), msgs_per_prod_thread);
        global.insert(global.end(), pl.begin(), pl.end());
    }
    auto g_rep = verify_producer_global_order(global, total_producers, msgs_per_prod_thread);
    if (!g_rep.ok) {
        throw TestFailure("IPC global order failed: " + g_rep.first_error);
    }

    // Verify EVERY independent consumer process & thread against exact global order
    for (size_t cid = 0; cid < total_consumers; ++cid) {
        auto cl = read_ledger<ConsumedLedgerEntry>(lprefix + "_c" + std::to_string(cid) + ".bin");
        auto c_rep = verify_consumer_against_global(global, cl, 0);
        if (!c_rep.ok) {
            throw TestFailure("IPC consumer " + std::to_string(cid) + " failed: " +
                              c_rep.first_error);
        }
    }

    // Cold-start reopen after ALL processes exited: verify tail, full replay, and next append!
    QueueConfig cfg;
    cfg.segment_size = kSegSize;
    cfg.max_message_size = 2048;
    cfg.index_spacing = 32;
    cfg.open_mode = OpenMode::OpenExisting;

    auto q_res = Queue::open(qdir, cfg);
    CP_REQUIRE_OK(q_res);
    CP_REQUIRE_EQ(q_res.value().tail_sequence(), total_msgs);

    auto t_res = q_res.value().subscribe(SubscribeOptions::Anonymous(StartPosition::Earliest()));
    CP_REQUIRE_OK(t_res);
    std::vector<ConsumedLedgerEntry> reopen_ledger;
    reopen_ledger.reserve(total_msgs);
    while (true) {
        auto v = t_res.value().poll();
        if (v.error_code() == ErrorCode::NoData) {
            break;
        }
        CP_REQUIRE_OK(v);
        uint32_t crc = detail::crc32c(v.value().payload().data(), v.value().size());
        reopen_ledger.push_back(ConsumedLedgerEntry{
            v.value().sequence(), static_cast<uint32_t>(v.value().size()), crc});
        v.value().advance();
    }
    auto r_rep = verify_consumer_against_global(global, reopen_ledger, 0);
    CP_REQUIRE(r_rep.ok);

    // Append one more message after cold reopen -> must get exact sequence == total_msgs!
    auto app_res = q_res.value().create_appender();
    CP_REQUIRE_OK(app_res);
    auto next_seq = app_res.value().append("post-reopen-message");
    CP_REQUIRE_OK(next_seq);
    CP_REQUIRE_EQ(next_seq.value(), total_msgs);
}

}  // namespace

CP_TEST(C02_IPC_2P2C_ConcurrentFirstOpen) {
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    constexpr size_t kPerProd = 2500;
#else
    constexpr size_t kPerProd = 8000;
#endif
    run_ipc_scenario(2, 1, 2, 1, kPerProd, false, false, global_seed() + 10);
}

CP_TEST(C02_IPC_4P4C_WithLateJoinerAndColdReopen) {
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    constexpr size_t kPerProd = 1500;
#else
    constexpr size_t kPerProd = 5000;
#endif
    run_ipc_scenario(4, 1, 3, 1, kPerProd, false, true, global_seed() + 20);
}

CP_TEST(C02_IPC_MixedMultiProcessMultiThread_ReaderStartsFirst) {
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    constexpr size_t kPerThread = 1500;
#else
    constexpr size_t kPerThread = 4000;
#endif
    run_ipc_scenario(2, 2, 2, 2, kPerThread, true, true, global_seed() + 30);
}

CP_TEST_MAIN()
