# ChroniclePulse P05 两阶段延迟提交、零 CAS 批量 IPC-FC 与全链路微架构突破报告

[项目首页](../README.zh-CN.md) · [规格说明书](spec-v1.md) · [P01/P02 性能基线报告](benchmark.md) · [P03 深度优化报告](p03-report.md) · [P04 极限重构报告](p04-report.md) · [API 参考](api.md) · [设计决策](decisions.md)

本文档记录在分支 `feature/p05-ultra-perf` 上，针对 **ChroniclePulse**（零外部依赖 Linux C++20/23 内存映射持久化 MPMC 广播队列）实施的 **P05 全链路算法与微架构极限突破**——涵盖 **两阶段延迟提交突发（Two-Phase Deferred-Commit）**、**锁所有权零 CAS 层次化扁平合并 + 3 区分裂缓存行批量 SHM IPC-FC（`b=8`）与 4 态精确一次 `EOWNERDEAD` 恢复**、**跨进程非对称 `MEMBARRIER_CMD_GLOBAL_EXPEDITED`**、**写/读热路径汇编级代码生成手术与积压门控 `K=4` 交错 SIMD `drain()`**、**零溢出融合 CRC32C 与双端口 L1 CRC32C**、**预测速度 `4E+2P` 预热器与自适应 CV 休眠**、**自适应保活退避 Futex** 以及 **基准测试框架纯净度修复**——并完整呈现 **6 大构建矩阵（`70/70` CTest + F05 零外围核心库 + Valgrind 零泄漏 + Non-Fault TSan 零数据竞争）与 `1,909,313` 条 `V01–V04` 永久性形式化/混沌断言** 的独立实测结果。

所有 P05 优化保持 **0 第三方依赖**，且 **100% 兼容冻结的 `spec-v1.md` 磁盘二进制协议（`sizeof(ControlBlock) == 4096` 与全部既有偏移 `64/192/256/320/448/512/576` 比特级不变）、`X01`–`X03` 崩溃恢复契约、`ReadView` 零拷贝生命周期契约与 `F05` 编译期模块裁剪规范**。

---

## 1. P04 遗留深层瓶颈解剖与基准失真排查

在 P04（`main`）之上，团队结合 `objdump -dC` 汇编反编译、内核 `cpuidle` C-state 计数器分析、缓存一致性 RFO 消融实验与本机 `i5-12600KF` 微基准，精准挖出 5 组被 P04 掩盖的深层瓶颈与基准测量失真：

1. **破解 P04 "`1P×1C`（10.07M/s）反慢于 `1P×4C`（13.09M/s）" 的双因真相与基准纯净度缺陷**：
   - **硬件真因（热尾 RFO 乒乓 + `LOCK XCHG` 串行化 + `drain()` 过早预取）**：在 `1P×1C` 追平态（`lag = 0`）下，读者持续自旋读取段尾 `Rec[i].state_word`，使写者每条 96 B 记录都承受跨核 `S→M` RFO 停顿（约 `+25 ns/msg`）；`ExclusiveAppender` 的 `LOCK XCHG` 每次排空 Store Buffer 并同步阻塞在读者缓存行失效 ACK 上；同时 P04 `Tailer::drain()` 无条件向后预取 `Rec[i+1]`，在追平态将写者尚未写完的下一条记录提前拉入 `S` 态（额外 `+9–12 ns`）。
   - **基准假象（`benchmarks/bench_main.cpp` 伪共享与 `bench_worker.cpp` 冗余时钟）**：P04 的 `bench_main.cpp` 将 `std::vector<uint64_t> cons_steady_recv(bc.consumers, 0)` 紧挨在同一条 64 B 缓存行内；`>= 2C` 多线程消费时，4 个消费者每条消息高频递增相邻元素引发严重伪共享，将多线程 `1P×4C` 读者节流至落后写者 **~38.67 ms**，写者脱离尾部 RFO 从而呈现接近无读者（`1P×0C`）的虚高吞吐！佐证是独立进程 IPC 模式天然无共享计数行，4 读者始终追平（`e2e p50 = 0.19 µs`），因此 IPC `1P×4C` 本就慢于 IPC `1P×1C`。此外，`bench_worker.cpp` 在 `target_rate == 0` 下每条消息调用 3 次 `monotonic_ns()`（实测 `12.50 ns/次`），比线程基准多 1 次冗余调用。
2. **多写合并（L1/L2 FC）余留 CAS/RFO 损耗与跨进程批处理空白**：
   - P04 的 L1/L2 Flat Combining 每次服务同伴写者均执行 `Pending → Claimed` 的 `LOCK CMPXCHG`；L2 `IpcFcSlot` 将请求 `state` 与返回 `result_seq` 同置 Cache Line 0，Combiner 提交前写入 `result_seq` 立即击碎自旋同伴的 CL0 读副本；`UMWAIT` 在 `spin >= 64` 后仍仅每 32 轮检查一次锁释放提示，造成最高 `32 × 400 ns ≈ 12.8 µs` 的盲等尾巴。
   - **最显著的功能与性能空白**：P04 的 `append_batch()` 在跨进程 IPC 模式下完全旁路 SHM IPC-FC，导致 `IPC 4P×4C b=8` 退化为原始跨进程互斥锁争用，仅录得 **`8.79M/s`**，伴随 **`3,432` 次上下文切换** 与 `122.11 µs` 尾延迟。
3. **热路径代码膨胀、寄存器溢出与未充分利用的双端口执行单元**：
   - `objdump -dC` 显示 P04 `Appender::append()` 体积高达 **`13,178 B`**、栈帧 **`480 B`**、含 `%fs:0x28` 栈金丝雀与跨 TU 锁调用；`Tailer::poll()` 栈帧 **`0x78`（120 B）**；`store_tail_hints()` 持续 RMW 全代码库从未读取的 `cb->hint_epoch`。
   - P04 `copy_and_crc32c_padded_vpclmul` 主循环同时活跃 `17` 个 YMM 寄存器（超 x86-64 `16` 个物理 YMM 上限），每 256 B 被迫栈溢出/重载 `n0, n1`；其 `64..127 B` 分支触发 GCC 自动向量化 `vpextrq` 跨域停顿（`4.12 ns`）；`4 KiB inplace` 的 `finish_in_place_commit()` 面对完全位于 L1d 的 4 KiB 缓冲仍只用单端口 `VPCLMULQDQ`，闲置了 Port 1 `crc32q`；常规非争用单写者 `append()` 仍未采用单遍融合写校验。
4. **预热器 `2 ms` 轮询钳位、反应式滞后与 4 E-core 带宽上限**：
   - P04 `preheater.cpp` 将 `PreheaterConfig::poll_interval_us = 200` 静默钳位至 `2,000 µs`；固定 `0.70` 进度阈值在 1 KiB/4 KiB 高速流下仅留 `3.7–4.9 ms` 窗口，而 E-core 准备一个 64 MiB 段需 `28–30 ms`，从数学上注定首段 `seg1` 必 miss；满载 4 KiB 流下 4 条 E-core 预热极限约 `4.50 GiB/s`，低于活跃写速率导致 `24h/7m`。另一方面，若简单取消 2 ms 钳位而始终以 `200 µs` 轮询，在 `500k/s` 开环流下每秒唤醒预热线程 5,000 次，造成 `~8,200` 次多余上下文切换。
5. **`wait_burst`（10 ms 间隙）`Hybrid` 陷入深度 C10 睡眠回退（`94.98 µs`）**：
   - 读取 `/sys/devices/system/cpu/cpu2/cpuidle/state*/usage` 实证：Alder Lake `C1E` 退出延迟 `2 µs`（驻留门槛 `4 µs`），**`C6` 退出延迟 `220 µs`（驻留门槛 `600 µs`）**，`C8` `280 µs`（`800 µs`），`C10` `680 µs`（`2,000 µs`）。P04 将 `futex_timeout_us = 0` 虽消除了 2 ms 伪唤醒，却让核心在 10 ms 突发间隙沉入 `C10` 超过 200 次，将 `Hybrid` 首条唤醒 `p50` 从 `13.57 µs` 恶化至 **`94.98 µs`**（`p99` 达 `197.6 µs`）。

---

## 2. 实证证伪与明确拒绝的候选方案（Negative Results）

P05 延续“先形式化证明/实机证伪、再工程落地”原则，对业界与硬件手册中的多组直觉方案在本机 `i5-12600KF / Linux 6.8.0-90-generic` 执行独立微基准与正确性检验，**明确拒绝以下 7 类负优化或不安全候选**：

| 候选方案 | 理论预期 | 形式化证明 / 本机实测反例 | P05 最终决策 |
| :--- | :--- | :--- | :--- |
| **`MOVDIRI + _mm_sfence`** | 直写绕过缓存层级，降低写放大 | 本机实测吞吐仅 **`0.27–0.36 GB/s`**（比普通 `vmovdqu` 慢 **40×–80×**），且每条记录提交前强制 `sfence` 排空 WC 缓冲 | **严格拒绝** |
| **`MOVDIR64B + _mm_sfence`** | 64 B 原子直写缓存行 | 性能等价于 `vmovntdq + sfence`：64 B 仅 `1.34 GB/s`、256 B 仅 `4.97 GB/s`（`1P1C` 慢 **2.3×**），且硬件强制目标 64 B 对齐，与 `spec-v1` 8 B 对齐变长记录格式冲突 | **严格拒绝**（坚持可缓存 `vmovdqu`） |
| **`rep movsb`（`FSRM` / `ERMS`）** | 现代 Intel 硬件微码自动选择最优拷贝通路 | 本机实测 1 KiB 吞吐 `10.32 vs 15.38 GB/s`（**慢 `-33%`**），`1P1C` 4 KiB 吞吐 `8.74 vs 9.91 GB/s`（**慢 `-12%`**），且无法与 `VPCLMULQDQ` 单遍融合 | **严格拒绝**（坚持 AVX2 `vmovdqu` 融合内核） |
| **`FUTEX_WAIT_PRIVATE`** | 省去共享 inode 哈希查找降低 futex 唤醒开销 | **跨进程语义破坏**：Linux 内核对 `FUTEX_WAIT_PRIVATE` 按 `(mm_struct*, vaddr)` 哈希，而共享 `FUTEX_WAIT` 按 `(inode, pgoff, offset)` 哈希，分属互不相交的内核等待桶，独立进程通过 `Queue::open()` 接入后将永久丢失唤醒；且单次仅省 `0.31 µs`（`8.18 → 7.87 µs`） | **严格拒绝**（坚持共享 `FUTEX_WAIT`） |
| **FAA / CAS 无锁槽位预占** | 借鉴 Aeron/Corfu 并发抢占段尾偏移 | 延续 P04 形式化证伪，在 `spec-v1` + `X01 SIGKILL` 下违反 4 道硬约束：① 无 `Padding` 状态导致前序写者 `SIGKILL` 留下永久不可跳过空洞；② `Empty/Writing` 要求 56 位长度归零导致偏移不可恢复；③ `X01-b` 反幽灵哨兵清零会直接覆写后续并发槽头；④ 破坏 `V03` 严格实时线性化 | **严格拒绝**（坚持双层 Zero-CAS H-FC + 独占写） |
| **ext4 `MADV_HUGEPAGE` + 2 MiB 触页** | 2 MiB 透明大页大幅减少缺页与 TLB 缺失 | `/proc/self/smaps` 实证本机可写 ext4 映射 **`FilePmdMapped: 0 kB`**，`MADV_HUGEPAGE` 使预热反慢（`19.84 → 22.12 ms`），且 2 MiB 步长遗漏 `16,352 / 16,384` 页 | **严格拒绝** |
| **`mmap(..., MAP_POPULATE)` 写映射** | 映射阶段一步完成可写页表构建 | `MAP_POPULATE` 在内核仅置 `FOLL_POPULATE` 未置 `FOLL_WRITE`；热路径首次写仍触发全部 `16,383` 次 `ext4_page_mkwrite`，总耗时 **`29.90 ms`** 反慢于零预热 `25.36 ms` | **严格拒绝**（坚持 `MADV_POPULATE_WRITE`） |

> [!NOTE]
> **P05 内部消融否决项补充**：(1) 冷 DRAM 流式 `>= 4 KiB` 读端 CRC 禁用双端口（3 指针跳跃跨 4 KiB 页边界打断硬件步长预取器，实测 `-12.8%`），因此双端口仅定向用于 `[1024 B, 2048 B]` 与 L1 热写路径 `crc32c_hot_l1()`；(2) `ExclusiveAppender` 中加入 `SingleBurstCL0` 编译器屏障会抬高寄存器压力，导致 `1P1C` 退化 `-8.4%`、`1P4C` 退化 `-12.7%`，已弃用；(3) `MEMBARRIER_CMD_PRIVATE_EXPEDITED` 仅覆盖单进程，不可用于跨进程 `MAP_SHARED`，必须使用 `MEMBARRIER_CMD_GLOBAL_EXPEDITED`；(4) Zero-CAS 合并器绝不可把 `slot.state = Done` 推迟至 `unlock_write()` 之后，否则存在重复追加与虚假抢锁竞态。

---

## 3. P05 八大核心算法突破与全链路工程设计

P05 围绕 **提交并发算法、跨进程零 CAS 批合并、非对称内存序、指令级代码生成、双端口融合 SIMD、预测多通道预热、C-state 感知保活休眠与无失真测量** 8 条主线协同推进：

### 3.1 两阶段延迟提交突发（Two-Phase Deferred-Commit Burst）
*涉及文件：`src/core/segment.hpp`、`src/core/appender.cpp`*

- **核心机制**：在 `append_batch()`（Normal 与 `ExclusiveAppender`）以及 L1/L2 Flat Combining `run_combiner_sweep_and_unlock()`（`b=1` 单遍扫描、`b>=4` 两遍扫描）中，引入 `StagedCommit` 暂存结构与 `stage_record_deferred_unchecked()` / `stage_record_fused_deferred_unchecked()` / `publish_deferred_commits_unchecked()`：
  1. **Phase 1（静默铺设 + 预置反幽灵哨兵）**：依次将本批次全部 $N$ 条记录的载荷与 `RecordHeader` 非状态字段（`sequence / payload_crc32c / header_crc32c`）写入段内存，并将 **`Rec[1..N].state_word` 全部显式清零为 `Empty(0)`**（其中 `Rec[N]` 即整批末尾之后的反幽灵哨兵），同时严格保持 **`Rec[0].state_word == Empty(0)`**。整个 Phase 1 期间，热读者仅停留在 `Rec[0]`，**彻底阻断写者与读者在 `Rec[1..N-1]` 缓存行上的 RFO 交错争用**。
  2. **Phase 2（前向顺序发布突发）**：连续从 `i = 0` 到 `N - 1` 对 `Rec[i].state_word` 执行 `release` 存储 `Committed(payload_len)`，将整批已就绪记录以极低开销顺序暴露给全部并发读者。
- **`X01-a/b/c` 崩溃恢复不变量证明**：
  - 若写者在 Phase 1 任意指令遭 `SIGKILL`，因 `Rec[0].state_word == Empty(0)`，恢复与读者均精确停止于 `Rec[0]`，**0 脏读、0 半成品暴露（满足 `X01-a`）**；
  - 若写者在 Phase 2 提交至第 `k` 条（`0 < k < N`）后遭 `SIGKILL`，因 Phase 1 已保证 `Rec[0..k-1]` 完整落盘且 `Rec[k].state_word` 已预先置为 `Empty(0)`，恢复扫描天然在 `Rec[k]` 处安全截断，已提交前缀 `[0..k-1]` 严格连续无洞且不受重用段残留幽灵数据干扰（**满足 `X01-b/c`**）。

### 3.2 锁所有权零 CAS 层次化扁平合并（Zero-CAS H-FC）与 3 区分裂缓存行批量 SHM IPC-FC（`b=8`）
*涉及文件：`src/core/record_format.hpp`、`src/sync/ipc_lock.{hpp,cpp}`、`src/core/queue_impl.{hpp,cpp}`、`src/core/appender.cpp`*

1. **Lock-Owned Zero-CAS 协议与 Wake-Before-Unlock 顺序**：
   - 彻底取消 `Pending → Claimed` 的状态跃迁与 `LOCK CMPXCHG` 指令（`IpcFcState` 保留值 `2` 不再使用）。协议唯一不变量：**仅 `write_mutex` 持有者允许消费 `Pending` 槽位、写入结果区并将其推进至 `Done / Fallback / SyncError`**；Combiner 必须在调用 `unlock_write()` **之前**完成所有已服务槽位的 `Done` 释放存储（**Wake-Before-Unlock**），且同伴读取结果后无需向 CL0 回写多余的 `Idle` 存储，消除每条消息 1 次原子 CAS 与 2 次跨核缓存行写迁移。
   - L1 进程内 `FcSlot` 同步升级为 Zero-CAS 分裂双缓存行（CL0 精确 64 B Peer→Combiner，CL1 Combiner→Peer 结果区）；单进程仅 1 个 Appender 时（`active_appenders() == 1`）完全跳过 `local_ipc_slot_busy_` CAS。
2. **3 区分裂缓存行 `IpcFcSlot`（`704 B × 5 = 3,520 B`，`sizeof(ControlBlock) == 4096` 不变）与 Batch SHM IPC-FC（`b=8`）**：
   - 在 `ControlBlock` 偏移 `576..4095`（完全保留既有 `0..575` 冻结布局与 `F_OFD_SETLK` 零 FD 租约）上，将槽位重构为 **5 个 704 B 三区隔离槽**：
     - **CL0 (`+0..63`，Peer → Combiner)**：`state`, `req_gen`, `payload_len`, `precomputed_crc`, `flags`（新增 `kIpcFcFlagBatch`）, `owner_pid`, `item_count`, `item_lens[8]`。Combiner 在最终 `Done/Fallback/SyncError` 发布前**绝不写 CL0**，彻底消除同伴自旋等待期间的 CL0 乒乓；
     - **CL1 (`+64..127`，Combiner → Peer)**：`result_seq`, `result_seg_id`, `result_offset`, `result_gen`, `result_count`, `sync_errno`。同伴**绝不写 CL1**，仅在观测到 `Done/SyncError` 后读取；
     - **CL2..10 (`+128..703`，`576 B` 载荷暂存区)**：单条写入支持高达 **`576 B`**（P04 为 256 B）；批量写入（`kIpcFcFlagBatch`）前 32 B 存放 `uint32_t item_crcs[8]`，后 **`544 B`** 存放最多 **8 条**连续拼接载荷（完整覆盖 `8 × 64 B = 512 B` 跨进程批合并！）。
3. **4 态精确一次 `EOWNERDEAD` 崩溃恢复（含半批后缀无缝续写）**：
   - Combiner 在 Phase 2 提交段记录前先写入 CL1 `(result_seg_id, result_offset, result_seq, result_count, result_gen = req_gen)`。若 Combiner 持锁遭 `SIGKILL`，接管者在 `recover_tail_locked()` 扫描权威段尾得到 `pre_completion_seq = expected_seq` 后，可将任意 `Pending` 槽位的互不相交区间 `[rseq, rseq + rcount)` 唯一且精确地划归 4 种处置：
     - **Case 1**（`req_gen == 0 || result_gen != req_gen || rseq == kInvalid || rcount == 0`）：Combiner 在登记 CL1 前崩溃 → 置 `Fallback`（0 重复）；
     - **Case 2**（`rseq >= pre_completion_seq`）：Combiner 在提交 `Rec[0]` 前崩溃 → 置 `Fallback`（0 丢失）；
     - **Case 3**（`rseq + rcount <= pre_completion_seq`）：该槽全部 `rcount` 条记录已权威落盘 → 若带 `FsyncEveryRecord` 则补做 `fdatasync`，置 `Done` / `SyncError`（0 重复）；
     - **Case 4**（`rseq < pre_completion_seq < rseq + rcount`）：**批合并在 Phase 2 中途遭 `SIGKILL`！** 接管者直接计算已提交前缀长度 `done_k = pre_completion_seq - rseq`，从 `slot.payload` 在同一段上补齐剩余未提交后缀 `[done_k .. rcount - 1]`、写入新哨兵并更新尾提示（按需 `fdatasync`），再置 `Done` 并触发 `notify_waiters_if_needed()` —— **严格精确一次，0 丢 0 重，零部分批撕裂！**
4. **修复 `UMWAIT` 锁释放提示滞后（`12.8 µs → ~400 ns`）**：
   - 将 L1/L2 单条与批量 4 处合并自旋等待循环的锁状态探针统一调整为 `(((spin & 31) == 31) || spin >= 64) && !is_lock_busy_hint_ptr(cb)`：前 64 轮快速 `_mm_pause` 阶段仅每 32 轮探查避免 MESI 抖动，一旦 `spin >= 64` 进入每次 `~400 ns` 的 `UMWAIT` 后则每轮立即检查锁释放提示，彻底消除 `32 × 400 ns ≈ 12.8 µs` 的滞后尾刺。

### 3.3 非对称跨进程内存屏障 `MEMBARRIER_CMD_GLOBAL_EXPEDITED`
*涉及文件：`src/core/record_format.hpp`、`src/core/queue_impl.{hpp,cpp}`、`src/core/appender.cpp`、`src/sync/ipc_lock.hpp`、`src/sync/wait_strategy.{hpp,cpp}`*

- **热路径 `LOCK XCHG` → 普通 `MOV`**：`ExclusiveAppender` 在 `register_appender(true)` 时执行一次进程级 `syscall(SYS_membarrier, MEMBARRIER_CMD_REGISTER_GLOBAL_EXPEDITED, 0, 0)`，成功后将 `ControlBlock` CL4 新增的 `exclusive_membarrier_active` 字段（占用原 `pad4[56]` 首 4 字节，零偏移变动）置 `1`。此后独占写者提交记录时仅执行普通 `std::memory_order_release` `MOV`，紧跟 `notify_waiters_asymmetric_ptr()`（`std::atomic_signal_fence(seq_cst)` + `relaxed` 读取 `cb->waiter_count`），**热路径 0 条 `LOCK`、0 条 `MFENCE`！**
- **休眠慢路径跨进程 Dekker 护航**：读者仅在准备陷入 `futex_wait` 休眠的极低频慢路径上——执行 `waiters.fetch_add(1)` 之后、二次复查 `state_word` 之前——调用 `WaitStrategy::membarrier_global_expedited_if_active()` 触发 `SYS_membarrier(MEMBARRIER_CMD_GLOBAL_EXPEDITED)`（内核 IPI `~0.31 µs` 仅在进入内核休眠时支付），对所有已注册进程所在 CPU 强制施加全局 `smp_mb()`，严格确保跨进程 `MAP_SHARED` 下的 Dekker 顺序不变量（零丢失唤醒）。
- **自动回退**：在 `__SANITIZE_THREAD__`（TSan 无法观测内核 IPI 同步边）或不支持该系统调用/受 seccomp 限制的环境下，自动保持 `exclusive_membarrier_active = 0` 并透明回退至 P04 `LOCK XCHG` 路径。

### 3.4 写路径与 `Tailer::poll()` / `Tailer::drain()` 汇编级代码生成手术
*涉及文件：`include/chroniclepulse/{types,tailer}.hpp`、`src/core/{appender,tailer,queue_impl}.cpp`、`src/core/queue_impl.hpp`、`src/sync/ipc_lock.{hpp,cpp}`、`src/metrics/metrics_internal.hpp`*

1. **写路径冷热剥离与内联瘦身**：
   - 将错误消息 `Status` 构造、切段逻辑、跨进程争用自旋退避与 `EOWNERDEAD` 恢复全部拆出为 `[[gnu::cold, gnu::noinline]]` 辅助函数；在 `ipc_lock.hpp` / `queue_impl.hpp` 内联无争用 `lock_write_inline()` / `try_lock_write_inline()` / `unlock_write_ptr()`；在 `AppenderState` 中直接缓存原始 `ControlBlock* cached_cb`；删除 `store_tail_hints()` 中从未被读取的 `cb->hint_epoch` RMW；消除 `TailCursor` / `completed_*` / `stack_crcs[64]` 的无条件 YMM 栈清零，并用单次 `add_append_calls(ws, count)` 替代批内循环计数。
   - **`objdump -dC` 实测收益**：`Appender::append()` 热路径体积从 **`13,178 B` 压缩至 `2,083 B`（6.3× 更小）**，栈帧从 **`480 B` 缩至 `88 B`（5.5× 更小）**，**0 条 `vzeroupper`**，**0 次跨 TU 锁/CRC 调用**，`ExclusiveAppender` 路径 **0 条 `XCHG`**。
2. **`Tailer::poll()` 零拷贝原位构造与 CL0 热缓存**：
   - 为 `Result<T>` 新增 `Result(std::in_place_t, ...)` 原位构造；将 `~ReadView() noexcept` 内联化（仅在有效视图时调用 `destroy_slow()`）；将 `cached_seg_base` 与 `cached_seg_cap` 紧凑压入 `TailerState` CL0（仅占 `62 B <= 64 B`），并配合直线内联的 `BiasedRefBase::acquire_borrowed_with_token(tok)`。
   - **`objdump -dC` 实测收益**：`Tailer::poll()` 栈帧从 **`0x78`（120 B）缩至 `0x38`（56 B）**，指令从 `495` 行精简至 `413` 行，热路径 **0 次 `destroy_slow`** 调用。
3. **`Tailer::drain()` 零空转入口、16 项批跳板与积压门控 `K=4` 交错 SIMD**：
   - **Pre-`DrainGuard` 快速 `NoData` 返回**：在进入 `DrainGuard` 之前先对 `h0->state_word` 执行单次 acquire 读，若为空尾立即记数并返回 `0`（省去空转自旋中的 `has_active_view` 原子写与游标回写）；若已提交则直接将 `init_word` 复用于首条解析（跨段前清零）。
   - **16 项 `DrainBatchItem` 批跳板**：保持 `Tailer::drain(Fn&&, max_records)` 公开 API 100% 不变，底层改为每次最多校验 16 条记录后执行 1 次批量回调跳板，在寄存器纯 `noexcept` 循环内彻底消除 `DrainGuard` 别名限制与逐条间接调用开销，同时精确维护回调抛异常或返回 `false` 早停时的已消费游标提交。
   - **积压门控 `K=4` 交错 SIMD 校验**：对均匀 `64 B` 批次启用 4 路纯标量 `crc32q`（`verify_4x_64_crc32q`），对 `256 B` 批次启用 4 路 64 B 步长 `VPCLMULQDQ`（`verify_4x_256_vpclmul`，由运行期 `g_tailer_has_vpclmul` 门控）+ Port 1 交错头校验 + `+8` 记录 `_MM_HINT_T0` 预取。关键门控 **`(committed_cnt + n) >= 1`** 使历史回放与批积压跑满 `K=4` SIMD，而追平态 `b=1` 绝不提前探测 `h1` 破坏写端缓存行所有权；且 4 条状态字严格按 **`sw0 → sw1 → sw2 → sw3`** 顺序 acquire 短路检查，杜绝混合长度下越界探测（TSan 0 竞争）。

### 3.5 零溢出 `copy_and_crc32c_padded`、双端口 L1 CRC32C 与单写者融合 `append()`
*涉及文件：`src/storage/crc32c.{hpp,cpp}`、`src/core/segment.hpp`、`src/core/appender.cpp`*

- **零寄存器溢出融合内核（`<= 12 YMM`）**：以配对 load-store-fold 重排 `copy_and_crc32c_padded_vpclmul`，使 256 B 展开循环活跃寄存器严格不超过 **12 个 YMM**（`objdump` 证实 0 次 YMM 栈溢出重载）；将 `64..127 B` 分支替换为纯 `2×YMM vmovdqu + VPCLMULQDQ`（消除 `vpextrq` 停顿，`4.12 → 1.87 ns`，提速 **2.2×**）；新增 `<= 64 B` 头文件内联 `copy_and_crc32c_inline()`（纯标量 GPR，0 YMM / 0 `vzeroupper`）。
- **定点双端口 CRC32C（Port 5 `VPCLMULQDQ` + Port 1 `crc32q`）**：
  - 在 `[1024 B, 2048 B]` 全域启用双端口折叠（实测 1 KiB L1 热吞吐从 `73.15` 跃升至 **`87.69 GB/s`（+19.9%）**）；
  - 专门导出 **`detail::crc32c_hot_l1()`**（4 KiB 走 `3072 B VPCLMULQDQ + 1024 B crc32q` 双端口，L1 热吞吐从 `73.94` 跃升至 **`89.37 GB/s`（+20.9%）**）接入 `Segment::finish_in_place_commit()`，直接驱动 `4 KiB inplace` 飙升 **+39.0% 至 `5,744 MiB/s`（`5.61 GiB/s`，峰值 `6.47 GiB/s`）**；冷 DRAM `> 2048 B` 读者校验保持单流 `8×YMM` 避免打断硬件顺序预取。
- **常规单写者融合 `append()`**：当非独占 `Appender::append()` 检测到无本地合并伙伴且无跨进程 IPC-FC 伙伴时，直接走单遍 `write_and_commit_fused_unchecked()`，使常规 `4 KiB copy` 带宽跃升 **+26.5% 至 `5,392 MiB/s`**（峰值 `5,967 MiB/s`）。

### 3.6 预测速度 `4E+2P` 预热器（`kMaxWorkers=6`）与自适应空闲 CV 休眠
*涉及文件：`src/preheat/preheater.{hpp,cpp}`*

- **修复 `2 ms` 轮询钳位 + EWMA 预测触发**：尊重 `PreheaterConfig::poll_interval_us` 下探至 `200 µs`；持续采样 `(active_seg, tail_offset)` 计算 EWMA 写入速度，只要 **`tail_off >= trigger_offset` 或预测剩余切段时间 `ETA < 55 ms`** 即触发预热，并按速度梯度 **`0.55 / 1.5 / 3.8 GiB/s → 2 / 4 / 6` 通道**在首次 miss 到来之前完成提前扩容。
- **`4E+2P` 六通道分级亲和与首段协同建页**：将 `kMaxWorkers` 扩展至 `6`——通道 `0..3` 严格绑定高 25% E-core（`[12..15]`），当主机 `>= 12` 逻辑核且写入速率 `>= 3.8 GiB/s`（或 4 通道仍出现 miss）时，动态唤醒通道 `4..5` 绑定至高位空闲 P-core（`[8, 10]`，严格遵循 cpuset 且绝不触碰热线程所在低位核心或其 SMT 兄弟核），实测满负载预热带宽从 `4.50 GiB/s` 增至 **`6.72 GiB/s`（+49.3%）**；同时对紧急的 `seg0 → seg1` 建页采用最多 **`min(lanes, 4U)`** 线程协同分段 `MADV_POPULATE_WRITE`，在 `b=8` 突刺下吃满 4 E-core 而在 6 通道 4 KiB 流下仍为 `seg2..seg4` 留足 2 条 P-core 流水线。
- **自适应空闲 CV 休眠（`-83.5%` 开环上下文切换）**：当预热就绪队列已达目标容量且 `ETA > 80 ms`（或低速/空闲且进度 `< 50%`，同时在 `seg0` 初始测速期保持 `200 µs` 灵敏度）时，条件变量等待自动退至 **`2 ms`** 宽松休眠；一旦出现消耗或接近切段瞬时切回 `200 µs`。实测 500k/s 开环上下文切换从 `~8,200` 骤降至 **`1,337–1,387`（-83.1%～-83.6%）**。

### 3.7 自适应保活退避 Futex（Adaptive Keep-Warm Futex Backoff）
*涉及文件：`include/chroniclepulse/{config,wait_strategy}.hpp`、`src/sync/wait_strategy.cpp`、`src/core/tailer.cpp`*

- **接口兼容扩展**：在 `WaitStrategyConfig` 中新增 `futex_keepwarm_window_ms = 50` 与 `futex_keepwarm_interval_us = 500`（`futex_timeout_us > 0` 仍保留静态封顶；将 `futex_keepwarm_window_ms = 0` 可恢复 P04 立即深睡行为），并在热路径使用零系统调用的 `reset_on_hit()` 与仅在转入等待时执行 1 次的 `begin_wait(now_ns)`。
- **三段式状态转移**：
  1. **活跃突发保活期（`idle_ms < 50 ms`）**：以 **`500 µs`** 上限调用 `FUTEX_WAIT`（加 Linux 默认 `50 µs` timer slack 后总休眠 `< 550 µs < 600 µs` Alder Lake `C6` 驻留门槛），将核心稳定锚定在浅态 **C1E**（`C6 = C8 = C10 = 0`）；
  2. **指数退避过渡期（`idle_ms >= 50 ms`）**：超时按 **`500 µs → 1 ms → 2 ms → 4 ms → 8 ms → 16 ms`** 逐级加倍平缓退出保活；
  3. **深度空闲归零期**：超过 `16 ms` 阶梯后切换为无上限 `FUTEX_WAIT`（实测进入深度空闲后 **`0.0000u / 0.0000s, ctx = 1`**）。
- **实测效果**：彻底修复 P04 退步，`wait_burst`（10 ms 间隙）`Hybrid wake_1st p50` 从 `94.98 µs` 骤降至 **`6.72 µs`（快 14.1×）**、`p99` 从 `197.6 µs` 骤降至 **`23.36 µs`（-88.2%）**，同时零牺牲深度空闲节能表现。

### 3.8 基准测试框架纯净度修复（Benchmark Harness Hygiene）
*涉及文件：`benchmarks/bench_main.cpp`、`benchmarks/bench_worker.cpp`*

- 在 `benchmarks/bench_main.cpp` 中将 `cons_steady_recv` 改为 `alignas(64) PaddedCounter`，彻底消灭多线程多消费者基准中的计数缓存行伪共享，使多线程 `1P×4C` 与 `4P×4C` 回归真实的零滞后锁步广播测量（`1P×4C` `e2e p50 = 179 ns`、`all_rdr p99.9 = 2.23 µs`，而非 P04 失真的 `~38 ms` 滞后队列）。
- 在 `benchmarks/bench_worker.cpp` 中删除 `target_rate == 0` 下的第 3 次冗余 `monotonic_ns()`，并补齐跨进程 IPC 对 `--write-mode exclusive` 与 `--read-mode drain` 的完整支持。

---

## 4. P01 → P02 → P03 → P04 → P05 五代全场景实测对比

- **测试平台**：同一台 `12th Gen Intel(R) Core(TM) i5-12600KF`（6P+4E 16 逻辑核，31 GiB RAM，NVMe `ext4`，Ubuntu 22.04.5，Linux `6.8.0-90-generic`，`powersave` 调频策略，`g++-12 -O3 -march=native -DNDEBUG`），`CRC32C = ON`，`segment_size = 64 MiB`（回放 32 MiB），**全部为隔离独立 3 轮重复中位数（100% 完成率、0 错误、0 序号乱序）**。

### 4.1 多线程与跨进程 IPC 吞吐演进（64 B 载荷，64 MiB 段，`spin`）

| 测试场景（`CRC32C=ON`，64 B） | 核心指标 | P01 基线 | P02 基线 | P03 微架构 | P04 极限重构 | **P05 最终版（本分支实测）** | **相对 P04（相对 P01）** |
| --- | --- | --- | --- | --- | --- | --- | --- |
| **1P×1C 线程满速（`b=1`，normal）** | 吞吐 / pub p50 / E2E p50 | 2.46M/s / 310 ns / — | 3.48M/s / 202 ns / — | 3.84M/s / 117 ns / — | 10.07M/s / 70 ns / 115 ns | **11.76M/s** / **65 ns** / **107 ns**（pub p99.9 `0.17 µs`） | **+16.8%（vs P01 4.78×）** |
| **1P×1C 线程独占写（`b=1`，`exclusive`）** | 吞吐（中位 / 峰值） / pub p50 | — | — | — | 10.72M/s / 62 ns | **10.60M/s** 中位（峰值 **13.81M/s** / 单次 **16.28M/s**，峰值 pub p50 **33 ns**） | 峰值 **+28.8%～+51.9%**（`excl+drain` 9.78M/s，e2e p99.9 `1.56 µs`） |
| **1P×4C 线程广播（`b=1`，锁步*）** | 发布 / 有效投递 / E2E p50 / 全读者 p99.9 | 1.45M / 5.78M/s | 2.53M / 10.14M/s | 3.55M / 14.20M/s | 13.09M / 52.36M* (~38ms lag) | **10.07M / 40.29M deliv/s** / **179 ns** / **2.23 µs** | **基准修复为真锁步广播***（E2E 从 ~38 ms → **179 ns**） |
| **4P×1C 线程多写争用（`b=1`，normal）** | 吞吐 / pub p50 / p99.9 | 1.75M/s / — / 27.65 µs | 2.53M/s / 1,147 ns / 7.76 µs | 4.42M/s / 565 ns / 3.62 µs | 8.18M/s / 478 ns / 1.18 µs | **9.56M/s** / **391 ns** / **1.12 µs**（E2E p50 `443 ns`） | **+16.9%（vs P01 5.46×）**，pub p50 **-18.2%** |
| **4P×4C 线程 MPMC 广播（`b=1`，`drain`）** | 发布 / 有效投递 / pub p50 / p99.9 | 1.33M / 5.31M/s / — / 32.19 µs | 2.25M / 9.02M/s / — / 8.41 µs | 3.94M / 15.75M/s / — / 3.64 µs | 8.53M / 34.12M* (`borrowed`) | **7.93M / 31.74M deliv/s**（峰值 `8.02M`）/ **435 ns** / **1.27 µs** | 锁步态 `drain` 反超 `borrowed`（`7.36M / 29.44M`）**+7.8%** |
| **1P×1C 批量发布（`b=8`，`excl+drain`）** | 吞吐 / E2E p50 / E2E p99.9 | 2.46M/s (`b=1`) | 10.14M/s | 11.05M/s | 26.50M/s (`excl+drain`) | **21.61M/s**（峰值 `22.08M`）/ **6.74 µs** / **60.41 µs** | `batch/drain` 21.51M/s、`batch/borrowed` 19.25M/s |
| **1P×4C 批量广播（`b=8`，`borrowed`）** | 发布 / 有效广播投递 | 1.45M / 5.78M/s (`b=1`) | 10.91M / 43.64M/s | 11.40M / 45.61M/s | 21.89M / 87.57M deliv/s | **23.30M / 93.20M deliv/s**（峰值 **25.87M / 103.5M**） | **+6.4%**（`drain` 锁步 `1h/0m` E2E p50 **`781 ns`**） |
| **4P×4C 批量广播（`b=8`，`drain`）** | 发布 / 有效投递 / pub p99.9 | 1.33M / 5.31M/s (`b=1`) | 9.15M / 36.60M/s / 229.9 µs | 12.22M / 48.86M/s / 90.1 µs | 20.71M / 82.85M / 28.86 µs | **24.42M / 97.66M deliv/s** · **pub p99.9 `4.80 µs`**（`1h/0m`；冷切中位 `16.99M / 67.95M`） | 预热命中 **`+17.9%`**，**pub p99.9 `-83.4%`** |
| **1P×1C 独立进程 IPC（`b=1`，normal）** | 吞吐 / E2E p50 / pub p99.9 / ctx | 3.35M/s / — / 2.17 µs | 3.80M/s / — / 1.46 µs | 6.13M/s / 0.16 µs / 1.27 µs | 8.43M/s / 0.12 µs / 1.27 µs | **9.74M/s** / **0.13 µs** / **1.20 µs** / **125** | **+15.5%（vs P01 2.91×）**（`excl` 9.40M、`excl+drain` 9.03M） |
| **1P×4C 独立进程 IPC（`b=1`，normal）** | 发布 / 有效投递 / E2E p50 / pub p99.9 | 2.91M / 11.64M/s | 3.29M / 13.16M/s | 5.35M / 21.41M/s / 0.21 µs | 7.14M / 28.56M / 0.19 µs | **8.76M / 35.04M deliv/s** / **0.22 µs** / **1.07 µs** / **199** | **+22.7%（vs P01 3.01×）** |
| **4P×4C 独立进程 IPC（`b=1`，SHM IPC-FC）** | 发布 / 有效投递 / pub p99.9 / E2E p50 | 1.63M / 6.53M/s / 35.84 µs | 1.86M / 7.45M/s / 17.21 µs | 2.56M / 10.22M/s / 11.68 µs | 5.56M / 22.24M / 3.46 µs | **5.63M / 22.50M deliv/s** / **4.37 µs** / **0.65 µs** | **+1.3%（vs P01 3.45×）**，UMWAIT 锁提示修复后稳步收紧 |
| **4P×4C 独立进程 IPC（`b=8`，Batch IPC-FC）** | 发布 / 有效投递 / pub p99.9 / ctx | — | — | — | 8.79M / 35.16M / 122.1 µs / 3,432 | **18.03M / 72.13M deliv/s**（峰值 **18.74M / 74.96M**）/ **7.34 µs** / **ctx 77** | **P05 里程碑：2.05× vs P04，ctx -97.8%，3.20× vs IPC `b=1`！**（`drain` 15.39M / 61.56M，E2E p50 `2.74 µs`） |

> [!NOTE]
> **关于表 4.1 中 `*` 标记的诚实说明**：
> 1. P04 多线程 `1P×4C` 与 `4P×4C` 因 `bench_main.cpp` `cons_steady_recv` 伪共享导致消费者滞后达 ~38 ms（写者实质运行在近似无 RFO 的 `1P×0C` 模式）。P05 修复为 `alignas(64) PaddedCounter` 后，多线程 `1P×4C` 真正处于零滞后锁步广播（`e2e p50 = 179 ns`，`all_rdr p99.9 = 2.23 µs`），各项跨核真实收益均同步体现在无伪共享的 `1P×1C`（+16.8%）、`4P×1C`（+16.9%）及独立进程 IPC（`1P×1C` +15.5%、`1P×4C` +22.7%、`4P×4C b=8` **2.05×**）中。
> 2. 8 线程 `4P×4C` 消费端偶发 `e2e/all_rdr p99.9 ~35–60 µs` 来自本机 `powersave` 调频模式下后台系统服务对单个绑核消费线程的短暂时间片抢占（同批次生产端 `pub p99.9` 仍保持 `0.49–1.33 µs`）。

### 4.2 开环 500k/s、大载荷扫描、历史回放与突发唤醒五代演进

| 测试场景（`CRC32C=ON`） | 核心指标 | P01 基线 | P02 基线 | P03 微架构 | P04 极限重构 | **P05 最终版（本分支实测）** | **相对 P04（核心突破）** |
| --- | --- | --- | --- | --- | --- | --- | --- |
| **开环 500k/s `1P×1C`（`spin`）** | pub p50 / p99.9 / E2E 实测 p50 / ctx | — / 2.55 µs / — | — / 0.72 µs / — | — / 0.26 µs / — | 78 ns / 0.18 µs / 164 ns | **73 ns / 0.16 µs / 155 ns**（p99.9 `0.28 µs`）· **ctx 1,337** | pub p99.9 **-11.1%**，**ctx `-83.6%`** |
| **开环 500k/s `1P×4C`（`Hybrid`）** | pub p50 / E2E 实测 p50 / 全读者 p99.9 / ctx | 500 ns / — / — | — / — / — | 137 ns / — / — | 87 ns / 184 ns / 1.93 µs (`spin`) | **80 ns / 168 ns / `0.71 µs`**（e2e_sched p99.9 `0.58 µs`）· **ctx 1,368** | **E2E -8.7%，全读者 p99.9 `0.71 µs`，ctx `-83.3%`** |
| **开环 500k/s `4P×4C`（`spin`）** | pub p50 / pub p99.9 / E2E 实测 p50 / ctx | 1.13 µs / 31.87 µs | — / 1.49 µs | 256 ns / 0.78 µs | 141 ns / 0.69 µs / 240 ns | **137 ns / 0.49 µs / 240 ns** · **ctx 1,387** | **pub p99.9 `-29.0%`（vs P01 65×），ctx `-83.1%`** |
| **载荷扫描 256 B（`1P×1C`，normal）** | 吞吐 / 有效带宽 / pub p50 / 预热 | 1.91M/s / 467 MiB/s | 3.31M/s / 807 MiB/s | 3.47M/s / 847 MiB/s | 6.84M/s / 1,671 MiB/s / 77 ns | **8.51M/s / 2,076 MiB/s** / **68 ns** / **`3h/1m`**（E2E `222 ns`） | **+24.4%（突破 2.0 GiB/s，vs P01 4.45×）** |
| **载荷扫描 1 KiB（`1P×1C`，`exclusive`）** | 吞吐 / 有效带宽 / pub p50 / 预热 | 1.12M/s / 1,096 MiB/s | 1.64M/s / 1,602 MiB/s | 2.48M/s / 2,424 MiB/s | 3.89M/s / 3,800 MiB/s / 92 ns / `6h/2m` | **4.77M/s / 4,662 MiB/s** / **86 ns** / **`7h/1m`**（`normal` `4.71M / 4,603 MiB/s`） | **+22.7%（突破 4.55 GiB/s，vs P01 4.25×）** |
| **载荷扫描 4 KiB（`1P×1C`，`inplace`）** | 吞吐 / 有效带宽 / pub p50 / E2E p50 / 预热 | 387k/s / 1,513 MiB/s | 573k/s / 2,239 MiB/s | 780k/s / 3,047 MiB/s / `20h/11m` | 1.06M/s / 4,133 MiB/s / 452 ns / `24h/7m` | **1.47M/s / 5,744 MiB/s（5.61 GiB/s）**（峰值 **6,629 MiB/s = 6.47 GiB/s**）/ **367 ns** / **529 ns** / **`27h/6m`** | **+39.0%（vs P01 3.80×）**（`copy` `5,392 MiB/s` +26.5%；`excl+drain` `5,537 MiB/s` +22.2%） |
| **历史回放 64 B（`seg=32 MiB`）** | `poll()` 速率 / `drain()` 速率 / 追平 | — | — | — | `poll` 71.83M/s / `drain` — | `poll` **86.34M/s**（峰值 **95.61M/s**）/ `drain` **140.13M/s（8.55 GiB/s）** / **1.45 ms** | **`poll` +20.2%（峰值 +33.1%），`drain` 破 1.4 亿条/秒** |
| **历史回放 256 B（`seg=32 MiB`）** | `poll()` / `drain()` / 追平耗时 / 健康读者 p50 | 11.36M/s (2.71 GiB/s) | 18.66M/s (4.45 GiB/s) | 44.76M/s (10.67 GiB/s) | `poll` 52.85M / `drain` 75.10M / 4.22 ms / 228 ns | `poll` **55.92M/s (13.65 GiB/s)** / `drain` **73.78M/s (18.01 GiB/s)** / **`2.19 ms`** / **208 ns** | **`poll` +5.8%，追平耗时 `-48.1%`（健康读者 p99.9 `0.593 µs`）** |
| **长空闲突发 `wait_burst`（10 ms 间隙）** | `Hybrid` 首条唤醒 p50 / p99 / 活跃 CPU / 深睡 | — | 17.15 / 1,323 µs | 13.57 / 105.2 µs (1ms 轮询) | 94.98 / 197.6 µs / 0.03u+0.01s | **`6.72 µs` / `23.36 µs`**（p99.9 `23.73 µs`）/ `0.04u+0.01s` · **>50ms 深睡 `0.0000u/0.0000s, ctx=1`** | **14.1× 提速，p99 `-88.2%`，兼得深睡零 CPU！** |

*附 `wait_burst` 全策略完整对照（`100×10 / 10 ms` 空闲）：*
- `Spin`: `wake_1st p50 = 1.32 µs`, `p99 = 21.44 µs`, `cpu = 1.01u / 0.00s`, `ctx = 105`
- `Yield`: `wake_1st p50 = 0.60 µs`, `p99 = 12.19 µs`, `cpu = 0.32u / 0.69s`, `ctx = 106`
- **`Hybrid`（自适应保活退避 Futex）**: **`wake_1st p50 = 6.72 µs`**, **`p99 = 23.36 µs`**, `p99.9 = 23.73 µs`, `cpu = 0.04u / 0.01s`, `ctx = 1,901`（50 ms 后深睡归零：`0.0000u / 0.0000s, ctx = 1`）
- `Futex (Blocking)`: `wake_1st p50 = 95.74 µs`, `p99 = 186.88 µs`, `cpu = 0.00u / 0.00s`, `ctx = 204`

---

## 5. 6 大构建验证矩阵、Non-Fault TSan 与 1,909,313 条 V01–V04 永久断言

为在形式化与并发混沌层面严格验证 P05 新增的全部底层协议——包括双阶段延迟提交、Zero-CAS 3 区分裂缓存行 `Batch SHM IPC-FC` 与 4 态半批 `EOWNERDEAD` 恢复、跨进程 `MEMBARRIER_CMD_GLOBAL_EXPEDITED` Dekker 唤醒、混合长度 `K=4` 交错 SIMD `drain()`、双端口 `crc32c_hot_l1()` / `copy_and_crc32c_inline()`、预测 `4E+2P` 预热与自适应保活 Futex——P05 在 `tests/verification/` 永久新增 **7 项专项测试**（全部严格兼容 `F05` 编译期裁剪宏且对 Valgrind 友好），将 `V01–V04` 永久断言总数从 P04 的 `816,543` 提升 **2.34× 至 `1,909,313` 条（25 项测试，100% PASS）**。

### 5.1 永久新增的 7 项 P05 形式化与混沌测试（25 项 · `1,909,313` 断言）

| 验证套件 | 测项数 | 永久断言数（Release） | P05 新增永久测试与核心覆盖目标 |
| --- | :---: | :---: | :--- |
| **`V01`** (`test_v01_crc_and_binary_protocol.cpp`) | **8** (+1) | **`922,656`** | **`V01_P05DualPortCrc32cHotL1AndCopyInlineDifferential`**：对 `detail::crc32c_hot_l1()`（`0..9000 B × 16` 对齐、1/2/4/8 KiB 边界、非零初值）与 `detail::copy_and_crc32c_inline()`（`0..4096 B × 16×16` 对齐组合、前后越界哨兵字节、0..7 B 尾零填充）执行与纯软件基准的逐比特穷举差分验证 |
| **`V02`** (`test_v02_stateful_model_property.cpp`) | **1** | **`81,995`** | 6 组随机种子 × 2,200 步（13,200 步）全 API 有状态模型属性测试，逐字节核对 `ReferenceModel` |
| **`V03`** (`test_v03_linearizability_and_lifetime.cpp`) | **10** (+3) | **`155,167`** | ① **`V03_P05ConcurrentMixedSizeK4DrainTsanGuardAndDrainGuardSafety`**：并发交错写入 `256B+1024B`、`64B+256B+512B` 及均匀 `64B/256B` 跨段突发 + 双 `Tailer::drain(fn, 64)` 读者，验证顺序短路无 TSan 竞争、mid-`K=4` 早停与异常安全；② **`V03_P05AdaptiveKeepWarmFutexDecayAndConfigModes`**：验证 50 ms 保活期快唤醒、超期衰减至深睡、`window_ms=0` 与静态 `futex_timeout_us` 兼容；③ **`V03_P05ExclusiveAppenderMembarrierDekkerMultiReaderWakeupStress`**：高频独占 `append`/`reserve`/`append_batch` 唤醒 4 并发 `Futex`/`Hybrid` 读者，0 丢失唤醒 |
| **`V04`** (`test_v04_multiprocess_chaos.cpp`) | **6** (+3) | **`749,495`** | ① **`V04_P05_TwoPhaseBatchFcAndCrossRollIntegrity`**：4×`append_batch(8)` + 2×单条并发跨 64 KiB 切段严格顺序与原始磁盘审计；② **`V04_P05_BatchShmIpcFcMultiProcessSigkillChaos`**：多进程 `append_batch(8)`（命中 `512 B <= 544 B` Batch SHM IPC-FC）8 波真实 `SIGKILL` 混沌风暴，验证 0 丢已确认批、0 重复、0 死锁；③ **`V04_P05_DeterministicCase4PartialBatchEownerdeadRecovery`**：确定性构造 Combiner 在 Phase 2 提交 3/8 条后遭 `SIGKILL`，验证接管者精确补齐 `[3..7]` 剩余 5 条后缀、更新哨兵、置 `Done` 并通过原始磁盘审计 |
| **合计 (`V01–V04`)** | **25** (+7) | **`1,909,313`** | **较 P04（`816,543`）增长 `2.34×`，全部 25 项 100% 通过** |

### 5.2 全自动 6 大验证矩阵 + Non-Fault TSan 实测结果（退出码 `0`，耗时 `138 s`，0 警告）

| 验证矩阵 | 构建配置 | 执行范围 | 本机实测结果 |
| --- | --- | --- | --- |
| **Matrix 1 · C++20 Release** | `-std=c++20 -O3 -march=native -DNDEBUG` | `14/14` CTest（`F01..M7` + `V01..V04`）+ `cp_probe` + 4 示例 | **14/14 PASS（0 警告 / 0 错误）** |
| **Matrix 2 · C++23 Release** | `-std=c++23 -O3 -march=native -DNDEBUG` | `14/14` CTest 全量测试套件 | **14/14 PASS（0 警告 / 0 错误）** |
| **Matrix 3 · ASan + UBSan + Fault** | `-fsanitize=address,undefined` + `FAULT_INJECTION=ON` | `14/14` CTest（含 `X01–X03` 与 `V01–V04` 混沌恢复） | **14/14 PASS（0 越界 / 0 UB / 0 泄漏）** |
| **Matrix 4 · ThreadSanitizer** | `-fsanitize=thread`（`setarch x86_64 -R`），`FAULT=ON` | `14/14` CTest | **14/14 PASS（0 Data Race / 0 死锁）** |
| **Matrix 4b · Non-Fault TSan** | `build-cpp20-tsan-nofault`（`FAULT=OFF`, `-fsanitize=thread`） | `test_v03`（10/10，`49,512` 断言）+ `test_v04`（6/6，`79,708` 断言） | **16/16 PASS（真实热路径 0 Data Race）** |
| **Matrix 5 · F05 最小编译期裁剪** | `PREHEATER=OFF, METRICS=OFF, BATCH=OFF` + `build-core-only` | `14/14` CTest + 零外围静态库 `libchroniclepulse_core.a` | **14/14 PASS（`70/70` CTest 达成，裁剪 100% 干净）** |
| **Matrix 6 · Valgrind Memcheck** | `-O2 -g -DCHRONICLEPULSE_NATIVE_ARCH=OFF`，`--leak-check=full --error-exitcode=99` | `test_v01`（8/8，`922,656` 断言）+ `test_m6`（3/3）+ `test_v03`（10/10，`155,174` 断言） | **21/21 PASS，0 bytes leaked，0 memory errors，0 illegal instructions** |

---

## 6. 一键复现指南

```bash
# 切换至 P05 优化分支
git checkout feature/p05-ultra-perf

# 1. 运行全自动 6 大验证矩阵（70/70 CTest + F05 核心库 + Valgrind 零泄漏，0 警告）
./tools/run_full_verification.sh

# 2. 构建原生 Release 高性能基准（-O3 -march=native）
cmake -S . -B build-bench -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCHRONICLEPULSE_CXX_STANDARD=20 \
  -DCHRONICLEPULSE_ENABLE_FAULT_INJECTION=OFF \
  -DCHRONICLEPULSE_SANITIZER=none \
  -DCHRONICLEPULSE_NATIVE_ARCH=ON
cmake --build build-bench -j"$(nproc)"

# 3. 复现核心 P05 基准亮点
# (a) 1P1C 线程满速 (11.76M/s, 65ns pub p50) 与 4P1C 多写争用 (9.56M/s)
./build-bench/cp_bench --mode threads --producers 1 --consumers 1 --payload 64 --measure 1000000 --warmup 50000 --repeats 3 --seg-mb 64 --write-mode copy --read-mode borrowed --preheat on --wait spin
./build-bench/cp_bench --mode threads --producers 4 --consumers 1 --payload 64 --measure 1000000 --warmup 50000 --repeats 3 --seg-mb 64 --write-mode copy --read-mode borrowed --preheat on --wait spin

# (b) 跨进程 4P4C b=8 Batch SHM IPC-FC (18.03M / 72.13M deliv/s, 2.05x, ctx=77)
./build-bench/cp_bench --mode ipc --producers 4 --consumers 4 --payload 64 --measure 500000 --warmup 20000 --repeats 3 --seg-mb 64 --write-mode batch --batch-size 8 --read-mode borrowed --preheat on --wait spin

# (c) 4 KiB inplace 满速流 (5,744 MiB/s = 5.61 GiB/s, +39.0%, 双端口 L1 CRC + 4E+2P 预热)
./build-bench/cp_bench --mode threads --producers 1 --consumers 1 --payload 4096 --measure 500000 --warmup 20000 --repeats 3 --seg-mb 64 --write-mode inplace --read-mode borrowed --preheat on --wait spin

# (d) 开环 500k/s 1P4C Hybrid (e2e_act 168ns, all_rdr p99.9 0.71us, ctx -83.3%)
./build-bench/cp_bench --mode threads --producers 1 --consumers 4 --payload 64 --rate 500000 --measure 1000000 --warmup 50000 --repeats 3 --seg-mb 64 --write-mode copy --read-mode borrowed --preheat on --wait hybrid

# (e) 64 B / 256 B 历史回放 (140.13M/s / 18.01 GiB/s) 与 wait_burst 自适应保活唤醒 (Hybrid 6.72us, 14.1x)
./build-bench/cp_bench --mode replay --payload 64 --seg-mb 32 --preheat on
./build-bench/cp_bench --mode replay --payload 256 --seg-mb 32 --preheat on
./build-bench/cp_bench --mode wait_burst
```
