#pragma once

#include "chroniclepulse/types.hpp"
#include "core/record_format.hpp"
#include "storage/file_mapping.hpp"
#include "storage/filesystem.hpp"

#include <atomic>
#include <cerrno>
#include <filesystem>

namespace chroniclepulse::detail {

class FlockGuard {
public:
    FlockGuard() noexcept = default;
    FlockGuard(FlockGuard&& other) noexcept;
    FlockGuard& operator=(FlockGuard&& other) noexcept;
    FlockGuard(const FlockGuard&) = delete;
    FlockGuard& operator=(const FlockGuard&) = delete;
    ~FlockGuard();

    [[nodiscard]] static Result<FlockGuard> lock_exclusive(const std::filesystem::path& path,
                                                           bool non_blocking = false);
    [[nodiscard]] static Result<FlockGuard> lock_shared(const std::filesystem::path& path,
                                                        bool non_blocking = false);

    [[nodiscard]] Status downgrade_to_shared();
    void unlock() noexcept;
    [[nodiscard]] bool locked() const noexcept { return fd_.valid(); }

private:
    explicit FlockGuard(UniqueFd fd) noexcept : fd_(std::move(fd)) {}
    UniqueFd fd_;
};

class ControlBlockHandle {
public:
    ControlBlockHandle() noexcept = default;

    // Cold-start creation: unlink old control.shm (only while holding init.lock + alive.lock EX)
    // and initialize fresh robust process-shared mutex & tail state.
    [[nodiscard]] static Result<ControlBlockHandle> create_fresh(
        const std::filesystem::path& ctrl_path,
        const QueueId& queue_id,
        SegmentId active_seg,
        uint64_t tail_offset,
        Sequence next_seq,
        uint64_t prev_record_offset);

    // Attach to already-initialized control.shm (active participants exist).
    [[nodiscard]] static Result<ControlBlockHandle> attach_existing(
        const std::filesystem::path& ctrl_path,
        const QueueId& expected_queue_id,
        bool writable);

    [[nodiscard]] bool valid() const noexcept { return mapping_.valid(); }
    [[nodiscard]] int fd() const noexcept { return mapping_.fd(); }
    [[nodiscard]] ControlBlock* mutable_block() noexcept {
        return reinterpret_cast<ControlBlock*>(mapping_.mutable_data());
    }
    [[nodiscard]] const ControlBlock* block() const noexcept {
        return reinterpret_cast<const ControlBlock*>(mapping_.data());
    }

    // Fast register-returned lock paths (inlined uncontended trylock, cold contended/error slow paths).
    [[gnu::noinline, gnu::cold]] static ErrorCode lock_write_contended_slow(
        ControlBlock* cb,
        int first_rc,
        bool& out_owner_dead,
        int& out_sys_errno) noexcept;
    [[gnu::noinline, gnu::cold]] static ErrorCode handle_trylock_slow(
        ControlBlock* cb,
        int rc,
        bool& out_acquired,
        bool& out_owner_dead,
        int& out_sys_errno) noexcept;

    [[nodiscard]] static inline ErrorCode lock_write_inline(ControlBlock* cb,
                                                            bool& out_owner_dead,
                                                            int& out_sys_errno) noexcept {
        out_owner_dead = false;
        out_sys_errno = 0;
#if defined(__GLIBC__) && defined(__linux__) && !defined(__SANITIZE_THREAD__)
        constexpr int kFutexOwnerDied = 0x40000000;
        const int v0 = std::atomic_ref<int>(cb->write_mutex.__data.__lock)
                           .load(std::memory_order_relaxed);
        int rc = EBUSY;
        if (v0 == 0 || (v0 & kFutexOwnerDied) != 0) [[likely]] {
            rc = ::pthread_mutex_trylock(&cb->write_mutex);
            if (rc == 0) [[likely]] {
                return ErrorCode::Ok;
            }
        }
        return lock_write_contended_slow(cb, rc, out_owner_dead, out_sys_errno);
#else
        if (std::atomic_ref<uint32_t>(cb->lock_busy).load(std::memory_order_relaxed) == 0U) {
            const int rc = ::pthread_mutex_trylock(&cb->write_mutex);
            if (rc == 0) [[likely]] {
                std::atomic_ref<uint32_t>(cb->lock_busy).store(1U, std::memory_order_relaxed);
                return ErrorCode::Ok;
            }
            return lock_write_contended_slow(cb, rc, out_owner_dead, out_sys_errno);
        }
        return lock_write_contended_slow(cb, EBUSY, out_owner_dead, out_sys_errno);
#endif
    }

    [[nodiscard]] static inline ErrorCode try_lock_write_inline(ControlBlock* cb,
                                                                bool& out_acquired,
                                                                bool& out_owner_dead,
                                                                int& out_sys_errno) noexcept {
        out_acquired = false;
        out_owner_dead = false;
        out_sys_errno = 0;
#if defined(__GLIBC__) && defined(__linux__) && !defined(__SANITIZE_THREAD__)
        constexpr int kFutexOwnerDied = 0x40000000;
        const int v = std::atomic_ref<int>(cb->write_mutex.__data.__lock)
                          .load(std::memory_order_relaxed);
        if (v != 0 && (v & kFutexOwnerDied) == 0) {
            return ErrorCode::Ok;
        }
        const int rc = ::pthread_mutex_trylock(&cb->write_mutex);
        if (rc == 0) [[likely]] {
            out_acquired = true;
            return ErrorCode::Ok;
        }
        if (rc == EBUSY) [[likely]] {
            return ErrorCode::Ok;
        }
        return handle_trylock_slow(cb, rc, out_acquired, out_owner_dead, out_sys_errno);
#else
        if (std::atomic_ref<uint32_t>(cb->lock_busy).load(std::memory_order_relaxed) != 0U) {
            return ErrorCode::Ok;
        }
        const int rc = ::pthread_mutex_trylock(&cb->write_mutex);
        if (rc == 0) [[likely]] {
            std::atomic_ref<uint32_t>(cb->lock_busy).store(1U, std::memory_order_relaxed);
            out_acquired = true;
            return ErrorCode::Ok;
        }
        if (rc == EBUSY) [[likely]] {
            return ErrorCode::Ok;
        }
        return handle_trylock_slow(cb, rc, out_acquired, out_owner_dead, out_sys_errno);
#endif
    }

    [[nodiscard]] inline ErrorCode lock_write_fast(bool& out_owner_dead,
                                                   int& out_sys_errno) noexcept {
        ControlBlock* cb = mutable_block();
        if (cb == nullptr) [[unlikely]] {
            out_owner_dead = false;
            out_sys_errno = 0;
            return ErrorCode::PermissionDenied;
        }
        return lock_write_inline(cb, out_owner_dead, out_sys_errno);
    }

    [[nodiscard]] inline ErrorCode try_lock_write_fast(bool& out_acquired,
                                                       bool& out_owner_dead,
                                                       int& out_sys_errno) noexcept {
        ControlBlock* cb = mutable_block();
        if (cb == nullptr) [[unlikely]] {
            out_acquired = false;
            out_owner_dead = false;
            out_sys_errno = 0;
            return ErrorCode::PermissionDenied;
        }
        return try_lock_write_inline(cb, out_acquired, out_owner_dead, out_sys_errno);
    }

    // Status-returning wrappers for cold paths and compatibility.
    [[nodiscard]] Status lock_write(bool& out_owner_dead);
    [[nodiscard]] Status try_lock_write(bool& out_acquired, bool& out_owner_dead);
    [[nodiscard]] Status mark_consistent();

    static inline void unlock_write_ptr(ControlBlock* cb) noexcept {
#if defined(__GLIBC__) && defined(__linux__) && defined(__x86_64__) && !defined(__SANITIZE_THREAD__)
        // glibc __pthread_mutex_unlock_full on x86_64 robust mutex atomically releases
        // __data.__lock via `xchg %eax, (%r8)` (a full seq_cst StoreLoad barrier),
        // eliminating both the redundant lock_busy XCHG and premature thundering herd!
        ::pthread_mutex_unlock(&cb->write_mutex);
#elif defined(__SANITIZE_THREAD__)
        ::pthread_mutex_unlock(&cb->write_mutex);
        std::atomic_ref<uint32_t>(cb->lock_busy).store(0U, std::memory_order_seq_cst);
#else
        ::pthread_mutex_unlock(&cb->write_mutex);
        std::atomic_ref<uint32_t>(cb->lock_busy).store(0U, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_seq_cst);
#endif
    }

    inline void unlock_write() noexcept {
        ControlBlock* cb = mutable_block();
        if (cb != nullptr) [[likely]] {
            unlock_write_ptr(cb);
        }
    }

    // Atomic tail & corruption accessors (inlined for hot path)
    [[nodiscard]] Sequence load_published_seq_end() const noexcept {
        const ControlBlock* cb = block();
        if (cb == nullptr) [[unlikely]] {
            return 0;
        }
        return std::atomic_ref<uint64_t>(const_cast<uint64_t&>(cb->published_seq_end))
            .load(std::memory_order_acquire);
    }

    static inline void store_tail_hints_ptr(ControlBlock* cb,
                                            SegmentId active_seg,
                                            uint64_t tail_offset,
                                            Sequence next_seq,
                                            uint64_t prev_record_offset) noexcept {
        std::atomic_ref<uint64_t>(cb->active_segment_id).store(active_seg, std::memory_order_relaxed);
        std::atomic_ref<uint64_t>(cb->tail_offset).store(tail_offset, std::memory_order_relaxed);
        std::atomic_ref<uint64_t>(cb->prev_record_offset)
            .store(prev_record_offset, std::memory_order_relaxed);
        std::atomic_ref<uint64_t>(cb->published_seq_end).store(next_seq, std::memory_order_release);
    }

    inline void store_tail_hints(SegmentId active_seg,
                                 uint64_t tail_offset,
                                 Sequence next_seq,
                                 uint64_t prev_record_offset) noexcept {
        ControlBlock* cb = mutable_block();
        if (cb != nullptr) [[likely]] {
            store_tail_hints_ptr(cb, active_seg, tail_offset, next_seq, prev_record_offset);
        }
    }

    [[nodiscard]] static inline bool is_corrupted_ptr(const ControlBlock* cb) noexcept {
        return std::atomic_ref<uint32_t>(const_cast<uint32_t&>(cb->corrupted))
                   .load(std::memory_order_acquire) != 0U;
    }

    [[nodiscard]] inline bool is_corrupted() const noexcept {
        const ControlBlock* cb = block();
        return cb != nullptr && is_corrupted_ptr(cb);
    }

    void mark_corrupted(SegmentId seg, uint64_t offset, Sequence seq, ErrorCode code) noexcept;

    [[nodiscard]] inline bool is_exclusive_writer_active() const noexcept {
        const ControlBlock* cb = block();
        return cb != nullptr &&
               std::atomic_ref<uint32_t>(const_cast<uint32_t&>(cb->exclusive_writer_active))
                   .load(std::memory_order_acquire) != 0U;
    }

    inline void set_exclusive_writer_active(bool active) noexcept {
        ControlBlock* cb = mutable_block();
        if (cb != nullptr) {
            std::atomic_ref<uint32_t>(cb->exclusive_writer_active)
                .store(active ? 1U : 0U, std::memory_order_release);
        }
    }

    [[nodiscard]] inline const uint32_t* exclusive_membarrier_ptr() const noexcept {
        const ControlBlock* cb = block();
        return (cb != nullptr) ? &cb->exclusive_membarrier_active : nullptr;
    }

    inline void set_exclusive_membarrier_active(bool active) noexcept {
        ControlBlock* cb = mutable_block();
        if (cb != nullptr) {
            std::atomic_ref<uint32_t>(cb->exclusive_membarrier_active)
                .store(active ? 1U : 0U, std::memory_order_release);
        }
    }

    // Cross-process IPC-FC slot leasing via Linux F_OFD_SETLK (instant kernel unlock on SIGKILL)
    [[nodiscard]] bool try_lease_ipc_fc_slot(size_t& out_slot) noexcept;
    void release_ipc_fc_slot_lease(size_t slot) noexcept;

    [[nodiscard]] static inline uint32_t load_ipc_fc_active_mask_ptr(const ControlBlock* cb) noexcept {
        return std::atomic_ref<uint32_t>(
                   const_cast<uint32_t&>(cb->ipc_fc_header.active_slots_mask))
            .load(std::memory_order_acquire);
    }

    [[nodiscard]] inline uint32_t load_ipc_fc_active_mask() const noexcept {
        const ControlBlock* cb = block();
        if (cb == nullptr) [[unlikely]] {
            return 0U;
        }
        return load_ipc_fc_active_mask_ptr(cb);
    }

    [[nodiscard]] static inline bool has_ipc_fc_peers_ptr(const ControlBlock* cb,
                                                          size_t my_slot) noexcept {
        const uint32_t mask = load_ipc_fc_active_mask_ptr(cb);
        const uint32_t self_bit =
            (my_slot < kMaxIpcFcSlots) ? (1U << static_cast<unsigned>(my_slot)) : 0U;
        return (mask & ~self_bit) != 0U;
    }

    [[nodiscard]] inline bool has_ipc_fc_peers(size_t my_slot) const noexcept {
        const ControlBlock* cb = block();
        if (cb == nullptr) [[unlikely]] {
            return false;
        }
        return has_ipc_fc_peers_ptr(cb, my_slot);
    }

    // Cross-process futex notification helpers (inlined fast check, out-of-line slow wake)
    inline void notify_waiters_if_needed_ptr(ControlBlock* cb,
                                             bool after_seq_cst_unlock = false) noexcept {
#if !defined(__SANITIZE_THREAD__)
        if (!after_seq_cst_unlock) {
            std::atomic_thread_fence(std::memory_order_seq_cst);
        }
        const uint32_t waiters =
            std::atomic_ref<uint32_t>(cb->waiter_count).load(std::memory_order_acquire);
#else
        (void)after_seq_cst_unlock;
        const uint32_t waiters =
            std::atomic_ref<uint32_t>(cb->waiter_count).load(std::memory_order_seq_cst);
#endif
        if (waiters > 0U) [[unlikely]] {
            notify_waiters_slow();
        }
    }

    // Asymmetric Dekker wakeup check paired with Tailer's MEMBARRIER_CMD_GLOBAL_EXPEDITED IPI:
    // Zero LOCK/MFENCE on writer hot path (plain signal fence + relaxed load!).
    inline void notify_waiters_asymmetric_ptr(ControlBlock* cb) noexcept {
        std::atomic_signal_fence(std::memory_order_seq_cst);
        const uint32_t waiters =
            std::atomic_ref<uint32_t>(cb->waiter_count).load(std::memory_order_relaxed);
        if (waiters > 0U) [[unlikely]] {
            notify_waiters_slow();
        }
    }

    inline void notify_waiters_if_needed(bool after_seq_cst_unlock = false) noexcept {
        ControlBlock* cb = mutable_block();
        if (cb != nullptr) [[likely]] {
            notify_waiters_if_needed_ptr(cb, after_seq_cst_unlock);
        }
    }

    [[nodiscard]] static inline bool is_lock_busy_hint_ptr(const ControlBlock* cb) noexcept {
#if defined(__GLIBC__) && defined(__linux__) && !defined(__SANITIZE_THREAD__)
        const int v = std::atomic_ref<int>(const_cast<int&>(cb->write_mutex.__data.__lock))
                          .load(std::memory_order_relaxed);
        return (v != 0) && ((v & 0x40000000) == 0);
#else
        return std::atomic_ref<uint32_t>(const_cast<uint32_t&>(cb->lock_busy))
                   .load(std::memory_order_relaxed) != 0U;
#endif
    }

    [[nodiscard]] inline bool is_lock_busy_hint() const noexcept {
        const ControlBlock* cb = block();
        if (cb == nullptr) [[unlikely]] {
            return false;
        }
        return is_lock_busy_hint_ptr(cb);
    }

    [[nodiscard]] std::atomic<uint32_t>* notify_seq_ptr() noexcept;
    [[nodiscard]] std::atomic<uint32_t>* waiter_count_ptr() noexcept;

private:
    explicit ControlBlockHandle(FileMapping mapping) : mapping_(std::move(mapping)) {}
    void notify_waiters_slow() noexcept;

    FileMapping mapping_;
};

}  // namespace chroniclepulse::detail
