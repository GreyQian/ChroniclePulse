#include "checkpoint/checkpoint_store.hpp"
#include "core/record_format.hpp"
#include "recovery/fault_injection.hpp"
#include "storage/filesystem.hpp"

#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace chroniclepulse::detail {

namespace {
std::atomic<uint64_t> g_ckpt_nonce{1};
}

void CheckpointStore::cleanup_temp_files(const std::filesystem::path& subscriptions_dir,
                                         std::string_view name) noexcept {
    const std::string prefix = std::string(name) + ".ckpt.tmp.";
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(subscriptions_dir, ec)) {
        if (!entry.is_regular_file(ec)) {
            continue;
        }
        const std::string fname = entry.path().filename().string();
        if (fname.rfind(prefix, 0) == 0) {
            ::unlink(entry.path().c_str());
        }
    }
}

Result<LoadedCheckpoint> CheckpointStore::load(const std::filesystem::path& subscriptions_dir,
                                               std::string_view name,
                                               const QueueId& expected_queue_id) {
    auto path = subscriptions_dir / checkpoint_filename(name);
    auto fd_res = open_cloexec(path, O_RDONLY);
    if (!fd_res) {
        return fd_res.status();
    }

    auto sz_res = file_size_fd(fd_res.value().get());
    if (!sz_res) {
        return sz_res.status();
    }
    if (sz_res.value() != sizeof(CheckpointFile)) {
        return Status::Error(ErrorCode::CorruptedCheckpoint,
                             "checkpoint file has invalid size: " + path.string());
    }

    CheckpointFile ckpt{};
    auto rd = read_all(fd_res.value().get(), &ckpt, sizeof(ckpt));
    if (!rd.ok()) {
        return Status::Error(ErrorCode::CorruptedCheckpoint,
                             "failed to read checkpoint file: " + rd.to_string());
    }

    if (std::memcmp(ckpt.magic, kCheckpointMagic, sizeof(kCheckpointMagic)) != 0 ||
        ckpt.format_version != kFormatVersion ||
        ckpt.crc32c != compute_checkpoint_crc(ckpt)) {
        return Status::Error(ErrorCode::CorruptedCheckpoint,
                             "checkpoint magic/version/CRC mismatch: " + path.string());
    }

    if (std::memcmp(ckpt.queue_id, expected_queue_id.bytes.data(), 16) != 0) {
        return Status::Error(ErrorCode::QueueIdMismatch,
                             "checkpoint belongs to a different queue_id: " + path.string());
    }

    if (ckpt.name_len != name.size() || ckpt.name_len > sizeof(ckpt.name) ||
        std::memcmp(ckpt.name, name.data(), ckpt.name_len) != 0) {
        return Status::Error(ErrorCode::CorruptedCheckpoint,
                             "checkpoint subscription name mismatch: " + path.string());
    }

    return LoadedCheckpoint{ckpt.next_sequence, ckpt.generation, ckpt.saved_time_ns};
}

Status CheckpointStore::save(const std::filesystem::path& subscriptions_dir,
                             std::string_view name,
                             const QueueId& queue_id,
                             Sequence next_sequence,
                             uint64_t new_generation) {
    if (!validate_subscription_name(name)) {
        return Status::Error(ErrorCode::InvalidArgument, "invalid subscription name");
    }

    CheckpointFile ckpt{};
    std::memcpy(ckpt.magic, kCheckpointMagic, sizeof(kCheckpointMagic));
    ckpt.format_version = kFormatVersion;
    ckpt.name_len = static_cast<uint32_t>(name.size());
    std::memcpy(ckpt.queue_id, queue_id.bytes.data(), 16);
    ckpt.next_sequence = next_sequence;
    ckpt.generation = new_generation;
    ckpt.saved_time_ns = now_realtime_ns();
    std::memcpy(ckpt.name, name.data(), name.size());
    ckpt.reserved = 0;
    ckpt.crc32c = compute_checkpoint_crc(ckpt);

    const uint64_t nonce = g_ckpt_nonce.fetch_add(1, std::memory_order_relaxed);
    auto tmp_path = subscriptions_dir /
                    (std::string(name) + ".ckpt.tmp." + std::to_string(::getpid()) + "." +
                     std::to_string(new_generation) + "." + std::to_string(nonce));
    auto final_path = subscriptions_dir / checkpoint_filename(name);

    {
        auto fd_res = open_cloexec(tmp_path, O_CREAT | O_EXCL | O_WRONLY, 0644);
        if (!fd_res) {
            return fd_res.status();
        }
        int fd = fd_res.value().get();

        // Write in two halves so X02 CkptPartialWrite can deterministically inject mid-write fault!
        const auto* bytes = reinterpret_cast<const uint8_t*>(&ckpt);
        constexpr size_t kHalf = sizeof(CheckpointFile) / 2;
        auto wr1 = write_all(fd, bytes, kHalf);
        if (!wr1.ok()) {
            fd_res.value().reset();
            ::unlink(tmp_path.c_str());
            return wr1;
        }

        {
            auto fp = fault::trigger_fault_point(fault::FaultPoint::CkptPartialWrite);
            if (!fp.ok()) {
                fd_res.value().reset();
                ::unlink(tmp_path.c_str());
                return fp;
            }
        }

        auto wr2 = write_all(fd, bytes + kHalf, sizeof(CheckpointFile) - kHalf);
        if (!wr2.ok()) {
            fd_res.value().reset();
            ::unlink(tmp_path.c_str());
            return wr2;
        }

        auto sync_res = fsync_fd(fd);
        if (!sync_res.ok()) {
            fd_res.value().reset();
            ::unlink(tmp_path.c_str());
            return sync_res;
        }
    }

    {
        auto fp = fault::trigger_fault_point(fault::FaultPoint::CkptBeforeRename);
        if (!fp.ok()) {
            ::unlink(tmp_path.c_str());
            return fp;
        }
    }

    // POSIX atomic replacement
    if (::rename(tmp_path.c_str(), final_path.c_str()) != 0) {
        int err = errno;
        ::unlink(tmp_path.c_str());
        return Status::Error(errno_to_error_code(err),
                             "rename checkpoint failed: " + final_path.string(), err);
    }

    {
        auto fp = fault::trigger_fault_point(fault::FaultPoint::CkptAfterRenameBeforeDirSync);
        if (!fp.ok()) {
            return Status::Error(ErrorCode::OutcomeUnknown,
                                 "checkpoint renamed but fault occurred before directory fsync: " +
                                     fp.to_string(),
                                 fp.sys_errno, OutcomeCertainty::Unknown);
        }
    }

    auto dir_sync = fsync_dir(subscriptions_dir);
    if (!dir_sync.ok()) {
        return Status::Error(ErrorCode::OutcomeUnknown,
                             "checkpoint renamed but directory fsync failed: " +
                                 dir_sync.to_string(),
                             dir_sync.sys_errno, OutcomeCertainty::Unknown);
    }

    return Status::Ok();
}

}  // namespace chroniclepulse::detail
