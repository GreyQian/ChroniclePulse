#include "chroniclepulse/chroniclepulse.hpp"

#include <iostream>
#include <string>

int main(int argc, char** argv) {
    if (argc < 3) {
        std::cerr << "usage: ipc_producer <queue_dir> <count>\n";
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
    auto app = q_res.value().create_appender().value();
    const int count = std::stoi(argv[2]);
    for (int i = 0; i < count; ++i) {
        auto seq = app.append("ipc-msg-" + std::to_string(i));
        if (!seq) {
            std::cerr << "append failed: " << seq.status().to_string() << "\n";
            return 3;
        }
    }
    std::cout << "ipc_producer published " << count << " records (tail="
              << q_res.value().tail_sequence() << ")\n";
    return 0;
}
