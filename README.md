<div align="center">

# ChroniclePulse

**一份追加日志，让每个订阅者按自己的进度读取和回放。**

![目标平台 Linux](https://img.shields.io/badge/platform-Linux-263747?style=flat-square&logo=linux&logoColor=white)
![目标语言 C++20 或 23](https://img.shields.io/badge/C%2B%2B-20%20%2F%2023-1769AA?style=flat-square&logo=cplusplus)
![并发模型 MPMC 广播](https://img.shields.io/badge/model-MPMC%20broadcast-087F78?style=flat-square)
![当前阶段 阶段一完成](https://img.shields.io/badge/status-Phase%201%20Complete%20(M0--M7)-15803D?style=flat-square)

[规格说明书](docs/spec-v1.md) · [API 参考](docs/api.md) · [性能报告](docs/benchmark.md) · [阶段一验收报告](docs/phase1-report.md) · [开发进度](docs/progress.md) · [设计决策](docs/decisions.md) · [对比实验](docs/comparison.md)

</div>

ChroniclePulse 是一个零第三方依赖的 Linux C++20/23 持久化追加日志消息队列，借鉴 [OpenHFT Chronicle Queue](https://github.com/OpenHFT/Chronicle-Queue) 的共享内存映射日志模型。第一阶段（M0–M7）已完整交付通用二进制消息队列核心、多线程与独立多进程 IPC 广播、命名断点续读、崩溃恢复、低延迟优化及完整自动化验收；第二阶段（M8）将在获准的生产行情负载下与 Auto Signal 进行配对压力对照。

> [!NOTE]
> 第一阶段（M0–M7）必需语义（F01–F05、C01–C03、X01–X03）与合成性能对照（P01–P02）已全部实测通过；生产预算与 Auto Signal 配对对照（B01–B02）待第二阶段齐备生产输入后执行。详见 [阶段一验收报告](docs/phase1-report.md)。

## 一条消息会被谁读到

假设两个生产者各发送两条消息。下图展示一种合法的提交顺序。每个订阅者都能读到完整序列，快慢只影响自己的读取位置。

```mermaid
flowchart LR
    A["生产者 A<br/>A1 → A2"] --> L
    B["生产者 B<br/>B1 → B2"] --> L
    L["追加日志 · 提交顺序<br/>0 A1 · 1 B1 · 2 B2 · 3 A2"]
    L --> T["实时订阅<br/>等待序号 4"]
    L --> N["命名订阅<br/>重启后从 2 续读"]
    L --> R["匿名回放<br/>从 0 开始"]
    classDef log fill:#0f766e,stroke:#115e59,color:#fff
    class L log
```

如果命名订阅者已保存「下一条读 2」，它重启后先读 B2，再读 A2。即使它停机，生产者仍可在存储可用时继续追加。序号表示队列内的提交顺序，应用层业务时间戳可以乱序。

## 核心能力与实测亮点（第一阶段）

- **全序广播与无锁多读**：多写者（线程与独立进程）通过进程共享 Robust Mutex + 自适应短自旋串行化唯一提交点，读者完全无锁、独立推进、支持任意历史回放。
- **确定性崩溃恢复**：双 `flock` 控制区生命周期（活接管与冷启动重建）、防幽灵记录协议（X01-b）、`EOWNERDEAD` 尾槽修复、可重建稀疏索引、以及 `temp + fsync + rename + dir fsync` 原子检查点（X02）。
- **低延迟实测（Linux 6.8 NVMe ext4，64 B，`crc=on`，5×1M 样本中位数）**：
  - **1P×4C 开环 500k msg/s 全读者到齐 `p99.9`**：`455.7 µs` → **`2.12 µs`**（**-99.5%**）；64 MiB 切段尖峰：`1,748 µs` → **`52.3 µs`**（**-97.0%**）。
  - **1P×4C 满速广播**：单条直发 **`12.62M deliv/s`**（`+118%`），`batch=8` 达 **`43.64M deliv/s`**；独立进程 IPC 1P×4C **`13.16M deliv/s`**（E2E `p99.9 = 5.05 µs`）。
  - **4 KiB 原位写入**：**`2,617 MiB/s`**（`+73%`）；历史回放速率 **`4.39 GiB/s`**（18.0M msg/s）。
- **模块化零依赖裁剪**：核心库 `chroniclepulse_core` 仅依赖 Linux POSIX / pthread；可编译期关闭预热器、统计、批量与故障注入，通过全部 10/10 核心回归。

## 快速构建与测试

```bash
# 1. C++20/23 Release 构建（含核心库、测试、基准、示例与 CLI 工具）
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_STANDARD=20
cmake --build build -j$(nproc)

# 2. 运行全部 10 套自动化测试（单元、多段、MPMC、独立进程 IPC、故障注入、压力与资源）
ctest --test-dir build --output-on-failure

# 3. 探测当前 Linux 主机与文件系统能力 / 只读校验队列
./build/cp_probe .
./build/example_single_thread_basic
./build/example_named_replay_demo

# 4. 仅构建最小零外围依赖核心库（F05）
cmake -S . -B build-core-only -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCHRONICLEPULSE_ENABLE_PREHEATER=OFF -DCHRONICLEPULSE_ENABLE_METRICS=OFF \
  -DCHRONICLEPULSE_ENABLE_BATCH=OFF -DCHRONICLEPULSE_ENABLE_FAULT_INJECTION=OFF \
  -DCHRONICLEPULSE_BUILD_TESTS=OFF -DCHRONICLEPULSE_BUILD_BENCHMARKS=OFF \
  -DCHRONICLEPULSE_BUILD_EXAMPLES=OFF -DCHRONICLEPULSE_BUILD_TOOLS=OFF
cmake --build build-core-only
```

> [!TIP]
> 完整接口用法请见 [API 参考](docs/api.md) 与 `examples/` 目录；压测复现命令与单变量优化数据请见 [性能报告](docs/benchmark.md)。

## 两阶段交付

| 阶段 | 状态 | 要回答的问题 | 完成依据 |
| --- | --- | --- | --- |
| **01 · 通用队列（M0–M7）** | **已完成** | 多个写者怎样提交变长记录？订阅者能否独立追尾、回放、断点续读？低延迟优化是否带来真实收益？ | [阶段一验收报告](docs/phase1-report.md)（F01–F05、C01–C03、X01–X03、P01–P02 全通过） |
| **02 · 行情对照（M8）** | 待启动 | 在同一生产负载下，单写多读的 Auto Signal 与 ChroniclePulse 各自能承受多大压力？ | [配对实验协议](docs/comparison.md)（B01–B02，待获准生产画像与对照环境） |

## 文档导航

| 文档 | 内容 |
| --- | --- |
| [规格说明书](docs/spec-v1.md) | 目录布局、二进制格式、状态机、提交点、切段与恢复协议、两写两读手算样例 |
| [API 参考](docs/api.md) | 公开头文件、类型与错误码、所有权与线程安全、CMake 裁剪选项、示例与 CLI 工具 |
| [性能报告](docs/benchmark.md) | P01 基线与 P02 单变量/组合优化完整实测数据、反例取舍与复现命令 |
| [阶段一验收报告](docs/phase1-report.md) | 第一阶段三项总结论、F/C/X/P/B 完整验收矩阵、已知限制与阶段二输入清单 |
| [设计决策 (ADR)](docs/decisions.md) | ADR-001 至 ADR-011 全部架构与低延迟优化权衡依据 |
| [开发计划](docs/plan.md) · [开发进度](docs/progress.md) | M0–M8 里程碑路线与各阶段交接记录 |
| [上游分析](docs/chronicle-queue.md) · [设计提案](docs/design.md) · [验收指南](docs/acceptance.md) · [对比实验](docs/comparison.md) | 原始课题输入与第二阶段对照协议 |
