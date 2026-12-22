#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <pthread.h>
#include <string>
#include <sys/mman.h>
#include <unistd.h>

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

constexpr size_t kShmSize = 4096;

int run_atomic_ipc(const std::string& path, uint64_t parent_vaddr, uint64_t rounds) {
    int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        std::cerr << "worker open failed: " << std::strerror(errno) << "\n";
        return 10;
    }

    // Reserve a guard region first if needed to ensure child_vaddr != parent_vaddr.
    void* decoy = nullptr;
    void* base = ::mmap(nullptr, kShmSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (base == MAP_FAILED) {
        ::close(fd);
        return 11;
    }
    if (reinterpret_cast<uint64_t>(base) == parent_vaddr) {
        decoy = base;
        base = ::mmap(nullptr, kShmSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (base == MAP_FAILED || reinterpret_cast<uint64_t>(base) == parent_vaddr) {
            if (decoy != nullptr) ::munmap(decoy, kShmSize);
            if (base != MAP_FAILED) ::munmap(base, kShmSize);
            ::close(fd);
            return 12;
        }
    }

    // Also test a read-only mapping of the exact same file at a third distinct virtual address.
    void* ro_base = ::mmap(nullptr, kShmSize, PROT_READ, MAP_SHARED, fd, 0);
    if (ro_base == MAP_FAILED) {
        ::munmap(base, kShmSize);
        if (decoy != nullptr) ::munmap(decoy, kShmSize);
        ::close(fd);
        return 13;
    }

    auto* rw = static_cast<SharedIpcProbe*>(base);
    const auto* ro = static_cast<const SharedIpcProbe*>(ro_base);
    rw->child_vaddr = reinterpret_cast<uint64_t>(ro_base);
    std::atomic_ref<uint64_t>(rw->child_ready).store(1ULL, std::memory_order_release);

    for (uint64_t i = 1; i <= rounds; ++i) {
        while (std::atomic_ref<uint64_t>(const_cast<uint64_t&>(ro->state_word))
                   .load(std::memory_order_acquire) < i) {
            // Spin waiting for parent release
        }
        uint64_t seq = ro->payload_seq;
        uint64_t chk = ro->payload_checksum;
        if (seq != i || chk != (i * 0x9E3779B97F4A7C15ULL ^ 0xA5A5A5A5ULL)) {
            std::cerr << "payload mismatch at round " << i << ": seq=" << seq << "\n";
            return 20;
        }
        std::atomic_ref<uint64_t>(rw->ack_word).store(i, std::memory_order_release);
    }

    ::munmap(ro_base, kShmSize);
    ::munmap(base, kShmSize);
    if (decoy != nullptr) ::munmap(decoy, kShmSize);
    ::close(fd);
    return 0;
}

int run_robust_mutex_die(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        return 30;
    }
    void* base = ::mmap(nullptr, kShmSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ::close(fd);
    if (base == MAP_FAILED) {
        return 31;
    }
    auto* shm = static_cast<SharedIpcProbe*>(base);
    int rc = ::pthread_mutex_lock(&shm->mutex);
    if (rc != 0) {
        return 32;
    }
    // Simulate mid-critical-section dirty state then die with SIGKILL while holding mutex.
    shm->robust_state = 0xDEADBEEFULL;
    std::atomic_ref<uint64_t>(shm->child_ready).store(1ULL, std::memory_order_release);
    // Kill self abruptly without unlocking mutex!
    ::raise(SIGKILL);
    return 33;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        return 1;
    }
    std::string mode = argv[1];
    std::string path = argv[2];
    if (mode == "atomic_ipc" && argc >= 5) {
        uint64_t parent_vaddr = std::stoull(argv[3]);
        uint64_t rounds = std::stoull(argv[4]);
        return run_atomic_ipc(path, parent_vaddr, rounds);
    }
    if (mode == "robust_mutex_die") {
        return run_robust_mutex_die(path);
    }
    return 2;
}
