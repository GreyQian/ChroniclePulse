#include "sync/ipc_lock.hpp"
#include "chroniclepulse/wait_strategy.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

namespace chroniclepulse::detail {

namespace {

inline void lock_spin_pause() noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    _mm_pause();
#elif defined(__aarch64__)
    asm volatile("yield" ::: "memory");
#endif
}

inline uint32_t next_backoff_rand() noexcept {
    static std::atomic<uint32_t> g_seed{0x9E3779B9U};
    thread_local uint32_t state =
        g_seed.fetch_add(0x7F4A7C15U, std::memory_order_relaxed) | 1U;
    state ^= state << 13U;
    state ^= state >> 17U;
    state ^= state << 5U;
    return state;
}

}  // namespace

FlockGuard::FlockGuard(FlockGuard&& other) noexcept : fd_(std::move(other.fd_)) {}

FlockGuard& FlockGuard::operator=(FlockGuard&& other) noexcept {
    if (this != &other) {
        unlock();
        fd_ = std::move(other.fd_);
    }
    return *this;
}

FlockGuard::~FlockGuard() {
    unlock();
}

void FlockGuard::unlock() noexcept {
    if (fd_.valid()) {
        ::flock(fd_.get(), LOCK_UN);
        fd_.reset();
    }
}

Result<FlockGuard> FlockGuard::lock_exclusive(const std::filesystem::path& path,
                                              bool non_blocking) {
    auto fd_res = open_cloexec(path, O_CREAT | O_RDWR, 0644);
    if (!fd_res) {
        return fd_res.status();
    }
    int op = LOCK_EX | (non_blocking ? LOCK_NB : 0);
    int rc = 0;
    do {
        rc = ::flock(fd_res.value().get(), op);
    } while (rc < 0 && errno == EINTR);

    if (rc < 0) {
        int err = errno;
        if (err == EWOULDBLOCK || err == EAGAIN) {
            return Status::Error(ErrorCode::SubscriptionBusy,
                                 "lock busy: " + path.string(), err);
        }
        return Status::Error(errno_to_error_code(err),
                             "flock(LOCK_EX) failed: " + path.string(), err);
    }
    return FlockGuard(std::move(fd_res.value()));
}

Result<FlockGuard> FlockGuard::lock_shared(const std::filesystem::path& path,
                                           bool non_blocking) {
    auto fd_res = open_cloexec(path, O_CREAT | O_RDWR, 0644);
    if (!fd_res) {
        return fd_res.status();
    }
    int op = LOCK_SH | (non_blocking ? LOCK_NB : 0);
    int rc = 0;
    do {
        rc = ::flock(fd_res.value().get(), op);
    } while (rc < 0 && errno == EINTR);

    if (rc < 0) {
        int err = errno;
        if (err == EWOULDBLOCK || err == EAGAIN) {
            return Status::Error(ErrorCode::SubscriptionBusy,
                                 "lock busy: " + path.string(), err);
        }
        return Status::Error(errno_to_error_code(err),
                             "flock(LOCK_SH) failed: " + path.string(), err);
    }
    return FlockGuard(std::move(fd_res.value()));
}

Status FlockGuard::downgrade_to_shared() {
    if (!fd_.valid()) {
        return Status::Error(ErrorCode::InvalidArgument, "flock not held");
    }
    int rc = 0;
    do {
        rc = ::flock(fd_.get(), LOCK_SH);
    } while (rc < 0 && errno == EINTR);
    if (rc < 0) {
        int err = errno;
        return Status::Error(errno_to_error_code(err), "flock downgrade failed", err);
    }
    return Status::Ok();
}

Result<ControlBlockHandle> ControlBlockHandle::create_fresh(
    const std::filesystem::path& ctrl_path,
    const QueueId& queue_id,
    SegmentId active_seg,
    uint64_t tail_offset,
    Sequence next_seq,
    uint64_t prev_record_offset) {
    // Caller holds init.lock (LOCK_EX) and alive.lock (LOCK_EX), so zero active participants exist.
    // Unlink any stale control.shm to ensure a completely clean inode and fresh pthread_mutex_t.
    ::unlink(ctrl_path.c_str());

    auto fd_res = open_cloexec(ctrl_path, O_CREAT | O_EXCL | O_RDWR, 0644);
    if (!fd_res) {
        return fd_res.status();
    }
    auto alloc = fallocate_full(fd_res.value().get(), sizeof(ControlBlock));
    if (!alloc.ok()) {
        ::unlink(ctrl_path.c_str());
        return alloc;
    }

    auto map_res = FileMapping::map_fd(std::move(fd_res.value()), sizeof(ControlBlock), true);
    if (!map_res) {
        ::unlink(ctrl_path.c_str());
        return map_res.status();
    }

    ControlBlockHandle handle(std::move(map_res.value()));
    ControlBlock* cb = handle.mutable_block();
    std::memset(cb, 0, sizeof(ControlBlock));

    std::memcpy(cb->magic, kControlMagic, sizeof(kControlMagic));
    cb->format_version = kFormatVersion;
    cb->boot_epoch = now_realtime_ns();
    std::memcpy(cb->queue_id, queue_id.bytes.data(), 16);

    pthread_mutexattr_t attr;
    if (::pthread_mutexattr_init(&attr) != 0) {
        return Status::Error(ErrorCode::UnsupportedPlatform, "pthread_mutexattr_init failed");
    }
    int rc = ::pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
    if (rc == 0) {
        rc = ::pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST);
    }
    if (rc == 0) {
        rc = ::pthread_mutex_init(&cb->write_mutex, &attr);
    }
    ::pthread_mutexattr_destroy(&attr);
    if (rc != 0) {
        return Status::Error(ErrorCode::UnsupportedPlatform,
                             "failed to initialize robust pshared write_mutex", rc);
    }

    cb->published_seq_end = next_seq;
    cb->active_segment_id = active_seg;
    cb->tail_offset = tail_offset;
    cb->prev_record_offset = prev_record_offset;
    cb->hint_epoch = 1;
    for (size_t s = 0; s < kMaxIpcFcSlots; ++s) {
        cb->ipc_fc_slots[s].result_seq = kInvalidSequence;
    }

    std::atomic_ref<uint32_t>(cb->initialized).store(1U, std::memory_order_release);
    return handle;
}

Result<ControlBlockHandle> ControlBlockHandle::attach_existing(
    const std::filesystem::path& ctrl_path,
    const QueueId& expected_queue_id,
    bool writable) {
    auto map_res = FileMapping::open_existing(ctrl_path, sizeof(ControlBlock), writable);
    if (!map_res) {
        return map_res.status();
    }
    ControlBlockHandle handle(std::move(map_res.value()));
    const ControlBlock* cb = handle.block();

    if (std::memcmp(cb->magic, kControlMagic, sizeof(kControlMagic)) != 0 ||
        cb->format_version != kFormatVersion) {
        return Status::Error(ErrorCode::CorruptedData, "control.shm header mismatch");
    }
    if (std::memcmp(cb->queue_id, expected_queue_id.bytes.data(), 16) != 0) {
        return Status::Error(ErrorCode::QueueIdMismatch, "control.shm queue_id mismatch");
    }
    uint32_t init = std::atomic_ref<uint32_t>(const_cast<uint32_t&>(cb->initialized))
                        .load(std::memory_order_acquire);
    if (init != 1U) {
        return Status::Error(ErrorCode::CorruptedData, "control.shm not initialized");
    }
    return handle;
}

ErrorCode ControlBlockHandle::lock_write_fast(bool& out_owner_dead, int& out_sys_errno) noexcept {
    out_owner_dead = false;
    out_sys_errno = 0;
    ControlBlock* cb = mutable_block();
    if (cb == nullptr) [[unlikely]] {
        return ErrorCode::PermissionDenied;
    }

    int rc = EBUSY;
#if defined(__GLIBC__) && defined(__linux__) && !defined(__SANITIZE_THREAD__)
    // Direct read-only observation of glibc's futex lock word:
    // - Zero extra write / XCHG on unlock (eliminates premature thundering herd!)
    // - Immediately breaks spin on FUTEX_OWNER_DIED (0x40000000) for instant EOWNERDEAD recovery!
    constexpr int kFutexOwnerDied = 0x40000000;
    auto lock_word = std::atomic_ref<int>(cb->write_mutex.__data.__lock);
    const int v0 = lock_word.load(std::memory_order_relaxed);
    if (v0 == 0 || (v0 & kFutexOwnerDied) != 0) [[likely]] {
        rc = ::pthread_mutex_trylock(&cb->write_mutex);
    }
    if (rc == EBUSY) [[unlikely]] {
        int total_pauses = 0;
        int backoff = 1;
        while (total_pauses < 256) {
            const int v = lock_word.load(std::memory_order_relaxed);
            if (v == 0 || (v & kFutexOwnerDied) != 0) {
                rc = ::pthread_mutex_trylock(&cb->write_mutex);
                if (rc != EBUSY) {
                    break;
                }
                // Contended trylock collision: randomized exponential backoff reduces RFO storms.
                const int steps = 1 + static_cast<int>(next_backoff_rand() % static_cast<uint32_t>(backoff));
                for (int k = 0; k < steps && total_pauses < 256; ++k, ++total_pauses) {
                    lock_spin_pause();
                }
                backoff = std::min(backoff * 2, 16);
                continue;
            }
            lock_spin_pause();
            ++total_pauses;
        }
        if (rc == EBUSY) {
            rc = ::pthread_mutex_lock(&cb->write_mutex);
        }
    }
    if (rc == 0) [[likely]] {
        return ErrorCode::Ok;
    }
    if (rc == EOWNERDEAD) {
        out_owner_dead = true;
        cb->last_owner_pid = cached_pid();
        return ErrorCode::Ok;
    }
#else
    auto busy_ref = std::atomic_ref<uint32_t>(cb->lock_busy);
    if (busy_ref.load(std::memory_order_relaxed) == 0U) {
        rc = ::pthread_mutex_trylock(&cb->write_mutex);
    }
    if (rc == EBUSY) {
        int total_pauses = 0;
        int backoff = 1;
        while (total_pauses < 256) {
            if (busy_ref.load(std::memory_order_relaxed) == 0U) {
                rc = ::pthread_mutex_trylock(&cb->write_mutex);
                if (rc != EBUSY) {
                    break;
                }
                const int steps = 1 + static_cast<int>(next_backoff_rand() % static_cast<uint32_t>(backoff));
                for (int k = 0; k < steps && total_pauses < 256; ++k, ++total_pauses) {
                    lock_spin_pause();
                }
                backoff = std::min(backoff * 2, 16);
                continue;
            }
            lock_spin_pause();
            ++total_pauses;
        }
        if (rc == EBUSY) {
            rc = ::pthread_mutex_lock(&cb->write_mutex);
        }
    }
    if (rc == 0) [[likely]] {
        busy_ref.store(1U, std::memory_order_relaxed);
        return ErrorCode::Ok;
    }
    if (rc == EOWNERDEAD) {
        out_owner_dead = true;
        busy_ref.store(1U, std::memory_order_relaxed);
        cb->last_owner_pid = cached_pid();
        return ErrorCode::Ok;
    }
#endif
    out_sys_errno = rc;
    if (rc == ENOTRECOVERABLE) {
        return ErrorCode::LockUnrecoverable;
    }
    return ErrorCode::IoError;
}

ErrorCode ControlBlockHandle::try_lock_write_fast(bool& out_acquired,
                                                  bool& out_owner_dead,
                                                  int& out_sys_errno) noexcept {
    out_acquired = false;
    out_owner_dead = false;
    out_sys_errno = 0;
    ControlBlock* cb = mutable_block();
    if (cb == nullptr) [[unlikely]] {
        return ErrorCode::PermissionDenied;
    }

#if defined(__GLIBC__) && defined(__linux__) && !defined(__SANITIZE_THREAD__)
    constexpr int kFutexOwnerDied = 0x40000000;
    const int v = std::atomic_ref<int>(cb->write_mutex.__data.__lock)
                      .load(std::memory_order_relaxed);
    if (v != 0 && (v & kFutexOwnerDied) == 0) {
        return ErrorCode::Ok;
    }
    const int rc = ::pthread_mutex_trylock(&cb->write_mutex);
    if (rc == EBUSY) {
        return ErrorCode::Ok;
    }
    if (rc == 0) [[likely]] {
        out_acquired = true;
        return ErrorCode::Ok;
    }
    if (rc == EOWNERDEAD) {
        out_owner_dead = true;
        cb->last_owner_pid = cached_pid();
        out_acquired = true;
        return ErrorCode::Ok;
    }
#else
    auto busy_ref = std::atomic_ref<uint32_t>(cb->lock_busy);
    if (busy_ref.load(std::memory_order_relaxed) != 0U) {
        return ErrorCode::Ok;
    }
    const int rc = ::pthread_mutex_trylock(&cb->write_mutex);
    if (rc == EBUSY) {
        return ErrorCode::Ok;
    }
    if (rc == 0) [[likely]] {
        busy_ref.store(1U, std::memory_order_relaxed);
        out_acquired = true;
        return ErrorCode::Ok;
    }
    if (rc == EOWNERDEAD) {
        out_owner_dead = true;
        busy_ref.store(1U, std::memory_order_relaxed);
        cb->last_owner_pid = cached_pid();
        out_acquired = true;
        return ErrorCode::Ok;
    }
#endif
    out_sys_errno = rc;
    if (rc == ENOTRECOVERABLE) {
        return ErrorCode::LockUnrecoverable;
    }
    return ErrorCode::IoError;
}

Status ControlBlockHandle::lock_write(bool& out_owner_dead) {
    int sys_err = 0;
    const ErrorCode ec = lock_write_fast(out_owner_dead, sys_err);
    if (ec == ErrorCode::Ok) [[likely]] {
        return Status::Ok();
    }
    if (ec == ErrorCode::PermissionDenied) {
        return Status::Error(ec, "control block is read-only");
    }
    if (ec == ErrorCode::LockUnrecoverable) {
        return Status::Error(ec, "write_mutex is ENOTRECOVERABLE (previous recovery failed)", sys_err);
    }
    return Status::Error(ec, "pthread_mutex_lock failed", sys_err);
}

Status ControlBlockHandle::try_lock_write(bool& out_acquired, bool& out_owner_dead) {
    int sys_err = 0;
    const ErrorCode ec = try_lock_write_fast(out_acquired, out_owner_dead, sys_err);
    if (ec == ErrorCode::Ok) [[likely]] {
        return Status::Ok();
    }
    if (ec == ErrorCode::PermissionDenied) {
        return Status::Error(ec, "control block is read-only");
    }
    if (ec == ErrorCode::LockUnrecoverable) {
        return Status::Error(ec, "write_mutex is ENOTRECOVERABLE (previous recovery failed)", sys_err);
    }
    return Status::Error(ec, "pthread_mutex_trylock failed", sys_err);
}

Status ControlBlockHandle::mark_consistent() {
    ControlBlock* cb = mutable_block();
    if (cb == nullptr) {
        return Status::Error(ErrorCode::PermissionDenied, "control block is read-only");
    }
    int rc = ::pthread_mutex_consistent(&cb->write_mutex);
    if (rc != 0) {
        return Status::Error(ErrorCode::LockUnrecoverable,
                             "pthread_mutex_consistent failed", rc);
    }
    cb->recovery_count += 1;
    return Status::Ok();
}

void ControlBlockHandle::mark_corrupted(SegmentId seg,
                                        uint64_t offset,
                                        Sequence seq,
                                        ErrorCode code) noexcept {
    ControlBlock* cb = mutable_block();
    if (cb == nullptr) {
        return;
    }
    cb->corrupted_segment_id = seg;
    cb->corrupted_offset = offset;
    cb->corrupted_seq = seq;
    cb->corrupted_error = static_cast<uint32_t>(code);
    std::atomic_ref<uint32_t>(cb->corrupted).store(1U, std::memory_order_release);
}

bool ControlBlockHandle::try_lease_ipc_fc_slot(size_t& out_slot) noexcept {
#ifdef F_OFD_SETLK
    const int ctrl_fd = mapping_.fd();
    if (ctrl_fd < 0 || !mapping_.writable()) {
        return false;
    }
    for (size_t s = 0; s < kMaxIpcFcSlots; ++s) {
        struct flock fl{};
        fl.l_type = F_WRLCK;
        fl.l_whence = SEEK_SET;
        fl.l_start = static_cast<off_t>(offsetof(ControlBlock, ipc_fc_slots) + s * sizeof(IpcFcSlot));
        fl.l_len = 1;
        fl.l_pid = 0;  // Required to be 0 for F_OFD_SETLK
        int rc = 0;
        do {
            rc = ::fcntl(ctrl_fd, F_OFD_SETLK, &fl);
        } while (rc < 0 && errno == EINTR);
        if (rc == 0) {
            out_slot = s;
            return true;
        }
        const int err = errno;
        if (err == EAGAIN || err == EACCES) {
            continue;  // Slot leased by another live process/handle
        }
        // Unsupported kernel/emulator (e.g., EINVAL/ENOSYS/EOPNOTSUPP): degrade cleanly.
        return false;
    }
    return false;
#else
    (void)out_slot;
    return false;
#endif
}

void ControlBlockHandle::release_ipc_fc_slot_lease(size_t slot) noexcept {
#ifdef F_OFD_SETLK
    const int ctrl_fd = mapping_.fd();
    if (ctrl_fd < 0 || slot >= kMaxIpcFcSlots) {
        return;
    }
    struct flock fl{};
    fl.l_type = F_UNLCK;
    fl.l_whence = SEEK_SET;
    fl.l_start = static_cast<off_t>(offsetof(ControlBlock, ipc_fc_slots) + slot * sizeof(IpcFcSlot));
    fl.l_len = 1;
    fl.l_pid = 0;
    int rc = 0;
    do {
        rc = ::fcntl(ctrl_fd, F_OFD_SETLK, &fl);
    } while (rc < 0 && errno == EINTR);
#else
    (void)slot;
#endif
}

void ControlBlockHandle::notify_waiters_slow() noexcept {
    ControlBlock* cb = mutable_block();
    if (cb == nullptr) [[unlikely]] {
        return;
    }
    std::atomic_ref<uint32_t>(cb->notify_seq).fetch_add(1U, std::memory_order_acq_rel);
    WaitStrategy::futex_wake_all(notify_seq_ptr());
}

std::atomic<uint32_t>* ControlBlockHandle::notify_seq_ptr() noexcept {
    ControlBlock* cb = mutable_block();
    if (cb == nullptr) {
        return nullptr;
    }
    return reinterpret_cast<std::atomic<uint32_t>*>(&cb->notify_seq);
}

std::atomic<uint32_t>* ControlBlockHandle::waiter_count_ptr() noexcept {
    ControlBlock* cb = mutable_block();
    if (cb == nullptr) {
        return nullptr;
    }
    return reinterpret_cast<std::atomic<uint32_t>*>(&cb->waiter_count);
}

}  // namespace chroniclepulse::detail
