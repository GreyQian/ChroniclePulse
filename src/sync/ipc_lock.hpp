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
    [[nodiscard]] ControlBlock* mutable_block() noexcept {
        return reinterpret_cast<ControlBlock*>(mapping_.mutable_data());
    }
    [[nodiscard]] const ControlBlock* block() const noexcept {
        return reinterpret_cast<const ControlBlock*>(mapping_.data());
    }

    // Acquire process-shared robust write mutex.
    // Sets out_owner_dead = true if pthread_mutex_lock returned EOWNERDEAD (caller holds lock
    // and MUST repair tail and call mark_consistent(), or leave inconsistent & unlock).
    [[nodiscard]] Status lock_write(bool& out_owner_dead);
    [[nodiscard]] Status try_lock_write(bool& out_acquired, bool& out_owner_dead);
    [[nodiscard]] Status mark_consistent();
    void unlock_write() noexcept;

    // Atomic tail & corruption accessors
    [[nodiscard]] Sequence load_published_seq_end() const noexcept;
    void store_tail_hints(SegmentId active_seg,
                          uint64_t tail_offset,
                          Sequence next_seq,
                          uint64_t prev_record_offset) noexcept;

    [[nodiscard]] bool is_corrupted() const noexcept;
    void mark_corrupted(SegmentId seg, uint64_t offset, Sequence seq, ErrorCode code) noexcept;

    // Cross-process futex notification helpers
    void notify_waiters_if_needed(bool after_seq_cst_unlock = false) noexcept;
    [[nodiscard]] bool is_lock_busy_hint() const noexcept;
    [[nodiscard]] std::atomic<uint32_t>* notify_seq_ptr() noexcept;
    [[nodiscard]] std::atomic<uint32_t>* waiter_count_ptr() noexcept;

private:
    explicit ControlBlockHandle(FileMapping mapping) : mapping_(std::move(mapping)) {}
    FileMapping mapping_;
};

}  // namespace chroniclepulse::detail
