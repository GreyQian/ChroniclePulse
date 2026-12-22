#pragma once

#include "chroniclepulse/types.hpp"

#include <cstdint>
#include <filesystem>
#include <string>

namespace chroniclepulse {

struct FilesystemProbeResult {
    bool supported = false;
    bool is_local = false;
    bool is_tmpfs = false;
    uint64_t fs_magic = 0;
    std::string fs_name;
    std::string reason;
};

struct PlatformProbeResult {
    bool supported = false;
    bool is_linux = false;
    bool is_64bit = false;
    bool is_little_endian = false;
    bool atomic64_always_lock_free = false;
    bool mmap_shared_supported = false;
    bool fallocate_supported = false;
    bool flock_supported = false;
    bool pshared_robust_mutex_supported = false;
    bool monotonic_clock_supported = false;
    bool sse42_crc32c_hw = false;
    long page_size = 0;
    FilesystemProbeResult filesystem{};
    std::string summary;
};

// Probe filesystem type for a given directory (or nearest existing parent).
[[nodiscard]] Result<FilesystemProbeResult> probe_filesystem(
    const std::filesystem::path& path,
    bool allow_tmpfs = true);

// Probe Linux OS, CPU atomic, mmap, fallocate, flock, robust pshared mutex, and clock capabilities
// inside the provided probe directory (which must be writable).
[[nodiscard]] Result<PlatformProbeResult> probe_platform(
    const std::filesystem::path& probe_dir,
    bool allow_tmpfs = true);

// Check whether a given Linux statfs f_type magic belongs to an allowed local filesystem.
[[nodiscard]] FilesystemProbeResult classify_filesystem_magic(uint64_t fs_magic,
                                                              bool allow_tmpfs = true);

}  // namespace chroniclepulse
