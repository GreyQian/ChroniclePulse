#pragma once

#include "chroniclepulse/types.hpp"
#include "core/record_format.hpp"
#include "storage/file_mapping.hpp"
#include "storage/filesystem.hpp"

#include <atomic>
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

    // Fast register-returned lock paths (zero Status/std::string overhead on hot path).
    [[nodiscard]] ErrorCode lock_write_fast(bool& out_owner_dead, int& out_sys_errno) noexcept;
    [[nodiscard]] ErrorCode try_lock_write_fast(bool& out_acquired,
                                                bool& out_owner_dead,
                                                int& out_sys_errno) noexcept;

    // Status-returning wrappers for cold paths and compatibility.
    [[nodiscard]] Status lock_write(bool& out_owner_dead);
    [[nodiscard]] Status try_lock_write(bool& out_acquired, bool& out_owner_dead);
    [[nodiscard]] Status mark_consistent();

    inline void unlock_write() noexcept {
        ControlBlock* cb = mutable_block();
        if (cb != nullptr) [[likely]] {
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

    inline void store_tail_hints(SegmentId active_seg,
                                 uint64_t tail_offset,
                                 Sequence next_seq,
                                 uint64_t prev_record_offset) noexcept {
        ControlBlock* cb = mutable_block();
        if (cb == nullptr) [[unlikely]] {
            return;
        }
        std::atomic_ref<uint64_t>(cb->active_segment_id).store(active_seg, std::memory_order_relaxed);
        std::atomic_ref<uint64_t>(cb->tail_offset).store(tail_offset, std::memory_order_relaxed);
        std::atomic_ref<uint64_t>(cb->prev_record_offset).store(prev_record_offset, std::memory_order_relaxed);
        const uint64_t next_epoch =
            std::atomic_ref<uint64_t>(cb->hint_epoch).load(std::memory_order_relaxed) + 1ULL;
        std::atomic_ref<uint64_t>(cb->hint_epoch).store(next_epoch, std::memory_order_relaxed);
        std::atomic_ref<uint64_t>(cb->published_seq_end).store(next_seq, std::memory_order_release);
    }

    [[nodiscard]] inline bool is_corrupted() const noexcept {
        const ControlBlock* cb = block();
        return cb != nullptr &&
               std::atomic_ref<uint32_t>(const_cast<uint32_t&>(cb->corrupted))
                   .load(std::memory_order_acquire) != 0U;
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

    // Cross-process IPC-FC slot leasing via Linux F_OFD_SETLK (instant kernel unlock on SIGKILL)
    [[nodiscard]] bool try_lease_ipc_fc_slot(size_t& out_slot) noexcept;
    void release_ipc_fc_slot_lease(size_t slot) noexcept;

    [[nodiscard]] inline uint32_t load_ipc_fc_active_mask() const noexcept {
        const ControlBlock* cb = block();
        if (cb == nullptr) [[unlikely]] {
            return 0U;
        }
        return std::atomic_ref<uint32_t>(
                   const_cast<uint32_t&>(cb->ipc_fc_header.active_slots_mask))
            .load(std::memory_order_acquire);
    }

    [[nodiscard]] inline bool has_ipc_fc_peers(size_t my_slot) const noexcept {
        const uint32_t mask = load_ipc_fc_active_mask();
        const uint32_t self_bit =
            (my_slot < kMaxIpcFcSlots) ? (1U << static_cast<unsigned>(my_slot)) : 0U;
        return (mask & ~self_bit) != 0U;
    }

    // Cross-process futex notification helpers (inlined fast check, out-of-line slow wake)
    inline void notify_waiters_if_needed(bool after_seq_cst_unlock = false) noexcept {
        ControlBlock* cb = mutable_block();
        if (cb == nullptr) [[unlikely]] {
            return;
        }
#if !defined(__SANITIZE_THREAD__)
        if (!after_seq_cst_unlock) {
            std::atomic_thread_fence(std::memory_order_seq_cst);
        }
        const uint32_t waiters =
            std::atomic_ref<uint32_t>(cb->waiter_count).load(std::memory_order_seq_cst);
#else
        (void)after_seq_cst_unlock;
        const uint32_t waiters =
            std::atomic_ref<uint32_t>(cb->waiter_count).load(std::memory_order_seq_cst);
#endif
        if (waiters > 0U) [[unlikely]] {
            notify_waiters_slow();
        }
    }

    [[nodiscard]] inline bool is_lock_busy_hint() const noexcept {
        const ControlBlock* cb = block();
        if (cb == nullptr) [[unlikely]] {
            return false;
        }
#if defined(__GLIBC__) && defined(__linux__) && !defined(__SANITIZE_THREAD__)
        const int v = std::atomic_ref<int>(const_cast<int&>(cb->write_mutex.__data.__lock))
                          .load(std::memory_order_relaxed);
        return (v != 0) && ((v & 0x40000000) == 0);
#else
        return std::atomic_ref<uint32_t>(const_cast<uint32_t&>(cb->lock_busy))
                   .load(std::memory_order_relaxed) != 0U;
#endif
    }

    [[nodiscard]] std::atomic<uint32_t>* notify_seq_ptr() noexcept;
    [[nodiscard]] std::atomic<uint32_t>* waiter_count_ptr() noexcept;

private:
    explicit ControlBlockHandle(FileMapping mapping) : mapping_(std::move(mapping)) {}
    void notify_waiters_slow() noexcept;

    FileMapping mapping_;
};

}  // namespace chroniclepulse::detail
