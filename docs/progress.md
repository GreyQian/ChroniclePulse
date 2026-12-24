# ChroniclePulse 第一阶段开发进度跟踪

[项目首页](../README.md) · [规格说明书](spec-v1.md) · [设计决策](decisions.md) · [开发计划](plan.md) · [验收指南](acceptance.md)

## 当前状态

- **当前分支**：`feature/phase1-queue`
- **基线提交**：`e491705`（`main`）
- **当前里程碑**：**第一阶段（M0–M7）已全部开发、测试、优化并完成验收**（阶段一验收报告见 [phase1-report.md](phase1-report.md)）；第二阶段 **M8（行情负载与 Auto Signal 对照）** 留待后续任务。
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
| M4 · MPMC 广播与跨进程 IPC | 已完成 | C01–C03、X01-a/b/c/d（通过） | `469b481` | 线程 1×1~4×4（TSan 零竞争）、独立多进程 2×2/4×4/混合、慢读者隔离、真实 `SIGKILL` 活恢复与冷启动全过 |
| M5 · 命名消费者与断点续读 | 已完成 | F04、X02（通过） | `9a52889` | 命名独占 `flock`、原子临时文件+`fsync`+`rename` 检查点、显式保存、损坏/错队列/越界检测及 6 个崩溃窗口全过 |
| M6 · 正确性验证与性能基线 | 已完成 | F/C/X + P01（通过） | `6d9ca3f` | 9/9 CTest 分组全过、Valgrind 0 字节泄漏、完整 P01 基线写入 `docs/benchmark.md` 并定位 4 大瓶颈 |
| M7 · 低延迟优化与最终验收 | 已完成 | P02 + F05 + 阶段一报告（通过） | `8bcc3c4`..`c97a005` | 4 项单变量优化 + IPC 预热懒启动/亲和性修复、10/10 CTest（4 矩阵 40/40）、Valgrind 0 泄漏、6 示例 + `cp_inspect`、完整报告交付 |
| M8 · 行情对照（第二阶段） | 未开始 | B01–B02（待验证） | — | 留待后续任务（待真实生产行情画像与 Auto Signal 环境） |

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

### M5 · 命名消费者与断点续读
- **任务与基线**：M5.1–M5.3，起始提交 `469b481`。
- **行为变化**：
  - 实现 `CheckpointStore`（`src/checkpoint/checkpoint_store.hpp/.cpp`）：128 字节带 CRC32C 与 `queue_id` 校验的检查点文件，临时文件写入 + `fsync` + `rename` + 目录 `fsync` 原子替换；打开时在独占锁保护下清理残留 `.ckpt.tmp.*`。
  - 实现命名订阅独占持有（`subscriptions/<name>.lock` 非阻塞排他 `flock`）、首次创建立即持久化起点（含 `Latest` 后直接退出重启可恢复）、显式 `Tailer::checkpoint()`（`~Tailer()` 不隐式保存；活跃 `ReadView` 拒绝保存）、`ResumeOnly`/`CreateNew`/`strict_start_match` 策略与只读/无权限拒绝。
- **验证证据**：
  - `M5_F04_NamedSubscriptions`：命名 A(保存 2)、命名 B(保存 1)、匿名(0 起回放)跨多段独立消费与重启续读；`Latest` 首次订阅立即退出后从切点续读；同名竞争报 `SubscriptionBusy`；权限不足与只读模式报 `PermissionDenied`（绝不降级匿名）；非法名称校验全部通过。
  - `M5_X02_CheckpointCrashRecovery`：跨进程同名互斥与持有者 `SIGKILL` 接管；推进前、推进后未保存（验证 at-least-once 重放）、临时文件半写、`rename` 前、`rename` 后目录同步前、`checkpoint()` 成功后 6 个真实 `SIGKILL` 窗口全部通过；损坏/截断检查点报 `CorruptedCheckpoint`，错 `queue_id` 报 `QueueIdMismatch`，越过队尾报 `OutOfRange`。
  - 全 4 套构建矩阵（Core-only、C++20 ASan+UBSan、C++23 Release、C++20 TSan）8/8 套件零警告全绿。
- **阻塞项**：无。
- **下一步**：进入 M6，补充随机压力/稳定性测试、资源泄漏检查（fd/mmap/Valgrind），构建开环低开销压测与资源采样框架，并在未启用优化基线配置下执行 P01 完整性能基线测试。

### M6 · 正确性验证与性能基线
- **任务与基线**：M6.1–M6.3，起始提交 `9a52889`。
- **行为变化**：
  - 增加 CTest 标签分组（`fast`/`unit`/`integration`/`ipc`/`fault`/`stress`/`resources`）。
  - 新增 `test_m6_stress_and_resources`（3 固定种子随机压力、25 轮 open/roll/close FD/VMA 泄漏检查、F05 核心裁剪与旧段视图跨越切段与队列关闭测试）。
  - 实现开环低开销基准测试工具 `cp_bench` 与独立 IPC 压测进程 `cp_bench_worker`（`CLOCK_MONOTONIC`、0..10s HDR 直方图、无协调遗漏计划延迟、全读者到齐分位数、切段尖峰隔离、`/proc` 资源与 PSS 采样、绑核）。
  - 在 Linux NVMe ext4 上执行完整 P01 未优化基线，原始结果汇总于 [benchmark.md](benchmark.md)。
- **验证证据**：
  - 9/9 CTest 套件在 Core-only、C++20 ASan+UBSan、C++23 Release、C++20 TSan 全绿；Valgrind Memcheck 验证 **0 字节堆泄漏（17,661 allocs == 17,661 frees）**，FD 泄漏 = 0。
  - P01 基线关键指标（64 B，64 MiB 段，5×1M 样本中位数）：线程 1P1C **2.46M msg/s**、1P4C **1.45M pub / 5.78M deliv/s**、IPC 1P1C **3.35M msg/s**、IPC 1P4C **2.91M pub / 11.64M deliv/s**、4P4C IPC **1.63M pub / 6.53M deliv/s**；历史回放 **11.36M msg/s（2,774 MiB/s）**；定位出同步切段 1.6 ms 尖峰、进程内伪共享与 `shared_ptr` 争用、4P 锁竞争 466k 上下文切换 3 大根因瓶颈。
- **阻塞项**：无。
- **下一步**：进入 M7，按单变量逐项实施并评估：M7.1 后台段预热器与预触页、M7.2 Cache-Line 隔离/零拷贝借用读/原位写/热路径消除锁与原子乒乓、M7.3 批量提交与写锁短自旋、M7.4 等待策略对照与完整可裁剪性（F05）、示例与 CLI 工具及第一阶段验收报告。

### M7 · 低延迟优化、可裁剪性与第一阶段最终验收
- **任务与基线**：M7.1–M7.4，起始提交 `6d9ca3f`，代码交付提交 `c97a005`。
- **行为变化**：
  - **M7.1（`8bcc3c4`, `c97a005`）**：实现 `SegmentPreheater`（数据段 + 稀疏索引双预热与预触页、低唤醒 CV、去除冗余索引 `memset`、首次 `create_appender()` 懒启动、自动检测并解绑单核热线程亲和性）。
  - **M7.2（`49492ed`）**：重构 `MetricsCounters` 为 64 B Cache-Line 分片（写者行/罕见行/16 路读者条带）；每 `Tailer` 增设私有 `SegmentPin` 消除跨核 `shared_ptr` 计数乒乓；`Appender` 缓存当前段跳过 `shared_mutex`；`poll_copy` 直读；防幽灵哨兵精简为 8 B 原子清零；移除 `WriteReservation` 堆分配。
  - **M7.3（`c59ef17`）**：`ControlBlockHandle::lock_write()` 增加 64 轮 `_mm_pause() + trylock` 自适应短自旋（完整保留 `PTHREAD_MUTEX_ROBUST` 恢复语义）；完成 `append_batch` 反例与 `b=8 / b=32` 性能对照。
  - **M7.4（`bec20c6`）**：新增 `test_m7_optimizations`（覆盖 M7.1–M7.4 全部反例）、6 个可运行示例（`examples/`）、只读检查与校验工具 `tools/cp_inspect.cpp`、`cp_bench --mode wait_burst` 等待策略长空闲突发对照，并补全 `docs/benchmark.md`、`docs/api.md`、`docs/decisions.md`（ADR-008..011）、`docs/phase1-report.md` 与 `README.md`。
- **验证证据**：
  - 4 套全量测试矩阵（`build-cpp20-asan`、`build-cpp23-rel`、`build-cpp20-tsan`、`build-trimmed-test` F05 裁剪构建）**10/10（40/40）全绿**，零编译警告；`build-core-only` 零外部依赖独立构建通过。
  - Valgrind Memcheck 验证 `test_m7_optimizations`（开启预热器）**0 字节堆泄漏（4,022 allocs == 4,022 frees，0 errors）**。
  - 全部 6 个示例、`cp_probe` 与 `cp_inspect --verify-all` 实跑返回 0。
  - P02 推荐组合相对 P01：1P4C 线程广播 `+118%`（`12.62M deliv/s`，`b=8` 达 `43.64M deliv/s`）；64 MiB 切段尖峰 `-97%`（`1,748 → 52 µs`）；1P4C/4P4C 开环 500k/s 全读者到齐 `p99.9` 分别降至 `2.12 µs` / `2.58 µs`（**-99.5% / -99.8%**）；4P 线程/IPC 上下文切换下降 `99%`；历史回放达 `4.39 GiB/s`；长空闲下 `Hybrid` 比 `BusySpin` 省 **~98% CPU**。
- **阻塞项**：无（第一阶段全部可执行工作已完成）。
- **下一步**：保留分支 `feature/phase1-queue` 待评审；第二阶段 M8 需引入获准的生产行情画像、Auto Signal 环境与业务 SLA 预算后启动。
