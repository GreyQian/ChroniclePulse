#include "chroniclepulse/chroniclepulse.hpp"

#include <filesystem>
#include <iostream>
#include <string>

int main() {
    auto dir = std::filesystem::temp_directory_path() / "cp_example_named_replay";
    std::filesystem::remove_all(dir);

    chroniclepulse::QueueConfig cfg;
    cfg.segment_size = 65536;
    cfg.max_message_size = 1024;

    {
        auto q = chroniclepulse::Queue::open(dir, cfg).value();
        auto app = q.create_appender().value();
        for (int i = 0; i < 6; ++i) {
            (void)app.append("event-" + std::to_string(i));
        }

        auto audit = q.subscribe(chroniclepulse::SubscribeOptions::Named("audit")).value();
        for (int i = 0; i < 3; ++i) {
            auto v = audit.poll().value();
            std::cout << "[audit session 1] seq=" << v.sequence()
                      << " " << v.payload_as_string() << "\n";
            v.advance();
        }
        (void)audit.checkpoint();
    }

    // Reopen: named "audit" resumes at 3 while an anonymous reader replays from 0 without affecting "audit".
    {
        cfg.open_mode = chroniclepulse::OpenMode::OpenExisting;
        auto q = chroniclepulse::Queue::open(dir, cfg).value();
        auto audit = q.subscribe(chroniclepulse::SubscribeOptions::Named("audit")).value();
        auto replay = q.subscribe(chroniclepulse::SubscribeOptions::Anonymous(
            chroniclepulse::StartPosition::AtSequence(0))).value();

        while (auto v = audit.poll()) {
            std::cout << "[audit session 2] seq=" << v.value().sequence()
                      << " " << v.value().payload_as_string() << "\n";
            v.value().advance();
        }
        (void)audit.checkpoint();

        int replayed = 0;
        while (auto v = replay.poll()) {
            v.value().advance();
            ++replayed;
        }
        std::cout << "[anonymous replay] replayed=" << replayed
                  << " (audit saved=" << audit.last_checkpointed_sequence().value() << ")\n";
    }

    std::filesystem::remove_all(dir);
    return 0;
}
