<div align="center">
  <p>
    <a href="docs/p04-report.md">
      <img width="100%" src="docs/assets/banner-en.svg" alt="ChroniclePulse Banner">
    </a>
  </p>

  <p>
    <strong>English</strong> | <a href="README.zh-CN.md">简体中文</a>
  </p>

  <p>
    <img src="https://img.shields.io/badge/platform-Linux%20x86__64-334155?style=flat-square&logo=linux&logoColor=white" alt="Platform Linux x86_64">
    <img src="https://img.shields.io/badge/C%2B%2B-20%20%2F%2023-1C548E?style=flat-square&logo=cplusplus&logoColor=white" alt="C++20 / C++23">
    <img src="https://img.shields.io/badge/dependencies-Zero%20Third--Party-2B6B20?style=flat-square" alt="Zero Third-Party Dependencies">
    <img src="https://img.shields.io/badge/main-M0--M7%20%2B%20P03%20%2B%20P04%20Complete-2B6B20?style=flat-square" alt="M0–M7 + P03 + P04 Complete">
    <img src="https://img.shields.io/badge/6--Matrix%20CTest-84%2F84%20%C2%B7%20816k%20Assertions-1C548E?style=flat-square" alt="6-Matrix CTest 84/84 · 816k Assertions">
    <img src="https://img.shields.io/badge/Valgrind-0%20Bytes%20Leaked-543682?style=flat-square" alt="Valgrind 0 Bytes Leaked">
  </p>

  <p>
    <a href="docs/p04-report.md"><strong>P04 Ultra-Perf &amp; Verification Report</strong></a> &nbsp;·&nbsp;
    <a href="docs/p03-report.md">P03 Report</a> &nbsp;·&nbsp;
    <a href="docs/spec-v1.md">v1 Specification</a> &nbsp;·&nbsp;
    <a href="docs/api.md">API Reference</a> &nbsp;·&nbsp;
    <a href="docs/benchmark.md">P01/P02 Benchmarks</a> &nbsp;·&nbsp;
    <a href="docs/phase1-report.md">Phase 1 Acceptance</a> &nbsp;·&nbsp;
    <a href="docs/decisions.md">Design ADRs</a>
  </p>
</div>

<br>

**ChroniclePulse** is a zero-dependency Linux C++20/23 persistent append-only log message queue inspired by [OpenHFT Chronicle Queue](https://github.com/OpenHFT/Chronicle-Queue). Built for low-latency trading, market-data fan-out, and deterministic local IPC, it delivers **strictly total-ordered multi-producer publishing**, **zero-atomic lock-free single &amp; batch multi-consumer broadcast**, **durable named checkpoint resume**, and **62–70 ns publish median / sub-microsecond tail latency** over memory-mapped segmented files.

All core engineering and formal verification tracks—**Phase 1 Core (`M0–M7`)**, **`P03` Micro-Arch Optimization**, **`P04` Ultra-Perf Refactor**, and the **`V01–V04` 6-Matrix Formal &amp; Chaos Verification Suite**—are now cleanly integrated on **`main`**. Every optimization stays **100% compatible with the frozen `spec-v1` on-disk binary layout** and **`F05` zero-peripheral compile-time trimming**, passing all **6 build/sanitizer matrices (`84/84` CTest · `816,543` permanent assertions · Valgrind `0` bytes leaked · 0 warnings)**.

<p align="center">
  <a href="docs/p04-report.md">
    <img width="100%" src="docs/assets/benchmarks-en.svg" alt="ChroniclePulse P01 → P02 → P03 → P04 4-Generation Performance Evolution">
  </a>
</p>

---

## 🧠 P04 Ultra-Perf Algorithm &amp; Micro-Architectural Pipeline

The figure below traces a record end-to-end through P04's four architectural stages—off-lock **Port-5 256-bit `AVX2 + VPCLMULQDQ`** &amp; fused `copy_and_crc32c_padded`, **2-Level Hierarchical Flat Combining (`Batch-FC` + `SHM IPC-FC`) &amp; zero-mutex `ExclusiveAppender`**, **slim `112 B` `Segment` + Single-RFO commit burst + `MADV_POPULATE_WRITE` 4-lane E-core preheater**, and **`Tailer::drain()` + `BiasedPin` 0-`LOCK` + calibrated `WAITPKG C0.1/C0.2` + bounded metrics**—alongside 64 B hot-path latency evolution and the `V01–V04` verification loop:

<p align="center">
  <a href="docs/p04-report.md">
    <img width="100%" src="docs/assets/p04-algorithm-en.svg" alt="ChroniclePulse P04 Algorithm and Micro-Architectural Pipeline">
  </a>
</p>

| Pipeline Stage | P04 Algorithmic &amp; Micro-Architectural Mechanism | Measured Impact &amp; Formal Proof |
| --- | --- | --- |
| **1. Off-Lock SIMD &amp; Fused Checksum** | **256-bit `AVX2 + VPCLMULQDQ` (Port 5, `8×YMM` + 2-op SSE4.2 fold, zero Barrett)** frees Port 1 for 4-op inline `RecordHeader` CRC; header-inline `crc32c_inline()` (`<= 64 B`); single-pass fused **`copy_and_crc32c_padded()`** (copy + tail zero-pad + CRC in 1 load); runtime CPUID fallback | 1–4 KiB CRC hits **72–74 GB/s (L1) / 55 GB/s (streaming)**; fused cold-source 1 KiB **+14.6%** (`V01` `137.8k` differential checks, 0 errors) |
| **2. 2-Level H-FC &amp; Exclusive Writer** | **L1 in-process `Single + Batch-FC`** with `FsyncEveryRecord` group commit; **L2 cross-process `SHM IPC-FC`** in `ControlBlock::rest` (`10×320 B` slots, **`F_OFD_SETLK`** zero-FD leases, 3-case exact `EOWNERDEAD` recovery); TTAS direct glibc `__lock` read eliminates unlock thundering herd; opt-in 0-mutex **`ExclusiveAppender`** (`locks/writer.lock`) | `4P×4C b=8` **82.85M deliv/s** (`ctx -98.4%`); `4P×4C` IPC **22.24M deliv/s (2.17×)**, `pub p99.9` **-70.4%**; `ExclusiveAppender` `pub p50` **62 ns** (`V03`/`V04` proven) |
| **3. Slim Segment, 1-RFO &amp; 4-Lane Preheat** | **Slim `112 B` `Segment`** (down from 4,168 B) packs hot fields in 1 cache line; raw `TailCursor` + power-of-2 bitmask removes 6–32 `shared_ptr LOCK XADD`s &amp; 45-cycle `DIVQ` from the write lock; **32 B Single-RFO commit burst + 8 B anti-ghost sentinel**; Linux 5.14+ **`MADV_POPULATE_WRITE`** + **elastic 1→2→4 E-core preheater** (`wake_epoch_` fix) | `1P×1C` jumps to **10.07M/s** (`excl` **10.72M/s**); preheater doubles to **5.25 GiB/s**; 4 KiB CRC-verified stream reaches **4,532 MiB/s (4.43 GiB/s, 3.00×)** |
| **4. Zero-Copy `drain()`, `WAITPKG` &amp; Metrics** | Zero-copy batch reader **`Tailer::drain()`** (ILP CRC + `_MM_HINT_T0` prefetch + exception-safe RAII `DrainGuard`) &amp; inlined `poll()`; **`BiasedPin` 0-`LOCK`** refcounting; **`100k`-TSC calibrated `4× C0.1 + 8× C0.2` `WAITPKG`** + `futex_timeout_us=0`; **high-water bounded `MetricsCounters`** (3 lines vs 67) &amp; O(1) **`Queue::segment_rolls()`** | `1P×4C b=8` hits **115.86M deliv/s (peak 116.92M/s)**; 256 B CRC-verified replay reaches **75.10M/s (17.90 GiB/s)**; `1P×4C 500k/s Hybrid` E2E p50 drops to **184 ns** |

---

## 📄 Quickstart &amp; Usage

Explore full public types, ownership rules, error codes, and CMake trimming flags in the [API Reference](docs/api.md), and full P04 proofs, counter-examples, and 4-generation benchmarks in the [P04 Ultra-Perf &amp; Verification Report](docs/p04-report.md).

<details open>
<summary><b>Build &amp; Run 6-Matrix Verification (CMake + Ninja · C++20 / C++23)</b></summary>

```bash
# 1. Native Release build (-O3 -march=native: core lib + 14 test suites + benchmarks + 6 examples + CLI tools)
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCHRONICLEPULSE_CXX_STANDARD=20 \
  -DCHRONICLEPULSE_ENABLE_FAULT_INJECTION=OFF \
  -DCHRONICLEPULSE_NATIVE_ARCH=ON
cmake --build build -j"$(nproc)"

# 2. Run all 14 CTest suites (F01–M7 regression + V01–V04 formal linearizability & SIGKILL chaos)
ctest --test-dir build --output-on-failure -j4

# 3. Run the automated 6-matrix verification runner (816,543 assertions: C++20 / C++23 / ASan+UBSan / TSan / F05 / Valgrind)
./tools/run_full_verification.sh

# 4. Minimal Core-Only build (F05: zero optional modules, zero third-party dependencies)
cmake -S . -B build-core-only -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCHRONICLEPULSE_ENABLE_PREHEATER=OFF -DCHRONICLEPULSE_ENABLE_METRICS=OFF \
  -DCHRONICLEPULSE_ENABLE_BATCH=OFF     -DCHRONICLEPULSE_ENABLE_FAULT_INJECTION=OFF \
  -DCHRONICLEPULSE_BUILD_TESTS=OFF      -DCHRONICLEPULSE_BUILD_BENCHMARKS=OFF \
  -DCHRONICLEPULSE_BUILD_EXAMPLES=OFF   -DCHRONICLEPULSE_BUILD_TOOLS=OFF
cmake --build build-core-only -j"$(nproc)"
```

</details>

<details open>
<summary><b>C++20/23 Core API — Publish, Zero-Atomic Borrowed Read &amp; Named Resume</b></summary>

```cpp
#include "chroniclepulse/chroniclepulse.hpp"
#include <chrono>
#include <iostream>

using namespace chroniclepulse;

int main() {
    QueueConfig cfg;
    cfg.segment_size      = 64ULL * 1024 * 1024;  // 64 MiB aligned segments
    cfg.preheater.enabled = true;                 // Elastic 4-lane MADV_POPULATE_WRITE E-core preheater

    auto q = Queue::open("/tmp/cp_demo", cfg).value();

    // 1. Producer: off-lock 256-bit AVX2+VPCLMULQDQ, 2-Level H-FC + Single-RFO commit burst
    auto appender = q.create_appender().value();
    auto seq = appender.append("TICK|AAPL|231.45|100").value();

    // 2. Named subscriber: cross-process exclusive lock + calibrated Hybrid (WAITPKG C0.1/C0.2) + durable checkpoint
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
<summary><b>Advanced P04 API — ExclusiveAppender, Tailer::drain(), O(1) segment_rolls(), In-Place &amp; Batch</b></summary>

```cpp
// 1. Zero-mutex single-writer fast path (ExclusiveAppender): cross-process exclusive via locks/writer.lock
//    (conflicts return SubscriptionBusy); 62 ns pub p50, 60.05M deliv/s (1P×4C), 4.43 GiB/s at 4 KiB.
auto excl = q.create_exclusive_appender().value();
auto seq0 = excl.append("TICK|AAPL|231.45|100").value();

// 2. Zero-copy batch reader (Tailer::drain): amortizes segment pin & cursor updates across bursts;
//    75.10M/s (17.90 GiB/s) CRC-verified replay, 115.86M deliv/s on 1P×4C b=8 (void or bool early-stop).
auto drained = tailer.drain([&](const BorrowedRecord& rec) {
    handle_tick(rec.sequence, rec.payload_as_string());
    return true;  // Return false to stop early after advancing past `rec`
}, /*max_records=*/64).value();

// 3. O(1) lock-free roll counter (< 1 ns single relaxed load, zero cross-core cache snoop)
uint64_t rolls = q.segment_rolls();

// 4. In-place zero-copy write (recommended >= 1 KiB; RAII aborts & unlocks on exception or scope exit)
if (auto rsv = excl.reserve(4096); rsv.ok()) {
    encode_market_snapshot(rsv.value().buffer());
    auto committed_seq = rsv.value().commit(actual_bytes).value();
}

// 5. Batch publish (Level-1 Batch-FC across concurrent writers: 82.85M deliv/s on 4P×4C b=8)
BatchResult br = appender.append_batch(payload_spans);
if (!br.status.ok()) {
    // Records [br.first_sequence .. br.first_sequence + br.committed_count) are safely committed;
    // retry remaining suffix starting at br.failed_index.
}
```

</details>

<details>
<summary><b>CLI Tools — Platform Probe, Queue Inspector, 6-Matrix Verification &amp; P04 Benchmarks</b></summary>

```bash
# Verify Linux filesystem magic, mmap, fallocate, flock, robust mutex & HW CRC32C
./build/cp_probe /tmp/cp_demo

# Read-only queue inspection + full CRC32C & sequence integrity verification
./build/cp_inspect /tmp/cp_demo --verify-all

# Reproduce the full 6-matrix verification suite (816,543 assertions, 0 warnings / 0 races / 0 leaks)
./tools/run_full_verification.sh

# Reproduce ExclusiveAppender + drain() (60.05M deliv/s) & 1P×4C b=8 broadcast (115.86M deliv/s)
./build/cp_bench --mode threads --producers 1 --consumers 4 --payload 64 \
  --measure 1000000 --warmup 50000 --repeats 3 --seg-mb 64 \
  --write-mode exclusive --read-mode drain --preheat on --wait spin

./build/cp_bench --mode threads --producers 1 --consumers 4 --payload 64 \
  --measure 1000000 --warmup 50000 --repeats 3 --seg-mb 64 \
  --write-mode batch --batch-size 8 --read-mode drain --preheat on --wait spin

# Reproduce 4P×4C SHM IPC-FC (22.24M deliv/s), 4 KiB 4.43 GiB/s stream, 17.90 GiB/s replay & wait_burst
./build/cp_bench --mode ipc --producers 4 --consumers 4 --payload 64 \
  --measure 500000 --warmup 20000 --repeats 3 --seg-mb 64 \
  --write-mode copy --read-mode borrowed --preheat on --wait spin

./build/cp_bench --mode threads --producers 1 --consumers 1 --payload 4096 \
  --measure 500000 --warmup 20000 --repeats 3 --seg-mb 64 \
  --write-mode exclusive --read-mode drain --preheat on --wait spin

./build/cp_bench --mode replay --payload 256 --seg-mb 32 --preheat on
./build/cp_bench --mode wait_burst
```

</details>

---

## ✨ Architecture &amp; Deep Verification Suite

ChroniclePulse cleanly decouples **2-level hierarchical writer combining / exclusive writing** (L1 `Single + Batch-FC` + L2 `control.shm` `IPC-FC` + TTAS robust mutex / zero-mutex `ExclusiveAppender`) from **zero-atomic lock-free reader progress** (`mmap` acquire-reads + `Tailer::drain()` + `BiasedPin`). Slow consumers or `17.90 GiB/s` historical replay readers never block producers or healthy readers.

<p align="center">
  <img width="100%" src="docs/assets/architecture-en.svg" alt="ChroniclePulse Core Architecture">
</p>

| Capability &amp; Verification Suite | Engineering Design &amp; Guarantee | Acceptance &amp; Formal Proof |
| --- | --- | --- |
| **2-Level H-FC &amp; Exclusive Writer** | L1 `Single + Batch-FC` + `FsyncEveryRecord` group commit; L2 `SHM IPC-FC` (`F_OFD_SETLK` + 3-case `EOWNERDEAD`); opt-in 0-mutex `ExclusiveAppender`; `O(N log N)` sweep-line strict linearizability checker | `C01–C03`, `V03` (`154.4k` assertions, 0 violations), TSan |
| **Deterministic Crash &amp; Chaos Storm** | Dual `flock` (`init.lock` + `alive.lock`) distinguishes live attach vs cold rebuild; 8 B Anti-Ghost Sentinel (`X01-b`); 8-wave microsecond `SIGKILL` storm across `SHM IPC-FC` &amp; `ExclusiveAppender` with 0 loss / 0 dup / 0 deadlock | `X01-a/b/c/d`, `V04` (`442.3k` assertions) |
| **Zero-Copy `drain()` &amp; 0-Atomic Lifetime** | `Tailer::drain()` pins once per burst with RAII `DrainGuard` exception/re-entrancy safety; `BiasedPin` removes all 4 `LOCK XADD` ops per `ReadView`, surviving cross-thread handoff &amp; `Queue::close()` | `F02`, `F05`, `V03` 0 VMA/FD leaks |
| **256-Bit `VPCLMULQDQ` &amp; Raw Disk Oracle** | Port-5 `AVX2 + VPCLMULQDQ` `8×YMM` + fused `copy_and_crc32c_padded` + Port-1 4-op header CRC; independent POSIX `pread` + software CRC oracle audits every byte, zero-pad &amp; `Sealed` chain | `V01` (`137.8k` assertions: `0..6000B×16` align + fuzz) |
| **13,200-Step Stateful Model PBT** | 6 random seeds × 2,200 full-API transitions (mid-batch oversize, `.idx` delete/rebuild, `FsyncEveryRecord`, cold reopen) verified byte-for-byte against `ReferenceModel` | `V02` (`82.0k` assertions Stateful PBT) |
| **4-Lane `MADV_POPULATE_WRITE` &amp; `WAITPKG`** | Elastic 1→2→4 E-core preheater (`5.25 GiB/s`); hardware-calibrated `4× C0.1(100k) + 8× C0.2(100k)` `WAITPKG` + `futex_timeout_us=0`; bounded `MetricsCounters` &amp; O(1) `segment_rolls()` | `M7_1`, `M7_4`, `P03–P04` |
| **Named Checkpoints &amp; Modular Trimming** | Exclusive `<name>.lock` + 128 B `temp + fsync + rename + dir fsync` checkpoint; CMake trimming for `PREHEATER`/`METRICS`/`BATCH`/`FAULT_INJECTION` | `F04`, `X02`, `F05` (`84/84` · `816k` assertions) |

---

## ⚡ 4-Generation Benchmarks (`P01 → P02 → P03 → P04`)

Measured on **Ubuntu 22.04.5 LTS · Linux `6.8.0-90-generic` · Intel Core i5-12600KF (6P+4E, 16 vCPUs) · NVMe `ext4` · `g++-12 -O3 -march=native -DNDEBUG` · `CRC32C ON`**. All values are 3-run medians (**100% completion, 0 errors, 0 sequence errors**). Full ablations, counter-example proofs, and reproduction commands are in [docs/p04-report.md](docs/p04-report.md).

<details open>
<summary><b>Throughput &amp; Cross-Process IPC 4-Generation Evolution (64 B Payload, 64 MiB Segment)</b></summary>

| Topology &amp; Mode | P01 Baseline | P02 Baseline | P03 Micro-Arch | **P04 Ultra-Perf (`main`)** | **vs P03 (vs P01)** |
| --- | --- | --- | --- | --- | --- |
| **1P×1C Threads** (`b=1`) | 2.46M/s · 310 ns | 3.48M/s · 202 ns | 3.84M/s · 117 ns | **10.07M/s** (`excl` **10.72M/s**) · pub p50 **70 / 62 ns** | **2.62× (4.09× vs P01)** · `excl` **2.79×** |
| **1P×4C Threads** (`b=1`) | 5.78M deliv/s | 10.14M deliv/s | 14.20M deliv/s | **52.36M deliv/s** (`excl` **60.05M**) · pub p50 **46 / 36 ns** | **3.69× (9.06× vs P01)** · `excl` **4.23×** |
| **4P×1C Threads** (`b=1`) | 1.75M/s · 27.65 µs | 2.53M/s · 7.76 µs | 4.42M/s · 3.62 µs | **8.18M/s · p99.9 1.18 µs · ctx 58** | **1.85× (4.67× vs P01)** · p99.9 **-67%** |
| **4P×4C Threads** (`b=1`) | 5.31M deliv/s · 32.19 µs | 9.02M deliv/s · 8.41 µs | 15.75M deliv/s · 3.64 µs | **34.12M deliv/s · p99.9 1.08 µs · ctx 85** | **2.17× (6.43× vs P01)** · p99.9 **-70%** |
| **1P×1C Batch** (`b=8`) | 2.46M/s (`b=1`) | 10.14M/s | 11.05M/s | **23.02M/s** (`excl+drain` **26.50M/s**, peak 27.32M) | **2.08×–2.40× (10.77× vs P01)** |
| **1P×4C Batch** (`b=8`, `drain`) | 5.78M deliv/s (`b=1`) | 43.64M deliv/s | 45.61M deliv/s | **115.86M deliv/s** (peak **116.92M/s**) | **2.54× (20.0× vs P01, > 115M/s)** |
| **4P×4C Batch** (`b=8`, `Batch-FC`) | 5.31M deliv/s (`b=1`) | 36.60M deliv/s · 229.9 µs | 48.86M deliv/s · 90.1 µs | **82.85M deliv/s · p99.9 28.86 µs · ctx 151** | **1.70× (15.6× vs P01)** · ctx **-98.4%** |
| **1P×1C Cross-Proc IPC** (`b=1`) | 3.35M/s | 3.80M/s | 6.13M/s · E2E 160 ns | **8.43M/s** (peak 8.84M) · E2E p50 **120 ns** | **+37.6% (2.52× vs P01)** · E2E p50 **-25%** |
| **1P×4C Cross-Proc IPC** (`b=1`) | 11.64M deliv/s | 13.16M deliv/s | 21.41M deliv/s | **28.56M deliv/s** · E2E p50 **190 ns** | **+33.5% (2.45× vs P01)** |
| **4P×4C Cross-Proc IPC** (`SHM IPC-FC`) | 6.53M deliv/s · 35.84 µs | 7.45M deliv/s · 17.21 µs | 10.22M deliv/s · 11.68 µs | **22.24M deliv/s · pub p99.9 3.46 µs** | **2.17× (3.41× vs P01)** · p99.9 **-70.4%** |

</details>

<details open>
<summary><b>Open-Loop 500k/s Tail Latency, Payload Scaling, Historical Replay &amp; WAITPKG</b></summary>

| Scenario | P01 Baseline | P02 Baseline | P03 Micro-Arch | **P04 Ultra-Perf (`main`)** | **Key Improvement** |
| --- | --- | --- | --- | --- | --- |
| **1P×1C Open-Loop 500k/s** (`spin`) | pub p99.9 `2.55 µs` | pub p99.9 `0.72 µs` | pub p99.9 `0.26 µs` | **pub p99.9 `0.18 µs`** (p50 `78 ns` · E2E `164 ns`) | **pub p99.9 -30.8% (14.2× vs P01)** |
| **1P×4C Open-Loop 500k/s** (`Hybrid` / `spin`) | pub p99.9 `2.68 µs` | pub p99.9 `0.56 µs` | pub p99.9 `0.28 µs` · E2E `265 ns` | **`Hybrid` pub p99.9 `0.25 µs` · E2E p50 `184 ns`** (`spin` all-rdr p99.9 **`1.93 µs`**) | **pub p50 `87 ns` (-36.5%) · E2E p99 `0.33 µs`** |
| **4P×4C Open-Loop 500k/s** (`spin`) | pub p99.9 `31.87 µs` | pub p99.9 `1.49 µs` | pub p99.9 `0.78 µs` · E2E p99 `0.60 µs` | **pub p99.9 `0.69 µs`** (p50 `141 ns`) · **E2E p99 `0.41 µs`** | **46.2× vs P01 · 99% broadcast `<= 410 ns`** |
| **256 B Streaming** (1P×1C, `copy`) | 467 MiB/s (`1.91M/s`) | 807 MiB/s (`3.31M/s`) | 847 MiB/s (`3.47M/s`) | **1,671 MiB/s** (`6.84M/s` · pub p50 `77 ns`) | **1.97× vs P03 (3.58× vs P01)** |
| **1 KiB Streaming** (1P×1C, `copy`) | 1,096 MiB/s (`1.12M/s`) | 1,602 MiB/s (`1.64M/s`) | 2,424 MiB/s (`2.48M/s`) | **3,800 MiB/s** (`3.89M/s`, peak `3,895 MiB/s`) | **1.57× vs P03 (3.47× vs P01)** |
| **4 KiB Streaming** (1P×1C) | 1,513 MiB/s (`387k/s`) | 2,239 MiB/s (`573k/s`) | 3,047 MiB/s (`780k/s`) | **4,133 MiB/s** (`inplace`) / **4,532 MiB/s (4.43 GiB/s)** (`excl+drain`) | **> 4.4 GiB/s w/ full CRC32C (3.00× vs P01)** |
| **256 B Historical Replay** (`seg=32 MiB`) | 11.36M/s (`2,774 MiB/s`) | 18.66M/s (`4,556 MiB/s`) | 44.76M/s (`10.67 GiB/s`) | **`poll` 52.85M/s (12.60 GiB/s)** / **`drain` 75.10M/s (17.90 GiB/s)** | **`drain` +67.8% vs P03 (6.61× vs P01)** |
| **Idle-Burst `wait_burst`** (10 ms) | — | p50 `17.15 µs` · p99 `1,323 µs` | p50 `13.57 µs` · p99 `105.2 µs` (1 ms poll) | **`Hybrid` `94.98 / 197.6 µs` · exact `ctx=202`** (sub-ms burst `0.21–0.31 µs`) | **Zero 2 ms spurious wakes (opt `futex_timeout_us=1000`)** |

</details>

---

## 🗺️ Progress &amp; Milestone Roadmap

All **Phase 1 milestones (`M0–M7`)**, **`P03` Micro-Arch Optimization**, and **`P04` Ultra-Perf Refactor &amp; `V01–V04` 6-Matrix Verification** are complete and integrated on **`main`**. **Phase 2 (`M8`)** is queued pending production market-data profiles and Auto Signal comparison inputs.

<p align="center">
  <a href="docs/plan.md">
    <img width="100%" src="docs/assets/roadmap-en.svg" alt="ChroniclePulse Roadmap and Progress">
  </a>
</p>

<details>
<summary><b>Detailed Milestone &amp; Acceptance Status Table (M0–M8 &amp; P03–P04)</b></summary>

| Milestone | Scope | Acceptance IDs | Status | Key Commit |
| --- | --- | --- | --- | --- |
| **M0** · Spec Freeze | v1 binary layout, state machine, anti-ghost protocol, 2P2C proofs | Design Review | **Complete** | `2e22ec8` |
| **M1** · Platform &amp; Build | CMake/CTest matrix, C++20/23, `cp_probe`, IPC atomic &amp; `EOWNERDEAD` probe | `F01` | **Complete** | `1ea94f9` |
| **M2** · Minimal Log | Single-segment append/poll, unique commit point, publish pause windows | `F02`, `X01` window | **Complete** | `e379c35` |
| **M3** · Rolling &amp; Index | Automatic segment rolling, rebuildable sparse index, `ENOSPC`/`RLIMIT_FSIZE` | `F03`, `X03` | **Complete** | `0344d56` |
| **M4** · MPMC &amp; IPC | Thread matrix, independent IPC processes, slow-reader isolation, real `SIGKILL` | `C01–C03`, `X01-a/b/c/d` | **Complete** | `469b481` |
| **M5** · Named Resume | Exclusive named `flock`, atomic `fsync+rename` checkpoints, 6 crash windows | `F04`, `X02` | **Complete** | `9a52889` |
| **M6** · Baseline &amp; Leaks | Multi-seed stress, FD/VMA/Valgrind 0-leak verification, P01 open-loop baseline | `P01`, `F05` baseline | **Complete** | `6d9ca3f` |
| **M7** · Low-Latency Tuning | Preheater, cache-line/`SegmentPin`, spin-trylock, batch, wait strategies, examples | `P02`, `F05`, Phase 1 Report | **Complete** | `c97a005` |
| **P03** · Micro-Arch &amp; Formal Verify | 3-Way `PCLMULQDQ` CRC, Flat Combining, TTAS, 1-RFO, `BiasedPin`, `WAITPKG`, dual-lane preheat &amp; `V01–V04` framework | `P03`, `V01–V04` | **Complete** | `4e65a38..bf1675e` |
| **P04** · Ultra-Perf &amp; `main` Merge | 256-bit `AVX2+VPCLMULQDQ`, 2-Level H-FC (`Batch-FC` + `SHM IPC-FC`), `ExclusiveAppender`, `MADV_POPULATE_WRITE` 4-lane preheater, `Tailer::drain()` &amp; `main` integration | `P04`, `V01–V04` (`84/84` · `816k`) | **Complete (`main`)** | `459ce53..ba6d868` |
| **M8** · Auto Signal Study | Paired production market-data stress benchmark vs Auto Signal (Phase 2) | `B01–B02` | **Pending** | — |

</details>

---

## 🧩 Examples &amp; Documentation Index

| Resource | Path | Description |
| --- | --- | --- |
| **P04 Ultra-Perf &amp; Verification Report** | [docs/p04-report.md](docs/p04-report.md) | 7 disassembly bottlenecks, 5 theoretical/HW falsifications, 3-track refactor, 4-gen benchmarks &amp; 6-matrix proof |
| **P03 Optimization &amp; Verification Report** | [docs/p03-report.md](docs/p03-report.md) | 7 micro-arch/lock-free optimizations, counter-example rollback &amp; `V01–V04` framework architecture |
| **v1 Specification** | [docs/spec-v1.md](docs/spec-v1.md) | Frozen on-disk binary structures, commit protocol, dual `flock` lifecycle, 2P2C traces |
| **API Reference** | [docs/api.md](docs/api.md) | Public headers, `ErrorCode` semantics, ownership, thread safety, CMake trimming options |
| **P01/P02 Benchmark Report** | [docs/benchmark.md](docs/benchmark.md) | Complete P01 vs P02 single-variable &amp; combined data, trade-offs, reproducer CLI |
| **Phase 1 Acceptance Report** | [docs/phase1-report.md](docs/phase1-report.md) | Official 3 verdicts, full F/C/X/P/B matrix, durability boundaries &amp; Phase 2 inputs |
| **Architecture ADRs** | [docs/decisions.md](docs/decisions.md) | ADR-001 through ADR-011 design &amp; low-latency trade-off records |
| **Deep Verification Suite &amp; Runner** | [tests/verification/](tests/verification/) · [tools/run_full_verification.sh](tools/run_full_verification.sh) | `V01–V04` differential CRC, model PBT, linearizability, `IPC-FC`/`Exclusive` `SIGKILL` chaos &amp; 6-matrix runner |
| **Examples &amp; CLI Utilities** | [examples/](examples/) · [tools/](tools/) | Single-thread, MPMC, IPC, named replay, forwarder export, `cp_probe` &amp; `cp_inspect` |

---

<div align="center">
  <sub>Built with C++20/23 on Linux · Zero Third-Party Runtime Dependencies · Integrated on <code>main</code> · <a href="README.zh-CN.md">切换至简体中文</a></sub>
</div>
