# ChroniclePulse C++20/23 公共 API 参考手册

[项目首页](../README.md) · [规格说明书](spec-v1.md) · [性能报告](benchmark.md) · [阶段一验收报告](phase1-report.md)

本文档描述 ChroniclePulse 第一阶段核心库（`chroniclepulse_core`，零第三方依赖）的全部公开头文件、接口契约、所有权与生命周期规则、错误码语义、CMake 编译裁剪选项及命令行工具。

---

## 1. 头文件与命名空间

推荐直接包含聚合入口头文件：

```cpp
#include "chroniclepulse/chroniclepulse.hpp"
```

全部公开符号位于 `namespace chroniclepulse`。头文件清单（`include/chroniclepulse/`）：

| 头文件 | 职责 |
| --- | --- |
| `chroniclepulse.hpp` | 聚合头（包含以下全部公开头文件） |
| `version.hpp` | 库版本、磁盘格式版本、默认段大小/最大消息长度/索引步长、特性宏 |
| `types.hpp` | `Sequence`、`SegmentId`、`ByteSpan`、`MutableByteSpan`、`QueueId`、`ErrorCode`、`Status`、`Result<T>` |
| `config.hpp` | `OpenMode`、`ChecksumMode`、`SyncMode`、`WaitStrategyConfig`、`PreheaterConfig`、`BatchOptions`、`QueueConfig`、`StartPosition`、`NamedOpenPolicy`、`SubscribeOptions` |
| `queue.hpp` | `Queue` 队列入口句柄 |
| `appender.hpp` | `Appender` 写入句柄、`WriteReservation` 原位写事务、`BatchResult` |
| `tailer.hpp` | `Tailer` 订阅游标句柄、`ReadView` 零拷贝借用视图 |
| `wait_strategy.hpp` | `WaitStrategy`（BusySpin / Yield / Hybrid / Futex） |
| `metrics.hpp` | `MetricsSnapshot` 进程内运行期统计快照 |
| `platform.hpp` | `probe_platform()`、`probe_filesystem()`、`classify_filesystem_magic()` |

---

## 2. 核心类型与错误模型

### 2.1 基础类型

```cpp
using Sequence        = uint64_t;                // 单队列单调全序（0, 1, 2, ...）
using SegmentId       = uint64_t;                // 逻辑段号（0, 1, 2, ...）
using ByteSpan        = std::span<const std::byte>;
using MutableByteSpan = std::span<std::byte>;

struct QueueId {
    std::array<uint8_t, 16> bytes{};
    bool operator==(const QueueId&) const noexcept = default;
    bool is_zero() const noexcept;
    std::string to_hex() const;                  // 32 位小写十六进制字符串
};
```

### 2.2 `Status` 与 `Result<T>`

热路径不以异常驱动控制流，统一返回 `Status` 或 `Result<T>`（兼容 C++20 与 C++23）：

- `Status::ok()` / `operator bool()`：成功为 `true`。
- `Status::code` / `error_code()`：`ErrorCode` 枚举。
- `Status::sys_errno`：底层 POSIX `errno`（无系统错误时为 0）。
- `Status::certainty`：`OutcomeCertainty::Certain` 或 `OutcomeCertainty::Unknown`。
- `Result<T>::ok()` / `operator bool()`、`value()`、`status()`、`error_code()`。

### 2.3 `ErrorCode` 分类语义

| 错误码 | 含义与调用方处理建议 |
| --- | --- |
| `Ok` | 成功 |
| `NoData` | 非阻塞轮询已追上队尾（区别于 0 字节合法记录） |
| `NotFound` | 队列或命名订阅（`ResumeOnly` 模式）不存在 |
| `AlreadyExists` | 队列（`CreateNew`）或命名订阅（`CreateNew`）已存在 |
| `PermissionDenied` | 目录/文件无写权限，或在 `ReadOnly` 队列上尝试写/建命名订阅 |
| `InvalidArgument` | 非法路径、非法订阅名、无效句柄或越界 `commit(actual_size)` |
| `ConfigMismatch` | 已有队列的 `segment_size` / `max_message_size` / `checksum_mode` 与传入配置冲突，或 `strict_start_match` 不匹配 |
| `UnsupportedFormatVersion` | 不兼容的磁盘格式版本号 |
| `UnsupportedPlatform` | 远程文件系统（NFS/CIFS/FUSE 等）或不支持的平台环境 |
| `MessageTooLarge` / `InvalidLength` | 载荷超过 `max_message_size` 或触发长度计算溢出（不分配序号） |
| `NoSpace` | 存储空间不足（`ENOSPC` / `EDQUOT` / `EFBIG`）；已提交前缀完整保留 |
| `IoError` | 其他底层文件/映射 I/O 错误 |
| `CorruptedData` | 已提交记录头/长度/CRC32C 损坏（绝不静默跳过） |
| `CorruptedIndex` | 稀疏索引损坏（读取时自动回退至段头顺扫，可通过 `rebuild_index` 修复） |
| `CorruptedCheckpoint` | 命名检查点文件损坏、截断或 CRC 失败 |
| `MissingSegment` | 逻辑段链中缺少某一段文件 |
| `QueueIdMismatch` | 跨段或检查点中的 `queue_id` 与队列元数据不一致 |
| `OutOfRange` | `seek()` 目标或检查点位置越过当前队尾 |
| `ActiveView` | 同一 `Tailer` 仍有未推进/未销毁的 `ReadView` 时尝试重复 `poll`/`seek`/`checkpoint` |
| `ActiveReservation` | 同一 `Appender` 仍有未提交/未撤销的 `WriteReservation` 时尝试再次写入 |
| `SubscriptionBusy` | 同名命名订阅已被其他线程或进程独占持有 |
| `SequenceExhausted` | 64 位序号空间耗尽 |
| `Unsupported` | 在命名订阅上调用 `seek*()` 等不支持的操作 |
| `LockUnrecoverable` | 进程共享 Robust Mutex 恢复失败并已标记停写（`ENOTRECOVERABLE`） |
| `OutcomeUnknown` | 无法确认操作是否越过提交点（调用方不应盲目重试） |

---

## 3. 配置结构（`config.hpp`）

### 3.1 `QueueConfig`

```cpp
struct QueueConfig {
    OpenMode open_mode        = OpenMode::CreateOrOpen; // CreateOrOpen | CreateNew | OpenExisting | ReadOnly
    uint64_t segment_size     = 64ULL * 1024 * 1024;    // 必须为 4096 对齐，最小 64 KiB
    uint64_t max_message_size = 1ULL * 1024 * 1024;     // 必须满足单段可容纳至少 1 条记录 + 32 B 封段槽
    uint32_t index_spacing    = 64;                     // 每隔 N 条记录写入 1 个稀疏索引锚点
    ChecksumMode checksum_mode = ChecksumMode::Crc32c;  // None | Crc32c（支持 SSE4.2 硬件加速）
    SyncMode sync_mode        = SyncMode::None;         // None | FsyncSegment | FsyncEveryRecord
    PreheaterConfig preheater{};                        // enabled=false, trigger_ratio=0.70, prefault_pages=true
    bool verify_config_on_open = true;                  // 打开已有队列时强校验核心格式配置一致
    bool allow_tmpfs          = true;                   // 允许本地 tmpfs（/dev/shm），远程 FS 始终拒绝
    bool enable_sparse_index  = true;                   // 辅助稀疏索引开关（关闭仍可顺扫）
};
```

### 3.2 `SubscribeOptions`

```cpp
// 匿名订阅（仅内存进度，支持自由 seek）
auto anon = SubscribeOptions::Anonymous(StartPosition::Earliest());
auto live = SubscribeOptions::Anonymous(StartPosition::Latest());
auto from = SubscribeOptions::Anonymous(StartPosition::AtSequence(100));

// 命名订阅（同机跨进程独占锁 + 显式持久化检查点）
auto named = SubscribeOptions::Named(
    "order_router",
    StartPosition::Earliest(),       // 仅首次创建时生效；恢复时以检查点为准
    NamedOpenPolicy::CreateOrResume, // CreateOrResume | ResumeOnly | CreateNew
    /*strict_start_match=*/false);

// 配置等待策略（BusySpin | Yield | Hybrid | Futex）
named.wait_strategy.type = WaitStrategyType::Hybrid;
```

命名订阅名称约束：长度 `1..64`，仅允许 `[A-Za-z0-9._-]`，不能为 `.` 或 `..`。

---

## 4. 核心类接口与线程安全规则

### 4.1 `Queue`（共享队列句柄）

- **线程安全**：`Queue` 对象可跨线程安全创建多个独立 `Appender` / `Tailer`、查询 `tail_sequence()` / `metrics()` 和调用 `flush()` / `rebuild_index()`；移动构造/赋值与 `close()` 需外部保证不与正在使用该 `Queue` 对象的并发调用重叠。
- **主要方法**：
  - `static Result<Queue> open(const std::filesystem::path& dir, const QueueConfig& config = {})`
  - `Result<Appender> create_appender()`（懒启动后台预热器，只读模式返回 `PermissionDenied`）
  - `Result<Tailer> subscribe(const SubscribeOptions& options = SubscribeOptions::Anonymous())`
  - `Sequence tail_sequence() const noexcept`（下一未提交序号；空队列为 `0`）
  - `std::optional<Sequence> last_sequence() const noexcept`（最后已提交序号；空队列为 `std::nullopt`）
  - `QueueId queue_id() const noexcept`、`directory()`、`config()`、`is_read_only()`
  - `Status flush()`、`Status rebuild_index(SegmentId)`、`Status rebuild_all_indexes()`
  - `MetricsSnapshot metrics() const noexcept`、`void close() noexcept`

### 4.2 `Appender` 与 `WriteReservation`（写入端）

- **线程安全**：每个线程独占自己的 `Appender` 实例；多个 `Appender`（跨线程或跨独立进程）可安全并发写入同一队列，由进程共享 Robust Mutex 串行化提交并生成全局连续递增序号。
- **复制写入（推荐通用与小消息）**：
  - `Result<Sequence> append(ByteSpan payload)`
  - `Result<Sequence> append(std::string_view payload)`
  - 在写锁外完成长度校验与 CRC32C 计算，缩短临界区。
- **原位写入（推荐 >= 1 KiB 大载荷现场编码）**：
  - `Result<WriteReservation> reserve(size_t payload_size)`
  - `WriteReservation::buffer()` 返回直接指向 `mmap` 段内存的 `MutableByteSpan`。
  - `commit()` / `commit(size_t actual_size)` 发布记录并释放写锁；`abort()` 或异常展开触发 `~WriteReservation()` 自动回滚槽位并释放写锁。
  - **注意**：持有 `WriteReservation` 期间占据全局写锁，切勿在预留期间执行阻塞 I/O 或长时间等待。
- **批量写入（条件编译 `#if CHRONICLEPULSE_ENABLE_BATCH`）**：
  - `BatchResult append_batch(std::span<const ByteSpan> payloads, const BatchOptions& options = {})`
  - 单次持锁顺序提交多条记录，**保留逐条可见与非事务部分提交语义**；遇首个错误（如中段超长或 `NoSpace`）立即停止，在 `BatchResult` 中返回 `first_sequence`、`committed_count`、`failed_index` 与 `status`。

### 4.3 `Tailer` 与 `ReadView`（读取端）

- **线程安全**：读者完全无锁，永不争抢写锁；每个线程独占自己的 `Tailer` 实例。
- **借用零拷贝读（推荐）**：
  - `Result<ReadView> poll()`：无新数据时返回 `ErrorCode::NoData`。
  - `Result<ReadView> poll_wait(std::chrono::nanoseconds timeout)`：按 `WaitStrategy` 等待直到可读或超时。
  - `ReadView` 持有对应段的内部引用计数，**即使发生多次切段甚至调用 `Queue::close()` 或销毁 `Tailer`，已借出的 `ReadView` 仍保证有效直到析构**。
  - 调用 `ReadView::advance()` 将所属 `Tailer` 游标推进至 `sequence() + 1` 并解除活跃视图锁定；若直接析构未调用 `advance()`，游标保持原位，下次 `poll()` 重新读到同一条记录。
  - 同一 `Tailer` 同时最多存在 1 个活跃 `ReadView`（否则重复 `poll()` / `seek()` / `checkpoint()` 返回 `ActiveView`）。
- **复制读**：
  - `Result<Sequence> poll_copy(std::vector<std::byte>& out_payload)`：拷贝载荷并在成功后立即推进游标。
- **定位与命名检查点**：
  - `Status seek(Sequence)` / `seek_to_start()` / `seek_to_end()`：仅允许匿名订阅（命名订阅返回 `Unsupported`）；失败不修改当前游标。
  - `Status checkpoint()`：仅允许命名订阅，将当前 `next_sequence()` 以临时文件 + `fsync` + 原子 `rename` + 目录 `fsync` 持久化；**`~Tailer()` 不会隐式保存检查点**，确保应用先完成业务处理再确认（at-least-once 语义）。
  - 元信息查询：`next_sequence()`、`last_checkpointed_sequence()`、`is_named()`、`name()`、`queue_id()`。

---

## 5. CMake 构建与裁剪选项

| CMake 选项 | 默认值 | 说明 |
| --- | --- | --- |
| `CMAKE_CXX_STANDARD` | `20` | 支持 `20` 或 `23` |
| `CHRONICLEPULSE_ENABLE_PREHEATER` | `ON` | 后台段与稀疏索引预热器（`OFF` 时编译为空壳，零后台线程） |
| `CHRONICLEPULSE_ENABLE_METRICS` | `ON` | 进程内 64 B 分片统计计数（`OFF` 时计数为零开销空操作） |
| `CHRONICLEPULSE_ENABLE_BATCH` | `ON` | `Appender::append_batch()` 接口开关 |
| `CHRONICLEPULSE_ENABLE_FAULT_INJECTION` | `OFF` | 测试故障注入暂停点（正式发布构建必须 `OFF`，热路径零开销宏消除） |
| `CHRONICLEPULSE_SANITIZER` | `none` | `none` / `asan_ubsan` / `tsan` |
| `CHRONICLEPULSE_BUILD_TESTS` | `ON` | 构建 CTest 自动化测试集（10 个套件） |
| `CHRONICLEPULSE_BUILD_BENCHMARKS` | `ON` | 构建 `cp_bench` / `cp_bench_worker` |
| `CHRONICLEPULSE_BUILD_EXAMPLES` | `ON` | 构建 6 个独立示例程序 |
| `CHRONICLEPULSE_BUILD_TOOLS` | `ON` | 构建 `cp_probe` 与 `cp_inspect` |

最小核心库构建（仅编译 `libchroniclepulse_core.a`，无任何外围模块）：

```bash
cmake -S . -B build-core-only -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCHRONICLEPULSE_ENABLE_PREHEATER=OFF \
  -DCHRONICLEPULSE_ENABLE_METRICS=OFF \
  -DCHRONICLEPULSE_ENABLE_BATCH=OFF \
  -DCHRONICLEPULSE_ENABLE_FAULT_INJECTION=OFF \
  -DCHRONICLEPULSE_BUILD_TESTS=OFF \
  -DCHRONICLEPULSE_BUILD_BENCHMARKS=OFF \
  -DCHRONICLEPULSE_BUILD_EXAMPLES=OFF \
  -DCHRONICLEPULSE_BUILD_TOOLS=OFF
cmake --build build-core-only
```

---

## 6. 示例程序与命令行工具

### 6.1 示例程序（`examples/`）

| 目标可执行文件 | 源文件 | 演示内容 |
| --- | --- | --- |
| `example_single_thread_basic` | [single_thread_basic.cpp](../examples/single_thread_basic.cpp) | 单线程创建队列、追加与借用读基础用法 |
| `example_multithread_mpmc` | [multithread_mpmc.cpp](../examples/multithread_mpmc.cpp) | 2 写 × 3 读同进程 MPMC 广播与全序核对 |
| `example_ipc_producer` / `example_ipc_consumer` | [ipc_producer.cpp](../examples/ipc_producer.cpp) / [ipc_consumer.cpp](../examples/ipc_consumer.cpp) | 独立多进程跨进程发布与命名/匿名消费 |
| `example_named_replay_demo` | [named_replay_demo.cpp](../examples/named_replay_demo.cpp) | 命名订阅断点续读与匿名全量回放互不干扰 |
| `example_forwarder_export_demo` | [forwarder_export_demo.cpp](../examples/forwarder_export_demo.cpp) | 仅用公开订阅接口导出 `(queue_id, sequence, bytes)` 的外围转发器边界演示（F05） |

### 6.2 CLI 工具（`tools/`）

- `cp_probe <dir>`（[cp_probe.cpp](../tools/cp_probe.cpp)）：探测目标目录文件系统类型、`mmap`/`fallocate`/`flock`、进程共享 Robust Mutex、`CLOCK_MONOTONIC` 与硬件 SSE4.2 CRC32C 支持情况。
- `cp_inspect <queue_dir> [--verify-all]`（[cp_inspect.cpp](../tools/cp_inspect.cpp)）：以只读模式检查队列元数据、`queue_id`、段配置、`tail_sequence` 与全部命名检查点；加 `--verify-all` 时逐条扫描并校验全部已提交记录的 CRC32C 与序号连续性。
