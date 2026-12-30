<div align="center">
  <p>
    <a href="docs/p05-report.md">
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
    <img src="https://img.shields.io/badge/里程碑-M0--M7%20%2B%20P03--P05%20已完成-2B6B20?style=flat-square" alt="M0–M7 + P03–P05 已完成">
    <img src="https://img.shields.io/badge/CTest%20六矩阵-70%2F70%20%C2%B7%201.91M%20断言-1C548E?style=flat-square" alt="6 矩阵 CTest 70/70 · 1.91M 断言">
    <img src="https://img.shields.io/badge/Valgrind%20%2F%20TSan-0%20泄漏%20%C2%B7%200%20竞态-543682?style=flat-square" alt="Valgrind 0 泄漏 · TSan 0 竞态">
  </p>

  <p>
    <a href="docs/p05-report.md"><strong>P05 深度极限突破报告</strong></a> &nbsp;·&nbsp;
    <a href="docs/p04-report.md">P04 极限重构报告</a> &nbsp;·&nbsp;
    <a href="docs/p03-report.md">P03 优化报告</a> &nbsp;·&nbsp;
    <a href="docs/spec-v1.md">v1 规格说明书</a> &nbsp;·&nbsp;
    <a href="docs/api.md">API 参考手册</a> &nbsp;·&nbsp;
    <a href="docs/benchmark.md">P01/P02 性能基线</a> &nbsp;·&nbsp;
    <a href="docs/phase1-report.md">第一阶段验收报告</a> &nbsp;·&nbsp;
    <a href="docs/decisions.md">架构决策 ADR</a>
  </p>
</div>

<br>

**ChroniclePulse** 是一个零第三方依赖的 Linux C++20/23 持久化追加日志消息队列，借鉴 [OpenHFT Chronicle Queue](https://github.com/OpenHFT/Chronicle-Queue) 的内存映射追加日志架构。面向低延迟交易、行情广播与高可靠同机 IPC 场景，提供**多写者严格全序提交**、**零原子借用/批量无锁广播**、**命名订阅断点续读**以及**65 ns 级发布（`11.76M/s` 1P1C · `72.13M deliv/s` 跨进程批量 IPC · `5.61 GiB/s` 4 KiB 全量校验）与微秒级突发唤醒（`6.72 µs`）**。

当前已完成**第一阶段核心队列（`M0–M7`）**、**`P03` 微架构算法迭代**、**`P04` 极限性能重构**、**`P05` 两阶段延迟提交与零 CAS 批量 IPC-FC 深度突破**以及 **`V01–V04` 六矩阵形式化/混沌验证体系**。全部优化在 **100% 兼容冻结的 `spec-v1` 磁盘二进制协议（`ControlBlock == 4096 B`）** 与 **`F05` 编译期零外围裁剪规范** 的前提下，全量通过 **6 大构建/检测矩阵（`70/70` CTest + F05 核心库 + Valgrind `0` 泄漏 + Non-Fault TSan `0` 数据竞争 · `1,909,313` 条永久断言 · 0 警告）**。

<p align="center">
  <a href="docs/p05-report.md">
    <img width="100%" src="docs/assets/benchmarks-zh.svg" alt="ChroniclePulse P01 → P04 → P05 五代性能演进实测对比">
  </a>
</p>

---

## 🧠 P05 两阶段提交、零 CAS 批量 IPC-FC 与微架构流水线

以下架构图从端到端刻画了单条及批量消息在 P05 中的完整生命轨迹：**两阶段延迟提交突发与跨进程非对称 `MEMBARRIER_CMD_GLOBAL_EXPEDITED`**、**锁所有权零 CAS H-FC + 3 区分裂缓存行批量 SHM IPC-FC（`5×704 B`）与 4 态半批 `EOWNERDEAD` 恢复**、**零溢出融合 SIMD / 双端口 L1 CRC32C 与 `Tailer::poll()`/`drain()` 汇编手术**，以及 **预测速度 `4E+2P` 预热器与自适应保活退避 Futex**，配合 `1,909,313` 条 `V01–V04` 形式化验证闭环：

<p align="center">
  <a href="docs/p05-report.md">
    <img width="100%" src="docs/assets/p05-algorithm-zh.svg" alt="ChroniclePulse P05 两阶段提交、零 CAS 批量 IPC-FC 与微架构极限流水线">
  </a>
</p>

| 流水线阶段 | P05 核心算法与微架构突破 | 实测收益与形式化闭环 |
| --- | --- | --- |
| **① 两阶段提交与非对称 `MEMBARRIER`** | **`append_batch` / L1-L2 两阶段延迟提交**（Phase 1 铺设载荷并清零 `Rec[1..N].state_word=0`，Phase 2 前向顺序发布 `Rec[0..N-1]`，严格守卫 `X01-a/b/c`）；`ExclusiveAppender` 启用跨进程 **`MEMBARRIER_CMD_GLOBAL_EXPEDITED`** 将 `LOCK XCHG` 降级为普通 `MOV`（TSan/旧内核自动回退）；热路径冷热剥离使 `append()` 从 `13.2 KiB → 2.1 KiB`（栈帧 `480 → 88 B`） | `1P×1C` 跃升至 **`11.76M/s`**（+16.8%，pub p50 **`65 ns`**，e2e p50 **`107 ns`**）；`ExclusiveAppender` 峰值 **`13.81M/s`**（单次 `16.28M/s` / `33 ns`）；`4P×1C` 达 **`9.56M/s`**（+16.9%） |
| **② 零 CAS H-FC 与 3 区批量 SHM IPC-FC** | **Lock-Owned Zero-CAS** 彻底消灭 `Claimed` CAS；`IpcFcSlot` 重构为 **3 区分裂缓存行（`5×704 B = 3,520 B`，`ControlBlock` 仍 `4096 B`）**：CL0 Peer→Combiner、CL1 Combiner→Peer（`result_gen`）、CL2..10 `576 B` 暂存（支持单条 `<=576 B` 与 `b<=8` 批量 `<=544 B`）；Wake-Before-Unlock + **4 态精确一次 `EOWNERDEAD` 半批后缀恢复**；修复 `UMWAIT` 锁提示滞后（`12.8 µs → ~400 ns`） | **`IPC 4P×4C b=8` 达 `18.03M / 72.13M deliv/s`**（峰值 `74.96M`，**2.05× vs P04**，**`ctx 77` 降 `-97.8%`**，**3.20× vs IPC `b=1`**）；`4P×4C b=8` 线程预热命中 **`97.66M deliv/s` · `pub p99.9 4.80 µs`（-83.4%）** |
| **③ 零溢出双端口 SIMD 与读端 `K=4` 手术** | 配对 load-store-fold 重构 `copy_and_crc32c_padded`（**`<= 12 YMM` 零栈溢出**）+ 单写者融合 `append()`；新增双端口 L1 **`crc32c_hot_l1()`**（4 KiB L1 `89.4 GB/s`）与 `[1024..2048 B]` 双端口；`Tailer::poll()` 栈帧 **`0x78 → 0x38`**（原位 `Result<ReadView>` + CL0 缓存段基址）；`Tailer::drain()` pre-`DrainGuard` 快返 + 16 项批跳板 + 积压门控 **`K=4` 交错 SIMD**（严格 `sw0→sw3` 短路） | **`4 KiB inplace` 达 `5,744 MiB/s`（`5.61 GiB/s`，+39.0%，峰值 `6.47 GiB/s`）**；`1 KiB` 达 **`4,662 MiB/s`**（+22.7%）；`64 B` 回放 `poll` **`86.34M/s`** / `drain` **`140.13M/s`**；`256 B` 回放 **`18.01 GiB/s`**、追平 **`2.19 ms`（-48.1%）** |
| **④ 预测 `4E+2P` 预热与自适应保活 Futex** | 修复 `2 ms` 轮询钳位，引入 EWMA 速度估算 + **`ETA < 55 ms`** 预测触发与 **`kMaxWorkers=6`（4 E-core + `>=3.8 GiB/s` 2 空闲 P-core 溢出）** + `min(lanes,4)` 首段协同建页 + **`2 ms / 200 µs` 自适应 CV 休眠**；**自适应保活退避 Futex**（`500 µs × 50 ms → 指数退避 → 无上限深睡`）精准钉住浅态 C1E 并彻底归零深睡 CPU | 开环 500k/s **`ctx` 骤降 `-83.5%`**（`1P×4C Hybrid` `e2e_act 168 ns` / `all_rdr p99.9 0.71 µs`）；**`wait_burst Hybrid` 首条唤醒 `6.72 µs`（快 14.1×）**、`p99 23.36 µs`（-88.2%），50 ms 后深睡 **`0.0000u/0.0000s, ctx=1`** |

---

## 📄 快速开始与使用示例

完整公开类型、所有权规则、错误码语义与编译裁剪选项请查阅 [API 参考手册](docs/api.md)，完整 P05 算法推导、反例证伪、代码生成实测与五代性能数据请查阅 [P05 深度极限突破报告](docs/p05-report.md)。

<details open>
<summary><b>构建与运行六矩阵全量验证（CMake + Ninja · C++20 / C++23）</b></summary>

```bash
# 1. 标准高性能 Release 构建（-O3 -march=native，含核心库、14 套测试、基准工具、示例与 CLI）
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCHRONICLEPULSE_CXX_STANDARD=20 \
  -DCHRONICLEPULSE_ENABLE_FAULT_INJECTION=OFF \
  -DCHRONICLEPULSE_NATIVE_ARCH=ON
cmake --build build -j"$(nproc)"

# 2. 运行全部 14 套 CTest 自动化测试（F01–M7 功能回归 + V01–V04 25 项 1.91M 条永久断言）
ctest --test-dir build --output-on-failure -j4

# 3. 一键执行全自动 6 大验证矩阵（70/70 CTest + F05 核心库 + Valgrind 0 泄漏 · 1,909,313 永久断言）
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
<summary><b>C++20/23 核心接口 — 融合发布、零原子借用读、自适应保活等待与命名断点续读</b></summary>

```cpp
#include "chroniclepulse/chroniclepulse.hpp"
#include <chrono>
#include <iostream>

using namespace chroniclepulse;

int main() {
    QueueConfig cfg;
    cfg.segment_size      = 64ULL * 1024 * 1024;  // 64 MiB 对齐段文件
    cfg.preheater.enabled = true;                 // 预测速度 4E+2P (kMaxWorkers=6) 自适应预热器

    auto q = Queue::open("/tmp/cp_demo", cfg).value();

    // 1. 写入端：单写者融合 copy+CRC32C，多写者自动启用 Zero-CAS L1/L2 H-FC + 两阶段延迟提交
    auto appender = q.create_appender().value();
    auto seq = appender.append("TICK|DEMO01|102.45|500").value();

    // 2. 命名订阅端：同机独占锁 + 自适应保活 Hybrid (WAITPKG + 500us×50ms Keep-Warm -> 深睡)
    auto sub_opts = SubscribeOptions::Named("strategy_alpha", StartPosition::Earliest());
    sub_opts.wait_strategy.type = WaitStrategyType::Hybrid;
    auto tailer = q.subscribe(sub_opts).value();

    if (auto view = tailer.poll_wait(std::chrono::milliseconds(10)); view.ok()) {
        std::cout << "seq=" << view.value().sequence()
                  << " data=" << view.value().payload_as_string() << "\n";
        view.value().advance();       // 推进内存游标（原位 Result + 同线程 BiasedPin 零原子指令）
        (void)tailer.checkpoint();    // 显式 temp + fsync + rename 原子持久化进度
    }
}
```

</details>

<details>
<summary><b>P05 高吞吐进阶接口 — 非对称 ExclusiveAppender、K=4 批跳板 drain()、双端口原位写与 Batch IPC-FC</b></summary>

```cpp
// 1. 独占写者（ExclusiveAppender）：跨进程强互斥 + MEMBARRIER_CMD_GLOBAL_EXPEDITED 非对称普通 MOV 提交
//    （0 LOCK/MFENCE，TSan/旧内核自动回退 XCHG）：单次峰值 16.28M/s (33 ns pub p50)，1 KiB 4,662 MiB/s。
auto excl = q.create_exclusive_appender().value();
auto seq0 = excl.append("TICK|DEMO01|102.45|500").value();

// 2. 零拷贝批量读（Tailer::drain）：pre-DrainGuard 空尾快返 + 16 项批跳板 + 积压门控 K=4 交错 SIMD；
//    64 B 回放 140.13M/s (8.55 GiB/s)，256 B 全量 CRC 回放 73.78M/s (18.01 GiB/s，追平 2.19 ms)。
auto drained = tailer.drain([&](const BorrowedRecord& rec) {
    handle_tick(rec.sequence, rec.payload_as_string());
    return true;  // 返回 false 可在推进当前游标后立即早停
}, /*max_records=*/64).value();

// 3. O(1) 无锁切段计数器（< 1 ns 单次 relaxed 读取，零跨核 snoop）
uint64_t rolls = q.segment_rolls();

// 4. 原位零拷贝写（4 KiB 触发双端口 crc32c_hot_l1() + 4E+2P 预热：5,744 MiB/s = 5.61 GiB/s，峰值 6.47 GiB/s）
if (auto rsv = excl.reserve(4096); rsv.ok()) {
    encode_market_snapshot(rsv.value().buffer());
    auto committed_seq = rsv.value().commit(actual_bytes).value();
}

// 5. 批量发布（两阶段延迟提交 + 跨进程 Batch SHM IPC-FC：IPC 4P×4C b=8 达 72.13M deliv/s，ctx=77）
BatchResult br = appender.append_batch(payload_spans);
if (!br.status.ok()) {
    // [br.first_sequence .. br.first_sequence + br.committed_count) 已安全提交；
    // 调用方可从 br.failed_index 继续处理剩余消息。
}
```

</details>

<details>
<summary><b>命令行工具 — 平台探测、只读校验、六矩阵验证与 P05 基准复现</b></summary>

```bash
# 探测 Linux 本地文件系统、mmap、fallocate、flock、Robust Mutex 与硬件 CRC32C 能力
./build/cp_probe /tmp/cp_demo

# 只读模式检查队列元数据、命名检查点，并逐条校验全部记录 CRC32C 与序号连续性
./build/cp_inspect /tmp/cp_demo --verify-all

# 一键复现全套 6 大验证矩阵（70/70 CTest + F05 核心库 + Valgrind 0 泄漏 · 1,909,313 永久断言）
./tools/run_full_verification.sh

# 复现 P05 跨进程 4P×4C b=8 Batch SHM IPC-FC（72.13M deliv/s，2.05×，ctx=77）与 1P×1C（11.76M/s）
./build/cp_bench --mode ipc --producers 4 --consumers 4 --payload 64 \
  --measure 500000 --warmup 20000 --repeats 3 --seg-mb 64 \
  --write-mode batch --batch-size 8 --read-mode borrowed --preheat on --wait spin

./build/cp_bench --mode threads --producers 1 --consumers 1 --payload 64 \
  --measure 1000000 --warmup 50000 --repeats 3 --seg-mb 64 \
  --write-mode copy --read-mode borrowed --preheat on --wait spin

# 复现 4 KiB inplace 5.61 GiB/s 满速流、64 B/256 B 历史回放（140.13M/s / 18.01 GiB/s）与 6.72 us 突发唤醒
./build/cp_bench --mode threads --producers 1 --consumers 1 --payload 4096 \
  --measure 500000 --warmup 20000 --repeats 3 --seg-mb 64 \
  --write-mode inplace --read-mode borrowed --preheat on --wait spin

./build/cp_bench --mode replay --payload 64 --seg-mb 32 --preheat on
./build/cp_bench --mode replay --payload 256 --seg-mb 32 --preheat on
./build/cp_bench --mode wait_burst
```

</details>

---

## ✨ 核心架构与深度验证体系

ChroniclePulse 将**写端两阶段延迟提交、Zero-CAS 双层层次化合并 / 非对称独占写**（L1 进程内 Zero-CAS + L2 `control.shm` 3 区分裂缓存行 `5×704 B` 批量 `IPC-FC` + `MEMBARRIER` `ExclusiveAppender`）与**读端完全无锁零原子消费**（`mmap` acquire 读 + 16 项批跳板 `K=4` SIMD `Tailer::drain()` + `BiasedPin`）彻底解耦。慢读者暂停或 `18.01 GiB/s` 历史回放绝不阻塞生产者与健康读者。

<p align="center">
  <img width="100%" src="docs/assets/architecture-zh.svg" alt="ChroniclePulse 核心架构图">
</p>

| 核心能力与验证套件 | 工程设计与可靠性保障 | 验收与形式化覆盖 |
| --- | --- | --- |
| **两阶段提交、Zero-CAS H-FC 与非对称独占写** | L1/L2 两阶段延迟提交；L2 3 区分裂缓存行 `5×704 B` `Batch SHM IPC-FC`（`F_OFD_SETLK` + 4 态半批 `EOWNERDEAD`）；`ExclusiveAppender` `MEMBARRIER_CMD_GLOBAL_EXPEDITED` 普通 `MOV` 提交；`O(N log N)` 严格实时线性化检验 | `C01–C03`、`V03`（`155.2k` 断言，10 项）、TSan 0 竞态 |
| **确定性崩溃接管与多进程批混沌风暴** | 双 `flock`（`init.lock` + `alive.lock`）区分活接管与冷重建；8 B 防幽灵哨兵（`X01-b`）；8 波跨进程 `Batch SHM IPC-FC` `SIGKILL` 风暴 + 确定性 Case-4 半批 `EOWNERDEAD` 恢复测试，0 丢消息、0 重复、0 死锁 | `X01-a/b/c/d`、`V04`（`749.5k` 断言，6 项） |
| **零拷贝 `K=4` `drain()` 与零原子生命周期** | `Tailer::drain()` pre-`DrainGuard` 空尾快返 + 16 项批跳板 + 积压门控 `K=4` 交错 SIMD（`sw0→sw3` 顺序短路）；`BiasedPin` 零 `LOCK XADD` 与原位 `Result<ReadView>`，支持跨线程移交与 `Queue::close()` 后存活 | `F02`、`F05`、`V03` 零 VMA/FD 泄漏 |
| **零溢出融合与双端口 L1 CRC32C 审计** | `<= 12 YMM` 零溢出融合 `copy_and_crc32c_padded` + `[1024..2048 B]` 与 `crc32c_hot_l1()` 双端口 CRC32C；独立 POSIX `pread` + 纯软件 CRC 审计器逐字节核对落盘尾零与封口链 | `V01`（`922.7k` 断言，8 项：`0..9000B×16` 对齐 + Fuzz） |
| **13,200 步有状态模型 PBT** | 6 组随机种子 × 2,200 步全 API 状态转移（含批中超长、索引删除自动重建、`FsyncEveryRecord`、冷启动重开）逐字节比对 `ReferenceModel` | `V02`（`82.0k` 断言 Stateful PBT） |
| **预测 `4E+2P` 预热与自适应保活 Futex** | EWMA 预测 `ETA < 55 ms` + `kMaxWorkers=6`（4 E-core + 2 空闲 P-core 溢出）+ `2 ms/200 µs` 自适应 CV 休眠；`500 µs × 50 ms → 指数退避 → 深睡` 自适应保活 Futex 兼得 `6.72 µs` 突发唤醒与深睡 `0.0000s` | `M7_1`、`M7_4`、`P03–P05` |
| **命名断点续读与模块化裁剪** | 同机排他 `<name>.lock` + 128 B `temp + fsync + rename + dir fsync` 检查点；CMake 独立裁剪 `PREHEATER`/`METRICS`/`BATCH`/`FAULT_INJECTION` | `F04`、`X02`、`F05`（6 矩阵 `70/70` · `1,909,313` 断言） |

---

## ⚡ 五代实测性能演进（P01 → P02 → P03 → P04 → P05）

实测环境：**Ubuntu 22.04.5 LTS · Linux `6.8.0-90-generic` · Intel Core i5-12600KF（6P+4E 16 核）· NVMe `ext4` · `g++-12 -O3 -march=native -DNDEBUG` · `CRC32C 开启`**。全部为隔离 3 轮独立重复中位数（**100% 完成率、0 错误、0 序号乱序**）。完整消融剖析、负结果证伪与单变量数据见 [docs/p05-report.md](docs/p05-report.md)。

<details open>
<summary><b>吞吐容量与跨进程 IPC 五代演进矩阵（64 B 载荷，64 MiB 段）</b></summary>

| 拓扑与模式 | P01 基线 | P03 微架构 | P04 极限重构 | **P05 深度突破（本分支实测）** | **相对 P04（相对 P01）** |
| --- | --- | --- | --- | --- | --- |
| **1P×1C 线程满速**（`b=1`，normal） | 2.46M/s · 310 ns | 3.84M/s · 117 ns | 10.07M/s · 70 ns | **11.76M/s · pub p50 `65 ns` · E2E `107 ns`** | **+16.8%（4.78× vs P01）** |
| **1P×1C 线程独占写**（`b=1`，`exclusive`） | — | — | 10.72M/s · 62 ns | **10.60M/s** 中位（峰值 **13.81M/s** / 单次 **16.28M/s** · 峰值 `33 ns`） | 峰值 **+28.8%～+51.9%** |
| **1P×4C 线程广播**（`b=1`，真锁步*） | 5.78M deliv/s | 14.20M deliv/s | 52.36M* (~38ms lag) | **10.07M / 40.29M deliv/s · E2E `179 ns` · all_rdr p99.9 `2.23 µs`** | 基准修复为真锁步广播*（E2E ~38 ms → **179 ns**） |
| **4P×1C 多写争用**（`b=1`，normal） | 1.75M/s · 27.65 µs | 4.42M/s · 3.62 µs | 8.18M/s · 478 ns | **9.56M/s · pub p50 `391 ns` · p99.9 `1.12 µs`** | **+16.9%（5.46× vs P01）** |
| **4P×4C MPMC 广播**（`b=1`，`drain`） | 5.31M deliv/s | 15.75M deliv/s | 34.12M* (`borrowed`) | **7.93M / 31.74M deliv/s · p99.9 `1.27 µs`** | 锁步态 `drain` 领先 `borrowed` **+7.8%** |
| **1P×1C 批量发布**（`b=8`，`excl+drain`） | 2.46M/s (`b=1`) | 11.05M/s | 26.50M/s | **21.61M/s · E2E p50 `6.74 µs`**（`batch/drain` 21.51M/s） | 低延迟批流水（`e2e p99.9 60.41 µs`） |
| **1P×4C 批量广播**（`b=8`，`borrowed`） | 5.78M deliv/s (`b=1`) | 45.61M deliv/s | 87.57M deliv/s | **23.30M / 93.20M deliv/s**（峰值 **25.87M / 103.5M**） | **+6.4%（破 1 亿峰值投递/秒）** |
| **4P×4C 批量广播**（`b=8`，`drain`） | 5.31M deliv/s (`b=1`) | 48.86M · 90.1 µs | 82.85M · 28.86 µs | **24.42M / 97.66M deliv/s · pub p99.9 `4.80 µs`**（`1h/0m`；冷切 `67.95M`） | **pub p99.9 `-83.4%`**，预热命中 **`+17.9%`** |
| **1P×1C 独立进程 IPC**（`b=1`） | 3.35M/s | 6.13M/s · 0.16 µs | 8.43M/s · 0.12 µs | **9.74M/s · E2E p50 `0.13 µs` · pub p99.9 `1.20 µs`** | **+15.5%（2.91× vs P01）** |
| **1P×4C 独立进程 IPC**（`b=1`） | 11.64M deliv/s | 21.41M deliv/s | 28.56M deliv/s | **8.76M / 35.04M deliv/s · pub p99.9 `1.07 µs`** | **+22.7%（3.01× vs P01）** |
| **4P×4C 独立进程 IPC**（`b=1`，SHM IPC-FC） | 6.53M deliv/s | 10.22M deliv/s | 22.24M deliv/s | **5.63M / 22.50M deliv/s · pub p99.9 `4.37 µs`** | **+1.3%（3.45× vs P01）** |
| **4P×4C 独立进程 IPC**（`b=8`，Batch IPC-FC） | — | — | 35.16M · ctx `3,432` | **18.03M / 72.13M deliv/s**（峰值 **74.96M**）· **p99.9 `7.34 µs` · ctx `77`** | **2.05× vs P04 · ctx `-97.8%` · 3.20× vs IPC `b=1`** |

*\*注：P05 修复了 `bench_main.cpp` 中多线程消费者计数 `cons_steady_recv` 的 64 B 伪共享失真，使多线程 `1P×4C` 从 P04 ~38 ms 滞后回归真实的 `179 ns` 锁步广播。*

</details>

<details open>
<summary><b>开环 500k/s 稳态尾延迟、大载荷带宽、历史回放与自适应保活唤醒</b></summary>

| 场景 | P01 基线 | P03 微架构 | P04 极限重构 | **P05 深度突破（本分支实测）** | **核心改进** |
| --- | --- | --- | --- | --- | --- |
| **1P×1C 开环 500k/s**（`spin`） | pub p99.9 `2.55 µs` | pub p99.9 `0.26 µs` | pub p99.9 `0.18 µs` · E2E `164 ns` | **pub `73 ns / 0.16 µs` · E2E `155 ns` · ctx `1,337`** | **pub p99.9 `-11.1%` · ctx `-83.6%`** |
| **1P×4C 开环 500k/s**（`Hybrid`） | pub p99.9 `2.68 µs` | pub `137 ns / 0.28 µs` | pub `87 ns` · E2E `184 ns` | **pub `80 ns` · E2E `168 ns` · 全读者 p99.9 `0.71 µs` · ctx `1,368`** | **全读者 p99.9 `0.71 µs` · ctx `-83.3%`** |
| **4P×4C 开环 500k/s**（`spin`） | pub p99.9 `31.87 µs` | pub p99.9 `0.78 µs` | pub `141 ns / 0.69 µs` | **pub `137 ns / 0.49 µs` · E2E `240 ns` · ctx `1,387`** | **pub p99.9 `-29.0%`（vs P01 65×）** |
| **256 B 满速流**（1P×1C，normal） | 467 MiB/s | 847 MiB/s | 1,671 MiB/s (`6.84M/s`) | **2,076 MiB/s（`8.51M/s` · pub p50 `68 ns` · `3h/1m`）** | **+24.4% vs P04（4.45× vs P01）** |
| **1 KiB 满速流**（1P×1C，`exclusive`） | 1,096 MiB/s | 2,424 MiB/s | 3,800 MiB/s (`6h/2m`) | **4,662 MiB/s（`4.77M/s` · pub p50 `86 ns` · `7h/1m`）** | **+22.7% vs P04（`normal` `4,603 MiB/s`）** |
| **4 KiB 满速流**（1P×1C，`inplace`） | 1,513 MiB/s | 3,047 MiB/s | 4,133 MiB/s (`24h/7m`) | **5,744 MiB/s（`5.61 GiB/s` · 峰值 `6.47 GiB/s` · `27h/6m`）** | **+39.0% vs P04（`copy` `5,392` / `excl+drain` `5,537`）** |
| **64 B 历史回放**（`seg=32 MiB`） | — | — | `poll` 71.83M/s | **`poll` 86.34M/s（峰值 `95.61M/s`） / `drain` 140.13M/s（8.55 GiB/s）** | **`poll` +20–33%，`drain` 破 1.4 亿条/秒** |
| **256 B 历史回放**（`seg=32 MiB`） | 11.36M/s (2.71 GiB/s) | 44.76M/s (10.67 GiB/s) | `poll` 52.85M / `drain` 75.10M / 4.22 ms | **`poll` 55.92M/s (13.65 GiB/s) / `drain` 73.78M/s (18.01 GiB/s) · 追平 `2.19 ms`** | **追平耗时 `-48.1%`（健康读者 p50 `208 ns`）** |
| **长空闲突发 `wait_burst`**（10 ms） | — | 13.57 / 105.2 µs (1ms) | `Hybrid` `94.98 / 197.6 µs` | **`Hybrid` `6.72 µs` / `23.36 µs` · 深睡 `0.0000u/0.0000s, ctx=1`** | **14.1× 提速 · p99 `-88.2%` · 深睡零 CPU** |

</details>

---

## 🗺️ 开发进度与里程碑路线图

**第一阶段全部 8 个里程碑（`M0–M7`）**、**`P03` 微架构算法迭代**、**`P04` 极限重构**与 **`P05` 两阶段提交/零 CAS 批量 IPC-FC 深度突破（`11 / 12` 里程碑）**均已完整交付并通过 `V01–V04` 六矩阵验证；**第二阶段（`M8`）**面向典型高吞吐流式负载与参考基线队列的配对压力对比。

<p align="center">
  <a href="docs/plan.md">
    <img width="100%" src="docs/assets/roadmap-zh.svg" alt="ChroniclePulse 开发进度与路线图">
  </a>
</p>

<details>
<summary><b>里程碑完成明细与对应提交（M0–M8 &amp; P03–P05）</b></summary>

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
| **P04** · 极限重构与全量合入 | 256 位 `AVX2+VPCLMULQDQ`、双层 H-FC（`Batch-FC`+`SHM IPC-FC`）、`ExclusiveAppender`、`MADV_POPULATE_WRITE` 4 通道预热、`Tailer::drain()` 与合入 `main` | `P04`、`V01–V04`（`816k`） | **已完成** | `459ce53..cace005` |
| **P05** · 深度突破与批量 IPC-FC | 两阶段延迟提交、Zero-CAS 3 区 `Batch SHM IPC-FC` + 4 态 `EOWNERDEAD`、`MEMBARRIER`、写/读汇编瘦身与 `K=4` `drain()`、双端口 L1 CRC、预测 `4E+2P` 预热、自适应保活 Futex | `P05`、`V01–V04`（`70/70` · `1.91M`） | **已完成** | `feature/p05-ultra-perf` |
| **M8** · 基线对照 | 典型高吞吐流式负载下与参考基线队列配对压力对比（第二阶段） | `B01–B02` | **待启动** | — |

</details>

---

## 🧩 示例与技术文档导航

| 文档 / 目录 | 路径 | 说明 |
| --- | --- | --- |
| **P05 深度极限突破报告** | [docs/p05-report.md](docs/p05-report.md) | 8 大算法突破、负结果实证证伪、五代全场景实测、基准纯净度剖析与 1.91M 断言六矩阵验证 |
| **P04 超高性能与微架构报告** | [docs/p04-report.md](docs/p04-report.md) | 7 大瓶颈反汇编剖析、5 项理论/硬件证伪、三线重构设计与四代实测对比 |
| **P03 算法优化与验证报告** | [docs/p03-report.md](docs/p03-report.md) | 7 项微架构/无锁算法迭代、反例回退记录与 `V01–V04` 验证框架架构 |
| **v1 规格说明书** | [docs/spec-v1.md](docs/spec-v1.md) | 冻结磁盘二进制布局、提交点协议、双 `flock` 控制区与两写两读手算样例 |
| **API 参考手册** | [docs/api.md](docs/api.md) | 公开头文件、错误码分类、所有权与线程安全、CMake 裁剪选项 |
| **P01/P02 性能基线报告** | [docs/benchmark.md](docs/benchmark.md) | P01 基线 vs P02 单变量/组合实测完整数据、反例取舍与复现命令 |
| **第一阶段验收报告** | [docs/phase1-report.md](docs/phase1-report.md) | 三项总结论、F/C/X/P/B 完整验收矩阵、耐久边界与阶段二前置输入 |
| **架构决策记录 (ADR)** | [docs/decisions.md](docs/decisions.md) | ADR-001 至 ADR-011 关键设计与低延迟优化权衡依据 |
| **深度验证套件与脚本** | [tests/verification/](tests/verification/) · [tools/run_full_verification.sh](tools/run_full_verification.sh) | `V01–V04`（25 项 · `1,909,313` 断言）差分 CRC、PBT、线性化、`Batch IPC-FC` `SIGKILL` 与 6 矩阵脚本 |
| **可运行示例与 CLI 工具** | [examples/](examples/) · [tools/](tools/) | 单线程、多线程 MPMC、跨进程 IPC、命名回放、外围导出、`cp_probe` 与 `cp_inspect` |

---

<div align="center">
  <sub>Linux C++20/23 构建 · 零第三方运行期依赖 · 100% 兼容 <code>spec-v1</code> · <a href="README.md">Switch to English</a></sub>
</div>
