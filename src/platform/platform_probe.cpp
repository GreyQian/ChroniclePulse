#include "chroniclepulse/platform.hpp"
#include "storage/crc32c.hpp"

#include <atomic>
#include <bit>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <pthread.h>
#include <sstream>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <time.h>
#include <unistd.h>

namespace chroniclepulse {

namespace {

// Linux statfs f_type magic constants (from linux/magic.h)
constexpr uint64_t kExt4SuperMagic = 0xEF53ULL;
constexpr uint64_t kXfsSuperMagic = 0x58465342ULL;
constexpr uint64_t kBtrfsSuperMagic = 0x9123683EULL;
constexpr uint64_t kTmpfsMagic = 0x01021994ULL;
constexpr uint64_t kOverlayFsMagic = 0x794C7630ULL;
constexpr uint64_t kF2fsSuperMagic = 0xF2F52010ULL;
constexpr uint64_t kZfsSuperMagic = 0x2FC12FC1ULL;

// Explicitly known remote / unsupported filesystems
constexpr uint64_t kNfsSuperMagic = 0x6969ULL;
constexpr uint64_t kSmbSuperMagic = 0x517BULL;
constexpr uint64_t kCifsMagicNumber = 0xFF534D42ULL;
constexpr uint64_t kSmb2MagicNumber = 0xFE534D42ULL;
constexpr uint64_t kFuseSuperMagic = 0x65735546ULL;
constexpr uint64_t kCephSuperMagic = 0x00C36400ULL;
constexpr uint64_t kAfsSuperMagic = 0x5346414FULL;
constexpr uint64_t k9pMagic = 0x01021997ULL;

struct ProbeShmLayout {
    alignas(64) pthread_mutex_t mutex;
    alignas(64) uint64_t atomic_word;
    alignas(64) uint64_t payload;
};

}  // namespace

FilesystemProbeResult classify_filesystem_magic(uint64_t fs_magic, bool allow_tmpfs) {
    FilesystemProbeResult res;
    res.fs_magic = fs_magic;

    switch (fs_magic) {
        case kExt4SuperMagic:
            res.supported = true;
            res.is_local = true;
            res.fs_name = "ext2/ext3/ext4";
            res.reason = "supported local POSIX filesystem";
            return res;
        case kXfsSuperMagic:
            res.supported = true;
            res.is_local = true;
            res.fs_name = "xfs";
            res.reason = "supported local POSIX filesystem";
            return res;
        case kBtrfsSuperMagic:
            res.supported = true;
            res.is_local = true;
            res.fs_name = "btrfs";
            res.reason = "supported local POSIX filesystem";
            return res;
        case kF2fsSuperMagic:
            res.supported = true;
            res.is_local = true;
            res.fs_name = "f2fs";
            res.reason = "supported local POSIX filesystem";
            return res;
        case kZfsSuperMagic:
            res.supported = true;
            res.is_local = true;
            res.fs_name = "zfs";
            res.reason = "supported local POSIX filesystem";
            return res;
        case kOverlayFsMagic:
            res.supported = true;
            res.is_local = true;
            res.fs_name = "overlayfs";
            res.reason = "supported local container overlay filesystem";
            return res;
        case kTmpfsMagic:
            res.is_local = true;
            res.is_tmpfs = true;
            res.fs_name = "tmpfs";
            res.supported = allow_tmpfs;
            res.reason = allow_tmpfs
                             ? "supported local in-memory tmpfs (non-durable across reboot)"
                             : "tmpfs rejected by configuration (allow_tmpfs=false)";
            return res;
        case kNfsSuperMagic:
            res.fs_name = "nfs";
            res.reason = "remote NFS filesystem does not provide coherent cross-host MAP_SHARED/flock guarantees";
            return res;
        case kSmbSuperMagic:
        case kCifsMagicNumber:
        case kSmb2MagicNumber:
            res.fs_name = "cifs/smb";
            res.reason = "remote SMB/CIFS filesystem is unsupported";
            return res;
        case kFuseSuperMagic:
            res.fs_name = "fuse";
            res.reason = "unverified FUSE filesystem is unsupported";
            return res;
        case kCephSuperMagic:
            res.fs_name = "cephfs";
            res.reason = "distributed CephFS filesystem is unsupported";
            return res;
        case kAfsSuperMagic:
            res.fs_name = "afs";
            res.reason = "remote AFS filesystem is unsupported";
            return res;
        case k9pMagic:
            res.fs_name = "9p";
            res.reason = "9p virtual/remote filesystem is unsupported";
            return res;
        default: {
            std::ostringstream oss;
            oss << "unknown_0x" << std::hex << fs_magic;
            res.fs_name = oss.str();
            res.reason = "unverified filesystem type rejected by safety policy";
            return res;
        }
    }
}

Result<FilesystemProbeResult> probe_filesystem(const std::filesystem::path& path,
                                               bool allow_tmpfs) {
    std::error_code ec;
    std::filesystem::path target = path;
    while (!target.empty() && !std::filesystem::exists(target, ec)) {
        auto parent = target.parent_path();
        if (parent == target) {
            break;
        }
        target = parent;
    }
    if (target.empty()) {
        target = ".";
    }

    struct statfs st{};
    if (::statfs(target.c_str(), &st) != 0) {
        int err = errno;
        ErrorCode code = (err == EACCES || err == EPERM) ? ErrorCode::PermissionDenied
                         : (err == ENOENT)               ? ErrorCode::NotFound
                                                         : ErrorCode::IoError;
        return Status::Error(code, "statfs failed for " + target.string(), err);
    }

    return classify_filesystem_magic(static_cast<uint64_t>(st.f_type), allow_tmpfs);
}

Result<PlatformProbeResult> probe_platform(const std::filesystem::path& probe_dir,
                                           bool allow_tmpfs) {
    PlatformProbeResult res;
#if defined(__linux__)
    res.is_linux = true;
#else
    res.is_linux = false;
#endif
    res.is_64bit = (sizeof(void*) == 8);
    res.is_little_endian = (std::endian::native == std::endian::little);
    res.atomic64_always_lock_free = std::atomic_ref<uint64_t>::is_always_lock_free;
    res.sse42_crc32c_hw = detail::crc32c_has_hardware_support();
    res.page_size = ::sysconf(_SC_PAGESIZE);

    struct timespec ts{};
    res.monotonic_clock_supported = (::clock_gettime(CLOCK_MONOTONIC, &ts) == 0);

    auto fs_res = probe_filesystem(probe_dir, allow_tmpfs);
    if (!fs_res) {
        return fs_res.status();
    }
    res.filesystem = fs_res.value();

    // Verify probe directory exists and test fallocate, flock, MAP_SHARED, and robust pshared mutex.
    std::error_code ec;
    if (!std::filesystem::exists(probe_dir, ec)) {
        return Status::Error(ErrorCode::NotFound,
                             "probe directory does not exist: " + probe_dir.string());
    }

    std::filesystem::path tmp_path =
        probe_dir / (".cp_probe_" + std::to_string(::getpid()) + "_" +
                     std::to_string(static_cast<uint64_t>(ts.tv_nsec)) + ".tmp");

    int fd = ::open(tmp_path.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) {
        int err = errno;
        ErrorCode code = (err == EACCES || err == EPERM || err == EROFS)
                             ? ErrorCode::PermissionDenied
                             : (err == ENOSPC) ? ErrorCode::NoSpace
                                               : ErrorCode::IoError;
        return Status::Error(code, "failed to create probe file in " + probe_dir.string(), err);
    }

    auto cleanup = [&]() noexcept {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
        ::unlink(tmp_path.c_str());
    };

    // 1. Test flock
    if (::flock(fd, LOCK_EX | LOCK_NB) == 0 && ::flock(fd, LOCK_UN) == 0) {
        res.flock_supported = true;
    }

    // 2. Test fallocate
    constexpr off_t kProbeSize = 4096;
    if (::fallocate(fd, 0, 0, kProbeSize) == 0) {
        res.fallocate_supported = true;
    } else if (::ftruncate(fd, kProbeSize) != 0) {
        int err = errno;
        cleanup();
        return Status::Error(err == ENOSPC ? ErrorCode::NoSpace : ErrorCode::IoError,
                             "failed to size probe file", err);
    }

    // 3. Test dual MAP_SHARED mapping at distinct virtual addresses + atomic_ref release/acquire
    void* map1 = ::mmap(nullptr, kProbeSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    void* map2 = ::mmap(nullptr, kProbeSize, PROT_READ, MAP_SHARED, fd, 0);
    if (map1 != MAP_FAILED && map2 != MAP_FAILED) {
        if (map1 != map2) {
            auto* w = static_cast<ProbeShmLayout*>(map1);
            const auto* r = static_cast<const ProbeShmLayout*>(map2);
            w->payload = 0xCAFEBABE12345678ULL;
            std::atomic_ref<uint64_t>(w->atomic_word).store(1ULL, std::memory_order_release);
            // Read via separate PROT_READ mapping
            uint64_t seen = std::atomic_ref<uint64_t>(
                                const_cast<uint64_t&>(r->atomic_word))
                                .load(std::memory_order_acquire);
            if (seen == 1ULL && r->payload == 0xCAFEBABE12345678ULL) {
                res.mmap_shared_supported = true;
            }
        }

        // 4. Test PTHREAD_PROCESS_SHARED + PTHREAD_MUTEX_ROBUST mutex
        auto* layout = static_cast<ProbeShmLayout*>(map1);
        pthread_mutexattr_t attr;
        if (::pthread_mutexattr_init(&attr) == 0) {
            bool ok = (::pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED) == 0) &&
                      (::pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST) == 0) &&
                      (::pthread_mutex_init(&layout->mutex, &attr) == 0);
            ::pthread_mutexattr_destroy(&attr);
            if (ok) {
                if (::pthread_mutex_lock(&layout->mutex) == 0 &&
                    ::pthread_mutex_unlock(&layout->mutex) == 0) {
                    res.pshared_robust_mutex_supported = true;
                }
                ::pthread_mutex_destroy(&layout->mutex);
            }
        }
    }

    if (map1 != MAP_FAILED) {
        ::munmap(map1, kProbeSize);
    }
    if (map2 != MAP_FAILED) {
        ::munmap(map2, kProbeSize);
    }
    cleanup();

    res.supported = res.is_linux && res.is_64bit && res.is_little_endian &&
                    res.atomic64_always_lock_free && res.mmap_shared_supported &&
                    res.fallocate_supported && res.flock_supported &&
                    res.pshared_robust_mutex_supported && res.monotonic_clock_supported &&
                    res.filesystem.supported && res.page_size == 4096;

    std::ostringstream oss;
    oss << "supported=" << (res.supported ? "yes" : "no")
        << ", fs=" << res.filesystem.fs_name
        << "(" << (res.filesystem.supported ? "ok" : "rejected") << ")"
        << ", page=" << res.page_size
        << ", atomic64_lf=" << res.atomic64_always_lock_free
        << ", mmap_shared=" << res.mmap_shared_supported
        << ", fallocate=" << res.fallocate_supported
        << ", flock=" << res.flock_supported
        << ", robust_pshared_mutex=" << res.pshared_robust_mutex_supported
        << ", crc32c_hw=" << res.sse42_crc32c_hw;
    res.summary = oss.str();

    return res;
}

}  // namespace chroniclepulse
