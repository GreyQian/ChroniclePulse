#include "chroniclepulse/chroniclepulse.hpp"
#include "recovery/fault_injection.hpp"

#include <csignal>
#include <fcntl.h>
#include <iostream>
#include <string>
#include <unistd.h>

using namespace chroniclepulse;

namespace {

void write_signal(const std::string& path) {
    if (path.empty()) return;
    int fd = ::open(path.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0644);
    if (fd >= 0) {
        ssize_t n = ::write(fd, "OK\n", 3);
        (void)n;
        ::close(fd);
    }
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 6) {
        std::cerr << "usage: x02_ckpt_worker <mode> <queue_dir> <sub_name> <signal_file> <advance_count>\n";
        return 1;
    }

    std::string mode = argv[1];
    std::string qdir = argv[2];
    std::string sub_name = argv[3];
    std::string sig_file = argv[4];
    size_t advance_count = std::stoull(argv[5]);

    QueueConfig cfg;
    cfg.segment_size = 65536;
    cfg.max_message_size = 2048;
    cfg.index_spacing = 8;
    cfg.open_mode = OpenMode::OpenExisting;

    auto q_res = Queue::open(qdir, cfg);
    if (!q_res) {
        std::cerr << "worker open failed: " << q_res.status().to_string() << "\n";
        return 10;
    }

    auto sub_res = q_res.value().subscribe(SubscribeOptions::Named(sub_name));
    if (!sub_res) {
        if (sub_res.error_code() == ErrorCode::SubscriptionBusy) {
            return 42;  // Explicit return code for cross-process contention test
        }
        std::cerr << "worker subscribe failed: " << sub_res.status().to_string() << "\n";
        return 11;
    }
    auto& tailer = sub_res.value();

    if (mode == "hold_lock_until_killed") {
        write_signal(sig_file);
        while (true) {
            ::pause();
        }
    }

    if (mode == "crash_before_advance") {
        auto v = tailer.poll();
        if (!v) return 20;
        write_signal(sig_file);
        ::raise(SIGKILL);
        return 21;
    }

    // Advance requested number of records
    for (size_t i = 0; i < advance_count; ++i) {
        auto v = tailer.poll();
        if (!v) {
            std::cerr << "worker poll failed at " << i << ": " << v.status().to_string() << "\n";
            return 22;
        }
        v.value().advance();
    }

    if (mode == "crash_after_advance_before_ckpt") {
        write_signal(sig_file);
        ::raise(SIGKILL);
        return 23;
    }

    if (mode == "crash_partial_write" || mode == "crash_before_rename" ||
        mode == "crash_after_rename") {
        fault::FaultPoint fp = fault::FaultPoint::CkptPartialWrite;
        if (mode == "crash_before_rename") fp = fault::FaultPoint::CkptBeforeRename;
        if (mode == "crash_after_rename") fp = fault::FaultPoint::CkptAfterRenameBeforeDirSync;

        fault::set_fault_handler(fp, [&]() -> Status {
            write_signal(sig_file);
            ::raise(SIGKILL);
            return Status::Ok();
        });
        (void)tailer.checkpoint();
        return 24;
    }

    if (mode == "crash_after_ckpt_ok") {
        auto st = tailer.checkpoint();
        if (!st.ok()) {
            std::cerr << "checkpoint failed: " << st.to_string() << "\n";
            return 25;
        }
        write_signal(sig_file);
        ::raise(SIGKILL);
        return 26;
    }

    return 2;
}
