#pragma once

#include "chroniclepulse/config.hpp"
#include "chroniclepulse/types.hpp"
#include "storage/file_mapping.hpp"
#include "sync/ipc_lock.hpp"

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <mutex>
#include <optional>
#include <thread>

namespace chroniclepulse::detail {

struct PreheatedCandidate {
    SegmentId target_segment_id = kInvalidSegmentId;
    std::filesystem::path temp_path;
    FileMapping mapping;
    std::filesystem::path idx_temp_path;
    FileMapping idx_mapping;
};

#if CHRONICLEPULSE_ENABLE_PREHEATER

class SegmentPreheater {
public:
    SegmentPreheater(std::filesystem::path segments_dir,
                     std::filesystem::path indexes_dir,
                     uint64_t segment_capacity,
                     uint32_t index_spacing,
                     bool enable_sparse_index,
                     PreheaterConfig config,
                     const ControlBlockHandle* control);
    ~SegmentPreheater();

    SegmentPreheater(const SegmentPreheater&) = delete;
    SegmentPreheater& operator=(const SegmentPreheater&) = delete;

    void start();
    void stop() noexcept;

    [[nodiscard]] std::optional<PreheatedCandidate> try_claim(SegmentId expected_next_seg_id) noexcept;
    void notify_hint() noexcept;

private:
    void worker_loop(size_t worker_id);
    void unpin_from_single_hot_core() noexcept;
    [[nodiscard]] Result<PreheatedCandidate> prepare_candidate(SegmentId target_seg_id);

    std::filesystem::path segments_dir_;
    std::filesystem::path indexes_dir_;
    uint64_t segment_capacity_ = 0;
    uint32_t index_spacing_ = 64;
    bool enable_sparse_index_ = true;
    PreheaterConfig config_{};
    const ControlBlockHandle* control_ = nullptr;

    static constexpr size_t kMaxWorkers = 4;

    std::atomic<bool> running_{false};
    std::atomic<uint32_t> target_lanes_{1U};
    std::array<std::thread, kMaxWorkers> workers_{};

    std::mutex mu_;
    std::condition_variable cv_;
    size_t spawned_workers_ = 0;
    uint64_t wake_epoch_ = 0;
    size_t in_flight_ = 0;
    std::deque<PreheatedCandidate> ready_queue_;
};

#else

class SegmentPreheater {
public:
    SegmentPreheater(std::filesystem::path,
                     std::filesystem::path,
                     uint64_t,
                     uint32_t,
                     bool,
                     PreheaterConfig,
                     const ControlBlockHandle*) {}
    void start() {}
    void stop() noexcept {}
    [[nodiscard]] std::optional<PreheatedCandidate> try_claim(SegmentId) noexcept {
        return std::nullopt;
    }
    void notify_hint() noexcept {}
};

#endif

}  // namespace chroniclepulse::detail
