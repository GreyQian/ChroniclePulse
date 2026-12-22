#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sched.h>
#include <sstream>
#include <string>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <vector>

namespace chroniclepulse::bench {

[[nodiscard]] inline uint64_t monotonic_ns() noexcept {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
           static_cast<uint64_t>(ts.tv_nsec);
}

inline bool pin_current_thread_to_cpu(int cpu_id) noexcept {
    if (cpu_id < 0) {
        return false;
    }
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(static_cast<size_t>(cpu_id), &set);
    return ::sched_setaffinity(0, sizeof(set), &set) == 0;
}

// HDR-style log-linear latency histogram covering [0, 10s] with 256 sub-buckets per power-of-two
// octave (~0.39% max relative bucket error, exact 1 ns resolution up to 512 ns, O(1) record!).
class LatencyHistogram {
public:
    static constexpr uint32_t kSubBucketBits = 8;  // 256 sub-buckets per octave
    static constexpr uint32_t kSubBuckets = 1U << kSubBucketBits;
    static constexpr uint32_t kNumOctaves = 27;    // Up to 2^(26+8) = ~17.1 seconds
    static constexpr uint64_t kMaxTrackableNs = 10'000'000'000ULL;
    static constexpr size_t kTotalBuckets = (kNumOctaves + 1) * kSubBuckets;

    LatencyHistogram() { reset(); }

    void reset() noexcept {
        buckets_.fill(0);
        count_ = 0;
        over_range_ = 0;
        min_ns_ = std::numeric_limits<uint64_t>::max();
        max_ns_ = 0;
        sum_ns_ = 0;
    }

    inline void record(uint64_t ns) noexcept {
        ++count_;
        sum_ns_ += ns;
        if (ns < min_ns_) min_ns_ = ns;
        if (ns > max_ns_) max_ns_ = ns;
        if (ns > kMaxTrackableNs) {
            ++over_range_;
            ++buckets_.back();
            return;
        }
        ++buckets_[value_to_index(ns)];
    }

    void merge(const LatencyHistogram& other) noexcept {
        if (other.count_ == 0) return;
        for (size_t i = 0; i < kTotalBuckets; ++i) {
            buckets_[i] += other.buckets_[i];
        }
        count_ += other.count_;
        over_range_ += other.over_range_;
        sum_ns_ += other.sum_ns_;
        if (other.min_ns_ < min_ns_) min_ns_ = other.min_ns_;
        if (other.max_ns_ > max_ns_) max_ns_ = other.max_ns_;
    }

    [[nodiscard]] uint64_t count() const noexcept { return count_; }
    [[nodiscard]] uint64_t over_range() const noexcept { return over_range_; }
    [[nodiscard]] uint64_t min_ns() const noexcept { return count_ ? min_ns_ : 0; }
    [[nodiscard]] uint64_t max_ns() const noexcept { return max_ns_; }
    [[nodiscard]] double mean_ns() const noexcept {
        return count_ ? static_cast<double>(sum_ns_) / static_cast<double>(count_) : 0.0;
    }

    [[nodiscard]] uint64_t percentile_ns(double p) const noexcept {
        if (count_ == 0) return 0;
        if (p <= 0.0) return min_ns_;
        if (p >= 100.0) return max_ns_;
        uint64_t target = static_cast<uint64_t>(std::ceil((p / 100.0) * static_cast<double>(count_)));
        if (target == 0) target = 1;
        uint64_t acc = 0;
        for (size_t i = 0; i < kTotalBuckets; ++i) {
            acc += buckets_[i];
            if (acc >= target) {
                uint64_t val = index_to_upper_ns(i);
                return std::min(val, max_ns_);
            }
        }
        return max_ns_;
    }

    [[nodiscard]] std::string summary_us() const {
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(3)
            << "n=" << count_
            << " p50=" << (static_cast<double>(percentile_ns(50.0)) / 1000.0) << "us"
            << " p99=" << (static_cast<double>(percentile_ns(99.0)) / 1000.0) << "us"
            << " p99.9=" << (static_cast<double>(percentile_ns(99.9)) / 1000.0) << "us"
            << " max=" << (static_cast<double>(max_ns_) / 1000.0) << "us"
            << " over=" << over_range_;
        return oss.str();
    }

private:
    static inline size_t value_to_index(uint64_t v) noexcept {
        if (v < kSubBuckets) {
            return static_cast<size_t>(v);
        }
        uint32_t msb = 63U - static_cast<uint32_t>(__builtin_clzll(v));
        uint32_t octave = msb - kSubBucketBits + 1;
        if (octave >= kNumOctaves) {
            return kTotalBuckets - 1;
        }
        uint32_t shift = octave - 1;
        uint32_t sub = static_cast<uint32_t>((v >> shift) & (kSubBuckets - 1));
        // Wait: for v in [2^8, 2^9), msb=8, octave=1, shift=0, (v >> 0) & 255 in [0..255] -> bucket 256..511!
        return static_cast<size_t>(octave) * kSubBuckets + sub;
    }

    static inline uint64_t index_to_upper_ns(size_t idx) noexcept {
        if (idx < kSubBuckets) {
            return static_cast<uint64_t>(idx);
        }
        uint32_t octave = static_cast<uint32_t>(idx / kSubBuckets);
        uint32_t sub = static_cast<uint32_t>(idx % kSubBuckets);
        uint32_t shift = octave - 1;
        uint64_t base = (uint64_t{kSubBuckets} + sub) << shift;
        uint64_t step = 1ULL << shift;
        return base + step - 1;
    }

    std::array<uint64_t, kTotalBuckets> buckets_{};
    uint64_t count_ = 0;
    uint64_t over_range_ = 0;
    uint64_t min_ns_ = std::numeric_limits<uint64_t>::max();
    uint64_t max_ns_ = 0;
    uint64_t sum_ns_ = 0;
};

struct ResourceSnapshot {
    double user_cpu_sec = 0.0;
    double sys_cpu_sec = 0.0;
    long minor_faults = 0;
    long major_faults = 0;
    long vol_ctx_switches = 0;
    long invol_ctx_switches = 0;
    uint64_t pss_kib = 0;
    uint64_t rss_kib = 0;
    size_t open_fds = 0;
    size_t vma_count = 0;
};

inline uint64_t read_proc_kib_field(const std::string& path, const std::string& key) {
    std::ifstream ifs(path);
    std::string line;
    while (std::getline(ifs, line)) {
        if (line.rfind(key, 0) == 0) {
            std::istringstream iss(line.substr(key.size()));
            uint64_t val = 0;
            iss >> val;
            return val;
        }
    }
    return 0;
}

inline ResourceSnapshot sample_self_resources() {
    ResourceSnapshot s;
    struct rusage ru{};
    if (::getrusage(RUSAGE_SELF, &ru) == 0) {
        s.user_cpu_sec = static_cast<double>(ru.ru_utime.tv_sec) +
                         static_cast<double>(ru.ru_utime.tv_usec) * 1e-6;
        s.sys_cpu_sec = static_cast<double>(ru.ru_stime.tv_sec) +
                        static_cast<double>(ru.ru_stime.tv_usec) * 1e-6;
        s.minor_faults = ru.ru_minflt;
        s.major_faults = ru.ru_majflt;
        s.vol_ctx_switches = ru.ru_nvcsw;
        s.invol_ctx_switches = ru.ru_nivcsw;
    }
    s.pss_kib = read_proc_kib_field("/proc/self/smaps_rollup", "Pss:");
    s.rss_kib = read_proc_kib_field("/proc/self/status", "VmRSS:");

    std::error_code ec;
    for (const auto& _ : std::filesystem::directory_iterator("/proc/self/fd", ec)) {
        (void)_;
        ++s.open_fds;
    }
    std::ifstream maps("/proc/self/maps");
    std::string line;
    while (std::getline(maps, line)) {
        ++s.vma_count;
    }
    return s;
}

struct DiskUsage {
    uint64_t logical_bytes = 0;
    uint64_t allocated_bytes = 0;
    size_t segment_files = 0;
};

inline DiskUsage sample_dir_disk_usage(const std::filesystem::path& dir) {
    DiskUsage du;
    std::error_code ec;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        struct stat st{};
        if (::stat(entry.path().c_str(), &st) == 0) {
            du.logical_bytes += static_cast<uint64_t>(st.st_size);
            du.allocated_bytes += static_cast<uint64_t>(st.st_blocks) * 512ULL;
        }
        auto fname = entry.path().filename().string();
        if (fname.rfind("seg_", 0) == 0 && fname.size() == 18 && fname.compare(14, 4, ".cpq") == 0) {
            ++du.segment_files;
        }
    }
    return du;
}

// Header placed at start of every benchmark payload (>= 32 bytes).
struct BenchPayloadHeader {
    uint64_t t0_ns;        // Scheduled emit time (CLOCK_MONOTONIC)
    uint64_t t1_ns;        // Actual append entry time (CLOCK_MONOTONIC)
    uint32_t producer_id;
    uint32_t flags;        // Bit 0: steady-state sample (1) vs warmup (0)
    uint64_t local_seq;
};
static_assert(sizeof(BenchPayloadHeader) == 32);

}  // namespace chroniclepulse::bench
