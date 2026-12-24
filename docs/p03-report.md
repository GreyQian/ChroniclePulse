# ChroniclePulse P03 深度算法迭代优化与形式化正确性验证报告

[项目首页](../README.zh-CN.md) · [规格说明书](spec-v1.md) · [P01/P02 性能基线报告](benchmark.md) · [API 参考](api.md) · [设计决策](decisions.md)

本文档记录在独立分支 `feature/p03-perf-and-verify` 上，针对 **ChroniclePulse**（零外部依赖 Linux C++20/23 内存映射持久化 MPMC 广播队列）开展的 **P03 算法与微架构深度优化迭代** 及 **V01–V04 全方位深度正确性测试框架** 的设计、反例分析与本机实测验证结果。所有改动 **100% 兼容 `spec-v1.md` 磁盘二进制协议、崩溃恢复契约（`X01`–`X03`）、`ReadView` 零拷贝生命周期契约与 `F05` 编译期裁剪规范**。

---

## 1. 深度剖析发现的 P02 隐藏性能瓶颈

在 P02（`feature/phase1-queue` HEAD `31366da`）基础上，结合 `strace -f -c` 系统调用追踪、`objdump -dC` 热路径反汇编与微架构分析，定位出 7 个关键性能瓶颈：

1. **写锁临界区内的真实内核系统调用（`SYS_getpid`）**：每次 `append()` 持 `write_mutex` 后均调用 `::getpid()` 写入 `writer_pid`；glibc 2.34+ 已移除用户态 PID 缓存，导致每 25,000 次写入在**全局写锁内部**触发 25,003 次真实内核 `syscall`，严重放大锁持有时长与多进程/多线程排队延迟。
2. **串行 `CRC32C` 吞吐受限于 `3 cycle` 数据依赖链与函数调用开销**：
   - `crc32c.cpp` 单路串行 `_mm_crc32_u64` 受限于 Intel Golden Cove 3 周期延迟链（上限 ~2.67 B/cycle），在 `>= 256 B` / `1 KiB` / `4 KiB` 载荷与历史回放校验中成为主瓶颈；
   - 每条记录的 28 B `RecordHeader` CRC 通过通用跨 TU `crc32c()` 计算，未能内联为 4 条无分支寄存器指令。
3. **跨线程/跨进程写锁争用的缓存一致性风暴与同进程串行锁交接**：
   - P02 自适应短自旋每轮直接调用 `pthread_mutex_trylock`（底层为 `LOCK CMPXCHG` 写抢占指令），4 写者自旋时持续向总线广播 RFO（Request For Ownership）打断持锁写者；
   - 同进程多线程写者每次单条抢抢同一 `PTHREAD_MUTEX_ROBUST` 锁，缺乏 **Flat Combining（扁平合并）** 批处理机制。
4. **`RecordHeader` 提交触发 3 次独立 MESI RFO 总线事务**：P02 在生产路径先写 `state_word = Writing`（第 1 次使所有自旋读者 L1 缓存行失效），写完载荷后再写非状态字段与 `Committed`（第 2–3 次缓存一致性交互），并在控制块提示更新中多出冗余 `std::atomic_thread_fence(seq_cst)`（`MFENCE`）。
5. **读者热路径每次借用/析构 `ReadView` 产生 4 次 `LOCK XADD` + 指标原子争用**：
   - `ReadView` 每次构造与析构对 `SegmentPin::ref_count` 和 `TailerState::ref_count` 执行 4 次原子增减；
   - `Segment::inspect_slot()` 每次返回包含 `Status`（内含 `std::string`）的非平凡结构体；
   - `MetricsCounters` 在写者/读者热路径仍使用 `fetch_add`（`LOCK ADDQ`），且超过 16 个读者时发生条带哈希碰撞伪共享。
6. **Linux 6.8 EEVDF 调度器下 `Hybrid` 等待策略长尾毛刺**：`Hybrid` 的 `sched_yield()` 阶段在 Linux 6.8 EEVDF 内核与桌面后台负载下偶发 `1.32 ms` 延迟尖峰；同时 `i5-12600KF` 支持的 **Intel `WAITPKG`（`UMONITOR` / `UMWAIT` / `TPAUSE`）** 用户态亚微秒级低功耗监控指令未被利用。
7. **超 2.5 GiB/s 持续流下的单线程预热追赶极限与热核亲和性干扰**：4 KiB 满速写入（> 2.5 GiB/s）每 ~21 ms 写满一个 64 MiB 段，单预热线程偶发落后（P02 实测 `15h/16m`）；且当主写者绑在 `CPU 0` 时，原 `unpin_from_single_hot_core()` 仅排除 `CPU 0`，后台触页线程仍可能被调度到消费者绑定的其他 P-core 上引发抢占。

---

## 2. 文献调研与 P03 七步增量算法迭代（`4e65a38`..`e453d17`）

所有优化按正交主题拆分为 7 个可独立回溯的 Git 提交：

### 2.1 P03.1（`4e65a38`）：Corsix 3 路并行 `SSE4.2 + PCLMULQDQ` 无进位乘法折叠 CRC32C 与 4 指令内联头校验
- **算法方案**：参考 Peter Cawley（Corsix `fast-crc32`）与 Intel Gopal et al. 论文，对 `>= 256 B` 载荷在编译期检测 `__PCLMUL__` 并通过 `3 × 1024 B` / `3 × 128 B` 三路独立 `_mm_crc32_u64` 流水线并行消除 3-cycle 依赖链，使用 `_mm_clmulepi64_si128`（Castagnoli 多项式预计算 `K1`/`K2` 折叠常数）在寄存器内无损合并三路余数，吞吐从 ~2.6 B/cycle 提升至 **> 8 B/cycle**。
- **内联 4 指令头校验**：在 `record_format.hpp` 中将 28 B `RecordHeader` CRC 特化为 3 条 `_mm_crc32_u64` + 1 条 `_mm_crc32_u32` 纯寄存器内联指令（约 10 cycles），彻底消除每条记录读/写两侧的跨 TU 函数调用与分支。

### 2.2 P03.2（`8d34d51`）：`pthread_atfork` 安全 PID 缓存、TTAS 缓存友好自旋锁与超短临界区
- **`cached_pid()`**：引入进程级原子缓存并通过 `pthread_atfork` child handler 在 `fork()` 后自动失效刷新，彻底消灭写锁内每条消息一次的 `SYS_getpid` 系统调用（`25,003 -> 0`）。
- **TTAS（Test-and-Test-and-Set）写锁自旋**：在 `ControlBlockHandle::lock_write()` 中先以只读 acquire 观察 `cb->writer_pid != 0`（缓存行保持 `MESI Shared`，零总线写流量），仅观察到 `writer_pid == 0` 时才发起 `pthread_mutex_trylock()`，完整保留 `PTHREAD_MUTEX_ROBUST` 的 `EOWNERDEAD` 崩溃恢复语义。
- **超短写临界区与栈上批处理缓冲**：`append()` 与 `append_batch()` 在**获取写锁前**预计算全部载荷 CRC32C（`<= 64` 批采用栈上固定数组，零 `std::vector` 堆分配），移除冗余 `seq_cst` `MFENCE` 与慢路径 `std::ostringstream` 构造。

### 2.3 P03.3（`ddd30f1`）：零原子 `BiasedPin` 偏向引用计数、POD `SlotInspect` 与单写者独立指标条带
- **`BiasedPin` 偏向引用计数**（参考 Choi et al. *Biased Reference Counting* / Linux `local_ref`）：`Tailer` 与 `ReadView` 同线程借用/释放仅读写本地非原子计数器 `local_borrows`（**0 条 `LOCK` 指令**）；当 `ReadView` 跨线程传递析构或 `Tailer` 跨线程移动/关闭时，安全退回原子 `shared_refs` 路径并由 `V03` 跨线程酷刑测试与 TSan 严格验证。
- **POD `ReadRecordResult`**：将 `Segment::inspect_slot()` 返回值改为纯寄存器友好 POD 结构（`ErrorCode + const char*`），消除热路径 `std::string` 构造/析构。
- **单写者专属 Metrics 条带**：为每个存活 `Appender` / `Tailer` 分配独占 64 B 对齐条带（32 槽位图 + 溢出原子槽），热路径使用 `std::atomic_ref::store(val + delta, relaxed)`（x86 编译为普通 `MOV`，无 `LOCK` 前缀，且 C++20 下与并发 `metrics()` 快照完全无数据竞争）。

### 2.4 P03.4（`d9d83e2`）：单 RFO 提交突发（Single-RFO Commit Burst）与进程内 Flat Combining
- **Single-RFO Commit Burst**：生产构建（`FAULT_INJECTION=OFF`）在写载荷期间保持当前槽位头 `[offset, offset+32)` 为 `Empty` 不触碰（自旋读者保持 `MESI Shared` 零总线抖动），先清零 `next_offset` 8 B 防幽灵哨兵（保留 `X01-b`），最后在一次连续 32 B 写突发中填入 `sequence / payload_crc / header_crc / aux` 并 `release` 提交 `state_word`（3 次 RFO 合并为 1 次）。
- **Hendler et al. Flat Combining（SPAA 2010）**：同进程多线程并发调用 `append()` 时，线程先在锁外算完自身 CRC32C 并登记到 `QueueImpl` 的 64 B 隔离合并槽数组（32 槽）；竞争获胜的 Combiner 持一次 `write_mutex` 顺序批量合并提交所有就绪同进程请求（包括自动无缝跨段滚动），其余同进程写者无需争抢内核 robust mutex 即可直接拿到各自的严格单调 `Sequence`；跨进程多写者仍透明走 `control.shm` `PTHREAD_MUTEX_ROBUST` 锁完全互操作。

### 2.5 P03.5（`6baa122`）：Intel `WAITPKG`（`UMONITOR` / `UMWAIT` / `TPAUSE`）亚微秒级用户态等待与反例回退
- **硬件 `WAITPKG` 支持**：运行期通过 `__builtin_cpu_supports("waitpkg")` 自动探测；在 `Tailer::poll_wait()` 的 `Hybrid` 等待阶段对当前槽位 `state_word` 地址执行 `_umonitor` + `_umwait(C0.2 低功耗态, rdtsc + ~12 µs)`。当写者提交 `state_word` 触发缓存行失效时，CPU 硬件在**纳秒/亚微秒级直接唤醒读者**，彻底绕过 Linux 6.8 EEVDF `sched_yield()` 的毫秒级调度毛刺，同时降低超线程兄弟核功耗与执行资源竞争；不支持 `WAITPKG` 的旧 CPU 自动平滑回退至 `_mm_pause` + `futex`。
- **实测捕获并回退的反例**：在 `P03.4` 初版中曾尝试让 `SegmentPreheater::try_claim()` 对正在后台触页的候选段阻塞等待最多 `20 ms`，实测发现 4 KiB 3-way `PCLMULQDQ` 仅需 `~6 ms` 即写满 64 MiB 段，同步等待后台触页反使 `roll_pub p50` 从 `55 µs` 恶化至 `15,073 µs`。`P03.5` 立即将 `try_claim()` 恢复为严格非阻塞 `std::try_to_lock`，恢复 `roll_pub p50 = 48–57 µs`。

### 2.6 P03.6 & P03.7（`34d6b50` + `e453d17`）：按需弹性双通道预热器与高编号后台核亲和性隔离
- **按需双通道弹性扩容（Elastic Dual-Lane Preheater）**：常规负载下严格遵守 `trigger_ratio` 单候选段懒预热（零多余 PSS 内存与次缺页）；一旦 `try_claim()` 检测到超高带宽流（> 1.5 GiB/s）首次跑赢单预热线程，自动弹性开启 `turbo_enabled_` 与第 2 条后台预热线程（最多缓冲 2 个已触页候选段）。
- **高编号后台核亲和性（Housekeeping/E-core Affinity）**：在 `unpin_from_single_hot_core()` 中优先将后台预热触页线程绑定至在线 CPU 的高四分之一区间（如 16 核 `i5-12600KF` 上的 `CPU 12..15` E-core），避免抢占低编号热路径 P-core，并在受限 `cpuset` 环境下自动回退。

---

## 3. 本机实测性能对比（P01 vs P02 vs P03）

- **测试平台**：同一台 `12th Gen Intel Core i5-12600KF`（16 逻辑核，31 GiB RAM，NVMe `ext4`，Ubuntu 22.04.5，Linux `6.8.0-90-generic`，`g++-12 -O3 -march=native -DNDEBUG`），`CRC32C = ON`，`segment_size = 64 MiB`，100% 完成率、0 错误、0 序号乱序。
- **对比口径说明**：下表同时列出同机同日同负载下实测的 **P02 基线**（及文档 P01/P02 基线）与 **P03 最终版** 3 轮独立重复中位数（括号内为峰值或分位数对比）。

| 测试场景（`CRC32C=ON`，默认 64 B，`seg=64 MiB`） | 核心指标 | P01 未优化基线 | P02 优化基线（同机实测 / 报告值） | **P03 最终版（本分支实测）** | **相对 P02 提升（相对 P01）** |
| --- | --- | --- | --- | --- | --- |
| **1P×1C 线程满速（`b=1`）** | 吞吐 / 发布 p50 / 发布 p99.9 / E2E p99.9 | 2.46M/s / 310 ns / 2.26 µs / 2.76 µs | 3.48M/s / 202 ns / 0.40 µs / 1.40 µs | **3.84M/s（峰值 4.11M）** / **117 ns** / **0.21 µs** / **0.40 µs** | **吞吐 +10.5%（峰值 +18.2%，vs P01 +56%）**，**pub p50 -42%**，**E2E p99.9 -71%** |
| **1P×4C 线程广播满速（`b=1`）** | 发布 / 有效广播投递 / 发布 p50 / 发布 p99.9 | 1.45M / 5.78M deliv/s / 530 ns / 2.47 µs | 2.53M / 10.14M deliv/s（报告 3.15M / 12.62M）/ 278 ns / 0.62 µs | **3.55M / 14.20M deliv/s（峰值 3.81M / 15.24M）** / **125 ns** / **0.30 µs** | **吞吐 +40.2% vs 同机 P02（vs 报告 +12.6%，vs P01 2.46×）**，**pub p50 -55%**，**pub p99.9 -52%** |
| **4P×1C 线程多写争用（`b=1`）** | 吞吐 / 发布 p50 / 发布 p99.9 / ctx | 1.75M/s / — / 27.65 µs / 465,953 | 2.53M/s / 1,147 ns / 7.76 µs / 491 | **4.42M/s（峰值 4.61M）** / **565 ns** / **3.62 µs** / **114** | **吞吐 +74.5%（vs P01 2.53×）**，**pub p50 -51%**，**pub p99.9 -53%**，**ctx -77%** |
| **4P×4C 线程 MPMC 广播（`b=1`）** | 发布 / 有效广播 / 发布 p50 / 发布 p99.9 / ctx | 1.33M / 5.31M deliv/s / — / 32.19 µs / 541,879 | 2.25M / 9.02M deliv/s / 1,303 ns / 8.41 µs / 1,233 | **3.94M / 15.75M deliv/s** / **649 ns** / **3.64 µs** / **128** | **吞吐 +74.7%（vs P01 2.96×）**，**pub p50 -50%**，**pub p99.9 -57%**，**ctx -90%** |
| **1P×1C 批量发布（`b=8`）** | 成功发布吞吐 | 2.46M/s（`b=1`） | 10.14M msg/s | **11.05M msg/s（峰值 11.67M）** | **+9.0%（vs P01 4.49×）** |
| **1P×4C 批量广播（`b=8`）** | 发布 / 有效广播投递 | 1.45M / 5.78M deliv/s | 10.91M / 43.64M deliv/s | **11.40M / 45.61M deliv/s（峰值 45.80M）** | **+4.5%（vs P01 7.89×）** |
| **4P×4C 批量广播（`b=8`）** | 发布 / 有效广播投递 / 批 p99.9 / ctx | 1.33M / 5.31M deliv/s | 9.15M / 36.60M deliv/s / 229.9 µs / 49,630 | **12.22M / 48.86M deliv/s（峰值 50.16M）** / **90.1 µs** / **9,325** | **吞吐 +33.5%（vs P01 9.19×，突破 5,000 万条/秒投递）**，**批 p99.9 -61%** |
| **1P×1C 独立进程 IPC（`b=1`）** | 吞吐 / E2E p50 / 发布 p99.9 / E2E p99.9 | 3.35M/s / — / 2.17 µs / 3.17 µs | 3.80M/s / — / 1.46 µs / 1.87 µs | **6.13M/s（峰值 6.17M）** / **0.16 µs** / **1.27 µs** / **1.36 µs** | **吞吐 +61.4%（vs P01 +82.9%）**，**E2E p99.9 -27%** |
| **1P×4C 独立进程 IPC（`b=1`）** | 发布 / 有效广播 / E2E p50 / 发布 p99.9 | 2.91M / 11.64M deliv/s / — / 2.23 µs | 3.29M / 13.16M deliv/s / — / — | **5.35M / 21.41M deliv/s** / **0.21 µs** / **1.16 µs** | **吞吐 +62.6%（vs P01 +83.9%）** |
| **4P×4C 独立进程 IPC（`b=1`）** | 发布 / 有效广播 / E2E p50 / 发布 p99.9 | 1.63M / 6.53M deliv/s / — / 35.84 µs | 1.86M / 7.45M deliv/s / 1.56 µs / 17.21 µs | **2.56M / 10.22M deliv/s** / **1.07 µs** / **11.68 µs** | **吞吐 +37.3%（vs P01 +56.6%）**，**E2E p50 -31%**，**pub p99.9 -32%** |
| **1P×1C 开环定速 500k/s** | 发布 p99.9 / 全读者 p99.9 / 切段尖峰 | 2.55 µs / 188.93 µs / 1,683.85 µs | 0.72 µs / 6.82 µs / 47.03 µs | **0.26 µs** / **1.48 µs** / **49.58 µs** | **pub p99.9 -63.9%**，**全读者 p99.9 -78.3%（vs P01 127×）** |
| **1P×4C 开环定速 500k/s（`Hybrid+WAITPKG`）** | 发布 p50 / 发布 p99.9 / E2E p50 / E2E p99 | 500 ns / 2.68 µs / 610 ns / 1.65 µs | — / 0.56 µs / — / — | **137 ns** / **0.28 µs** / **265 ns** / **0.34 µs** | **pub p99.9 -50.0%（99% 广播端到端延迟 <= 343 ns）** |
| **4P×4C 开环定速 500k/s（`spin`）** | 发布 p50 / 发布 p99.9 / E2E p50 / E2E p99 | 1.13 µs / 31.87 µs / 0.98 µs / 6.24 µs | — / 1.49 µs / — / — | **256 ns** / **0.78 µs** / **335 ns** / **0.60 µs** | **pub p99.9 -47.7%（vs P01 40.9×，99% 广播 E2E <= 603 ns）** |
| **载荷扫描 256 B（1P×1C）** | 吞吐 / 有效带宽 / 发布 p99.9 / E2E p99.9 | 1.91M/s / 466.8 MiB/s / 19.20 µs / 19.33 µs | 3.31M/s / 807.4 MiB/s / — / 0.78 µs | **3.47M/s（峰值 3.51M）** / **847.2 MiB/s** / **0.34 µs** / **0.63 µs** | **吞吐 +4.9%（vs P01 +81.5%）**，**E2E p99.9 -19.2%** |
| **载荷扫描 1 KiB（1P×1C，16 切段）** | 吞吐 / 有效带宽 / E2E p99.9 / 预热命中 | 1.12M/s / 1,095.6 MiB/s / 29.76 µs / — | 1.64M/s / 1,601.8 MiB/s / 20.61 µs / — | **2.48M/s** / **2,424.1 MiB/s** / **2.90 µs** / **15h/1m（93.8%）** | **吞吐 +51.3%（vs P01 2.21×）**，**E2E p99.9 -85.9%（7.1×）** |
| **载荷扫描 4 KiB（1P×1C，`inplace`，31 切段）** | 吞吐 / 有效带宽 / 发布 p50 / E2E p50 / 预热命中 | 387.2k/s / 1,512.5 MiB/s / 1.84 µs / 2.40 µs / 0h | 573.1k/s / 2,238.5 MiB/s / 1.39 µs / 1.76 µs / 15h/16m | **779.9k/s（峰值 782.7k）** / **3,046.6 MiB/s（3.0 GiB/s）** / **0.66 µs** / **0.97 µs** / **20h/11m** | **吞吐 +36.1% vs 同机 P02（vs P01 2.01×，突破 3 GiB/s 含全量 CRC32C）**，**pub p50 -52%** |
| **历史回放 + 慢读者追平（256 B）** | 回放速率 / 有效带宽 / 125k 积压追平耗时 / 健康读者 p50 | 11.36M/s / 2,773.6 MiB/s / 10.98 ms / 520 ns | 18.66M/s / 4,556.4 MiB/s / 7.03 ms / 465 ns | **44.76M msg/s** / **10,927.5 MiB/s（10.67 GiB/s）** / **2.94 ms** / **261 ns** | **回放吞吐 +139.8%（2.40× vs P02，3.94× vs P01）**，**追平耗时 -58.2%** |
| **长空闲突发唤醒（`wait_burst`，`Hybrid`）** | 首条唤醒 p50 / p99 / p99.9 / CPU 占用 | — | 17.15 µs / 1,323.01 µs / 1,507.71 µs / 0.01u+0.01s | **13.57 µs** / **105.22 µs** / **137.23 µs** / **0.01u+0.00s（省 ~99% CPU）** | **p99 -92.0%（12.6× 消除 EEVDF 毫秒级毛刺）**，**p99.9 -90.9%** |

---

## 4. V01–V04 深度正确性测试框架与本机 6 矩阵全量验证

为在理论上与工程上严格证明上述所有底层无锁/微架构优化（3-way `PCLMULQDQ` 折叠、4-op 头校验、Single-RFO 提交突发、`BiasedPin` 偏向引用计数、Flat Combining、`WAITPKG` 唤醒、双通道预热器、PID 缓存）**完全正确、无竞态、无内存/句柄/VMA 泄漏且 100% 满足磁盘格式规范**，新增了独立于业务代码的深度验证框架：

### 4.1 测试框架架构（`tests/framework/` & `tests/verification/`）

1. **`tests/framework/deep_test_framework.hpp`（断言遥测、资源探针与独立磁盘字节审计 Oracle）**：
   - 提供 `CP_SCOPED_TRACE` 上下文回溯栈、精确断言计数器、FD 计数与专门扫描 `/proc/self/maps` 中 `.cpq`/`.idx`/`control.shm` 残留映射的 `count_queue_vmas()` 零 VMA 泄漏检测器；
   - **独立磁盘原始字节审计器 `audit_queue_directory_on_disk()`**：完全绕过 `Queue` / `Segment` / 硬件 `CRC32C` 运行时代码，直接通过 POSIX `open`/`pread` 与纯软件查表 `crc32c_software()` 逐段逐字节验证：`queue.meta`、`SegmentHeader`（`magic`/`version`/`queue_id`/`base_sequence`/`header_crc32c`）、每条 `Committed` 记录的头 CRC + 载荷 CRC + 严格连续 `Sequence` + **0..7 字节对齐填充区必须全为 `0x00`**（验证快速清零无残留脏字节）、段尾 `Sealed` 链与后半段剩余零字节不变量、以及 `SparseIndex` 锚点单调性与偏移回指精确性。
2. **`V01` · `test_v01_crc_and_binary_protocol.cpp`（差分 CRC32C、协议字节级模糊破坏与 `fork()` 安全性）**：
   - 穷举 `0..6,000 B` 全长度 × `0..15` 全部 16 种起始地址偏移的硬件 `PCLMULQDQ`/`SSE4.2` vs 纯软件 `crc32c_software` 差分一致性校验（含 RFC 3720 标准向量 `0xE3069283`）及 50,000 组随机 4-op 内联 `RecordHeader` CRC 差分测试；
   - 多段变长（`0..2,048 B`）真实落盘后的独立原始字节审计；
   - 恶意磁盘损坏模糊测试（非法 `state` 半字节、未知 `flags` 位、非零 `aux`、损坏 `Sealed` 衔接、头/载荷单比特翻转、截断段文件）100% 返回 `CorruptedData` 绝不越界崩溃；
   - `fork()` 子进程 `cached_pid()` 自动失效与跨父子进程 `writer_pid` 隔离验证。
3. **`V02` · `test_v02_stateful_model_property.cpp`（有状态参考模型随机属性测试 / Stateful PBT）**：
   - 构建精确内存参考模型 `ReferenceModel`，在 **6 组随机种子 × 每组 2,200 步随机状态转移** + `FsyncEveryRecord` 持久化模式下，随机交错执行：`append`、`reserve+commit`、`reserve+abort`、`append_batch`（含批中超长部分提交）、匿名/具名订阅（`Earliest`/`Latest`）、`poll`（advance / drop-without-advance 重读）、`poll_copy`、`seek_sequence`（段内、跨段、越界未来序号、损坏/删除 `.idx` 自动重建与无索引线性扫描回退）、`checkpoint()`、崩溃残留孤儿候选段清理及冷启动重开恢复，每步均与 `ReferenceModel` 逐字节比对并在结尾执行原始磁盘审计。
4. **`V03` · `test_v03_linearizability_and_lifetime.cpp`（严格实时线性化检验、`BiasedPin` 跨线程酷刑与条带溢出）**：
   - **`O(N log N)` 扫描线严格线性化检查器（Strict Linearizability Checker）**：6 个并发生产者线程混合高频触发 Flat Combining `append`、`reserve/commit` 与 `append_batch`，记录每次调用的真实物理时间区间 `[t_inv, t_resp]`；验证全部 `Sequence` 构成严格无洞双射 `0..N-1`，且对任意两次不重叠操作 `A.t_resp < B.t_inv` 严格满足 `A.seq < B.seq`（0 次线性化违规），4 个并发消费者读到完全一致的字节流；
   - **`BiasedPin` 跨线程生命周期酷刑测试**：消费者线程借出 `ReadView` 后跨线程移交工作线程异步校验并析构，同时主线程频繁执行 `Tailer` 移动赋值、跨 10+ 次切段与提前调用 `Queue::close()`，结束后断言队列 FD 与 `.cpq`/`.idx`/`control.shm` VMA 精确归零（`count_queue_vmas() == 0`）；
   - **40 并发句柄（`> 32` 条带上限）溢出与归还复用精确计数测试** + **`WAITPKG` / `Hybrid` / `Futex` 抖动突发零丢唤醒压测**。
5. **`V04` · `test_v04_multiprocess_chaos.cpp` + `v04_chaos_worker.cpp`（多进程混合 Flat Combining + 8 波随机微秒级 `SIGKILL` 混沌风暴）**：
   - 多个独立进程（每进程内再开多线程同时触发进程内 Flat Combining 与跨进程 `PTHREAD_MUTEX_ROBUST` 竞争）+ 独立具名订阅检查点消费者进程，连续经历 **8 波随机微秒级 `SIGKILL` 强杀**（精确命中写锁内、段滚动中、检查点原子重命名中与未推进读视图处）；
   - 验证：所有进程确认成功的提交 **100% 零丢失**，`EOWNERDEAD` 自动恢复零死锁，每生产者局部序号严格单调递增，具名消费者重启后满足严格 **At-Least-Once** 且重放窗口有界，最终通过 `audit_queue_directory_on_disk()` 原始磁盘字节审计。

### 4.2 本机 6 大构建与检测矩阵实测结果（`./tools/run_full_verification.sh`）

在本机通过 `./tools/run_full_verification.sh` 一键执行全部 6 个验证矩阵，**全部 100% 通过（退出码 `0`）**：

| 验证矩阵 | 构建配置 | 测试覆盖 | 本机实测结果 |
| --- | --- | --- | --- |
| **Matrix 1 · C++20 Release** | `-std=c++20 -O3 -DNDEBUG` | `14/14` CTest（`F01`..`M7` + `V01`..`V04`）+ `cp_probe` + 示例程序 | **14/14 全部通过（0 失败）** |
| **Matrix 2 · C++23 Release** | `-std=c++23 -O3 -DNDEBUG` | `14/14` CTest 全套套件 | **14/14 全部通过（0 失败）** |
| **Matrix 3 · ASan + UBSan + Fault Injection** | `-fsanitize=address,undefined` + `FAULT_INJECTION=ON` | `14/14` CTest（含崩溃注入 `X01`、`X02`、`X03` 与 `V01`–`V04`） | **14/14 全部通过（0 内存越界 / 0 UB）** |
| **Matrix 4 · ThreadSanitizer（TSan）** | `-fsanitize=thread`（`setarch x86_64 -R`）+ `FAULT_INJECTION=ON` | `14/14` CTest（验证 Flat Combining、`BiasedPin`、单写者 Metrics、`WAITPKG`/Dekker 唤醒） | **14/14 全部通过（0 Data Race / 0 Deadlock）** |
| **Matrix 5 · F05 最小化编译期裁剪** | `PREHEATER=OFF, METRICS=OFF, BATCH=OFF` + `core-only` 静态库 | `14/14` CTest + 纯核心零外围构建校验 | **14/14 全部通过（裁剪宏 100% 正交干净）** |
| **Matrix 6 · Valgrind Memcheck** | `-O2 -g` 无 Sanitizer，Valgrind `--leak-check=full --error-exitcode=99` | `test_v01`（97,298 断言）+ `test_m6` + `test_v03`（126,869 断言） | **224,000+ 断言全部通过，0 bytes leaked，0 memory errors** |

---

## 5. 一键复现指南

```bash
# 切换至 P03 优化与验证分支（原分支 feature/phase1-queue 保持原样未改动）
git checkout feature/p03-perf-and-verify

# 1. 运行全自动 6 矩阵正确性验证（C++20 / C++23 / ASan+UBSan / TSan / F05 裁剪 / Valgrind）
./tools/run_full_verification.sh

# 2. 构建并运行 P03 高性能基准测试
cmake -S . -B build-bench -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_STANDARD=20 \
  -DCHRONICLEPULSE_ENABLE_FAULT_INJECTION=OFF \
  -DCHRONICLEPULSE_SANITIZER=none \
  -DCMAKE_CXX_FLAGS_RELEASE="-O3 -march=native -DNDEBUG"
cmake --build build-bench -j$(nproc)

./build-bench/cp_bench --mode threads --producers 4 --consumers 4 --payload 64 --measure 1000000 --warmup 50000 --repeats 3 --seg-mb 64 --write-mode copy --read-mode borrowed --preheat on --wait spin
./build-bench/cp_bench --mode ipc --producers 1 --consumers 4 --payload 64 --measure 500000 --warmup 20000 --repeats 3 --seg-mb 64 --write-mode copy --read-mode borrowed --preheat on --wait spin
./build-bench/cp_bench --mode replay --payload 256 --seg-mb 32 --preheat on
./build-bench/cp_bench --mode wait_burst
```
