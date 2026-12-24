#include "chroniclepulse/chroniclepulse.hpp"
#include "core/record_format.hpp"
#include "recovery/fault_injection.hpp"
#include "storage/crc32c.hpp"

#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <string>
#include <unistd.h>
#include <vector>

using namespace chroniclepulse;

namespace {

void write_ready_signal(const std::string& signal_file) {
    if (signal_file.empty()) {
        return;
    }
    int fd = ::open(signal_file.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0644);
    if (fd >= 0) {
        const char* ok = "READY\n";
        ssize_t written = ::write(fd, ok, 6);
        (void)written;
        ::close(fd);
    }
}

bool parse_fault_point(const std::string& name, fault::FaultPoint& out) {
    if (name == "WriteStart") { out = fault::FaultPoint::WriteStart; return true; }
    if (name == "WriteHalfPayload") { out = fault::FaultPoint::WriteHalfPayload; return true; }
    if (name == "WriteBeforeCommit") { out = fault::FaultPoint::WriteBeforeCommit; return true; }
    if (name == "WriteAfterCommitBeforeHint") { out = fault::FaultPoint::WriteAfterCommitBeforeHint; return true; }
    if (name == "WriteAfterHintBeforeReturn") { out = fault::FaultPoint::WriteAfterHintBeforeReturn; return true; }
    if (name == "RollAfterCandidateCreated") { out = fault::FaultPoint::RollAfterCandidateCreated; return true; }
    if (name == "RollAfterRenameBeforeSeal") { out = fault::FaultPoint::RollAfterRenameBeforeSeal; return true; }
    if (name == "RollAfterSealBeforeHint") { out = fault::FaultPoint::RollAfterSealBeforeHint; return true; }
    if (name == "RollAfterFirstRecordInNewSeg") { out = fault::FaultPoint::RollAfterFirstRecordInNewSeg; return true; }
    if (name == "RecoveryMidRepair") { out = fault::FaultPoint::RecoveryMidRepair; return true; }
    return false;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 6) {
        std::cerr << "usage: x01_fault_worker <mode> <queue_dir> <seg_size> <signal_file> <arg>\n";
        return 1;
    }

    std::string mode = argv[1];
    std::string queue_dir = argv[2];
    uint64_t seg_size = std::stoull(argv[3]);
    std::string signal_file = argv[4];
    std::string arg = argv[5];

    QueueConfig cfg;
    cfg.segment_size = seg_size;
    cfg.max_message_size = 4096;
    cfg.index_spacing = 8;
    cfg.open_mode = OpenMode::OpenExisting;

    auto q_res = Queue::open(queue_dir, cfg);
    if (!q_res) {
        std::cerr << "fault worker open failed: " << q_res.status().to_string() << "\n";
        return 10;
    }
    auto app_res = q_res.value().create_appender();
    if (!app_res) {
        std::cerr << "fault worker appender failed: " << app_res.status().to_string() << "\n";
        return 11;
    }

    if (mode == "pause_at_fault") {
        fault::FaultPoint fp{};
        if (!parse_fault_point(arg, fp)) {
            return 12;
        }
        size_t payload_len = (argc >= 7) ? std::stoull(argv[6]) : 128;
        std::string payload(payload_len, 'X');
        if (payload_len >= 16) {
            std::memcpy(payload.data(), "FAULT_PAYLOAD_01", 16);
        }

        fault::set_fault_handler(fp, [&]() -> Status {
            write_ready_signal(signal_file);
            // Pause indefinitely so supervisor can inspect readers and deliver SIGKILL!
            while (true) {
                ::pause();
            }
            return Status::Ok();
        });

        auto res = app_res.value().append(payload);
        // Should never reach here because supervisor kills process while paused!
        std::cerr << "unexpectedly completed without SIGKILL: "
                  << (res.ok() ? std::to_string(res.value()) : res.status().to_string()) << "\n";
        return 13;
    }

    if (mode == "self_kill_at_fault") {
        fault::FaultPoint fp{};
        if (!parse_fault_point(arg, fp)) {
            return 14;
        }
        size_t payload_len = (argc >= 7) ? std::stoull(argv[6]) : 128;
        std::string payload(payload_len, 'Y');
        fault::set_fault_handler(fp, [&]() -> Status {
            write_ready_signal(signal_file);
            ::raise(SIGKILL);
            return Status::Ok();
        });
        (void)app_res.value().append(payload);
        return 15;
    }

    if (mode == "reserve_ghost_and_kill") {
        Sequence fake_next_seq = std::stoull(arg);
        auto rsv_res = app_res.value().reserve(256);
        if (!rsv_res) {
            return 20;
        }
        auto& rsv = rsv_res.value();

        // Plant a cryptographically valid forged Committed RecordHeader at payload offset +8!
        const char* ghost_payload = "GHOST!!";
        const size_t ghost_len = 7;
        const uint32_t ghost_pcrc = detail::crc32c(ghost_payload, ghost_len);
        const uint64_t ghost_word =
            detail::make_state_word(detail::RecordState::Committed,
                                    detail::kRecordFlagHasCrc32c, ghost_len);
        detail::RecordHeader forged{};
        forged.state_word = ghost_word;
        forged.sequence = fake_next_seq;
        forged.payload_crc32c = ghost_pcrc;
        forged.aux = 0;
        forged.header_crc32c = detail::compute_record_header_crc(
            ghost_word, forged.sequence, forged.payload_crc32c, forged.aux);

        std::memset(rsv.buffer().data(), 0, rsv.buffer().size());
        std::memcpy(rsv.buffer().data() + 8, &forged, sizeof(forged));
        std::memcpy(rsv.buffer().data() + 8 + sizeof(forged), ghost_payload, ghost_len);

        write_ready_signal(signal_file);
        ::raise(SIGKILL);
        return 21;
    }

    return 2;
}
