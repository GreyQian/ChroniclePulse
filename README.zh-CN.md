<div align="center">
  <p>
    <a href="docs/p04-report.md">
      <img width="100%" src="docs/assets/banner-zh.svg" alt="ChroniclePulse 横幅">
    </a>
  </p>

  <p>
    <a href="README.md">English</a> | <strong>简体中文</strong>
  </p>

  <p>
    <img src="https://img.shields.io/badge/平台-Linux%20x86__64-334155?style=flat-square&logo=linux&logoColor=white" alt="平台 Linux x86_64">
    <img src="https://img.shields.io/badge/C%2B%2B-20%20%2F%2023-1C548E?style=flat-square&logo=cplusplus&logoColor=white" alt="C++20 / C++23">
    <img src="https://img.shields.io/badge/外部依赖-零第三方依赖-2B6B20?style=flat-square" alt="零第三方依赖">
    <img src="https://img.shields.io/badge/主分支-M0--M7%20%2B%20P03%20%2B%20P04%20已完成-2B6B20?style=flat-square" alt="M0–M7 + P03 + P04 已完成">
    <img src="https://img.shields.io/badge/CTest%20六矩阵-84%2F84%20%C2%B7%20816k%20断言-1C548E?style=flat-square" alt="6 矩阵 CTest 84/84 · 816k 断言">
    <img src="https://img.shields.io/badge/Valgrind-0%20字节泄漏-543682?style=flat-square" alt="Valgrind 0 字节泄漏">
  </p>

  <p>
    <a href="docs/p04-report.md"><strong>P04 超高性能与微架构报告</strong></a> &nbsp;·&nbsp;
    <a href="docs/p03-report.md">P03 优化报告</a> &nbsp;·&nbsp;
    <a href="docs/spec-v1.md">v1 规格说明书</a> &nbsp;·&nbsp;
    <a href="docs/api.md">API 参考手册</a> &nbsp;·&nbsp;
    <a href="docs/benchmark.md">P01/P02 性能基线</a> &nbsp;·&nbsp;
    <a href="docs/phase1-report.md">第一阶段验收报告</a> &nbsp;·&nbsp;
    <a href="docs/decisions.md">架构决策 ADR</a>
  </p>
</div>

<br>

**ChroniclePulse** 是一个零第三方依赖的 Linux C++20/23 持久化追加日志消息队列，借鉴 [OpenHFT Chronicle Queue](https://github.com/OpenHFT/Chronicle-Queue) 的内存映射追加日志架构。面向低延迟交易、行情广播与高可靠同机 IPC 场景，提供**多写者严格全序提交**、**零原子借用/批量无锁广播**、**命名订阅断点续读**以及**数十纳秒级发布（`62–70 ns`）与亚微秒级尾延迟**。

目前全部核心研发与形式化验证成果——**第一阶段核心队列（`M0–M7`）**、**`P03` 微架构算法迭代**、**`P04` 极限性能重构**与 **`V01–V04` 六矩阵形式化/混沌验证体系**——均已完整集成至 **`main`** 分支，在 **100% 兼容冻结的 `spec-v1` 磁盘二进制协议** 与 **`F05` 编译期零外围裁剪规范** 的前提下，全量通过 **6 大构建/检测矩阵（`84/84` CTest · `816,543` 条永久断言 · Valgrind `0` 字节泄漏 · 0 警告）**。

<p align="center">
  <a href="docs/p04-report.md">
    <img width="100%" src="docs/assets/benchmarks-zh.svg" alt="ChroniclePulse P01 → P02 → P03 → P04 四代性能演进实测对比">
  </a>
</p>

---

## 🧠 P04 极限微架构与零争用持久化流水线

以下架构图从端到端刻画了单条消息在 P04 中的完整生命轨迹：锁外 **Port-5 256 位 `AVX2 + VPCLMULQDQ`** 与单遍融合写校验、**双层层次化扁平合并（`Batch-FC` + `SHM IPC-FC`）与零互斥 `ExclusiveAppender`**、**瘦身 `112 B` `Segment` + 单 RFO 突发提交 + `MADV_POPULATE_WRITE` 弹性 4 通道预热器**，到读端 **`Tailer::drain()` + `BiasedPin` 零原子借用 + 硬件校准 `WAITPKG C0.1/C0.2` + 有界指标**，以及 64 B 热路径延迟拆解与 `V01–V04` 形式化验证闭环：

<p align="center">
  <a href="docs/p04-report.md">
    <img width="100%" src="docs/assets/p04-algorithm-zh.svg" alt="ChroniclePulse P04 极限微架构与零争用持久化流水线">
  </a>
</p>

| 流水线阶段 | P04 核心算法与微架构机制 | 实测收益与形式化闭环 |
| --- | --- | --- |
| **① 锁外并行 SIMD 与融合校验** | **256 位 `AVX2 + VPCLMULQDQ`（Port 5，`8×YMM` + 2 条 SSE4.2 归约免 Barrett）** 解放 Port 1 给 4 指令内联 `RecordHeader` CRC；`<= 64 B` 头文件内联 `crc32c_inline()`；单遍融合 **`copy_and_crc32c_padded()`**（1 次读源同步完成拷贝、尾零填充与 CRC）；运行期 CPUID 自动回退 | 1 KiB/4 KiB CRC 达 **72–74 GB/s（L1）/ 55 GB/s（流式）**；冷源 1 KiB 融合再提速 **+14.6%**（`V01` `137.8k` 差分断言 0 误差） |
| **② 双层 H-FC 合并与独占写** | **L1 进程内 `Single + Batch-FC`** 与 `FsyncEveryRecord` 组提交；**L2 跨进程 `SHM IPC-FC`**（复用 `ControlBlock::rest` 10×320 B 槽 + **`F_OFD_SETLK`** 零 FD 租约 + 3 态精确 `EOWNERDEAD` 恢复）；TTAS 直接只读观测 glibc `__lock` 消灭解锁惊群；可选零互斥 **`ExclusiveAppender`**（`locks/writer.lock`） | `4P×4C b=8` 达 **82.85M deliv/s**（ctx **-98.4%**）；`4P×4C` IPC 跃升至 **22.24M deliv/s（2.17×）**，`pub p99.9` **-70.4%**；`ExclusiveAppender` `pub p50` **62 ns**（`V03`/`V04` 验证） |
| **③ 瘦身段对象、单 RFO 与 4 通道预热** | **`Segment` 瘦身（4,168 B → ~112 B）** 热字段打包入 1 条缓存行；原始 `TailCursor` + 2 的幂位与掩码彻底消灭写锁内 6–32 次 `shared_ptr LOCK XADD` 与 45 周期 `DIVQ`；**32 B 单 RFO 提交突发 + 8 B 防幽灵哨兵**；Linux 5.14+ **`MADV_POPULATE_WRITE`** 批量建页 + **弹性 1→2→4 通道 E-core 预热器**（修复 `wake_epoch_`） | `1P×1C` 跃升至 **10.07M/s**（`excl` **10.72M/s**）；后台预热带宽翻倍至 **5.25 GiB/s**；4 KiB 全量 CRC 满速流突破 **4,532 MiB/s（4.43 GiB/s，3.00×）** |
| **④ 零拷贝批量读、`WAITPKG` 与有界指标** | 新增零拷贝批量读 **`Tailer::drain()`**（指令级交错 CRC + `_MM_HINT_T0` 预取 + RAII `DrainGuard` 异常安全）与内联 `poll()`；**`BiasedPin` 零 `LOCK XADD`** 偏向引用计数；按本机 `100k` TSC 校准的 **`4× C0.1 + 8× C0.2` `WAITPKG`** + `futex_timeout_us=0`；**高水位有界 `MetricsCounters`**（1P1C 仅扫 3 行）与 O(1) **`Queue::segment_rolls()`** | `1P×4C b=8` 广播突破 **115.86M deliv/s（峰值 116.92M/s）**；256 B 含全量 CRC 历史回放达 **75.10M/s（17.90 GiB/s）**；`1P×4C 500k/s Hybrid` E2E p50 降至 **184 ns** |

---

## 📄 快速开始与使用示例

完整公开类型、所有权规则、错误码语义与编译裁剪选项请查阅 [API 参考手册](docs/api.md)，完整 P04 理论证伪、微架构设计与四代实测数据请查阅 [P04 超高性能与微架构报告](docs/p04-report.md)。

<details open>
<summary><b>构建与运行六矩阵全量验证（CMake + Ninja · C++20 / C++23）</b></summary>

```bash
# 1. 标准高性能 Release 构建（-O3 -march=native，含核心库、14 套测试、基准工具、6 个示例与 CLI）
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCHRONICLEPULSE_CXX_STANDARD=20 \
  -DCHRONICLEPULSE_ENABLE_FAULT_INJECTION=OFF \
  -DCHRONICLEPULSE_NATIVE_ARCH=ON
cmake --build build -j"$(nproc)"

# 2. 运行全部 14 套 CTest 自动化测试（F01–M7 功能回归 + V01–V04 形式化线性化与 SIGKILL 混沌验证）
ctest --test-dir build --output-on-failure -j4

# 3. 一键执行全自动 6 大验证矩阵（816,543 永久断言：C++20 / C++23 / ASan+UBSan / TSan / F05 裁剪 / Valgrind 0 泄漏）
./tools/run_full_verification.sh

# 4. 最小零外围核心库构建（F05 裁剪验证：关闭全部可选模块与外围工具）
cmake -S . -B build-core-only -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCHRONICLEPULSE_ENABLE_PREHEATER=OFF -DCHRONICLEPULSE_ENABLE_METRICS=OFF \
  -DCHRONICLEPULSE_ENABLE_BATCH=OFF     -DCHRONICLEPULSE_ENABLE_FAULT_INJECTION=OFF \
  -DCHRONICLEPULSE_BUILD_TESTS=OFF      -DCHRONICLEPULSE_BUILD_BENCHMARKS=OFF \
  -DCHRONICLEPULSE_BUILD_EXAMPLES=OFF   -DCHRONICLEPULSE_BUILD_TOOLS=OFF
cmake --build build-core-only -j"$(nproc)"
```

</details>

<details open>
<summary><b>C++20/23 核心接口 — 发布、零原子借用读与命名断点续读</b></summary>

```cpp
#include "chroniclepulse/chroniclepulse.hpp"
#include <chrono>
#include <iostream>

using namespace chroniclepulse;

int main() {
    QueueConfig cfg;
    cfg.segment_size      = 64ULL * 1024 * 1024;  // 64 MiB 对齐段文件
    cfg.preheater.enabled = true;                 // MADV_POPULATE_WRITE 弹性 4 通道 E-core 预热器

    auto q = Queue::open("/tmp/cp_demo", cfg).value();

    // 1. 写入端：锁外 256-bit AVX2+VPCLMULQDQ，双层 H-FC 合并 + 单 RFO 唯一提交点
    auto appender = q.create_appender().value();
    auto seq = appender.append("TICK|600030.SH|28.65|500").value();

    // 2. 命名订阅端：同机跨进程独占锁 + 硬件校准 Hybrid (WAITPKG C0.1/C0.2) + 显式原子检查点
    auto sub_opts = SubscribeOptions::Named("strategy_alpha", StartPosition::Earliest());
    sub_opts.wait_strategy.type = WaitStrategyType::Hybrid;
    auto tailer = q.subscribe(sub_opts).value();

    if (auto view = tailer.poll_wait(std::chrono::milliseconds(10)); view.ok()) {
        std::cout << "seq=" << view.value().sequence()
                  << " data=" << view.value().payload_as_string() << "\n";
        view.value().advance();       // 推进内存游标（同线程 BiasedPin 零原子指令）
        (void)tailer.checkpoint();    // 显式 temp + fsync + rename 原子持久化进度
    }
}
```

</details>

<details>
<summary><b>P04 进阶高吞吐接口 — ExclusiveAppender、Tailer::drain()、O(1) segment_rolls()、原位写与批发布</b></summary>

```cpp
// 1. 零互斥独占写者（ExclusiveAppender）：通过 locks/writer.lock 实现跨进程强互斥（冲突返回 SubscriptionBusy），
//    热路径 0 次 pthread_mutex_lock/unlock：pub p50 62 ns，1P×4C 达 60.05M deliv/s，4 KiB 满速 4.43 GiB/s。
auto excl = q.create_exclusive_appender().value();
auto seq0 = excl.append("TICK|600030.SH|28.65|500").value();

// 2. 零拷贝批量读（Tailer::drain）：单次调用复用句柄与段固定，支持 void 或 bool 早停回调；
//    256 B 全量 CRC 历史回放 75.10M/s (17.90 GiB/s)，1P×4C b=8 广播突破 115.86M deliv/s。
auto drained = tailer.drain([&](const BorrowedRecord& rec) {
    handle_tick(rec.sequence, rec.payload_as_string());
    return true;  // 返回 false 可在推进当前游标后立即早停
}, /*max_records=*/64).value();

// 3. O(1) 无锁切段计数器（< 1 ns 单次 relaxed 读取，零跨核 snoop）
uint64_t rolls = q.segment_rolls();

// 4. 原位零拷贝写（推荐 >= 1 KiB 大载荷；异常或离开作用域时 RAII 自动撤销并释放写锁）
if (auto rsv = excl.reserve(4096); rsv.ok()) {
    encode_market_snapshot(rsv.value().buffer());
    auto committed_seq = rsv.value().commit(actual_bytes).value();
}

// 5. 批量发布（支持进程内 Level-1 Batch-FC 合并；4P×4C b=8 达 82.85M deliv/s）
BatchResult br = appender.append_batch(payload_spans);
if (!br.status.ok()) {
    // [br.first_sequence .. br.first_sequence + br.committed_count) 已安全提交；
    // 调用方可从 br.failed_index 继续处理剩余消息。
}
```

</details>

<details>
<summary><b>命令行工具 — 平台探测、只读校验、六矩阵验证与 P04 基准复现</b></summary>

```bash
# 探测 Linux 本地文件系统、mmap、fallocate、flock、Robust Mutex 与硬件 CRC32C 能力
./build/cp_probe /tmp/cp_demo

# 只读模式检查队列元数据、命名检查点，并逐条校验全部记录 CRC32C 与序号连续性
./build/cp_inspect /tmp/cp_demo --verify-all

# 一键复现全套 6 大验证矩阵（816,543 永久断言，0 警告 / 0 竞态 / 0 泄漏）
./tools/run_full_verification.sh

# 复现 P04 独占写 + 零拷贝批量读（1P×4C 60.05M deliv/s）与 1P×4C b=8 破 1.15 亿投递/秒
./build/cp_bench --mode threads --producers 1 --consumers 4 --payload 64 \
  --measure 1000000 --warmup 50000 --repeats 3 --seg-mb 64 \
  --write-mode exclusive --read-mode drain --preheat on --wait spin

./build/cp_bench --mode threads --producers 1 --consumers 4 --payload 64 \
  --measure 1000000 --warmup 50000 --repeats 3 --seg-mb 64 \
  --write-mode batch --batch-size 8 --read-mode drain --preheat on --wait spin

# 复现 4P×4C 跨进程 SHM IPC-FC（22.24M deliv/s）、4 KiB 4.43 GiB/s 满速流与 17.90 GiB/s 历史回放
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

## ✨ 核心架构与深度验证体系

ChroniclePulse 将**写端双层层次化合并 / 独占写提交**（L1 进程内 `Single + Batch-FC` + L2 `control.shm` `IPC-FC` + TTAS Robust Mutex / 零互斥 `ExclusiveAppender`）与**读端完全无锁零原子消费**（`mmap` acquire 读 + `Tailer::drain()` + `BiasedPin`）彻底解耦。慢读者暂停或 `17.90 GiB/s` 历史回放绝不阻塞生产者与健康读者。

<p align="center">
  <img width="100%" src="docs/assets/architecture-zh.svg" alt="ChroniclePulse 核心架构图">
</p>

| 核心能力与验证套件 | 工程设计与可靠性保障 | 验收与形式化覆盖 |
| --- | --- | --- |
| **双层 H-FC 全序与独占写** | L1 进程内 `Single + Batch-FC` + `FsyncEveryRecord` 组提交；L2 `SHM IPC-FC`（`F_OFD_SETLK` 租约 + 3 态 `EOWNERDEAD`）；可选 `ExclusiveAppender` 零互斥写；`O(N log N)` 扫描线严格实时线性化检验 | `C01–C03`、`V03`（`154.4k` 断言，0 违规）、TSan |
| **确定性崩溃接管与混沌风暴** | 双 `flock`（`init.lock` + `alive.lock`）区分活接管与冷重建；8 B 防幽灵哨兵（`X01-b`）；跨进程 `SHM IPC-FC` 与 `ExclusiveAppender` 连续 8 波随机微秒级 `SIGKILL` 风暴零丢消息、零重复、零死锁 | `X01-a/b/c/d`、`V04`（`442.3k` 断言） |
| **零拷贝批量读与零原子生命周期** | `Tailer::drain()` 单次固定段指针 + RAII `DrainGuard` 异常/重入保护；`BiasedPin` 消除同线程 `ReadView` 全部 4 次 `LOCK XADD`，安全跨线程移交与 `Queue::close()` 后存活 | `F02`、`F05`、`V03` 零 VMA/FD 泄漏 |
| **256 位 `VPCLMULQDQ` 与磁盘审计** | Port-5 `AVX2 + VPCLMULQDQ` 8×YMM + 单遍 `copy_and_crc32c_padded` + Port-1 4-op 内联头 CRC；独立 POSIX `pread` + 纯软件 CRC 审计器逐字节校验落盘尾零与封口链 | `V01`（`137.8k` 断言：`0..6000B×16` 对齐 + Fuzz） |
| **13,200 步有状态模型 PBT** | 6 组随机种子 × 2,200 步全 API 状态转移（含批中超长、索引删除自动重建、`FsyncEveryRecord`、冷启动重开）逐字节比对 `ReferenceModel` | `V02`（`82.0k` 断言 Stateful PBT） |
| **4 通道 `MADV_POPULATE_WRITE` 与 `WAITPKG`** | 弹性 1→2→4 通道 E-core 预热器（`5.25 GiB/s`）；校准 `4× C0.1(100k) + 8× C0.2(100k)` `WAITPKG` + `futex_timeout_us=0`；有界 `MetricsCounters` + O(1) `segment_rolls()` | `M7_1`、`M7_4`、`P03–P04` |
| **命名断点续读与模块化裁剪** | 同机排他 `<name>.lock` + 128 B `temp + fsync + rename + dir fsync` 检查点；CMake 独立裁剪 `PREHEATER`/`METRICS`/`BATCH`/`FAULT_INJECTION` | `F04`、`X02`、`F05`（6 矩阵 `84/84` · `816k` 断言） |

---

## ⚡ 四代实测性能演进（P01 基线 → P02 优化 → P03 微架构 → P04 极限重构）

实测环境：**Ubuntu 22.04.5 LTS · Linux `6.8.0-90-generic` · Intel Core i5-12600KF（6P+4E 16 核）· NVMe `ext4` · `g++-12 -O3 -march=native -DNDEBUG` · `CRC32C 开启`**。全部为 3 轮独立重复中位数（**100% 完成率、0 错误、0 序号乱序**）。完整消融剖析、理论证伪与单变量数据见 [docs/p04-report.md](docs/p04-report.md)。

<details open>
<summary><b>吞吐容量与跨进程 IPC 四代演进矩阵（64 B 载荷，64 MiB 段）</b></summary>

| 拓扑与模式 | P01 基线 | P02 基线 | P03 微架构 | **P04 极限重构（`main` 实测）** | **相对 P03（相对 P01）** |
| --- | --- | --- | --- | --- | --- |
| **1P×1C 线程满速**（`b=1`） | 2.46M/s · 310 ns | 3.48M/s · 202 ns | 3.84M/s · 117 ns | **10.07M/s**（`excl` **10.72M/s**）· pub p50 **70 / 62 ns** | **2.62×（4.09× vs P01）** · `excl` **2.79×** |
| **1P×4C 线程广播**（`b=1`） | 5.78M deliv/s | 10.14M deliv/s | 14.20M deliv/s | **52.36M deliv/s**（`excl` **60.05M**）· pub p50 **46 / 36 ns** | **3.69×（9.06× vs P01）** · `excl` **4.23×** |
| **4P×1C 多写争用**（`b=1`） | 1.75M/s · 27.65 µs | 2.53M/s · 7.76 µs | 4.42M/s · 3.62 µs | **8.18M/s · p99.9 1.18 µs · ctx 58** | **1.85×（4.67× vs P01）** · p99.9 **-67%** |
| **4P×4C MPMC 广播**（`b=1`） | 5.31M deliv/s · 32.19 µs | 9.02M deliv/s · 8.41 µs | 15.75M deliv/s · 3.64 µs | **34.12M deliv/s · p99.9 1.08 µs · ctx 85** | **2.17×（6.43× vs P01）** · p99.9 **-70%** |
| **1P×1C 批量发布**（`b=8`） | 2.46M/s (`b=1`) | 10.14M/s | 11.05M/s | **23.02M/s**（`excl+drain` **26.50M/s**，峰值 27.32M） | **2.08×–2.40×（10.77× vs P01）** |
| **1P×4C 批量广播**（`b=8`，`drain`） | 5.78M deliv/s (`b=1`) | 43.64M deliv/s | 45.61M deliv/s | **115.86M deliv/s**（峰值 **116.92M/s**） | **2.54×（20.0× vs P01，破 1.16 亿/秒）** |
| **4P×4C 批量广播**（`b=8`，`Batch-FC`） | 5.31M deliv/s (`b=1`) | 36.60M deliv/s · 229.9 µs | 48.86M deliv/s · 90.1 µs | **82.85M deliv/s · p99.9 28.86 µs · ctx 151** | **1.70×（15.6× vs P01）** · ctx **-98.4%** |
| **1P×1C 独立进程 IPC**（`b=1`） | 3.35M/s | 3.80M/s | 6.13M/s · E2E 160 ns | **8.43M/s**（峰值 8.84M）· E2E p50 **120 ns** | **+37.6%（2.52× vs P01）** · E2E p50 **-25%** |
| **1P×4C 独立进程 IPC**（`b=1`） | 11.64M deliv/s | 13.16M deliv/s | 21.41M deliv/s | **28.56M deliv/s** · E2E p50 **190 ns** | **+33.5%（2.45× vs P01）** |
| **4P×4C 独立进程 IPC**（`SHM IPC-FC`） | 6.53M deliv/s · 35.84 µs | 7.45M deliv/s · 17.21 µs | 10.22M deliv/s · 11.68 µs | **22.24M deliv/s · pub p99.9 3.46 µs** | **2.17×（3.41× vs P01）** · p99.9 **-70.4%** |

</details>

<details open>
<summary><b>开环 500k/s 稳态尾延迟、大载荷带宽、历史回放与 WAITPKG 等待策略</b></summary>

| 场景 | P01 基线 | P02 基线 | P03 微架构 | **P04 极限重构（`main` 实测）** | **核心改进** |
| --- | --- | --- | --- | --- | --- |
| **1P×1C 开环 500k/s**（`spin`） | pub p99.9 `2.55 µs` | pub p99.9 `0.72 µs` | pub p99.9 `0.26 µs` | **pub p99.9 `0.18 µs`**（p50 `78 ns` · E2E `164 ns`） | **pub p99.9 -30.8%（vs P01 14.2×）** |
| **1P×4C 开环 500k/s**（`Hybrid` / `spin`） | pub p99.9 `2.68 µs` | pub p99.9 `0.56 µs` | pub p99.9 `0.28 µs` · E2E `265 ns` | **`Hybrid` pub p99.9 `0.25 µs` · E2E p50 `184 ns`**（`spin` 全读者 p99.9 **`1.93 µs`**） | **pub p50 `87 ns` (-36.5%) · E2E p99 `0.33 µs`** |
| **4P×4C 开环 500k/s**（`spin`） | pub p99.9 `31.87 µs` | pub p99.9 `1.49 µs` | pub p99.9 `0.78 µs` · E2E p99 `0.60 µs` | **pub p99.9 `0.69 µs`**（p50 `141 ns`）· **E2E p99 `0.41 µs`** | **46.2× vs P01 · 99% 广播 `<= 410 ns`** |
| **256 B 满速流**（1P×1C，`copy`） | 467 MiB/s (`1.91M/s`) | 807 MiB/s (`3.31M/s`) | 847 MiB/s (`3.47M/s`) | **1,671 MiB/s**（`6.84M/s` · pub p50 `77 ns`） | **1.97× vs P03（3.58× vs P01）** |
| **1 KiB 满速流**（1P×1C，`copy`） | 1,096 MiB/s (`1.12M/s`) | 1,602 MiB/s (`1.64M/s`) | 2,424 MiB/s (`2.48M/s`) | **3,800 MiB/s**（`3.89M/s`，峰值 `3,895 MiB/s`） | **1.57× vs P03（3.47× vs P01）** |
| **4 KiB 满速流**（1P×1C） | 1,513 MiB/s (`387k/s`) | 2,239 MiB/s (`573k/s`) | 3,047 MiB/s (`780k/s`) | **4,133 MiB/s** (`inplace`) / **4,532 MiB/s (4.43 GiB/s)** (`excl+drain`) | **突破 4.4 GiB/s 含全量 CRC（3.00× vs P01）** |
| **256 B 历史回放**（`seg=32 MiB`） | 11.36M/s (`2,774 MiB/s`) | 18.66M/s (`4,556 MiB/s`) | 44.76M/s (`10.67 GiB/s`) | **`poll` 52.85M/s (12.60 GiB/s)** / **`drain` 75.10M/s (17.90 GiB/s)** | **`drain` +67.8% vs P03（6.61× vs P01）** |
| **长空闲突发 `wait_burst`**（10 ms） | — | p50 `17.15 µs` · p99 `1,323 µs` | p50 `13.57 µs` · p99 `105.2 µs` (1ms 轮询) | **`Hybrid` `94.98 / 197.6 µs` · 精确 `ctx=202`**（亚毫秒突发 `0.21–0.31 µs`） | **零 2 ms 伪唤醒（可配 `futex_timeout_us=1000`）** |

</details>

---

## 🗺️ 开发进度与里程碑路线图

**第一阶段全部 8 个里程碑（`M0–M7`）**、**`P03` 微架构算法迭代**与 **`P04` 极限重构及 `V01–V04` 六矩阵形式化验证**均已完整交付并合入 **`main`** 分支；**第二阶段（`M8`）**留待生产行情画像与 Auto Signal 对照环境齐备后启动。

<p align="center">
  <a href="docs/plan.md">
    <img width="100%" src="docs/assets/roadmap-zh.svg" alt="ChroniclePulse 开发进度与路线图">
  </a>
</p>

<details>
<summary><b>里程碑完成明细与对应提交（M0–M8 &amp; P03–P04）</b></summary>

| 里程碑 | 交付内容 | 验收编号 | 状态 | 关键提交 |
| --- | --- | --- | --- | --- |
| **M0** · 规格冻结 | v1 二进制结构、状态机、防幽灵记录协议与两写两读手算样例 | 设计走查 | **已完成** | `2e22ec8` |
| **M1** · 平台与工程 | CMake/CTest 矩阵、C++20/23、`cp_probe`、跨进程异地址原子与 `EOWNERDEAD` 探针 | `F01` | **已完成** | `1ea94f9` |
| **M2** · 最小单段日志 | 单段追加/读取、唯一提交点、全长度边界与 5 个发布暂停窗口 | `F02`、`X01` 发布窗口 | **已完成** | `e379c35` |
| **M3** · 切段与索引 | 自动切段、可重建稀疏索引、坏索引自动回退、`ENOSPC`/`RLIMIT_FSIZE` 恢复 | `F03`、`X03` | **已完成** | `0344d56` |
| **M4** · MPMC 与 IPC | 线程矩阵、独立多进程 IPC、慢读者隔离、真实 `SIGKILL` 活接管与冷启动 | `C01–C03`、`X01-a/b/c/d` | **已完成** | `469b481` |
| **M5** · 命名续读 | 同机排他 `flock`、原子 `fsync+rename` 检查点与 6 个读者崩溃窗口 | `F04`、`X02` | **已完成** | `9a52889` |
| **M6** · 基线与泄漏 | 多种子随机压测、FD/VMA/Valgrind 零泄漏核验、P01 未优化基线 | `P01`、`F05` 基线 | **已完成** | `6d9ca3f` |
| **M7** · 低延迟优化 | 后台预热、去伪共享/`SegmentPin`、短自旋、批写、等待策略、示例与验收报告 | `P02`、`F05`、阶段一报告 | **已完成** | `c97a005` |
| **P03** · 微架构与形式化验证 | 3-Way `PCLMULQDQ` CRC、Flat Combining、TTAS、单 RFO、`BiasedPin`、`WAITPKG`、双预热与 `V01–V04` 框架 | `P03`、`V01–V04` | **已完成** | `4e65a38..bf1675e` |
| **P04** · 极限重构与全量合入 | 256 位 `AVX2+VPCLMULQDQ`、双层 H-FC（`Batch-FC`+`SHM IPC-FC`）、`ExclusiveAppender`、`MADV_POPULATE_WRITE` 4 通道预热、`Tailer::drain()` 与全量合入 `main` | `P04`、`V01–V04`（`84/84` · `816k`） | **已完成（`main`）** | `459ce53..ba6d868` |
| **M8** · 行情对照 | 生产等效行情负载下与 Auto Signal 配对压力对比（第二阶段） | `B01–B02` | **待启动** | — |

</details>

---

## 🧩 示例与技术文档导航

| 文档 / 目录 | 路径 | 说明 |
| --- | --- | --- |
| **P04 超高性能与微架构报告** | [docs/p04-report.md](docs/p04-report.md) | 7 大瓶颈反汇编剖析、5 项理论/硬件证伪、三线重构设计、四代实测对比与 6 矩阵验证 |
| **P03 算法优化与验证报告** | [docs/p03-report.md](docs/p03-report.md) | 7 项微架构/无锁算法迭代、反例回退记录与 `V01–V04` 验证框架架构 |
| **v1 规格说明书** | [docs/spec-v1.md](docs/spec-v1.md) | 冻结磁盘二进制布局、提交点协议、双 `flock` 控制区与两写两读手算样例 |
| **API 参考手册** | [docs/api.md](docs/api.md) | 公开头文件、错误码分类、所有权与线程安全、CMake 裁剪选项 |
| **P01/P02 性能基线报告** | [docs/benchmark.md](docs/benchmark.md) | P01 基线 vs P02 单变量/组合实测完整数据、反例取舍与复现命令 |
| **第一阶段验收报告** | [docs/phase1-report.md](docs/phase1-report.md) | 三项总结论、F/C/X/P/B 完整验收矩阵、耐久边界与阶段二前置输入 |
| **架构决策记录 (ADR)** | [docs/decisions.md](docs/decisions.md) | ADR-001 至 ADR-011 关键设计与低延迟优化权衡依据 |
| **深度验证套件与脚本** | [tests/verification/](tests/verification/) · [tools/run_full_verification.sh](tools/run_full_verification.sh) | `V01–V04` 差分 CRC、模型 PBT、线性化检验、`IPC-FC`/`Exclusive` `SIGKILL` 混沌与 6 矩阵脚本 |
| **可运行示例与 CLI 工具** | [examples/](examples/) · [tools/](tools/) | 单线程、多线程 MPMC、跨进程 IPC、命名回放、外围导出、`cp_probe` 与 `cp_inspect` |

---

<div align="center">
  <sub>Linux C++20/23 构建 · 零第三方运行期依赖 · 全量合入 <code>main</code> 分支 · <a href="README.md">Switch to English</a></sub>
</div>
