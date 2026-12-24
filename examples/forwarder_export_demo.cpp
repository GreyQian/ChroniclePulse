// F05 / Cross-host forwarding decoupling demonstration:
// Uses ONLY the public ChroniclePulse Queue & Tailer APIs to export
// (source_queue_id, sequence, payload) frames and checkpoint only after downstream ack.

#include "chroniclepulse/chroniclepulse.hpp"

#include <filesystem>
#include <iostream>
#include <vector>

struct ForwardedFrame {
    chroniclepulse::QueueId source_queue_id;
    chroniclepulse::Sequence sequence;
    std::vector<std::byte> payload;
};

int main() {
    auto dir = std::filesystem::temp_directory_path() / "cp_example_forwarder";
    std::filesystem::remove_all(dir);

    chroniclepulse::QueueConfig cfg;
    cfg.segment_size = 65536;
    cfg.max_message_size = 1024;
    auto q = chroniclepulse::Queue::open(dir, cfg).value();
    auto app = q.create_appender().value();
    for (int i = 0; i < 4; ++i) {
        (void)app.append("market-tick-" + std::to_string(i));
    }

    // Independent forwarder subscribes with a durable named checkpoint.
    auto fwd = q.subscribe(chroniclepulse::SubscribeOptions::Named("cross_host_fwd")).value();
    std::vector<ForwardedFrame> wire_out;

    while (auto view = fwd.poll()) {
        ForwardedFrame frame{
            fwd.queue_id(),
            view.value().sequence(),
            std::vector<std::byte>(view.value().payload().begin(), view.value().payload().end())};
        wire_out.push_back(std::move(frame));
        view.value().advance();
    }

    // Persist checkpoint ONLY after remote receiver acknowledges contiguous prefix!
    auto ckpt_st = fwd.checkpoint();
    if (!ckpt_st.ok()) {
        std::cerr << "checkpoint failed: " << ckpt_st.to_string() << "\n";
        return 1;
    }

    std::cout << "Exported " << wire_out.size() << " frames from queue_id="
              << fwd.queue_id().to_hex()
              << " (acked_next_seq=" << fwd.last_checkpointed_sequence().value() << ")\n";

    q.close();
    std::filesystem::remove_all(dir);
    return 0;
}
