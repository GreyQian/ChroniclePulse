#include "chroniclepulse/chroniclepulse.hpp"
#include "storage/crc32c.hpp"

#include <atomic>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <iostream>
#include <random>
#include <string>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace chroniclepulse;

namespace {

// Shared-memory ground-truth ledger mapped across parent & all chaos worker processes!
struct SharedChaosSlot {
    std::atomic<uint32_t> state;  // 0=Empty, 1=ConfirmedCommitted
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

SharedChaosLedger* map_shared_ledger(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) return nullptr;
    void* p = ::mmap(nullptr, sizeof(SharedChaosLedger), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ::close(fd);
    return (p == MAP_FAILED) ? nullptr : static_cast<SharedChaosLedger*>(p);
}

// Self-verifying chaos payload: embeds magic + producer_tag + local_seq + internal body CRC!
// Even if a sacrificial writer gets SIGKILL AFTER committing to ChroniclePulse but BEFORE recording
// into SharedChaosLedger (X01-c post-commit crash!), the parent verifier can cryptographically
// verify that the record is a 100% genuine, uncorrupted record from a known chaos producer!
struct ChaosPayloadHeader {
    uint64_t magic;         // 0xC4A05F11CEA7BEEFULL
    uint32_t producer_tag;
    uint32_t body_len;
    uint64_t local_seq;
    uint32_t body_crc32c;
    uint32_t header_crc32c;
};
static_assert(sizeof(ChaosPayloadHeader) == 32);

std::vector<std::byte> build_self_verifying_chaos_payload(uint32_t ptag,
                                                          uint64_t lseq,
                                                          size_t body_len,
                                                          uint64_t seed) {
    std::vector<std::byte> out(sizeof(ChaosPayloadHeader) + body_len);
    uint64_t st = (uint64_t{ptag} * 0x9E3779B97F4A7C15ULL) ^ (lseq * 0xBF58476D1CE4E5B9ULL) ^ seed;
    auto* body = out.data() + sizeof(ChaosPayloadHeader);
    for (size_t i = 0; i < body_len; ++i) {
        st = st * 6364136223846793005ULL + 1442695040888963407ULL;
        body[i] = static_cast<std::byte>((st >> 56) & 0xFFU);
    }
    ChaosPayloadHeader hdr{};
    hdr.magic = 0xC4A05F11CEA7BEEFULL;
    hdr.producer_tag = ptag;
    hdr.body_len = static_cast<uint32_t>(body_len);
    hdr.local_seq = lseq;
    hdr.body_crc32c = detail::crc32c_software(body, body_len);
    hdr.header_crc32c = detail::crc32c_software(&hdr, offsetof(ChaosPayloadHeader, header_crc32c));
    std::memcpy(out.data(), &hdr, sizeof(hdr));
    return out;
}

void record_ledger_confirmed(SharedChaosLedger* ledger,
                             Sequence seq,
                             uint32_t ptag,
                             uint64_t lseq,
                             size_t len,
                             uint32_t pcrc) noexcept {
    if (seq < SharedChaosLedger::kMaxSlots) {
        auto& slot = ledger->slots[seq];
        slot.producer_tag = ptag;
        slot.local_seq = lseq;
        slot.length = static_cast<uint32_t>(len);
        slot.payload_crc = pcrc;
        slot.state.store(1U, std::memory_order_release);
        ledger->confirmed_count.fetch_add(1, std::memory_order_relaxed);
    }
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 6) {
        std::cerr << "usage: v04_chaos_worker <role> <qdir> <ledger_path> <arg1> <arg2> [seed] [sync]\n";
        return 2;
    }
    const std::string role = argv[1];
    const std::filesystem::path qdir = argv[2];
    const std::string ledger_path = argv[3];
    const uint64_t arg1 = std::stoull(argv[4]);
    const uint64_t arg2 = std::stoull(argv[5]);
    const uint64_t seed = (argc >= 7) ? std::stoull(argv[6]) : 0x12345678ULL;
    const std::string sync_arg = (argc >= 8) ? argv[7] : "none";

    auto* ledger = map_shared_ledger(ledger_path);
    if (ledger == nullptr) {
        std::cerr << "failed to map shared chaos ledger\n";
        return 3;
    }

    QueueConfig cfg;
    cfg.segment_size = 65536;  // 64 KiB -> constant segment rolling during SIGKILL chaos!
    cfg.max_message_size = 2048;
    cfg.index_spacing = 8;
    cfg.preheater.enabled = true;
    cfg.preheater.trigger_ratio = 0.25;
    if (sync_arg == "fsync") {
        cfg.sync_mode = SyncMode::FsyncEveryRecord;
    }

    auto q_res = Queue::open(qdir, cfg);
    if (!q_res) {
        std::cerr << "Queue::open failed in worker (" << role << "): "
                  << q_res.status().to_string() << "\n";
        return 4;
    }
    auto& q = q_res.value();

    if (role == "surviving_mt_writer") {
        // Multi-threaded surviving producer process (exercises Level-1 Flat Combining + cross-process
        // IPC + live EOWNERDEAD takeover when sacrificial siblings get SIGKILLed!).
        const uint32_t base_tag = static_cast<uint32_t>(arg1);
        const size_t msgs_per_thread = static_cast<size_t>(arg2);
        constexpr size_t kThreads = 3;
        std::atomic<bool> failed{false};
        std::vector<std::thread> threads;

        for (size_t t = 0; t < kThreads; ++t) {
            threads.emplace_back([&, t]() {
                const uint32_t ptag = base_tag + static_cast<uint32_t>(t);
                auto app = q.create_appender();
                if (!app) { failed.store(true); return; }
                std::mt19937_64 rng(seed ^ (ptag * 9973ULL));

                for (size_t i = 0; i < msgs_per_thread; ++i) {
                    const size_t body_len = static_cast<size_t>(rng() % 320);
                    auto payload = build_self_verifying_chaos_payload(ptag, i, body_len, seed);
                    const uint32_t pcrc = detail::crc32c(payload.data(), payload.size());

                    Result<Sequence> s = Status::Error(ErrorCode::IoError);
                    if (i % 9 == 0) {
                        auto rsv = app.value().reserve(payload.size());
                        if (!rsv) { failed.store(true); return; }
                        std::memcpy(rsv.value().buffer().data(), payload.data(), payload.size());
                        s = rsv.value().commit();
                    } else {
                        s = app.value().append(ByteSpan(payload));
                    }
                    if (!s || s.value() >= SharedChaosLedger::kMaxSlots) {
                        std::cerr << "surviving_mt_writer append failed: " << s.status().to_string() << "\n";
                        failed.store(true);
                        return;
                    }
                    record_ledger_confirmed(ledger, s.value(), ptag, i, payload.size(), pcrc);
                }
            });
        }
        for (auto& th : threads) th.join();
        return failed.load() ? 5 : 0;
    }

    if (role == "sacrificial_writer") {
        // Writes nonstop (mixing append and reserve) until killed by SIGKILL!
        const uint32_t ptag = static_cast<uint32_t>(arg1);
        auto app = q.create_appender();
        if (!app) return 6;
        std::mt19937_64 rng(seed ^ (ptag * 131071ULL));
        uint64_t lseq = 0;

        while (true) {
            const size_t body_len = static_cast<size_t>(rng() % 500);
            auto payload = build_self_verifying_chaos_payload(ptag, lseq, body_len, seed);
            const uint32_t pcrc = detail::crc32c(payload.data(), payload.size());

            Result<Sequence> s = Status::Error(ErrorCode::IoError);
            if ((lseq % 5) == 0) {
                auto rsv = app.value().reserve(payload.size());
                if (!rsv) return 7;
                std::memcpy(rsv.value().buffer().data(), payload.data(), payload.size());
                ledger->sacrificial_progress.fetch_add(1, std::memory_order_relaxed);
                s = rsv.value().commit();
            } else {
                ledger->sacrificial_progress.fetch_add(1, std::memory_order_relaxed);
                s = app.value().append(ByteSpan(payload));
            }
            if (!s) return 8;
            record_ledger_confirmed(ledger, s.value(), ptag, lseq, payload.size(), pcrc);
            ++lseq;
        }
    }

    if (role == "sacrificial_named_reader") {
        // Resumes named subscription "chaos_sub", reads & checkpoints every few records until SIGKILLed!
        auto sub = q.subscribe(SubscribeOptions::Named("chaos_sub", StartPosition::Earliest()));
        if (!sub) return 9;
        uint64_t count_since_ckpt = 0;
        while (true) {
            auto v = sub.value().poll_wait(std::chrono::milliseconds(5));
            if (v.error_code() == ErrorCode::NoData) {
                continue;
            }
            if (!v) return 10;
            // Validate self-verifying payload header immediately on live read!
            if (v.value().size() < sizeof(ChaosPayloadHeader)) return 11;
            ChaosPayloadHeader hdr{};
            std::memcpy(&hdr, v.value().payload().data(), sizeof(hdr));
            if (hdr.magic != 0xC4A05F11CEA7BEEFULL) return 12;
            v.value().advance();
            ++count_since_ckpt;
            if (count_since_ckpt >= 7) {
                if (!sub.value().checkpoint().ok()) return 13;
                ledger->named_ckpt_progress.store(sub.value().next_sequence(),
                                                  std::memory_order_release);
                count_since_ckpt = 0;
            }
        }
    }

    if (role == "ipc_fc_surviving_writer") {
        // Single-appender process (active_appenders == 1) with <= 256 B payloads:
        // guaranteed to exercise Level-2 SHM IPC-FC (ControlBlock::ipc_fc_slots + F_OFD_SETLK +
        // 3-case EOWNERDEAD Claimed recovery + optional FsyncEveryRecord Group Commit)!
        const uint32_t ptag = static_cast<uint32_t>(arg1);
        const size_t msg_count = static_cast<size_t>(arg2);
        auto app = q.create_appender();
        if (!app) {
            std::cerr << "ipc_fc_surviving_writer create_appender failed: "
                      << app.status().to_string() << "\n";
            return 20;
        }
        std::mt19937_64 rng(seed ^ (ptag * 2654435761ULL));
        for (size_t i = 0; i < msg_count; ++i) {
            // 32 + (0..224) = 32..256 B (strictly <= kIpcFcMaxInlineBytes = 256 B)
            const size_t body_len = static_cast<size_t>(rng() % 225);
            auto payload = build_self_verifying_chaos_payload(ptag, i, body_len, seed);
            const uint32_t pcrc = detail::crc32c(payload.data(), payload.size());
            auto s = app.value().append(ByteSpan(payload));
            if (!s || s.value() >= SharedChaosLedger::kMaxSlots) {
                std::cerr << "ipc_fc_surviving_writer append failed: "
                          << s.status().to_string() << "\n";
                return 21;
            }
            record_ledger_confirmed(ledger, s.value(), ptag, i, payload.size(), pcrc);
        }
        return 0;
    }

    if (role == "ipc_fc_sacrificial_writer") {
        // Single-appender process hammering <= 256 B payloads via Level-2 IPC-FC until SIGKILLed!
        const uint32_t ptag = static_cast<uint32_t>(arg1);
        auto app = q.create_appender();
        if (!app) return 22;
        std::mt19937_64 rng(seed ^ (ptag * 40503ULL));
        uint64_t lseq = 0;
        while (true) {
            const size_t body_len = static_cast<size_t>(rng() % 225);  // total 32..256 B
            auto payload = build_self_verifying_chaos_payload(ptag, lseq, body_len, seed);
            const uint32_t pcrc = detail::crc32c(payload.data(), payload.size());
            ledger->sacrificial_progress.fetch_add(1, std::memory_order_relaxed);
            auto s = app.value().append(ByteSpan(payload));
            if (!s) return 23;
            record_ledger_confirmed(ledger, s.value(), ptag, lseq, payload.size(), pcrc);
            ++lseq;
        }
    }

    if (role == "exclusive_sacrificial_writer") {
        // Holds create_exclusive_appender(), writes across >= 1 segment roll, signals ready so
        // parent & sibling prober verify cross-process SubscriptionBusy, then streams until SIGKILL!
        const uint32_t ptag = static_cast<uint32_t>(arg1);
        const uint64_t min_before_ready = arg2;  // e.g. 600 records (~90 KiB > 64 KiB segment!)
        auto app = q.create_exclusive_appender();
        if (!app) {
            std::cerr << "exclusive_sacrificial_writer create_exclusive_appender failed: "
                      << app.status().to_string() << "\n";
            return 30;
        }
        std::mt19937_64 rng(seed ^ (ptag * 65537ULL));
        uint64_t lseq = 0;

        while (true) {
            const size_t body_len = 80 + static_cast<size_t>(rng() % 96);  // 112..207 B
            auto payload = build_self_verifying_chaos_payload(ptag, lseq, body_len, seed);
            const uint32_t pcrc = detail::crc32c(payload.data(), payload.size());

            Result<Sequence> s = Status::Error(ErrorCode::IoError);
            if ((lseq % 11) == 0) {
                auto rsv = app.value().reserve(payload.size());
                if (!rsv) return 31;
                std::memcpy(rsv.value().buffer().data(), payload.data(), payload.size());
                ledger->sacrificial_progress.fetch_add(1, std::memory_order_relaxed);
                s = rsv.value().commit();
            }
#if CHRONICLEPULSE_ENABLE_BATCH
            else if ((lseq % 13) == 0) {
                auto p2 = build_self_verifying_chaos_payload(ptag, lseq + 1, body_len, seed);
                const uint32_t pcrc2 = detail::crc32c(p2.data(), p2.size());
                ByteSpan items[2] = {ByteSpan(payload), ByteSpan(p2)};
                ledger->sacrificial_progress.fetch_add(1, std::memory_order_relaxed);
                auto br = app.value().append_batch(items);
                if (!br.status.ok() || br.committed_count != 2) return 32;
                record_ledger_confirmed(ledger, br.first_sequence, ptag, lseq, payload.size(), pcrc);
                record_ledger_confirmed(ledger, br.first_sequence + 1, ptag, lseq + 1, p2.size(), pcrc2);
                lseq += 2;
                if (lseq >= min_before_ready &&
                    ledger->exclusive_ready.load(std::memory_order_relaxed) == 0U) {
                    ledger->exclusive_ready.store(1U, std::memory_order_release);
                }
                if (lseq >= min_before_ready) {
                    std::this_thread::sleep_for(std::chrono::microseconds(25));
                }
                continue;
            }
#endif
            else {
                ledger->sacrificial_progress.fetch_add(1, std::memory_order_relaxed);
                s = app.value().append(ByteSpan(payload));
            }
            if (!s) return 33;
            record_ledger_confirmed(ledger, s.value(), ptag, lseq, payload.size(), pcrc);
            ++lseq;

            if (lseq >= min_before_ready &&
                ledger->exclusive_ready.load(std::memory_order_relaxed) == 0U) {
                ledger->exclusive_ready.store(1U, std::memory_order_release);
            }
            if (lseq >= min_before_ready) {
                std::this_thread::sleep_for(std::chrono::microseconds(25));
            }
        }
    }

    if (role == "exclusive_conflict_prober") {
        // Must observe SubscriptionBusy on BOTH create_exclusive_appender() and create_appender()
        // while sibling holds the exclusive writer flock!
        auto r_excl = q.create_exclusive_appender();
        if (r_excl.ok() || r_excl.error_code() != ErrorCode::SubscriptionBusy) {
            std::cerr << "expected SubscriptionBusy on create_exclusive_appender, got: "
                      << r_excl.status().to_string() << "\n";
            return 40;
        }
        auto r_norm = q.create_appender();
        if (r_norm.ok() || r_norm.error_code() != ErrorCode::SubscriptionBusy) {
            std::cerr << "expected SubscriptionBusy on create_appender, got: "
                      << r_norm.status().to_string() << "\n";
            return 41;
        }
        return 0;
    }

    if (role == "exclusive_recovery_writer") {
        // Fresh process launched immediately after SIGKILL of exclusive_sacrificial_writer:
        // 1) Recovers crashed exclusive_writer_active via regular create_appender() + appends
        // 2) Releases regular appender, acquires fresh create_exclusive_appender() + appends!
        const uint32_t base_tag = static_cast<uint32_t>(arg1);
        const size_t count = static_cast<size_t>(arg2);

        {
            auto norm = q.create_appender();
            if (!norm) {
                std::cerr << "exclusive_recovery_writer create_appender failed: "
                          << norm.status().to_string() << "\n";
                return 50;
            }
            for (size_t i = 0; i < count; ++i) {
                auto payload = build_self_verifying_chaos_payload(base_tag, i, 64, seed);
                const uint32_t pcrc = detail::crc32c(payload.data(), payload.size());
                auto s = norm.value().append(ByteSpan(payload));
                if (!s) {
                    std::cerr << "exclusive_recovery_writer normal append failed: "
                              << s.status().to_string() << "\n";
                    return 51;
                }
                record_ledger_confirmed(ledger, s.value(), base_tag, i, payload.size(), pcrc);
            }
        }

        {
            auto excl = q.create_exclusive_appender();
            if (!excl) {
                std::cerr << "exclusive_recovery_writer create_exclusive_appender failed: "
                          << excl.status().to_string() << "\n";
                return 52;
            }
            for (size_t i = 0; i < count; ++i) {
                auto payload = build_self_verifying_chaos_payload(base_tag + 1U, i, 96, seed);
                const uint32_t pcrc = detail::crc32c(payload.data(), payload.size());
                auto s = excl.value().append(ByteSpan(payload));
                if (!s) {
                    std::cerr << "exclusive_recovery_writer exclusive append failed: "
                              << s.status().to_string() << "\n";
                    return 53;
                }
                record_ledger_confirmed(ledger, s.value(), base_tag + 1U, i, payload.size(), pcrc);
            }
        }
        return 0;
    }

    return 1;
}
