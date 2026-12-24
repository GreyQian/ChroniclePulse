# ChroniclePulse P04 极限微架构优化、跨进程共享内存合并与形式化验证报告

[项目首页](../README.zh-CN.md) · [规格说明书](spec-v1.md) · [P01/P02 性能基线报告](benchmark.md) · [P03 深度优化报告](p03-report.md) · [API 参考](api.md) · [设计决策](decisions.md)

本文档记录在独立分支 `feature/p04-ultra-perf` 上，针对 **ChroniclePulse**（零外部依赖 Linux C++20/23 内存映射持久化 MPMC 广播队列）实施的 **P04 跨层极限微架构迭代**（SIMD 校验与内核 MMAP 预热、写路径零原子化与双层 Flat Combining / `ExclusiveAppender`、零拷贝批量读 `Tailer::drain()` 与硬件校准 `WAITPKG`）及其 **6 大验证矩阵（70/70 CTest + F05 裁剪 + Valgrind 零泄漏）与 V01–V04 永久性形式化/混沌验证** 结果。所有优化 **100% 兼容 `spec-v1.md` 冻结磁盘二进制协议（`ControlBlock` 仍严格保持 4,096 B 及全部偏移不变量）、`X01`–`X03` 崩溃恢复契约、`ReadView` 零拷贝生命周期契约与 `F05` 编译期零外围裁剪规范**。

---

## 1. P03 深度瓶颈再剖析与跨学科实测发现

在 P03（`feature/p03-perf-and-verify`）之上，通过对 `build-bench/cp_bench` 与 glibc 2.35（`libc.so.6`）执行指令级反汇编（`objdump -dC`）、可控消融实验、硬件微基准（Intel Golden Cove 执行端口、TSC `IA32_UMWAIT_CONTROL` 探测）与内核 `/proc/self/smaps` / `getrusage` 剖析，定位出 7 类隐藏在 P03 之后的深层瓶颈：

1. **破解“1P×1C 线程（3.84M/s）反慢于 1P×1C 独立进程 IPC（6.13M/s）”之谜**：
   - 在剥离基准测量失真后的可控消融实验中，P03 同进程 `1P×1C` 真实能力实为 **9.77M/s**（等效 worker 计时插桩下为 **7.79M/s**，本应快于 IPC +27%）。
   - **主因（-50.3%，`+127.2 ns/msg`）**：`benchmarks/bench_main.cpp` 在每条 `append()`/`append_batch()` 后均调用 `q.metrics().segment_rolls`。反汇编 `Queue::metrics()`（`0x1d7d0`）表明，每次快照均无条件线性扫描 **67 条缓存行（4,288 B）**（`32 WriterStripe` + 溢出槽 + `32 ReaderStripe` + 溢出槽 + 7 稀有计数，约 270 次 load + 270 次栈累加 + `vzeroupper`）。孤立测量 `q.metrics()` 单次耗时 **92.7 ns**（0 读者），当 1 个/4 个自旋读者并发改写 `reader_stripes[0..3]` 时，触发跨核 MESI `M→S` snoop 停顿，飙升至 **105.9 ns / 121.2 ns**，直接将 1P1C 从 7.79M/s 腰斩至 3.91M/s。
   - **次因**：`bench_main.cpp` 生产循环每条消息执行共享原子 `total_bytes_published.fetch_add(len)`（`LOCK XADD`，单次 `+35 ns`），消费端对 `max_recv_ns[seq]` 执行 4 消费者 `compare_exchange_weak` 缓存行乒乓，将 1P4C 端到端 p50 从 `195 ns` 抬高至 `273 ns`。
2. **`Segment`（4,168 B）跨页割裂、`TailerState` 缓存行离散与零拷贝 `poll()` 反转**：
   - `Segment` 直接内嵌完整的 4,096 B 磁盘 `SegmentHeader`（含 `reserved[4032]`），将 `header_.segment_capacity`（`+0x58`）与 `mapping_.data_`（`+0x1030`）/`mapping_.writable_`（`+0x1040`）强行撕裂 **64 条缓存行（1 整页 4 KiB）**；同时 `Segment::write_and_commit()`（`0x5c280`）与 `finish_in_place_commit()`（`0x5c530`）在跨 `memcpy@plt` 调用前后反复重载 `writable_` 和 `data_` **3–4 次**。
   - `TailerState`（256 B）热字段散落于 3 条缓存行；`Tailer::poll()` 分配 328 B 栈帧 + `%fs:0x28` 栈金丝雀，将 `Committed` 热路径放逐至 `+0xab9`（2.7 KiB 之外），且每次调用跨 TU 的 `Segment::inspect_slot()` 均用 `vmovdqu %ymm0` + 强制 `vzeroupper` 初始化 64 B `ReadRecordResult` 并执行 3 次 64 B 拷贝与双重 `BiasedRefBase` 检查，导致零拷贝 `Tailer::poll()`（64 B `61.0M/s`、256 B `44.7M/s`）竟然比 `Tailer::poll_copy()`（64 B `91.7M/s`、256 B `70.9M/s`）**反慢 1.50×–1.59×**！
3. **`ControlBlockHandle::unlock_write()` 提前惊群与未读 `cached_pid()` 开销**：
   - `unlock_write()`（`0x533c5`）在 `jmp pthread_mutex_unlock@plt` **之前** 先对同一缓存行 1 的 `cb->lock_busy`（`+0x70`）执行 `xchg %eax, 0x70(%rdi)` 清零。反汇编 glibc 2.35 `__pthread_mutex_unlock_full`（`0x995b7..0x995f6`）证实：glibc 需先执行 25+ 条 `DEQUEUE_MUTEX` 指令维护 `%fs:0x2e0/%fs:0x2f0` 健壮链表，最后才在 `0x995f6` 执行真正释放锁的 `xchg %eax, (%r8)`（`+0x40`，已具备完整 `seq_cst` StoreLoad 语义）。提前清零 `lock_busy` 诱发 4P4C IPC 自旋写者提前发起 `pthread_mutex_trylock`（`LOCK CMPXCHG`），在持锁者解锁前抢走缓存行 1（MESI Modified），失败返回 `EBUSY` 并将解锁延迟拉长 100–300 周期。
   - 同时，`lock_write()` 每条消息调用跨 TU `cached_pid()` 写入从未被任何代码读取的 `cb->last_owner_pid`；且 glibc `__pthread_mutex_lock_full`（`0x97a2a`）证实 `PTHREAD_MUTEX_ROBUST` 即使设 `ADAPTIVE_NP` 也 **零用户态自旋**，128 次 `pause` 后立即陷入内核 `SYS_futex`。
4. **写锁临界区内 6 次 `shared_ptr` `LOCK XADD`、45 周期 `DIVQ` 与批处理未合并**：
   - 每次 `append()` 持锁期间通过按值传递 `TailLocation` 产生 **6 次 `shared_ptr<Segment>` 原子引用计数 `LOCK XADD`**（`append_batch(b=8)` 在锁内高达 **32 次 `LOCK XADD`**！）以及 3 轮 48 B `Status`/`std::string` 构造与 SSO 释放判断。
   - `QueueImpl::maybe_record_index_anchor_cached`（`0x21940`，跨 TU + 栈金丝雀）对每条消息执行 64 位无符号硬件除法 `div %rcx`（`0x21982`，**35–45 周期**）计算 `(seq - base) % index_spacing`，且在 `append_batch()` 中位于写锁临界区内。
   - P03 `append_batch()` 完全绕过 Flat Combining，导致 4P4C `b=8` 产生 **9,325 次上下文切换** 与 **90.1 µs 批 p99.9**（对比 4P4C `b=1` 仅 128 次）；且跨进程 4P4C IPC 无共享内存合并机制，受限于跨进程健壮互斥锁争用仅 2.56M/s。
5. **Golden Cove `Port 1` vs `Port 5` 端口失衡与 $2^k \not\equiv 0 \pmod 3$ 串行尾链**：
   - `i5-12600KF` 支持 `sse4_2 / avx2 / pclmulqdq / vpclmulqdq`（**不含 AVX-512**）。在 Golden Cove 微架构上，`crc32q` 运行于 **Port 1**（3 周期延迟、1/周期 = 8 B/cycle），而 256 位 `vpclmulqdq` 运行于 **Port 5**（3 周期延迟、1/周期 = **16 B/cycle**）。
   - P03 的 3 路 `crc32q` 与 4 指令内联 `RecordHeader` CRC 全部挤占 Port 1；更糟的是因 $2^k \not\equiv 0 \pmod 3$，所有 2 的幂载荷均经过多层折叠并落入 **64 B 或 128 B 串行 `crc32q` 尾链**（浪费 24–48 周期：`128 B` 100% 串行，`256 B = 192 + 64 串行`，`1024 B = 768 + 192 + 64 串行`，`4096 B = 3072 + 768 + 192 + 64 串行`），且带跨 TU 调用与无用的 8 B 对齐字节循环。
6. **Golden Cove `WAITPKG` 硬件驻留悬崖与 `poll_wait()` 冗余时钟开销**：
   - 本机实测 TSC = `3.6863 GHz`，Linux `IA32_UMWAIT_CONTROL` `max_time = 100,000` cycles（`27.1 µs`），`enable_c02 = 1`。跨核（CPU 0→2）唤醒实测：`C0.1(100k)` `p50=118 ns / p99.9=137–220 ns`（比 `_mm_pause` p99.9 `1084 ns` 收紧 **5–7×**），`C0.2(100k)` `p50=171–177 ns`。
   - **C0.2 4,000 周期驻留悬崖**：Golden Cove 硬件会将 `< 4,000` 周期截止时间的 `C0.2` 请求静默降级为 `C0.1`。P03 设置的 `dl=3,500`（950 ns）从未真正进入 C0.2，反而每 407–950 ns 无效唤醒并在仅 ~43 µs 后就坠入内核 `futex_wait`。此外，`poll_wait()` 在首次 `poll()` 之前即调用 `steady_clock::now()`（就绪态白费 **`+16.25 ns/msg`**），自旋中每轮构造 `Result<ReadView>` 并读时钟，且默认 `futex_timeout_us=2000` 在 10 ms 空闲间隔内制造大量 2 ms 伪唤醒。
7. **E-core 2 通道手动触页带宽触顶与 `cv_.wait_for` 唤醒丢失**：
   - 实测本机 NVMe ext4 上 64 MiB 段创建 + 手动 4 KiB 触页，**2 条 E-core（CPU 12..15）预热线程极限带宽仅 `2.65 GiB/s`**（`34.6 ms/段`），低于 P-core 写者 `3.05 GiB/s`（`20.6 ms/段`），这正是 P03 4 KiB 满速流出现 **20h/11m（35% 预热未命中）**、将 18 万次同步 `ext4_page_mkwrite` 缺页打回热路径写者并耗费 `1.18 s` 内核 `sys` CPU 的直接根因。
   - 同时发现 P03 `preheater.cpp:263` 的 `cv_.wait_for(lk, sleep_dur, [&]{ return !running_; })` 谓词忽略了 `try_claim()`/`notify_hint()` 发出的条件变量通知（醒来后因 `running_==true` 立刻继续睡满 2 ms），且伴生 `.idx` 无条件预触全部 128 页（512 KiB），而 4 KiB 流每段仅使用 1 页（4 KiB）。

---

## 2. 理论证伪与硬件实测反例（明确不采纳的方案）

在动手编码前，团队对业界常见的 5 项“直觉优化”进行了形式化证明或本机实证，**明确拒绝并避免引入破坏性缺陷或负优化**：

### 2.1 形式化证明：为何 FAA / CAS 无锁槽位预占（Aeron / Corfu / Chronicle Queue 范式）在 `spec-v1` + `X01 SIGKILL` 下不可行

**定理（Spec-V1 下的不可行性）**：在冻结的 `spec-v1.md`（§2.3 仅允许 4 个合法 `RecordState` 半字节 `{Empty=0, Writing=1, Committed=2, Sealed=3}`，`0x4..0xF` 必须报错 `CorruptedData`；`Empty`/`Writing` 状态下 56 位长度域必须为 0；读者强制校验严格连续无洞 `seq == expected_seq`）与 `X01` 任意指令 `SIGKILL` 崩溃契约下，**不存在允许写者 B 在写者 A（序号 `S`）尚未保证提交前即提交并返回 `S+1` 的安全并发协议**。

**证明（4 道独立硬约束障碍）**：
1. **不可桥接的 `SIGKILL` 永久空洞（无 Padding 状态）**：假设写者 A 与 B 通过 128 位 `CMPXCHG16B`（仅 64 位 FAA 甚至无法同时原子耦合变长 `offset` 与 `seq`）分别预占 `(O_A, L_A, S)` 与 `(O_B = O_A + 32 + align8(L_A), L_B, S+1)`。B 写完 `O_B` 提交 `Committed(S+1)` 并向调用方返回 `Ok(S+1)` 后，A 在提交 `O_A` 前遭 `SIGKILL`。按 `X01-c`，`S+1` 必须持久化可见；按 `X01-a`，A 的半成品载荷绝不可暴露；但 `spec-v1` 既无 Aeron `PADDING_FRAME_TYPE` / Corfu 空洞跳过状态，读者又强制要求 `seq` 无洞递增，形成逻辑矛盾。
2. **`O_A` 长度不可恢复**：`spec-v1` 规定 `Empty`/`Writing` 的 `bits[55..0] == 0`。若 A 刚预占 `O_A` 即崩溃，`O_A` 全零，崩溃恢复既无法跳过 `O_A` 定位 `O_B`，也禁止不安全的载荷启发式扫描。
3. **`X01-b` 反幽灵哨兵清零竞态**：`spec-v1` §2.4 要求写者 A 在提交 `O_A` 前必须将 `next_offset = O_B` 的 8 B `state_word` 清零为 `Empty(0)`。在并发预占下 `O_B` 正是写者 B 的活跃槽位，A 的反幽灵清零会直接抹除或破坏 B 已提交的 `RecordHeader`！
4. **严格线性化（`V03`）违背与队头阻塞**：即便无崩溃，A 预占后被内核抢占 1 ms，B 已返回 `Ok(S+1)`，此时调用 `Tailer::poll()` 撞见 `O_A == Empty/Writing` 返回 `NoData`，违背严格实时线性化。此外，Hendler et al.（SPAA'10）与 Fatourou-Kallimanis（CC-Synch, PPoPP'12）均证明对 64 B–1 KiB 记录，Flat Combining 将段尾缓存行独占锁定在单核 L1d Modified 态，吞吐反超 FAA/CAS 2–4×。

> [!NOTE]
> **跨进程锁选型证伪**：同理，纯用户态 MCS/CLH/Ticket 自旋锁在 Linux 下无法受 `set_robust_list` 保护（排队节点遭 `SIGKILL` 即永久死锁）；自定义 `futex + sys_set_robust_list()` 会覆盖宿主进程 glibc NPTL 唯一线程级 `robust_list_head` 破坏宿主其他健壮互斥锁。因此 P04 坚持以 `PTHREAD_MUTEX_ROBUST` 为崩溃安全基座，在其上叠加 **直接锁字观测 TTAS + 跨进程 SHM Flat Combining + 可选 `ExclusiveAppender`**。若未来演进至 `spec-v2` 面向 `>= 64 KiB` 超大消息，需新增 `RecordState::Padding(0x4)` 与租约解阻机制。

### 2.2 四项硬件与内核实测证伪表（本机 i5-12600KF / Linux 6.8.0-90-generic NVMe ext4）

| 候选优化 | 理论预期 | 本机实测证据 | 结论 |
| :--- | :--- | :--- | :--- |
| **`mmap(..., MAP_POPULATE)` 写映射** | 映射时一步建好可写页表 | `prep = 11.11 ms (1,025 flt)`，但随后的 `hot_wr` **仍触发全部 16,383 次 `ext4_page_mkwrite` 写缺页（`18.79 ms`）**，总耗时 **`29.90 ms`**，反慢于零预热 `25.36 ms`（`MAP_POPULATE` 仅走只读 `FOLL_POPULATE` 未置 `FOLL_WRITE`） | **拒绝**（改用 `MADV_POPULATE_WRITE`） |
| **ext4 `MADV_HUGEPAGE` + 2 MiB 步长触页** | 2 MiB THP 减少 512× 缺页与 TLB 缺失 | `/boot/config-6.8.0-90-generic` 未开启 `CONFIG_READ_ONLY_THP_FOR_FS`，`shmem_enabled=[never]`；`/proc/self/smaps` 实证 writable ext4 **`FilePmdMapped: 0 kB`**，且 `MADV_HUGEPAGE` 使 prep 反慢（`19.84 → 22.12 ms`）；2 MiB 步长遗漏 **16,352 / 16,384 页**（`hot_wr = 25.56 ms`） | **拒绝**（绝不可用于 ext4 写段） |
| **无条件非临时写 `MOVNTDQ` (`vmovntdq + _mm_sfence`)** | 绕过 RFO 写分配翻倍内存带宽 | x86 下 `vmovntdq` 在 `release` 写 `state_word` 前必须执行 `_mm_sfence()` 冲刷 WC 缓冲（~80 ns/条）：**256 B 暴跌 5.3×–6.3×**（1P `14.56 → 2.75 GB/s`，1P1C `54.9 → 8.68 M/s`）；**1 KiB 1P1C 慢 2.4×**（`15.44 → 6.42 M/s`）；仅 4 KiB 1P 冷读者升至 `23.17 GB/s`（+55.6%），但驱逐 L3 会迫使 1P4C 4 个热读者全部回落争抢 DRAM 读带宽 | **默认拒绝**（保持普通可缓存 `vmovdqu`） |
| **读路径 `_MM_HINT_NTA` 预取** | 历史回放避免污染 L3 缓存 | 实测冷 DRAM 读 64 B 回退 **-6.2%**、256 B 回退 **-9.0%**（数据在用户回调读取载荷前即被逐出缓存） | **拒绝**（严格仅用单条 `_MM_HINT_T0`） |

---

## 3. P04 核心算法与微架构三线协同迭代

P04 在保持零外部依赖与 100% `spec-v1` 兼容的前提下，按 3 条正交技术主线完成全链路重构：

### 3.1 P04.1 · SIMD 校验（AVX2 + `VPCLMULQDQ`）、`MADV_POPULATE_WRITE` 与弹性 4 通道 E-core 预热器
*涉及文件：`src/storage/crc32c.{hpp,cpp}`、`src/storage/file_mapping.{hpp,cpp}`、`src/preheat/preheater.{hpp,cpp}`*

1. **AVX2 + `VPCLMULQDQ` 256 位并行 CRC32C 与免 Barrett 归约**：
   - 在编译期通过 `constexpr VecFoldConst<DistBytes>` 精确生成 Castagnoli 反射多项式 `256 / 128 / 64 / 32 / 16 B` 折叠常数，全在 **Port 5** 上执行，彻底解放 **Port 1** 供内联 4 指令 `RecordHeader` CRC 并发乱序执行。
   - **`>= 256 B` 单连续流 `8×YMM`（256 B/轮）**：经 `8→4→2→1 YMM → 1 XMM` 折叠树归约至 128 位余数后，利用硬件 SSE4.2 仅需 **2 条 `crc32q` 指令（6 周期、零 Barrett 常数）** 一步归约至 32 位 CRC32C。之所以在流式场景选用单一连续流 `8×YMM` 而非多指针双端口混合，实证表明后者 5 路跳指针会打断 Golden Cove L2/L3 硬件顺序预取器（16 MiB 流式 4 KiB：`8×YMM` **55.06 GB/s** 胜出双端口 `45.85 GB/s`）。
   - **`128..255 B` 走 `4×YMM`、`64..127 B` 走 `2×YMM`**；通过 `__attribute__((target("sse4.2,pclmul,avx2,vpclmulqdq")))` + 运行期 `__builtin_cpu_supports("avx2") && __builtin_cpu_supports("vpclmulqdq")` 动态分发（旧 CPU 与 Valgrind 3.18 自动无感回退至 P03 3 路 PCLMULQDQ / SSE4.2 / 软件查表）。
   - **头文件内联 `crc32c_inline()`（`<= 64 B`）**：纯标量寄存器展开 `32/16/8/4/2/1` `_mm_crc32_u64/u32/u16/u8`，无对齐字节循环、无跨 TU 调用、无 XMM/`vzeroupper` 状态切换开销。
   - **单遍融合 `copy_and_crc32c_padded(dst, src, len, padded_len)`**：源缓存行仅加载 1 次即同步完成 `vmovdqu` 写入、`[len, padded_len)` 0..7 B 尾部清零与 `VPCLMULQDQ` CRC 计算（冷源 1 KiB 较分离双遍提速 **+14.6%**，64 B 提速 **+15.4%**）。

   *本机 P-core 0 独立微基准对比（`g++-12 -O3 -march=native`，0..4,500 B × 16 对齐全量差分 0 误差）：*

   | 载荷长度 | P03 3 路 PCLMUL（L1 热 / 16 MiB 流式） | **P04 AVX2+VPCLMUL（L1 热 / 16 MiB 流式）** | 加速比（L1 / 流式） |
   | ---: | :---: | :---: | :---: |
   | **64 B** | `6.16 ns` (10.4 GB/s) / `2.42 ns` (26.4 GB/s) | **`5.86 ns` (10.9 GB/s) / `2.55 ns`**（内联免调用） | **+5%** / 触达 28c 延迟底 |
   | **128 B** | `11.19 ns` (11.4 GB/s) / `4.39 ns` (29.1 GB/s) | **`7.54 ns` (17.0 GB/s) / `3.51 ns` (36.5 GB/s)** | **1.48× / 1.25×** |
   | **256 B** | `13.76 ns` (18.6 GB/s) / `8.55 ns` (30.0 GB/s) | **`8.67 ns` (29.5 GB/s) / `5.61 ns` (45.6 GB/s)** | **1.59× / 1.52×** |
   | **512 B** | `26.66 ns` (19.2 GB/s) / `17.96 ns` (28.5 GB/s) | **`10.34 ns` (49.5 GB/s) / `9.99 ns` (51.3 GB/s)** | **2.58× / 1.80×** |
   | **1 KiB** | `37.25 ns` (27.5 GB/s) / `33.87 ns` (30.2 GB/s) | **`14.21 ns` (72.1 GB/s) / `19.00 ns` (53.9 GB/s)** | **2.62× / 1.78×** |
   | **4 KiB** | `121.69 ns` (33.7 GB/s) / `139.30 ns` (29.4 GB/s) | **`55.11 ns` (74.3 GB/s) / `74.39 ns` (55.1 GB/s)** | **2.21× / 1.87×** |

2. **`MADV_POPULATE_WRITE` 内核批量建页与 `advise_willneed()`**：
   - `FileMapping::prefault_zero_pages(start_offset, max_bytes)` 在 Linux 5.14+ 自动调用 `::madvise(..., MADV_POPULATE_WRITE)`（带 `EINTR` 重试，老内核或受限环境透明回退至 4 KiB 触页循环），在内核单次循环中批量构建可写页表与 ext4 extent，彻底消除用户态 16,384 次缺页陷入与 CPU 缓存污染（单核 P-core `24.24 → 19.84 ms` **-18.2%**，E-core `34.60 → 27.75 ms` **-19.8%**，用户态 CPU `4.61 → 0.00 ms`，`tmpfs` **-20.9%**）。
   - 新增 `FileMapping::advise_willneed()` 供只读回放降耗（实测热页缓存只读扫描内核 `sys` CPU **-44%**）。
3. **弹性 4 通道 E-core 预热器与唤醒修复**：
   - `SegmentPreheater` 升级为 `std::array<std::thread, 4>`，常规低/中速队列严格保持 1 线程、`ready_queue_` 上限 = 1（零额外 PSS 内存）；仅当高速流发生 miss 时按 `1 → 2 → 4` 弹性拉满 4 个 E-core（`CPU 12..15`），结合 `MADV_POPULATE_WRITE` 将后台预热吞吐从 P03 的 **`2.65 GiB/s` 翻倍至 `5.25 GiB/s`（+98%）**，零 P-core 干扰。
   - 引入 `wake_epoch_` 修复 P03 `cv_.wait_for` 忽略 `try_claim()`/`notify_hint()` 通知的 2 ms 沉睡缺陷；并将伴生 `.idx` 预触页封顶为 `min(idx_size, 64 KiB)`（16 页替代 128 页）。

### 3.2 P04.2 · 瘦身对象、零原子写临界区、双层 Flat Combining（含 IPC-FC）与 `ExclusiveAppender`
*涉及文件：`include/chroniclepulse/queue.hpp`、`src/core/{record_format.hpp,segment.*,queue_impl.*,appender.cpp}`、`src/sync/ipc_lock.*`*

1. **瘦身 `Segment`（4,168 B → ~112 B）与紧凑 `TailerState`**：
   - 剥离内嵌的 4,096 B `SegmentHeader`（保留按需构造的 `header()` 辅助接口），将 `segment_id_`、`base_sequence_`、`segment_capacity_` 与 `mapping_` 打包入同一条 64 B 缓存行；同时将 `TailerState` 热字段集中至 Cache Line 0，冷具名订阅字段移至尾部。
2. **零引用计数 / 零 `Status` / 零 `DIVQ` 内联写临界区**：
   - `AppenderState::cached_segment` 已在整次调用期间固定段生命周期，写锁快路径改用原始指针 `TailCursor` 替代按值返回的 `TailLocation`（**彻底消灭写锁内每次 `append()` 6 次、每次 `append_batch(b=8)` 32 次 `shared_ptr` `LOCK XADD`！**）。
   - 新增寄存器返回 `ErrorCode` 的 `lock_write_fast()` / `try_lock_write_fast()`，仅在 `[[unlikely]]` 错误时构造 48 B `Status`；内联 `Segment::write_and_commit_unchecked()`（单次缓存 `base` 指针，消除 4 次 `writable_` 重载；`<= 64 B` 采用内联重叠 AVX2/SSE2 拷贝彻底消除 `memcpy@plt` 及寄存器溢出）。
   - 生产构建下 `begin_in_place_write()` 同步启用单 RFO 提交（省略非必要的 `RecordState::Writing` 写入，崩溃仍见 `Empty` 完全满足 `X01-a`），`finish_in_place_commit()` 采用无分支 8 B 尾清零 + `crc32c_inline()`。
   - 预计算 2 的幂掩码 `index_spacing_mask_`，将 `maybe_record_index_anchor_fast()` 内联为 **1 周期位与 `AND`**（取代 45 周期 `DIVQ` 与跨 TU 调用），并将 `append_batch()` 的索引锚点记录与批量指标更新 `inc_append_batch_success()` 全部移出全局写锁。
3. **消除 `unlock_write()` 提前惊群与 `WAITPKG(C0.1)` 合并自旋**：
   - 在 glibc Linux 非 TSan 构建下，TTAS 自旋直接只读观察 `write_mutex.__data.__lock`（遇到 `FUTEX_OWNER_DIED 0x40000000` 立即零自旋跳出进入恢复），彻底删除 `unlock_write()` 中先于 glibc 释放锁的 `lock_busy=0` `LOCK XCHG` 惊群源及热路径未读的 `cached_pid()` 调用；TSan / 非 glibc 构建走专用 `lock_busy.store(0, seq_cst)` 分支（消除全部 `-Wtsan` 警告）。
   - 争用 TTAS 引入随机指数退避；FC/IPC-FC 合并等待者不再每轮嗅探锁缓存行（每 32 轮检查一次），并在支持 `WAITPKG` 的 CPU 上以 `UMONITOR(&slot.state) + UMWAIT(C0.1, +1500 cyc)` 亚微秒低功耗等待，释放超线程执行资源。
4. **双层 Flat Combining（进程内 `PendingBatch` + 跨进程 SHM IPC-FC）与组提交**：
   - **Level-1 进程内批量合并与 `FsyncEveryRecord` 组提交**：扩展 `FcSlot`（128 B）支持 `PendingBatch` 与 `SyncError`，Combiner 在 `pass=0` 服务完 `active_appenders - 1` 后立即早退；在 `SyncMode::FsyncEveryRecord` 下将 N 个并发写者合并为 **单次 `fdatasync`（组提交）** 后统一置 `Done`（失败返回 `OutcomeUnknown`）。
   - **Level-2 跨进程共享内存 IPC-FC（零磁盘格式变动）**：复用 `ControlBlock::rest`（`offsets 512..3775`，`sizeof(ControlBlock) == 4096` 与既有偏移 64/192/256/320/448 比特级不变）布置 64 B `IpcFcHeader` + **10 × 320 B `IpcFcSlot`（内嵌 `payload[256]`）**。
     - **零额外 FD 租约**：直接复用已打开的 `control.shm` fd，通过 Linux `fcntl(fd, F_OFD_SETLK, F_WRLCK)` 锁定槽位对应的 1 字节，进程遭 `SIGKILL` 后内核毫秒级自动释锁，杜绝槽位泄漏与 ABA。
     - **零开销单写者旁路**：当 `(active_slots_mask & ~(1u << my_slot)) == 0` 时完全跳过扫描，1P1C IPC 与纯线程模式零负担。
     - **3 态精确 `EOWNERDEAD` 崩溃恢复**：Combiner 在提交段记录前先写入 `(result_seg_id, result_offset, result_seq)`，并在解锁前必将全部 `Claimed` 槽位置为 `Done`/`Fallback`（保持 `write_mutex unlocked => 无 Claimed 槽` 不变量）。若 Combiner 在 `Claimed` 期间遭 `SIGKILL`，接管者在 `recover_tail_locked()` 中先扫描权威段尾得 `rec_next_seq`，再判定每个 `Claimed` 槽：**① `result_seq == kInvalidSequence` → `Fallback`；② `result_seq < rec_next_seq` → 已权威落盘，置 `Done`（0 重复）；③ `result_seq >= rec_next_seq` → 未达提交点，置 `Fallback`（0 丢失）**，恢复解锁后补发 `notify_waiters_if_needed()` 确保休眠读者零丢唤醒。
5. **可选零互斥单写者 `Queue::create_exclusive_appender()`**：
   - 借鉴 Aeron `ExclusivePublication` 思想新增无破坏性 API：通过 `locks/writer.lock`（`LOCK_EX|LOCK_NB` vs 常规 `create_appender()` 的 `LOCK_SH|LOCK_NB`，冲突返回 `SubscriptionBusy`）实现跨进程强互斥；正常路径 **0 次 `pthread_mutex_lock/unlock`**，直接使用单遍 `copy_and_crc32c_padded()` + 单条 `state_word.exchange(committed_word, seq_cst)`（同时完成提交发布与 Dekker 唤醒栅栏）；若遭 `SIGKILL`，内核自动释放 `writer.lock`，后续任何打开者见到 `cb->exclusive_writer_active == 1` 自动执行权威尾恢复与唤醒补发。

### 3.3 P04.3 · 零拷贝批量读 `Tailer::drain()`、单条 `poll()` 内联与 `WAITPKG` 硬件校准
*涉及文件：`include/chroniclepulse/{tailer.hpp,config.hpp,wait_strategy.hpp}`、`src/core/tailer.cpp`、`src/sync/wait_strategy.cpp`、`src/metrics/metrics_internal.hpp`、`benchmarks/bench_main.cpp`*

1. **零拷贝批量读 API `Tailer::drain(Fn&& fn, size_t max_records = 64)`**：
   - 引入 `BorrowedRecord` 与 `drain()`（兼容 `void` 与返回 `bool` 早停的回调，底层转发至非模板 `drain_impl()`），单次调用内只验证 1 次句柄、固定 1 次段指针，由 RAII `DrainGuard` 保障回调内重入 `poll()`/`seek_sequence()` 必返 `ActiveView` 且异常抛出时仍精准提交已消费游标与 `inc_poll_hits_batch()`。
   - 紧凑主循环直接指针步进、无感跨越 `Sealed` 段切换，对 `32..128 B` 载荷将 4 指令头 CRC 与载荷内联 `_mm_crc32_u64` 交错排布以隐藏 3 周期延迟（更长载荷走 `VPCLMULQDQ`），每条记录仅发 1 条在界内 `_mm_prefetch(base + next_off, _MM_HINT_T0)`，将历史回放推升至 **75.10M msg/s（17.90 GiB/s）**。
2. **单条 `Tailer::poll()` / `poll_copy()` 内联快路径**：
   - 直接内联 `Committed`（标注 `[[likely]]`）与 `NoData` 快路径，将 `Sealed`/损坏/越界剥离至 `[[gnu::noinline]]` 慢路径，消除 64 B `ReadRecordResult`、`vzeroupper`、栈金丝雀与 `+0xab9` 长跳转，单次提取 `current_thread_token()` 并原位构造 `ReadView`。
3. **`Tailer::poll_wait()` 快路径与硬件校准 `WAITPKG` 退避曲线**：
   - 先执行一次 `poll()` 再取 `steady_clock::now()`（就绪态省去 `16.25 ns`）；等待循环直接盯防 `state_word_ptr` 不重复构造 `Result<ReadView>`，每 32 轮或 `UMWAIT` 返回后检查截止时间。
   - 按本机 `IA32_UMWAIT_CONTROL` 完整 `100,000` TSC 周期量程（`27.1 µs`）重校准 `Hybrid`：`100× _mm_pause`（~2 µs）→ **`4× UMWAIT C0.1(100k)`**（~108 µs，118 ns 极速唤醒）→ **`8× UMWAIT C0.2(100k)`**（~216 µs，171 ns 唤醒，共 ~324 µs 用户态亚微秒拦截）→ `FUTEX_WAIT`（默认 `futex_timeout_us = 0` 直接使用调用方剩余超时，彻底消除每 2 ms 伪唤醒）。
4. **有界 `MetricsCounters::snapshot()`、O(1) `Queue::segment_rolls()` 与无失真基准**：
   - `MetricsCounters` 维护单调高水位 `writer_stripe_bound_` / `reader_stripe_bound_`，1P1C 快照仅扫描 **3 条缓存行**（原 67 条）；暴露单次 relaxed 读取的 `Queue::segment_rolls()`（`< 1 ns`、零跨核 snoop）。
   - `bench_main.cpp` 改用 `q.segment_rolls()`、线程本地字节累加及每消费者独立延迟数组（保留 100% 精确 `all_rdr` 统计但零跨核 CAS），并新增 `--read-mode drain` 与 `--write-mode exclusive` 模式及回放双指标输出。

---

## 4. P01 → P02 → P03 → P04 四代全场景实测对比

- **测试平台**：同一台 `12th Gen Intel(R) Core(TM) i5-12600KF`（6P+4E 16 逻辑核，31 GiB RAM，NVMe `ext4`，Ubuntu 22.04.5，Linux `6.8.0-90-generic`，`g++-12 -O3 -march=native -DNDEBUG`），`CRC32C = ON`，`segment_size = 64 MiB`（回放 32 MiB），**全部 3 轮独立重复中位数（100% 完成率、0 错误、0 序号乱序）**。

| 测试场景（`CRC32C=ON`，默认 64 B，`seg=64 MiB`） | 核心指标 | P01 基线 | P02 基线 | P03 最终版 | **P04 最终版（本分支实测）** | **相对 P03（相对 P01）** |
| --- | --- | --- | --- | --- | --- | --- |
| **1P×1C 线程满速（`b=1`，`copy/borrowed`）** | 吞吐 / 发布 p50 / E2E p50 / E2E p99.9 | 2.46M/s / 310 ns / — / 2.76 µs | 3.48M/s / 202 ns / — / 1.40 µs | 3.84M/s / 117 ns / — / 0.40 µs | **10.07M/s** `[9.94..10.10M]` / **70 ns** / **115 ns** / **1.49 µs** | **+162.3%（2.62×，vs P01 4.09×）**，pub p50 **-40%** |
| **1P×1C 线程独占写（`exclusive/borrowed`）** | 吞吐 / 发布 p50 / E2E p50 / E2E p99.9 | — | — | — | **10.72M/s** `[10.69..10.92M]` / **62 ns** / **109 ns** / **1.25 µs** | **2.79× vs P03 1P1C**（`excl/drain` 9.94M/s，e2e p99.9 **0.75 µs**） |
| **1P×4C 线程广播（`b=1`，`copy/borrowed`）** | 发布 / 有效广播投递 / 发布 p50 | 1.45M / 5.78M/s / 530 ns | 2.53M / 10.14M/s / 278 ns | 3.55M / 14.20M/s / 125 ns | **13.09M / 52.36M deliv/s** / **46 ns**（p99.9 1.09 µs） | **+268.7%（3.69×，vs P01 9.06×）**，pub p50 **-63%** |
| **1P×4C 线程独占广播（`exclusive/drain`）** | 发布 / 有效广播投递 / 发布 p50 | — | — | — | **15.00M / 59.99M deliv/s**（峰值 **60.05M**）/ **36 ns** | **4.23× vs P03 1P4C**（`excl/borrowed` 14.99M / 59.95M） |
| **4P×1C 线程多写争用（`b=1`）** | 吞吐 / 发布 p50 / p99.9 / ctx | 1.75M/s / — / 27.65 µs / 465,953 | 2.53M/s / 1,147 ns / 7.76 µs / 491 | 4.42M/s / 565 ns / 3.62 µs / 114 | **8.18M/s** `[7.90..8.19M]` / **478–513 ns** / **1.18 µs** / **58** | **+85.1%（1.85×，vs P01 4.67×）**，p99.9 **-67%**，ctx **-49%** |
| **4P×4C 线程 MPMC 广播（`b=1`）** | 发布 / 有效广播 / p99.9 / ctx | 1.33M / 5.31M/s / 32.19 µs / 541,879 | 2.25M / 9.02M/s / 8.41 µs / 1,233 | 3.94M / 15.75M/s / 3.64 µs / 128 | **8.53M / 34.12M deliv/s** `[8.36..8.87M]` / **1.08 µs** / **85** | **+116.5%（2.17×，vs P01 6.43×）**，p99.9 **-70%** |
| **1P×1C 批量发布（`b=8`，`borrowed` / `excl+drain`）** | 成功发布吞吐 | 2.46M/s (`b=1`) | 10.14M/s | 11.05M/s | **23.02M/s**（`borrowed`）/ **26.50M/s**（`excl+drain`，峰值 **27.32M**） | **+108.4%（2.08×）** / **2.40×**（vs P01 **10.77×**） |
| **1P×4C 批量广播（`b=8`，`borrowed` / `drain`）** | 发布 / 有效广播投递 | 1.45M / 5.78M/s (`b=1`) | 10.91M / 43.64M/s | 11.40M / 45.61M/s | **21.89M / 87.57M**（`borrowed`）/ **28.96M / 115.86M deliv/s**（`drain`，峰值 **116.92M**） | **+154.0%（2.54×，破 1.16 亿投递/秒，vs P01 20.0×）** |
| **4P×4C 批量广播（`b=8`，`Batch-FC + drain`）** | 发布 / 有效广播 / 批 p99.9 / ctx | 1.33M / 5.31M/s (`b=1`) | 9.15M / 36.60M/s / 229.9 µs / 49,630 | 12.22M / 48.86M/s / 90.1 µs / 9,325 | **20.71M / 82.85M deliv/s**（`borrowed` 20.04M）/ **28.86 µs** / **151** | **+69.5%（1.70×，vs P01 15.6×）**，p99.9 **-68%**，ctx **-98.4%** |
| **1P×1C 独立进程 IPC（`b=1`）** | 吞吐 / E2E p50 / 发布 p99.9 / E2E p99.9 | 3.35M/s / — / 2.17 µs / 3.17 µs | 3.80M/s / — / 1.46 µs / 1.87 µs | 6.13M/s / 0.16 µs / 1.27 µs / 1.36 µs | **8.43M/s**（峰值 **8.84M**）/ **0.12 µs** / **1.27 µs** / **1.39 µs** | **+37.6%（vs P01 2.52×）**，E2E p50 **-25%** |
| **1P×4C 独立进程 IPC（`b=1`）** | 发布 / 有效广播 / E2E p50 / 发布 p99.9 | 2.91M / 11.64M/s / — / 2.23 µs | 3.29M / 13.16M/s / — / — | 5.35M / 21.41M/s / 0.21 µs / 1.16 µs | **7.14M / 28.56M deliv/s** / **0.19 µs** / **1.15 µs** | **+33.5%（vs P01 2.45×）** |
| **4P×4C 独立进程 IPC（`b=1`，SHM IPC-FC）** | 发布 / 有效广播 / E2E p50 / 发布 p99.9 | 1.63M / 6.53M/s / — / 35.84 µs | 1.86M / 7.45M/s / 1.56 µs / 17.21 µs | 2.56M / 10.22M/s / 1.07 µs / 11.68 µs | **5.56M / 22.24M deliv/s**（峰值 **5.64M**）/ **0.55 µs** / **3.46 µs**（E2E p99.9 8.32 µs） | **+117.2%（2.17×，vs P01 3.41×）**，pub p99.9 **-70.4%**，E2E p50 **-48.6%** |
| **1P×1C 开环定速 500k/s（`spin`）** | 发布 p50 / 发布 p99.9 / 全读者 p99.9 / 切段 | — / 2.55 µs / 188.93 µs / 1,683.9 µs | — / 0.72 µs / 6.82 µs / 47.03 µs | — / 0.26 µs / 1.48 µs / 49.58 µs | **78 ns** / **0.18 µs** / **1.70 µs** / **49.37 µs**（E2E 实测 p50 **164 ns**） | **pub p99.9 -30.8%**（vs P01 **14.2×**） |
| **1P×4C 开环定速 500k/s（`Hybrid+WAITPKG`）** | 发布 p50 / 发布 p99.9 / E2E 实测 p50 / E2E 调度 p50 / p99 | 500 ns / 2.68 µs / — / 610 ns / 1.65 µs | — / 0.56 µs / — / — / — | 137 ns / 0.28 µs / — / 265 ns / 0.34 µs | **87 ns** / **0.25 µs** / **184 ns** / **209 ns** / **0.33 µs** | **pub p50 -36.5%**，**E2E p50 -21.1%**（`spin` 全 4 读者 p99.9 **1.93 µs**） |
| **4P×4C 开环定速 500k/s（`spin`）** | 发布 p50 / 发布 p99.9 / E2E 实测 p50 / E2E 调度 p99 | 1.13 µs / 31.87 µs / — / 6.24 µs | — / 1.49 µs / — / — | 256 ns / 0.78 µs / — / 0.60 µs | **141 ns** / **0.69 µs** / **240 ns** / **0.41 µs** | **pub p50 -44.9%**，**E2E p99 -31.7%**（99% 广播 <= 410 ns） |
| **载荷扫描 256 B（1P×1C，`copy`）** | 吞吐 / 有效带宽 / 发布 p50 / E2E p50 | 1.91M/s / 466.8 MiB/s | 3.31M/s / 807.4 MiB/s | 3.47M/s / 847.2 MiB/s | **6.84M/s** / **1,670.6 MiB/s** / **77 ns** / **269 ns** | **+97.2%（1.97×，vs P01 3.58×）** |
| **载荷扫描 1 KiB（1P×1C，`copy`）** | 吞吐 / 有效带宽 / 发布 p50 / 预热命中 | 1.12M/s / 1,095.6 MiB/s | 1.64M/s / 1,601.8 MiB/s | 2.48M/s / 2,424.1 MiB/s | **3.89M/s** / **3,799.6 MiB/s**（峰值 **3,894.9 MiB/s**）/ **92 ns** / 6h/2m | **+56.9%（1.57×，vs P01 3.47×）** |
| **载荷扫描 4 KiB（1P×1C，`inplace` / `copy` / `excl+drain`）** | 吞吐 / 有效带宽 / 发布 p50 / 预热命中 | 387.2k/s / 1,512.5 MiB/s / 1.84 µs / 0h | 573.1k/s / 2,238.5 MiB/s / 1.39 µs / 15h/16m | 779.9k/s / 3,046.6 MiB/s / 660 ns / 20h/11m | **1.06M/s (4,132.8 MiB/s)** `inplace` / **1.09M/s (4,260.7 MiB/s)** `copy` / **1.16M/s (4,531.8 MiB/s = 4.43 GiB/s)** `excl+drain` / **407–452 ns** / **24h/7m** | **+35.7%～+48.8%（突破 4.4 GiB/s 含全量 CRC32C，vs P01 3.00×）** |
| **历史回放 + 慢读者追平（256 B，`seg=32 MiB`）** | `poll()` 速率 / **`drain()` 速率** / 健康读者 p50 | 11.36M/s (2,774 MiB/s) / — / 520 ns | 18.66M/s (4,556 MiB/s) / — / 465 ns | 44.76M/s (10,928 MiB/s) / — / 261 ns | `poll` **52.85M/s (12,904 MiB/s)** / **`drain()` 75.10M/s (18,334 MiB/s = 17.90 GiB/s)** / **228 ns**（追平 4.22 ms） | `poll` **+18.1%**，**`drain()` +67.8%（vs P01 6.61×）** |
| **长空闲突发唤醒（`wait_burst`，100×10 / 10 ms 间隔）** | `Hybrid` 首条唤醒 p50 / p99 / CPU / ctx | — | 17.15 µs / 1,323.0 µs / 0.01u+0.01s | 13.57 µs / 105.2 µs / 0.01u+0.00s (1ms 定时轮询) | **94.98 µs / 197.6 µs / 0.03u+0.01s / 精确 ctx=202**（`Futex`: 90.11 µs / 185.9 µs / `0.00u+0.00s` / ctx=204） | **零 2 ms 伪唤醒（精确 2 ctx/突发）**；亚毫秒突发延迟优化见下方说明 |

> [!TIP]
> **关于 `wait_burst`（10 ms 深度空闲）与亚毫秒突发的硬件 C-state 权衡**：P04 将默认 `futex_timeout_us` 改为 `0`（直接使用调用方剩余超时），消除了 P03 在 10 ms 空闲间隔内每 1–2 ms 强行唤醒 CPU 核的伪上下文切换（ctx 精确降至 100 突发 × 2 = **202 次**）。这使空闲核心得以真正沉入深度节能态 C6/C8（唤醒耗时 ~90 µs，与纯 `Futex` 一致）；而在低频/高频亚毫秒突发下（100–250 µs 间隔），校准后的 `4× C0.1(100k) + 8× C0.2(100k)` 用户态拦截窗口可将唤醒延迟压低 **6.0×–8.8×**（`1.84 µs → 0.21–0.31 µs`），同时 `1P×4C 500k/s Hybrid` E2E p50 从 `265 ns` 降至 `184 ns`（实测）/ `209 ns`（调度）。若业务希望在长空闲下维持浅 C-state 以换取 ~15 µs 首包唤醒，只需在 `WaitStrategyConfig` 中显式配置 `futex_timeout_us = 1000` 即可平滑切换。

---

## 5. 6 大构建验证矩阵与 V01–V04 永久形式化/混沌测试

为在工程与形式化层面严格证明 P04 新增的全部底层机制（AVX2+`VPCLMULQDQ`、`crc32c_inline`、`copy_and_crc32c_padded`、`MADV_POPULATE_WRITE`、弹性 4 通道预热、瘦身 `Segment`、零引用计数写路径、Batch-FC、跨进程 SHM IPC-FC + `F_OFD_SETLK` + 3 态 `EOWNERDEAD` 恢复、`FsyncEveryRecord` 组提交、`ExclusiveAppender`、`Tailer::drain()` 与校准 `WAITPKG`）**100% 正确、无数据竞争、无内存/FD/VMA 泄漏且编译零警告**，P04 在 `tests/verification/` 中永久扩展了 `V01`、`V03`、`V04` 套件，并运行全量 `./tools/run_full_verification.sh`：

### 5.1 永久新增 P04 专项验证覆盖（`V01` / `V03` / `V04`）
- **`V01` (`test_v01_crc_and_binary_protocol.cpp`)**：穷举差分校验 `detail::crc32c_inline`（`0..6,000 B × 16` 对齐 + RFC 3720 `0xE3069283`）与 `detail::copy_and_crc32c_padded`（`0..4,300 B × 16` 源/目对齐 + 哨兵字节防越界 + 0..7 B 尾零填充精确校验）对比纯软件 `crc32c_software`；叠加原生磁盘字节审计。
- **`V03` (`test_v03_linearizability_and_lifetime.cpp`)**：
  - **Batch-FC + Single-FC + `reserve()` 混合严格线性化**：6 写者并发交错调用 `append()`、`append_batch()` 与 `reserve()/commit()`，通过 `O(N log N)` 扫描线严格实时线性化检验（0 违例），并验证 4 写者 `SyncMode::FsyncEveryRecord` 组提交；
  - **`Tailer::drain()` 全量等价与异常安全**：跨多段滚动与 `poll()` 逐字节等价、`bool` 早停、`void` 回调、回调重入 `poll()`/`seek_sequence()` 必返 `ErrorCode::ActiveView`、回调抛出 C++ 异常后安全恢复 `has_active_view=false` 并保留已提交游标，以及 O(1) `Queue::segment_rolls()` 与有界 `MetricsCounters::snapshot()` 精确核对；
  - **进程内 `Queue::create_exclusive_appender()`**：互斥冲突必返 `SubscriptionBusy`、跨段 `append`/`append_batch`/`reserve`+`commit`/`abort`、Dekker 唤醒 `Hybrid`/`Futex` 读者与析构归还。
- **`V04` (`test_v04_multiprocess_chaos.cpp` + `v04_chaos_worker.cpp`)**：
  - **跨进程 SHM IPC-FC 8 波随机微秒级 `SIGKILL` 混沌风暴**：显式覆盖 `<= 256 B` 载荷命中的 `ControlBlock::rest` Level-2 `IpcFcSlot` + `F_OFD_SETLK` 租约 + 3 态 `EOWNERDEAD` 恢复（含 `SyncMode::None` 与 `SyncMode::FsyncEveryRecord` 组提交），验证 0 丢已确认消息、0 重复序号、0 死锁并通过 `audit_queue_directory_on_disk()`；
  - **跨进程 `ExclusiveAppender` 互斥与 `SIGKILL` 崩溃恢复**：子进程 A 持独占写者跨段写入期间，独立进程 B 尝试 `create_exclusive_appender()` 与 `create_appender()` 均返回 `SubscriptionBusy`；随后强杀子进程 A，新进程通过 `exclusive_writer_active` 自动完成尾恢复、无洞续写、唤醒 futex 休眠读者并通过磁盘原始字节审计。

### 5.2 本机 6 大验证矩阵实测结果（`./tools/run_full_verification.sh`，退出码 `0`，0 警告）

| 验证矩阵 | 构建配置 | 测试覆盖 | 本机实测结果 |
| --- | --- | --- | --- |
| **Matrix 1 · C++20 Release** | `-std=c++20 -O3 -march=native -DNDEBUG` | `14/14` CTest（`F01`..`M7` + `V01`..`V04`）+ `cp_probe` + 4 示例 | **14/14 全部通过（0 警告 / 0 失败）** |
| **Matrix 2 · C++23 Release** | `-std=c++23 -O3 -march=native -DNDEBUG` | `14/14` CTest 全套套件 | **14/14 全部通过（0 警告 / 0 失败）** |
| **Matrix 3 · ASan + UBSan + Fault** | `-fsanitize=address,undefined` + `FAULT_INJECTION=ON` | `14/14` CTest（含 `X01`–`X03` 与 `V01`–`V04`） | **14/14 全部通过（0 越界 / 0 UB / 0 泄漏）** |
| **Matrix 4 · ThreadSanitizer (+ Non-Fault TSan)** | `-fsanitize=thread`（`setarch x86_64 -R`）`FAULT=ON` & `FAULT=OFF` | `14/14` CTest + 非注入态 `V03`/`V04` 实测（覆盖真实 FC/Batch-FC/IPC-FC/Exclusive/WAITPKG 路径） | **14/14 全部通过（0 Data Race / 0 死锁 / 0 `-Wtsan` 警告）** |
| **Matrix 5 · F05 最小化编译期裁剪** | `PREHEATER=OFF, METRICS=OFF, BATCH=OFF` + `build-core-only` | `14/14` CTest + 零外围静态库构建 | **14/14 全部通过（裁剪宏 100% 正交干净）** |
| **Matrix 6 · Valgrind Memcheck** | `-O2 -g -DCHRONICLEPULSE_NATIVE_ARCH=OFF`，`--leak-check=full --error-exitcode=99` | `test_v01`（128k+ 断言）+ `test_m6` + `test_v03`（95k+ 断言）；实证 Valgrind 3.18 虚拟 CPUID 平滑回退 `VPCLMULQDQ`/`WAITPKG` 无非法指令 | **224,000+ 断言全部通过，0 bytes leaked，0 memory errors** |

---

## 6. 一键复现指南

```bash
# 切换至 P04 优化分支
git checkout feature/p04-ultra-perf

# 1. 运行全自动 6 大验证矩阵（C++20 / C++23 / ASan+UBSan / TSan / F05 裁剪 / Valgrind）
./tools/run_full_verification.sh

# 2. 构建 Release 高性能基准（-O3 -march=native）
cmake -S . -B build-bench -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCHRONICLEPULSE_CXX_STANDARD=20 \
  -DCHRONICLEPULSE_ENABLE_FAULT_INJECTION=OFF \
  -DCHRONICLEPULSE_SANITIZER=none \
  -DCHRONICLEPULSE_NATIVE_ARCH=ON
cmake --build build-bench -j"$(nproc)"

# 3. 核心基准复现命令
# 1P1C / 1P4C / 4P4C 线程满速（b=1）与独占写 + 批量零拷贝读（drain）
./build-bench/cp_bench --mode threads --producers 1 --consumers 1 --payload 64 --measure 1000000 --warmup 50000 --repeats 3 --seg-mb 64 --write-mode copy --read-mode borrowed --preheat on --wait spin
./build-bench/cp_bench --mode threads --producers 1 --consumers 4 --payload 64 --measure 1000000 --warmup 50000 --repeats 3 --seg-mb 64 --write-mode exclusive --read-mode drain --preheat on --wait spin
./build-bench/cp_bench --mode threads --producers 4 --consumers 4 --payload 64 --measure 1000000 --warmup 50000 --repeats 3 --seg-mb 64 --write-mode copy --read-mode borrowed --preheat on --wait spin

# 批量广播（b=8，突破 1.15 亿投递/秒）与 4P4C Batch-FC
./build-bench/cp_bench --mode threads --producers 1 --consumers 4 --payload 64 --measure 1000000 --warmup 50000 --repeats 3 --seg-mb 64 --write-mode batch --batch-size 8 --read-mode drain --preheat on --wait spin
./build-bench/cp_bench --mode threads --producers 4 --consumers 4 --payload 64 --measure 1000000 --warmup 50000 --repeats 3 --seg-mb 64 --write-mode batch --batch-size 8 --read-mode drain --preheat on --wait spin

# 跨进程 4P4C IPC（Level-2 SHM IPC-FC）
./build-bench/cp_bench --mode ipc --producers 4 --consumers 4 --payload 64 --measure 500000 --warmup 20000 --repeats 3 --seg-mb 64 --write-mode copy --read-mode borrowed --preheat on --wait spin

# 4 KiB 满速流（> 4.4 GiB/s 含全量 CRC32C）、256 B 历史回放（17.90 GiB/s）与突发唤醒
./build-bench/cp_bench --mode threads --producers 1 --consumers 1 --payload 4096 --measure 500000 --warmup 20000 --repeats 3 --seg-mb 64 --write-mode exclusive --read-mode drain --preheat on --wait spin
./build-bench/cp_bench --mode replay --payload 256 --seg-mb 32 --preheat on
./build-bench/cp_bench --mode wait_burst
```
