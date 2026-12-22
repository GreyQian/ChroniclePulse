#include "chroniclepulse/chroniclepulse.hpp"
#include "framework/verifier.hpp"
#include "storage/crc32c.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace chroniclepulse;
using namespace chroniclepulse::test;

namespace {

int run_producer(const std::string& queue_dir,
                 uint32_t producer_id_base,
                 size_t num_threads,
                 size_t msgs_per_thread,
                 uint64_t seed,
                 uint64_t seg_size,
                 const std::string& ledger_prefix) {
    QueueConfig cfg;
    cfg.segment_size = seg_size;
    cfg.max_message_size = 2048;
    cfg.index_spacing = 32;
    cfg.open_mode = OpenMode::CreateOrOpen;

    auto q_res = Queue::open(queue_dir, cfg);
    if (!q_res) {
        std::cerr << "producer open failed: " << q_res.status().to_string() << "\n";
        return 10;
    }
    auto& q = q_res.value();

    std::atomic<int> err{0};
    std::vector<std::thread> threads;
    for (size_t t = 0; t < num_threads; ++t) {
        threads.emplace_back([&, t]() {
            const uint32_t pid = producer_id_base + static_cast<uint32_t>(t);
            auto app_res = q.create_appender();
            if (!app_res) {
                std::cerr << "create_appender failed: " << app_res.status().to_string() << "\n";
                err.store(11);
                return;
            }
            auto& app = app_res.value();
            std::vector<ProducedLedgerEntry> ledger;
            ledger.reserve(msgs_per_thread);
            std::mt19937_64 rng(seed ^ (uint64_t{pid} * 0x9E3779B97F4A7C15ULL));

            for (size_t i = 0; i < msgs_per_thread; ++i) {
                size_t len = (i % 41 == 0) ? 0 : static_cast<size_t>(1 + (rng() % 320));
                auto payload = generate_test_payload({pid, i, seed, len});
                uint32_t crc = detail::crc32c(payload.data(), payload.size());
                auto s = app.append(ByteSpan(payload));
                if (!s) {
                    std::cerr << "append failed: " << s.status().to_string() << "\n";
                    err.store(12);
                    return;
                }
                ledger.push_back(ProducedLedgerEntry{
                    s.value(), pid, i, static_cast<uint32_t>(len), crc});
            }

            std::string path = ledger_prefix + "_p" + std::to_string(pid) + ".bin";
            std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
            if (!ofs) {
                err.store(13);
                return;
            }
            ofs.write(reinterpret_cast<const char*>(ledger.data()),
                      static_cast<std::streamsize>(ledger.size() * sizeof(ProducedLedgerEntry)));
            ofs.flush();
            if (!ofs) {
                err.store(14);
            }
        });
    }
    for (auto& th : threads) th.join();
    return err.load();
}

int run_consumer(const std::string& queue_dir,
                 uint32_t consumer_id_base,
                 size_t num_threads,
                 size_t expected_total,
                 uint64_t seg_size,
                 const std::string& wait_mode,
                 const std::string& ledger_prefix) {
    QueueConfig cfg;
    cfg.segment_size = seg_size;
    cfg.max_message_size = 2048;
    cfg.index_spacing = 32;
    cfg.open_mode = OpenMode::CreateOrOpen;

    auto q_res = Queue::open(queue_dir, cfg);
    if (!q_res) {
        std::cerr << "consumer open failed: " << q_res.status().to_string() << "\n";
        return 20;
    }
    auto& q = q_res.value();

    std::atomic<int> err{0};
    std::vector<std::thread> threads;
    for (size_t t = 0; t < num_threads; ++t) {
        threads.emplace_back([&, t]() {
            const uint32_t cid = consumer_id_base + static_cast<uint32_t>(t);
            auto opt = SubscribeOptions::Anonymous(StartPosition::Earliest());
            if (wait_mode == "spin") opt.wait_strategy.type = WaitStrategyType::BusySpin;
            else if (wait_mode == "futex") opt.wait_strategy.type = WaitStrategyType::Futex;
            else opt.wait_strategy.type = WaitStrategyType::Hybrid;

            auto tail_res = q.subscribe(opt);
            if (!tail_res) {
                std::cerr << "subscribe failed: " << tail_res.status().to_string() << "\n";
                err.store(21);
                return;
            }
            auto& tailer = tail_res.value();
            std::vector<ConsumedLedgerEntry> ledger;
            ledger.reserve(expected_total);

            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(45);
            while (ledger.size() < expected_total) {
                auto v = tailer.poll_wait(std::chrono::milliseconds(50));
                if (v.error_code() == ErrorCode::NoData) {
                    if (std::chrono::steady_clock::now() > deadline) {
                        std::cerr << "consumer " << cid << " timed out at " << ledger.size()
                                  << "/" << expected_total << "\n";
                        err.store(22);
                        return;
                    }
                    continue;
                }
                if (!v) {
                    std::cerr << "consumer " << cid << " poll error: "
                              << v.status().to_string() << "\n";
                    err.store(23);
                    return;
                }
                uint32_t crc = detail::crc32c(v.value().payload().data(), v.value().size());
                ledger.push_back(ConsumedLedgerEntry{
                    v.value().sequence(), static_cast<uint32_t>(v.value().size()), crc});
                v.value().advance();
            }

            std::string path = ledger_prefix + "_c" + std::to_string(cid) + ".bin";
            std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
            if (!ofs) {
                err.store(24);
                return;
            }
            ofs.write(reinterpret_cast<const char*>(ledger.data()),
                      static_cast<std::streamsize>(ledger.size() * sizeof(ConsumedLedgerEntry)));
            ofs.flush();
            if (!ofs) {
                err.store(25);
            }
        });
    }
    for (auto& th : threads) th.join();
    return err.load();
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 9) {
        std::cerr << "usage: m4_ipc_worker <producer|consumer> ...\n";
        return 1;
    }
    std::string role = argv[1];
    if (role == "producer") {
        return run_producer(argv[2], static_cast<uint32_t>(std::stoul(argv[3])),
                            std::stoull(argv[4]), std::stoull(argv[5]),
                            std::stoull(argv[6]), std::stoull(argv[7]), argv[8]);
    }
    if (role == "consumer") {
        return run_consumer(argv[2], static_cast<uint32_t>(std::stoul(argv[3])),
                            std::stoull(argv[4]), std::stoull(argv[5]),
                            std::stoull(argv[6]), argv[7], argv[8]);
    }
    return 2;
}
