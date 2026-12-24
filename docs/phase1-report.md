# ChroniclePulse 第一阶段验收报告（M0–M7）

[项目首页](../README.md) · [规格说明书](spec-v1.md) · [API 参考](api.md) · [性能报告](benchmark.md) · [设计决策](decisions.md) · [验收指南](acceptance.md)

---

## 1. 第一阶段三项总结论

严格按照 [验收指南](acceptance.md) 第 6 节要求，对第一阶段（通用队列核心 M0–M7）分别给出三项独立结论：

| 评审维度 | 结论 | 判定依据 |
| --- | --- | --- |
| **1. 必需语义是否通过** | **通过** | F01–F05、C01–C03、X01-a/b/c/d、X02、X03 全部自动化用例及反例均在 C++20 Debug (ASan+UBSan)、C++23 Release、C++20 RelWithDebInfo (TSan) 与 F05 裁剪构建 4 套矩阵中 **10/10（40/40）全绿**；Valgrind 确认 **0 字节堆泄漏**；6 个示例与 `cp_probe` / `cp_inspect --verify-all` 全部实跑通过。 |
| **2. 性能测量是否有效** | **通过** | 开环无协调遗漏延迟、全读者到齐分位数、仪器开销（`29.97 ns/op`，`over=0`）、P01 未优化基线与 P02 单变量/组合对照均在真实 Linux 6.8 NVMe ext4 上使用独立重复（5×1M 样本，报告中位数与 `[min..max]`）完成采集，全部轮次完成率 **100.00%**、校验错误 **0**、序号错误 **0**，并记录了全部反例与样本规模局限。 |
| **3. 生产预算是否满足** | **待验证** | 第一阶段采用通用二进制合成负载。真实的生产行情消息分布、并发订阅拓扑、业务时延/吞吐 SLA 门槛以及 Auto Signal 对照环境尚未提供，须在第二阶段（M8：B01–B02）齐备后完成配对实测与生产预算签收。 |

---

## 2. 测试环境与交付基线

- **Git 分支与交付基线**：分支 `feature/phase1-queue`（自 `main@e491705` 分出，核心优化与测试已固化至提交 `c97a005`）
- **操作系统与内核**：Ubuntu 22.04.5 LTS，Linux `6.8.0-90-generic` x86_64
- **处理器与内存**：12th Gen Intel Core i5-12600KF（6 P-core / 12T + 4 E-core / 4T，NUMA 1 节点，支持 SSE4.2 硬件 CRC32C），31 GiB RAM
- **存储介质**：NVMe SSD `ext4`（`/tmp` 与工作区同盘），`tmpfs`（`/dev/shm`）
- **编译器与构建矩阵**：`g++-12` 12.3.0，CMake 3.29.6 + Ninja 1.12.0 + CTest 3.29.6，Valgind 3.18.1
  1. `build-core-only`：C++20 Release，关闭 Preheater/Metrics/Batch/FaultInjection/Tests/Benchmarks/Examples/Tools（纯核心库 `libchroniclepulse_core.a`）
  2. `build-cpp20-asan`：C++20 Debug，`-fsanitize=address,undefined`，`FAULT_INJECTION=ON`
  3. `build-cpp23-rel`：C++23 Release，`FAULT_INJECTION=OFF`
  4. `build-cpp20-tsan`：C++20 RelWithDebInfo，`-fsanitize=thread`（经 `setarch x86_64 -R` 运行），`FAULT_INJECTION=OFF`
  5. `build-trimmed-test`：C++20 Release，Preheater/Metrics/Batch/FaultInjection 全关 + `BUILD_TESTS=ON`（F05 完整裁剪回归）
  6. `build-bench`：C++20 Release，`-O3 -march=native -DNDEBUG`，`FAULT_INJECTION=OFF`，无 Sanitizer

---

## 3. 完整验收矩阵（F / C / X / P / B）

| 编号 | 验收项 | 结论 | 构建与测试证据 | 复现命令 / 提交 |
| --- | --- | --- | --- | --- |
| **F01** | 平台探测、C++20/23 构建、异地址原子通信与非法配置拒绝 | **通过** | Core-only、C++20 ASan、C++23 Rel、C++20 TSan 全部零警告通过；独立子进程 `f01_probe_worker` 异虚拟地址 `std::atomic_ref<uint64_t>` 50,000 轮与 `SIGKILL` `EOWNERDEAD` 通过；拒绝 NFS/CIFS/FUSE、版本不兼容、只读权限错误且不改写磁盘 | `ctest -R F01_PlatformAndIPC`、`./build-cpp23-rel/cp_probe .`（`1ea94f9`） |
| **F02** | 记录长度边界、空消息、溢出、视图放弃与重读 | **通过** | 覆盖 0B、1B、7/8/9/15/16/31/32/63/64B、4095/4096/4097/8192B、含 `\0`、最大长度与 `+1`、`SIZE_MAX` 溢出、空队列 `NoData` 与 0B 区分、`ReadView` 放弃重读与 `ActiveView` 冲突 | `ctest -R M2_F02_SingleSegmentAndPublishWindow`（`e379c35`） |
| **F03** | 多段切换边界、定位、并发 `Latest` 与索引重建 | **通过** | 64 KiB 小段验证恰好放下（376 B）与差 1 字节（377 B）切段；跨 4+ 段 `Earliest`/`AtSequence`/`Latest`/段首/锚点/相邻点/越界不改游标；删索引自动回退顺扫与 `rebuild_all_indexes()` 后逐字节一致 | `ctest -R M3_F03_X03_SegmentsIndexAndStorageFaults`（`0344d56`） |
| **F04** | 命名订阅独占、显式保存、断点续读与权限拒绝 | **通过** | 命名 A(存 2)、命名 B(存 1)、匿名(从 0 回放) 跨多段重启各自准确续读；首次 `Latest` 立即退出重启恢复；同名跨线程/跨进程争用报 `SubscriptionBusy`；`ResumeOnly`/`CreateNew`/`strict_start_match`、只读与无权限报 `PermissionDenied`（绝不降级匿名） | `ctest -R M5_F04_NamedSubscriptions`（`9a52889`） |
| **F05** | 裁剪独立构建、旧视图跨段/关句柄存活与公开导出接口 | **通过** | `build-core-only` 零外围依赖编出 `libchroniclepulse_core.a`；`build-trimmed-test`（关 Preheater/Metrics/Batch/FaultInjection）**10/10 CTest 全绿**；旧段 `ReadView` 跨越 3+ 次切段与 `Queue::close()` 仍稳定可读；`example_forwarder_export_demo` 仅用公开接口导出 `(queue_id, seq, bytes)` | `ctest --test-dir build-trimmed-test`、`./build-cpp23-rel/example_forwarder_export_demo`（`6d9ca3f`, `bec20c6`） |
| **C01** | 单进程多线程 MPMC（1×1、1×4、4×1、4×4）与 happens-before | **通过** | 独立核对器逐读者校验 0 缺失/0 重复/0 乱序/0 字节偏差；跨线程屏障确认已返回写入严格先于后续写入；TSan 下 4×4 零数据竞争 | `ctest -R M4_C01_C03_MultiThreadMPMC`（`469b481`） |
| **C02** | 独立可执行进程同机 IPC（2×2、4×4、混合多线程、全退出重开） | **通过** | 独立子进程 `m4_ipc_worker` 验证并发首次打开单次初始化、读先启、写先启、晚加入从头回放及全退出冷启动重开后续写无断档 | `ctest -R M4_C02_CrossProcessIPC`（`469b481`） |
| **C03** | 生产者优先与慢读者隔离 | **通过** | 无读者先写 500 条跨多段；慢读者固定旧段 0 视图期间写者与快读者连续推进 10+ 段完成 2,500 条，慢读者恢复后读全完整历史且旧视图无损 | `ctest -R M4_C01_C03_MultiThreadMPMC`（`469b481`） |
| **X01-a** | 写者未发布前崩溃与显式撤销 | **通过** | 在 `WriteStart` / `WriteHalfPayload` / `WriteBeforeCommit` 真实 `SIGKILL` 及 `WriteReservation::abort()`，验证读者只见完整前缀，活接管与冷启动均从预期序号续写 | `ctest -R M4_X01_RealProcessCrashRecovery`（`469b481`） |
| **X01-b** | 尾槽重用防幽灵记录 | **通过** | 长记录载荷植入伪造合法 `Committed` 头后撤销/崩溃，再以短记录复用尾槽，实时读与冷启动均仅见新短记录、零幽灵记录 | `M2_WriteReservationAbortAndAntiGhostX01b` + `M4_X01`（`e379c35`, `469b481`） |
| **X01-c** | 已发布后崩溃、双重恢复崩溃与不可修复停写 | **通过** | 在 `WriteAfterCommitBeforeHint` / `WriteAfterHintBeforeReturn` 及修复者 `RecoveryMidRepair` 再次 `SIGKILL` 均验证已发布项恰好保留 1 次；已提交数据被破坏时正确触发停写（`CorruptedData`/`LockUnrecoverable`） | `ctest -R M4_X01_RealProcessCrashRecovery`（`469b481`） |
| **X01-d** | 切段各时间点崩溃与预热器竞争/退出 | **通过** | 在 `RollAfterCandCreated` / `RollAfterNewSegLinked` / `RollAfterOldSealed` / `RollAfterFirstNewRecord` 真实 `SIGKILL` 验证最多 1 条已发布段链、孤立段不入历史；`M7_1` 验证多写预热竞争与异常退出 | `M4_X01` + `M7_OptimizationsAndCounterExamples`（`469b481`, `bec20c6`） |
| **X02** | 读者与检查点 6 窗口真实 `SIGKILL` 与损坏检测 | **通过** | 推进前、推进未保存（重放）、临时文件半写、`rename` 前、`rename` 后同步前、保存后 6 窗口全过；截断/损坏报 `CorruptedCheckpoint`，错 `queue_id` 报 `QueueIdMismatch`，越界报 `OutOfRange` | `ctest -R M5_X02_CheckpointCrashRecovery`（`9a52889`） |
| **X03** | 存储故障（损坏索引/载荷/长度/缺段/空间不足） | **通过** | 坏索引自动回退且可重建；坏载荷与恶意超长字段报 `CorruptedData`（ASan 零越界）；缺段报 `MissingSegment`；确定性 `ENOSPC` + 真实内核 `RLIMIT_FSIZE` (`EFBIG`) 保留历史且恢复空间后续写成功 | `ctest -R M3_F03_X03_SegmentsIndexAndStorageFaults`（`0344d56`） |
| **P01** | 未优化性能与资源基线 | **通过** | 实测线程/IPC 容量、500k/s 开环延迟、载荷扫描、回放追平、72 切段资源稳定性；25 轮 open/roll/close 0 FD 泄漏；Valgrind 0 字节堆泄漏（17,661/17,661） | [benchmark.md](benchmark.md) 第 2–3 节（`6d9ca3f`） |
| **P02** | 单变量低延迟优化对照与组合复测 | **通过** | 逐项验证 M7.1 后台双预热、M7.2 去伪共享/`SegmentPin`/借用读/原位写、M7.3 自适应短自旋/批写、M7.4 等待策略对照及全部反例测试；Valgrind 0 字节堆泄漏（4,022/4,022） | [benchmark.md](benchmark.md) 第 4–5 节（`8bcc3c4`..`c97a005`） |
| **B01–B02** | 生产行情画像与 Auto Signal 配对对照实验 | **待验证** | 属于第二阶段（M8），待提供获准的生产负载画像、Auto Signal 对照环境与业务 SLA 预算后按 `docs/comparison.md` 执行 | [comparison.md](comparison.md)（未进入 M8） |

---

## 4. P01 → P02 性能与资源优化核心摘要

完整单变量数据、范围与反例分析见 [benchmark.md](benchmark.md)。以下摘录关键前后对比（5×1M 样本中位数，NVMe ext4，`crc=on`）：

| 关键场景 | P01 未优化基线 | P02 推荐组合（`c97a005`） | 改善倍数 / 幅度 |
| --- | --- | --- | --- |
| 1P×4C 满速广播（线程，64 B，`b=1`） | 1.45M pub / 5.78M deliv/s | **3.15M pub / 12.62M deliv/s** | **+118.2%**（CPU **-55%**） |
| 1P×4C 满速批写广播（线程，64 B，`b=8`） | 1.45M pub / 5.78M deliv/s | **10.91M pub / 43.64M deliv/s** | **7.5×** |
| 4P×4C 满速广播（线程，64 B，`b=1`） | 1.33M pub / 5.31M deliv/s，542k ctx | **2.34M pub / 9.34M deliv/s**，**1.2k ctx** | **+75.8%**，ctx **-99.8%** |
| 1P×1C / 1P×4C / 4P×4C 独立进程 IPC（64 B） | 3.35M / 11.64M / 6.53M deliv/s | **3.80M / 13.16M / 7.75M deliv/s** | **+13% ~ +19%**，4P4C E2E p99.9 **-53.8%**（`16.1 µs`） |
| 64 MiB 切段发布尖峰 p99.9（1P4C 开环 500k/s） | 1,748.48 µs | **52.27 µs** | **-97.0%（33.5×）** |
| 1P×4C 开环 500k/s 全读者到齐 p99.9 | 455.68 µs | **2.12 µs** | **-99.5%（215×）** |
| 4P×4C 开环 500k/s 全读者到齐 p99.9 | 1,429.50 µs | **2.58 µs** | **-99.8%（554×）** |
| 4 KiB 大载荷吞吐（1P1C，`inplace + borrowed + preheat`） | 387.2k/s（1,512 MiB/s） | **670.0k/s（2,617 MiB/s）** | **+73.0%**，E2E p50 **-40%**（`1.44 µs`） |
| 历史回放速度 / 125k 慢读者追平 / 健康读者 p99.9 | 2.77 GiB/s / 10.98 ms / 158.2 µs | **4.39 GiB/s / 7.12 ms / 2.76 µs** | **+58.4%** / **-35.2%** / **-98.3%** |
| 长空闲突发（100×10 / 10 ms 间隔）`Hybrid` vs `BusySpin` | 1.01 CPU-s（占满 1 核） | **0.02 CPU-s**（首条唤醒 `13.3 µs`，后续 `2.8 µs`） | **节省 ~98% 空闲 CPU** |

---

## 5. 最终并发与恢复机制总结

1. **写入全序与唯一提交点**：多写者（线程与独立进程）通过 `runtime/control.shm` 中的 `PTHREAD_PROCESS_SHARED` + `PTHREAD_MUTEX_ROBUST` 串行化尾部写入（叠加 64 轮用户态 `_mm_pause() + trylock` 自适应短自旋）。载荷校验与硬件 SSE4.2 CRC32C 在锁外提前完成；锁内先写载荷与头，再原子清空下一对齐槽位 `state_word = Empty`（防幽灵记录），最后以 `std::atomic_ref<uint64_t>::store(..., memory_order_release)` 发布唯一 `kStateCommitted` 提交点。
2. **无锁多读者与视图寿命**：读者完全无锁，以 `memory_order_acquire` 观察 `state_word`；通过线程私有 `SegmentPin` 持有段映射，消除跨核 `shared_ptr` 原子计数争用，并保证已借出的 `ReadView` 跨越切段与队列关闭依然有效。
3. **权威段链与双 `flock` 控制区生命周期**：仅以 `seg_0` 出发沿已发布 `kStateSealed` 链接的段链为权威历史，未链接的预热/崩溃候选段在重开时被安全忽略与清理。通过 `locks/init.lock`（排他串行打开）与 `locks/alive.lock`（活跃参与者共享持有）严格区分活跃接管与全退出冷启动重建。
4. **崩溃接管与命名检查点**：持锁写者 `SIGKILL` 后下一写者收到 `EOWNERDEAD`，由权威段链重建尾槽、验证已提交记录与补齐索引后 `pthread_mutex_consistent()`；不可修复损坏直接停写。命名订阅通过 `<name>.lock` 排他 `flock` 保证同机单持有者，检查点采用 `128 B`（含 `queue_id` + CRC32C）临时文件 + `fsync` + 原子 `rename` + 目录 `fsync` 替换，且仅通过显式 `Tailer::checkpoint()` 提交。

---

## 6. 已知限制、耐久边界与阶段二前置输入

### 6.1 已知限制与不承诺范围

- **平台限制**：仅支持 64 位小端 Linux 本地 POSIX 文件系统（`ext4`/`xfs`/`btrfs`/`tmpfs`）；明确拒绝 NFS/CIFS/FUSE 等远程文件系统。
- **断电耐久边界**：默认 `SyncMode::None` 保障的是**进程崩溃与重启可恢复**（依托 Linux 页缓存一致性），**不承诺宿主机整机断电零丢失**；如业务要求断电耐久，需启用 `SyncMode::FsyncSegment` / `SyncMode::FsyncEveryRecord` 并另行开展可控掉电实验验证。
- **保留与清理策略**：默认保留全部历史段文件以支持随时回放，不提供自动删除/覆盖旧段机制；磁盘空间不足时返回 `ErrorCode::NoSpace` 并完整保护已提交历史。
- **跨机传输边界**：第一阶段核心库不包含网络/跨机共识能力；外围可通过公共 `Tailer` 导出 `(queue_id, sequence, bytes)`（参见 `examples/forwarder_export_demo.cpp`）构建独立转发器。
- **测量局限**：稳态测试采用 `5×1M` 独立重复而非单轮 120 s 长稳态压测；测试在通用桌面/工作站内核（非 `isolcpus` / RT 内核）上进行，个别轮次可见毫秒级 OS 调度或 `ext4` 回写偶发尖峰。

### 6.2 进入第二阶段（M8）所需外部输入

1. 经批准的生产行情消息样本或统计画像（载荷长度分布、通道/标的数、平稳与微突发速率曲线）。
2. Auto Signal 目标版本的部署环境、多共享内存文件布局说明与交付/慢读者语义确认。
3. 业务方签收的吞吐、端到端尾延迟（p99 / p99.9）与资源预算门槛。
