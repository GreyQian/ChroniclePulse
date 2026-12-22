#include "chroniclepulse/chroniclepulse.hpp"
#include "storage/crc32c.hpp"
#include "framework/test_framework.hpp"

#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace chroniclepulse;
using namespace chroniclepulse::test;

namespace {

struct SharedIpcProbe {
    alignas(64) pthread_mutex_t mutex;
    alignas(64) uint64_t parent_vaddr;
    alignas(64) uint64_t child_vaddr;
    alignas(64) uint64_t child_ready;
    alignas(64) uint64_t state_word;
    alignas(64) uint64_t payload_seq;
    alignas(64) uint64_t payload_checksum;
    alignas(64) uint64_t ack_word;
    alignas(64) uint64_t robust_state;
};

}  // namespace

CP_TEST(F01_PlatformProbeLocalFs) {
    TempDir dir("f01_probe");
    auto res = probe_platform(dir.path(), true);
    CP_REQUIRE_OK(res);
    const auto& p = res.value();
    CP_REQUIRE(p.supported);
    CP_REQUIRE(p.is_linux);
    CP_REQUIRE(p.is_64bit);
    CP_REQUIRE(p.is_little_endian);
    CP_REQUIRE(p.atomic64_always_lock_free);
    CP_REQUIRE(p.mmap_shared_supported);
    CP_REQUIRE(p.fallocate_supported);
    CP_REQUIRE(p.flock_supported);
    CP_REQUIRE(p.pshared_robust_mutex_supported);
    CP_REQUIRE(p.monotonic_clock_supported);
    CP_REQUIRE_EQ(p.page_size, 4096);
    CP_REQUIRE(p.filesystem.supported);
}

CP_TEST(F01_FilesystemClassificationRejectsRemoteFs) {
    // Supported local filesystems
    CP_REQUIRE(classify_filesystem_magic(0xEF53ULL, true).supported);      // ext4
    CP_REQUIRE(classify_filesystem_magic(0x58465342ULL, true).supported);  // xfs
    CP_REQUIRE(classify_filesystem_magic(0x9123683EULL, true).supported);  // btrfs
    CP_REQUIRE(classify_filesystem_magic(0x01021994ULL, true).supported);  // tmpfs allowed

    // Rejected tmpfs when disallowed
    CP_REQUIRE(!classify_filesystem_magic(0x01021994ULL, false).supported);

    // Explicitly rejected remote/unverified filesystems
    CP_REQUIRE(!classify_filesystem_magic(0x6969ULL, true).supported);      // NFS
    CP_REQUIRE(!classify_filesystem_magic(0xFF534D42ULL, true).supported);  // CIFS
    CP_REQUIRE(!classify_filesystem_magic(0xFE534D42ULL, true).supported);  // SMB2
    CP_REQUIRE(!classify_filesystem_magic(0x65735546ULL, true).supported);  // FUSE
    CP_REQUIRE(!classify_filesystem_magic(0x00C36400ULL, true).supported);  // CephFS
    CP_REQUIRE(!classify_filesystem_magic(0x12345678ULL, true).supported);  // Unknown
}

CP_TEST(F01_PermissionDeniedDoesNotModifyDir) {
    TempDir dir("f01_perm");
    auto sentinel = dir.path() / "existing.txt";
    {
        int fd = ::open(sentinel.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
        CP_REQUIRE(fd >= 0);
        const char* msg = "untouched";
        CP_REQUIRE(::write(fd, msg, 9) == 9);
        ::close(fd);
    }
    // Remove write permission on directory (skip if running as root)
    if (::geteuid() != 0) {
        CP_REQUIRE(::chmod(dir.path().c_str(), 0555) == 0);
        auto res = probe_platform(dir.path(), true);
        CP_REQUIRE_ERR(res, ErrorCode::PermissionDenied);
        CP_REQUIRE(::chmod(dir.path().c_str(), 0755) == 0);
    }
    // Verify existing file was completely untouched
    CP_REQUIRE(std::filesystem::exists(sentinel));
    CP_REQUIRE_EQ(std::filesystem::file_size(sentinel), 9U);
}

CP_TEST(F01_Crc32cHardwareMatchesSoftwareAndStandardVector) {
    const char* vec = "123456789";
    constexpr uint32_t kExpected = 0xE3069283U;
    CP_REQUIRE_EQ(detail::crc32c_software(vec, 9), kExpected);
    CP_REQUIRE_EQ(detail::crc32c(vec, 9), kExpected);

    std::mt19937_64 rng(global_seed());
    std::vector<uint8_t> buf(4096);
    for (auto& b : buf) {
        b = static_cast<uint8_t>(rng() & 0xFFU);
    }

    // Test various offsets (unaligned & aligned) and lengths
    for (size_t off = 0; off < 16; ++off) {
        for (size_t len : {size_t{0}, size_t{1}, size_t{3}, size_t{7}, size_t{8},
                           size_t{9}, size_t{15}, size_t{31}, size_t{64},
                           size_t{255}, size_t{1023}, size_t{4000}}) {
            uint32_t sw = detail::crc32c_software(buf.data() + off, len);
            uint32_t hw = detail::crc32c(buf.data() + off, len);
            CP_REQUIRE_EQ(hw, sw);
        }
    }
}

CP_TEST(F01_CrossProcessAtomicDistinctVirtualAddresses) {
    TempDir dir("f01_ipc_atomic");
    auto shm_path = dir.path() / "probe.shm";
    int fd = ::open(shm_path.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    CP_REQUIRE(fd >= 0);
    CP_REQUIRE(::fallocate(fd, 0, 0, 4096) == 0);

    void* base = ::mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ::close(fd);
    CP_REQUIRE(base != MAP_FAILED);

    auto* shm = static_cast<SharedIpcProbe*>(base);
    std::memset(shm, 0, sizeof(SharedIpcProbe));
    shm->parent_vaddr = reinterpret_cast<uint64_t>(base);

    constexpr uint64_t kRounds = 50000;
    auto child = spawn_exec(
        CP_F01_WORKER_PATH,
        {"atomic_ipc", shm_path.string(), std::to_string(shm->parent_vaddr),
         std::to_string(kRounds)});

    while (std::atomic_ref<uint64_t>(shm->child_ready).load(std::memory_order_acquire) == 0) {
        ::usleep(100);
    }

    // Verify independent child mapped same backing file at a DIFFERENT virtual address
    CP_REQUIRE(shm->child_vaddr != 0);
    CP_REQUIRE(shm->child_vaddr != shm->parent_vaddr);

    for (uint64_t i = 1; i <= kRounds; ++i) {
        shm->payload_seq = i;
        shm->payload_checksum = (i * 0x9E3779B97F4A7C15ULL) ^ 0xA5A5A5A5ULL;
        std::atomic_ref<uint64_t>(shm->state_word).store(i, std::memory_order_release);
        while (std::atomic_ref<uint64_t>(shm->ack_word).load(std::memory_order_acquire) < i) {
            // Wait for child acknowledgment via RO mapping
        }
    }

    int exit_code = child.wait_exit();
    ::munmap(base, 4096);
    CP_REQUIRE_EQ(exit_code, 0);
}

CP_TEST(F01_CrossProcessRobustMutexOwnerDeadRecovery) {
    TempDir dir("f01_ipc_mutex");
    auto shm_path = dir.path() / "mutex.shm";
    int fd = ::open(shm_path.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    CP_REQUIRE(fd >= 0);
    CP_REQUIRE(::fallocate(fd, 0, 0, 4096) == 0);

    void* base = ::mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ::close(fd);
    CP_REQUIRE(base != MAP_FAILED);

    auto* shm = static_cast<SharedIpcProbe*>(base);
    std::memset(shm, 0, sizeof(SharedIpcProbe));

    pthread_mutexattr_t attr;
    CP_REQUIRE_EQ(::pthread_mutexattr_init(&attr), 0);
    CP_REQUIRE_EQ(::pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED), 0);
    CP_REQUIRE_EQ(::pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST), 0);
    CP_REQUIRE_EQ(::pthread_mutex_init(&shm->mutex, &attr), 0);
    ::pthread_mutexattr_destroy(&attr);

    auto child = spawn_exec(CP_F01_WORKER_PATH, {"robust_mutex_die", shm_path.string()});
    int child_rc = child.wait_exit();
    // Child intentionally raised SIGKILL (128 + 9 = 137) while holding mutex!
    CP_REQUIRE_EQ(child_rc, 128 + SIGKILL);
    CP_REQUIRE_EQ(std::atomic_ref<uint64_t>(shm->child_ready).load(std::memory_order_acquire), 1ULL);
    CP_REQUIRE_EQ(shm->robust_state, 0xDEADBEEFULL);

    // Parent attempts to lock: MUST receive EOWNERDEAD!
    int lock_rc = ::pthread_mutex_lock(&shm->mutex);
    CP_REQUIRE_EQ(lock_rc, EOWNERDEAD);

    // Repair state, mark consistent, unlock, and re-acquire cleanly
    shm->robust_state = 0x12345678ULL;
    CP_REQUIRE_EQ(::pthread_mutex_consistent(&shm->mutex), 0);
    CP_REQUIRE_EQ(::pthread_mutex_unlock(&shm->mutex), 0);

    CP_REQUIRE_EQ(::pthread_mutex_lock(&shm->mutex), 0);
    CP_REQUIRE_EQ(shm->robust_state, 0x12345678ULL);
    CP_REQUIRE_EQ(::pthread_mutex_unlock(&shm->mutex), 0);

    ::pthread_mutex_destroy(&shm->mutex);
    ::munmap(base, 4096);
}

CP_TEST_MAIN()
