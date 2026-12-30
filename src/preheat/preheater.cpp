#include "preheat/preheater.hpp"
#include "core/record_format.hpp"
#include "index/sparse_index.hpp"
#include "storage/filesystem.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

namespace chroniclepulse::detail {

#if CHRONICLEPULSE_ENABLE_PREHEATER

namespace {
std::atomic<uint64_t> g_preheat_nonce{1};

inline uint64_t monotonic_now_ns() noexcept {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
           static_cast<uint64_t>(ts.tv_nsec);
}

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

void prefault_raw_range(uint8_t* base, uint64_t start_off, uint64_t len) noexcept {
    if (base == nullptr || len == 0) {
        return;
    }
#ifdef MADV_POPULATE_WRITE
    int rc = 0;
    do {
        rc = ::madvise(base + start_off, static_cast<size_t>(len), MADV_POPULATE_WRITE);
    } while (rc != 0 && errno == EINTR);
    if (rc == 0) {
        return;
    }
#endif
    volatile uint64_t* words = reinterpret_cast<volatile uint64_t*>(base);
    const uint64_t end = start_off + len;
    for (uint64_t pos = start_off; pos + sizeof(uint64_t) <= end; pos += kPageSize) {
        words[pos / sizeof(uint64_t)] = 0ULL;
    }
}

uint32_t max_preheat_lanes_for_host() noexcept {
    const long ncpus = ::sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpus >= 12) {
        return 6U;  // 4 efficiency lanes + up to 2 idle upper P-core overflow lanes (>4 GiB/s)
    }
    if (ncpus >= 8) {
        return 4U;
    }
    if (ncpus >= 4) {
        return 2U;
    }
    return 1U;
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

void SegmentPreheater::spawn_workers_locked(uint32_t desired_lanes) noexcept {
    if (!running_.load(std::memory_order_acquire)) {
        return;
    }
    const uint32_t host_max = std::min<uint32_t>(
        static_cast<uint32_t>(kMaxWorkers), max_preheat_lanes_for_host());
    const uint32_t clamped = std::min<uint32_t>(host_max, std::max<uint32_t>(1U, desired_lanes));
    const uint32_t cur = target_lanes_.load(std::memory_order_relaxed);
    if (clamped <= cur && spawned_workers_ >= static_cast<size_t>(clamped)) {
        return;
    }
    target_lanes_.store(std::max(cur, clamped), std::memory_order_release);
    while (spawned_workers_ < static_cast<size_t>(target_lanes_.load(std::memory_order_relaxed)) &&
           spawned_workers_ < kMaxWorkers) {
        const size_t wid = spawned_workers_;
        try {
            workers_[wid] = std::thread(&SegmentPreheater::worker_loop, this, wid);
            ++spawned_workers_;
        } catch (...) {
            target_lanes_.store(static_cast<uint32_t>(std::max<size_t>(1U, spawned_workers_)),
                                std::memory_order_release);
            break;
        }
    }
}

void SegmentPreheater::start() {
    if (!config_.enabled || control_ == nullptr || !control_->valid()) {
        return;
    }
    bool expected = false;
    if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }
    std::lock_guard<std::mutex> lk(mu_);
    target_lanes_.store(1U, std::memory_order_release);
    spawned_workers_ = 0;
    last_sample_seg_ = kInvalidSegmentId;
    last_sample_off_ = 0;
    last_sample_ns_ = 0;
    ewma_bytes_per_ms_ = 0.0;
    try {
        workers_[0] = std::thread(&SegmentPreheater::worker_loop, this, 0);
        spawned_workers_ = 1;
    } catch (...) {
        running_.store(false, std::memory_order_release);
    }
}

void SegmentPreheater::stop() noexcept {
    bool expected = true;
    if (running_.compare_exchange_strong(expected, false, std::memory_order_acq_rel)) {
        std::array<std::thread, kMaxWorkers> to_join{};
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (size_t i = 0; i < kMaxWorkers; ++i) {
                to_join[i] = std::move(workers_[i]);
            }
            spawned_workers_ = 0;
            ++wake_epoch_;
        }
        cv_.notify_all();
        for (auto& th : to_join) {
            if (th.joinable()) {
                th.join();
            }
        }
    }
    std::lock_guard<std::mutex> lk(mu_);
    in_flight_ = 0;
    target_lanes_.store(1U, std::memory_order_relaxed);
    last_sample_seg_ = kInvalidSegmentId;
    ewma_bytes_per_ms_ = 0.0;
    coop_ = {};
    while (!ready_queue_.empty()) {
        destroy_candidate_files(ready_queue_.front());
        ready_queue_.pop_front();
    }
}

void SegmentPreheater::notify_hint() noexcept {
    {
        std::lock_guard<std::mutex> lk(mu_);
        ++wake_epoch_;
    }
    cv_.notify_all();
}

std::optional<PreheatedCandidate> SegmentPreheater::try_claim(
    SegmentId expected_next_seg_id) noexcept {
    std::unique_lock<std::mutex> lk(mu_, std::try_to_lock);
    if (!lk.owns_lock()) {
        return std::nullopt;
    }
    if (ready_queue_.empty()) {
        // Reactive backstop: if a miss still occurs, escalate lanes 1 -> 2 -> 4 -> 6.
        if (expected_next_seg_id >= 1 && running_.load(std::memory_order_acquire)) {
            const uint32_t cur_lanes = target_lanes_.load(std::memory_order_relaxed);
            const uint32_t next_lanes = (cur_lanes < 4U) ? (cur_lanes * 2U) : 6U;
            spawn_workers_locked(next_lanes);
        }
        ++wake_epoch_;
        lk.unlock();
        cv_.notify_all();
        return std::nullopt;
    }

    PreheatedCandidate claimed = std::move(ready_queue_.front());
    ready_queue_.pop_front();
    ++wake_epoch_;
    lk.unlock();
    cv_.notify_all();
    claimed.target_segment_id = expected_next_seg_id;
    return claimed;
}

bool SegmentPreheater::help_coop_prefault_locked(std::unique_lock<std::mutex>& lk) noexcept {
    if (!coop_.active || coop_.next_offset >= coop_.total_size) {
        return false;
    }
    const uint64_t off = coop_.next_offset;
    const uint64_t len = std::min(coop_.chunk_size, coop_.total_size - off);
    uint8_t* const ptr = coop_.ptr;
    coop_.next_offset = off + len;
    ++coop_.active_helpers;
    lk.unlock();

    prefault_raw_range(ptr, off, len);

    lk.lock();
    if (coop_.active_helpers > 0) {
        --coop_.active_helpers;
    }
    if (coop_.active_helpers == 0 && coop_.next_offset >= coop_.total_size) {
        cv_.notify_all();
    }
    return true;
}

Result<PreheatedCandidate> SegmentPreheater::prepare_candidate(SegmentId target_seg_id,
                                                               bool cooperative_prefault) {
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
        bool did_coop = false;
        if (cooperative_prefault && segment_capacity_ >= 16ULL * 1024ULL * 1024ULL) {
            std::unique_lock<std::mutex> lk(mu_);
            const size_t lanes = std::max<size_t>(1U, spawned_workers_);
            if (!coop_.active && lanes >= 2U) {
                // Cap cooperative first-segment prefault to at most 4 chunks (uses all 4 E-cores on
                // 4-lane b=8 bursts while leaving P-core overflow lanes 4..5 free on 6-lane 4KiB!).
                const size_t coop_lanes = std::min<size_t>(lanes, 4U);
                const uint64_t raw_chunk = segment_capacity_ / coop_lanes;
                const uint64_t aligned_chunk =
                    std::max<uint64_t>(kPageSize, (raw_chunk + kPageSize - 1ULL) & ~(kPageSize - 1ULL));
                coop_.active = true;
                coop_.ptr = mapping.mutable_data();
                coop_.total_size = segment_capacity_;
                coop_.chunk_size = aligned_chunk;
                coop_.next_offset = 0;
                coop_.active_helpers = 0;
                ++wake_epoch_;
                did_coop = true;
                cv_.notify_all();

                while (help_coop_prefault_locked(lk)) {
                }
                cv_.wait(lk, [&]() { return coop_.active_helpers == 0; });
                coop_.active = false;
                coop_.ptr = nullptr;
            }
        }
        if (!did_coop) {
            mapping.prefault_zero_pages(0);
        }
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
                        // Cap sparse index prefaulting to 64 KiB (16 pages) to avoid 100+ wasted
                        // page faults per segment on medium/large payload streams.
                        idx_mapping.prefault_zero_pages(
                            0, std::min<uint64_t>(idx_size, 64ULL * 1024ULL));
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

void SegmentPreheater::pin_worker_core(size_t worker_id) noexcept {
    cpu_set_t cur;
    CPU_ZERO(&cur);
    if (::pthread_getaffinity_np(::pthread_self(), sizeof(cpu_set_t), &cur) != 0) {
        return;
    }
    const long ncpus = ::sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpus <= 1) {
        return;
    }
    const long max_cpus = std::min<long>(ncpus, CPU_SETSIZE);
    const bool single_hot_inherited = (CPU_COUNT(&cur) == 1);

    // On >= 12-CPU hybrid hosts (e.g. 6P/12T + 4E = 16T):
    // - Lanes 0..3 -> upper 25% CPUs (efficiency/housekeeping cores [12..15]).
    // - Overflow lanes 4..5 (spawned only at >4 GiB/s) -> upper-middle primary P-cores ([10], [8]),
    //   steering clear of lower hot producer/consumer cores [0..6] and their SMT siblings.
    if (max_cpus >= 12) {
        const long start_e = (max_cpus * 3) / 4;
        if (worker_id < 4U) {
            cpu_set_t upper;
            CPU_ZERO(&upper);
            for (long c = start_e; c < max_cpus; ++c) {
                const bool allowed = single_hot_inherited
                                         ? !CPU_ISSET(static_cast<size_t>(c), &cur)
                                         : CPU_ISSET(static_cast<size_t>(c), &cur);
                if (allowed) {
                    CPU_SET(static_cast<size_t>(c), &upper);
                }
            }
            if (CPU_COUNT(&upper) > 0 &&
                ::pthread_setaffinity_np(::pthread_self(), sizeof(cpu_set_t), &upper) == 0) {
                return;
            }
        } else {
            // Overflow lane 4 -> start_e - 2 (CPU 10 on 16T); lane 5 -> start_e - 4 (CPU 8 on 16T).
            const long step = static_cast<long>(worker_id - 3U) * 2L;
            const long preferred = start_e - step;
            if (preferred >= 4 && preferred < start_e) {
                const bool allowed = single_hot_inherited
                                         ? !CPU_ISSET(static_cast<size_t>(preferred), &cur)
                                         : CPU_ISSET(static_cast<size_t>(preferred), &cur);
                if (allowed) {
                    cpu_set_t pset;
                    CPU_ZERO(&pset);
                    CPU_SET(static_cast<size_t>(preferred), &pset);
                    if (::pthread_setaffinity_np(::pthread_self(), sizeof(cpu_set_t), &pset) == 0) {
                        return;
                    }
                }
            }
            // Fallback for overflow lanes: upper half excluding hot single core.
            cpu_set_t upper_half;
            CPU_ZERO(&upper_half);
            for (long c = max_cpus / 2; c < max_cpus; ++c) {
                const bool allowed = single_hot_inherited
                                         ? !CPU_ISSET(static_cast<size_t>(c), &cur)
                                         : CPU_ISSET(static_cast<size_t>(c), &cur);
                if (allowed) {
                    CPU_SET(static_cast<size_t>(c), &upper_half);
                }
            }
            if (CPU_COUNT(&upper_half) > 0 &&
                ::pthread_setaffinity_np(::pthread_self(), sizeof(cpu_set_t), &upper_half) == 0) {
                return;
            }
        }
    } else if (max_cpus >= 8 && single_hot_inherited) {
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

    if (single_hot_inherited) {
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

void SegmentPreheater::worker_loop(size_t worker_id) {
    pin_worker_core(worker_id);

    const double ratio = (config_.trigger_ratio > 0.0 && config_.trigger_ratio <= 1.0)
                             ? config_.trigger_ratio
                             : 0.70;
    const uint64_t trigger_offset =
        static_cast<uint64_t>(static_cast<double>(segment_capacity_) * ratio);
    // Respect config_.poll_interval_us down to 200 us (do NOT clamp <1000 up to 2000 us!).
    const uint32_t poll_us =
        (config_.poll_interval_us >= 200U) ? config_.poll_interval_us : 200U;
    const uint32_t relaxed_poll_us = std::max<uint32_t>(poll_us, 2000U);

    // 1 GiB/s in bytes/ms = 1,073,741.824 B/ms.
    constexpr double kBytesPerMsPerGiB = 1024.0 * 1024.0 * 1.024;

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
        bool use_coop_prefault = false;
        {
            std::unique_lock<std::mutex> lk(mu_);

            // First: assist any active cooperative urgent first-segment prefault before starting new work.
            if (help_coop_prefault_locked(lk)) {
                continue;
            }

            // Update write velocity estimator (bytes/ms) to detect fast streams BEFORE seg0 rolls!
            const uint64_t now_ns = monotonic_now_ns();
            if (last_sample_seg_ == kInvalidSegmentId) {
                last_sample_seg_ = active_seg;
                last_sample_off_ = tail_off;
                last_sample_ns_ = now_ns;
            } else if (now_ns > last_sample_ns_) {
                const double dt_ms = static_cast<double>(now_ns - last_sample_ns_) * 1e-6;
                if (dt_ms >= 0.35 || active_seg > last_sample_seg_) {
                    uint64_t delta_bytes = 0;
                    if (active_seg == last_sample_seg_) {
                        if (tail_off > last_sample_off_) {
                            delta_bytes = tail_off - last_sample_off_;
                        }
                    } else if (active_seg > last_sample_seg_) {
                        const uint64_t usable = (segment_capacity_ > kSegmentHeaderSize)
                                                    ? (segment_capacity_ - kSegmentHeaderSize)
                                                    : 0ULL;
                        const uint64_t full_segs = active_seg - last_sample_seg_;
                        const uint64_t base_delta = full_segs * usable + tail_off;
                        delta_bytes =
                            (base_delta > last_sample_off_) ? (base_delta - last_sample_off_) : 0ULL;
                    }
                    if (delta_bytes > 0 && dt_ms > 0.0) {
                        const double inst_v = static_cast<double>(delta_bytes) / dt_ms;
                        ewma_bytes_per_ms_ = (ewma_bytes_per_ms_ <= 0.0)
                                                 ? inst_v
                                                 : (0.6 * inst_v + 0.4 * ewma_bytes_per_ms_);
                        last_sample_seg_ = active_seg;
                        last_sample_off_ = tail_off;
                        last_sample_ns_ = now_ns;
                    } else if (dt_ms >= 25.0) {
                        ewma_bytes_per_ms_ *= 0.5;
                        last_sample_seg_ = active_seg;
                        last_sample_off_ = tail_off;
                        last_sample_ns_ = now_ns;
                    }
                }
            }

            // Predictive lane escalation BEFORE first miss (slow/idle queues remain at 1 lane!).
            // Keep 6-lane P-core overflow threshold at 3.8 GiB/s so 64B b=8 (1.8-2.7 GiB/s) stays
            // strictly on 4 E-cores while 4KiB (5.8-6.6 GiB/s) immediately escalates to 6 lanes.
            if (ewma_bytes_per_ms_ >= 3.8 * kBytesPerMsPerGiB) {
                spawn_workers_locked(6U);  // 4E + 2P (~6.72 GiB/s under load)
            } else if (ewma_bytes_per_ms_ >= 1.5 * kBytesPerMsPerGiB) {
                spawn_workers_locked(4U);  // 4E (~4.50 GiB/s under load)
            } else if (ewma_bytes_per_ms_ >= 0.55 * kBytesPerMsPerGiB) {
                spawn_workers_locked(2U);  // 2E (~2.7 GiB/s under load)
            }

            const uint64_t rem_bytes =
                (segment_capacity_ > tail_off) ? (segment_capacity_ - tail_off) : 0ULL;
            const double eta_ms = (ewma_bytes_per_ms_ >= 1.0)
                                      ? (static_cast<double>(rem_bytes) / ewma_bytes_per_ms_)
                                      : 1e9;
            const bool eta_urgent = (ewma_bytes_per_ms_ >= 200'000.0) && (eta_ms < 55.0);

            const uint32_t lanes = target_lanes_.load(std::memory_order_acquire);
            const bool turbo = (lanes > 1U);
            const size_t cap = static_cast<size_t>(lanes);
            const bool queue_full = (ready_queue_.size() + in_flight_ >= cap);
            if (!queue_full) {
                if (turbo || eta_urgent || tail_off >= trigger_offset ||
                    trigger_offset <= kSegmentHeaderSize) {
                    need_prepare = true;
                    // For urgent first-segment preheat (empty queue, 0 in flight, multi-lane active),
                    // cooperatively prefault disjoint chunks in parallel (29.5 ms -> ~12-15 ms)!
                    use_coop_prefault =
                        (active_seg == 0 && ready_queue_.empty() && in_flight_ == 0 &&
                         spawned_workers_ >= 2U && eta_urgent && !coop_.active);
                    ++in_flight_;
                }
            }
            if (!need_prepare) {
                // Adaptive CV wait: relax to >= 2ms when ready_queue_ is already full and roll is
                // not imminent (ETA > 80ms), or when below 50% progress on low-rate/idle streams;
                // stay at poll_us (200us) during initial seg0 velocity acquisition once writes start.
                const bool initial_seg0_probe =
                    (active_seg == 0 && tail_off > kSegmentHeaderSize && ewma_bytes_per_ms_ <= 0.0);
                const bool near_roll =
                    (eta_ms <= 80.0) || (tail_off >= (segment_capacity_ / 2ULL));
                const bool use_relaxed =
                    !initial_seg0_probe &&
                    ((queue_full && (eta_ms > 80.0 || worker_id > 0U)) ||
                     (!queue_full && !near_roll));
                const auto wait_dur =
                    std::chrono::microseconds(use_relaxed ? relaxed_poll_us : poll_us);
                const uint64_t seen_epoch = wake_epoch_;
                cv_.wait_for(lk, wait_dur, [&]() {
                    return !running_.load(std::memory_order_acquire) ||
                           wake_epoch_ != seen_epoch ||
                           (coop_.active && coop_.next_offset < coop_.total_size);
                });
                continue;
            }
        }

        auto cand_res = prepare_candidate(active_seg + 1, use_coop_prefault);
        if (cand_res.ok()) {
            std::lock_guard<std::mutex> lk(mu_);
            if (in_flight_ > 0) {
                --in_flight_;
            }
            const size_t cap = static_cast<size_t>(target_lanes_.load(std::memory_order_acquire));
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
