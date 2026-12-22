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

void destroy_candidate_files(PreheatedCandidate& c) noexcept {
    c.mapping.reset();
    if (!c.temp_path.empty()) {
        ::unlink(c.temp_path.c_str());
    }
    if (!c.idx_temp_path.empty()) {
        c.idx_mapping.reset();
        ::unlink(c.idx_temp_path.c_str());
    }
}
}  // namespace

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
    worker0_ = std::thread(&SegmentPreheater::worker_loop, this, 0);
}

void SegmentPreheater::stop() noexcept {
    bool expected = true;
    if (running_.compare_exchange_strong(expected, false, std::memory_order_acq_rel)) {
        cv_.notify_all();
        if (worker0_.joinable()) {
            worker0_.join();
        }
        std::thread w1;
        {
            std::lock_guard<std::mutex> lk(mu_);
            w1 = std::move(worker1_);
        }
        if (w1.joinable()) {
            w1.join();
        }
    }
    std::lock_guard<std::mutex> lk(mu_);
    in_flight_ = 0;
    while (!ready_queue_.empty()) {
        destroy_candidate_files(ready_queue_.front());
        ready_queue_.pop_front();
    }
}

void SegmentPreheater::notify_hint() noexcept {
    cv_.notify_all();
}

std::optional<PreheatedCandidate> SegmentPreheater::try_claim(
    SegmentId expected_next_seg_id) noexcept {
    std::unique_lock<std::mutex> lk(mu_, std::try_to_lock);
    if (!lk.owns_lock()) {
        return std::nullopt;
    }
    if (ready_queue_.empty()) {
        // High-bandwidth stream outpaced single preheater thread: elastically spawn a second
        // background preheat lane (max 2 buffered candidates) if multiple cores are available!
        if (expected_next_seg_id >= 1 &&
            !turbo_enabled_.load(std::memory_order_relaxed) &&
            running_.load(std::memory_order_acquire) &&
            ::sysconf(_SC_NPROCESSORS_ONLN) >= 4) {
            turbo_enabled_.store(true, std::memory_order_release);
            if (!worker1_.joinable()) {
                try {
                    worker1_ = std::thread(&SegmentPreheater::worker_loop, this, 1);
                } catch (...) {
                    turbo_enabled_.store(false, std::memory_order_relaxed);
                }
            }
        }
        lk.unlock();
        cv_.notify_all();
        return std::nullopt;
    }

    PreheatedCandidate claimed = std::move(ready_queue_.front());
    ready_queue_.pop_front();
    lk.unlock();
    cv_.notify_all();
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

void SegmentPreheater::unpin_from_single_hot_core() noexcept {
    cpu_set_t cur;
    CPU_ZERO(&cur);
    if (::pthread_getaffinity_np(::pthread_self(), sizeof(cpu_set_t), &cur) == 0 &&
        CPU_COUNT(&cur) == 1) {
        long ncpus = ::sysconf(_SC_NPROCESSORS_ONLN);
        if (ncpus > 1) {
            const long max_cpus = std::min<long>(ncpus, CPU_SETSIZE);
            // Prefer upper-numbered CPUs first (avoids lower-numbered hot cores and their SMT
            // siblings, and naturally lands on housekeeping/efficiency cores on hybrid CPUs).
            if (max_cpus >= 8) {
                cpu_set_t upper;
                CPU_ZERO(&upper);
                const long start_cpu = (max_cpus * 3) / 4;
                for (long c = start_cpu; c < max_cpus; ++c) {
                    if (!CPU_ISSET(static_cast<size_t>(c), &cur)) {
                        CPU_SET(static_cast<size_t>(c), &upper);
                    }
                }
                if (CPU_COUNT(&upper) > 0 &&
                    ::pthread_setaffinity_np(::pthread_self(), sizeof(cpu_set_t), &upper) == 0) {
                    return;
                }
            }
            cpu_set_t bg;
            CPU_ZERO(&bg);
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

void SegmentPreheater::worker_loop(size_t /*worker_id*/) {
    unpin_from_single_hot_core();

    const double ratio = (config_.trigger_ratio > 0.0 && config_.trigger_ratio <= 1.0)
                             ? config_.trigger_ratio
                             : 0.70;
    const uint64_t trigger_offset =
        static_cast<uint64_t>(static_cast<double>(segment_capacity_) * ratio);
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
            const bool turbo = turbo_enabled_.load(std::memory_order_acquire);
            const size_t cap = turbo ? 2U : 1U;
            if (ready_queue_.size() + in_flight_ < cap) {
                if (turbo || tail_off >= trigger_offset ||
                    trigger_offset <= kSegmentHeaderSize) {
                    need_prepare = true;
                    ++in_flight_;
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
            std::lock_guard<std::mutex> lk(mu_);
            if (in_flight_ > 0) {
                --in_flight_;
            }
            const size_t cap = turbo_enabled_.load(std::memory_order_acquire) ? 2U : 1U;
            if (ready_queue_.size() < cap && running_.load(std::memory_order_acquire)) {
                ready_queue_.push_back(std::move(cand_res.value()));
            } else {
                destroy_candidate_files(cand_res.value());
            }
        } else {
            std::unique_lock<std::mutex> lk(mu_);
            if (in_flight_ > 0) {
                --in_flight_;
            }
            cv_.wait_for(lk, std::chrono::milliseconds(10), [&]() {
                return !running_.load(std::memory_order_acquire);
            });
        }
    }
}

#endif

}  // namespace chroniclepulse::detail
