# ChroniclePulse 第一阶段规格说明书（v1 冻结版）

[项目首页](../README.md) · [设计提案](design.md) · [设计决策](decisions.md) · [开发计划](plan.md) · [验收指南](acceptance.md) · [开发进度](progress.md)

> **文档状态**：M0 规格冻结（v1）。本文档将 `docs/design.md` 的提案落实为可判定、可编码、可验收的精确契约。任何对二进制布局、提交点、所有权、错误语义或恢复规则的修改，均须同步更新本文档、`docs/decisions.md` 及对应验收测试。

---

## 1. 目标平台、语言与边界（M0.1）

### 1.1 运行与构建基线

| 维度 | 冻结基线 | 说明与限制 |
| --- | --- | --- |
| 操作系统 | Linux（内核 >= 5.15，已验证 Ubuntu 22.04 / Linux 6.8） | 依赖 `mmap(MAP_SHARED)`、`fallocate`、`flock`、`pthread_mutex`（`PTHREAD_PROCESS_SHARED` + `PTHREAD_MUTEX_ROBUST`）、`futex`、`CLOCK_MONOTONIC` |
| CPU 架构 | x86_64（小端序），代码保持 aarch64 友好 | 要求 64 位无锁原子操作（`std::atomic_ref<uint64_t>::is_always_lock_free == true`），跨进程不同虚拟地址原子通信经 M1.3 实测验证 |
| C++ 标准 | C++20 最低要求，C++23 兼容构建 | 公共错误类型采用自研 `Result<T>`（无需 C++23 `<expected>`），双标准 CI/本地全量通过 |
| 编译器 | GCC 12+（当前验证 GCC 12.3.0）或 Clang 15+ | 开启 `-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow` |
| 构建系统 | CMake >= 3.20 + CTest（Ninja / Make） | 核心库 `chroniclepulse_core` **零第三方依赖**，仅依赖标准 C++ 库与 POSIX/Linux 系统接口 |
| 文件系统 | 本地 POSIX 文件系统（`ext4`、`xfs`、`btrfs`、`tmpfs`） | 通过 `statfs` 探测文件系统魔数；**拒绝**未验证的远程/网络文件系统（NFS、CIFS/SMB、FUSE 未知挂载等） |
| 只读行为 | 支持 `OpenMode::ReadOnly` | 只读句柄仅以 `O_RDONLY` + `PROT_READ` 打开元数据与数据段，不修改任何文件；调用 `appender()` 或命名订阅返回 `PermissionDenied`，绝不静默降级为匿名订阅 |
| 不支持环境 | Windows 原生、非小端序架构、32 位架构、无锁 64 位原子不成立平台、NFS/SMB | 编译期 `static_assert` 或运行期 `probe_platform()` 明确返回 `UnsupportedPlatform` 并拒绝打开，绝不破坏已有目录 |

### 1.2 阶段一范围边界与默认值

| 议题 | 阶段一默认策略 | 影响范围 |
| --- | --- | --- |
| 多写并发协议 | 串行化写入临界区（进程共享且 robust 的 `pthread_mutex_t`），锁外准备输入与校验，读路径完全无锁 | 消除尾部空洞，简化崩溃恢复；高写者并发竞争在 M6/M7 实测评估 |
| 耐久性模式（`SyncMode`） | 默认 `SyncMode::None`（进程内/跨进程通过页缓存立即可见，不逐条 `fsync`）；可选 `SyncMode::FsyncSegment`（切段与元数据同步）与 `SyncMode::FsyncEveryRecord`（逐条 `fdatasync`） | 明确区分「进程间立即可见」与「机器断电持久」，仅在开启同步并通过专项验证时声明对应持久边界 |
| 批量写入（`append_batch`） | 单次持锁按序逐条发布，不保证整批事务原子性；受 `max_batch_messages`（默认 1024）与 `max_batch_bytes`（默认 4 MiB）限制 | 已提交前缀对读者立即可见；中途失败精确返回已提交条数、失败下标与结果确定性 |
| 命名检查点（`checkpoint`） | 显式调用保存下一条待读序号，写同目录临时文件 + `fsync` + `rename` + 目录 `fsync`；句柄析构不隐式保存 | 处理完成到保存前崩溃允许至少一次重放（at-least-once），避免未处理消息被跳过 |
| 校验和（`ChecksumMode`） | 默认开启 `CRC32C`（硬件 SSE4.2 加速，带软件查表回退）；可配置关闭以评估纯吞吐 | 检测载荷、记录头、段头、元数据与检查点损坏 |
| 历史保留 | 默认保留全部历史段，禁止自动删段或静默覆盖；空间不足返回 `NoSpace` | 保证任意慢读者与历史回放语义，磁盘预算由外部运维管理 |

---

## 2. 目录结构与二进制格式（M0.2）

队列对应一个本地目录 `<queue_dir>/`：

```text
<queue_dir>/
├── queue.meta                   # 4096 B 不可变队列元数据（创建时原子写入）
├── locks/
│   ├── init.lock                # flock(LOCK_EX) 串行化首次打开、冷启动与加入
│   └── alive.lock               # 活跃句柄持 flock(LOCK_SH)；冷启动试探 LOCK_EX|LOCK_NB
├── runtime/
│   └── control.shm              # 4096 B 运行时控制区（仅协调，冷启动时从日志重建）
├── segments/
│   ├── seg_0000000000.cpq       # 有序数据段（固定容量 segment_size）
│   ├── seg_0000000001.cpq
│   └── cand_<pid>_<nonce>.tmp   # 未交接候选段/预热段（未封段链接前绝不进入历史）
├── indexes/
│   └── seg_0000000000.idx       # 可重建的稀疏索引（非权威，损坏自动回退顺扫）
└── subscriptions/
    ├── <name>.lock              # flock(LOCK_EX|LOCK_NB) 命名订阅独占持有锁
    └── <name>.ckpt              # 128 B 命名检查点（临时文件+fsync+rename 原子替换）
```

所有持久化字段采用 **固定宽度小端序整数**，禁止依赖编译器默认结构体填充、指针地址或 STL 内存布局。所有 `open()` 均带 `O_CLOEXEC` 防止锁描述符跨 `exec` 意外继承。

### 2.1 队列元数据 `queue.meta`（4096 字节）

| 偏移 | 长度 | 类型 | 字段 | 说明 |
| --- | --- | --- | --- | --- |
| 0 | 8 | `char[8]` | `magic` | `"CPQMETA\0"` |
| 8 | 4 | `uint32_t` | `format_version` | `1`（不匹配返回 `UnsupportedFormatVersion`） |
| 12 | 4 | `uint32_t` | `endian_marker` | `0x01020304u` |
| 16 | 4 | `uint32_t` | `header_size` | `4096` |
| 20 | 4 | `uint32_t` | `checksum_type` | `0 = None`, `1 = CRC32C` |
| 24 | 16 | `uint8_t[16]` | `queue_id` | 128 位随机队列实例 ID（由 `getrandom` 生成） |
| 40 | 8 | `uint64_t` | `segment_size` | 每段固定字节数（页对齐，>= 64 KiB，默认 64 MiB） |
| 48 | 8 | `uint64_t` | `max_message_size` | 单条载荷最大字节数 |
| 56 | 4 | `uint32_t` | `record_alignment` | `8`（记录起始偏移必须为 8 的倍数） |
| 60 | 4 | `uint32_t` | `index_spacing` | 稀疏索引步长（>= 1，默认 64） |
| 64 | 8 | `uint64_t` | `created_time_ns` | 创建时间戳（`CLOCK_REALTIME`） |
| 72 | 4020 | `uint8_t[]` | `reserved` | 全零填充 |
| 4092 | 4 | `uint32_t` | `header_crc32c` | 字节 `[0, 4092)` 的 CRC32C |

**容量约束（创建与打开时强校验）**：
$$4096 + 32 + \text{align\_up}(\text{max\_message\_size}, 8) + 32 \le \text{segment\_size}$$
其中第一个 `4096` 为段头，第一个 `32` 为记录头，末尾 `32` 为预留封段标记（Seal/EOF）空间。保证任何空段至少能完整容纳一条 `max_message_size` 记录及随后的封段标记，**禁止跨段拆分单条记录**。

### 2.2 数据段头 `SegmentHeader`（段文件偏移 `0..4095`，共 4096 字节）

| 偏移 | 长度 | 类型 | 字段 | 说明 |
| --- | --- | --- | --- | --- |
| 0 | 8 | `char[8]` | `magic` | `"CPQSEG1\0"` |
| 8 | 4 | `uint32_t` | `format_version` | `1` |
| 12 | 4 | `uint32_t` | `header_size` | `4096` |
| 16 | 16 | `uint8_t[16]` | `queue_id` | 必须与 `queue.meta.queue_id` 一致 |
| 32 | 8 | `uint64_t` | `segment_id` | 从 `0` 连续递增的段号 |
| 40 | 8 | `uint64_t` | `base_sequence` | 本段首条记录的逻辑序号（段 0 为 `0`） |
| 48 | 8 | `uint64_t` | `segment_capacity` | 必须等于 `queue.meta.segment_size` 且文件实际大小 >= 此值 |
| 56 | 4 | `uint32_t` | `flags` | 保留位（v1 为 `0`） |
| 60 | 4 | `uint32_t` | `header_crc32c` | 字节 `[0, 60)` 的 CRC32C |
| 64 | 4032 | `uint8_t[]` | `reserved` | 全零填充 |

记录区起始偏移为 `kSegmentHeaderSize = 4096`（页对齐且 8 字节对齐）。

### 2.3 记录格式 `RecordHeader`（32 字节，8 字节对齐）

| 偏移 | 长度 | 类型 | 字段 | 说明 |
| --- | --- | --- | --- | --- |
| 0 | 8 | `uint64_t`（原子访问） | `state_word` | 见下表位布局；**唯一发布提交点** |
| 8 | 8 | `uint64_t` | `sequence` | `Committed` 时为逻辑序号（`0 .. UINT64_MAX-1`）；`Sealed` 时为下一段 `next_base_sequence` |
| 16 | 4 | `uint32_t` | `payload_crc32c` | 载荷字节的 CRC32C（无校验模式或空载荷为 `0`） |
| 20 | 4 | `uint32_t` | `header_crc32c` | 对 `(state_word, sequence, payload_crc32c, aux)` 24 字节计算的 CRC32C |
| 24 | 8 | `uint64_t` | `aux` | `Committed` 时为 `0`；`Sealed` 时为 `next_segment_id`（必须等于当前 `segment_id + 1`） |

`state_word` 64 位编码：
- **Bits 63..60（4 位）**：槽位状态 `RecordState`
  - `0x0`：`Empty`（未写入 / 已清空哨兵，读者视为暂无数据）
  - `0x1`：`Writing`（写者正在填充，读者视为暂无数据）
  - `0x2`：`Committed`（已提交、不可变、对读者完整可见）
  - `0x3`：`Sealed`（段尾封段/EOF 标记，引导读者切换至 `aux = next_segment_id`）
  - `0x4..0xF`：非法状态，读者与恢复路径均报 `CorruptedData`
- **Bits 59..56（4 位）**：记录标志位 `RecordFlags`
  - Bit 0 (`0x1`)：`kRecordFlagHasCrc32c`
  - Bits 1..3：保留（v1 必须为 0）
- **Bits 55..0（56 位）**：
  - `Committed` 时为 `payload_length`（支持空载荷 `0`，此时 `state_word != 0`，与 `Empty` 严格区分）
  - `Empty` / `Writing` / `Sealed` 时为 `0`

记录总占用字节数：
$$\text{padded\_len} = (\text{payload\_length} + 7) \ \& \ \sim 7ULL, \quad \text{record\_size} = 32 + \text{padded\_len}$$
载荷位于 `[offset + 32, offset + 32 + payload_length)`，填充字节 `[offset + 32 + payload_length, offset + 32 + padded_len)` 写零。

### 2.4 槽位状态转换图

```mermaid
stateDiagram-v2
    [*] --> Empty: "段预分配零填充 / 前条发布前原子置空下一槽位"
    Empty --> Writing: "写者持锁开始写入或 reserve()"
    Writing --> Empty: "显式 abort / WriteReservation 析构 / 写者崩溃后恢复清理"
    Writing --> Committed: "填充完毕且下一槽位已置 Empty 后，release 写 state_word (唯一提交点)"
    Empty --> Sealed: "剩余空间不足以容纳新记录及封段尾，先准备下一段，再 release 写 Sealed"
    Committed --> Committed: "不可变（禁止覆盖或截断）"
    Sealed --> Sealed: "不可变（永久指向 segment_id + 1）"
```

**严禁的转换**：
- 任何 `Committed` 或 `Sealed` 槽位永不回退或覆写。
- 写者在提交 `O` 前**必须**保证 `next_offset = O + record_size` 满足 `next_offset + 32 <= segment_capacity`，并在发布 `O` 之前将 `next_offset` 处的 `state_word` 置为 `Empty (0)`。此规则彻底杜绝短记录复用被撤销长记录时产生「幽灵记录」（X01-b）。

### 2.5 切段严格顺序（Segment Rolling Protocol）

当持锁写者在当前段 `S` 的尾偏移 `O` 发现 `O + 32 + align_up(len, 8) + 32 > segment_capacity` 时：
1. 计算 `next_id = S + 1`，`next_base_seq = current_next_seq`。
2. 准备候选段：优先认领预热器已验证好的零填充候选文件（M7），否则新建 `segments/cand_<pid>_<nonce>.tmp` 并 `fallocate(0, segment_capacity)`。若 `ENOSPC`/`EFBIG`，清理临时文件并直接返回 `NoSpace`（旧段 `S` 未封段，历史完好，空间恢复后可继续写）。
3. 写入候选段 `SegmentHeader`（含 `queue_id`, `segment_id = next_id`, `base_sequence = next_base_seq`, `segment_capacity`, `header_crc32c`），确保偏移 `4096` 处 `state_word == Empty (0)`。在 `FsyncSegment` / `FsyncEveryRecord` 模式下对候选段执行 `fsync`。
4. 原子链接：`rename(cand_path, "segments/seg_<next_id>.cpq")`（在 `S` 未封段前，即使此前崩溃残留孤立的 `seg_<next_id>.cpq`，也未被任何已发布链引用，由持锁写者安全覆盖）。在同步模式下 `fsync(segments_dir_fd)`。
5. **原子封段发布点**：在旧段 `S` 偏移 `O` 写入 `sequence = next_base_seq`, `aux = next_id`, `payload_crc32c = 0`, `header_crc32c`，然后以 `memory_order_release` 写入 `state_word = kStateSealed`。
6. 更新 `runtime/control.shm` 尾提示为 `(active_segment_id = next_id, tail_offset = 4096, next_seq = next_base_seq, prev_record_offset = 0)`。
7. 继续在新段 `next_id` 偏移 `4096` 写入目标记录。

**权威段链规则**：读者与冷启动恢复**只**从 `seg_0000000000.cpq` 出发，**仅沿已提交的 `kStateSealed` 标记**切换至下一段。未通过封段链接的磁盘文件视为孤立候选段，绝不纳入历史。

### 2.6 运行时控制区 `runtime/control.shm`（4096 字节，Cache-Line 隔离）

- Line 0 (`0..63`)：`magic ("CPQCTRL\0")`, `format_version (1)`, `boot_epoch`, `queue_id[16]`, `initialized`（atomic）, `corrupted`（atomic）
- Line 1–2 (`64..191`)：`pthread_mutex_t write_mutex`（`PTHREAD_PROCESS_SHARED | PTHREAD_MUTEX_ROBUST`）, `last_owner_pid`, `recovery_count`
- Line 3 (`192..255`)：发布尾提示（写者持锁单调推进）：`published_seq_end`, `active_segment_id`, `tail_offset`, `prev_record_offset`, `hint_epoch`
- Line 4 (`256..319`)：跨进程 Futex 等待通道：`notify_seq`（atomic `uint32_t`）, `waiter_count`（atomic `uint32_t`）
- Line 5–6 (`320..447`)：预热器交接槽位（M7.1）：`preheat_state`, `preheat_owner_pid`, `preheated_segment_id`, `preheated_path[64]`
- Line 7 (`448..511`)：损坏诊断信息：`corrupted_segment_id`, `corrupted_offset`, `corrupted_seq`, `corrupted_error`

### 2.7 稀疏索引 `indexes/seg_<id>.idx`

- 64 字节文件头：`magic ("CPQIDX1\0")`, `format_version (1)`, `index_spacing`, `queue_id[16]`, `segment_id`, `base_sequence`, `header_crc32c`。
- 条目数组（偏移 64 起，每条 16 字节）：第 `k` 项对应 `anchor_seq = base_sequence + k * index_spacing`，包含 `uint64_t expected_seq` 与 `uint64_t offset`（写者先写 `expected_seq`，再 `release` 写 `offset`）。
- **验证规则**：读者使用锚点前必须校验 `offset` 合法、对齐、不越界，且数据段 `offset` 处的 `RecordHeader` 为 `Committed`、`header_crc` 正确且 `sequence == anchor_seq`。任一校验失败则无缝回退至段头顺扫，不报错丢数据。

### 2.8 命名检查点 `subscriptions/<name>.ckpt`（128 字节）

- `magic ("CPQCKPT\0")`, `format_version (1)`, `queue_id[16]`, `next_sequence`, `generation`, `saved_time_ns`, `name_len`, `name[64]`, `crc32c`。
- 独占锁：`subscriptions/<name>.lock` 上持有非阻塞 `flock(LOCK_EX | LOCK_NB)`。
- 原子保存：写 `<name>.ckpt.tmp.<pid>.<gen>` -> `fsync(tmp_fd)` -> `close` -> `rename` -> `fsync(subscriptions_dir_fd)`。

---

## 3. 订阅起点、错误分类与故障模型（M0.2）

### 3.1 订阅起点规则

| 订阅方式 | 空队列（尾=0） | 已有记录 `[0, N)`（尾=N） | 说明 |
| --- | --- | --- | --- |
| `Earliest` | `next_seq = 0` | `next_seq = 0` | 从最早可用记录读起 |
| `Latest` | `next_seq = 0` | `next_seq = N`（创建时刻一致快照） | 仅读取切点之后的新提交；并发写入时切点必落在调用期间的某个合法 `published_seq_end` 边界 |
| `AtSequence(s)` | 仅 `s == 0` 合法，`s > 0` 返回 `OutOfRange` | `0 <= s <= N` 合法，`s > N` 返回 `OutOfRange` | 包含目标 `s`；`s == N` 等价于从当前末尾开始 |
| 命名 `ResumeOnly` | 若无 `.ckpt` 返回 `NotFound` | 恢复 `.ckpt` 中 `next_sequence` | 若 `next_sequence > N` 返回 `OutOfRange`；损坏返回 `CorruptedCheckpoint` |
| 命名 `CreateOrResume` | 无 `.ckpt` 时按默认起点创建并**先落盘**再返回 | 已有 `.ckpt` 时恢复；若调用方显式指定不同起点且开启严格校验则报 `ConfigMismatch` | 首次以 `Latest` 创建后立即退出，重启后从保存的 `N` 续读而非 `0` |

### 3.2 错误码分类

| 类别 | 错误码 | 调用方语义 |
| --- | --- | --- |
| 正常/非阻塞无数据 | `Ok`, `NoData` | 非错误；`poll()` 无新记录时返回空结果 |
| 参数与配置错误 | `InvalidArgument`, `ConfigMismatch`, `UnsupportedFormatVersion`, `UnsupportedPlatform`, `Unsupported` | 未修改队列状态 |
| 边界与状态冲突 | `MessageTooLarge`, `InvalidLength`, `OutOfRange`, `ActiveView`, `ActiveReservation`, `SubscriptionBusy`, `SequenceExhausted` | 未分配序号、未推进游标、队列完好 |
| 资源与权限错误 | `NotFound`, `AlreadyExists`, `PermissionDenied`, `NoSpace`, `IoError` | `NoSpace` 保证未提交、不覆盖历史；空间恢复后可续写 |
| 完整性与不可恢复 | `CorruptedData`, `CorruptedIndex`, `CorruptedCheckpoint`, `MissingSegment`, `QueueIdMismatch`, `LockUnrecoverable` | 绝不静默跳过；已提交数据损坏时停写并暴露首个异常位置 |
| 不确定结果 | `OutcomeUnknown` | 如提交已发布但后续 `fsync` 失败，或检查点 `rename` 后目录 `fsync` 失败；调用方需按幂等/去重处理 |

### 3.3 故障模型与可见性/持久性边界

- **基线故障模型**：单进程线程异常/析构、同机多进程任意时刻 `SIGKILL` 崩溃、操作系统保持运行。
- **可见性保证**：`state_word` 的 `release/acquire` 保证进程内及同机跨进程（`MAP_SHARED`）立即可见且绝无半条记录。
- **持久性边界**：`SyncMode::None` 下进程被杀不丢失已入页缓存的已提交记录，但**不承诺**主机突然断电零丢失；`FsyncSegment` / `FsyncEveryRecord` 提供对应同步点之前的介质持久化，并要求检查点持久化不超前于其依赖的持久前缀。

---

## 4. 两写两读手工演算（M0.3）

设定：空队列（`next_seq = 0`，`seg_0` 偏移 `4096` 为 `Empty`）。写者 `W1` 计划发送 `A1, A2`，写者 `W2` 计划发送 `B1, B2`；读者 `R1`（实时/快读者，命名 `"r1"`），读者 `R2`（慢读者，命名 `"r2"` 或匿名）。

### 算例 1：正常并发交错（Normal Interleaving）

1. `W1` 抢得写锁，写入 `A1` 于偏移 `4096`，置下一槽位 `Empty`，`release` 提交 `seq = 0`，释放锁，返回 `0`。
2. `W2` 抢得写锁，写入 `B1` (`seq = 1`) 与 `B2` (`seq = 2`)，先后返回 `1, 2`。
3. `W1` 抢得写锁，写入 `A2` (`seq = 3`)，返回 `3`。
4. **合法交错判定**：满足 `seq(A1)=0 < seq(A2)=3` 且 `seq(B1)=1 < seq(B2)=2`；全序为 `[0:A1, 1:B1, 2:B2, 3:A2]`。
5. `R1` 连续 `poll -> advance` 读完 `0..3`，内存 `next_seq = 4`，再 `poll` 得 `NoData`。
6. `R2` 慢速仅读完 `0:A1` 并 `advance`，内存 `next_seq = 1`；此时 `W1/W2` 均已不受阻地完成写入。后续 `R2` 继续读取，必依次得到 `[1:B1, 2:B2, 3:A2]`。
7. **结论**：`R1` 与 `R2` 得到的有序字节序列完全一致；队列 `published_seq_end = 4`，下一可用序号为 `4`。

### 算例 2：原位写取消与短记录复用尾槽（Cancellation & Tail Slot Reuse / X01-b）

前提：已提交 `[0:A1]`，当前尾槽偏移 `O1 = 4136`（`next_seq = 1`）。
1. `W1` 调用 `reserve(256)`：持写锁，在 `O1` 写入 `state_word = Writing`，并在载荷区 `[O1+32, O1+288)` 刻意填入伪造的合法 `Committed` 记录头字节（恰好落在 `O1+40` 处）。
2. 此刻 `R1`、`R2` 轮询 `O1`：读得 `state_word == Writing` -> 返回 `NoData`，仅可见 `[0:A1]`。
3. `W1` 放弃写入（调用 `abort()` 或异常析构 `WriteReservation`）：将 `O1->state_word` 置回 `Empty (0)`，释放写锁。注意 `O1+40` 处仍残留伪造字节，但不可达。
4. `W2` 调用 `append("B1")`（长度 8 字节，`record_size = 40`，`next_offset = O1 + 40`）：
   - 持写锁，验证尾槽 `O1` 为 `Empty`，分配候选序号 `seq = 1`。
   - 写入 `B1` 载荷与头信息。
   - **关键步骤**：将 `O1 + 40` 处的 `state_word` 原子清零为 `Empty (0)`（覆写掉伪造记录头！）。
   - `release` 写 `O1->state_word = Committed(len=8)`，更新尾提示至 `(O1+40, next_seq=2)`，释放锁。
5. `R1`、`R2` 轮询 `O1`：读得 `[1:B1]`，推进到 `O1 + 40`，`acquire` 读得 `Empty (0)` -> `NoData`。
6. **结论**：可见序列严格为 `[0:A1, 1:B1]`，无幽灵记录；下一序号 `2`；重开队列后结果完全一致。

### 算例 3：写者填充载荷中途死亡（Crash Before Commit / X01-a）

前提：已提交 `[0:A1, 1:B1]`，当前尾槽偏移 `O2`，`next_seq = 2`。
1. `W1` 持写锁开始写 `A2`：在 `O2` 置 `Writing`，写入一半载荷后进程被 `SIGKILL`。
2. `R1` 此时轮询 `O2`：见 `Writing` -> 返回 `NoData`。可见序列保持 `[0:A1, 1:B1]`，绝无半条消息。
3. **路径 A（活恢复）**：`W2` 发起 `append("B2")`，`pthread_mutex_lock` 返回 `EOWNERDEAD`。`W2` 校验前序边界 `(O2, next_seq=2)`，发现 `O2` 为 `Writing`，将其重置为 `Empty`，调用 `pthread_mutex_consistent`，随后在 `O2` 正常写入并提交 `seq = 2:B2`。
4. **路径 B（冷启动）**：所有进程退出后重启，新打开者获 `init.lock` 与 `alive.lock(LOCK_EX|LOCK_NB)`，扫描段链至 `O2` 见 `Writing`，重置为 `Empty`，重建 `control.shm`，下一可用序号为 `2`。
5. **结论**：`A2` 未提交且永不可见；`W2` 接管后可见序列为 `[0:A1, 1:B1, 2:B2]`，下一序号 `3`；无死锁。

### 算例 4：状态已发布但更新尾提示/返回前死亡（Crash After Commit / X01-c）

前提：已提交 `[0:A1]`，尾提示 `(seg=0, off=O1, next_seq=1)`。
1. `W1` 持写锁写入 `A2` 于 `O1`，置 `O1_next` 为 `Empty`，执行 `release` 将 `O1->state_word` 置为 `Committed(seq=1)`。
2. 在更新 `control.shm` 尾提示前（或在更新后向调用方返回前），`W1` 进程被 `SIGKILL`。调用方未收到成功回执，记录 `A2` 为**结果未知（Unknown）**。
3. 此时 `R1` 轮询 `O1`：直接从共享映射 `acquire` 读到 `Committed(seq=1, A2)`，即可消费 `A2`！
4. `W2` 发起 `append("B1")`，收到 `EOWNERDEAD`。`W2` 从尾提示 `(O1, next_seq=1)` 向后顺扫：
   - 发现 `O1` 已经是合法的 `Committed` 记录（`seq = 1`，CRC 校验通过）！
   - **绝不覆盖 `O1`**，将尾位置推进至 `O1_next = O1 + record_size(A2)`，`next_seq = 2`。
   - 检查 `O1_next` 为 `Empty`，更新 `control.shm` 尾提示至 `(O1_next, next_seq=2)`，调用 `pthread_mutex_consistent`。
   - 在 `O1_next` 写入并提交 `B1` (`seq = 2`)。
5. **结论**：已提交的 `A2` 恰好保留一次；所有读者看到 `[0:A1, 1:A2, 2:B1]`；下一序号 `3`。合法结果集规则：对无回执的 `A2`，若故障发生在发布前则出现 0 次，发布后则出现 1 次；无论哪种情况，一旦出现即全员一致且序号连续。

### 算例 5：命名读者处理完成且推进内存游标、但未 `checkpoint()` 即崩溃（X02）

前提：队列已提交 `[0:A1, 1:B1, 2:B2, 3:A2]`。
1. 命名订阅 `R1("audit")` 首次从 `Earliest` 创建 -> 立即持久化 `next_sequence = 0`（gen=1）。
2. `R1` 读 `0:A1` -> 业务处理 -> `advance()`（内存=1）；读 `1:B1` -> 业务处理 -> `advance()`（内存=2）-> 调用 `checkpoint()` -> 持久化 `next_sequence = 2`（gen=2）。
3. `R1` 读 `2:B2` -> 业务处理成功 -> `advance()`（内存=3），**尚未调用 `checkpoint()`** 时 `R1` 进程崩溃（`SIGKILL`）。与此同时 `R2("stats")` 仅处理并保存 `next_sequence = 1`，匿名读者 `R3` 从 `0` 回放到 `4`。
4. `R1("audit")` 重启并重连同名订阅：
   - 内核已释放崩溃进程的 `audit.lock`，新进程成功独占 `audit.lock`。
   - 读取 `audit.ckpt`（gen=2, `next_sequence = 2`），校验 `queue_id` 与 `2 <= 4`。
   - `R1` 重启后的第一条读取为 `2:B2`（重放一次，业务凭 `(queue_id, seq=2)` 去重），接着读 `3:A2`。
   - `R2("stats")` 重启后从 `1:B1` 续读；`R3`（匿名）不影响 `audit` 与 `stats` 的检查点。
5. **检查点保存窗口判定**：
   - 临时文件写入中途或 `rename` 前崩溃 -> 重启读得完整旧版（`next_sequence = 2`）。
   - `rename` 后、目录 `fsync` 前崩溃 -> 合法结果集为完整旧版（`2`）或完整新版（`3`），绝不允许半截损坏文件被静默接受。
   - `checkpoint()` 返回 `Ok` 后崩溃 -> 必须从新版（`3`）开始。

---

## 5. M0 交付检查清单

- [x] M0.1：语言基线（C++20/23）、Linux 架构、编译器、本地文件系统、只读行为与不支持环境已冻结并记录理由。
- [x] M0.2：所有磁盘与运行时二进制格式、空载荷、最大长度、序号范围、唯一提交点、切段顺序、订阅起点、错误分类、故障模型与状态转换图已冻结。
- [x] M0.3：五个两写两读算例完成手工演算，每个场景的可见序列、下一序号、重启位置与合法结果集合均可直接判定。
- [x] 默认策略明确：锁（`PTHREAD_PROCESS_SHARED` + `PTHREAD_MUTEX_ROBUST`）、耐久性（默认 `None`，可选 `FsyncSegment`/`FsyncEveryRecord`）、批量（逐条原子、非整批事务）、检查点（显式保存、at-least-once）均已明确定义及标注影响范围。
