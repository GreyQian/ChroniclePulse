#include "bench_common.hpp"
#include "chroniclepulse/chroniclepulse.hpp"

#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <random>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace chroniclepulse;
using namespace chroniclepulse::bench;

namespace {

struct BenchConfig {
    std::string mode = "threads";  // threads | ipc | roll | replay | overhead | stability
    std::filesystem::path base_dir = "/tmp/cp_bench_run";
    size_t producers = 1;
    size_t consumers = 1;
    uint64_t warmup_msgs = 100'000;
    uint64_t measure_msgs = 1'000'000;
    size_t payload_bytes = 64;
    bool mixed_payload = false;
    uint64_t target_rate = 0;          // 0 = unthrottled capacity
    uint64_t segment_mb = 64;
    bool crc_on = true;
    std::string read_mode = "copy";    // copy | borrowed | drain
    std::string write_mode = "copy";   // copy | inplace | batch | exclusive
    size_t batch_size = 1;
    bool preheat_on = false;
    std::string wait_mode = "spin";    // spin | yield | hybrid | futex
    size_t repeats = 1;
    bool pin_cores = true;
    bool keep_dir = false;
    std::string worker_path;
};

// Prefer physical P-cores on Intel i5-12600KF (even logical CPUs 0,2,4,6,8,10), then HT siblings, then E-cores.
int pick_cpu(size_t idx, bool pin) {
    if (!pin) return -1;
    static constexpr int kOrder[] = {0, 2, 4, 6, 8, 10, 1, 3, 5, 7, 9, 11, 12, 13, 14, 15};
    return kOrder[idx % (sizeof(kOrder) / sizeof(kOrder[0]))];
}

WaitStrategyType parse_wait(const std::string& s) {
    if (s == "spin") return WaitStrategyType::BusySpin;
    if (s == "yield") return WaitStrategyType::Yield;
    if (s == "futex") return WaitStrategyType::Futex;
    return WaitStrategyType::Hybrid;
}

struct RunResult {
    double elapsed_sec = 0.0;
    double pub_msg_per_sec = 0.0;
    double eff_deliv_per_sec = 0.0;
    double payload_mib_per_sec = 0.0;
    double completion_pct = 0.0;
    uint64_t cold_first_ns = 0;
    uint64_t roll_count = 0;
    uint64_t preheat_hits = 0;
    uint64_t preheat_misses = 0;
    uint64_t seq_errors = 0;
    uint64_t err_count = 0;
    LatencyHistogram pub_hist;
    LatencyHistogram roll_pub_hist;
    LatencyHistogram e2e_actual_hist;
    LatencyHistogram e2e_sched_hist;
    LatencyHistogram all_readers_sched_hist;
    uint64_t slowest_pub_ns = 0;
    Sequence slowest_pub_seq = 0;
    SegmentId slowest_pub_seg = 0;
    double user_cpu_sec = 0.0;
    double sys_cpu_sec = 0.0;
    long minor_faults = 0;
    long major_faults = 0;
    long vol_ctx = 0;
    long invol_ctx = 0;
    uint64_t pss_kib = 0;
    size_t open_fds = 0;
    size_t vma_count = 0;
    DiskUsage disk{};
};

void clean_dir(const std::filesystem::path& p) {
    std::error_code ec;
    std::filesystem::remove_all(p, ec);
    std::filesystem::create_directories(p, ec);
}

RunResult run_threads_once(const BenchConfig& bc, size_t repeat_idx) {
    auto qdir = bc.base_dir / ("thr_r" + std::to_string(repeat_idx));
    clean_dir(qdir);

    QueueConfig qcfg;
    qcfg.segment_size = bc.segment_mb * 1024ULL * 1024ULL;
    qcfg.max_message_size = std::max<uint64_t>(8192, bc.payload_bytes * 2);
    qcfg.index_spacing = 64;
    qcfg.checksum_mode = bc.crc_on ? ChecksumMode::Crc32c : ChecksumMode::None;
    qcfg.preheater.enabled = bc.preheat_on;
    qcfg.preheater.prefault_pages = true;
    qcfg.preheater.trigger_ratio = 0.50;
    qcfg.open_mode = OpenMode::CreateNew;

    auto q_res = Queue::open(qdir, qcfg);
    if (!q_res) {
        std::cerr << "Queue::open failed: " << q_res.status().to_string() << "\n";
        std::exit(1);
    }
    auto& q = q_res.value();

    const uint64_t warmup_per_p = bc.warmup_msgs / bc.producers;
    const uint64_t measure_per_p = bc.measure_msgs / bc.producers;
    const uint64_t total_per_p = warmup_per_p + measure_per_p;
    const uint64_t total_all = total_per_p * bc.producers;
    const uint64_t total_steady = measure_per_p * bc.producers;

    // For all-readers-done latency (max_i(r_i) - t0 per steady-state sequence):
    // Per-consumer non-atomic arrays eliminate cross-consumer LOCK CMPXCHG contention!
    const bool track_all_readers =
        (bc.consumers >= 1 && total_all <= 2'500'000ULL &&
         total_all * bc.consumers <= 5'000'000ULL);
    std::vector<std::vector<uint64_t>> cons_recv_ns(
        track_all_readers ? bc.consumers : 0,
        std::vector<uint64_t>(track_all_readers ? total_all : 0, 0));
    std::vector<uint64_t> seq_t0_ns(track_all_readers ? total_all : 0, 0);
    std::vector<uint8_t> seq_is_steady(track_all_readers ? total_all : 0, 0);

    ResourceSnapshot res_before = sample_self_resources();
    std::barrier start_barrier(static_cast<std::ptrdiff_t>(bc.producers + bc.consumers));
    std::atomic<uint64_t> global_steady_start_ns{0};
    std::atomic<uint64_t> global_steady_end_ns{0};
    std::atomic<uint64_t> cold_first_ns{0};
    std::atomic<uint64_t> total_errors{0};
    std::atomic<uint64_t> total_seq_errors{0};
    std::atomic<uint64_t> total_bytes_published{0};

    std::vector<LatencyHistogram> prod_hists(bc.producers);
    std::vector<LatencyHistogram> roll_hists(bc.producers);
    std::vector<uint64_t> prod_slow_ns(bc.producers, 0);
    std::vector<Sequence> prod_slow_seq(bc.producers, 0);
    std::vector<SegmentId> prod_slow_seg(bc.producers, 0);

    struct alignas(64) PaddedCounter {
        uint64_t value = 0;
    };
    std::vector<LatencyHistogram> cons_actual_hists(bc.consumers);
    std::vector<LatencyHistogram> cons_sched_hists(bc.consumers);
    std::vector<PaddedCounter> cons_steady_recv(bc.consumers);

    const uint64_t rate_per_p = (bc.target_rate > 0) ? std::max<uint64_t>(1, bc.target_rate / bc.producers) : 0;
    const double interval_ns = (rate_per_p > 0) ? (1e9 / static_cast<double>(rate_per_p)) : 0.0;

    std::vector<std::thread> p_threads;
    for (size_t p = 0; p < bc.producers; ++p) {
        p_threads.emplace_back([&, p]() {
            pin_current_thread_to_cpu(pick_cpu(p, bc.pin_cores));
            auto app_res = (bc.write_mode == "exclusive" && bc.producers == 1)
                               ? q.create_exclusive_appender()
                               : q.create_appender();
            if (!app_res) {
                total_errors.fetch_add(1);
                start_barrier.arrive_and_wait();
                return;
            }
            auto& app = app_res.value();
            const size_t base_len = std::max<size_t>(sizeof(BenchPayloadHeader), bc.payload_bytes);
            std::vector<std::byte> buf(bc.mixed_payload ? 4096 : base_len, std::byte{0x3C});
            std::mt19937_64 rng(0x12345678ULL + p * 997ULL + repeat_idx * 17ULL);
            static constexpr size_t kMixedSizes[] = {64, 128, 256, 512, 1024, 4096};

            start_barrier.arrive_and_wait();
            const uint64_t p_start = monotonic_ns();
            uint64_t last_rolls = q.segment_rolls();
            uint64_t local_bytes_published = 0;

            if ((bc.write_mode == "batch" || bc.write_mode == "exclusive") && bc.batch_size > 1) {
#if CHRONICLEPULSE_ENABLE_BATCH
                std::vector<std::vector<std::byte>> bbufs(bc.batch_size, std::vector<std::byte>(base_len, std::byte{0x3C}));
                std::vector<ByteSpan> spans(bc.batch_size);
                for (size_t b = 0; b < bc.batch_size; ++b) spans[b] = ByteSpan(bbufs[b]);

                uint64_t i = 0;
                while (i < total_per_p) {
                    size_t n = static_cast<size_t>(std::min<uint64_t>(bc.batch_size, total_per_p - i));
                    uint64_t t0_first = p_start;
                    if (rate_per_p > 0) {
                        // Wait until the LAST item in batch is due (realistic batching queue delay!)
                        uint64_t t0_last = p_start + static_cast<uint64_t>(static_cast<double>(i + n - 1) * interval_ns);
                        while (monotonic_ns() < t0_last) {
                        }
                        t0_first = p_start + static_cast<uint64_t>(static_cast<double>(i) * interval_ns);
                    }
                    uint64_t t1 = monotonic_ns();
                    if (i >= warmup_per_p) {
                        uint64_t expected = 0;
                        global_steady_start_ns.compare_exchange_strong(expected, t1);
                    }
                    for (size_t b = 0; b < n; ++b) {
                        BenchPayloadHeader hdr{};
                        hdr.t0_ns = (rate_per_p > 0)
                                        ? (p_start + static_cast<uint64_t>(static_cast<double>(i + b) * interval_ns))
                                        : t1;
                        hdr.t1_ns = t1;
                        hdr.producer_id = static_cast<uint32_t>(p);
                        hdr.flags = ((i + b) >= warmup_per_p) ? 1U : 0U;
                        hdr.local_seq = i + b;
                        std::memcpy(bbufs[b].data(), &hdr, sizeof(hdr));
                    }
                    auto br = app.append_batch(std::span<const ByteSpan>(spans.data(), n));
                    uint64_t t2 = monotonic_ns();
                    if (!br.status.ok() || br.committed_count != n) {
                        total_errors.fetch_add(n - br.committed_count);
                    }
                    if (p == 0 && i == 0) {
                        cold_first_ns.store(t2 - t1, std::memory_order_relaxed);
                    }
                    if (track_all_readers && br.committed_count > 0) {
                        for (size_t b = 0; b < br.committed_count; ++b) {
                            Sequence s = br.first_sequence + b;
                            if (s < total_all) {
                                seq_t0_ns[s] = (rate_per_p > 0)
                                                   ? (p_start + static_cast<uint64_t>(static_cast<double>(i + b) * interval_ns))
                                                   : t1;
                                seq_is_steady[s] = ((i + b) >= warmup_per_p) ? 1U : 0U;
                            }
                        }
                    }
                    uint64_t cur_rolls = q.segment_rolls();
                    if (i >= warmup_per_p) {
                        uint64_t lat = t2 - t1;
                        prod_hists[p].record(lat);
                        if (cur_rolls > last_rolls) {
                            roll_hists[p].record(lat);
                        }
                        if (lat > prod_slow_ns[p]) {
                            prod_slow_ns[p] = lat;
                            prod_slow_seq[p] = br.first_sequence;
                            prod_slow_seg[p] = cur_rolls;
                        }
                        local_bytes_published += br.committed_count * base_len;
                    }
                    last_rolls = cur_rolls;
                    (void)t0_first;
                    i += n;
                }
#endif
            } else {
                for (uint64_t i = 0; i < total_per_p; ++i) {
                    const size_t len = bc.mixed_payload ? kMixedSizes[rng() % 6] : base_len;
                    uint64_t t0 = 0;
                    if (rate_per_p > 0) {
                        t0 = p_start + static_cast<uint64_t>(static_cast<double>(i) * interval_ns);
                        while (monotonic_ns() < t0) {
                        }
                    }
                    uint64_t t1 = monotonic_ns();
                    if (rate_per_p == 0) t0 = t1;
                    if (i == warmup_per_p) {
                        uint64_t expected = 0;
                        global_steady_start_ns.compare_exchange_strong(expected, t1);
                    }

                    BenchPayloadHeader hdr{};
                    hdr.t0_ns = t0;
                    hdr.t1_ns = t1;
                    hdr.producer_id = static_cast<uint32_t>(p);
                    hdr.flags = (i >= warmup_per_p) ? 1U : 0U;
                    hdr.local_seq = i;

                    Result<Sequence> res = Status::Error(ErrorCode::IoError);
                    if (bc.write_mode == "inplace") {
                        auto rsv = app.reserve(len);
                        if (rsv.ok()) {
                            std::memcpy(rsv.value().buffer().data(), &hdr, sizeof(hdr));
                            res = rsv.value().commit();
                        } else {
                            res = rsv.status();
                        }
                    } else {
                        std::memcpy(buf.data(), &hdr, sizeof(hdr));
                        res = app.append(ByteSpan(buf.data(), len));
                    }
                    uint64_t t2 = monotonic_ns();
                    if (!res.ok()) {
                        total_errors.fetch_add(1);
                        continue;
                    }
                    if (p == 0 && i == 0) {
                        cold_first_ns.store(t2 - t1, std::memory_order_relaxed);
                    }
                    const Sequence s = res.value();
                    if (track_all_readers && s < total_all) {
                        seq_t0_ns[s] = t0;
                        seq_is_steady[s] = (i >= warmup_per_p) ? 1U : 0U;
                    }
                    uint64_t cur_rolls = q.segment_rolls();
                    if (i >= warmup_per_p) {
                        uint64_t lat = t2 - t1;
                        prod_hists[p].record(lat);
                        if (cur_rolls > last_rolls) {
                            roll_hists[p].record(lat);
                        }
                        if (lat > prod_slow_ns[p]) {
                            prod_slow_ns[p] = lat;
                            prod_slow_seq[p] = s;
                            prod_slow_seg[p] = cur_rolls;
                        }
                        local_bytes_published += len;
                    }
                    last_rolls = cur_rolls;
                }
            }
            total_bytes_published.fetch_add(local_bytes_published, std::memory_order_relaxed);
            global_steady_end_ns.store(monotonic_ns(), std::memory_order_release);
        });
    }

    std::vector<std::thread> c_threads;
    for (size_t c = 0; c < bc.consumers; ++c) {
        c_threads.emplace_back([&, c]() {
            pin_current_thread_to_cpu(pick_cpu(bc.producers + c, bc.pin_cores));
            auto opt = SubscribeOptions::Anonymous(StartPosition::Earliest());
            opt.wait_strategy.type = parse_wait(bc.wait_mode);
            auto tail_res = q.subscribe(opt);
            if (!tail_res) {
                total_errors.fetch_add(1);
                start_barrier.arrive_and_wait();
                return;
            }
            auto& tailer = tail_res.value();
            std::vector<std::byte> copy_buf;
            copy_buf.reserve(4096);

            start_barrier.arrive_and_wait();

            uint64_t got = 0;
            Sequence expected_seq = 0;
            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(90);

            auto handle_payload = [&](Sequence seq, const std::byte* data, size_t sz, uint64_t recv_ns) {
                if (seq != expected_seq) {
                    total_seq_errors.fetch_add(1, std::memory_order_relaxed);
                }
                expected_seq = seq + 1;
                if (track_all_readers && seq < total_all) {
                    cons_recv_ns[c][seq] = recv_ns;
                }
                if (sz >= sizeof(BenchPayloadHeader)) {
                    BenchPayloadHeader hdr{};
                    std::memcpy(&hdr, data, sizeof(hdr));
                    if ((hdr.flags & 1U) != 0U) {
                        if (recv_ns >= hdr.t1_ns) cons_actual_hists[c].record(recv_ns - hdr.t1_ns);
                        if (recv_ns >= hdr.t0_ns) cons_sched_hists[c].record(recv_ns - hdr.t0_ns);
                        ++cons_steady_recv[c].value;
                    }
                }
                ++got;
            };

            while (got < total_all) {
                if (bc.read_mode == "copy") {
                    auto seq_res = tailer.poll_copy(copy_buf);
                    if (seq_res.error_code() == ErrorCode::NoData) {
                        if (std::chrono::steady_clock::now() > deadline) break;
                        if (bc.wait_mode == "yield") {
                            ::sched_yield();
                        } else if (bc.wait_mode != "spin") {
                            auto v = tailer.poll_wait(std::chrono::milliseconds(5));
                            if (v.ok()) {
                                uint64_t rns = monotonic_ns();
                                copy_buf.resize(v.value().size());
                                if (!copy_buf.empty()) {
                                    std::memcpy(copy_buf.data(), v.value().payload().data(), v.value().size());
                                }
                                Sequence seq = v.value().sequence();
                                v.value().advance();
                                handle_payload(seq, copy_buf.data(), copy_buf.size(), rns);
                            }
                        }
                        continue;
                    }
                    if (!seq_res) {
                        total_errors.fetch_add(1);
                        break;
                    }
                    uint64_t rns = monotonic_ns();
                    handle_payload(seq_res.value(), copy_buf.data(), copy_buf.size(), rns);
                } else if (bc.read_mode == "drain") {
                    const size_t rem = static_cast<size_t>(std::min<uint64_t>(64ULL, total_all - got));
                    auto dr = tailer.drain(
                        [&](const BorrowedRecord& rec) {
                            uint64_t rns = monotonic_ns();
                            handle_payload(rec.sequence, rec.payload.data(), rec.payload.size(), rns);
                        },
                        rem);
                    if (!dr) {
                        total_errors.fetch_add(1);
                        break;
                    }
                    if (dr.value() == 0) {
                        if (std::chrono::steady_clock::now() > deadline) break;
                        if (bc.wait_mode == "yield") {
                            ::sched_yield();
                        } else if (bc.wait_mode != "spin") {
                            auto v = tailer.poll_wait(std::chrono::milliseconds(5));
                            if (v.ok()) {
                                uint64_t rns = monotonic_ns();
                                handle_payload(v.value().sequence(), v.value().payload().data(),
                                               v.value().size(), rns);
                                v.value().advance();
                            }
                        }
                    }
                } else {
                    auto v = (bc.wait_mode == "spin") ? tailer.poll()
                                                      : tailer.poll_wait(std::chrono::milliseconds(5));
                    if (v.error_code() == ErrorCode::NoData) {
                        if (std::chrono::steady_clock::now() > deadline) break;
                        continue;
                    }
                    if (!v) {
                        total_errors.fetch_add(1);
                        break;
                    }
                    uint64_t rns = monotonic_ns();
                    Sequence seq = v.value().sequence();
                    const std::byte* ptr = v.value().payload().data();
                    size_t sz = v.value().size();
                    handle_payload(seq, ptr, sz, rns);
                    v.value().advance();
                }
            }
        });
    }

    for (auto& th : p_threads) th.join();
    for (auto& th : c_threads) th.join();

    ResourceSnapshot res_after = sample_self_resources();
    RunResult out;
    uint64_t start_ns = global_steady_start_ns.load();
    uint64_t end_ns = global_steady_end_ns.load();
    out.elapsed_sec = (end_ns > start_ns) ? static_cast<double>(end_ns - start_ns) * 1e-9 : 1e-9;
    out.pub_msg_per_sec = static_cast<double>(total_steady) / out.elapsed_sec;

    uint64_t total_deliv = 0;
    for (size_t c = 0; c < bc.consumers; ++c) {
        total_deliv += cons_steady_recv[c].value;
        out.e2e_actual_hist.merge(cons_actual_hists[c]);
        out.e2e_sched_hist.merge(cons_sched_hists[c]);
    }
    out.eff_deliv_per_sec = static_cast<double>(total_deliv) / out.elapsed_sec;
    out.payload_mib_per_sec = (static_cast<double>(total_bytes_published.load()) / (1024.0 * 1024.0)) / out.elapsed_sec;
    out.completion_pct = (bc.consumers > 0 && total_steady > 0)
                             ? (100.0 * static_cast<double>(total_deliv) /
                                static_cast<double>(total_steady * bc.consumers))
                             : 100.0;
    out.cold_first_ns = cold_first_ns.load();

    for (size_t p = 0; p < bc.producers; ++p) {
        out.pub_hist.merge(prod_hists[p]);
        out.roll_pub_hist.merge(roll_hists[p]);
        if (prod_slow_ns[p] > out.slowest_pub_ns) {
            out.slowest_pub_ns = prod_slow_ns[p];
            out.slowest_pub_seq = prod_slow_seq[p];
            out.slowest_pub_seg = prod_slow_seg[p];
        }
    }

    if (track_all_readers) {
        for (uint64_t s = 0; s < total_all; ++s) {
            if (seq_is_steady[s] != 0) {
                uint64_t mr = 0;
                for (size_t c = 0; c < bc.consumers; ++c) {
                    if (cons_recv_ns[c][s] > mr) mr = cons_recv_ns[c][s];
                }
                if (mr >= seq_t0_ns[s] && seq_t0_ns[s] > 0) {
                    out.all_readers_sched_hist.record(mr - seq_t0_ns[s]);
                }
            }
        }
    }

    auto m = q.metrics();
    out.roll_count = m.segment_rolls;
    out.preheat_hits = m.preheat_hits;
    out.preheat_misses = m.preheat_misses;
    out.err_count = total_errors.load();
    out.seq_errors = total_seq_errors.load();

    out.user_cpu_sec = res_after.user_cpu_sec - res_before.user_cpu_sec;
    out.sys_cpu_sec = res_after.sys_cpu_sec - res_before.sys_cpu_sec;
    out.minor_faults = res_after.minor_faults - res_before.minor_faults;
    out.major_faults = res_after.major_faults - res_before.major_faults;
    out.vol_ctx = res_after.vol_ctx_switches - res_before.vol_ctx_switches;
    out.invol_ctx = res_after.invol_ctx_switches - res_before.invol_ctx_switches;
    out.pss_kib = res_after.pss_kib;
    out.open_fds = res_after.open_fds;
    out.vma_count = res_after.vma_count;
    out.disk = sample_dir_disk_usage(qdir);

    q.close();
    if (!bc.keep_dir) {
        std::error_code ec;
        std::filesystem::remove_all(qdir, ec);
    }
    return out;
}

void run_ipc_benchmark(const BenchConfig& bc) {
    struct WorkerSummary {
        uint64_t ok_count, err_count, total_bytes, cold_first_ns, start_ns, end_ns;
        double user_cpu_sec, sys_cpu_sec;
        long minor_faults, major_faults, vol_ctx, invol_ctx;
        uint64_t pss_kib;
        uint64_t publish_p50_ns, publish_p99_ns, publish_p999_ns, publish_max_ns;
        uint64_t e2e_actual_p50_ns, e2e_actual_p99_ns, e2e_actual_p999_ns, e2e_actual_max_ns;
        uint64_t e2e_sched_p50_ns, e2e_sched_p99_ns, e2e_sched_p999_ns, e2e_sched_max_ns;
        uint64_t sample_count, seq_errors;
    };

    std::vector<double> pub_rates, deliv_rates, p999_e2e_us, p999_pub_us;
    for (size_t r = 0; r < bc.repeats; ++r) {
        auto qdir = bc.base_dir / ("ipc_r" + std::to_string(r));
        auto sdir = bc.base_dir / ("ipc_s" + std::to_string(r));
        clean_dir(qdir);
        clean_dir(sdir);

        const uint64_t warmup_per_p = bc.warmup_msgs / bc.producers;
        const uint64_t measure_per_p = bc.measure_msgs / bc.producers;
        const uint64_t rate_per_p = (bc.target_rate > 0) ? std::max<uint64_t>(1, bc.target_rate / bc.producers) : 0;

        std::vector<pid_t> pids;
        auto spawn = [&](const std::vector<std::string>& args) {
            std::vector<char*> argv;
            argv.push_back(const_cast<char*>(bc.worker_path.c_str()));
            for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
            argv.push_back(nullptr);
            pid_t pid = ::fork();
            if (pid == 0) {
                ::execv(bc.worker_path.c_str(), argv.data());
                ::_exit(127);
            }
            pids.push_back(pid);
        };

        // Start consumers first so they wait for producers
        for (size_t c = 0; c < bc.consumers; ++c) {
            std::string out_f = (sdir / ("c" + std::to_string(c) + ".bin")).string();
            spawn({"consumer", qdir.string(), std::to_string(c),
                   std::to_string(warmup_per_p * bc.producers),
                   std::to_string(measure_per_p * bc.producers),
                   std::to_string(bc.payload_bytes), "0", std::to_string(bc.segment_mb),
                   bc.crc_on ? "on" : "off", bc.read_mode, bc.wait_mode,
                   std::to_string(pick_cpu(bc.producers + c, bc.pin_cores)), out_f,
                   std::to_string(bc.batch_size), bc.preheat_on ? "on" : "off"});
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        for (size_t p = 0; p < bc.producers; ++p) {
            std::string out_f = (sdir / ("p" + std::to_string(p) + ".bin")).string();
            spawn({"producer", qdir.string(), std::to_string(p),
                   std::to_string(warmup_per_p), std::to_string(measure_per_p),
                   std::to_string(bc.payload_bytes), std::to_string(rate_per_p),
                   std::to_string(bc.segment_mb), bc.crc_on ? "on" : "off",
                   bc.write_mode, bc.wait_mode,
                   std::to_string(pick_cpu(p, bc.pin_cores)), out_f,
                   std::to_string(bc.batch_size), bc.preheat_on ? "on" : "off"});
        }

        bool all_ok = true;
        for (pid_t pid : pids) {
            int status = 0;
            ::waitpid(pid, &status, 0);
            if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) all_ok = false;
        }

        uint64_t min_start = std::numeric_limits<uint64_t>::max();
        uint64_t max_end = 0;
        uint64_t total_pub = 0, total_pub_bytes = 0, total_deliv = 0, seq_err = 0;
        uint64_t worst_pub_p999 = 0, worst_e2e_p50 = 0, worst_e2e_p99 = 0, worst_e2e_p999 = 0, worst_e2e_max = 0;
        double sum_user = 0, sum_sys = 0;
        uint64_t sum_pss = 0;
        long sum_minflt = 0, sum_ctx = 0;

        for (size_t p = 0; p < bc.producers; ++p) {
            WorkerSummary s{};
            std::ifstream ifs(sdir / ("p" + std::to_string(p) + ".bin"), std::ios::binary);
            ifs.read(reinterpret_cast<char*>(&s), sizeof(s));
            if (s.start_ns < min_start) min_start = s.start_ns;
            if (s.end_ns > max_end) max_end = s.end_ns;
            total_pub += s.ok_count;
            total_pub_bytes += s.total_bytes;
            worst_pub_p999 = std::max(worst_pub_p999, s.publish_p999_ns);
            sum_user += s.user_cpu_sec;
            sum_sys += s.sys_cpu_sec;
            sum_pss += s.pss_kib;
            sum_minflt += s.minor_faults;
            sum_ctx += s.vol_ctx + s.invol_ctx;
        }
        for (size_t c = 0; c < bc.consumers; ++c) {
            WorkerSummary s{};
            std::ifstream ifs(sdir / ("c" + std::to_string(c) + ".bin"), std::ios::binary);
            ifs.read(reinterpret_cast<char*>(&s), sizeof(s));
            total_deliv += s.ok_count;
            seq_err += s.seq_errors;
            worst_e2e_p50 = std::max(worst_e2e_p50, s.e2e_sched_p50_ns);
            worst_e2e_p99 = std::max(worst_e2e_p99, s.e2e_sched_p99_ns);
            worst_e2e_p999 = std::max(worst_e2e_p999, s.e2e_sched_p999_ns);
            worst_e2e_max = std::max(worst_e2e_max, s.e2e_sched_max_ns);
            sum_user += s.user_cpu_sec;
            sum_sys += s.sys_cpu_sec;
            sum_pss += s.pss_kib;
            sum_minflt += s.minor_faults;
            sum_ctx += s.vol_ctx + s.invol_ctx;
        }
        double sec = (max_end > min_start) ? static_cast<double>(max_end - min_start) * 1e-9 : 1e-9;
        double pub_s = static_cast<double>(total_pub) / sec;
        double deliv_s = static_cast<double>(total_deliv) / sec;
        double mib_s = (static_cast<double>(total_pub_bytes) / (1024.0 * 1024.0)) / sec;
        DiskUsage du = sample_dir_disk_usage(qdir);

        pub_rates.push_back(pub_s);
        deliv_rates.push_back(deliv_s);
        p999_pub_us.push_back(static_cast<double>(worst_pub_p999) / 1000.0);
        p999_e2e_us.push_back(static_cast<double>(worst_e2e_p999) / 1000.0);

        std::cout << std::fixed << std::setprecision(2)
                  << "[IPC r=" << r << "] " << bc.producers << "Px" << bc.consumers << "C"
                  << " payload=" << bc.payload_bytes << "B"
                  << " rate=" << bc.target_rate
                  << " w=" << bc.write_mode << "(b=" << bc.batch_size << ")"
                  << " r=" << bc.read_mode << " wait=" << bc.wait_mode
                  << " preheat=" << (bc.preheat_on ? "on" : "off")
                  << " | ok=" << (all_ok && seq_err == 0 ? "YES" : "NO")
                  << " pub=" << pub_s << " msg/s"
                  << " deliv=" << deliv_s << " msg/s"
                  << " mib=" << mib_s << " MiB/s"
                  << " | e2e_sched(us): p50=" << (static_cast<double>(worst_e2e_p50) / 1000.0)
                  << " p99=" << (static_cast<double>(worst_e2e_p99) / 1000.0)
                  << " p99.9=" << (static_cast<double>(worst_e2e_p999) / 1000.0)
                  << " max=" << (static_cast<double>(worst_e2e_max) / 1000.0)
                  << " | cpu=" << sum_user << "u/" << sum_sys << "s"
                  << " pss=" << sum_pss << "KiB minflt=" << sum_minflt
                  << " ctx=" << sum_ctx << " segs=" << du.segment_files
                  << " disk_alloc=" << (du.allocated_bytes / (1024 * 1024)) << "MiB\n";

        if (!bc.keep_dir) {
            std::error_code ec;
            std::filesystem::remove_all(qdir, ec);
            std::filesystem::remove_all(sdir, ec);
        }
    }
    if (bc.repeats > 1) {
        auto med = [](std::vector<double> v) {
            std::sort(v.begin(), v.end());
            return v[v.size() / 2];
        };
        std::cout << std::fixed << std::setprecision(2)
                  << "[IPC MEDIAN/" << bc.repeats << "] pub=" << med(pub_rates)
                  << " msg/s deliv=" << med(deliv_rates)
                  << " msg/s pub_p99.9=" << med(p999_pub_us)
                  << "us e2e_p99.9=" << med(p999_e2e_us) << "us\n";
    }
}

void run_replay_catchup_benchmark(const BenchConfig& bc) {
    auto qdir = bc.base_dir / "replay_catchup";
    clean_dir(qdir);

    QueueConfig qcfg;
    qcfg.segment_size = bc.segment_mb * 1024ULL * 1024ULL;
    qcfg.max_message_size = 4096;
    qcfg.checksum_mode = bc.crc_on ? ChecksumMode::Crc32c : ChecksumMode::None;
    qcfg.preheater.enabled = bc.preheat_on;
    auto q_res = Queue::open(qdir, qcfg);
    if (!q_res) std::exit(1);
    auto& q = q_res.value();

    // 1. Pre-populate 500,000 historical messages
    constexpr uint64_t kHistory = 500'000;
    const size_t len = std::max<size_t>(sizeof(BenchPayloadHeader), bc.payload_bytes);
    std::vector<std::byte> buf(len, std::byte{0x44});
    {
        auto app = q.create_appender();
        for (uint64_t i = 0; i < kHistory; ++i) {
            BenchPayloadHeader hdr{monotonic_ns(), monotonic_ns(), 0, 0, i};
            std::memcpy(buf.data(), &hdr, sizeof(hdr));
            (void)app.value().append(ByteSpan(buf));
        }
    }

    // 2. Measure pure historical replay speed while live writer & healthy live reader run,
    //    AND pause one slow reader for 1 second then measure peak backlog & catchup time!
    constexpr uint64_t kLiveCount = 500'000;
    std::atomic<bool> start_go{false};
    std::atomic<uint64_t> live_published{kHistory};

    double replay_msg_s = 0.0;
    double drain_replay_msg_s = 0.0;
    LatencyHistogram healthy_e2e;
    uint64_t slow_peak_backlog = 0;
    double slow_catchup_ms = 0.0;

    std::thread live_writer([&]() {
        pin_current_thread_to_cpu(pick_cpu(0, bc.pin_cores));
        auto app = q.create_appender();
        while (!start_go.load(std::memory_order_acquire)) {}
        const uint64_t t_start = monotonic_ns();
        const double iv = 1e9 / 250'000.0;  // 250k msg/s open-loop live traffic
        for (uint64_t i = 0; i < kLiveCount; ++i) {
            uint64_t t0 = t_start + static_cast<uint64_t>(static_cast<double>(i) * iv);
            while (monotonic_ns() < t0) {}
            uint64_t t1 = monotonic_ns();
            BenchPayloadHeader hdr{t0, t1, 0, 1, i};
            std::memcpy(buf.data(), &hdr, sizeof(hdr));
            auto s = app.value().append(ByteSpan(buf));
            if (s.ok()) live_published.store(s.value() + 1, std::memory_order_release);
        }
    });

    std::thread healthy_reader([&]() {
        pin_current_thread_to_cpu(pick_cpu(1, bc.pin_cores));
        auto t = q.subscribe(SubscribeOptions::Anonymous(StartPosition::AtSequence(kHistory)));
        while (!start_go.load(std::memory_order_acquire)) {}
        uint64_t got = 0;
        while (got < kLiveCount) {
            auto v = t.value().poll();
            if (v.error_code() == ErrorCode::NoData) continue;
            uint64_t rns = monotonic_ns();
            BenchPayloadHeader hdr{};
            std::memcpy(&hdr, v.value().payload().data(), sizeof(hdr));
            if (rns >= hdr.t0_ns) healthy_e2e.record(rns - hdr.t0_ns);
            v.value().advance();
            ++got;
        }
    });

    std::thread replay_reader([&]() {
        pin_current_thread_to_cpu(pick_cpu(2, bc.pin_cores));
        auto t = q.subscribe(SubscribeOptions::Anonymous(StartPosition::Earliest()));
        while (!start_go.load(std::memory_order_acquire)) {}
        uint64_t t0 = monotonic_ns();
        uint64_t got = 0;
        while (got < kHistory) {
            auto v = t.value().poll();
            if (v.error_code() == ErrorCode::NoData) continue;
            v.value().advance();
            ++got;
        }
        uint64_t t1 = monotonic_ns();
        replay_msg_s = static_cast<double>(kHistory) / (static_cast<double>(t1 - t0) * 1e-9);

        // Also benchmark zero-copy batch Tailer::drain() on the exact same 500k historical records!
        if (t.value().seek_to_start().ok()) {
            uint64_t dt0 = monotonic_ns();
            uint64_t dgot = 0;
            uint64_t dsink = 0;
            while (dgot < kHistory) {
                const size_t rem = static_cast<size_t>(std::min<uint64_t>(1024ULL, kHistory - dgot));
                auto dr = t.value().drain(
                    [&](const BorrowedRecord& rec) {
                        dsink += rec.sequence;
                        ++dgot;
                    },
                    rem);
                if (!dr) break;
            }
            uint64_t dt1 = monotonic_ns();
            if (dsink == 123456789ULL) std::cerr << dsink;
            drain_replay_msg_s =
                static_cast<double>(dgot) / (static_cast<double>(dt1 - dt0) * 1e-9);
        }
    });

    std::thread slow_reader([&]() {
        pin_current_thread_to_cpu(pick_cpu(3, bc.pin_cores));
        auto t = q.subscribe(SubscribeOptions::Anonymous(StartPosition::AtSequence(kHistory)));
        while (!start_go.load(std::memory_order_acquire)) {}
        // Deliberately pause for 500 ms while live writer blasts at 250k msg/s (~125k backlog)!
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        uint64_t resume_ns = monotonic_ns();
        uint64_t pub_now = live_published.load(std::memory_order_acquire);
        slow_peak_backlog = (pub_now > kHistory) ? (pub_now - kHistory) : 0;
        uint64_t caught_up_ns = 0;
        uint64_t got = 0;
        while (got < kLiveCount) {
            if (bc.read_mode == "drain") {
                const size_t rem = static_cast<size_t>(std::min<uint64_t>(256ULL, kLiveCount - got));
                auto dr = t.value().drain([&](const BorrowedRecord&) { ++got; }, rem);
                if (!dr) break;
                if (dr.value() == 0) {
                    if (caught_up_ns == 0 && got > 0) caught_up_ns = monotonic_ns();
                    continue;
                }
            } else {
                auto v = t.value().poll();
                if (v.error_code() == ErrorCode::NoData) {
                    if (caught_up_ns == 0 && got > 0) caught_up_ns = monotonic_ns();
                    continue;
                }
                v.value().advance();
                ++got;
            }
            if (caught_up_ns == 0 && (kHistory + got) >= live_published.load(std::memory_order_acquire)) {
                caught_up_ns = monotonic_ns();
            }
        }
        if (caught_up_ns == 0) caught_up_ns = monotonic_ns();
        slow_catchup_ms = static_cast<double>(caught_up_ns - resume_ns) * 1e-6;
    });

    start_go.store(true, std::memory_order_release);
    live_writer.join();
    healthy_reader.join();
    replay_reader.join();
    slow_reader.join();

    DiskUsage du = sample_dir_disk_usage(qdir);
    std::cout << std::fixed << std::setprecision(2)
              << "[REPLAY+CATCHUP] payload=" << len << "B history=" << kHistory
              << " live=" << kLiveCount << "@250k/s"
              << " | replay_speed=" << replay_msg_s << " msg/s"
              << " (" << (replay_msg_s * static_cast<double>(len) / (1024.0 * 1024.0)) << " MiB/s)"
              << " | drain_replay_speed=" << drain_replay_msg_s << " msg/s"
              << " (" << (drain_replay_msg_s * static_cast<double>(len) / (1024.0 * 1024.0)) << " MiB/s)"
              << " | slow_peak_backlog=" << slow_peak_backlog
              << " catchup_time=" << slow_catchup_ms << " ms"
              << " | healthy_reader_sched: " << healthy_e2e.summary_us()
              << " | segs=" << du.segment_files
              << " disk=" << (du.allocated_bytes / (1024 * 1024)) << "MiB\n";

    q.close();
    if (!bc.keep_dir) {
        std::error_code ec;
        std::filesystem::remove_all(qdir, ec);
    }
}

void run_instrumentation_overhead_check() {
    // Measure clock_gettime(CLOCK_MONOTONIC) + LatencyHistogram::record() overhead (M6.2)
    constexpr uint64_t kIters = 1'000'000;
    LatencyHistogram h;
    uint64_t t0 = monotonic_ns();
    for (uint64_t i = 0; i < kIters; ++i) {
        uint64_t a = monotonic_ns();
        uint64_t b = monotonic_ns();
        h.record(b - a);
    }
    uint64_t t1 = monotonic_ns();
    double ns_per_pair = static_cast<double>(t1 - t0) / static_cast<double>(kIters);
    std::cout << std::fixed << std::setprecision(2)
              << "[INSTRUMENTATION] 2x clock_gettime(CLOCK_MONOTONIC) + histogram.record = "
              << ns_per_pair << " ns/op | " << h.summary_us() << "\n";
}

// P02-4 Wait Strategy Counter-Example: 100 bursts of 10 msgs separated by 10 ms idle gaps (~1s total).
// Measures idle CPU cost AND wake-from-idle latency across BusySpin, Yield, Hybrid, and Futex!
void run_wait_burst_benchmark(const BenchConfig& bc) {
    for (const char* wt_c : {"spin", "yield", "hybrid", "futex"}) {
        const std::string wt(wt_c);
        auto qdir = bc.base_dir / ("wait_burst_" + wt);
        clean_dir(qdir);

        QueueConfig qcfg;
        qcfg.segment_size = 4ULL * 1024ULL * 1024ULL;
        qcfg.max_message_size = 1024;
        auto q = Queue::open(qdir, qcfg).value();

        constexpr size_t kBursts = 100;
        constexpr size_t kPerBurst = 10;
        constexpr size_t kTotal = kBursts * kPerBurst;

        auto opt = SubscribeOptions::Anonymous(StartPosition::Earliest());
        opt.wait_strategy.type = parse_wait(wt);
        // Use P04 calibrated WaitStrategyConfig defaults (100 spins, 12x 100k-cyc WAITPKG, futex_timeout_us=0).

        LatencyHistogram first_wake_hist;
        LatencyHistogram all_burst_hist;
        ResourceSnapshot r_before = sample_self_resources();
        std::atomic<bool> ready{false};

        std::thread reader([&]() {
            pin_current_thread_to_cpu(pick_cpu(1, bc.pin_cores));
            auto tailer = q.subscribe(opt).value();
            ready.store(true, std::memory_order_release);
            for (size_t i = 0; i < kTotal; ++i) {
                auto v = tailer.poll_wait(std::chrono::seconds(5));
                if (!v.ok()) break;
                uint64_t rns = monotonic_ns();
                BenchPayloadHeader hdr{};
                std::memcpy(&hdr, v.value().payload().data(), sizeof(hdr));
                if (rns >= hdr.t1_ns) {
                    uint64_t lat = rns - hdr.t1_ns;
                    all_burst_hist.record(lat);
                    if ((i % kPerBurst) == 0) {
                        first_wake_hist.record(lat);
                    }
                }
                v.value().advance();
            }
        });

        while (!ready.load(std::memory_order_acquire)) std::this_thread::yield();

        auto app = q.create_appender().value();
        std::vector<std::byte> buf(64, std::byte{0x22});
        for (size_t b = 0; b < kBursts; ++b) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            for (size_t j = 0; j < kPerBurst; ++j) {
                uint64_t t1 = monotonic_ns();
                BenchPayloadHeader hdr{t1, t1, 0, 1, b * kPerBurst + j};
                std::memcpy(buf.data(), &hdr, sizeof(hdr));
                (void)app.append(ByteSpan(buf));
            }
        }

        reader.join();
        ResourceSnapshot r_after = sample_self_resources();
        double u_cpu = r_after.user_cpu_sec - r_before.user_cpu_sec;
        double s_cpu = r_after.sys_cpu_sec - r_before.sys_cpu_sec;
        long ctx = (r_after.vol_ctx_switches - r_before.vol_ctx_switches) +
                   (r_after.invol_ctx_switches - r_before.invol_ctx_switches);

        std::cout << std::fixed << std::setprecision(2)
                  << "[WAIT-BURST 100x10 / 10ms idle] strategy=" << std::setw(6) << wt
                  << " | wake_1st(" << first_wake_hist.summary_us() << ")"
                  << " | all_msg(" << all_burst_hist.summary_us() << ")"
                  << " | cpu=" << u_cpu << "u/" << s_cpu << "s"
                  << " ctx=" << ctx << "\n";

        q.close();
        std::error_code ec;
        std::filesystem::remove_all(qdir, ec);
    }
}

}  // namespace

int main(int argc, char** argv) {
    BenchConfig bc;
    bc.worker_path = CP_BENCH_WORKER_PATH;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                std::cerr << "missing value for " << a << "\n";
                std::exit(1);
            }
            return argv[++i];
        };
        if (a == "--mode") bc.mode = next();
        else if (a == "--dir") bc.base_dir = next();
        else if (a == "--producers") bc.producers = std::stoull(next());
        else if (a == "--consumers") bc.consumers = std::stoull(next());
        else if (a == "--warmup") bc.warmup_msgs = std::stoull(next());
        else if (a == "--measure") bc.measure_msgs = std::stoull(next());
        else if (a == "--payload") bc.payload_bytes = std::stoull(next());
        else if (a == "--mixed") bc.mixed_payload = true;
        else if (a == "--rate") bc.target_rate = std::stoull(next());
        else if (a == "--seg-mb") bc.segment_mb = std::stoull(next());
        else if (a == "--crc") bc.crc_on = (next() == "on");
        else if (a == "--read-mode") bc.read_mode = next();
        else if (a == "--write-mode") bc.write_mode = next();
        else if (a == "--batch-size") bc.batch_size = std::stoull(next());
        else if (a == "--preheat") bc.preheat_on = (next() == "on");
        else if (a == "--wait") bc.wait_mode = next();
        else if (a == "--repeats") bc.repeats = std::stoull(next());
        else if (a == "--no-pin") bc.pin_cores = false;
        else if (a == "--keep-dir") bc.keep_dir = true;
    }

    if (bc.mode == "overhead") {
        run_instrumentation_overhead_check();
        return 0;
    }
    if (bc.mode == "wait_burst") {
        run_wait_burst_benchmark(bc);
        return 0;
    }
    if (bc.mode == "replay") {
        run_replay_catchup_benchmark(bc);
        return 0;
    }
    if (bc.mode == "ipc") {
        run_ipc_benchmark(bc);
        return 0;
    }

    // Default: in-process threads (capacity / open-loop / segment roll / stability)
    std::vector<double> pub_rates, deliv_rates, pub_p999, e2e_p999, all_p999, roll_p999;
    for (size_t r = 0; r < bc.repeats; ++r) {
        RunResult res = run_threads_once(bc, r);
        pub_rates.push_back(res.pub_msg_per_sec);
        deliv_rates.push_back(res.eff_deliv_per_sec);
        pub_p999.push_back(static_cast<double>(res.pub_hist.percentile_ns(99.9)) / 1000.0);
        e2e_p999.push_back(static_cast<double>(res.e2e_sched_hist.percentile_ns(99.9)) / 1000.0);
        all_p999.push_back(static_cast<double>(res.all_readers_sched_hist.percentile_ns(99.9)) / 1000.0);
        if (res.roll_pub_hist.count() > 0) {
            roll_p999.push_back(static_cast<double>(res.roll_pub_hist.percentile_ns(99.9)) / 1000.0);
        }

        std::cout << std::fixed << std::setprecision(2)
                  << "[THR r=" << r << "] " << bc.producers << "Px" << bc.consumers << "C"
                  << " payload=" << (bc.mixed_payload ? std::string("mixed") : std::to_string(bc.payload_bytes) + "B")
                  << " rate=" << bc.target_rate
                  << " seg=" << bc.segment_mb << "MiB"
                  << " crc=" << (bc.crc_on ? "on" : "off")
                  << " w=" << bc.write_mode << "(b=" << bc.batch_size << ")"
                  << " r=" << bc.read_mode << " wait=" << bc.wait_mode
                  << " preheat=" << (bc.preheat_on ? "on" : "off")
                  << " | comp=" << res.completion_pct << "% err=" << res.err_count
                  << " seq_err=" << res.seq_errors
                  << " | pub=" << res.pub_msg_per_sec << " msg/s"
                  << " deliv=" << res.eff_deliv_per_sec << " msg/s"
                  << " mib=" << res.payload_mib_per_sec << " MiB/s"
                  << " | cold1st=" << (static_cast<double>(res.cold_first_ns) / 1000.0) << "us"
                  << " | pub(" << res.pub_hist.summary_us() << ")"
                  << " | e2e_act(" << res.e2e_actual_hist.summary_us() << ")"
                  << " | e2e_sched(" << res.e2e_sched_hist.summary_us() << ")"
                  << " | all_rdr(" << res.all_readers_sched_hist.summary_us() << ")"
                  << " | rolls=" << res.roll_count
                  << " (preheat=" << res.preheat_hits << "h/" << res.preheat_misses << "m";
        if (res.roll_pub_hist.count() > 0) {
            std::cout << " roll_pub: " << res.roll_pub_hist.summary_us();
        }
        std::cout << ") | slow_pub=" << (static_cast<double>(res.slowest_pub_ns) / 1000.0)
                  << "us@seg" << res.slowest_pub_seg << ":seq" << res.slowest_pub_seq
                  << " | cpu=" << res.user_cpu_sec << "u/" << res.sys_cpu_sec << "s"
                  << " pss=" << res.pss_kib << "KiB minflt=" << res.minor_faults
                  << " majflt=" << res.major_faults << " ctx=" << (res.vol_ctx + res.invol_ctx)
                  << " fds=" << res.open_fds << " vmas=" << res.vma_count
                  << " disk_alloc=" << (res.disk.allocated_bytes / (1024 * 1024)) << "MiB\n";
    }

    if (bc.repeats > 1) {
        auto stats = [](std::vector<double> v) {
            std::sort(v.begin(), v.end());
            std::ostringstream oss;
            oss << std::fixed << std::setprecision(2) << v[v.size() / 2]
                << " [" << v.front() << ".." << v.back() << "]";
            return oss.str();
        };
        std::cout << "[THR SUMMARY/" << bc.repeats << " repeats]"
                  << " pub_msg/s=" << stats(pub_rates)
                  << " deliv/s=" << stats(deliv_rates)
                  << " pub_p99.9(us)=" << stats(pub_p999)
                  << " e2e_p99.9(us)=" << stats(e2e_p999)
                  << " all_rdr_p99.9(us)=" << stats(all_p999);
        if (!roll_p999.empty()) {
            std::cout << " roll_p99.9(us)=" << stats(roll_p999);
        }
        std::cout << "\n";
    }
    return 0;
}
