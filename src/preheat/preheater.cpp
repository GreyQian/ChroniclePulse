#include "preheat/preheater.hpp"
#include "core/record_format.hpp"
#include "index/sparse_index.hpp"
#include "storage/filesystem.hpp"

#include <algorithm>
#include <chrono>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>

namespace chroniclepulse::detail {

#if CHRONICLEPULSE_ENABLE_PREHEATER

namespace {
std::atomic<uint64_t> g_preheat_nonce{1};
}

SegmentPreheater::SegmentPreheater(std::filesystem::path segments_dir,
                                   std::filesystem::path indexes_dir,
                                   uint64_t segment_capacity,
                                   uint32_t index_spacing,
                                   bool enable_sparse_index,
                                   PreheaterConfig config,
                                   const ControlBlockHandle* control)
    : segments_dir_(std::move(segments_dir)),
      indexes_dir_(std::move(indexes_dir)),
      segment_capacity_(segment_capacity),
      index_spacing_(index_spacing),
      enable_sparse_index_(enable_sparse_index),
      config_(config),
      control_(control) {}

SegmentPreheater::~SegmentPreheater() {
    stop();
}

void SegmentPreheater::start() {
    if (!config_.enabled || control_ == nullptr || !control_->valid()) {
        return;
    }
    bool expected = false;
    if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }
    worker_ = std::thread(&SegmentPreheater::worker_loop, this);
}

void SegmentPreheater::stop() noexcept {
    bool expected = true;
    if (running_.compare_exchange_strong(expected, false, std::memory_order_acq_rel)) {
        cv_.notify_all();
        cv_ready_.notify_all();
        if (worker_.joinable()) {
            worker_.join();
        }
    }
    std::lock_guard<std::mutex> lk(mu_);
    preparing_ = false;
    if (ready_.has_value()) {
        ready_->mapping.reset();
        ::unlink(ready_->temp_path.c_str());
        if (!ready_->idx_temp_path.empty()) {
            ready_->idx_mapping.reset();
            ::unlink(ready_->idx_temp_path.c_str());
        }
        ready_.reset();
    }
}

void SegmentPreheater::notify_hint() noexcept {
    cv_.notify_one();
}

std::optional<PreheatedCandidate> SegmentPreheater::try_claim(
    SegmentId expected_next_seg_id) noexcept {
    std::unique_lock<std::mutex> lk(mu_);
    if (!ready_.has_value() && preparing_ && running_.load(std::memory_order_acquire)) {
        // Background worker is ALREADY mid-fallocate/prefault for the next segment!
        // Waiting a few ms for the in-flight candidate avoids competing foreground+background
        // 64 MiB allocations and eliminates 16,384 foreground minor page faults at >2.5 GiB/s.
        cv_ready_.wait_for(lk, std::chrono::milliseconds(20), [&]() {
            return ready_.has_value() || !preparing_ || !running_.load(std::memory_order_acquire);
        });
    }
    if (!ready_.has_value()) {
        return std::nullopt;
    }
    if (ready_->target_segment_id > expected_next_seg_id) {
        return std::nullopt;
    }
    PreheatedCandidate claimed = std::move(*ready_);
    ready_.reset();
    lk.unlock();
    cv_.notify_one();
    claimed.target_segment_id = expected_next_seg_id;
    return claimed;
}

Result<PreheatedCandidate> SegmentPreheater::prepare_candidate(SegmentId target_seg_id) {
    const uint64_t nonce = g_preheat_nonce.fetch_add(1, std::memory_order_relaxed);
    auto cand_path = segments_dir_ /
                     ("cand_preheat_" + std::to_string(cached_pid()) + "_" +
                      std::to_string(nonce) + ".tmp");

    auto fd_res = open_cloexec(cand_path, O_CREAT | O_EXCL | O_RDWR, 0644);
    if (!fd_res) {
        return fd_res.status();
    }
    auto alloc = fallocate_full(fd_res.value().get(), segment_capacity_);
    if (!alloc.ok()) {
        fd_res.value().reset();
        ::unlink(cand_path.c_str());
        return alloc;
    }

    auto map_res = FileMapping::map_fd(std::move(fd_res.value()), segment_capacity_, true);
    if (!map_res) {
        ::unlink(cand_path.c_str());
        return map_res.status();
    }

    FileMapping mapping = std::move(map_res.value());
    if (config_.prefault_pages) {
        mapping.prefault_zero_pages(0);
    }

    // Also preallocate & prefault the companion sparse index file in the background!
    std::filesystem::path idx_cand_path;
    FileMapping idx_mapping;
    if (enable_sparse_index_) {
        const uint64_t idx_size =
            SparseIndex::file_size_for_segment(segment_capacity_, index_spacing_);
        idx_cand_path = indexes_dir_ /
                        ("idx_preheat_" + std::to_string(cached_pid()) + "_" +
                         std::to_string(nonce) + ".tmp");
        auto ifd = open_cloexec(idx_cand_path, O_CREAT | O_EXCL | O_RDWR, 0644);
        if (ifd.ok()) {
            if (fallocate_full(ifd.value().get(), idx_size).ok()) {
                auto imap = FileMapping::map_fd(std::move(ifd.value()), idx_size, true);
                if (imap.ok()) {
                    idx_mapping = std::move(imap.value());
                    if (config_.prefault_pages) {
                        idx_mapping.prefault_zero_pages(0);
                    }
                } else {
                    ::unlink(idx_cand_path.c_str());
                    idx_cand_path.clear();
                }
            } else {
                ifd.value().reset();
                ::unlink(idx_cand_path.c_str());
                idx_cand_path.clear();
            }
        } else {
            idx_cand_path.clear();
        }
    }

    return PreheatedCandidate{target_seg_id, std::move(cand_path), std::move(mapping),
                              std::move(idx_cand_path), std::move(idx_mapping)};
}

void SegmentPreheater::worker_loop() {
    // If the creator thread pinned itself to a single hot CPU core before opening the queue or
    // creating an appender, Linux std::thread inherits that 1-CPU affinity mask. Unpin the
    // background preheater onto other online CPUs so background fallocate/prefault never
    // preempts the pinned producer hot thread.
    {
        cpu_set_t cur;
        CPU_ZERO(&cur);
        if (::pthread_getaffinity_np(::pthread_self(), sizeof(cpu_set_t), &cur) == 0 &&
            CPU_COUNT(&cur) == 1) {
            long ncpus = ::sysconf(_SC_NPROCESSORS_ONLN);
            if (ncpus > 1) {
                cpu_set_t bg;
                CPU_ZERO(&bg);
                const long max_cpus = std::min<long>(ncpus, CPU_SETSIZE);
                for (long c = 0; c < max_cpus; ++c) {
                    if (!CPU_ISSET(static_cast<size_t>(c), &cur)) {
                        CPU_SET(static_cast<size_t>(c), &bg);
                    }
                }
                if (CPU_COUNT(&bg) > 0) {
                    (void)::pthread_setaffinity_np(::pthread_self(), sizeof(cpu_set_t), &bg);
                }
            }
        }
    }

    const double ratio = (config_.trigger_ratio > 0.0 && config_.trigger_ratio <= 1.0)
                             ? config_.trigger_ratio
                             : 0.70;
    const uint64_t trigger_offset =
        static_cast<uint64_t>(static_cast<double>(segment_capacity_) * ratio);
    // Low-overhead check cadence (default 2 ms instead of 200 us, woken immediately on claim!)
    const auto sleep_dur = std::chrono::microseconds(
        config_.poll_interval_us >= 1000 ? config_.poll_interval_us : 2000);

    while (running_.load(std::memory_order_acquire)) {
        const ControlBlock* cb = control_->block();
        if (cb == nullptr) {
            break;
        }
        const SegmentId active_seg =
            std::atomic_ref<uint64_t>(const_cast<uint64_t&>(cb->active_segment_id))
                .load(std::memory_order_acquire);
        const uint64_t tail_off =
            std::atomic_ref<uint64_t>(const_cast<uint64_t&>(cb->tail_offset))
                .load(std::memory_order_acquire);

        bool need_prepare = false;
        {
            std::unique_lock<std::mutex> lk(mu_);
            if (!ready_.has_value()) {
                // Respect trigger_offset on segment 0 so tiny single-segment queues never waste
                // disk/RAM on an unused candidate; once the stream has rolled (active_seg >= 1),
                // start preheating active_seg + 1 immediately at 0% after claim!
                if (active_seg >= 1 || tail_off >= trigger_offset ||
                    trigger_offset <= kSegmentHeaderSize) {
                    need_prepare = true;
                    preparing_ = true;
                }
            }
            if (!need_prepare) {
                cv_.wait_for(lk, sleep_dur, [&]() {
                    return !running_.load(std::memory_order_acquire);
                });
                continue;
            }
        }

        auto cand_res = prepare_candidate(active_seg + 1);
        if (cand_res.ok()) {
            {
                std::lock_guard<std::mutex> lk(mu_);
                preparing_ = false;
                if (!ready_.has_value() && running_.load(std::memory_order_acquire)) {
                    ready_ = std::move(cand_res.value());
                } else {
                    cand_res.value().mapping.reset();
                    ::unlink(cand_res.value().temp_path.c_str());
                    if (!cand_res.value().idx_temp_path.empty()) {
                        cand_res.value().idx_mapping.reset();
                        ::unlink(cand_res.value().idx_temp_path.c_str());
                    }
                }
            }
            cv_ready_.notify_all();
        } else {
            std::unique_lock<std::mutex> lk(mu_);
            preparing_ = false;
            cv_ready_.notify_all();
            cv_.wait_for(lk, std::chrono::milliseconds(10), [&]() {
                return !running_.load(std::memory_order_acquire);
            });
        }
    }
}

#endif

}  // namespace chroniclepulse::detail
