<div align="center">
  <p>
    <a href="docs/p03-report.md">
      <img width="100%" src="docs/assets/banner-zh.svg" alt="ChroniclePulse 横幅">
    </a>
  </p>

  <p>
    <a href="README.md">English</a> | <strong>简体中文</strong>
  </p>

  <p>
    <img src="https://img.shields.io/badge/平台-Linux%20x86__64-0F172A?style=flat-square&logo=linux&logoColor=white" alt="平台 Linux">
    <img src="https://img.shields.io/badge/C%2B%2B-20%20%2F%2023-1D4ED8?style=flat-square&logo=cplusplus&logoColor=white" alt="C++20 / C++23">
    <img src="https://img.shields.io/badge/外部依赖-零第三方依赖-0D9488?style=flat-square" alt="零第三方依赖">
    <img src="https://img.shields.io/badge/算法迭代-M0--M7%20%2B%20P03%20已完成-15803D?style=flat-square" alt="P03 已完成">
    <img src="https://img.shields.io/badge/CTest%20六矩阵-84%2F84%20全绿-16A34A?style=flat-square" alt="CTest 84/84">
    <img src="https://img.shields.io/badge/Valgrind-0%20字节泄漏-0284C7?style=flat-square" alt="零内存泄漏">
  </p>

  <p>
    <a href="docs/p03-report.md"><strong>P03 算法优化与形式化验证报告</strong></a> &nbsp;·&nbsp;
    <a href="docs/spec-v1.md">v1 规格说明书</a> &nbsp;·&nbsp;
    <a href="docs/api.md">API 参考手册</a> &nbsp;·&nbsp;
    <a href="docs/benchmark.md">P01/P02 性能基线</a> &nbsp;·&nbsp;
    <a href="docs/phase1-report.md">第一阶段验收报告</a> &nbsp;·&nbsp;
    <a href="docs/decisions.md">架构决策 ADR</a>
  </p>
</div>

<br>

**ChroniclePulse** 是一个零第三方依赖的 Linux C++20/23 持久化追加日志消息队列，借鉴 [OpenHFT Chronicle Queue](https://github.com/OpenHFT/Chronicle-Queue) 的内存映射追加日志架构。面向低延迟交易、行情广播与高可靠同机 IPC 场景，提供**多写者严格全序提交**、**完全无锁的多读者零原子借用广播**、**命名订阅断点续读**以及**百纳秒级发布与亚微秒级尾延迟**。

在完整交付**第一阶段（M0–M7）**队列核心的基础上，**P03 深度算法与微架构迭代**在不改动 `spec-v1` 磁盘二进制协议的前提下，引入了 **Corsix 3 路并行 `PCLMULQDQ` 折叠 CRC32C**、**同进程 Flat Combining + 跨进程 TTAS 自旋锁**、**单 RFO 突发提交**、**`BiasedPin` 零原子偏向引用计数**、**Intel `WAITPKG` 亚微秒级硬件唤醒**与**弹性双通道预热器**，并通过 **V01–V04 形式化线性化与多进程 `SIGKILL` 混沌验证框架**（6 大构建矩阵 `84/84` 全绿 + Valgrind 零泄漏）。

<p align="center">
  <a href="docs/p03-report.md">
    <img width="100%" src="docs/assets/benchmarks-zh.svg" alt="ChroniclePulse P01 vs P02 vs P03 性能演进实测对比">
  </a>
</p>

---

## 🧠 P03 核心算法与微架构零争用流水线

以下全景图展示了单条消息从锁外并行校验、多写者扁平合并仲裁、单次缓存行 RFO 突发落盘，到读者零原子借用与硬件缓存行监控唤醒的全链路算法设计，以及单条 64 B 消息关键路径延迟拆解与 V01–V04 验证闭环：

<p align="center">
  <a href="docs/p03-report.md">
    <img width="100%" src="docs/assets/p03-algorithm-zh.svg" alt="ChroniclePulse P03 核心算法与微架构零争用流水线">
  </a>
</p>

| 流水线阶段 | P03 核心算法与硬件微架构机制 | 实测收益与验证闭环 |
| --- | --- | --- |
| **① 锁外并行预计算** | **Corsix 3 路并行 `SSE4.2 + PCLMULQDQ` 无进位乘法折叠 CRC32C**（打破 3-cycle 依赖链，`> 8 B/cycle`）；28 B `RecordHeader` 特化为 **4 条内联寄存器指令**；`pthread_atfork` 安全 `cached_pid()` 消灭锁内 `SYS_getpid` | 256 B 含全量 CRC 回放达 **44.76M/s（10.67 GiB/s）**；锁内 syscall `25,003 → 0`（`V01` 穷举差分验证） |
| **② 扁平合并与 TTAS 仲裁** | **同进程 Flat Combining**（32×64 B 隔离槽，Combiner 单次持锁批量合并落盘并无缝跨段）；**跨进程 TTAS 只读自旋**观测 `writer_pid == 0`（`MESI Shared` 零总线写风暴）后再 `trylock` + `EOWNERDEAD` 恢复 | `4P×1C` 达 **4.42M/s（+74.5%）**；`4P×4C` 达 **15.75M deliv/s**；`1P×4C` IPC 达 **21.41M deliv/s（+62.6%）** |
| **③ 单 RFO 突发提交与双预热** | 写载荷期保持槽头为 `Empty` 不触碰，先写下槽 8 B 防幽灵哨兵（`X01-b`），最后**单次 32 B 连续写突发**完成 `release` 提交（3 次 RFO 合并为 1 次）；**弹性双通道预热器**按需扩容并绑定高编号后台核（E-core） | 1P×1C 发布 `p50` 降至 **117 ns（最佳 99 ns）**；4 KiB 满速流达 **3,047 MiB/s（3.0 GiB/s，2.01×）** |
| **④ 零原子借用读与 `WAITPKG`** | **`BiasedPin` 偏向引用计数**使同线程 `ReadView` 借用/释放实现 **0 条 `LOCK XADD`**（跨线程移交安全回退 `shared_refs`）；**Intel `WAITPKG`（`_umonitor` + `_umwait C0.2`）** 硬件缓存行失效亚微秒直醒；32 路单写者普通 `MOV` 指标条带 | `Hybrid` 长空闲突发唤醒 `p99` 从 `1,323 µs` 降至 **105 µs（-92.0%）**，节省 **~99% CPU**（`V03` + TSan 零竞争） |

---

## 📄 快速开始与使用示例

完整公开类型、所有权规则、错误码语义与编译选项请查阅 [API 参考手册](docs/api.md)，P03 算法细节与验证证明请查阅 [P03 报告](docs/p03-report.md)。

<details open>
<summary><b>构建与运行六矩阵全量验证（CMake + Ninja · C++20 / C++23）</b></summary>

```bash
# 1. 标准高性能 Release 构建（核心库 + 14 套测试 + 压测工具 + 6 个示例 + CLI 工具）
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_STANDARD=20 \
  -DCMAKE_CXX_FLAGS_RELEASE="-O3 -march=native -DNDEBUG"
cmake --build build -j$(nproc)

# 2. 运行全部 14 套 CTest 自动化测试（F01–M7 功能回归 + V01–V04 形式化线性化与 SIGKILL 混沌验证）
ctest --test-dir build --output-on-failure -j4

# 3. 一键执行全自动 6 大验证矩阵（C++20 / C++23 / ASan+UBSan / TSan / F05 裁剪 / Valgrind 零泄漏）
./tools/run_full_verification.sh

# 4. 最小零外围核心库构建（F05 裁剪验证：关闭全部可选模块与外围工具）
cmake -S . -B build-core-only -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCHRONICLEPULSE_ENABLE_PREHEATER=OFF -DCHRONICLEPULSE_ENABLE_METRICS=OFF \
  -DCHRONICLEPULSE_ENABLE_BATCH=OFF     -DCHRONICLEPULSE_ENABLE_FAULT_INJECTION=OFF \
  -DCHRONICLEPULSE_BUILD_TESTS=OFF      -DCHRONICLEPULSE_BUILD_BENCHMARKS=OFF \
  -DCHRONICLEPULSE_BUILD_EXAMPLES=OFF   -DCHRONICLEPULSE_BUILD_TOOLS=OFF
cmake --build build-core-only -j$(nproc)
```

</details>

<details open>
<summary><b>C++20/23 接口 — 发布、零原子借用读与命名断点续读</b></summary>

```cpp
#include "chroniclepulse/chroniclepulse.hpp"
#include <chrono>
#include <iostream>

using namespace chroniclepulse;

int main() {
    QueueConfig cfg;
    cfg.segment_size      = 64ULL * 1024 * 1024;  // 64 MiB 对齐段文件
    cfg.preheater.enabled = true;                 // 首次创建 Appender 时懒启动弹性双预热器

    auto q = Queue::open("/tmp/cp_demo", cfg).value();

    // 1. 写入端：锁外 3-Way PCLMULQDQ CRC32C，同进程自动 Flat Combining + 单 RFO 唯一提交点
    auto appender = q.create_appender().value();
    auto seq = appender.append("TICK|600030.SH|28.65|500").value();

    // 2. 命名订阅端：同机跨进程独占锁 + Hybrid (Intel WAITPKG 亚微秒唤醒) + 显式原子检查点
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
<summary><b>进阶接口 — 大载荷原位零拷贝写（≥ 1 KiB）与批量发布</b></summary>

```cpp
// 原位写：直接向 mmap 段缓冲区编码（推荐 >= 1 KiB 大载荷场景，4 KiB 满速达 3.0 GiB/s）
// 发生 C++ 异常或离开作用域时，RAII 析构器自动撤销槽位并释放写锁。
if (auto rsv = appender.reserve(4096); rsv.ok()) {
    encode_market_snapshot(rsv.value().buffer());
    auto committed_seq = rsv.value().commit(actual_bytes).value();
}

// 批量发布：锁外栈上预计算 CRC32C，单次持锁顺序提交（4P×4C b=8 峰值突破 5,016 万条/秒投递）
BatchResult br = appender.append_batch(payload_spans);
if (!br.status.ok()) {
    // [br.first_sequence .. br.first_sequence + br.committed_count) 已安全提交；
    // 调用方可从 br.failed_index 继续处理剩余消息。
}
```

</details>

<details>
<summary><b>命令行工具 — 平台探测、只读校验与开环压测</b></summary>

```bash
# 探测 Linux 本地文件系统、mmap、fallocate、flock、Robust Mutex 与硬件 CRC32C 能力
./build/cp_probe /tmp/cp_demo

# 只读模式检查队列元数据、命名检查点，并逐条校验全部记录 CRC32C 与序号连续性
./build/cp_inspect /tmp/cp_demo --verify-all

# 复现 4P×4C Flat Combining 满速广播与 500k msg/s 开环低延迟压测
./build/cp_bench --mode threads --producers 4 --consumers 4 --payload 64 \
  --measure 1000000 --warmup 50000 --repeats 3 --seg-mb 64 \
  --write-mode copy --read-mode borrowed --preheat on --wait spin

# 复现 256 B 44.76M/s (10.67 GiB/s) 历史回放与 WAITPKG 长空闲突发唤醒对照
./build/cp_bench --mode replay --payload 256 --seg-mb 32 --preheat on
./build/cp_bench --mode wait_burst
```

</details>

---

## ✨ 核心架构与深度验证体系

ChroniclePulse 将**写端串行化/扁平合并提交**（进程内 Flat Combining + `control.shm` TTAS Robust Mutex）与**读端完全无锁零原子消费**（`mmap` acquire 读 + `BiasedPin`）彻底解耦。慢读者暂停或 10+ GiB/s 历史回放绝不阻塞生产者与健康读者。

<p align="center">
  <img width="100%" src="docs/assets/architecture-zh.svg" alt="ChroniclePulse 核心架构图">
</p>

| 核心能力与验证套件 | 工程设计与可靠性保障 | 验收与形式化覆盖 |
| --- | --- | --- |
| **MPMC 全序与严格线性化** | 同进程 Flat Combining 批合并 + 跨进程 TTAS `PTHREAD_MUTEX_ROBUST`；`O(N log N)` 扫描线算法严格验证实时偏序线性化 | `C01–C03`、`V03`（0 线性化违规）、TSan |
| **确定性崩溃接管与混沌风暴** | 双 `flock`（`init.lock` + `alive.lock`）区分活跃接管与冷启动；`EOWNERDEAD` 尾槽修复、8 B 防幽灵哨兵（`X01-b`）与多进程 8 波微秒级 `SIGKILL` 风暴零丢消息 | `X01-a/b/c/d`、`V04` 混沌风暴 |
| **零原子借用读与原位写** | `BiasedPin` 消除同线程 `ReadView` 全部 4 次 `LOCK XADD`，同时安全支持跨线程移交、`Tailer` 移动与 `Queue::close()` 后存活；`WriteReservation` RAII 异常回滚 | `F02`、`F05`、`M7_2`、`V03` 零 VMA/FD 泄漏 |
| **3 路折叠 CRC 与原始磁盘审计** | `SSE4.2 + PCLMULQDQ` 三路并行折叠 + 4-op 内联头 CRC；独立 POSIX `pread` + 纯软件 CRC 审计器逐字节校验落盘填充零与封口链 | `V01`（`0..6000B×16` 对齐差分 + 恶意 Fuzz） |
| **13,200 步有状态模型 PBT** | 6 组随机种子 × 2,200 步全 API 状态转移（含批中超长、索引删除自动重建、`FsyncEveryRecord`、冷启动重开）逐字节比对 `ReferenceModel` | `V02` Stateful Property Check |
| **弹性双预热与 `WAITPKG` 等待** | 首次 `create_appender()` 懒启动，高带宽自动扩容双通道并绑定高编号核；支持 `BusySpin`、`Yield`、`Hybrid`（Intel `WAITPKG` + Dekker `FUTEX_WAIT`）与 `Futex` | `M7_1`、`M7_4`、`P03.5–P03.7` |
| **命名断点续读与模块化裁剪** | 同机排他 `<name>.lock` + 128 B `temp + fsync + rename + dir fsync` 检查点；CMake 独立裁剪 `PREHEATER`/`METRICS`/`BATCH`/`FAULT_INJECTION` | `F04`、`X02`、`F05`（6 矩阵 `84/84` 全绿） |

---

## ⚡ 三代实测性能对照（P01 基线 → P02 优化 → P03 深度算法迭代）

实测环境：**Ubuntu 22.04.5 LTS · Linux `6.8.0-90-generic` · Intel Core i5-12600KF · NVMe `ext4` · `g++-12 -O3 -march=native` · `CRC32C 开启`**。完整单变量数据与验证矩阵见 [docs/p03-report.md](docs/p03-report.md) 与 [docs/benchmark.md](docs/benchmark.md)。

<details open>
<summary><b>吞吐容量与跨进程 IPC 矩阵（64 B 载荷，64 MiB 段）</b></summary>

| 拓扑与模式 | P01 未优化基线（M6） | P02 优化组合（M7） | **P03 深度算法迭代** | **P03 提升幅度** |
| --- | --- | --- | --- | --- |
| **1P×1C 线程满速**（`b=1`） | 2.46M/s · pub p50 310 ns | 3.48M/s · pub p50 202 ns | **3.84M/s（峰值 4.11M）· pub p50 117 ns** | **+56% vs P01 · pub p50 -42% vs P02** |
| **1P×4C 线程满速**（`b=1`） | 1.45M / 5.78M deliv/s | 2.53M–3.15M / 10.14M–12.62M deliv/s | **3.55M / 14.20M deliv/s（峰值 15.24M）** | **2.46× vs P01 · pub p50 125 ns (-55%)** |
| **4P×1C 线程满速**（`b=1`） | 1.75M/s · p99.9 27.65 µs | 2.53M/s · p99.9 7.76 µs | **4.42M/s（峰值 4.61M）· p99.9 3.62 µs** | **+74.5% vs P02（2.53× vs P01）** |
| **4P×4C 线程满速**（`b=1`） | 1.33M / 5.31M deliv/s | 2.25M / 9.02M deliv/s · p99.9 8.41 µs | **3.94M / 15.75M deliv/s · p99.9 3.64 µs** | **+74.7% vs P02（2.96× vs P01）** |
| **1P×4C 线程批写**（`b=8`） | 5.78M deliv/s（`b=1`） | 10.91M / 43.64M deliv/s | **11.40M / 45.61M deliv/s（峰值 45.80M）** | **7.89× vs P01** |
| **4P×4C 线程批写**（`b=8`） | 5.31M deliv/s（`b=1`） | 9.15M / 36.60M deliv/s | **12.22M / 48.86M deliv/s（峰值 50.16M）** | **+33.5% vs P02（9.19× vs P01）** |
| **1P×1C 独立进程 IPC** | 3.35M/s · E2E p99.9 3.17 µs | 3.80M/s · E2E p99.9 1.87 µs | **6.13M/s · E2E p50 0.16 µs · p99.9 1.36 µs** | **+61.4% vs P02（+82.9% vs P01）** |
| **1P×4C 独立进程 IPC** | 2.91M / 11.64M deliv/s | 3.29M / 13.16M deliv/s | **5.35M / 21.41M deliv/s · E2E p50 0.21 µs** | **+62.6% vs P02（+83.9% vs P01）** |
| **4P×4C 独立进程 IPC** | 1.63M / 6.53M deliv/s | 1.86M / 7.45M deliv/s · pub p99.9 17.21 µs | **2.56M / 10.22M deliv/s · pub p99.9 11.68 µs** | **+37.3% vs P02 · pub p99.9 -32%** |

</details>

<details open>
<summary><b>开环稳态尾延迟、大载荷带宽、历史回放与 WAITPKG 等待策略</b></summary>

| 场景 | P01 基线 | P02 优化组合 | **P03 深度算法迭代** | **核心改进** |
| --- | --- | --- | --- | --- |
| **1P×1C 开环 500k/s**（64 MiB） | pub p99.9 `2.55 µs` / 全读者 `188.9 µs` | pub p99.9 `0.72 µs` / 全读者 `6.82 µs` | **pub p99.9 `0.26 µs` / 全读者 `1.48 µs`** | **发布 p99.9 -63.9% · 全读者 -78.3%** |
| **1P×4C 开环 500k/s**（`Hybrid`） | pub p99.9 `2.68 µs` / E2E p99 `1.65 µs` | pub p99.9 `0.56 µs` | **pub p99.9 `0.28 µs` / E2E p99 `0.34 µs`** | **99% 广播端到端延迟 <= 343 ns** |
| **4P×4C 开环 500k/s**（`spin`） | pub p99.9 `31.87 µs` / E2E p99 `6.24 µs` | pub p99.9 `1.49 µs` | **pub p99.9 `0.78 µs` / E2E p99 `0.60 µs`** | **发布 p99.9 -47.7%（vs P01 40.9×）** |
| **1 KiB 满速**（1P×1C，16 切段） | 1.12M/s（1,096 MiB/s）· p99.9 `29.8 µs` | 1.64M/s（1,602 MiB/s）· p99.9 `20.6 µs` | **2.48M/s（2,424 MiB/s）· E2E p99.9 `2.90 µs`** | **带宽 +51.3% · E2E p99.9 -85.9%** |
| **4 KiB 满速**（1P×1C，`inplace`） | 387.2k/s（1,513 MiB/s） | 573.1k/s（2,239 MiB/s）· pub p50 `1.39 µs` | **779.9k/s（3,047 MiB/s ≈ 3.0 GiB/s）· `0.66 µs`** | **突破 3 GiB/s（含全量 CRC）· p50 -52%** |
| **历史回放 + 追平**（256 B） | 11.36M/s（2.77 GiB/s）· 追平 `10.98 ms` | 18.66M/s（4.45 GiB/s）· 追平 `7.03 ms` | **44.76M/s（10.67 GiB/s）· 追平 `2.94 ms`** | **回放吞吐 2.40× vs P02（3.94× vs P01）** |
| **长空闲突发 `Hybrid` 唤醒** | — | p50 `17.15 µs` · p99 `1,323.01 µs` | **p50 `13.57 µs` · p99 `105.22 µs`（省 ~99% 核）** | **WAITPKG 消除 EEVDF 毛刺（p99 -92.0%）** |

</details>

---

## 🗺️ 开发进度与里程碑路线图

**第一阶段全部 8 个里程碑（M0–M7）**与 **P03 算法深度迭代 + V01–V04 六矩阵验证**均已完成交付；**第二阶段（M8）**留待生产行情画像与 Auto Signal 对照环境齐备后启动。

<p align="center">
  <a href="docs/plan.md">
    <img width="100%" src="docs/assets/roadmap-zh.svg" alt="ChroniclePulse 开发进度与路线图">
  </a>
</p>

<details>
<summary><b>里程碑完成明细与对应提交（M0–M8 & P03）</b></summary>

| 里程碑 | 交付内容 | 验收编号 | 状态 | 关键提交 |
| --- | --- | --- | --- | --- |
| **M0** · 规格冻结 | v1 二进制结构、状态机、防幽灵记录协议与两写两读手算样例 | 设计走查 | **已完成** | `2e22ec8` |
| **M1** · 平台与工程 | CMake/CTest 矩阵、C++20/23、`cp_probe`、跨进程异地址原子与 `EOWNERDEAD` 探针 | `F01` | **已完成** | `1ea94f9` |
| **M2** · 最小单段日志 | 单段追加/读取、唯一提交点、全长度边界与 5 个发布暂停窗口 | `F02`、`X01` 发布窗口 | **已完成** | `e379c35` |
| **M3** · 切段与索引 | 自动切段、可重建稀疏索引、坏索引自动回退、`ENOSPC`/`RLIMIT_FSIZE` 恢复 | `F03`、`X03` | **已完成** | `0344d56` |
| **M4** · MPMC 与 IPC | 线程矩阵、独立多进程 IPC、慢读者隔离、真实 `SIGKILL` 活接管与冷启动 | `C01–C03`、`X01-a/b/c/d` | **已完成** | `469b481` |
| **M5** · 命名续读 | 同机排他 `flock`、原子 `fsync+rename` 检查点与 6 个读者崩溃窗口 | `F04`、`X02` | **已完成** | `9a52889` |
| **M6** · 基线与泄漏 | 多种子随机压测、FD/VMA/Valgrind 零泄漏核验、P01 未优化基线 | `P01`、`F05` 基线 | **已完成** | `6d9ca3f` |
| **M7** · 低延迟优化 | 后台双预热、去伪共享/`SegmentPin`、短自旋、批写、等待策略、示例与验收报告 | `P02`、`F05`、阶段一报告 | **已完成** | `c97a005` |
| **P03** · 算法迭代与形式化验证 | 3-Way `PCLMULQDQ` CRC、Flat Combining、TTAS、单 RFO、`BiasedPin`、`WAITPKG`、双通道预热与 `V01–V04` 六矩阵验证 | `P03`、`V01–V04`（`84/84`） | **已完成** | `4e65a38..70ec263` |
| **M8** · 行情对照 | 生产等效行情负载下与 Auto Signal 配对压力对比（第二阶段） | `B01–B02` | **待启动** | — |

</details>

---

## 🧩 示例与技术文档导航

| 文档 / 目录 | 路径 | 说明 |
| --- | --- | --- |
| **P03 算法优化与验证报告** | [docs/p03-report.md](docs/p03-report.md) | 7 项微架构/无锁算法迭代、反例回退记录、P01/P02/P03 全矩阵实测与 V01–V04 证明 |
| **v1 规格说明书** | [docs/spec-v1.md](docs/spec-v1.md) | 磁盘二进制布局、提交点协议、双 `flock` 控制区与两写两读手算样例 |
| **API 参考手册** | [docs/api.md](docs/api.md) | 公开头文件、错误码分类、所有权与线程安全、CMake 裁剪选项 |
| **P01/P02 性能基线报告** | [docs/benchmark.md](docs/benchmark.md) | P01 基线 vs P02 单变量/组合实测完整数据、反例取舍与复现命令 |
| **第一阶段验收报告** | [docs/phase1-report.md](docs/phase1-report.md) | 三项总结论、F/C/X/P/B 完整验收矩阵、耐久边界与阶段二前置输入 |
| **架构决策记录 (ADR)** | [docs/decisions.md](docs/decisions.md) | ADR-001 至 ADR-011 关键设计与低延迟优化权衡依据 |
| **深度验证套件与脚本** | [tests/verification/](tests/verification/) · [tools/run_full_verification.sh](tools/run_full_verification.sh) | `V01–V04` 差分 CRC、13,200 步模型 PBT、线性化检验、多进程 `SIGKILL` 混沌与 6 矩阵一键脚本 |
| **可运行示例与 CLI 工具** | [examples/](examples/) · [tools/](tools/) | 单线程、多线程 MPMC、跨进程 IPC、命名回放、外围导出、`cp_probe` 与 `cp_inspect` |

---

<div align="center">
  <sub>Linux C++20/23 构建 · 零第三方运行期依赖 · <a href="README.md">Switch to English</a></sub>
</div>
