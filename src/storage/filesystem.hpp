#pragma once

#include "chroniclepulse/types.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace chroniclepulse::detail {

class UniqueFd {
public:
    UniqueFd() noexcept = default;
    explicit UniqueFd(int fd) noexcept : fd_(fd) {}
    UniqueFd(UniqueFd&& other) noexcept : fd_(other.fd_) { other.fd_ = -1; }
    UniqueFd& operator=(UniqueFd&& other) noexcept {
        if (this != &other) {
            reset();
            fd_ = other.fd_;
            other.fd_ = -1;
        }
        return *this;
    }
    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;
    ~UniqueFd() { reset(); }

    void reset(int new_fd = -1) noexcept;
    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }
    [[nodiscard]] int release() noexcept {
        int out = fd_;
        fd_ = -1;
        return out;
    }

private:
    int fd_ = -1;
};

[[nodiscard]] ErrorCode errno_to_error_code(int err) noexcept;
[[nodiscard]] Result<UniqueFd> open_cloexec(const std::filesystem::path& path,
                                            int flags,
                                            mode_t mode = 0644);
[[nodiscard]] Status write_all(int fd, const void* data, size_t len);
[[nodiscard]] Status pwrite_all(int fd, const void* data, size_t len, uint64_t offset);
[[nodiscard]] Status read_all(int fd, void* data, size_t len);
[[nodiscard]] Status pread_all(int fd, void* data, size_t len, uint64_t offset);
[[nodiscard]] Status fallocate_full(int fd, uint64_t size);
[[nodiscard]] Status fsync_fd(int fd);
[[nodiscard]] Status fdatasync_fd(int fd);
[[nodiscard]] Status fsync_dir(const std::filesystem::path& dir);
[[nodiscard]] Result<uint64_t> file_size_fd(int fd);
[[nodiscard]] Status create_directory_if_missing(const std::filesystem::path& dir);
[[nodiscard]] QueueId generate_queue_id();
[[nodiscard]] int32_t cached_pid() noexcept;
[[nodiscard]] uint64_t now_realtime_ns() noexcept;
[[nodiscard]] uint64_t now_monotonic_ns() noexcept;

[[nodiscard]] std::string segment_filename(SegmentId id);
[[nodiscard]] std::string index_filename(SegmentId id);
[[nodiscard]] bool validate_subscription_name(std::string_view name) noexcept;
[[nodiscard]] std::string checkpoint_filename(std::string_view name);
[[nodiscard]] std::string subscription_lock_filename(std::string_view name);

}  // namespace chroniclepulse::detail
