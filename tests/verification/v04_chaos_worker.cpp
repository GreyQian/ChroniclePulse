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

}  // namespace

int main(int argc, char** argv) {
    if (argc < 6) {
        std::cerr << "usage: v04_chaos_worker <role> <qdir> <ledger_path> <arg1> <arg2> [seed]\n";
        return 2;
    }
    const std::string role = argv[1];
    const std::filesystem::path qdir = argv[2];
    const std::string ledger_path = argv[3];
    const uint64_t arg1 = std::stoull(argv[4]);
    const uint64_t arg2 = std::stoull(argv[5]);
    const uint64_t seed = (argc >= 7) ? std::stoull(argv[6]) : 0x12345678ULL;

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

    auto q_res = Queue::open(qdir, cfg);
    if (!q_res) {
        std::cerr << "Queue::open failed in worker (" << role << "): "
                  << q_res.status().to_string() << "\n";
        return 4;
    }
    auto& q = q_res.value();

    if (role == "surviving_mt_writer") {
        // Multi-threaded surviving producer process (exercises Flat Combining + cross-process IPC +
        // live EOWNERDEAD takeover when sacrificial siblings get SIGKILLed!).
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
                    auto& slot = ledger->slots[s.value()];
                    slot.producer_tag = ptag;
                    slot.local_seq = i;
                    slot.length = static_cast<uint32_t>(payload.size());
                    slot.payload_crc = pcrc;
                    slot.state.store(1U, std::memory_order_release);
                    ledger->confirmed_count.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }
        for (auto& th : threads) th.join();
        return failed.load() ? 5 : 0;
    }

    if (role == "sacrificial_writer") {
        // Writes nonstop (mixing append, reserve with forged ghost headers, and batch) until killed by SIGKILL!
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
            if (s.value() < SharedChaosLedger::kMaxSlots) {
                auto& slot = ledger->slots[s.value()];
                slot.producer_tag = ptag;
                slot.local_seq = lseq;
                slot.length = static_cast<uint32_t>(payload.size());
                slot.payload_crc = pcrc;
                slot.state.store(1U, std::memory_order_release);
                ledger->confirmed_count.fetch_add(1, std::memory_order_relaxed);
            }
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

    return 1;
}
