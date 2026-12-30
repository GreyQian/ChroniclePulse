<div align="center">
  <p>
    <a href="docs/p05-report.md">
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
    <img src="https://img.shields.io/badge/milestones-M0--M7%20%2B%20P03--P05%20Complete-2B6B20?style=flat-square" alt="M0–M7 + P03–P05 Complete">
    <img src="https://img.shields.io/badge/6--Matrix%20CTest-70%2F70%20%C2%B7%201.91M%20Assertions-1C548E?style=flat-square" alt="6-Matrix CTest 70/70 · 1.91M Assertions">
    <img src="https://img.shields.io/badge/Valgrind%20%2F%20TSan-0%20Leaks%20%C2%B7%200%20Races-543682?style=flat-square" alt="Valgrind 0 Leaks · TSan 0 Races">
  </p>

  <p>
    <a href="docs/p05-report.md"><strong>P05 Deep Perf &amp; Verification Report</strong></a> &nbsp;·&nbsp;
    <a href="docs/p04-report.md">P04 Report</a> &nbsp;·&nbsp;
    <a href="docs/p03-report.md">P03 Report</a> &nbsp;·&nbsp;
    <a href="docs/spec-v1.md">v1 Specification</a> &nbsp;·&nbsp;
    <a href="docs/api.md">API Reference</a> &nbsp;·&nbsp;
    <a href="docs/benchmark.md">P01/P02 Benchmarks</a> &nbsp;·&nbsp;
    <a href="docs/phase1-report.md">Phase 1 Acceptance</a> &nbsp;·&nbsp;
    <a href="docs/decisions.md">Design ADRs</a>
  </p>
</div>

<br>

**ChroniclePulse** is a zero-dependency Linux C++20/23 persistent append-only log message queue inspired by [OpenHFT Chronicle Queue](https://github.com/OpenHFT/Chronicle-Queue). Built for low-latency trading, market-data fan-out, and deterministic local IPC, it delivers **strictly total-ordered multi-producer publishing**, **zero-atomic lock-free single &amp; batch multi-consumer broadcast**, **durable named checkpoint resume**, and **65 ns publish median (`11.76M/s` 1P1C · `72.13M deliv/s` cross-process batch IPC · `5.61 GiB/s` 4 KiB CRC-verified streaming) with `6.72 µs` idle-burst wakeup** over memory-mapped segmented files.

All core engineering and formal verification tracks—**Phase 1 Core (`M0–M7`)**, **`P03` Micro-Arch Optimization**, **`P04` Ultra-Perf Refactor**, **`P05` Two-Phase Deferred-Commit &amp; Zero-CAS Batch SHM IPC-FC**, and the **`V01–V04` 6-Matrix Formal &amp; Chaos Verification Suite**—are complete. Every optimization stays **100% compatible with the frozen `spec-v1` on-disk binary layout (`ControlBlock == 4096 B`)** and **`F05` zero-peripheral compile-time trimming**, passing all **6 CI matrices (`70/70` CTest + F05 core-only library + Valgrind `0` bytes leaked / `0` illegal insns + Non-Fault TSan `0` data races · `1,909,313` permanent assertions · 0 warnings)**.

<p align="center">
  <a href="docs/p05-report.md">
    <img width="100%" src="docs/assets/benchmarks-en.svg" alt="ChroniclePulse P01 → P04 → P05 5-Generation Performance Evolution">
  </a>
</p>

---

## 🧠 P05 Two-Phase Commit, Zero-CAS Batch IPC-FC &amp; Micro-Arch Pipeline

The figure below traces single and batched records end-to-end through P05's four architectural pillars—**Two-Phase Deferred-Commit &amp; Asymmetric `MEMBARRIER_CMD_GLOBAL_EXPEDITED`**, **Lock-Owned Zero-CAS H-FC &amp; 3-Region Split-CL Batch SHM IPC-FC (`5×704 B`) with 4-Case Partial-Batch `EOWNERDEAD` Recovery**, **Spill-Free Dual-Port CRC32C &amp; `Tailer::poll()`/`drain()` Codegen Surgery**, and **Predictive `4E+2P` Preheater &amp; Adaptive Keep-Warm Futex Backoff**—backed by `1,909,313` `V01–V04` formal and chaos assertions:

<p align="center">
  <a href="docs/p05-report.md">
    <img width="100%" src="docs/assets/p05-algorithm-en.svg" alt="ChroniclePulse P05 Two-Phase Commit, Zero-CAS Batch IPC-FC and Micro-Arch Pipeline">
  </a>
</p>

| Pipeline Stage | P05 Algorithmic &amp; Micro-Architectural Breakthrough | Measured Impact &amp; Formal Proof |
| --- | --- | --- |
| **1. Two-Phase Commit &amp; Asymmetric `MEMBARRIER`** | **Two-Phase Deferred-Commit Burst** (`append_batch` + L1/L2 Combiners: Phase 1 writes payloads/headers &amp; zeros `Rec[1..N].state_word=0` with `Rec[0]==0`; Phase 2 sweeps `Rec[0..N-1]` forward, preserving `X01-a/b/c`); `ExclusiveAppender` registers **`MEMBARRIER_CMD_GLOBAL_EXPEDITED`** (`LOCK XCHG → MOV` release, auto-fallback on TSan/unsupported kernels); cold-path splitting shrinks `append()` `13.2 KiB → 2.1 KiB` (frame `480 → 88 B`, 0 `vzeroupper`) | `1P×1C` rises to **`11.76M/s`** (+16.8%, `pub p50 65 ns`, `e2e p50 107 ns`); `ExclusiveAppender` peaks at **`13.81M/s`** (single-run `16.28M/s` / `33 ns`); `4P×1C` hits **`9.56M/s`** (+16.9%) |
| **2. Zero-CAS H-FC &amp; 3-Region Batch SHM IPC-FC** | **Lock-Owned Zero-CAS** eliminates `Claimed` CAS; **3-Region Split-CL `IpcFcSlot` (`5×704 B = 3,520 B` inside `4096 B` `ControlBlock`)**: CL0 Peer→Combiner, CL1 Combiner→Peer (`result_gen`), CL2..10 `576 B` staging (single `<=576 B` &amp; batch `<=8` items `<=544 B`); Wake-Before-Unlock + **4-Case Exact-Once `EOWNERDEAD` recovery** (completing partial Phase-2 suffix `[done_k..rcount-1]`); fixed `UMWAIT` lock-release check (`12.8 µs → ~400 ns`) | **`IPC 4P×4C b=8` hits `18.03M / 72.13M deliv/s`** (peak `74.96M`, **2.05× vs P04**, **`ctx 77` -97.8%**, **3.20× vs IPC `b=1`**); `4P×4C b=8` hit reaches **`97.66M deliv/s` · `pub p99.9 4.80 µs` (-83.4%)** |
| **3. Spill-Free Dual-Port SIMD &amp; `K=4` `drain()` Surgery** | Paired load-store-fold `copy_and_crc32c_padded` (**`<= 12 YMM`**, 0 spills) + sole-writer fused `append()`; Dual-Port L1 **`crc32c_hot_l1()`** (`89.4 GB/s` @ 4 KiB L1) &amp; `[1024..2048 B]` dual-port; `Tailer::poll()` frame **`0x78 → 0x38`** (in-place `Result<ReadView>` + CL0 cached seg ptr); `Tailer::drain()` pre-`DrainGuard` fast `NoData` + 16-item batch trampoline + backlog-gated **`K=4` interleaved SIMD** (strict `sw0→sw3` short-circuiting) | **`4 KiB inplace` reaches `5,744 MiB/s` (`5.61 GiB/s`, +39.0%, peak `6.47 GiB/s`)**; `1 KiB` reaches **`4,662 MiB/s`** (+22.7%); `64 B` replay `poll` **`86.34M/s`** / `drain` **`140.13M/s`**; `256 B` replay **`18.01 GiB/s`**, catchup **`2.19 ms` (-48.1%)** |
| **4. Predictive `4E+2P` Preheater &amp; Keep-Warm Futex** | Fixes `2 ms` poll clamp; EWMA velocity + **`ETA < 55 ms`** trigger + **`kMaxWorkers=6`** (`4` E-cores `[12..15]` + `2` opportunistic idle P-cores `>= 3.8 GiB/s`) + `min(lanes,4)` coop `seg0→seg1` prefault + **`2 ms / 200 µs` adaptive CV sleep**; **Adaptive Keep-Warm Futex** (`500 µs × 50 ms → exp → unbounded`) holds shallow C1E during bursts and zeroes deep-idle CPU | Open-loop `500k/s` **`ctx` cut `-83.5%`** (`1P×4C Hybrid` `e2e_act 168 ns`, `all_rdr p99.9 0.71 µs`); **`wait_burst Hybrid` `wake_1st p50 6.72 µs` (14.1× faster)**, `p99 23.36 µs` (-88.2%), post-50 ms deep idle **`0.0000u/0.0000s, ctx=1`** |

---

## 📄 Quickstart &amp; Usage

Explore full public types, ownership rules, error codes, and CMake trimming flags in the [API Reference](docs/api.md), and full P05 proofs, rejected negative results, codegen measurements, and 5-generation benchmarks in the [P05 Deep Perf &amp; Verification Report](docs/p05-report.md).

<details open>
<summary><b>Build &amp; Run 6-Matrix Verification (CMake + Ninja · C++20 / C++23)</b></summary>

```bash
# 1. Native Release build (-O3 -march=native: core lib + 14 test suites + benchmarks + examples + CLI tools)
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCHRONICLEPULSE_CXX_STANDARD=20 \
  -DCHRONICLEPULSE_ENABLE_FAULT_INJECTION=OFF \
  -DCHRONICLEPULSE_NATIVE_ARCH=ON
cmake --build build -j"$(nproc)"

# 2. Run all 14 CTest suites (F01–M7 regression + V01–V04 25 formal linearizability & SIGKILL chaos tests)
ctest --test-dir build --output-on-failure -j4

# 3. Run the automated 6-matrix verification runner (70/70 CTest + F05 core + Valgrind 0 leaks · 1,909,313 asserts)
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
<summary><b>C++20/23 Core API — Fused Publish, Zero-Atomic Borrowed Read, Keep-Warm Wait &amp; Named Resume</b></summary>

```cpp
#include "chroniclepulse/chroniclepulse.hpp"
#include <chrono>
#include <iostream>

using namespace chroniclepulse;

int main() {
    QueueConfig cfg;
    cfg.segment_size      = 64ULL * 1024 * 1024;  // 64 MiB aligned segments
    cfg.preheater.enabled = true;                 // Predictive velocity 4E+2P (kMaxWorkers=6) adaptive preheater

    auto q = Queue::open("/tmp/cp_demo", cfg).value();

    // 1. Producer: sole-writer fused copy+CRC32C; concurrent writers use Zero-CAS L1/L2 H-FC + Two-Phase commit
    auto appender = q.create_appender().value();
    auto seq = appender.append("TICK|DEMO01|102.45|500").value();

    // 2. Named subscriber: exclusive lock + Adaptive Keep-Warm Hybrid (WAITPKG + 500us×50ms -> deep sleep)
    auto sub_opts = SubscribeOptions::Named("strategy_alpha", StartPosition::Earliest());
    sub_opts.wait_strategy.type = WaitStrategyType::Hybrid;
    auto tailer = q.subscribe(sub_opts).value();

    if (auto view = tailer.poll_wait(std::chrono::milliseconds(10)); view.ok()) {
        std::cout << "seq=" << view.value().sequence()
                  << " data=" << view.value().payload_as_string() << "\n";
        view.value().advance();       // Advance cursor (in-place Result + 0-LOCK BiasedPin)
        (void)tailer.checkpoint();    // Explicit durable temp + fsync + rename checkpoint
    }
}
```

</details>

<details>
<summary><b>Advanced P05 API — Asymmetric ExclusiveAppender, K=4 Batch-Trampoline drain(), Dual-Port In-Place &amp; Batch IPC-FC</b></summary>

```cpp
// 1. Zero-mutex single-writer fast path (ExclusiveAppender): cross-process exclusive + MEMBARRIER_CMD_GLOBAL_EXPEDITED
//    plain MOV commit (0 LOCK/MFENCE, auto XCHG fallback on TSan/old kernels): peak 16.28M/s (33 ns), 1 KiB 4,662 MiB/s.
auto excl = q.create_exclusive_appender().value();
auto seq0 = excl.append("TICK|DEMO01|102.45|500").value();

// 2. Zero-copy batch reader (Tailer::drain): pre-DrainGuard fast NoData + 16-item batch trampoline + K=4 SIMD;
//    64 B replay 140.13M/s (8.55 GiB/s), 256 B CRC-verified replay 73.78M/s (18.01 GiB/s, catchup 2.19 ms).
auto drained = tailer.drain([&](const BorrowedRecord& rec) {
    handle_tick(rec.sequence, rec.payload_as_string());
    return true;  // Return false to stop early after advancing past `rec`
}, /*max_records=*/64).value();

// 3. O(1) lock-free roll counter (< 1 ns single relaxed load, zero cross-core cache snoop)
uint64_t rolls = q.segment_rolls();

// 4. In-place zero-copy write (4 KiB uses Dual-Port crc32c_hot_l1() + 4E+2P preheater: 5,744 MiB/s = 5.61 GiB/s, pk 6.47 GiB/s)
if (auto rsv = excl.reserve(4096); rsv.ok()) {
    encode_market_snapshot(rsv.value().buffer());
    auto committed_seq = rsv.value().commit(actual_bytes).value();
}

// 5. Batch publish (Two-Phase Deferred-Commit + Batch SHM IPC-FC: 72.13M deliv/s on IPC 4P×4C b=8, ctx=77)
BatchResult br = appender.append_batch(payload_spans);
if (!br.status.ok()) {
    // Records [br.first_sequence .. br.first_sequence + br.committed_count) are safely committed;
    // retry remaining suffix starting at br.failed_index.
}
```

</details>

<details>
<summary><b>CLI Tools — Platform Probe, Queue Inspector, 6-Matrix Verification &amp; P05 Benchmarks</b></summary>

```bash
# Verify Linux filesystem magic, mmap, fallocate, flock, robust mutex & HW CRC32C
./build/cp_probe /tmp/cp_demo

# Read-only queue inspection + full CRC32C & sequence integrity verification
./build/cp_inspect /tmp/cp_demo --verify-all

# Reproduce the full 6-matrix verification suite (70/70 CTest + Valgrind 0 leaks · 1,909,313 assertions)
./tools/run_full_verification.sh

# Reproduce IPC 4P×4C b=8 Batch SHM IPC-FC (72.13M deliv/s, 2.05×, ctx=77) & 1P×1C (11.76M/s, 65 ns)
./build/cp_bench --mode ipc --producers 4 --consumers 4 --payload 64 \
  --measure 500000 --warmup 20000 --repeats 3 --seg-mb 64 \
  --write-mode batch --batch-size 8 --read-mode borrowed --preheat on --wait spin

./build/cp_bench --mode threads --producers 1 --consumers 1 --payload 64 \
  --measure 1000000 --warmup 50000 --repeats 3 --seg-mb 64 \
  --write-mode copy --read-mode borrowed --preheat on --wait spin

# Reproduce 4 KiB inplace 5.61 GiB/s stream, 64 B/256 B replay (140.13M/s / 18.01 GiB/s) & 6.72 us wait_burst
./build/cp_bench --mode threads --producers 1 --consumers 1 --payload 4096 \
  --measure 500000 --warmup 20000 --repeats 3 --seg-mb 64 \
  --write-mode inplace --read-mode borrowed --preheat on --wait spin

./build/cp_bench --mode replay --payload 64 --seg-mb 32 --preheat on
./build/cp_bench --mode replay --payload 256 --seg-mb 32 --preheat on
./build/cp_bench --mode wait_burst
```

</details>

---

## ✨ Architecture &amp; Deep Verification Suite

ChroniclePulse cleanly decouples **Two-Phase Deferred-Commit, Zero-CAS 2-level hierarchical combining / asymmetric exclusive writing** (L1 Zero-CAS + L2 `control.shm` 3-region Split-CL `5×704 B` Batch `IPC-FC` + `MEMBARRIER` `ExclusiveAppender`) from **zero-atomic lock-free reader progress** (`mmap` acquire-reads + 16-item batch-trampoline `K=4` SIMD `Tailer::drain()` + `BiasedPin`). Slow consumers or `18.01 GiB/s` historical replay readers never block producers or healthy readers.

<p align="center">
  <img width="100%" src="docs/assets/architecture-en.svg" alt="ChroniclePulse Core Architecture">
</p>

| Capability &amp; Verification Suite | Engineering Design &amp; Guarantee | Acceptance &amp; Formal Proof |
| --- | --- | --- |
| **Two-Phase Commit, Zero-CAS H-FC &amp; `MEMBARRIER`** | L1/L2 Two-Phase Deferred-Commit; L2 3-Region Split-CL `5×704 B` Batch SHM `IPC-FC` (`F_OFD_SETLK` + 4-case partial-batch `EOWNERDEAD`); `ExclusiveAppender` `MEMBARRIER_CMD_GLOBAL_EXPEDITED` plain `MOV`; `O(N log N)` strict linearizability checker | `C01–C03`, `V03` (`155.2k` assertions, 10 tests), TSan 0 races |
| **Deterministic Crash &amp; Batch Chaos Storm** | Dual `flock` (`init.lock` + `alive.lock`) separates live attach vs cold rebuild; 8 B Anti-Ghost Sentinel (`X01-b`); 8-wave cross-process `Batch SHM IPC-FC` `SIGKILL` storm + deterministic Case-4 partial-batch `EOWNERDEAD` test (0 loss / 0 dup / 0 deadlock) | `X01-a/b/c/d`, `V04` (`749.5k` assertions, 6 tests) |
| **Zero-Copy `K=4` `drain()` &amp; 0-Atomic Lifetime** | `Tailer::drain()` pre-`DrainGuard` fast `NoData` + 16-item batch trampoline + backlog-gated `K=4` interleaved SIMD (`sw0→sw3` short-circuiting); `BiasedPin` 0-`LOCK` refcounting &amp; in-place `Result<ReadView>`, surviving cross-thread handoff &amp; `Queue::close()` | `F02`, `F05`, `V03` 0 VMA/FD leaks |
| **Spill-Free Dual-Port CRC32C &amp; Raw Disk Oracle** | `<= 12 YMM` spill-free `copy_and_crc32c_padded` + `[1024..2048 B]` &amp; `crc32c_hot_l1()` Dual-Port CRC32C; independent POSIX `pread` + software CRC oracle audits every byte, zero-pad &amp; `Sealed` chain | `V01` (`922.7k` assertions, 8 tests: `0..9000B×16` align + fuzz) |
| **13,200-Step Stateful Model PBT** | 6 random seeds × 2,200 full-API transitions (mid-batch oversize, `.idx` delete/rebuild, `FsyncEveryRecord`, cold reopen) verified byte-for-byte against `ReferenceModel` | `V02` (`82.0k` assertions Stateful PBT) |
| **Predictive `4E+2P` Preheater &amp; Keep-Warm Futex** | EWMA `ETA < 55 ms` + `kMaxWorkers=6` (`4E+2P` overflow) + `2 ms/200 µs` adaptive CV sleep; `500 µs × 50 ms → exp → unbounded` Adaptive Keep-Warm Futex delivering `6.72 µs` burst wake and `0.0000s` deep idle | `M7_1`, `M7_4`, `P03–P05` |
| **Named Checkpoints &amp; Modular Trimming** | Exclusive `<name>.lock` + 128 B `temp + fsync + rename + dir fsync` checkpoint; CMake trimming for `PREHEATER`/`METRICS`/`BATCH`/`FAULT_INJECTION` | `F04`, `X02`, `F05` (`70/70` · `1,909,313` assertions) |

---

## ⚡ 5-Generation Benchmarks (`P01 → P02 → P03 → P04 → P05`)

Measured on **Ubuntu 22.04.5 LTS · Linux `6.8.0-90-generic` · Intel Core i5-12600KF (6P+4E, 16 vCPUs) · NVMe `ext4` · `g++-12 -O3 -march=native -DNDEBUG` · `CRC32C ON`**. All values are isolated 3-run medians (**100% completion, 0 errors, 0 sequence errors**). Full ablations, negative-result proofs, and reproduction commands are in [docs/p05-report.md](docs/p05-report.md).

<details open>
<summary><b>Throughput &amp; Cross-Process IPC 5-Generation Evolution (64 B Payload, 64 MiB Segment)</b></summary>

| Topology &amp; Mode | P01 Baseline | P03 Micro-Arch | P04 Ultra-Perf | **P05 Deep Perf (Verified)** | **vs P04 (vs P01)** |
| --- | --- | --- | --- | --- | --- |
| **1P×1C Threads** (`b=1`, normal) | 2.46M/s · 310 ns | 3.84M/s · 117 ns | 10.07M/s · 70 ns | **11.76M/s · pub p50 `65 ns` · E2E `107 ns`** | **+16.8% (4.78× vs P01)** |
| **1P×1C Threads** (`b=1`, `exclusive`) | — | — | 10.72M/s · 62 ns | **10.60M/s** median (peak **13.81M/s** / single-run **16.28M/s** · `33 ns` peak) | Peak **+28.8%–+51.9%** |
| **1P×4C Threads** (`b=1`, lock-step*) | 5.78M deliv/s | 14.20M deliv/s | 52.36M* (~38ms lag) | **10.07M / 40.29M deliv/s · E2E `179 ns` · all_rdr p99.9 `2.23 µs`** | Harness fixed to true lock-step* (~38 ms → **179 ns**) |
| **4P×1C Threads** (`b=1`, normal) | 1.75M/s · 27.65 µs | 4.42M/s · 3.62 µs | 8.18M/s · 478 ns | **9.56M/s · pub p50 `391 ns` · p99.9 `1.12 µs`** | **+16.9% (5.46× vs P01)** |
| **4P×4C Threads** (`b=1`, `drain`) | 5.31M deliv/s | 15.75M deliv/s | 34.12M* (`borrowed`) | **7.93M / 31.74M deliv/s · p99.9 `1.27 µs`** | Lock-step `drain` beats `borrowed` **+7.8%** |
| **1P×1C Batch** (`b=8`, `excl+drain`) | 2.46M/s (`b=1`) | 11.05M/s | 26.50M/s | **21.61M/s · E2E p50 `6.74 µs`** (`batch/drain` 21.51M/s) | Tight batch latency (`e2e p99.9 60.41 µs`) |
| **1P×4C Batch** (`b=8`, `borrowed`) | 5.78M deliv/s (`b=1`) | 45.61M deliv/s | 87.57M deliv/s | **23.30M / 93.20M deliv/s** (peak **25.87M / 103.5M**) | **+6.4% (> 103M peak deliv/s)** |
| **4P×4C Batch** (`b=8`, `drain`) | 5.31M deliv/s (`b=1`) | 48.86M · 90.1 µs | 82.85M · 28.86 µs | **24.42M / 97.66M deliv/s · pub p99.9 `4.80 µs`** (`1h/0m`; cold `67.95M`) | **pub p99.9 `-83.4%`**, preheat hit **`+17.9%`** |
| **1P×1C Cross-Proc IPC** (`b=1`) | 3.35M/s | 6.13M/s · 0.16 µs | 8.43M/s · 0.12 µs | **9.74M/s · E2E p50 `0.13 µs` · pub p99.9 `1.20 µs`** | **+15.5% (2.91× vs P01)** |
| **1P×4C Cross-Proc IPC** (`b=1`) | 11.64M deliv/s | 21.41M deliv/s | 28.56M deliv/s | **8.76M / 35.04M deliv/s · pub p99.9 `1.07 µs`** | **+22.7% (3.01× vs P01)** |
| **4P×4C Cross-Proc IPC** (`b=1`, SHM IPC-FC) | 6.53M deliv/s | 10.22M deliv/s | 22.24M deliv/s | **5.63M / 22.50M deliv/s · pub p99.9 `4.37 µs`** | **+1.3% (3.45× vs P01)** |
| **4P×4C Cross-Proc IPC** (`b=8`, Batch IPC-FC) | — | — | 35.16M · ctx `3,432` | **18.03M / 72.13M deliv/s** (peak **74.96M**) · **p99.9 `7.34 µs` · ctx `77`** | **2.05× vs P04 · ctx `-97.8%` · 3.20× vs IPC `b=1`** |

*\*Note: P05 fixed `cons_steady_recv` 64 B false sharing in `bench_main.cpp`, turning threaded `1P×4C` from P04's ~38 ms stalled-consumer lag into genuine lock-step broadcast (`179 ns` e2e p50, `2.23 µs` all-reader p99.9).*

</details>

<details open>
<summary><b>Open-Loop 500k/s Tail Latency, Payload Scaling, Historical Replay &amp; Keep-Warm Futex</b></summary>

| Scenario | P01 Baseline | P03 Micro-Arch | P04 Ultra-Perf | **P05 Deep Perf (Verified)** | **Key Improvement** |
| --- | --- | --- | --- | --- | --- |
| **1P×1C Open-Loop 500k/s** (`spin`) | pub p99.9 `2.55 µs` | pub p99.9 `0.26 µs` | pub p99.9 `0.18 µs` · E2E `164 ns` | **pub `73 ns / 0.16 µs` · E2E `155 ns` · ctx `1,337`** | **pub p99.9 `-11.1%` · ctx `-83.6%`** |
| **1P×4C Open-Loop 500k/s** (`Hybrid`) | pub p99.9 `2.68 µs` | pub `137 ns / 0.28 µs` | pub `87 ns` · E2E `184 ns` | **pub `80 ns` · E2E `168 ns` · all-rdr p99.9 `0.71 µs` · ctx `1,368`** | **all-rdr p99.9 `0.71 µs` · ctx `-83.3%`** |
| **4P×4C Open-Loop 500k/s** (`spin`) | pub p99.9 `31.87 µs` | pub p99.9 `0.78 µs` | pub `141 ns / 0.69 µs` | **pub `137 ns / 0.49 µs` · E2E `240 ns` · ctx `1,387`** | **pub p99.9 `-29.0%` (65× vs P01)** |
| **256 B Streaming** (1P×1C, normal) | 467 MiB/s | 847 MiB/s | 1,671 MiB/s (`6.84M/s`) | **2,076 MiB/s (`8.51M/s` · pub p50 `68 ns` · `3h/1m`)** | **+24.4% vs P04 (4.45× vs P01)** |
| **1 KiB Streaming** (1P×1C, `exclusive`) | 1,096 MiB/s | 2,424 MiB/s | 3,800 MiB/s (`6h/2m`) | **4,662 MiB/s (`4.77M/s` · pub p50 `86 ns` · `7h/1m`)** | **+22.7% vs P04 (`normal` `4,603 MiB/s`)** |
| **4 KiB Streaming** (1P×1C, `inplace`) | 1,513 MiB/s | 3,047 MiB/s | 4,133 MiB/s (`24h/7m`) | **5,744 MiB/s (`5.61 GiB/s` · peak `6.47 GiB/s` · `27h/6m`)** | **+39.0% vs P04 (`copy` `5,392` / `excl+drain` `5,537`)** |
| **64 B Historical Replay** (`seg=32 MiB`) | — | — | `poll` 71.83M/s | **`poll` 86.34M/s (peak `95.61M/s`) / `drain` 140.13M/s (8.55 GiB/s)** | **`poll` +20–33%, `drain` > 140M/s** |
| **256 B Historical Replay** (`seg=32 MiB`) | 11.36M/s (2.71 GiB/s) | 44.76M/s (10.67 GiB/s) | `poll` 52.85M / `drain` 75.10M / 4.22 ms | **`poll` 55.92M/s (13.65 GiB/s) / `drain` 73.78M/s (18.01 GiB/s) · catchup `2.19 ms`** | **catchup `-48.1%` (healthy rdr p50 `208 ns`)** |
| **Idle-Burst `wait_burst`** (10 ms) | — | 13.57 / 105.2 µs (1 ms) | `Hybrid` `94.98 / 197.6 µs` | **`Hybrid` `6.72 µs` / `23.36 µs` · deep idle `0.0000u/0.0000s, ctx=1`** | **14.1× faster · p99 `-88.2%` · 0 deep-idle CPU** |

</details>

---

## 🗺️ Progress &amp; Milestone Roadmap

All **Phase 1 milestones (`M0–M7`)**, **`P03` Micro-Arch Optimization**, **`P04` Ultra-Perf Refactor**, and **`P05` Two-Phase Commit &amp; Batch SHM IPC-FC (`11 / 12` milestones)** are complete and verified across all 6 matrices. **Phase 2 (`M8`)** covers paired target streaming workload and reference baseline queue stress benchmarks.

<p align="center">
  <a href="docs/plan.md">
    <img width="100%" src="docs/assets/roadmap-en.svg" alt="ChroniclePulse Roadmap and Progress">
  </a>
</p>

<details>
<summary><b>Detailed Milestone &amp; Acceptance Status Table (M0–M8 &amp; P03–P05)</b></summary>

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
| **P04** · Ultra-Perf Refactor | 256-bit `AVX2+VPCLMULQDQ`, 2-Level H-FC (`Batch-FC` + `SHM IPC-FC`), `ExclusiveAppender`, `MADV_POPULATE_WRITE` 4-lane preheater, `Tailer::drain()` | `P04`, `V01–V04` (`816k`) | **Complete** | `459ce53..cace005` |
| **P05** · Deep Perf &amp; Batch IPC-FC | Two-Phase Deferred-Commit, Zero-CAS 3-Region `Batch SHM IPC-FC` + 4-Case `EOWNERDEAD`, `MEMBARRIER`, codegen surgery &amp; `K=4` `drain()`, Dual-Port L1 CRC, `4E+2P` preheater, Adaptive Keep-Warm Futex | `P05`, `V01–V04` (`70/70` · `1.91M`) | **Complete** | `feature/p05-ultra-perf` |
| **M8** · Baseline Study | Paired target streaming workload stress benchmark vs Reference Baseline Queue (Phase 2) | `B01–B02` | **Pending** | — |

</details>

---

## 🧩 Examples &amp; Documentation Index

| Resource | Path | Description |
| --- | --- | --- |
| **P05 Deep Perf &amp; Verification Report** | [docs/p05-report.md](docs/p05-report.md) | 8 algorithmic breakthroughs, negative-result proofs, 5-gen benchmarks, harness audit &amp; 1.91M-assertion 6-matrix proof |
| **P04 Ultra-Perf &amp; Verification Report** | [docs/p04-report.md](docs/p04-report.md) | 7 disassembly bottlenecks, 5 theoretical/HW falsifications, 3-track refactor &amp; 4-gen benchmarks |
| **P03 Optimization &amp; Verification Report** | [docs/p03-report.md](docs/p03-report.md) | 7 micro-arch/lock-free optimizations, counter-example rollback &amp; `V01–V04` framework architecture |
| **v1 Specification** | [docs/spec-v1.md](docs/spec-v1.md) | Frozen on-disk binary structures, commit protocol, dual `flock` lifecycle, 2P2C traces |
| **API Reference** | [docs/api.md](docs/api.md) | Public headers, `ErrorCode` semantics, ownership, thread safety, CMake trimming options |
| **P01/P02 Benchmark Report** | [docs/benchmark.md](docs/benchmark.md) | Complete P01 vs P02 single-variable &amp; combined data, trade-offs, reproducer CLI |
| **Phase 1 Acceptance Report** | [docs/phase1-report.md](docs/phase1-report.md) | Official 3 verdicts, full F/C/X/P/B matrix, durability boundaries &amp; Phase 2 inputs |
| **Architecture ADRs** | [docs/decisions.md](docs/decisions.md) | ADR-001 through ADR-011 design &amp; low-latency trade-off records |
| **Deep Verification Suite &amp; Runner** | [tests/verification/](tests/verification/) · [tools/run_full_verification.sh](tools/run_full_verification.sh) | `V01–V04` (25 tests · `1,909,313` asserts) differential CRC, PBT, linearizability, `Batch IPC-FC` `SIGKILL` &amp; 6-matrix runner |
| **Examples &amp; CLI Utilities** | [examples/](examples/) · [tools/](tools/) | Single-thread, MPMC, IPC, named replay, forwarder export, `cp_probe` &amp; `cp_inspect` |

---

<div align="center">
  <sub>Built with C++20/23 on Linux · Zero Third-Party Runtime Dependencies · 100% <code>spec-v1</code> Compatible · <a href="README.zh-CN.md">切换至简体中文</a></sub>
</div>
