# ChroniclePulse 第一阶段开发进度跟踪

[项目首页](../README.md) · [规格说明书](spec-v1.md) · [设计决策](decisions.md) · [开发计划](plan.md) · [验收指南](acceptance.md)

## 当前状态

- **当前分支**：`feature/phase1-queue`
- **基线提交**：`e491705`（`main`）
- **当前里程碑**：M1 已完成（F01 全部通过），即将进入 **M2（最小单段日志）**
- **开发环境**：
  - OS：Ubuntu 22.04.5 LTS，Linux `6.8.0-90-generic` x86_64
  - CPU：12th Gen Intel Core i5-12600KF（6 P-core / 12T: CPU 0..11 @ 4.9 GHz；4 E-core / 4T: CPU 12..15 @ 3.6 GHz，NUMA 1 节点）
  - 内存：31 GiB RAM
  - 存储：NVMe ext4（`/home` 792G 可用），`tmpfs`（`/dev/shm` 15G 可用）
  - 工具链：`g++-12` 12.3.0（支持 C++20/23、ASan/UBSan、TSan 需 `setarch x86_64 -R`），CMake 3.29.6 + Ninja 1.12.0 + CTest 3.29.6（`/opt/clion-2024.2.2/bin/...`），`perf`、`valgrind`、`gdb`

## 里程碑总览

| 里程碑 | 状态 | 对应验收 | 关键提交 | 备注 |
| --- | --- | --- | --- | --- |
| M0 · 规格冻结与设计评审 | 已完成 | 设计走查 | `2e22ec8` | 已冻结 `docs/spec-v1.md` 与 `docs/decisions.md` |
| M1 · 工程基础与 Linux 平台验证 | 已完成 | F01（通过） | 待提交（本卡） | C++20/23、Core-only、ASan/UBSan、TSan 全过；跨进程异地址原子通信 50k 轮与 `EOWNERDEAD` 实测通过 |
| M2 · 最小单段日志 | 进行中 | F02、X01 发布窗口 | — | 下一步立即执行 |
| M3 · 切段、索引与历史回放 | 待开始 | F03、X03 | — | — |
| M4 · MPMC 广播与跨进程 IPC | 待开始 | C01–C03、X01 | — | — |
| M5 · 命名消费者与断点续读 | 待开始 | F04、X02 | — | — |
| M6 · 正确性验证与性能基线 | 待开始 | F/C/X + P01 | — | — |
| M7 · 低延迟优化与最终验收 | 待开始 | P02 + F05 + 全量回归 | — | — |

## 阶段交接记录

### M0 · 规格冻结与设计评审
- **任务与基线**：M0.1–M0.3，起始提交 `e491705`。
- **行为变化**：完成 v1 规格冻结文档 [spec-v1.md](spec-v1.md) 与架构决策记录 [decisions.md](decisions.md)，覆盖目录布局、全部二进制结构、状态机、防幽灵记录协议、切段原子顺序、双 `flock` 控制区生命周期、命名检查点原子替换及五个两写两读手工算例。
- **验证证据**：对照 `docs/design.md`、`docs/plan.md` 与 `docs/acceptance.md` 完成设计走查，所有必选契约均可从规格直接判定合法结果集合。
- **阻塞项**：无。
- **下一步**：进入 M1，搭建 CMake/CTest 工程骨架、公共头文件、`platform_probe` 及 F01 平台与跨进程原子/互斥量探针测试。

### M1 · 工程基础与 Linux 平台验证
- **任务与基线**：M1.1–M1.3，起始提交 `2e22ec8`。
- **行为变化**：
  - 建立 `CMakeLists.txt`、`include/chroniclepulse/`、`src/`、`tests/`、`tools/` 与 `.github/workflows/ci.yml`。
  - 实现 `Result<T>`、`Status`、`ErrorCode`、硬件/软件双路 CRC32C、Linux 文件系统魔数分类与 `probe_platform()`、工具 `cp_probe` 及独立多进程测试 `f01_probe_worker` + `test_f01_platform`。
- **验证证据**：
  - `build-core-only`（C++20 Release，关闭所有可选模块与测试）：构建通过，零警告。
  - `build-cpp20-asan`（C++20 Debug + ASan/UBSan）：`F01_PlatformAndIPC` 6/6 用例通过（0.03s）。
  - `build-cpp23-rel`（C++23 Release）：`F01_PlatformAndIPC` 6/6 用例通过（0.01s）。
  - `build-cpp20-tsan`（C++20 RelWithDebInfo + TSan，`setarch x86_64 -R`）：`F01_PlatformAndIPC` 6/6 用例通过（0.03s）。
  - `cp_probe .`（ext4）与 `cp_probe /dev/shm`（tmpfs）均返回 `overall_supported=YES`，SSE4.2 CRC32C 硬件加速可用。
- **阻塞项**：无。
- **下一步**：进入 M2，实现单段文件映射、记录二进制编码、原子提交协议、测试暂停点（X01 发布窗口）、`Queue` / `Appender` / `Tailer` / `ReadView` / `WriteReservation` 核心骨架及 F02 验收。
