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
    void pin_worker_core(size_t worker_id) noexcept;
    void spawn_workers_locked(uint32_t desired_lanes) noexcept;
    [[nodiscard]] bool help_coop_prefault_locked(std::unique_lock<std::mutex>& lk) noexcept;
    [[nodiscard]] Result<PreheatedCandidate> prepare_candidate(SegmentId target_seg_id,
                                                               bool cooperative_prefault);

    std::filesystem::path segments_dir_;
    std::filesystem::path indexes_dir_;
    uint64_t segment_capacity_ = 0;
    uint32_t index_spacing_ = 64;
    bool enable_sparse_index_ = true;
    PreheaterConfig config_{};
    const ControlBlockHandle* control_ = nullptr;

    // 4 efficiency lanes + up to 2 opportunistic idle upper P-core overflow lanes (>4 GiB/s streams).
    static constexpr size_t kMaxWorkers = 6;

    std::atomic<bool> running_{false};
    std::atomic<uint32_t> target_lanes_{1U};
    std::array<std::thread, kMaxWorkers> workers_{};

    std::mutex mu_;
    std::condition_variable cv_;
    size_t spawned_workers_ = 0;
    uint64_t wake_epoch_ = 0;
    size_t in_flight_ = 0;
    std::deque<PreheatedCandidate> ready_queue_;

    // Predictive velocity estimator state (protected by mu_).
    SegmentId last_sample_seg_ = kInvalidSegmentId;
    uint64_t last_sample_off_ = 0;
    uint64_t last_sample_ns_ = 0;
    double ewma_bytes_per_ms_ = 0.0;

    // Cooperative parallel MADV_POPULATE_WRITE state for urgent first-segment preheat (protected by mu_).
    struct CoopPrefault {
        bool active = false;
        uint8_t* ptr = nullptr;
        uint64_t total_size = 0;
        uint64_t chunk_size = 0;
        uint64_t next_offset = 0;
        size_t active_helpers = 0;
    } coop_{};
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
