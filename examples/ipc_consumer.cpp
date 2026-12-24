#include "chroniclepulse/chroniclepulse.hpp"

#include <chrono>
#include <iostream>
#include <string>

int main(int argc, char** argv) {
    if (argc < 3) {
        std::cerr << "usage: ipc_consumer <queue_dir> <expected_count> [subscription_name]\n";
        return 1;
    }
    chroniclepulse::QueueConfig cfg;
    cfg.segment_size = 1024ULL * 1024ULL;
    cfg.max_message_size = 4096;

    auto q_res = chroniclepulse::Queue::open(argv[1], cfg);
    if (!q_res) {
        std::cerr << "open failed: " << q_res.status().to_string() << "\n";
        return 2;
    }
    auto opts = (argc >= 4)
                    ? chroniclepulse::SubscribeOptions::Named(argv[3])
                    : chroniclepulse::SubscribeOptions::Anonymous();
    opts.wait_strategy.type = chroniclepulse::WaitStrategyType::Hybrid;

    auto tail_res = q_res.value().subscribe(opts);
    if (!tail_res) {
        std::cerr << "subscribe failed: " << tail_res.status().to_string() << "\n";
        return 3;
    }
    auto& tailer = tail_res.value();
    const int expected = std::stoi(argv[2]);
    int got = 0;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (got < expected && std::chrono::steady_clock::now() < deadline) {
        auto v = tailer.poll_wait(std::chrono::milliseconds(50));
        if (v.ok()) {
            v.value().advance();
            ++got;
        }
    }
    if (tailer.is_named()) {
        (void)tailer.checkpoint();
    }
    std::cout << "ipc_consumer received " << got << "/" << expected
              << " records (next_seq=" << tailer.next_sequence() << ")\n";
    return (got == expected) ? 0 : 4;
}
