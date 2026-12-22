<div align="center">
  <p>
    <a href="docs/phase1-report.md">
      <img width="100%" src="docs/assets/banner-en.svg" alt="ChroniclePulse Banner">
    </a>
  </p>

  <p>
    <strong>English</strong> | <a href="README.zh-CN.md">简体中文</a>
  </p>

  <p>
    <img src="https://img.shields.io/badge/platform-Linux%20x86__64-0F172A?style=flat-square&logo=linux&logoColor=white" alt="Platform Linux">
    <img src="https://img.shields.io/badge/C%2B%2B-20%20%2F%2023-1D4ED8?style=flat-square&logo=cplusplus&logoColor=white" alt="C++20 / C++23">
    <img src="https://img.shields.io/badge/dependencies-Zero%20Third--Party-0D9488?style=flat-square" alt="Zero Dependencies">
    <img src="https://img.shields.io/badge/Phase%201-M0--M7%20Complete-15803D?style=flat-square" alt="Phase 1 Complete">
    <img src="https://img.shields.io/badge/CTest%20Matrix-40%2F40%20Passing-16A34A?style=flat-square" alt="CTest 40/40">
    <img src="https://img.shields.io/badge/Valgrind-0%20Bytes%20Leaked-0284C7?style=flat-square" alt="Zero Leaks">
  </p>

  <p>
    <a href="docs/spec-v1.md">v1 Specification</a> &nbsp;·&nbsp;
    <a href="docs/api.md">API Reference</a> &nbsp;·&nbsp;
    <a href="docs/benchmark.md">Benchmark Report</a> &nbsp;·&nbsp;
    <a href="docs/phase1-report.md">Phase 1 Acceptance</a> &nbsp;·&nbsp;
    <a href="docs/decisions.md">Design ADRs</a> &nbsp;·&nbsp;
    <a href="docs/progress.md">Progress Log</a>
  </p>
</div>

<br>

**ChroniclePulse** is a zero-dependency Linux C++20/23 persistent append-only log message queue inspired by [OpenHFT Chronicle Queue](https://github.com/OpenHFT/Chronicle-Queue). Designed for low-latency trading, market-data fan-out, and deterministic local IPC, it delivers **serialized multi-producer total ordering**, **lock-free multi-consumer broadcast**, **named checkpoint resume**, and **sub-microsecond tail latency** over memory-mapped segmented files.

**Phase 1 (M0–M7)** delivers the complete general-purpose queue core, 4-matrix CI verification (ASan+UBSan, TSan, C++23 Release, F05 Trimmed Build), real `SIGKILL` crash-recovery tests, and single-variable P01 → P02 latency optimizations. **Phase 2 (M8)** will benchmark ChroniclePulse head-to-head against Auto Signal on approved production market-data workloads.

<p align="center">
  <a href="docs/benchmark.md">
    <img width="100%" src="docs/assets/benchmarks-en.svg" alt="ChroniclePulse P01 vs P02 Performance Comparison">
  </a>
</p>

---

## 📄 Quickstart & Usage

Explore full public types, ownership rules, error codes, and CMake flags in the [API Reference](docs/api.md).

<details open>
<summary><b>Install & Build (CMake + Ninja · C++20 / C++23)</b></summary>

```bash
# 1. Standard Release build (core library + 10 test suites + benchmarks + examples + CLI tools)
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_STANDARD=20
cmake --build build -j$(nproc)

# 2. Run the full 10-suite CTest regression (unit, rolling, MPMC, multi-process IPC, SIGKILL faults, stress)
ctest --test-dir build --output-on-failure

# 3. Minimal Core-Only build (F05: zero optional modules, zero external dependencies)
cmake -S . -B build-core-only -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCHRONICLEPULSE_ENABLE_PREHEATER=OFF -DCHRONICLEPULSE_ENABLE_METRICS=OFF \
  -DCHRONICLEPULSE_ENABLE_BATCH=OFF     -DCHRONICLEPULSE_ENABLE_FAULT_INJECTION=OFF \
  -DCHRONICLEPULSE_BUILD_TESTS=OFF      -DCHRONICLEPULSE_BUILD_BENCHMARKS=OFF \
  -DCHRONICLEPULSE_BUILD_EXAMPLES=OFF   -DCHRONICLEPULSE_BUILD_TOOLS=OFF
cmake --build build-core-only -j$(nproc)
```

</details>

<details open>
<summary><b>C++20/23 API — Publish, Zero-Copy Borrowed Read & Named Resume</b></summary>

```cpp
#include "chroniclepulse/chroniclepulse.hpp"
#include <chrono>
#include <iostream>

using namespace chroniclepulse;

int main() {
    QueueConfig cfg;
    cfg.segment_size      = 64ULL * 1024 * 1024;  // 64 MiB aligned segments
    cfg.preheater.enabled = true;                 // Lazy background data + index preheater

    auto q = Queue::open("/tmp/cp_demo", cfg).value();

    // 1. Producer: lock-serialized unique commit point, HW SSE4.2 CRC32C off-lock
    auto appender = q.create_appender().value();
    auto seq = appender.append("TICK|AAPL|231.45|100").value();

    // 2. Named subscriber: exclusive cross-process lock + explicit atomic checkpoint
    auto sub_opts = SubscribeOptions::Named("strategy_alpha", StartPosition::Earliest());
    sub_opts.wait_strategy.type = WaitStrategyType::Hybrid;
    auto tailer = q.subscribe(sub_opts).value();

    if (auto view = tailer.poll_wait(std::chrono::milliseconds(10)); view.ok()) {
        std::cout << "seq=" << view.value().sequence()
                  << " data=" << view.value().payload_as_string() << "\n";
        view.value().advance();       // Advance in-memory cursor
        (void)tailer.checkpoint();    // Explicit durable temp + fsync + rename checkpoint
    }
}
```

</details>

<details>
<summary><b>Advanced API — In-Place Zero-Copy Write (≥ 1 KiB) & Batch Publish</b></summary>

```cpp
// In-place write: encode directly into mmap segment (recommended for >= 1 KiB payloads)
// RAII automatically aborts and releases the write lock on exception or scope exit.
if (auto rsv = appender.reserve(4096); rsv.ok()) {
    encode_market_snapshot(rsv.value().buffer());
    auto committed_seq = rsv.value().commit(actual_bytes).value();
}

// Batch publish: single lock acquisition, preserves per-record atomicity & partial prefix safety
BatchResult br = appender.append_batch(payload_spans);
if (!br.status.ok()) {
    // Records [br.first_sequence .. br.first_sequence + br.committed_count) are already committed;
    // retry remaining suffix starting from br.failed_index.
}
```

</details>

<details>
<summary><b>CLI Tools — Platform Probe, Queue Inspector & Open-Loop Benchmark</b></summary>

```bash
# Verify Linux filesystem magic, mmap, fallocate, flock, robust mutex & SSE4.2 CRC32C
./build/cp_probe /tmp/cp_demo

# Read-only queue inspection + full CRC32C & sequence integrity verification
./build/cp_inspect /tmp/cp_demo --verify-all

# Reproduce 1P×4C 500k msg/s open-loop low-latency benchmark
./build-bench/cp_bench --mode threads --producers 1 --consumers 4 --payload 64 \
  --measure 1000000 --warmup 50000 --repeats 5 --rate 500000 --seg-mb 64 \
  --write-mode copy --read-mode borrowed --preheat on --wait spin

# Compare BusySpin / Yield / Hybrid / Futex under long-idle burst workload
./build-bench/cp_bench --mode wait_burst
```

</details>

---

## ✨ Architecture & Core Features

ChroniclePulse cleanly separates **writer serialization** (`control.shm` adaptive robust mutex) from **lock-free reader progress** (`mmap` acquire-reads with thread-private `SegmentPin`). Slow consumers or historical replay readers never block producers.

<p align="center">
  <img width="100%" src="docs/assets/architecture-en.svg" alt="ChroniclePulse Core Architecture">
</p>

| Capability | Engineering Design & Guarantee | Verification |
| --- | --- | --- |
| **MPMC Total-Order Broadcast** | Threads and independent processes serialize via cross-process `PTHREAD_MUTEX_ROBUST` + 64-step user-space `_mm_pause() + trylock` spin; readers are 100% lock-free (`release/acquire`) | `C01`, `C02`, `C03`, TSan 0 races |
| **Deterministic Crash Recovery** | Dual `flock` (`init.lock` + `alive.lock`) distinguishes live attach vs cold-start rebuild; `EOWNERDEAD` tail repair, 8 B Anti-Ghost Sentinel (`X01-b`), and authoritative `kStateSealed` segment chain | `X01-a/b/c/d` real `SIGKILL` |
| **Zero-Copy Borrowed Read & In-Place Write** | Per-Tailer `SegmentPin` eliminates cross-core `shared_ptr` refcount bouncing; `ReadView` survives segment rolls and `Queue::close()`; RAII `WriteReservation` handles unwind safely | `F02`, `F05`, `M7_2` |
| **Background Dual Preheater** | Lazily started on first `create_appender()` (zero overhead for read-only/consumer processes); prefaults both data segment and sparse index; auto-unpins from single-CPU hot cores | `M7_1`, `P02-1` (-97% roll spike) |
| **Named Consumers & Atomic Checkpoints** | Exclusive cross-process `<name>.lock` (`flock LOCK_EX\|LOCK_NB`); 128 B CRC32C + `queue_id` checkpoint via `temp + fsync + rename + dir fsync`; explicit `checkpoint()` (at-least-once) | `F04`, `X02` 6 `SIGKILL` windows |
| **Rebuildable Sparse Index & Storage Faults** | Lock-free `seek()` with strict anchor verification and automatic scan fallback on missing/corrupt `.idx`; rejects corrupt payloads (`CorruptedData`) and handles `ENOSPC`/`RLIMIT_FSIZE` safely | `F03`, `X03` |
| **Adaptive Wait Strategies** | Selectable `BusySpin`, `Yield`, `Hybrid` (default, Dekker-barrier `FUTEX_WAIT`), and `Futex` balancing sub-microsecond active latency against ~98% idle CPU savings | `M7_4`, `P02-4` |
| **Compile-Time Modular Trimming** | Toggle `PREHEATER`, `METRICS`, `BATCH`, and `FAULT_INJECTION` via CMake; zero third-party dependencies; clean `(queue_id, seq, bytes)` export boundary for external forwarders | `F05`, `build-core-only`, `build-trimmed-test` |

---

## ⚡ Verified Benchmarks (P01 Baseline vs P02 Optimized)

Measured on **Ubuntu 22.04.5 LTS · Linux `6.8.0-90-generic` · Intel Core i5-12600KF · NVMe `ext4` · `g++-12 -O3 -march=native` · `CRC32C ON`**. All latencies are cross-run medians (`5×1M` samples per run, instrumentation overhead `29.97 ns/op`, `over=0`, 100% completion). Full single-variable experiments and `[min..max]` ranges are documented in [docs/benchmark.md](docs/benchmark.md).

<details open>
<summary><b>Throughput & Cross-Process IPC Capacity (64 B, 64 MiB Segment)</b></summary>

| Topology & Mode | P01 Baseline (M6) | P02 Optimized (M7) | Speedup / Change |
| --- | --- | --- | --- |
| **1P×1C Threads** (`b=1`) | 2.46M msg/s · roll 1,598 µs | **3.44M msg/s** · roll **52.1 µs** | **+39.5%** · roll **-96.7%** |
| **1P×4C Threads** (`b=1`) | 1.45M pub / 5.78M deliv/s | **3.15M pub / 12.62M deliv/s** | **+118.2%** · CPU **-55%** |
| **4P×1C Threads** (`b=1`) | 1.75M msg/s · 465,953 ctx | **2.46M msg/s** · **555 ctx** | **+40.7%** · ctx **-99.9%** |
| **4P×4C Threads** (`b=1`) | 1.33M pub / 5.31M deliv/s · 542k ctx | **2.34M pub / 9.34M deliv/s** · **1.2k ctx** | **+75.8%** · ctx **-99.8%** |
| **1P×4C Threads Batch** (`b=8`) | 5.78M deliv/s (`b=1`) | **10.91M pub / 43.64M deliv/s** | **7.5×** |
| **4P×4C Threads Batch** (`b=8`) | 5.31M deliv/s (`b=1`) | **9.15M pub / 36.60M deliv/s** | **6.9×** |
| **1P×1C Cross-Process IPC** | 3.35M msg/s · E2E p99.9 3.17 µs | **3.80M msg/s** · E2E p99.9 **1.87 µs** | **+13.4%** · E2E **-41.0%** |
| **1P×4C Cross-Process IPC** | 2.91M / 11.64M deliv/s · 7.47 µs | **3.29M / 13.16M deliv/s** · **5.05 µs** | **+13.1%** · E2E **-32.4%** |
| **4P×4C Cross-Process IPC** | 1.63M / 6.53M deliv/s · 34.81 µs | **1.94M / 7.75M deliv/s** · **16.09 µs** | **+18.7%** · E2E **-53.8%** · ctx **-99%** |

</details>

<details>
<summary><b>Open-Loop 500k msg/s Tail Latency (Coordinated-Omission Free, 5×1M Samples)</b></summary>

| Topology & Segment | Metric | P01 Baseline | P02 Optimized | Improvement |
| --- | --- | --- | --- | --- |
| **1P×1C** (64 MiB, 1 roll) | Publish p99.9 / All-Reader p99.9 / Roll | 2.55 / 188.93 / 1,683.85 µs | **0.72 / 6.82 / 47.03 µs** | **-71.8% / -96.4% / -97.2%** |
| **1P×4C** (64 MiB, 1 roll) | Publish p99.9 / All-Reader p99.9 / Roll | 2.68 / 455.68 / 1,748.48 µs | **0.53 / 2.12 / 52.27 µs** | **-80.2% / -99.5% / -97.0%** |
| **4P×4C** (64 MiB, 1 roll) | Publish p99.9 / All-Reader p99.9 / Roll | 31.87 / 1,429.50 / 1,789.03 µs | **1.49 / 2.58 / 75.47 µs** | **-95.3% / -99.8% / -95.8%** |
| **1P×1C** (4 MiB, 24 rolls) | Publish p99.9 / E2E p99.9 / Roll | 2.86 / 53.76 / 155.96 µs | **0.63 / 6.67 / 43.57 µs** | **-78.0% / -87.6% / -72.1%** |

</details>

<details>
<summary><b>Payload Sweep, Historical Replay & Wait Strategy Trade-Offs</b></summary>

| Scenario | P01 Baseline | P02 Optimized | Notes |
| --- | --- | --- | --- |
| **256 B** (1P×1C) | 1.91M msg/s (467 MiB/s) | **3.31M msg/s (807 MiB/s)** | E2E p99.9 `19.33 → 0.78 µs` |
| **1 KiB** (1P×1C) | 1.12M msg/s (1,096 MiB/s) | **1.64M msg/s (1,602 MiB/s)** | **+46.2%** |
| **4 KiB** (1P×1C, `inplace`) | 387.2k msg/s (1,512 MiB/s) | **670.0k msg/s (2,617 MiB/s)** | **+73.0%**, E2E p50 `2.40 → 1.44 µs` |
| **Historical Replay** (256 B) | 11.36M msg/s (2.77 GiB/s) | **18.00M msg/s (4.39 GiB/s)** | 125k slow-reader catchup `10.98 → 7.12 ms` |
| **Long-Idle Burst** (100×10, 10 ms gap) | `BusySpin`: 1.01 CPU-s (1.89 µs wake) | `Hybrid`: **0.02 CPU-s** (13.3 µs 1st / 2.8 µs burst) | **~98% idle CPU saved**; 500k/s steady p99.9 `4.40 µs` |

</details>

---

## 🗺️ Progress & Milestone Roadmap

All **Phase 1 milestones (M0–M7)** are implemented, verified across 4 build matrices, and documented in [docs/phase1-report.md](docs/phase1-report.md). **Phase 2 (M8)** is queued pending production market-data profiles and Auto Signal comparison inputs.

<p align="center">
  <a href="docs/plan.md">
    <img width="100%" src="docs/assets/roadmap-en.svg" alt="ChroniclePulse Roadmap and Progress">
  </a>
</p>

<details>
<summary><b>Detailed Milestone & Acceptance Status Table (M0–M8)</b></summary>

| Milestone | Scope | Acceptance IDs | Status | Key Commit |
| --- | --- | --- | --- | --- |
| **M0** · Spec Freeze | v1 binary layout, state machine, anti-ghost protocol, 2P2C proofs | Design Review | **Complete** | `2e22ec8` |
| **M1** · Platform & Build | CMake/CTest matrix, C++20/23, `cp_probe`, IPC atomic & `EOWNERDEAD` probe | `F01` | **Complete** | `1ea94f9` |
| **M2** · Minimal Log | Single-segment append/poll, unique commit point, publish pause windows | `F02`, `X01` window | **Complete** | `e379c35` |
| **M3** · Rolling & Index | Automatic segment rolling, rebuildable sparse index, `ENOSPC`/`RLIMIT_FSIZE` | `F03`, `X03` | **Complete** | `0344d56` |
| **M4** · MPMC & IPC | Thread matrix, independent IPC processes, slow-reader isolation, real `SIGKILL` | `C01–C03`, `X01-a/b/c/d` | **Complete** | `469b481` |
| **M5** · Named Resume | Exclusive named `flock`, atomic `fsync+rename` checkpoints, 6 crash windows | `F04`, `X02` | **Complete** | `9a52889` |
| **M6** · Baseline & Leaks | Multi-seed stress, FD/VMA/Valgrind 0-leak verification, P01 open-loop baseline | `P01`, `F05` baseline | **Complete** | `6d9ca3f` |
| **M7** · Low-Latency Tuning | Preheater, cache-line/`SegmentPin`, spin-trylock, batch, wait strategies, examples | `P02`, `F05`, Phase 1 Report | **Complete** | `c97a005` |
| **M8** · Auto Signal Study | Paired production market-data stress benchmark vs Auto Signal (Phase 2) | `B01–B02` | **Pending** | — |

</details>

---

## 🧩 Examples & Documentation Index

| Resource | Path | Description |
| --- | --- | --- |
| **v1 Specification** | [docs/spec-v1.md](docs/spec-v1.md) | On-disk binary structures, commit protocol, dual `flock` lifecycle, 2P2C traces |
| **API Reference** | [docs/api.md](docs/api.md) | Public headers, `ErrorCode` semantics, ownership, thread safety, CMake options |
| **Benchmark Report** | [docs/benchmark.md](docs/benchmark.md) | Complete P01 vs P02 single-variable & combined data, trade-offs, reproducer CLI |
| **Phase 1 Acceptance Report** | [docs/phase1-report.md](docs/phase1-report.md) | Official 3 verdicts, full F/C/X/P/B matrix, durability boundaries & Phase 2 inputs |
| **Architecture ADRs** | [docs/decisions.md](docs/decisions.md) | ADR-001 through ADR-011 design & low-latency trade-off records |
| **Runnable Examples** | [examples/](examples/) | Single-thread, MPMC threads, IPC producer/consumer, named replay, forwarder export |
| **CLI Utilities** | [tools/](tools/) | `cp_probe` (Linux capability probe) and `cp_inspect` (read-only CRC verifier) |
| **Phase 2 Protocol** | [docs/comparison.md](docs/comparison.md) | Paired experimental protocol for upcoming Auto Signal market-data comparison |

---

<div align="center">
  <sub>Built with C++20/23 on Linux · Zero Third-Party Runtime Dependencies · <a href="README.zh-CN.md">切换至简体中文</a></sub>
</div>
