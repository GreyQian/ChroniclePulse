<div align="center">
  <p>
    <a href="docs/p03-report.md">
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
    <img src="https://img.shields.io/badge/optimization-M0--M7%20%2B%20P03%20Complete-15803D?style=flat-square" alt="P03 Complete">
    <img src="https://img.shields.io/badge/6--Matrix%20CTest-84%2F84%20Passing-16A34A?style=flat-square" alt="CTest 84/84">
    <img src="https://img.shields.io/badge/Valgrind-0%20Bytes%20Leaked-0284C7?style=flat-square" alt="Zero Leaks">
  </p>

  <p>
    <a href="docs/p03-report.md"><strong>P03 Optimization &amp; Verification Report</strong></a> &nbsp;·&nbsp;
    <a href="docs/spec-v1.md">v1 Specification</a> &nbsp;·&nbsp;
    <a href="docs/api.md">API Reference</a> &nbsp;·&nbsp;
    <a href="docs/benchmark.md">P01/P02 Benchmarks</a> &nbsp;·&nbsp;
    <a href="docs/phase1-report.md">Phase 1 Acceptance</a> &nbsp;·&nbsp;
    <a href="docs/decisions.md">Design ADRs</a>
  </p>
</div>

<br>

**ChroniclePulse** is a zero-dependency Linux C++20/23 persistent append-only log message queue inspired by [OpenHFT Chronicle Queue](https://github.com/OpenHFT/Chronicle-Queue). Designed for low-latency trading, market-data fan-out, and deterministic local IPC, it delivers **serialized/combined multi-producer total ordering**, **zero-atomic lock-free multi-consumer broadcast**, **named checkpoint resume**, and **~100 ns publish / sub-microsecond tail latency** over memory-mapped segmented files.

Building on **Phase 1 (M0–M7)** while remaining **100% compatible with the frozen `spec-v1` on-disk binary format**, the **P03 Algorithmic & Micro-Architectural Iteration** introduces **Corsix 3-way parallel `PCLMULQDQ` folding CRC32C**, **in-process Flat Combining + cross-process TTAS robust locks**, **Single-RFO commit bursts**, **`BiasedPin` zero-atomic reference counting**, **Intel `WAITPKG` sub-microsecond hardware wakeups**, and an **elastic dual-lane preheater**—verified across **6 build/sanitizer matrices (`84/84` CTest suites + Valgrind 0 leaks)** via the new **V01–V04 formal linearizability & multi-process `SIGKILL` chaos suite**.

<p align="center">
  <a href="docs/p03-report.md">
    <img width="100%" src="docs/assets/benchmarks-en.svg" alt="ChroniclePulse P01 vs P02 vs P03 Performance Evolution">
  </a>
</p>

---

## 🧠 P03 Algorithmic & Micro-Architectural Pipeline

The diagram below traces a message end-to-end across off-lock parallel checksum folding, multi-writer Flat Combining / TTAS arbitration, single-RFO cache-line commit bursts, zero-atomic `BiasedPin` borrowing, Intel `WAITPKG` cache-line wakeups, hot-path nanosecond breakdown, and the V01–V04 verification suite:

<p align="center">
  <a href="docs/p03-report.md">
    <img width="100%" src="docs/assets/p03-algorithm-en.jpg" alt="ChroniclePulse P03 Algorithmic and Micro-Architectural Pipeline">
  </a>
</p>

| Pipeline Stage | P03 Algorithmic & Hardware Mechanism | Measured Impact & Proof |
| --- | --- | --- |
| **1. Off-Lock Parallel Compute** | **Corsix 3-way `SSE4.2 + PCLMULQDQ` carryless folding CRC32C** (breaks 3-cycle dependency chain, `> 8 B/cycle`); **4-op inline `RecordHeader` CRC** (`~10 cycles`, 0 call/branch); `pthread_atfork`-safe `cached_pid()` eliminates in-lock `SYS_getpid` | 256 B CRC-verified replay hits **44.76M/s (10.67 GiB/s)**; in-lock syscalls `25,003 → 0` (`V01` differential check) |
| **2. Flat Combining & TTAS Lock** | **In-process Flat Combining** (`32×64 B` isolated slots; Combiner batch-commits all ready threads in one lock hold across rolls); **cross-process TTAS coherent read-spin** (`writer_pid == 0` in `MESI Shared`) before `trylock` + `EOWNERDEAD` repair | `4P×1C` **4.42M/s (+74.5%)**; `4P×4C` **15.75M deliv/s**; `1P×4C` IPC **21.41M deliv/s (+62.6%)** |
| **3. Single-RFO Burst & Preheater** | Leaves `[offset..offset+32)` untouched (`Empty`, `MESI Shared`) during payload write, clears `next_offset` 8 B sentinel (`X01-b`), then emits one **32 B 5-store commit burst** (3 RFOs → 1 RFO); **elastic dual-lane preheater** pinned to upper/E-cores | 1P×1C publish `p50` **117 ns (best 99 ns)**; 4 KiB streaming **3,047 MiB/s (3.0 GiB/s, 2.01×)** |
| **4. Zero-Atomic Read & `WAITPKG`** | **`BiasedPin` biased refcounting** executes **0 `LOCK XADD` ops** on owner-thread `ReadView` borrow/release (falls back to `shared_refs` across threads); **Intel `WAITPKG` (`_umonitor` + `_umwait C0.2`)** wakes directly on cache-line invalidation; 32 single-writer `MOV` metrics stripes | `Hybrid` idle-burst wake `p99` drops `1,323 → 105 µs` (**-92.0%**), saving **~99% idle CPU** (`V03` + TSan 0 races) |

---

## 📄 Quickstart & Usage

Explore full public types, ownership rules, error codes, and CMake flags in the [API Reference](docs/api.md), and deep P03 proofs in [docs/p03-report.md](docs/p03-report.md).

<details open>
<summary><b>Build & Run 6-Matrix Verification (CMake + Ninja · C++20 / C++23)</b></summary>

```bash
# 1. Native Release build (core library + 14 test suites + benchmarks + examples + CLI tools)
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_STANDARD=20 \
  -DCMAKE_CXX_FLAGS_RELEASE="-O3 -march=native -DNDEBUG"
cmake --build build -j$(nproc)

# 2. Run all 14 CTest suites (F01–M7 regression + V01–V04 formal linearizability & SIGKILL chaos)
ctest --test-dir build --output-on-failure -j4

# 3. Run the automated 6-matrix verification runner (C++20 / C++23 / ASan+UBSan / TSan / F05 / Valgrind)
./tools/run_full_verification.sh

# 4. Minimal Core-Only build (F05: zero optional modules, zero external dependencies)
cmake -S . -B build-core-only -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCHRONICLEPULSE_ENABLE_PREHEATER=OFF -DCHRONICLEPULSE_ENABLE_METRICS=OFF \
  -DCHRONICLEPULSE_ENABLE_BATCH=OFF     -DCHRONICLEPULSE_ENABLE_FAULT_INJECTION=OFF \
  -DCHRONICLEPULSE_BUILD_TESTS=OFF      -DCHRONICLEPULSE_BUILD_BENCHMARKS=OFF \
  -DCHRONICLEPULSE_BUILD_EXAMPLES=OFF   -DCHRONICLEPULSE_BUILD_TOOLS=OFF
cmake --build build-core-only -j$(nproc)
```

</details>

<details open>
<summary><b>C++20/23 API — Publish, Zero-Atomic Borrowed Read & Named Resume</b></summary>

```cpp
#include "chroniclepulse/chroniclepulse.hpp"
#include <chrono>
#include <iostream>

using namespace chroniclepulse;

int main() {
    QueueConfig cfg;
    cfg.segment_size      = 64ULL * 1024 * 1024;  // 64 MiB aligned segments
    cfg.preheater.enabled = true;                 // Lazy elastic dual-lane data + index preheater

    auto q = Queue::open("/tmp/cp_demo", cfg).value();

    // 1. Producer: off-lock 3-way PCLMULQDQ CRC32C, Flat Combining + single-RFO commit burst
    auto appender = q.create_appender().value();
    auto seq = appender.append("TICK|AAPL|231.45|100").value();

    // 2. Named subscriber: exclusive cross-process lock + Hybrid (Intel WAITPKG) + durable checkpoint
    auto sub_opts = SubscribeOptions::Named("strategy_alpha", StartPosition::Earliest());
    sub_opts.wait_strategy.type = WaitStrategyType::Hybrid;
    auto tailer = q.subscribe(sub_opts).value();

    if (auto view = tailer.poll_wait(std::chrono::milliseconds(10)); view.ok()) {
        std::cout << "seq=" << view.value().sequence()
                  << " data=" << view.value().payload_as_string() << "\n";
        view.value().advance();       // Advance cursor (0 LOCK instructions via BiasedPin)
        (void)tailer.checkpoint();    // Explicit durable temp + fsync + rename checkpoint
    }
}
```

</details>

<details>
<summary><b>Advanced API — In-Place Zero-Copy Write (≥ 1 KiB) & Batch Publish</b></summary>

```cpp
// In-place write: encode directly into mmap segment (recommended >= 1 KiB; 3.0 GiB/s at 4 KiB)
// RAII automatically aborts and releases the write lock on exception or scope exit.
if (auto rsv = appender.reserve(4096); rsv.ok()) {
    encode_market_snapshot(rsv.value().buffer());
    auto committed_seq = rsv.value().commit(actual_bytes).value();
}

// Batch publish: off-lock stack CRC pre-compute, single lock hold (up to 50.16M deliv/s on 4P×4C)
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
# Verify Linux filesystem magic, mmap, fallocate, flock, robust mutex & HW CRC32C
./build/cp_probe /tmp/cp_demo

# Read-only queue inspection + full CRC32C & sequence integrity verification
./build/cp_inspect /tmp/cp_demo --verify-all

# Reproduce 4P×4C Flat Combining broadcast & open-loop low-latency benchmarks
./build/cp_bench --mode threads --producers 4 --consumers 4 --payload 64 \
  --measure 1000000 --warmup 50000 --repeats 3 --seg-mb 64 \
  --write-mode copy --read-mode borrowed --preheat on --wait spin

# Reproduce 256 B 44.76M/s (10.67 GiB/s) replay & WAITPKG idle-burst comparison
./build/cp_bench --mode replay --payload 256 --seg-mb 32 --preheat on
./build/cp_bench --mode wait_burst
```

</details>

---

## ✨ Architecture & Deep Verification Suite

ChroniclePulse cleanly separates **writer serialization/combining** (in-process Flat Combining + `control.shm` TTAS robust mutex) from **zero-atomic lock-free reader progress** (`mmap` acquire-reads with `BiasedPin`). Slow consumers or 10+ GiB/s historical replay readers never block producers.

<p align="center">
  <img width="100%" src="docs/assets/architecture-en.svg" alt="ChroniclePulse Core Architecture">
</p>

| Capability & Verification Suite | Engineering Design & Guarantee | Acceptance & Formal Proof |
| --- | --- | --- |
| **MPMC Total Order & Linearizability** | In-process Flat Combining + cross-process TTAS `PTHREAD_MUTEX_ROBUST`; `O(N log N)` sweep-line checker verifies strict real-time linearizability | `C01–C03`, `V03` (0 violations), TSan |
| **Deterministic Crash & Chaos Recovery** | Dual `flock` (`init.lock` + `alive.lock`) distinguishes live attach vs cold rebuild; `EOWNERDEAD` tail repair, 8 B Anti-Ghost Sentinel (`X01-b`), 8-wave `SIGKILL` storm | `X01-a/b/c/d`, `V04` chaos storm |
| **Zero-Atomic Borrowed Read & In-Place Write** | `BiasedPin` removes all 4 `LOCK XADD` ops per `ReadView`, surviving cross-thread handoff, `Tailer` moves, rolls, and `Queue::close()`; RAII `WriteReservation` unwind | `F02`, `F05`, `M7_2`, `V03` 0 VMA/FD leaks |
| **3-Way Folding CRC & Raw Disk Oracle** | `SSE4.2 + PCLMULQDQ` 3-way folding + 4-op header CRC; independent POSIX `pread` + software CRC oracle audits every byte, zero-padding & `Sealed` chain | `V01` (`0..6000B×16` align + bit-flip fuzz) |
| **13,200-Step Stateful Model PBT** | 6 random seeds × 2,200 full-API transitions (mid-batch oversize, `.idx` deletion/rebuild, `FsyncEveryRecord`, cold reopen) checked byte-for-byte vs `ReferenceModel` | `V02` Stateful Property Check |
| **Elastic Preheater & `WAITPKG` Engine** | Lazy start on first `create_appender()`, elastic 2nd lane >1.5 GiB/s pinned to upper/E-cores; `BusySpin`, `Yield`, `Hybrid` (Intel `WAITPKG` + Dekker `FUTEX_WAIT`), `Futex` | `M7_1`, `M7_4`, `P03.5–P03.7` |
| **Named Checkpoints & Modular Trimming** | Exclusive `<name>.lock` + 128 B `temp + fsync + rename + dir fsync` checkpoint; CMake trimming for `PREHEATER`/`METRICS`/`BATCH`/`FAULT_INJECTION` | `F04`, `X02`, `F05` (`84/84` across 6 matrices) |

---

## ⚡ 3-Generation Benchmarks (P01 Baseline → P02 M7 → P03 Micro-Arch)

Measured on **Ubuntu 22.04.5 LTS · Linux `6.8.0-90-generic` · Intel Core i5-12600KF · NVMe `ext4` · `g++-12 -O3 -march=native` · `CRC32C ON`**. Full data and 6-matrix verification logs are in [docs/p03-report.md](docs/p03-report.md) and [docs/benchmark.md](docs/benchmark.md).

<details open>
<summary><b>Throughput & Cross-Process IPC Capacity (64 B, 64 MiB Segment)</b></summary>

| Topology & Mode | P01 Baseline (M6) | P02 Optimized (M7) | **P03 Micro-Arch Tuned** | **P03 Gain** |
| --- | --- | --- | --- | --- |
| **1P×1C Threads** (`b=1`) | 2.46M/s · pub p50 310 ns | 3.48M/s · pub p50 202 ns | **3.84M/s (peak 4.11M) · pub p50 117 ns** | **+56% vs P01 · pub p50 -42% vs P02** |
| **1P×4C Threads** (`b=1`) | 1.45M / 5.78M deliv/s | 2.53M–3.15M / 10.14M–12.62M deliv/s | **3.55M / 14.20M deliv/s (peak 15.24M)** | **2.46× vs P01 · pub p50 125 ns (-55%)** |
| **4P×1C Threads** (`b=1`) | 1.75M/s · p99.9 27.65 µs | 2.53M/s · p99.9 7.76 µs | **4.42M/s (peak 4.61M) · p99.9 3.62 µs** | **+74.5% vs P02 (2.53× vs P01)** |
| **4P×4C Threads** (`b=1`) | 1.33M / 5.31M deliv/s | 2.25M / 9.02M deliv/s · p99.9 8.41 µs | **3.94M / 15.75M deliv/s · p99.9 3.64 µs** | **+74.7% vs P02 (2.96× vs P01)** |
| **1P×4C Threads Batch** (`b=8`) | 5.78M deliv/s (`b=1`) | 10.91M / 43.64M deliv/s | **11.40M / 45.61M deliv/s (peak 45.80M)** | **7.89× vs P01** |
| **4P×4C Threads Batch** (`b=8`) | 5.31M deliv/s (`b=1`) | 9.15M / 36.60M deliv/s | **12.22M / 48.86M deliv/s (peak 50.16M)** | **+33.5% vs P02 (9.19× vs P01)** |
| **1P×1C Cross-Process IPC** | 3.35M/s · E2E p99.9 3.17 µs | 3.80M/s · E2E p99.9 1.87 µs | **6.13M/s · E2E p50 0.16 µs · p99.9 1.36 µs** | **+61.4% vs P02 (+82.9% vs P01)** |
| **1P×4C Cross-Process IPC** | 2.91M / 11.64M deliv/s | 3.29M / 13.16M deliv/s | **5.35M / 21.41M deliv/s · E2E p50 0.21 µs** | **+62.6% vs P02 (+83.9% vs P01)** |
| **4P×4C Cross-Process IPC** | 1.63M / 6.53M deliv/s | 1.86M / 7.45M deliv/s · pub p99.9 17.21 µs | **2.56M / 10.22M deliv/s · pub p99.9 11.68 µs** | **+37.3% vs P02 · pub p99.9 -32%** |

</details>

<details open>
<summary><b>Open-Loop 500k/s Tail Latency, High-Bandwidth Payloads, Replay & WAITPKG</b></summary>

| Scenario | P01 Baseline | P02 Optimized | **P03 Micro-Arch Tuned** | **Key Improvement** |
| --- | --- | --- | --- | --- |
| **1P×1C Open-Loop 500k/s** | pub p99.9 `2.55 µs` / all-rdr `188.9 µs` | pub p99.9 `0.72 µs` / all-rdr `6.82 µs` | **pub p99.9 `0.26 µs` / all-rdr `1.48 µs`** | **Publish p99.9 -63.9% · All-rdr -78.3%** |
| **1P×4C Open-Loop 500k/s** (`Hybrid`) | pub p99.9 `2.68 µs` / E2E p99 `1.65 µs` | pub p99.9 `0.56 µs` | **pub p99.9 `0.28 µs` / E2E p99 `0.34 µs`** | **99% broadcast E2E <= 343 ns** |
| **4P×4C Open-Loop 500k/s** (`spin`) | pub p99.9 `31.87 µs` / E2E p99 `6.24 µs` | pub p99.9 `1.49 µs` | **pub p99.9 `0.78 µs` / E2E p99 `0.60 µs`** | **Publish p99.9 -47.7% (40.9× vs P01)** |
| **1 KiB Streaming** (1P×1C, 16 rolls) | 1.12M/s (1,096 MiB/s) · p99.9 `29.8 µs` | 1.64M/s (1,602 MiB/s) · p99.9 `20.6 µs` | **2.48M/s (2,424 MiB/s) · E2E p99.9 `2.90 µs`** | **Bandwidth +51.3% · E2E p99.9 -85.9%** |
| **4 KiB Streaming** (1P×1C, `inplace`) | 387.2k/s (1,513 MiB/s) | 573.1k/s (2,239 MiB/s) · pub p50 `1.39 µs` | **779.9k/s (3,047 MiB/s ≈ 3.0 GiB/s) · `0.66 µs`** | **3.0 GiB/s w/ CRC32C · pub p50 -52%** |
| **Historical Replay** (256 B) | 11.36M/s (2.77 GiB/s) · catchup `10.98 ms` | 18.66M/s (4.45 GiB/s) · catchup `7.03 ms` | **44.76M/s (10.67 GiB/s) · catchup `2.94 ms`** | **2.40× replay vs P02 (3.94× vs P01)** |
| **Idle-Burst `Hybrid` Wakeup** | — | p50 `17.15 µs` · p99 `1,323.01 µs` | **p50 `13.57 µs` · p99 `105.22 µs` (~99% CPU saved)** | **WAITPKG removes EEVDF spike (-92.0%)** |

</details>

---

## 🗺️ Progress & Milestone Roadmap

All **Phase 1 milestones (M0–M7)** plus the **P03 Algorithmic Iteration & V01–V04 6-Matrix Verification** are complete. **Phase 2 (M8)** is queued pending production market-data profiles and Auto Signal comparison inputs.

<p align="center">
  <a href="docs/plan.md">
    <img width="100%" src="docs/assets/roadmap-en.svg" alt="ChroniclePulse Roadmap and Progress">
  </a>
</p>

<details>
<summary><b>Detailed Milestone & Acceptance Status Table (M0–M8 & P03)</b></summary>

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
| **P03** · Micro-Arch & Formal Verify | 3-Way `PCLMULQDQ` CRC, Flat Combining, TTAS, 1-RFO, `BiasedPin`, `WAITPKG`, dual-lane preheat & `V01–V04` 6-matrix verification | `P03`, `V01–V04` (`84/84`) | **Complete** | `4e65a38..70ec263` |
| **M8** · Auto Signal Study | Paired production market-data stress benchmark vs Auto Signal (Phase 2) | `B01–B02` | **Pending** | — |

</details>

---

## 🧩 Examples & Documentation Index

| Resource | Path | Description |
| --- | --- | --- |
| **P03 Optimization & Verification Report** | [docs/p03-report.md](docs/p03-report.md) | 7 micro-arch/lock-free optimizations, counter-example rollback, P01/P02/P03 benchmarks & V01–V04 proofs |
| **v1 Specification** | [docs/spec-v1.md](docs/spec-v1.md) | On-disk binary structures, commit protocol, dual `flock` lifecycle, 2P2C traces |
| **API Reference** | [docs/api.md](docs/api.md) | Public headers, `ErrorCode` semantics, ownership, thread safety, CMake options |
| **P01/P02 Benchmark Report** | [docs/benchmark.md](docs/benchmark.md) | Complete P01 vs P02 single-variable & combined data, trade-offs, reproducer CLI |
| **Phase 1 Acceptance Report** | [docs/phase1-report.md](docs/phase1-report.md) | Official 3 verdicts, full F/C/X/P/B matrix, durability boundaries & Phase 2 inputs |
| **Architecture ADRs** | [docs/decisions.md](docs/decisions.md) | ADR-001 through ADR-011 design & low-latency trade-off records |
| **Deep Verification Suite & Runner** | [tests/verification/](tests/verification/) · [tools/run_full_verification.sh](tools/run_full_verification.sh) | `V01–V04` differential CRC, 13,200-step model PBT, linearizability, `SIGKILL` chaos & 6-matrix runner |
| **Examples & CLI Utilities** | [examples/](examples/) · [tools/](tools/) | Single-thread, MPMC, IPC, named replay, forwarder export, `cp_probe` & `cp_inspect` |

---

<div align="center">
  <sub>Built with C++20/23 on Linux · Zero Third-Party Runtime Dependencies · <a href="README.zh-CN.md">切换至简体中文</a></sub>
</div>
