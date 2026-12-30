#include "chroniclepulse/chroniclepulse.hpp"
#include "core/record_format.hpp"
#include "core/segment.hpp"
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
#include <sys/wait.h>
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

#if CHRONICLEPULSE_ENABLE_BATCH
namespace {

std::vector<std::byte> make_chaos_payload(uint32_t producer_tag,
                                          uint64_t local_seq,
                                          size_t total_len,
                                          uint64_t seed) {
    const size_t len = std::max(total_len, sizeof(ChaosPayloadHeader));
    const size_t body_len = len - sizeof(ChaosPayloadHeader);
    std::vector<std::byte> buf(len, std::byte{0});
    for (size_t i = 0; i < body_len; ++i) {
        buf[sizeof(ChaosPayloadHeader) + i] =
            static_cast<std::byte>((seed + producer_tag * 31ULL + local_seq * 17ULL + i) & 0xFFU);
    }
    ChaosPayloadHeader hdr{};
    hdr.magic = 0xC4A05F11CEA7BEEFULL;
    hdr.producer_tag = producer_tag;
    hdr.body_len = static_cast<uint32_t>(body_len);
    hdr.local_seq = local_seq;
    hdr.body_crc32c =
        detail::crc32c_software(buf.data() + sizeof(ChaosPayloadHeader), body_len);
    hdr.header_crc32c =
        detail::crc32c_software(&hdr, offsetof(ChaosPayloadHeader, header_crc32c));
    std::memcpy(buf.data(), &hdr, sizeof(hdr));
    return buf;
}

void record_ledger_entry(SharedChaosLedger* ledger,
                         Sequence seq,
                         uint32_t producer_tag,
                         uint64_t local_seq,
                         const std::vector<std::byte>& payload) noexcept {
    if (seq < SharedChaosLedger::kMaxSlots) {
        auto& slot = ledger->slots[seq];
        slot.producer_tag = producer_tag;
        slot.local_seq = local_seq;
        slot.length = static_cast<uint32_t>(payload.size());
        slot.payload_crc = detail::crc32c_software(payload.data(), payload.size());
        slot.state.store(1U, std::memory_order_release);
        ledger->confirmed_count.fetch_add(1, std::memory_order_relaxed);
    }
}

}  // namespace

// 4. P05 Two-Phase Deferred-Commit & Zero-CAS Batch-FC (b=8) In-Process + Cross-Roll Integrity
CP_TEST(V04_P05_TwoPhaseBatchFcAndCrossRollIntegrity) {
    TempDir root("v04_p05_batch_fc_roll");
    const auto qdir = root.path() / "queue";
    const auto ledger_path = root.path() / "batch_fc_ledger.shm";
    ScopedSharedLedger scoped_ledger(ledger_path);
    SharedChaosLedger* ledger = scoped_ledger.ledger;

    QueueConfig cfg;
    cfg.segment_size = 65536;  // 64 KiB -> forces many segment rolls under concurrent batches!
    cfg.max_message_size = 2048;
    cfg.index_spacing = 8;
    cfg.preheater.enabled = true;
    cfg.preheater.trigger_ratio = 0.25;

    auto q_res = Queue::open(qdir, cfg);
    CP_VERIFY_OK(q_res);
    Queue q = std::move(q_res.value());

    auto reader_res = q.subscribe(SubscribeOptions::Anonymous(StartPosition::Earliest()));
    CP_VERIFY_OK(reader_res);
    Tailer reader = std::move(reader_res.value());

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    constexpr size_t kBatchesPerProd = 80;
    constexpr size_t kSinglesPerProd = 200;
#else
    constexpr size_t kBatchesPerProd = 250;
    constexpr size_t kSinglesPerProd = 600;
#endif
    constexpr size_t kBatchSize = 8;
    constexpr size_t kBatchProds = 4;
    constexpr size_t kSingleProds = 2;
    const Sequence expected_total =
        kBatchProds * kBatchesPerProd * kBatchSize + kSingleProds * kSinglesPerProd;

    std::atomic<bool> reader_failed{false};
    std::vector<uint32_t> reader_crcs;
    reader_crcs.reserve(expected_total);

    std::thread reader_thread([&]() {
        Sequence expected = 0;
        while (expected < expected_total) {
            auto v = reader.poll_wait(std::chrono::milliseconds(5));
            if (v.error_code() == ErrorCode::NoData) {
                continue;
            }
            ChaosPayloadHeader hdr{};
            if (!v || v.value().sequence() != expected ||
                !verify_chaos_payload_bytes(v.value().payload(), hdr)) {
                reader_failed.store(true, std::memory_order_release);
                return;
            }
            reader_crcs.push_back(
                detail::crc32c_software(v.value().payload().data(), v.value().size()));
            v.value().advance();
            ++expected;
        }
    });

    std::atomic<bool> prod_failed{false};
    std::vector<std::thread> producers;
    for (size_t p = 0; p < kBatchProds; ++p) {
        producers.emplace_back([&, p]() {
            auto app_res = q.create_appender();
            if (!app_res) {
                prod_failed.store(true);
                return;
            }
            auto& app = app_res.value();
            const uint32_t tag = static_cast<uint32_t>(700 + p);
            uint64_t lseq = 0;
            for (size_t b = 0; b < kBatchesPerProd; ++b) {
                std::vector<std::vector<std::byte>> bufs(kBatchSize);
                std::vector<ByteSpan> spans(kBatchSize);
                for (size_t j = 0; j < kBatchSize; ++j) {
                    const size_t len = 32 + ((b * 7 + j * 13 + p * 5) % 65);  // 32..96 B
                    bufs[j] = make_chaos_payload(tag, lseq + j, len, global_seed() + p);
                    spans[j] = ByteSpan(bufs[j]);
                }
                auto br = app.append_batch(spans);
                if (!br.status.ok() || br.committed_count != kBatchSize) {
                    prod_failed.store(true);
                    return;
                }
                for (size_t j = 0; j < kBatchSize; ++j) {
                    record_ledger_entry(ledger, br.first_sequence + j, tag, lseq + j, bufs[j]);
                }
                lseq += kBatchSize;
            }
        });
    }
    for (size_t p = 0; p < kSingleProds; ++p) {
        producers.emplace_back([&, p]() {
            auto app_res = q.create_appender();
            if (!app_res) {
                prod_failed.store(true);
                return;
            }
            auto& app = app_res.value();
            const uint32_t tag = static_cast<uint32_t>(800 + p);
            for (uint64_t i = 0; i < kSinglesPerProd; ++i) {
                const size_t len = 32 + ((i * 19 + p * 11) % 97);  // 32..128 B
                auto buf = make_chaos_payload(tag, i, len, global_seed() + 50 + p);
                auto s = app.append(ByteSpan(buf));
                if (!s) {
                    prod_failed.store(true);
                    return;
                }
                record_ledger_entry(ledger, s.value(), tag, i, buf);
            }
        });
    }

    for (auto& th : producers) {
        th.join();
    }
    reader_thread.join();

    CP_VERIFY(!prod_failed.load());
    CP_VERIFY(!reader_failed.load());
    CP_VERIFY_EQ(q.tail_sequence(), expected_total);
    CP_VERIFY_EQ(reader_crcs.size(), expected_total);

    reader = Tailer{};
    q.close();

    verify_final_queue_and_ledger(qdir, cfg, ledger, expected_total, &reader_crcs);
}

// 5. P05 Batch SHM IPC-FC (b=8) Multi-Process 8-Wave SIGKILL Chaos
CP_TEST(V04_P05_BatchShmIpcFcMultiProcessSigkillChaos) {
    TempDir root("v04_p05_batch_ipc_chaos");
    const auto qdir = root.path() / "queue";
    const auto ledger_path = root.path() / "batch_ipc_ledger.shm";
    ScopedSharedLedger scoped_ledger(ledger_path);
    SharedChaosLedger* ledger = scoped_ledger.ledger;

    QueueConfig cfg;
    cfg.segment_size = 65536;  // 64 KiB -> forces frequent segment rolls across Batch IPC-FC!
    cfg.max_message_size = 2048;
    cfg.index_spacing = 8;
    cfg.preheater.enabled = false;

    // Pre-create queue cleanly before forking (zero background threads in parent during fork!)
    {
        auto q_init = Queue::open(qdir, cfg);
        CP_VERIFY_OK(q_init);
    }

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    constexpr size_t kSurvivingBatches = 40;
    constexpr size_t kWaves = 4;
#else
    constexpr size_t kSurvivingBatches = 120;
    constexpr size_t kWaves = 8;
#endif
    constexpr size_t kBatchSize = 8;
    constexpr size_t kItemBytes = 64;  // 8 x 64 B = 512 B <= 544 B -> hits Batch SHM IPC-FC!

    auto spawn_batch_proc = [&](uint32_t tag, size_t max_batches, bool sacrificial) -> pid_t {
        pid_t pid = ::fork();
        if (pid == 0) {
            QueueConfig c = cfg;
            c.open_mode = OpenMode::OpenExisting;
            auto qr = Queue::open(qdir, c);
            if (!qr) ::_exit(10);
            auto ar = qr.value().create_appender();
            if (!ar) ::_exit(11);
            auto& app = ar.value();
            uint64_t lseq = 0;
            for (size_t b = 0; sacrificial || b < max_batches; ++b) {
                std::vector<std::vector<std::byte>> bufs(kBatchSize);
                std::vector<ByteSpan> spans(kBatchSize);
                for (size_t j = 0; j < kBatchSize; ++j) {
                    bufs[j] = make_chaos_payload(tag, lseq + j, kItemBytes, global_seed() + tag);
                    spans[j] = ByteSpan(bufs[j]);
                }
                auto br = app.append_batch(spans);
                if (!br.status.ok() || br.committed_count != kBatchSize) {
                    ::_exit(12);
                }
                if (!sacrificial) {
                    for (size_t j = 0; j < kBatchSize; ++j) {
                        record_ledger_entry(ledger, br.first_sequence + j, tag, lseq + j, bufs[j]);
                    }
                } else {
                    ledger->sacrificial_progress.fetch_add(1, std::memory_order_relaxed);
                }
                lseq += kBatchSize;
            }
            qr.value().close();
            ::_exit(0);
        }
        CP_VERIFY(pid > 0);
        return pid;
    };

    // 3 surviving Batch IPC-FC producer processes
    pid_t s1 = spawn_batch_proc(601, kSurvivingBatches, false);
    pid_t s2 = spawn_batch_proc(602, kSurvivingBatches, false);
    pid_t s3 = spawn_batch_proc(603, kSurvivingBatches, false);

    // kWaves waves x 2 sacrificial Batch IPC-FC producer processes hit with real SIGKILL!
    std::mt19937_64 rng(global_seed() + 5050);
    for (size_t wave = 0; wave < kWaves; ++wave) {
        const uint64_t prev_prog = ledger->sacrificial_progress.load(std::memory_order_relaxed);
        pid_t v1 = spawn_batch_proc(static_cast<uint32_t>(4000 + wave * 2), 0, true);
        pid_t v2 = spawn_batch_proc(static_cast<uint32_t>(4001 + wave * 2), 0, true);

        auto wait_start = std::chrono::steady_clock::now();
        while (ledger->sacrificial_progress.load(std::memory_order_relaxed) == prev_prog &&
               std::chrono::steady_clock::now() - wait_start < std::chrono::milliseconds(150)) {
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        std::this_thread::sleep_for(std::chrono::microseconds(200 + (rng() % 1800)));
        ::kill(v1, SIGKILL);
        std::this_thread::sleep_for(std::chrono::microseconds(100 + (rng() % 500)));
        ::kill(v2, SIGKILL);
        int st = 0;
        ::waitpid(v1, &st, 0);
        ::waitpid(v2, &st, 0);
    }

    for (pid_t sp : {s1, s2, s3}) {
        int st = 0;
        CP_VERIFY_EQ(::waitpid(sp, &st, 0), sp);
        CP_VERIFY(WIFEXITED(st));
        CP_VERIFY_EQ(WEXITSTATUS(st), 0);
    }

    // Supervisor opens queue and appends 1 final sentinel to recover any trailing EOWNERDEAD.
    Sequence final_tail = 0;
    {
        QueueConfig rw = cfg;
        rw.open_mode = OpenMode::OpenExisting;
        auto q_sup = Queue::open(qdir, rw);
        CP_VERIFY_OK(q_sup);
        auto fin_app = q_sup.value().create_appender();
        CP_VERIFY_OK(fin_app);
        auto fin_buf = make_chaos_payload(9996, 0, sizeof(ChaosPayloadHeader), global_seed());
        auto s_fin = fin_app.value().append(ByteSpan(fin_buf));
        CP_VERIFY_OK(s_fin);
        record_ledger_entry(ledger, s_fin.value(), 9996, 0, fin_buf);
        final_tail = q_sup.value().tail_sequence();
        CP_VERIFY(final_tail >= 3 * kSurvivingBatches * kBatchSize + 1);
    }

    verify_final_queue_and_ledger(qdir, cfg, ledger, final_tail, nullptr);
}

// 6. P05 Deterministic Case-4 Partial-Batch EOWNERDEAD Recovery Test
//    Constructs the EXACT mid-Phase-2 SIGKILL state (3 of 8 batch items committed, 5 remaining
//    in IpcFcSlot::payload while dead Combiner held write_mutex) and proves EOWNERDEAD recovery
//    completes the exact untouched suffix [done_k..rcount-1] once with zero duplicates/gaps!
CP_TEST(V04_P05_DeterministicCase4PartialBatchEownerdeadRecovery) {
    TempDir root("v04_p05_case4_recovery");
    const auto qdir = root.path() / "queue";
    const auto ledger_path = root.path() / "case4_ledger.shm";
    ScopedSharedLedger scoped_ledger(ledger_path);
    SharedChaosLedger* ledger = scoped_ledger.ledger;

    QueueConfig cfg;
    cfg.segment_size = 65536;
    cfg.max_message_size = 2048;
    cfg.index_spacing = 8;
    cfg.preheater.enabled = false;

    // Keep supervisor Queue open so control.shm remains live (not cold-start unlinked!).
    auto q_sup_res = Queue::open(qdir, cfg);
    CP_VERIFY_OK(q_sup_res);
    Queue q_sup = std::move(q_sup_res.value());

    constexpr Sequence kInitCount = 5;
    constexpr uint32_t kBatchCount = 8;
    constexpr uint32_t kPreCrashCommitted = 3;
    constexpr size_t kItemLen = 64;
    constexpr uint32_t kReqGen = 42;

    // Step 1: Append 5 initial records (seq 0..4)
    {
        auto app_res = q_sup.create_appender();
        CP_VERIFY_OK(app_res);
        for (Sequence i = 0; i < kInitCount; ++i) {
            auto buf = make_chaos_payload(901, i, kItemLen, global_seed() + 1);
            auto s = app_res.value().append(ByteSpan(buf));
            CP_VERIFY_OK(s);
            CP_VERIFY_EQ(s.value(), i);
            record_ledger_entry(ledger, i, 901, i, buf);
        }
    }

    // Prepare the 8 batch items (seq 5..12) and record all 8 as expected in ledger!
    std::vector<std::vector<std::byte>> batch_bufs(kBatchCount);
    uint32_t batch_crcs[detail::kIpcFcMaxBatchItems]{};
    for (uint32_t j = 0; j < kBatchCount; ++j) {
        batch_bufs[j] = make_chaos_payload(902, j, kItemLen, global_seed() + 2);
        batch_crcs[j] = detail::crc32c_software(batch_bufs[j].data(), batch_bufs[j].size());
        record_ledger_entry(ledger, kInitCount + j, 902, j, batch_bufs[j]);
    }

    const auto ctrl_path = qdir / "runtime" / "control.shm";
    const auto seg0_path = qdir / "segments" / detail::segment_filename(0);

    // Step 2: Fork a sacrificial Combiner child that acquires write_mutex, populates
    // ipc_fc_slots[1] (distinct from slot 0 leased by q_sup) as Pending with result_gen=42,
    // commits ONLY 3 of 8 records (seq 5,6,7), and gets SIGKILLed while STILL holding write_mutex!
    pid_t victim = ::fork();
    if (victim == 0) {
        int cfd = ::open(ctrl_path.c_str(), O_RDWR | O_CLOEXEC);
        int sfd = ::open(seg0_path.c_str(), O_RDWR | O_CLOEXEC);
        if (cfd < 0 || sfd < 0) ::_exit(20);
        void* cmem = ::mmap(nullptr, sizeof(detail::ControlBlock), PROT_READ | PROT_WRITE,
                            MAP_SHARED, cfd, 0);
        void* smem = ::mmap(nullptr, cfg.segment_size, PROT_READ | PROT_WRITE,
                            MAP_SHARED, sfd, 0);
        ::close(cfd);
        ::close(sfd);
        if (cmem == MAP_FAILED || smem == MAP_FAILED) ::_exit(21);

        auto* cb = static_cast<detail::ControlBlock*>(cmem);
        auto* seg_base = static_cast<uint8_t*>(smem);

        if (::pthread_mutex_lock(&cb->write_mutex) != 0) ::_exit(22);

        const uint64_t batch_start_off = cb->tail_offset;
        const Sequence batch_start_seq = cb->published_seq_end;  // == 5

        // Populate ipc_fc_slots[1] CL0 + CL1 + CL2..10 exactly as Batch IPC-FC Phase 1 does!
        auto& slot = cb->ipc_fc_slots[1];
        slot.req_gen = kReqGen;
        slot.payload_len = kBatchCount * kItemLen;
        slot.precomputed_crc = 0;
        slot.flags = detail::kIpcFcFlagBatch | detail::kIpcFcFlagUseCrc;
        slot.owner_pid = ::getpid();
        slot.item_count = kBatchCount;
        for (uint32_t j = 0; j < kBatchCount; ++j) {
            slot.item_lens[j] = static_cast<uint16_t>(kItemLen);
        }
        std::memcpy(slot.payload, batch_crcs, kBatchCount * sizeof(uint32_t));
        uint8_t* dst = slot.payload + detail::kIpcFcBatchHeaderBytes;
        for (uint32_t j = 0; j < kBatchCount; ++j) {
            std::memcpy(dst, batch_bufs[j].data(), kItemLen);
            dst += kItemLen;
        }
        slot.result_seg_id = 0;
        slot.result_offset = batch_start_off;
        slot.result_count = kBatchCount;
        std::atomic_ref<uint64_t>(slot.result_seq)
            .store(batch_start_seq, std::memory_order_relaxed);
        std::atomic_ref<uint32_t>(slot.result_gen)
            .store(kReqGen, std::memory_order_release);
        std::atomic_ref<uint32_t>(slot.state)
            .store(static_cast<uint32_t>(detail::IpcFcState::Pending), std::memory_order_release);

        // Commit ONLY the first 3 records (seq 5, 6, 7), leaving Rec[8].state_word == Empty(0)!
        uint64_t off = batch_start_off;
        for (uint32_t j = 0; j < kPreCrashCommitted; ++j) {
            const uint64_t padded = (kItemLen + 7ULL) & ~7ULL;
            const uint64_t total = kRecordHeaderSize + padded;
            const Sequence seq = batch_start_seq + j;
            off = detail::Segment::write_and_commit_unchecked(
                seg_base, off, seq, batch_bufs[j].data(), kItemLen,
                padded, total, /*use_crc=*/true, batch_crcs[j]);
        }

        // Signal parent and freeze while STILL holding write_mutex!
        ledger->exclusive_ready.store(1U, std::memory_order_release);
        while (true) {
            ::pause();
        }
    }
    CP_VERIFY(victim > 0);

    auto wait_start = std::chrono::steady_clock::now();
    while (ledger->exclusive_ready.load(std::memory_order_acquire) == 0U) {
        CP_VERIFY(std::chrono::steady_clock::now() - wait_start < std::chrono::seconds(5));
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ::kill(victim, SIGKILL);
    int wst = 0;
    CP_VERIFY_EQ(::waitpid(victim, &wst, 0), victim);

    // Step 3: Survivor appends 1 sentinel record -> triggers EOWNERDEAD -> Case-4 recovery!
    {
        auto app_res = q_sup.create_appender();
        CP_VERIFY_OK(app_res);
        auto sentinel = make_chaos_payload(903, 0, kItemLen, global_seed() + 3);
        auto s_sent = app_res.value().append(ByteSpan(sentinel));
        CP_VERIFY_OK(s_sent);
        // MUST land at seq == 13 (5 initial + 3 pre-crash + 5 Case-4 recovered suffix)!
        CP_VERIFY_EQ(s_sent.value(), kInitCount + kBatchCount);
        record_ledger_entry(ledger, s_sent.value(), 903, 0, sentinel);
    }

    // Step 4: Verify ipc_fc_slots[1].state transitioned to Done!
    {
        int cfd = ::open(ctrl_path.c_str(), O_RDONLY | O_CLOEXEC);
        CP_VERIFY(cfd >= 0);
        void* cmem = ::mmap(nullptr, sizeof(detail::ControlBlock), PROT_READ, MAP_SHARED, cfd, 0);
        ::close(cfd);
        CP_VERIFY(cmem != MAP_FAILED);
        const auto* cb = static_cast<const detail::ControlBlock*>(cmem);
        const uint32_t st =
            std::atomic_ref<uint32_t>(const_cast<uint32_t&>(cb->ipc_fc_slots[1].state))
                .load(std::memory_order_acquire);
        CP_VERIFY_EQ(st, static_cast<uint32_t>(detail::IpcFcState::Done));
        ::munmap(cmem, sizeof(detail::ControlBlock));
    }

    const Sequence expected_final = kInitCount + kBatchCount + 1;
    CP_VERIFY_EQ(q_sup.tail_sequence(), expected_final);
    q_sup.close();

    verify_final_queue_and_ledger(qdir, cfg, ledger, expected_final, nullptr);
}
#endif

CP_DEEP_TEST_MAIN()
