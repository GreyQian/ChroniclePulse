#include "storage/filesystem.hpp"
#include "recovery/fault_injection.hpp"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <pthread.h>
#include <random>
#include <sys/random.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

namespace chroniclepulse::detail {

void UniqueFd::reset(int new_fd) noexcept {
    if (fd_ >= 0) {
        ::close(fd_);
    }
    fd_ = new_fd;
}

ErrorCode errno_to_error_code(int err) noexcept {
    switch (err) {
        case ENOENT:
            return ErrorCode::NotFound;
        case EEXIST:
            return ErrorCode::AlreadyExists;
        case EACCES:
        case EPERM:
        case EROFS:
            return ErrorCode::PermissionDenied;
        case ENOSPC:
        case EDQUOT:
        case EFBIG:
            return ErrorCode::NoSpace;
        case EINVAL:
            return ErrorCode::InvalidArgument;
        default:
            return ErrorCode::IoError;
    }
}

Result<UniqueFd> open_cloexec(const std::filesystem::path& path, int flags, mode_t mode) {
    int fd = -1;
    do {
        fd = ::open(path.c_str(), flags | O_CLOEXEC, mode);
    } while (fd < 0 && errno == EINTR);

    if (fd < 0) {
        int err = errno;
        return Status::Error(errno_to_error_code(err),
                             "open failed for " + path.string(), err);
    }
    return UniqueFd(fd);
}

Status write_all(int fd, const void* data, size_t len) {
    const auto* ptr = static_cast<const uint8_t*>(data);
    size_t remaining = len;
    while (remaining > 0) {
        ssize_t n = ::write(fd, ptr, remaining);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            int err = errno;
            return Status::Error(errno_to_error_code(err), "write failed", err);
        }
        if (n == 0) {
            return Status::Error(ErrorCode::IoError, "short write returned 0");
        }
        ptr += static_cast<size_t>(n);
        remaining -= static_cast<size_t>(n);
    }
    return Status::Ok();
}

Status pwrite_all(int fd, const void* data, size_t len, uint64_t offset) {
    const auto* ptr = static_cast<const uint8_t*>(data);
    size_t remaining = len;
    uint64_t pos = offset;
    while (remaining > 0) {
        ssize_t n = ::pwrite(fd, ptr, remaining, static_cast<off_t>(pos));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            int err = errno;
            return Status::Error(errno_to_error_code(err), "pwrite failed", err);
        }
        if (n == 0) {
            return Status::Error(ErrorCode::IoError, "short pwrite returned 0");
        }
        ptr += static_cast<size_t>(n);
        pos += static_cast<uint64_t>(n);
        remaining -= static_cast<size_t>(n);
    }
    return Status::Ok();
}

Status read_all(int fd, void* data, size_t len) {
    auto* ptr = static_cast<uint8_t*>(data);
    size_t remaining = len;
    while (remaining > 0) {
        ssize_t n = ::read(fd, ptr, remaining);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            int err = errno;
            return Status::Error(errno_to_error_code(err), "read failed", err);
        }
        if (n == 0) {
            return Status::Error(ErrorCode::CorruptedData, "unexpected EOF while reading file");
        }
        ptr += static_cast<size_t>(n);
        remaining -= static_cast<size_t>(n);
    }
    return Status::Ok();
}

Status pread_all(int fd, void* data, size_t len, uint64_t offset) {
    auto* ptr = static_cast<uint8_t*>(data);
    size_t remaining = len;
    uint64_t pos = offset;
    while (remaining > 0) {
        ssize_t n = ::pread(fd, ptr, remaining, static_cast<off_t>(pos));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            int err = errno;
            return Status::Error(errno_to_error_code(err), "pread failed", err);
        }
        if (n == 0) {
            return Status::Error(ErrorCode::CorruptedData, "unexpected EOF while preading file");
        }
        ptr += static_cast<size_t>(n);
        pos += static_cast<uint64_t>(n);
        remaining -= static_cast<size_t>(n);
    }
    return Status::Ok();
}

Status fallocate_full(int fd, uint64_t size) {
    CP_FAULT_POINT(StoragePreallocFailNoSpace);

    int rc = 0;
    do {
        rc = ::fallocate(fd, 0, 0, static_cast<off_t>(size));
    } while (rc < 0 && errno == EINTR);

    if (rc == 0) {
        return Status::Ok();
    }
    int err = errno;
    if (err == ENOSPC || err == EDQUOT || err == EFBIG) {
        return Status::Error(ErrorCode::NoSpace, "fallocate failed: insufficient space", err);
    }
    return Status::Error(errno_to_error_code(err), "fallocate failed", err);
}

Status fsync_fd(int fd) {
    int rc = 0;
    do {
        rc = ::fsync(fd);
    } while (rc < 0 && errno == EINTR);
    if (rc < 0) {
        int err = errno;
        return Status::Error(errno_to_error_code(err), "fsync failed", err);
    }
    return Status::Ok();
}

Status fdatasync_fd(int fd) {
    int rc = 0;
    do {
        rc = ::fdatasync(fd);
    } while (rc < 0 && errno == EINTR);
    if (rc < 0) {
        int err = errno;
        return Status::Error(errno_to_error_code(err), "fdatasync failed", err);
    }
    return Status::Ok();
}

Status fsync_dir(const std::filesystem::path& dir) {
    auto fd_res = open_cloexec(dir, O_RDONLY | O_DIRECTORY);
    if (!fd_res) {
        return fd_res.status();
    }
    return fsync_fd(fd_res.value().get());
}

Result<uint64_t> file_size_fd(int fd) {
    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        int err = errno;
        return Status::Error(errno_to_error_code(err), "fstat failed", err);
    }
    if (st.st_size < 0) {
        return Status::Error(ErrorCode::CorruptedData, "negative file size");
    }
    return static_cast<uint64_t>(st.st_size);
}

Status create_directory_if_missing(const std::filesystem::path& dir) {
    std::error_code ec;
    if (std::filesystem::exists(dir, ec)) {
        if (!std::filesystem::is_directory(dir, ec)) {
            return Status::Error(ErrorCode::InvalidArgument,
                                 "path exists but is not a directory: " + dir.string());
        }
        return Status::Ok();
    }
    if (!std::filesystem::create_directories(dir, ec) && ec) {
        std::error_code ec2;
        if (std::filesystem::is_directory(dir, ec2)) {
            return Status::Ok();
        }
        return Status::Error(errno_to_error_code(ec.value()),
                             "create_directories failed for " + dir.string(),
                             ec.value());
    }
    return Status::Ok();
}

QueueId generate_queue_id() {
    QueueId id{};
    ssize_t n = ::getrandom(id.bytes.data(), id.bytes.size(), 0);
    if (n != static_cast<ssize_t>(id.bytes.size())) {
        std::random_device rd;
        for (auto& b : id.bytes) {
            b = static_cast<uint8_t>(rd() & 0xFFU);
        }
    }
    // RFC 4122 version 4 variant markers
    id.bytes[6] = static_cast<uint8_t>((id.bytes[6] & 0x0FU) | 0x40U);
    id.bytes[8] = static_cast<uint8_t>((id.bytes[8] & 0x3FU) | 0x80U);
    return id;
}

namespace {

std::atomic<int32_t> g_cached_pid{0};
std::once_flag g_pid_atfork_once;

void reset_cached_pid_after_fork() noexcept {
    g_cached_pid.store(0, std::memory_order_relaxed);
}

}  // namespace

int32_t cached_pid() noexcept {
    int32_t pid = g_cached_pid.load(std::memory_order_relaxed);
    if (pid > 0) [[likely]] {
        return pid;
    }
    std::call_once(g_pid_atfork_once, []() {
        (void)::pthread_atfork(nullptr, nullptr, &reset_cached_pid_after_fork);
    });
    pid = static_cast<int32_t>(::getpid());
    g_cached_pid.store(pid, std::memory_order_relaxed);
    return pid;
}

uint64_t now_realtime_ns() noexcept {
    struct timespec ts{};
    ::clock_gettime(CLOCK_REALTIME, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
           static_cast<uint64_t>(ts.tv_nsec);
}

uint64_t now_monotonic_ns() noexcept {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
           static_cast<uint64_t>(ts.tv_nsec);
}

std::string segment_filename(SegmentId id) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "seg_%010llu.cpq", static_cast<unsigned long long>(id));
    return std::string(buf);
}

std::string index_filename(SegmentId id) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "seg_%010llu.idx", static_cast<unsigned long long>(id));
    return std::string(buf);
}

bool validate_subscription_name(std::string_view name) noexcept {
    if (name.empty() || name.size() > 64) {
        return false;
    }
    if (name == "." || name == "..") {
        return false;
    }
    for (char c : name) {
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

std::string checkpoint_filename(std::string_view name) {
    return std::string(name) + ".ckpt";
}

std::string subscription_lock_filename(std::string_view name) {
    return std::string(name) + ".lock";
}

}  // namespace chroniclepulse::detail
