#include "chroniclepulse/chroniclepulse.hpp"

#include <filesystem>
#include <iostream>
#include <string>

int main() {
    auto dir = std::filesystem::temp_directory_path() / "cp_example_basic";
    std::filesystem::remove_all(dir);

    chroniclepulse::QueueConfig cfg;
    cfg.segment_size = 1024ULL * 1024ULL;
    cfg.max_message_size = 4096;

    auto q_res = chroniclepulse::Queue::open(dir, cfg);
    if (!q_res) {
        std::cerr << "open failed: " << q_res.status().to_string() << "\n";
        return 1;
    }
    auto& queue = q_res.value();

    auto app = queue.create_appender().value();
    auto tailer = queue.subscribe().value();

    for (int i = 0; i < 5; ++i) {
        std::string msg = "hello-chroniclepulse-" + std::to_string(i);
        auto seq = app.append(msg);
        if (!seq) {
            std::cerr << "append failed: " << seq.status().to_string() << "\n";
            return 2;
        }
        std::cout << "Published seq=" << seq.value() << " payload=" << msg << "\n";
    }

    while (true) {
        auto view = tailer.poll();
        if (view.error_code() == chroniclepulse::ErrorCode::NoData) {
            break;
        }
        if (!view) {
            std::cerr << "poll failed: " << view.status().to_string() << "\n";
            return 3;
        }
        std::cout << "Consumed  seq=" << view.value().sequence()
                  << " payload=" << view.value().payload_as_string() << "\n";
        view.value().advance();
    }

    queue.close();
    std::filesystem::remove_all(dir);
    return 0;
}
