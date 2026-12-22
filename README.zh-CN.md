<div align="center">
  <p>
    <a href="docs/phase1-report.md">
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
    <img src="https://img.shields.io/badge/第一阶段-M0--M7%20已完成-15803D?style=flat-square" alt="第一阶段已完成">
    <img src="https://img.shields.io/badge/CTest%20四矩阵-40%2F40%20全绿-16A34A?style=flat-square" alt="CTest 40/40">
    <img src="https://img.shields.io/badge/Valgrind-0%20字节泄漏-0284C7?style=flat-square" alt="零内存泄漏">
  </p>

  <p>
    <a href="docs/spec-v1.md">v1 规格说明书</a> &nbsp;·&nbsp;
    <a href="docs/api.md">API 参考手册</a> &nbsp;·&nbsp;
    <a href="docs/benchmark.md">性能对比报告</a> &nbsp;·&nbsp;
    <a href="docs/phase1-report.md">第一阶段验收报告</a> &nbsp;·&nbsp;
    <a href="docs/decisions.md">架构决策 ADR</a> &nbsp;·&nbsp;
    <a href="docs/progress.md">开发进度日志</a>
  </p>
</div>

<br>

**ChroniclePulse** 是一个零第三方依赖的 Linux C++20/23 持久化追加日志消息队列，借鉴 [OpenHFT Chronicle Queue](https://github.com/OpenHFT/Chronicle-Queue) 的内存映射追加日志架构。面向低延迟交易、行情广播与高可靠同机 IPC 场景，提供**多写者严格全序提交**、**完全无锁的多读者广播**、**命名订阅断点续读**以及**亚微秒级尾延迟**。

**第一阶段（M0–M7）**已完整交付通用二进制队列核心、四套构建矩阵验证（ASan+UBSan、TSan、C++23 Release、F05 裁剪构建）、真实 `SIGKILL` 崩溃恢复测试及 P01 → P02 单变量低延迟优化；**第二阶段（M8）**将在获准的生产行情负载与对照环境下，与 Auto Signal 开展配对压力实验。

<p align="center">
  <a href="docs/benchmark.md">
    <img width="100%" src="docs/assets/benchmarks-zh.svg" alt="ChroniclePulse P01 与 P02 性能实测对比">
  </a>
</p>

---

## 📄 快速开始与使用示例

完整公开类型、所有权规则、错误码语义与编译选项请查阅 [API 参考手册](docs/api.md)。

<details open>
<summary><b>构建与运行测试（CMake + Ninja · C++20 / C++23）</b></summary>

```bash
# 1. 标准 Release 构建（核心库 + 10 套测试 + 压测工具 + 6 个示例 + CLI 工具）
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_STANDARD=20
cmake --build build -j$(nproc)

# 2. 运行全部 10 套 CTest 自动化测试（单元、切段索引、MPMC、独立进程 IPC、SIGKILL 故障、压力）
ctest --test-dir build --output-on-failure

# 3. 最小零外围核心库构建（F05 裁剪验证：关闭全部可选模块与外围工具）
cmake -S . -B build-core-only -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCHRONICLEPULSE_ENABLE_PREHEATER=OFF -DCHRONICLEPULSE_ENABLE_METRICS=OFF \
  -DCHRONICLEPULSE_ENABLE_BATCH=OFF     -DCHRONICLEPULSE_ENABLE_FAULT_INJECTION=OFF \
  -DCHRONICLEPULSE_BUILD_TESTS=OFF      -DCHRONICLEPULSE_BUILD_BENCHMARKS=OFF \
  -DCHRONICLEPULSE_BUILD_EXAMPLES=OFF   -DCHRONICLEPULSE_BUILD_TOOLS=OFF
cmake --build build-core-only -j$(nproc)
```

</details>

<details open>
<summary><b>C++20/23 接口 — 发布、零拷贝借用读与命名断点续读</b></summary>

```cpp
#include "chroniclepulse/chroniclepulse.hpp"
#include <chrono>
#include <iostream>

using namespace chroniclepulse;

int main() {
    QueueConfig cfg;
    cfg.segment_size      = 64ULL * 1024 * 1024;  // 64 MiB 对齐段文件
    cfg.preheater.enabled = true;                 // 首次创建 Appender 时懒启动双预热器

    auto q = Queue::open("/tmp/cp_demo", cfg).value();

    // 1. 写入端：唯一提交点串行全序，锁外完成硬件 SSE4.2 CRC32C 校验
    auto appender = q.create_appender().value();
    auto seq = appender.append("TICK|600030.SH|28.65|500").value();

    // 2. 命名订阅端：同机跨进程独占锁 + 显式原子检查点（至少一次语义）
    auto sub_opts = SubscribeOptions::Named("strategy_alpha", StartPosition::Earliest());
    sub_opts.wait_strategy.type = WaitStrategyType::Hybrid;
    auto tailer = q.subscribe(sub_opts).value();

    if (auto view = tailer.poll_wait(std::chrono::milliseconds(10)); view.ok()) {
        std::cout << "seq=" << view.value().sequence()
                  << " data=" << view.value().payload_as_string() << "\n";
        view.value().advance();       // 推进内存游标
        (void)tailer.checkpoint();    // 显式 temp + fsync + rename 原子持久化进度
    }
}
```

</details>

<details>
<summary><b>进阶接口 — 大载荷原位零拷贝写（≥ 1 KiB）与批量发布</b></summary>

```cpp
// 原位写：直接向 mmap 段缓冲区编码（推荐 >= 1 KiB 大载荷场景）
// 发生 C++ 异常或离开作用域时，RAII 析构器自动撤销槽位并释放写锁。
if (auto rsv = appender.reserve(4096); rsv.ok()) {
    encode_market_snapshot(rsv.value().buffer());
    auto committed_seq = rsv.value().commit(actual_bytes).value();
}

// 批量发布：单次持锁顺序提交，保留逐条可见与非事务部分提交安全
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
# 探测 Linux 本地文件系统、mmap、fallocate、flock、Robust Mutex 与 SSE4.2 CRC32C 能力
./build/cp_probe /tmp/cp_demo

# 只读模式检查队列元数据、命名检查点，并逐条校验全部记录 CRC32C 与序号连续性
./build/cp_inspect /tmp/cp_demo --verify-all

# 复现 1P×4C 500k msg/s 开环低延迟实测
./build-bench/cp_bench --mode threads --producers 1 --consumers 4 --payload 64 \
  --measure 1000000 --warmup 50000 --repeats 5 --rate 500000 --seg-mb 64 \
  --write-mode copy --read-mode borrowed --preheat on --wait spin

# 对照 BusySpin / Yield / Hybrid / Futex 在长空闲突发场景下的延迟与 CPU 占用
./build-bench/cp_bench --mode wait_burst
```

</details>

---

## ✨ 核心架构与功能展示

ChroniclePulse 将**写端串行化提交**（`control.shm` 自适应 Robust Mutex）与**读端完全无锁消费**（`mmap` acquire 读 + 线程私有 `SegmentPin`）彻底解耦。慢读者暂停或全量历史回放绝不阻塞生产者与健康读者。

<p align="center">
  <img width="100%" src="docs/assets/architecture-zh.svg" alt="ChroniclePulse 核心架构图">
</p>

| 核心能力 | 工程设计与可靠性保障 | 验收覆盖 |
| --- | --- | --- |
| **MPMC 严格全序广播** | 多线程与独立多进程经跨进程 `PTHREAD_MUTEX_ROBUST` + 64 轮 `_mm_pause() + trylock` 短自旋串行提交；读端 100% 无锁（`release/acquire`） | `C01`、`C02`、`C03`、TSan 零竞争 |
| **确定性崩溃接管恢复** | 双 `flock`（`init.lock` + `alive.lock`）区分活跃接管与冷启动重建；`EOWNERDEAD` 尾槽修复、8 B 防幽灵哨兵（`X01-b`）与权威 `kStateSealed` 段链 | `X01-a/b/c/d` 真实 `SIGKILL` |
| **零拷贝借用读与原位写** | 每 `Tailer` 维护私有 `SegmentPin` 消除跨核 `shared_ptr` 计数乒乓；`ReadView` 跨越切段与 `Queue::close()` 仍有效；`WriteReservation` RAII 异常安全回滚 | `F02`、`F05`、`M7_2` |
| **后台数据+索引双预热** | 仅在首次 `create_appender()` 懒启动（只读/消费进程零开销）；后台预触页数据段与稀疏索引，并自动解绑单核热线程亲和性 | `M7_1`、`P02-1`（切段尖峰 -97%） |
| **命名订阅与原子检查点** | 同机排他 `<name>.lock`（`flock LOCK_EX\|LOCK_NB`）；128 B 含 CRC32C 与 `queue_id` 检查点经 `temp + fsync + rename + dir fsync` 替换；显式 `checkpoint()` | `F04`、`X02` 六崩溃窗口 |
| **可重建稀疏索引与容错** | 无锁 `seek()` 强校验锚点边界，索引缺失或损坏自动回退段头顺扫；已提交载荷损坏报 `CorruptedData` 绝不静默跳过；`ENOSPC`/`RLIMIT_FSIZE` 保护历史 | `F03`、`X03` |
| **多策略等待引擎** | 支持 `BusySpin`、`Yield`、`Hybrid`（默认，Dekker 屏障保护 `FUTEX_WAIT`）与 `Futex`，兼顾高频亚微秒延迟与空闲期 ~98% CPU 节省 | `M7_4`、`P02-4` |
| **编译期模块化裁剪** | 可经 CMake 独立裁剪 `PREHEATER`、`METRICS`、`BATCH` 与 `FAULT_INJECTION`；零第三方依赖；开放 `(queue_id, seq, bytes)` 纯公共导出边界 | `F05`、`build-core-only`、`build-trimmed-test` |

---

## ⚡ 实测性能对照（P01 基线 vs P02 优化）

实测环境：**Ubuntu 22.04.5 LTS · Linux `6.8.0-90-generic` · Intel Core i5-12600KF · NVMe `ext4` · `g++-12 -O3 -march=native` · `CRC32C 开启`**。所有指标均为跨轮中位数（每轮 `5×1M` 样本，仪器开销 `29.97 ns/op`，`over=0`，完成率 100%）。完整单变量数据与 `[min..max]` 波动区间见 [docs/benchmark.md](docs/benchmark.md)。

<details open>
<summary><b>吞吐容量与跨进程 IPC 矩阵（64 B 载荷，64 MiB 段）</b></summary>

| 拓扑与模式 | P01 未优化基线（M6） | P02 推荐优化组合（M7） | 提升幅度 |
| --- | --- | --- | --- |
| **1P×1C 线程满速**（`b=1`） | 2.46M msg/s · 切段 1,598 µs | **3.44M msg/s** · 切段 **52.1 µs** | **+39.5%** · 切段 **-96.7%** |
| **1P×4C 线程满速**（`b=1`） | 1.45M pub / 5.78M deliv/s | **3.15M pub / 12.62M deliv/s** | **+118.2%** · CPU **-55%** |
| **4P×1C 线程满速**（`b=1`） | 1.75M msg/s · 465,953 ctx | **2.46M msg/s** · **555 ctx** | **+40.7%** · ctx **-99.9%** |
| **4P×4C 线程满速**（`b=1`） | 1.33M pub / 5.31M deliv/s · 542k ctx | **2.34M pub / 9.34M deliv/s** · **1.2k ctx** | **+75.8%** · ctx **-99.8%** |
| **1P×4C 线程批写**（`b=8`） | 5.78M deliv/s（`b=1`） | **10.91M pub / 43.64M deliv/s** | **7.5×** |
| **4P×4C 线程批写**（`b=8`） | 5.31M deliv/s（`b=1`） | **9.15M pub / 36.60M deliv/s** | **6.9×** |
| **1P×1C 独立进程 IPC** | 3.35M msg/s · E2E p99.9 3.17 µs | **3.80M msg/s** · E2E p99.9 **1.87 µs** | **+13.4%** · E2E **-41.0%** |
| **1P×4C 独立进程 IPC** | 2.91M / 11.64M deliv/s · 7.47 µs | **3.29M / 13.16M deliv/s** · **5.05 µs** | **+13.1%** · E2E **-32.4%** |
| **4P×4C 独立进程 IPC** | 1.63M / 6.53M deliv/s · 34.81 µs | **1.94M / 7.75M deliv/s** · **16.09 µs** | **+18.7%** · E2E **-53.8%** · ctx **-99%** |

</details>

<details>
<summary><b>500k msg/s 开环稳态尾延迟（无协调遗漏，5×1M 样本）</b></summary>

| 拓扑与段配置 | 指标（µs） | P01 基线 | P02 优化组合 | 降幅 |
| --- | --- | --- | --- | --- |
| **1P×1C**（64 MiB，1 切段） | 发布 p99.9 / 全读者 p99.9 / 切段尖峰 | 2.55 / 188.93 / 1,683.85 | **0.72 / 6.82 / 47.03** | **-71.8% / -96.4% / -97.2%** |
| **1P×4C**（64 MiB，1 切段） | 发布 p99.9 / 全读者 p99.9 / 切段尖峰 | 2.68 / 455.68 / 1,748.48 | **0.53 / 2.12 / 52.27** | **-80.2% / -99.5% / -97.0%** |
| **4P×4C**（64 MiB，1 切段） | 发布 p99.9 / 全读者 p99.9 / 切段尖峰 | 31.87 / 1,429.50 / 1,789.03 | **1.49 / 2.58 / 75.47** | **-95.3% / -99.8% / -95.8%** |
| **1P×1C**（4 MiB，24 切段） | 发布 p99.9 / 计划 E2E p99.9 / 切段尖峰 | 2.86 / 53.76 / 155.96 | **0.63 / 6.67 / 43.57** | **-78.0% / -87.6% / -72.1%** |

</details>

<details>
<summary><b>载荷扫描、历史回放与等待策略取舍</b></summary>

| 场景 | P01 基线 | P02 优化组合 | 备注 |
| --- | --- | --- | --- |
| **256 B**（1P×1C） | 1.91M msg/s（467 MiB/s） | **3.31M msg/s（807 MiB/s）** | E2E p99.9 `19.33 → 0.78 µs` |
| **1 KiB**（1P×1C） | 1.12M msg/s（1,096 MiB/s） | **1.64M msg/s（1,602 MiB/s）** | **+46.2%** |
| **4 KiB**（1P×1C，原位写 `inplace`） | 387.2k msg/s（1,512 MiB/s） | **670.0k msg/s（2,617 MiB/s）** | **+73.0%**，E2E p50 `2.40 → 1.44 µs` |
| **历史回放**（256 B） | 11.36M msg/s（2.77 GiB/s） | **18.00M msg/s（4.39 GiB/s）** | 125k 慢读者追平 `10.98 → 7.12 ms` |
| **长空闲突发**（100×10，10 ms 间隔） | `BusySpin`：1.01 CPU-s（1.89 µs 唤醒） | `Hybrid`：**0.02 CPU-s**（首条 13.3 µs / 突发 2.8 µs） | **节省 ~98% 空闲 CPU**；500k/s 稳态 p99.9 `4.40 µs` |

</details>

---

## 🗺️ 开发进度与里程碑路线图

**第一阶段全部 8 个里程碑（M0–M7）**均已完成开发、四矩阵回归与验收交付，详见 [第一阶段验收报告](docs/phase1-report.md)；**第二阶段（M8）**留待生产行情画像与 Auto Signal 对照环境齐备后启动。

<p align="center">
  <a href="docs/plan.md">
    <img width="100%" src="docs/assets/roadmap-zh.svg" alt="ChroniclePulse 开发进度与路线图">
  </a>
</p>

<details>
<summary><b>里程碑完成明细与对应提交（M0–M8）</b></summary>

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
| **M8** · 行情对照 | 生产等效行情负载下与 Auto Signal 配对压力对比（第二阶段） | `B01–B02` | **待启动** | — |

</details>

---

## 🧩 示例与技术文档导航

| 文档 / 目录 | 路径 | 说明 |
| --- | --- | --- |
| **v1 规格说明书** | [docs/spec-v1.md](docs/spec-v1.md) | 磁盘二进制布局、提交点协议、双 `flock` 控制区与两写两读手算样例 |
| **API 参考手册** | [docs/api.md](docs/api.md) | 公开头文件、错误码分类、所有权与线程安全、CMake 裁剪选项 |
| **性能对比报告** | [docs/benchmark.md](docs/benchmark.md) | P01 基线 vs P02 单变量/组合实测完整数据、反例取舍与复现命令 |
| **第一阶段验收报告** | [docs/phase1-report.md](docs/phase1-report.md) | 三项总结论、F/C/X/P/B 完整验收矩阵、耐久边界与阶段二前置输入 |
| **架构决策记录 (ADR)** | [docs/decisions.md](docs/decisions.md) | ADR-001 至 ADR-011 关键设计与低延迟优化权衡依据 |
| **可运行示例程序** | [examples/](examples/) | 单线程、多线程 MPMC、跨进程 IPC 读写、命名续读回放、外围导出转发器 |
| **命令行工具** | [tools/](tools/) | `cp_probe`（Linux 平台能力探测）与 `cp_inspect`（只读全量 CRC 校验） |
| **第二阶段实验协议** | [docs/comparison.md](docs/comparison.md) | 第二阶段与 Auto Signal 配对对照实验口径与统计定义 |

---

<div align="center">
  <sub>Linux C++20/23 构建 · 零第三方运行期依赖 · <a href="README.md">Switch to English</a></sub>
</div>
