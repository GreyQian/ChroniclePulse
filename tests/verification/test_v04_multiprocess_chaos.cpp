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

}  // namespace

// Multi-Process Mixed Flat-Combining + IPC + Repeated Random SIGKILL Chaos Storm!
CP_TEST(V04_MultiProcessFlatCombiningIpcAndRandomSigkillChaosStorm) {
    TempDir root("v04_chaos_storm");
    const auto qdir = root.path() / "queue";
    const auto ledger_path = root.path() / "chaos_ledger.shm";

    // Create shared ground-truth ledger
    int lfd = ::open(ledger_path.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0644);
    CP_VERIFY(lfd >= 0);
    CP_VERIFY_EQ(::ftruncate(lfd, static_cast<off_t>(sizeof(SharedChaosLedger))), 0);
    void* lptr = ::mmap(nullptr, sizeof(SharedChaosLedger), PROT_READ | PROT_WRITE, MAP_SHARED, lfd, 0);
    ::close(lfd);
    CP_VERIFY(lptr != MAP_FAILED);
    std::memset(lptr, 0, sizeof(SharedChaosLedger));
    auto* ledger = new (lptr) SharedChaosLedger();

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
            if (!v || v.value().sequence() != expected ||
                v.value().size() < sizeof(ChaosPayloadHeader)) {
                live_reader_failed.store(true);
                return;
            }
            ChaosPayloadHeader hdr{};
            std::memcpy(&hdr, v.value().payload().data(), sizeof(hdr));
            const uint32_t hcrc =
                detail::crc32c_software(&hdr, offsetof(ChaosPayloadHeader, header_crc32c));
            const uint32_t bcrc = detail::crc32c_software(
                v.value().payload().data() + sizeof(ChaosPayloadHeader), hdr.body_len);
            if (hdr.magic != 0xC4A05F11CEA7BEEFULL || hcrc != hdr.header_crc32c ||
                hdr.body_len + sizeof(ChaosPayloadHeader) != v.value().size() ||
                bcrc != hdr.body_crc32c) {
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

        // Wait until victim_writer actually starts hammering the queue, then jitter & SIGKILL!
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

    // Both surviving multi-threaded writer processes MUST finish with exit code 0!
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

    // Resume the repeatedly-SIGKILLed named subscription "chaos_sub" and verify:
    // 1) Its durable checkpoint >= last confirmed checkpoint progress (at-least-once!)
    // 2) Draining to end reaches exact `final_tail` with matching CRCs!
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

    // Close all live handles -> Cold-Start Reopen -> Verify EVERY confirmed ledger slot & per-producer
    // strict monotonic local_seq + run raw-disk software oracle audit!
    live_reader = Tailer{};
    q_sup.close();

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
            CP_VERIFY_EQ(crc, live_reader_crcs[s]);

            ChaosPayloadHeader hdr{};
            std::memcpy(&hdr, v.value().payload().data(), sizeof(hdr));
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
    // deterministically cleaned up, then verify strict disk audit!
    {
        QueueConfig rw = cfg;
        rw.open_mode = OpenMode::OpenExisting;
        auto q_rw = Queue::open(qdir, rw);
        CP_VERIFY_OK(q_rw);
        CP_VERIFY_EQ(q_rw.value().tail_sequence(), final_tail);
    }

    auto audit = audit_queue_directory_on_disk(qdir, /*require_clean_tmp_files=*/true, false);
    if (!audit.ok) {
        ::munmap(lptr, sizeof(SharedChaosLedger));
        throw TestFailure("Post-chaos disk oracle audit failed: " + audit.error_detail);
    }
    CP_VERIFY_EQ(audit.total_records, final_tail);

    ::munmap(lptr, sizeof(SharedChaosLedger));
}

CP_DEEP_TEST_MAIN()
