#include "chroniclepulse/chroniclepulse.hpp"
#include "checkpoint/checkpoint_store.hpp"
#include "storage/filesystem.hpp"

#include <filesystem>
#include <iostream>
#include <string>

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "usage: cp_inspect <queue_dir> [--verify-all]\n";
        return 1;
    }
    std::filesystem::path dir = argv[1];
    bool verify_all = (argc >= 3 && std::string(argv[2]) == "--verify-all");

    chroniclepulse::QueueConfig cfg;
    cfg.open_mode = chroniclepulse::OpenMode::ReadOnly;
    cfg.verify_config_on_open = false;

    auto q_res = chroniclepulse::Queue::open(dir, cfg);
    if (!q_res) {
        std::cerr << "Failed to open queue read-only: " << q_res.status().to_string() << "\n";
        return 2;
    }
    auto& q = q_res.value();
    const auto& eff = q.config();

    std::cout << "ChroniclePulse Queue Inspection\n"
              << "  directory        : " << dir << "\n"
              << "  queue_id         : " << q.queue_id().to_hex() << "\n"
              << "  segment_size     : " << eff.segment_size << " bytes\n"
              << "  max_message_size : " << eff.max_message_size << " bytes\n"
              << "  index_spacing    : " << eff.index_spacing << "\n"
              << "  checksum_mode    : "
              << (eff.checksum_mode == chroniclepulse::ChecksumMode::Crc32c ? "CRC32C" : "None")
              << "\n"
              << "  tail_sequence    : " << q.tail_sequence() << "\n";

    // Inspect named checkpoints
    auto subs_dir = dir / "subscriptions";
    std::error_code ec;
    if (std::filesystem::exists(subs_dir, ec)) {
        std::cout << "  checkpoints:\n";
        for (const auto& entry : std::filesystem::directory_iterator(subs_dir, ec)) {
            auto fname = entry.path().filename().string();
            if (fname.size() > 5 && fname.compare(fname.size() - 5, 5, ".ckpt") == 0) {
                auto name = fname.substr(0, fname.size() - 5);
                auto ck = chroniclepulse::detail::CheckpointStore::load(subs_dir, name, q.queue_id());
                if (ck.ok()) {
                    std::cout << "    - " << name << ": next_seq=" << ck.value().next_sequence
                              << " gen=" << ck.value().generation << "\n";
                } else {
                    std::cout << "    - " << name << ": ERROR (" << ck.status().to_string() << ")\n";
                }
            }
        }
    }

    if (verify_all) {
        auto tail = q.subscribe(chroniclepulse::SubscribeOptions::Anonymous());
        if (!tail) {
            std::cerr << "subscribe failed: " << tail.status().to_string() << "\n";
            return 3;
        }
        uint64_t count = 0;
        uint64_t bytes = 0;
        chroniclepulse::SegmentId max_seg = 0;
        while (true) {
            auto v = tail.value().poll();
            if (v.error_code() == chroniclepulse::ErrorCode::NoData) {
                break;
            }
            if (!v) {
                std::cerr << "Integrity check FAILED at seq=" << count << ": "
                          << v.status().to_string() << "\n";
                return 4;
            }
            bytes += v.value().size();
            if (v.value().segment_id() > max_seg) max_seg = v.value().segment_id();
            v.value().advance();
            ++count;
        }
        std::cout << "  integrity_check  : PASS (" << count << " records, " << bytes
                  << " payload bytes, segments 0.." << max_seg << ")\n";
    }
    return 0;
}
