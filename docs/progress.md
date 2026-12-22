# ChroniclePulse 第一阶段开发进度跟踪

[项目首页](../README.md) · [规格说明书](spec-v1.md) · [设计决策](decisions.md) · [开发计划](plan.md) · [验收指南](acceptance.md)

## 当前状态

- **当前分支**：`feature/phase1-queue`
- **基线提交**：`e491705`（`main`）
- **当前里程碑**：M4 已完成（C01–C03 与 X01-a/b/c/d 全量通过），即将进入 **M5（命名消费者与断点续读）**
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
| M1 · 工程基础与 Linux 平台验证 | 已完成 | F01（通过） | `1ea94f9` | C++20/23、Core-only、ASan/UBSan、TSan 全过；跨进程异地址原子通信 50k 轮与 `EOWNERDEAD` 实测通过 |
| M2 · 最小单段日志 | 已完成 | F02、X01 发布窗口（通过） | `e379c35` | 单段原子提交、全边界长度、防幽灵记录 X01-b、5 个发布暂停窗口、ASan/UBSan/TSan 全过 |
| M3 · 切段、索引与历史回放 | 已完成 | F03、X03（通过） | `0344d56` | 自动切段、精确边界、可重建稀疏索引、坏索引自动回退、损坏检测、`ENOSPC`/`RLIMIT_FSIZE` 恢复全过 |
| M4 · MPMC 广播与跨进程 IPC | 已完成 | C01–C03、X01-a/b/c/d（通过） | 待提交（本卡） | 线程 1×1~4×4（TSan 零竞争）、独立多进程 2×2/4×4/混合、慢读者隔离、真实 `SIGKILL` 活恢复与冷启动全过 |
| M5 · 命名消费者与断点续读 | 进行中 | F04、X02 | — | 下一步立即执行 |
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

### M2 · 最小单段日志
- **任务与基线**：M2.1–M2.3，起始提交 `1ea94f9`。
- **行为变化**：
  - 实现 `QueueMetaFile`、`SegmentHeader`、`RecordHeader`、`ControlBlock` 二进制格式及溢出安全校验。
  - 实现 `FileMapping`、`Segment`、`ControlBlockHandle`、`FlockGuard`、`Queue`、`Appender`（`append` / `reserve` / `WriteReservation` / `append_batch`）、`Tailer`（`poll` / `poll_copy` / `poll_wait` / `ReadView`）、`WaitStrategy` 与编译期可零开销关闭的 `FaultPoint` 暂停点。
  - 实现唯一 `release/acquire` 提交点与防幽灵记录协议（提交前原子清空下一对齐槽位）。
- **验证证据**：
  - `F02_RecordBoundariesEmptyZeroBytesCrossPageAndMaxLength`：覆盖 0B、1B、7/8/9/15/16/31/32/63/64B、4095/4096/4097/8192B、含零字节、`max_message_size`、`max_message_size + 1`、`SIZE_MAX` 溢出、空队列 `NoData` 与 0B 记录区分、未推进 `ReadView` 重读与 `ActiveView` 冲突检查。
  - `M2_ReadViewLifetimeSurvivesQueueAndTailerClose`：验证关闭 `Queue` 与销毁 `Tailer` 后已借用 `ReadView` 在 ASan 下保持稳定有效。
  - `M2_WriteReservationAbortAndAntiGhostX01b`：在撤销的 256B 预留载荷中植入合法伪造记录头，再用 8B 短记录复用尾槽，验证实时读与冷启动重开均无幽灵记录。
  - `M2_X01_PublishWindowVisibilityBeforeAndAfterCommit`：在 `WriteStart` / `WriteHalfPayload` / `WriteBeforeCommit`（不可见）及 `WriteAfterCommitBeforeHint` / `WriteAfterHintBeforeReturn`（立即可见）5 个暂停点全部验证通过。
  - C++20 Debug ASan+UBSan、C++23 Release、C++20 TSan 与 Core-only 4 套矩阵全部零警告通过。
- **阻塞项**：无。
- **下一步**：进入 M3，实现自动切段、封段链接、可重建稀疏索引（`SparseIndex`）、高效 `seek()` 定位、离线重开尾部恢复及 F03 / X03 存储与损坏故障验收。

### M3 · 切段、索引与历史回放
- **任务与基线**：M3.1–M3.3，起始提交 `e379c35`。
- **行为变化**：
  - 实现自动切段与原子封段协议（先预分配并原子链接 `seg_<next>.cpq`，再 `release` 发布旧段 `kStateSealed`）。
  - 实现无锁可重建的稀疏索引 `SparseIndex`（`indexes/seg_<id>.idx`），`locate_sequence_lockfree` 在锚点校验失败或索引缺失/损坏时自动无缝回退至段头顺扫，支持 `rebuild_index()` / `rebuild_all_indexes()`。
- **验证证据**：
  - `F03_ExactFitAndOffByOneSegmentBoundaries`：64 KiB 小段上验证恰好写满（408 B 剩余放 376 B 载荷）留在本段与差 1 字节（377 B 载荷）触发切段。
  - `F03_MultiSegmentSeekReplayIndexFallbackAndRebuild`：跨 4+ 段变长消息，验证段首、索引锚点及前后相邻点、末尾追新、越界不改游标、删除索引后回放逐字节一致、重建索引后命中率恢复。
  - `F03_ConcurrentSubscribeLatestLandsOnLegalBoundary`：并发写入切段期间多次 `Latest` 订阅落于合法提交边界。
  - `X03_CorruptedIndexCorruptedPayloadCorruptedLengthMissingSegmentOrphans`：覆盖孤立候选段/高段号清理、坏锚点回退、载荷比特翻转、恶意超长字段无越界访问（ASan 验证）、缺失中间段报错。
  - `X03_PreallocFailureNoSpaceAndRecoveryAfterSpaceRestored`：同时验证确定性 `ENOSPC` 注入与 Linux 真实内核 `RLIMIT_FSIZE` (`EFBIG`) 空间耗尽保护历史，恢复后无缝续写。
  - 全 4 套构建矩阵（Core-only、C++20 ASan+UBSan、C++23 Release、C++20 TSan）零警告全绿。
- **阻塞项**：无。
- **下一步**：进入 M4，完成多线程 MPMC 矩阵（C01）、真实独立进程同机 IPC 矩阵（C02）、生产者优先与慢读者隔离（C03）及进程级 `SIGKILL` 写者死亡恢复与切段崩溃注入（X01-a/b/c/d）。

### M4 · MPMC 广播与跨进程 IPC
- **任务与基线**：M4.1–M4.4，起始提交 `0344d56`。
- **行为变化**：
  - 加固多进程并发目录创建与 `EOWNERDEAD` 跨段恢复时稀疏索引补齐逻辑。
  - 实现外部总序/分读者独立核对器 `tests/framework/verifier.hpp`。
  - 实现 `test_m4_mpmc_threads`（C01 1×1/1×4/4×1/4×4 与跨线程 happens-before、C03 无读者/慢读者固定旧段视图隔离）、`m4_ipc_worker` + `test_m4_ipc`（C02 独立可执行进程 2×2、4×4、多进程多线程混合、读者先启动、并发首次打开、晚加入回放与全退出后冷启动重开）及 `x01_fault_worker` + `test_m4_x01_crash`（X01-a/b/c/d 真实 `SIGKILL` 活接管与冷启动全覆盖）。
- **验证证据**：
  - C++20 Debug ASan+UBSan（含全部真实 `SIGKILL` 崩溃测试）：6/6 套件全绿，零内存错误。
  - C++23 Release：6/6 套件全绿（0.56s）。
  - C++20 RelWithDebInfo TSan（`setarch x86_64 -R`）：6/6 套件全绿（1.11s），4×4 MPMC 零数据竞争。
  - X01-c 双重恢复崩溃（修复者在 `RecoveryMidRepair` 再次被 `SIGKILL` 后由第三写者完成接管）及已提交记录损坏触发停写（`CorruptedData`/`LockUnrecoverable`）全部验证通过。
- **阻塞项**：无。
- **下一步**：进入 M5，实现命名订阅独占锁、原子检查点存储、显式 `checkpoint()`、检查点损坏/错队列 ID/越界检测及 F04 / X02 验收。
