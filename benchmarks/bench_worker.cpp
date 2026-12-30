#include "bench_common.hpp"
#include "chroniclepulse/chroniclepulse.hpp"

#include <atomic>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

using namespace chroniclepulse;
using namespace chroniclepulse::bench;

namespace {

struct WorkerSummary {
    uint64_t ok_count = 0;
    uint64_t err_count = 0;
    uint64_t total_bytes = 0;
    uint64_t cold_first_ns = 0;
    uint64_t start_ns = 0;
    uint64_t end_ns = 0;
    double user_cpu_sec = 0.0;
    double sys_cpu_sec = 0.0;
    long minor_faults = 0;
    long major_faults = 0;
    long vol_ctx = 0;
    long invol_ctx = 0;
    uint64_t pss_kib = 0;
    uint64_t publish_p50_ns = 0;
    uint64_t publish_p99_ns = 0;
    uint64_t publish_p999_ns = 0;
    uint64_t publish_max_ns = 0;
    uint64_t e2e_actual_p50_ns = 0;
    uint64_t e2e_actual_p99_ns = 0;
    uint64_t e2e_actual_p999_ns = 0;
    uint64_t e2e_actual_max_ns = 0;
    uint64_t e2e_sched_p50_ns = 0;
    uint64_t e2e_sched_p99_ns = 0;
    uint64_t e2e_sched_p999_ns = 0;
    uint64_t e2e_sched_max_ns = 0;
    uint64_t sample_count = 0;
    uint64_t seq_errors = 0;
};

WaitStrategyType parse_wait(const std::string& s) {
    if (s == "spin") return WaitStrategyType::BusySpin;
    if (s == "yield") return WaitStrategyType::Yield;
    if (s == "futex") return WaitStrategyType::Futex;
    return WaitStrategyType::Hybrid;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 12) {
        std::cerr << "usage: cp_bench_worker <role> <qdir> <id> <warmup> <measure> "
                     "<payload_bytes> <rate_per_sec> <seg_mb> <crc> <mode> <wait> <cpu> <out_file> [batch_size] [preheat]\n";
        return 1;
    }

    std::string role = argv[1];
    std::string qdir = argv[2];
    uint32_t worker_id = static_cast<uint32_t>(std::stoul(argv[3]));
    uint64_t warmup_msgs = std::stoull(argv[4]);
    uint64_t measure_msgs = std::stoull(argv[5]);
    size_t payload_bytes = std::stoull(argv[6]);
    uint64_t target_rate = std::stoull(argv[7]);  // 0 = unthrottled
    uint64_t seg_size = std::stoull(argv[8]) * 1024ULL * 1024ULL;
    bool crc_on = (std::string(argv[9]) == "on");
    std::string io_mode = argv[10];  // copy | inplace | batch | borrowed
    std::string wait_mode = argv[11];
    int cpu_pin = (argc > 12) ? std::stoi(argv[12]) : -1;
    std::string out_file = (argc > 13) ? argv[13] : "";
    size_t batch_size = (argc > 14) ? std::stoull(argv[14]) : 1;
    bool preheat_on = (argc > 15) ? (std::string(argv[15]) == "on") : false;

    if (cpu_pin >= 0) {
        pin_current_thread_to_cpu(cpu_pin);
    }

    QueueConfig cfg;
    cfg.segment_size = seg_size;
    cfg.max_message_size = std::max<uint64_t>(4096, payload_bytes * 2);
    cfg.index_spacing = 64;
    cfg.checksum_mode = crc_on ? ChecksumMode::Crc32c : ChecksumMode::None;
    cfg.preheater.enabled = preheat_on;
    cfg.open_mode = OpenMode::CreateOrOpen;

    auto q_res = Queue::open(qdir, cfg);
    if (!q_res) {
        std::cerr << "worker open failed: " << q_res.status().to_string() << "\n";
        return 10;
    }
    auto& q = q_res.value();

    ResourceSnapshot r_before = sample_self_resources();
    WorkerSummary sum{};

    if (role == "producer") {
        auto app_res = (io_mode == "exclusive")
                           ? q.create_exclusive_appender()
                           : q.create_appender();
        if (!app_res) return 11;
        auto& app = app_res.value();

        const size_t len = std::max<size_t>(sizeof(BenchPayloadHeader), payload_bytes);
        std::vector<std::byte> buf(len, std::byte{0x5A});
        LatencyHistogram pub_hist;
        const uint64_t total = warmup_msgs + measure_msgs;
        const double interval_ns = (target_rate > 0) ? (1e9 / static_cast<double>(target_rate)) : 0.0;

        uint64_t run_start_ns = monotonic_ns();
        uint64_t steady_start_ns = 0;

        if ((io_mode == "batch" || io_mode == "exclusive") && batch_size > 1) {
#if CHRONICLEPULSE_ENABLE_BATCH
            std::vector<std::vector<std::byte>> batch_bufs(batch_size, std::vector<std::byte>(len, std::byte{0x5A}));
            std::vector<ByteSpan> batch_spans(batch_size);
            for (size_t b = 0; b < batch_size; ++b) {
                batch_spans[b] = ByteSpan(batch_bufs[b]);
            }
            uint64_t i = 0;
            while (i < total) {
                size_t cur_batch = static_cast<size_t>(std::min<uint64_t>(batch_size, total - i));
                if (target_rate > 0) {
                    uint64_t t0_last = run_start_ns + static_cast<uint64_t>(static_cast<double>(i + cur_batch - 1) * interval_ns);
                    while (monotonic_ns() < t0_last) {
                    }
                }
                uint64_t t1 = monotonic_ns();
                if (i >= warmup_msgs && steady_start_ns == 0) {
                    steady_start_ns = t1;
                }
                for (size_t b = 0; b < cur_batch; ++b) {
                    BenchPayloadHeader hdr{};
                    hdr.t0_ns = (target_rate > 0)
                                    ? (run_start_ns + static_cast<uint64_t>(static_cast<double>(i + b) * interval_ns))
                                    : t1;
                    hdr.t1_ns = t1;
                    hdr.producer_id = worker_id;
                    hdr.flags = ((i + b) >= warmup_msgs) ? 1U : 0U;
                    hdr.local_seq = i + b;
                    std::memcpy(batch_bufs[b].data(), &hdr, sizeof(hdr));
                }
                auto br = app.append_batch(std::span<const ByteSpan>(batch_spans.data(), cur_batch));
                uint64_t t2 = monotonic_ns();
                if (!br.status.ok() || br.committed_count != cur_batch) {
                    sum.err_count += (cur_batch - br.committed_count);
                }
                if (i == 0) sum.cold_first_ns = t2 - t1;
                if (i >= warmup_msgs) {
                    pub_hist.record(t2 - t1);
                    sum.ok_count += br.committed_count;
                    sum.total_bytes += br.committed_count * len;
                }
                i += cur_batch;
            }
#endif
        } else {
            for (uint64_t i = 0; i < total; ++i) {
                uint64_t t0 = 0;
                if (target_rate > 0) {
                    t0 = run_start_ns + static_cast<uint64_t>(static_cast<double>(i) * interval_ns);
                    while (monotonic_ns() < t0) {
                    }
                }
                uint64_t t1 = monotonic_ns();
                if (target_rate == 0) t0 = t1;
                if (i == warmup_msgs) {
                    steady_start_ns = t1;
                }
                BenchPayloadHeader hdr{};
                hdr.t0_ns = t0;
                hdr.t1_ns = t1;
                hdr.producer_id = worker_id;
                hdr.flags = (i >= warmup_msgs) ? 1U : 0U;
                hdr.local_seq = i;

                Result<Sequence> res = Status::Error(ErrorCode::IoError);
                if (io_mode == "inplace") {
                    auto rsv = app.reserve(len);
                    if (rsv.ok()) {
                        std::memcpy(rsv.value().buffer().data(), &hdr, sizeof(hdr));
                        if (len > sizeof(hdr)) {
                            std::memset(rsv.value().buffer().data() + sizeof(hdr), 0x5A, len - sizeof(hdr));
                        }
                        res = rsv.value().commit();
                    } else {
                        res = rsv.status();
                    }
                } else {
                    std::memcpy(buf.data(), &hdr, sizeof(hdr));
                    res = app.append(ByteSpan(buf));
                }
                uint64_t t2 = monotonic_ns();
                if (!res.ok()) {
                    ++sum.err_count;
                }
                if (i == 0) {
                    sum.cold_first_ns = t2 - t1;
                }
                if (i >= warmup_msgs) {
                    pub_hist.record(t2 - t1);
                    if (res.ok()) {
                        ++sum.ok_count;
                        sum.total_bytes += len;
                    }
                }
            }
        }

        uint64_t end_ns = monotonic_ns();
        sum.start_ns = steady_start_ns ? steady_start_ns : run_start_ns;
        sum.end_ns = end_ns;
        sum.publish_p50_ns = pub_hist.percentile_ns(50.0);
        sum.publish_p99_ns = pub_hist.percentile_ns(99.0);
        sum.publish_p999_ns = pub_hist.percentile_ns(99.9);
        sum.publish_max_ns = pub_hist.max_ns();
        sum.sample_count = pub_hist.count();
    } else if (role == "consumer") {
        auto opt = SubscribeOptions::Anonymous(StartPosition::Earliest());
        opt.wait_strategy.type = parse_wait(wait_mode);
        auto tail_res = q.subscribe(opt);
        if (!tail_res) return 21;
        auto& tailer = tail_res.value();

        const uint64_t total_expected = warmup_msgs + measure_msgs;
        LatencyHistogram actual_hist;
        LatencyHistogram sched_hist;
        std::vector<std::byte> copy_buf;
        copy_buf.reserve(std::max<size_t>(64, payload_bytes));

        uint64_t count = 0;
        Sequence expected_seq = 0;
        uint64_t steady_start_ns = 0;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(90);

        while (count < total_expected) {
            if (io_mode == "copy") {
                auto seq_res = tailer.poll_copy(copy_buf);
                if (seq_res.error_code() == ErrorCode::NoData) {
                    if (std::chrono::steady_clock::now() > deadline) break;
                    if (wait_mode == "yield") ::sched_yield();
                    else if (wait_mode != "spin") {
                        auto v = tailer.poll_wait(std::chrono::milliseconds(5));
                        if (v.ok()) {
                            uint64_t recv_ns = monotonic_ns();
                            copy_buf.resize(v.value().size());
                            if (!copy_buf.empty()) {
                                std::memcpy(copy_buf.data(), v.value().payload().data(), v.value().size());
                            }
                            Sequence seq = v.value().sequence();
                            v.value().advance();
                            if (seq != expected_seq) ++sum.seq_errors;
                            expected_seq = seq + 1;
                            if (copy_buf.size() >= sizeof(BenchPayloadHeader)) {
                                BenchPayloadHeader hdr{};
                                std::memcpy(&hdr, copy_buf.data(), sizeof(hdr));
                                if ((hdr.flags & 1U) != 0U) {
                                    if (steady_start_ns == 0) steady_start_ns = recv_ns;
                                    if (recv_ns >= hdr.t1_ns) actual_hist.record(recv_ns - hdr.t1_ns);
                                    if (recv_ns >= hdr.t0_ns) sched_hist.record(recv_ns - hdr.t0_ns);
                                    ++sum.ok_count;
                                    sum.total_bytes += copy_buf.size();
                                }
                            }
                            ++count;
                        }
                    }
                    continue;
                }
                if (!seq_res) {
                    ++sum.err_count;
                    break;
                }
                uint64_t recv_ns = monotonic_ns();
                if (seq_res.value() != expected_seq) ++sum.seq_errors;
                expected_seq = seq_res.value() + 1;
                if (copy_buf.size() >= sizeof(BenchPayloadHeader)) {
                    BenchPayloadHeader hdr{};
                    std::memcpy(&hdr, copy_buf.data(), sizeof(hdr));
                    if ((hdr.flags & 1U) != 0U) {
                        if (steady_start_ns == 0) steady_start_ns = recv_ns;
                        if (recv_ns >= hdr.t1_ns) actual_hist.record(recv_ns - hdr.t1_ns);
                        if (recv_ns >= hdr.t0_ns) sched_hist.record(recv_ns - hdr.t0_ns);
                        ++sum.ok_count;
                        sum.total_bytes += copy_buf.size();
                    }
                }
                ++count;
            } else if (io_mode == "drain") {
                const size_t rem = static_cast<size_t>(std::min<uint64_t>(64ULL, total_expected - count));
                auto dr = tailer.drain(
                    [&](const BorrowedRecord& rec) {
                        uint64_t recv_ns = monotonic_ns();
                        if (rec.sequence != expected_seq) ++sum.seq_errors;
                        expected_seq = rec.sequence + 1;
                        if (rec.payload.size() >= sizeof(BenchPayloadHeader)) {
                            BenchPayloadHeader hdr{};
                            std::memcpy(&hdr, rec.payload.data(), sizeof(hdr));
                            if ((hdr.flags & 1U) != 0U) {
                                if (steady_start_ns == 0) steady_start_ns = recv_ns;
                                if (recv_ns >= hdr.t1_ns) actual_hist.record(recv_ns - hdr.t1_ns);
                                if (recv_ns >= hdr.t0_ns) sched_hist.record(recv_ns - hdr.t0_ns);
                                ++sum.ok_count;
                                sum.total_bytes += rec.payload.size();
                            }
                        }
                        ++count;
                    },
                    rem);
                if (!dr) {
                    ++sum.err_count;
                    break;
                }
                if (dr.value() == 0) {
                    if (std::chrono::steady_clock::now() > deadline) break;
                    if (wait_mode == "yield") {
                        ::sched_yield();
                    } else if (wait_mode != "spin") {
                        auto v = tailer.poll_wait(std::chrono::milliseconds(5));
                        if (v.ok()) {
                            uint64_t recv_ns = monotonic_ns();
                            const auto& view = v.value();
                            if (view.sequence() != expected_seq) ++sum.seq_errors;
                            expected_seq = view.sequence() + 1;
                            if (view.size() >= sizeof(BenchPayloadHeader)) {
                                BenchPayloadHeader hdr{};
                                std::memcpy(&hdr, view.payload().data(), sizeof(hdr));
                                if ((hdr.flags & 1U) != 0U) {
                                    if (steady_start_ns == 0) steady_start_ns = recv_ns;
                                    if (recv_ns >= hdr.t1_ns) actual_hist.record(recv_ns - hdr.t1_ns);
                                    if (recv_ns >= hdr.t0_ns) sched_hist.record(recv_ns - hdr.t0_ns);
                                    ++sum.ok_count;
                                    sum.total_bytes += view.size();
                                }
                            }
                            v.value().advance();
                            ++count;
                        }
                    }
                }
            } else {
                // Zero-copy borrowed read!
                auto v = (wait_mode == "spin") ? tailer.poll()
                                               : tailer.poll_wait(std::chrono::milliseconds(5));
                if (v.error_code() == ErrorCode::NoData) {
                    if (std::chrono::steady_clock::now() > deadline) break;
                    continue;
                }
                if (!v) {
                    ++sum.err_count;
                    break;
                }
                uint64_t recv_ns = monotonic_ns();
                const auto& view = v.value();
                if (view.sequence() != expected_seq) ++sum.seq_errors;
                expected_seq = view.sequence() + 1;
                if (view.size() >= sizeof(BenchPayloadHeader)) {
                    BenchPayloadHeader hdr{};
                    std::memcpy(&hdr, view.payload().data(), sizeof(hdr));
                    if ((hdr.flags & 1U) != 0U) {
                        if (steady_start_ns == 0) steady_start_ns = recv_ns;
                        if (recv_ns >= hdr.t1_ns) actual_hist.record(recv_ns - hdr.t1_ns);
                        if (recv_ns >= hdr.t0_ns) sched_hist.record(recv_ns - hdr.t0_ns);
                        ++sum.ok_count;
                        sum.total_bytes += view.size();
                    }
                }
                v.value().advance();
                ++count;
            }
        }
        uint64_t end_ns = monotonic_ns();
        sum.start_ns = steady_start_ns ? steady_start_ns : end_ns;
        sum.end_ns = end_ns;
        sum.e2e_actual_p50_ns = actual_hist.percentile_ns(50.0);
        sum.e2e_actual_p99_ns = actual_hist.percentile_ns(99.0);
        sum.e2e_actual_p999_ns = actual_hist.percentile_ns(99.9);
        sum.e2e_actual_max_ns = actual_hist.max_ns();
        sum.e2e_sched_p50_ns = sched_hist.percentile_ns(50.0);
        sum.e2e_sched_p99_ns = sched_hist.percentile_ns(99.0);
        sum.e2e_sched_p999_ns = sched_hist.percentile_ns(99.9);
        sum.e2e_sched_max_ns = sched_hist.max_ns();
        sum.sample_count = actual_hist.count();
    }

    ResourceSnapshot r_after = sample_self_resources();
    sum.user_cpu_sec = r_after.user_cpu_sec - r_before.user_cpu_sec;
    sum.sys_cpu_sec = r_after.sys_cpu_sec - r_before.sys_cpu_sec;
    sum.minor_faults = r_after.minor_faults - r_before.minor_faults;
    sum.major_faults = r_after.major_faults - r_before.major_faults;
    sum.vol_ctx = r_after.vol_ctx_switches - r_before.vol_ctx_switches;
    sum.invol_ctx = r_after.invol_ctx_switches - r_before.invol_ctx_switches;
    sum.pss_kib = r_after.pss_kib;

    if (!out_file.empty()) {
        std::ofstream ofs(out_file, std::ios::binary | std::ios::trunc);
        ofs.write(reinterpret_cast<const char*>(&sum), sizeof(sum));
    }
    return (sum.err_count == 0 && sum.seq_errors == 0) ? 0 : 30;
}
