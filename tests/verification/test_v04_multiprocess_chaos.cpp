#include "chroniclepulse/chroniclepulse.hpp"
#include "framework/deep_test_framework.hpp"
#include "storage/crc32c.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <random>
#include <sys/mman.h>
#include <thread>
#include <unordered_map>
#include <unistd.h>
#include <vector>

using namespace chroniclepulse;
using namespace chroniclepulse::test;
using namespace chroniclepulse::test::deep;

namespace {

struct SharedChaosSlot {
    std::atomic<uint32_t> state;
    uint32_t producer_tag;
    uint64_t local_seq;
    uint32_t length;
    uint32_t payload_crc;
};

struct SharedChaosLedger {
    static constexpr size_t kMaxSlots = 200'000;
    std::atomic<uint64_t> confirmed_count{0};
    std::atomic<uint64_t> sacrificial_progress{0};
    std::atomic<uint64_t> named_ckpt_progress{0};
    std::atomic<uint32_t> exclusive_ready{0};
    SharedChaosSlot slots[kMaxSlots];
};

struct ChaosPayloadHeader {
    uint64_t magic;
    uint32_t producer_tag;
    uint32_t body_len;
    uint64_t local_seq;
    uint32_t body_crc32c;
    uint32_t header_crc32c;
};
static_assert(sizeof(ChaosPayloadHeader) == 32);

struct ScopedSharedLedger {
    void* ptr = MAP_FAILED;
    SharedChaosLedger* ledger = nullptr;

    explicit ScopedSharedLedger(const std::filesystem::path& path) {
        int lfd = ::open(path.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0644);
        CP_VERIFY(lfd >= 0);
        CP_VERIFY_EQ(::ftruncate(lfd, static_cast<off_t>(sizeof(SharedChaosLedger))), 0);
        ptr = ::mmap(nullptr, sizeof(SharedChaosLedger), PROT_READ | PROT_WRITE, MAP_SHARED, lfd, 0);
        ::close(lfd);
        CP_VERIFY(ptr != MAP_FAILED);
        std::memset(ptr, 0, sizeof(SharedChaosLedger));
        ledger = new (ptr) SharedChaosLedger();
    }

    ~ScopedSharedLedger() {
        if (ptr != MAP_FAILED && ptr != nullptr) {
            ::munmap(ptr, sizeof(SharedChaosLedger));
        }
    }

    ScopedSharedLedger(const ScopedSharedLedger&) = delete;
    ScopedSharedLedger& operator=(const ScopedSharedLedger&) = delete;
};

bool verify_chaos_payload_bytes(ByteSpan payload, ChaosPayloadHeader& out_hdr) noexcept {
    if (payload.size() < sizeof(ChaosPayloadHeader)) {
        return false;
    }
    std::memcpy(&out_hdr, payload.data(), sizeof(out_hdr));
    if (out_hdr.magic != 0xC4A05F11CEA7BEEFULL ||
        out_hdr.body_len + sizeof(ChaosPayloadHeader) != payload.size()) {
        return false;
    }
    const uint32_t hcrc =
        detail::crc32c_software(&out_hdr, offsetof(ChaosPayloadHeader, header_crc32c));
    if (hcrc != out_hdr.header_crc32c) {
        return false;
    }
    const uint32_t bcrc =
        detail::crc32c_software(payload.data() + sizeof(ChaosPayloadHeader), out_hdr.body_len);
    return bcrc == out_hdr.body_crc32c;
}

void verify_final_queue_and_ledger(const std::filesystem::path& qdir,
                                   const QueueConfig& cfg,
                                   SharedChaosLedger* ledger,
                                   Sequence final_tail,
                                   const std::vector<uint32_t>* expected_crcs = nullptr) {
    {
        QueueConfig ro = cfg;
        ro.open_mode = OpenMode::ReadOnly;
        auto q_ro = Queue::open(qdir, ro);
        CP_VERIFY_OK(q_ro);
        CP_VERIFY_EQ(q_ro.value().tail_sequence(), final_tail);

        auto t = q_ro.value().subscribe();
        CP_VERIFY_OK(t);

        std::unordered_map<uint32_t, int64_t> last_local_by_producer;
        uint64_t matched_confirmed = 0;

        for (Sequence s = 0; s < final_tail; ++s) {
            auto v = t.value().poll();
            CP_VERIFY_OK(v);
            CP_VERIFY_EQ(v.value().sequence(), s);
            const uint32_t crc =
                detail::crc32c_software(v.value().payload().data(), v.value().size());
            if (expected_crcs != nullptr) {
                CP_VERIFY_EQ(crc, (*expected_crcs)[s]);
            }

            ChaosPayloadHeader hdr{};
            CP_VERIFY(verify_chaos_payload_bytes(v.value().payload(), hdr));
            auto it = last_local_by_producer.find(hdr.producer_tag);
            if (it != last_local_by_producer.end()) {
                // Strictly increasing local_seq per producer (ZERO duplicate or reordered commits!)
                CP_VERIFY(static_cast<int64_t>(hdr.local_seq) > it->second);
            }
            last_local_by_producer[hdr.producer_tag] = static_cast<int64_t>(hdr.local_seq);

            if (s < SharedChaosLedger::kMaxSlots &&
                ledger->slots[s].state.load(std::memory_order_acquire) == 1U) {
                CP_VERIFY_EQ(ledger->slots[s].producer_tag, hdr.producer_tag);
                CP_VERIFY_EQ(ledger->slots[s].local_seq, hdr.local_seq);
                CP_VERIFY_EQ(ledger->slots[s].length, v.value().size());
                CP_VERIFY_EQ(ledger->slots[s].payload_crc, crc);
                ++matched_confirmed;
            }
            v.value().advance();
        }
        CP_VERIFY_ERR(t.value().poll(), ErrorCode::NoData);

        // EVERY single confirmed return across ALL processes MUST be present in [0 .. final_tail)!
        CP_VERIFY_EQ(matched_confirmed, ledger->confirmed_count.load(std::memory_order_acquire));
    }

    // Trigger cold-start RW open first so any orphan candidate files from SIGKILLed writers are
    // deterministically cleaned up, then verify strict raw-disk software oracle audit!
    {
        QueueConfig rw = cfg;
        rw.open_mode = OpenMode::OpenExisting;
        auto q_rw = Queue::open(qdir, rw);
        CP_VERIFY_OK(q_rw);
        CP_VERIFY_EQ(q_rw.value().tail_sequence(), final_tail);
    }

    auto audit = audit_queue_directory_on_disk(qdir, /*require_clean_tmp_files=*/true, false);
    if (!audit.ok) {
        throw TestFailure("Post-chaos disk oracle audit failed: " + audit.error_detail);
    }
    CP_VERIFY_EQ(audit.total_records, final_tail);
}

}  // namespace

// 1. Multi-Process Mixed Flat-Combining + IPC + Repeated Random SIGKILL Chaos Storm
CP_TEST(V04_MultiProcessFlatCombiningIpcAndRandomSigkillChaosStorm) {
    TempDir root("v04_chaos_storm");
    const auto qdir = root.path() / "queue";
    const auto ledger_path = root.path() / "chaos_ledger.shm";
    ScopedSharedLedger scoped_ledger(ledger_path);
    SharedChaosLedger* ledger = scoped_ledger.ledger;

    QueueConfig cfg;
    cfg.segment_size = 65536;
    cfg.max_message_size = 2048;
    cfg.index_spacing = 8;
    cfg.preheater.enabled = true;
    cfg.preheater.trigger_ratio = 0.25;

    // Open live supervisor queue & live continuous anonymous reader throughout the entire SIGKILL storm!
    auto q_sup_res = Queue::open(qdir, cfg);
    CP_VERIFY_OK(q_sup_res);
    Queue q_sup = std::move(q_sup_res.value());

    auto live_reader_res = q_sup.subscribe(SubscribeOptions::Anonymous(StartPosition::Earliest()));
    CP_VERIFY_OK(live_reader_res);
    Tailer live_reader = std::move(live_reader_res.value());

    std::atomic<bool> storm_done{false};
    std::atomic<bool> live_reader_failed{false};
    std::vector<uint32_t> live_reader_crcs;

    std::thread live_reader_thread([&]() {
        Sequence expected = 0;
        while (true) {
            auto v = live_reader.poll_wait(std::chrono::milliseconds(5));
            if (v.error_code() == ErrorCode::NoData) {
                if (storm_done.load(std::memory_order_acquire) &&
                    expected == q_sup.tail_sequence()) {
                    break;
                }
                continue;
            }
            ChaosPayloadHeader hdr{};
            if (!v || v.value().sequence() != expected ||
                !verify_chaos_payload_bytes(v.value().payload(), hdr)) {
                live_reader_failed.store(true);
                return;
            }
            live_reader_crcs.push_back(
                detail::crc32c_software(v.value().payload().data(), v.value().size()));
            v.value().advance();
            ++expected;
        }
    });

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    constexpr size_t kSurvivingMsgsPerThread = 250;
    constexpr size_t kChaosWaves = 4;
#else
    constexpr size_t kSurvivingMsgsPerThread = 900;
    constexpr size_t kChaosWaves = 8;
#endif

    // Spawn 2 independent multi-threaded surviving producer processes (2 x 3 = 6 surviving threads!)
    auto surv1 = spawn_exec(
        CP_V04_CHAOS_WORKER_PATH,
        {"surviving_mt_writer", qdir.string(), ledger_path.string(), "100",
         std::to_string(kSurvivingMsgsPerThread), std::to_string(global_seed() + 1)});
    auto surv2 = spawn_exec(
        CP_V04_CHAOS_WORKER_PATH,
        {"surviving_mt_writer", qdir.string(), ledger_path.string(), "200",
         std::to_string(kSurvivingMsgsPerThread), std::to_string(global_seed() + 2)});

    // Simultaneously unleash kChaosWaves waves of sacrificial writer & named-reader processes,
    // hitting them with real SIGKILL at randomized microsecond intervals!
    std::mt19937_64 rng(global_seed() + 999);
    for (size_t wave = 0; wave < kChaosWaves; ++wave) {
        const uint64_t prev_prog = ledger->sacrificial_progress.load(std::memory_order_relaxed);
        auto victim_writer = spawn_exec(
            CP_V04_CHAOS_WORKER_PATH,
            {"sacrificial_writer", qdir.string(), ledger_path.string(),
             std::to_string(1000 + wave), "0", std::to_string(global_seed() + 50 + wave)});
        auto victim_named = spawn_exec(
            CP_V04_CHAOS_WORKER_PATH,
            {"sacrificial_named_reader", qdir.string(), ledger_path.string(), "0", "0"});

        auto wait_start = std::chrono::steady_clock::now();
        while (ledger->sacrificial_progress.load(std::memory_order_relaxed) == prev_prog &&
               std::chrono::steady_clock::now() - wait_start < std::chrono::milliseconds(80)) {
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        std::this_thread::sleep_for(std::chrono::microseconds(300 + (rng() % 2500)));

        victim_writer.kill_sigkill();
        victim_named.kill_sigkill();
        (void)victim_writer.wait_exit();
        (void)victim_named.wait_exit();
    }

    CP_VERIFY_EQ(surv1.wait_exit(), 0);
    CP_VERIFY_EQ(surv2.wait_exit(), 0);

    // Append one final sentinel record from supervisor to ensure any trailing EOWNERDEAD from the
    // last sacrificial wave is cleanly recovered before reading final tail_sequence!
    {
        auto final_app = q_sup.create_appender();
        CP_VERIFY_OK(final_app);
        std::vector<std::byte> fin(sizeof(ChaosPayloadHeader), std::byte{0});
        ChaosPayloadHeader hdr{};
        hdr.magic = 0xC4A05F11CEA7BEEFULL;
        hdr.producer_tag = 9999;
        hdr.body_len = 0;
        hdr.local_seq = 0;
        hdr.body_crc32c = detail::crc32c_software(nullptr, 0);
        hdr.header_crc32c =
            detail::crc32c_software(&hdr, offsetof(ChaosPayloadHeader, header_crc32c));
        std::memcpy(fin.data(), &hdr, sizeof(hdr));
        auto s_fin = final_app.value().append(ByteSpan(fin));
        CP_VERIFY_OK(s_fin);
        auto& slot = ledger->slots[s_fin.value()];
        slot.producer_tag = 9999;
        slot.local_seq = 0;
        slot.length = sizeof(ChaosPayloadHeader);
        slot.payload_crc = detail::crc32c_software(fin.data(), fin.size());
        slot.state.store(1U, std::memory_order_release);
        ledger->confirmed_count.fetch_add(1, std::memory_order_relaxed);
    }

    storm_done.store(true, std::memory_order_release);
    live_reader_thread.join();
    CP_VERIFY(!live_reader_failed.load());

    const Sequence final_tail = q_sup.tail_sequence();
    CP_VERIFY_EQ(live_reader_crcs.size(), final_tail);
    CP_VERIFY(final_tail >= 6 * kSurvivingMsgsPerThread + 1);

    // Resume the repeatedly-SIGKILLed named subscription "chaos_sub"
    {
        const uint64_t min_ckpt = ledger->named_ckpt_progress.load(std::memory_order_acquire);
        auto resumed = q_sup.subscribe(SubscribeOptions::Named("chaos_sub"));
        CP_VERIFY_OK(resumed);
        const Sequence start_at = resumed.value().next_sequence();
        CP_VERIFY(start_at >= min_ckpt);
        CP_VERIFY(start_at <= final_tail);
        for (Sequence s = start_at; s < final_tail; ++s) {
            auto v = resumed.value().poll();
            CP_VERIFY_OK(v);
            CP_VERIFY_EQ(v.value().sequence(), s);
            const uint32_t crc =
                detail::crc32c_software(v.value().payload().data(), v.value().size());
            CP_VERIFY_EQ(crc, live_reader_crcs[s]);
            v.value().advance();
        }
        CP_VERIFY_ERR(resumed.value().poll(), ErrorCode::NoData);
        CP_VERIFY(resumed.value().checkpoint().ok());
    }

    live_reader = Tailer{};
    q_sup.close();

    verify_final_queue_and_ledger(qdir, cfg, ledger, final_tail, &live_reader_crcs);
}

// 2. P04 Cross-Process SHM IPC-FC (<= 256 B) 8-Wave SIGKILL Chaos Storm + FsyncEveryRecord Group Commit
CP_TEST(V04_CrossProcessShmIpcFcAndGroupCommitSigkillChaos) {
    // Part A: SyncMode::None — 3 single-appender surviving processes + 8 waves x 2 sacrificial
    // single-appender processes (> 10 total process lifetimes -> proves F_OFD_SETLK slot reclamation,
    // Level-2 IpcFcSlot combining, and 3-case EOWNERDEAD Claimed recovery with zero duplicates!).
    {
        TempDir root("v04_ipc_fc_chaos");
        const auto qdir = root.path() / "queue";
        const auto ledger_path = root.path() / "ipc_fc_ledger.shm";
        ScopedSharedLedger scoped_ledger(ledger_path);
        SharedChaosLedger* ledger = scoped_ledger.ledger;

        QueueConfig cfg;
        cfg.segment_size = 65536;
        cfg.max_message_size = 2048;
        cfg.index_spacing = 8;
        cfg.preheater.enabled = true;
        cfg.preheater.trigger_ratio = 0.25;

        auto q_sup_res = Queue::open(qdir, cfg);
        CP_VERIFY_OK(q_sup_res);
        Queue q_sup = std::move(q_sup_res.value());

        auto live_reader_res = q_sup.subscribe(SubscribeOptions::Anonymous(StartPosition::Earliest()));
        CP_VERIFY_OK(live_reader_res);
        Tailer live_reader = std::move(live_reader_res.value());

        std::atomic<bool> storm_done{false};
        std::atomic<bool> live_reader_failed{false};
        std::vector<uint32_t> live_reader_crcs;

        std::thread live_reader_thread([&]() {
            Sequence expected = 0;
            while (true) {
                auto v = live_reader.poll_wait(std::chrono::milliseconds(5));
                if (v.error_code() == ErrorCode::NoData) {
                    if (storm_done.load(std::memory_order_acquire) &&
                        expected == q_sup.tail_sequence()) {
                        break;
                    }
                    continue;
                }
                ChaosPayloadHeader hdr{};
                if (!v || v.value().sequence() != expected ||
                    v.value().size() > 256 ||
                    !verify_chaos_payload_bytes(v.value().payload(), hdr)) {
                    live_reader_failed.store(true);
                    return;
                }
                live_reader_crcs.push_back(
                    detail::crc32c_software(v.value().payload().data(), v.value().size()));
                v.value().advance();
                ++expected;
            }
        });

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
        constexpr size_t kSurvivingMsgs = 250;
        constexpr size_t kWaves = 4;
#else
        constexpr size_t kSurvivingMsgs = 800;
        constexpr size_t kWaves = 8;
#endif

        auto s1 = spawn_exec(
            CP_V04_CHAOS_WORKER_PATH,
            {"ipc_fc_surviving_writer", qdir.string(), ledger_path.string(), "301",
             std::to_string(kSurvivingMsgs), std::to_string(global_seed() + 301), "none"});
        auto s2 = spawn_exec(
            CP_V04_CHAOS_WORKER_PATH,
            {"ipc_fc_surviving_writer", qdir.string(), ledger_path.string(), "302",
             std::to_string(kSurvivingMsgs), std::to_string(global_seed() + 302), "none"});
        auto s3 = spawn_exec(
            CP_V04_CHAOS_WORKER_PATH,
            {"ipc_fc_surviving_writer", qdir.string(), ledger_path.string(), "303",
             std::to_string(kSurvivingMsgs), std::to_string(global_seed() + 303), "none"});

        std::mt19937_64 rng(global_seed() + 4040);
        for (size_t wave = 0; wave < kWaves; ++wave) {
            const uint64_t prev_prog = ledger->sacrificial_progress.load(std::memory_order_relaxed);
            auto v1 = spawn_exec(
                CP_V04_CHAOS_WORKER_PATH,
                {"ipc_fc_sacrificial_writer", qdir.string(), ledger_path.string(),
                 std::to_string(2000 + wave * 2), "0", std::to_string(global_seed() + 700 + wave * 2), "none"});
            auto v2 = spawn_exec(
                CP_V04_CHAOS_WORKER_PATH,
                {"ipc_fc_sacrificial_writer", qdir.string(), ledger_path.string(),
                 std::to_string(2001 + wave * 2), "0", std::to_string(global_seed() + 701 + wave * 2), "none"});

            auto wait_start = std::chrono::steady_clock::now();
            while (ledger->sacrificial_progress.load(std::memory_order_relaxed) == prev_prog &&
                   std::chrono::steady_clock::now() - wait_start < std::chrono::milliseconds(80)) {
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
            std::this_thread::sleep_for(std::chrono::microseconds(250 + (rng() % 2000)));

            v1.kill_sigkill();
            std::this_thread::sleep_for(std::chrono::microseconds(100 + (rng() % 500)));
            v2.kill_sigkill();
            (void)v1.wait_exit();
            (void)v2.wait_exit();
        }

        CP_VERIFY_EQ(s1.wait_exit(), 0);
        CP_VERIFY_EQ(s2.wait_exit(), 0);
        CP_VERIFY_EQ(s3.wait_exit(), 0);

        // Final sentinel append ensures any trailing EOWNERDEAD from last wave is repaired
        {
            auto fin_app = q_sup.create_appender();
            CP_VERIFY_OK(fin_app);
            std::vector<std::byte> fin(sizeof(ChaosPayloadHeader), std::byte{0});
            ChaosPayloadHeader hdr{};
            hdr.magic = 0xC4A05F11CEA7BEEFULL;
            hdr.producer_tag = 9998;
            hdr.body_len = 0;
            hdr.local_seq = 0;
            hdr.body_crc32c = detail::crc32c_software(nullptr, 0);
            hdr.header_crc32c =
                detail::crc32c_software(&hdr, offsetof(ChaosPayloadHeader, header_crc32c));
            std::memcpy(fin.data(), &hdr, sizeof(hdr));
            auto s_fin = fin_app.value().append(ByteSpan(fin));
            CP_VERIFY_OK(s_fin);
            auto& slot = ledger->slots[s_fin.value()];
            slot.producer_tag = 9998;
            slot.local_seq = 0;
            slot.length = sizeof(ChaosPayloadHeader);
            slot.payload_crc = detail::crc32c_software(fin.data(), fin.size());
            slot.state.store(1U, std::memory_order_release);
            ledger->confirmed_count.fetch_add(1, std::memory_order_relaxed);
        }

        storm_done.store(true, std::memory_order_release);
        live_reader_thread.join();
        CP_VERIFY(!live_reader_failed.load());

        const Sequence final_tail = q_sup.tail_sequence();
        CP_VERIFY_EQ(live_reader_crcs.size(), final_tail);
        CP_VERIFY(final_tail >= 3 * kSurvivingMsgs + 1);

        live_reader = Tailer{};
        q_sup.close();

        verify_final_queue_and_ledger(qdir, cfg, ledger, final_tail, &live_reader_crcs);
    }

    // Part B: SyncMode::FsyncEveryRecord Cross-Process Group Commit + SIGKILL pass
    {
        TempDir root("v04_ipc_fc_fsync_gc");
        const auto qdir = root.path() / "queue";
        const auto ledger_path = root.path() / "ipc_fc_fsync_ledger.shm";
        ScopedSharedLedger scoped_ledger(ledger_path);
        SharedChaosLedger* ledger = scoped_ledger.ledger;

        QueueConfig cfg;
        cfg.segment_size = 65536;
        cfg.max_message_size = 2048;
        cfg.index_spacing = 8;
        cfg.sync_mode = SyncMode::FsyncEveryRecord;
        cfg.preheater.enabled = false;

        auto q_sup_res = Queue::open(qdir, cfg);
        CP_VERIFY_OK(q_sup_res);
        Queue q_sup = std::move(q_sup_res.value());

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
        constexpr size_t kFsyncMsgs = 25;
#else
        constexpr size_t kFsyncMsgs = 50;
#endif

        auto s1 = spawn_exec(
            CP_V04_CHAOS_WORKER_PATH,
            {"ipc_fc_surviving_writer", qdir.string(), ledger_path.string(), "401",
             std::to_string(kFsyncMsgs), std::to_string(global_seed() + 401), "fsync"});
        auto s2 = spawn_exec(
            CP_V04_CHAOS_WORKER_PATH,
            {"ipc_fc_surviving_writer", qdir.string(), ledger_path.string(), "402",
             std::to_string(kFsyncMsgs), std::to_string(global_seed() + 402), "fsync"});

        for (size_t wave = 0; wave < 2; ++wave) {
            const uint64_t prev_prog = ledger->sacrificial_progress.load(std::memory_order_relaxed);
            auto victim = spawn_exec(
                CP_V04_CHAOS_WORKER_PATH,
                {"ipc_fc_sacrificial_writer", qdir.string(), ledger_path.string(),
                 std::to_string(3000 + wave), "0", std::to_string(global_seed() + 800 + wave), "fsync"});
            auto wait_start = std::chrono::steady_clock::now();
            while (ledger->sacrificial_progress.load(std::memory_order_relaxed) == prev_prog &&
                   std::chrono::steady_clock::now() - wait_start < std::chrono::milliseconds(150)) {
                std::this_thread::sleep_for(std::chrono::microseconds(500));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            victim.kill_sigkill();
            (void)victim.wait_exit();
        }

        CP_VERIFY_EQ(s1.wait_exit(), 0);
        CP_VERIFY_EQ(s2.wait_exit(), 0);

        {
            auto fin_app = q_sup.create_appender();
            CP_VERIFY_OK(fin_app);
            std::vector<std::byte> fin(sizeof(ChaosPayloadHeader), std::byte{0});
            ChaosPayloadHeader hdr{};
            hdr.magic = 0xC4A05F11CEA7BEEFULL;
            hdr.producer_tag = 9997;
            hdr.body_len = 0;
            hdr.local_seq = 0;
            hdr.body_crc32c = detail::crc32c_software(nullptr, 0);
            hdr.header_crc32c =
                detail::crc32c_software(&hdr, offsetof(ChaosPayloadHeader, header_crc32c));
            std::memcpy(fin.data(), &hdr, sizeof(hdr));
            auto s_fin = fin_app.value().append(ByteSpan(fin));
            CP_VERIFY_OK(s_fin);
            auto& slot = ledger->slots[s_fin.value()];
            slot.producer_tag = 9997;
            slot.local_seq = 0;
            slot.length = sizeof(ChaosPayloadHeader);
            slot.payload_crc = detail::crc32c_software(fin.data(), fin.size());
            slot.state.store(1U, std::memory_order_release);
            ledger->confirmed_count.fetch_add(1, std::memory_order_relaxed);
        }

        const Sequence final_tail = q_sup.tail_sequence();
        CP_VERIFY(final_tail >= 2 * kFsyncMsgs + 1);
        q_sup.close();

        verify_final_queue_and_ledger(qdir, cfg, ledger, final_tail, nullptr);
    }
}

// 3. P04 Cross-Process ExclusiveAppender Mutual Exclusion & SIGKILL Crash Recovery + Futex Wakeup
CP_TEST(V04_CrossProcessExclusiveAppenderExclusionAndSigkillRecovery) {
    TempDir root("v04_exclusive_sigkill");
    const auto qdir = root.path() / "queue";
    const auto ledger_path = root.path() / "exclusive_ledger.shm";
    ScopedSharedLedger scoped_ledger(ledger_path);
    SharedChaosLedger* ledger = scoped_ledger.ledger;

    QueueConfig cfg;
    cfg.segment_size = 65536;  // 64 KiB -> 600 x ~160 B records guarantees >= 1 segment roll!
    cfg.max_message_size = 2048;
    cfg.index_spacing = 8;
    cfg.preheater.enabled = true;
    cfg.preheater.trigger_ratio = 0.25;

    auto q_sup_res = Queue::open(qdir, cfg);
    CP_VERIFY_OK(q_sup_res);
    Queue q_sup = std::move(q_sup_res.value());

    // Step 1: Child A acquires create_exclusive_appender(), rolls >= 1 segment, and signals ready!
    constexpr uint64_t kMinBeforeReady = 600;
    auto child_a = spawn_exec(
        CP_V04_CHAOS_WORKER_PATH,
        {"exclusive_sacrificial_writer", qdir.string(), ledger_path.string(),
         "500", std::to_string(kMinBeforeReady), std::to_string(global_seed() + 500)});

    auto wait_start = std::chrono::steady_clock::now();
    while (ledger->exclusive_ready.load(std::memory_order_acquire) == 0U) {
        CP_VERIFY(std::chrono::steady_clock::now() - wait_start < std::chrono::seconds(10));
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CP_VERIFY(q_sup.tail_sequence() >= kMinBeforeReady);

    // Step 2: Verify BOTH cross-process (Child B) AND intra-process mutual exclusion!
    auto child_b = spawn_exec(
        CP_V04_CHAOS_WORKER_PATH,
        {"exclusive_conflict_prober", qdir.string(), ledger_path.string(), "0", "0"});
    CP_VERIFY_EQ(child_b.wait_exit(), 0);
    CP_VERIFY_ERR(q_sup.create_exclusive_appender(), ErrorCode::SubscriptionBusy);
    CP_VERIFY_ERR(q_sup.create_appender(), ErrorCode::SubscriptionBusy);

    // Step 3: SIGKILL Child A mid-stream!
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    child_a.kill_sigkill();
    (void)child_a.wait_exit();

    // Drain everything already committed before recovery so our Futex reader parks at the exact tail!
    auto futex_opt = SubscribeOptions::Anonymous(StartPosition::Earliest());
    futex_opt.wait_strategy.type = WaitStrategyType::Futex;
    auto futex_sub_res = q_sup.subscribe(futex_opt);
    CP_VERIFY_OK(futex_sub_res);
    Tailer futex_reader = std::move(futex_sub_res.value());

    Sequence pre_recovery_seen = 0;
    while (true) {
        auto v = futex_reader.poll();
        if (v.error_code() == ErrorCode::NoData) {
            break;
        }
        CP_VERIFY_OK(v);
        CP_VERIFY_EQ(v.value().sequence(), pre_recovery_seen);
        ChaosPayloadHeader hdr{};
        CP_VERIFY(verify_chaos_payload_bytes(v.value().payload(), hdr));
        v.value().advance();
        ++pre_recovery_seen;
    }
    CP_VERIFY(pre_recovery_seen >= kMinBeforeReady);

    // Step 4: Park a Futex-sleeping reader at `pre_recovery_seen`, then spawn Child C to recover
    // crashed `exclusive_writer_active` -> append with regular create_appender() -> append with
    // fresh create_exclusive_appender()! Verify the Futex reader wakes cleanly & receives all records!
    constexpr size_t kRecoveryCountPerMode = 40;
    const Sequence target_total = pre_recovery_seen + 2 * kRecoveryCountPerMode;
    std::atomic<bool> futex_reader_started{false};
    std::atomic<bool> futex_reader_ok{false};
    Sequence futex_final_seen = pre_recovery_seen;

    std::thread futex_thread([&]() {
        futex_reader_started.store(true, std::memory_order_release);
        while (futex_final_seen < target_total) {
            auto v = futex_reader.poll_wait(std::chrono::seconds(5));
            if (!v || v.value().sequence() != futex_final_seen) {
                return;
            }
            ChaosPayloadHeader hdr{};
            if (!verify_chaos_payload_bytes(v.value().payload(), hdr)) {
                return;
            }
            v.value().advance();
            ++futex_final_seen;
        }
        futex_reader_ok.store(true, std::memory_order_release);
    });

    while (!futex_reader_started.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(15));

    auto child_c = spawn_exec(
        CP_V04_CHAOS_WORKER_PATH,
        {"exclusive_recovery_writer", qdir.string(), ledger_path.string(),
         "600", std::to_string(kRecoveryCountPerMode), std::to_string(global_seed() + 600)});
    CP_VERIFY_EQ(child_c.wait_exit(), 0);

    futex_thread.join();
    CP_VERIFY(futex_reader_ok.load(std::memory_order_acquire));
    CP_VERIFY_EQ(futex_final_seen, target_total);

    const Sequence final_tail = q_sup.tail_sequence();
    CP_VERIFY_EQ(final_tail, target_total);

    futex_reader = Tailer{};
    q_sup.close();

    verify_final_queue_and_ledger(qdir, cfg, ledger, final_tail, nullptr);
}

CP_DEEP_TEST_MAIN()
