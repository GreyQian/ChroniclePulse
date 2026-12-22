#include "chroniclepulse/chroniclepulse.hpp"

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

int main() {
    auto dir = std::filesystem::temp_directory_path() / "cp_example_mpmc";
    std::filesystem::remove_all(dir);

    chroniclepulse::QueueConfig cfg;
    cfg.segment_size = 256ULL * 1024ULL;
    cfg.max_message_size = 1024;
    cfg.preheater.enabled = true;

    auto queue = chroniclepulse::Queue::open(dir, cfg).value();
    constexpr int kProducers = 2;
    constexpr int kConsumers = 3;
    constexpr int kPerProducer = 500;
    constexpr int kTotal = kProducers * kPerProducer;

    std::vector<std::thread> threads;
    for (int p = 0; p < kProducers; ++p) {
        threads.emplace_back([&, p]() {
            auto app = queue.create_appender().value();
            for (int i = 0; i < kPerProducer; ++i) {
                char buf[64];
                int n = std::snprintf(buf, sizeof(buf), "P%d-msg-%d", p, i);
                (void)app.append(std::string_view(buf, static_cast<size_t>(n)));
            }
        });
    }

    std::atomic<int> consumers_ok{0};
    for (int c = 0; c < kConsumers; ++c) {
        threads.emplace_back([&, c]() {
            auto tailer = queue.subscribe().value();
            int got = 0;
            while (got < kTotal) {
                auto v = tailer.poll_wait(std::chrono::milliseconds(50));
                if (v.ok()) {
                    if (v.value().sequence() != static_cast<chroniclepulse::Sequence>(got)) {
                        std::cerr << "order mismatch on C" << c << "\n";
                        return;
                    }
                    v.value().advance();
                    ++got;
                }
            }
            consumers_ok.fetch_add(1);
        });
    }

    for (auto& th : threads) th.join();
    std::cout << "MPMC broadcast complete: " << kProducers << "P x " << kConsumers
              << "C, each consumer verified " << kTotal << " ordered records ("
              << consumers_ok.load() << "/" << kConsumers << " ok)\n";

    queue.close();
    std::filesystem::remove_all(dir);
    return (consumers_ok.load() == kConsumers) ? 0 : 1;
}
