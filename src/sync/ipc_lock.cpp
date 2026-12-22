#include "sync/ipc_lock.hpp"
#include "chroniclepulse/wait_strategy.hpp"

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

Status ControlBlockHandle::lock_write(bool& out_owner_dead) {
    out_owner_dead = false;
    ControlBlock* cb = mutable_block();
    if (cb == nullptr) [[unlikely]] {
        return Status::Error(ErrorCode::PermissionDenied, "control block is read-only");
    }

    // TTAS (Test-and-Test-and-Set) bounded adaptive user-space spin before kernel futex wait:
    // Spin on read-only MESI-Shared `lock_busy` load rather than hammering `pthread_mutex_trylock`
    // (`LOCK CMPXCHG` RFO storms) every iteration. Always falls back to `pthread_mutex_lock` after
    // bounded spins so PTHREAD_MUTEX_ROBUST EOWNERDEAD recovery triggers deterministically even if
    // a crashed holder died while `lock_busy == 1`.
    int rc = EBUSY;
    if (std::atomic_ref<uint32_t>(cb->lock_busy).load(std::memory_order_relaxed) == 0U) {
        rc = ::pthread_mutex_trylock(&cb->write_mutex);
    }
    if (rc == EBUSY) {
        for (int spin = 0; spin < 128; ++spin) {
#if defined(__x86_64__) || defined(_M_X64)
            _mm_pause();
#endif
            if (std::atomic_ref<uint32_t>(cb->lock_busy).load(std::memory_order_relaxed) == 0U) {
                rc = ::pthread_mutex_trylock(&cb->write_mutex);
                if (rc != EBUSY) {
                    break;
                }
            }
        }
        if (rc == EBUSY) {
            rc = ::pthread_mutex_lock(&cb->write_mutex);
        }
    }
    if (rc == 0) [[likely]] {
        std::atomic_ref<uint32_t>(cb->lock_busy).store(1U, std::memory_order_relaxed);
        cb->last_owner_pid = cached_pid();
        return Status::Ok();
    }
    if (rc == EOWNERDEAD) {
        out_owner_dead = true;
        std::atomic_ref<uint32_t>(cb->lock_busy).store(1U, std::memory_order_relaxed);
        cb->last_owner_pid = cached_pid();
        return Status::Ok();
    }
    if (rc == ENOTRECOVERABLE) {
        return Status::Error(ErrorCode::LockUnrecoverable,
                             "write_mutex is ENOTRECOVERABLE (previous recovery failed)", rc);
    }
    return Status::Error(ErrorCode::IoError, "pthread_mutex_lock failed", rc);
}

Status ControlBlockHandle::try_lock_write(bool& out_acquired, bool& out_owner_dead) {
    out_acquired = false;
    out_owner_dead = false;
    ControlBlock* cb = mutable_block();
    if (cb == nullptr) [[unlikely]] {
        return Status::Error(ErrorCode::PermissionDenied, "control block is read-only");
    }
    if (std::atomic_ref<uint32_t>(cb->lock_busy).load(std::memory_order_relaxed) != 0U) {
        return Status::Ok();
    }
    int rc = ::pthread_mutex_trylock(&cb->write_mutex);
    if (rc == EBUSY) {
        return Status::Ok();
    }
    if (rc == 0) [[likely]] {
        std::atomic_ref<uint32_t>(cb->lock_busy).store(1U, std::memory_order_relaxed);
        cb->last_owner_pid = cached_pid();
        out_acquired = true;
        return Status::Ok();
    }
    if (rc == EOWNERDEAD) {
        out_owner_dead = true;
        std::atomic_ref<uint32_t>(cb->lock_busy).store(1U, std::memory_order_relaxed);
        cb->last_owner_pid = cached_pid();
        out_acquired = true;
        return Status::Ok();
    }
    if (rc == ENOTRECOVERABLE) {
        return Status::Error(ErrorCode::LockUnrecoverable,
                             "write_mutex is ENOTRECOVERABLE (previous recovery failed)", rc);
    }
    return Status::Error(ErrorCode::IoError, "pthread_mutex_trylock failed", rc);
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

void ControlBlockHandle::unlock_write() noexcept {
    ControlBlock* cb = mutable_block();
    if (cb != nullptr) [[likely]] {
        // seq_cst exchange clears TTAS lock_busy on an already-owned cache line and establishes
        // the StoreLoad sequential-consistency ordering before checking waiter_count.
        (void)std::atomic_ref<uint32_t>(cb->lock_busy).exchange(0U, std::memory_order_seq_cst);
        ::pthread_mutex_unlock(&cb->write_mutex);
    }
}

bool ControlBlockHandle::is_lock_busy_hint() const noexcept {
    const ControlBlock* cb = block();
    if (cb == nullptr) {
        return false;
    }
    return std::atomic_ref<uint32_t>(const_cast<uint32_t&>(cb->lock_busy))
               .load(std::memory_order_relaxed) != 0U;
}

Sequence ControlBlockHandle::load_published_seq_end() const noexcept {
    const ControlBlock* cb = block();
    if (cb == nullptr) {
        return 0;
    }
    return std::atomic_ref<uint64_t>(const_cast<uint64_t&>(cb->published_seq_end))
        .load(std::memory_order_acquire);
}

void ControlBlockHandle::store_tail_hints(SegmentId active_seg,
                                          uint64_t tail_offset,
                                          Sequence next_seq,
                                          uint64_t prev_record_offset) noexcept {
    ControlBlock* cb = mutable_block();
    if (cb == nullptr) {
        return;
    }
    std::atomic_ref<uint64_t>(cb->active_segment_id).store(active_seg, std::memory_order_relaxed);
    std::atomic_ref<uint64_t>(cb->tail_offset).store(tail_offset, std::memory_order_relaxed);
    std::atomic_ref<uint64_t>(cb->prev_record_offset).store(prev_record_offset, std::memory_order_relaxed);
    // Sole writer holds write_mutex -> plain relaxed load+store avoids redundant `LOCK ADDQ`.
    const uint64_t next_epoch =
        std::atomic_ref<uint64_t>(cb->hint_epoch).load(std::memory_order_relaxed) + 1ULL;
    std::atomic_ref<uint64_t>(cb->hint_epoch).store(next_epoch, std::memory_order_relaxed);
    std::atomic_ref<uint64_t>(cb->published_seq_end).store(next_seq, std::memory_order_release);
}

bool ControlBlockHandle::is_corrupted() const noexcept {
    const ControlBlock* cb = block();
    if (cb == nullptr) {
        return false;
    }
    return std::atomic_ref<uint32_t>(const_cast<uint32_t&>(cb->corrupted))
               .load(std::memory_order_acquire) != 0U;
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

void ControlBlockHandle::notify_waiters_if_needed(bool after_seq_cst_unlock) noexcept {
    ControlBlock* cb = mutable_block();
    if (cb == nullptr) [[unlikely]] {
        return;
    }
    // Paired with reader's seq_cst waiter_count++ before re-polling state_word.
    // When called immediately after unlock_write(), lock_busy.exchange(0, seq_cst) +
    // pthread_mutex_unlock already drained the store buffer and established seq_cst ordering,
    // avoiding an extra 40-cycle MFENCE instruction on every single append!
    uint32_t waiters = 0;
#if !defined(__SANITIZE_THREAD__)
    if (!after_seq_cst_unlock) {
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }
    waiters = std::atomic_ref<uint32_t>(cb->waiter_count).load(std::memory_order_seq_cst);
#else
    (void)after_seq_cst_unlock;
    waiters = std::atomic_ref<uint32_t>(cb->waiter_count).load(std::memory_order_seq_cst);
#endif
    if (waiters > 0U) [[unlikely]] {
        std::atomic_ref<uint32_t>(cb->notify_seq).fetch_add(1U, std::memory_order_acq_rel);
        WaitStrategy::futex_wake_all(notify_seq_ptr());
    }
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
