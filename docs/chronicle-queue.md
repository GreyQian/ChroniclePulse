# Chronicle Queue 的一条消息如何写入、发布与重放

[项目首页](../README.md) · [设计提案](design.md) · [Agent 开发计划](plan.md) · [验收指南](acceptance.md)

**阅读基线**　OpenHFT Java 版 [`chronicle-queue-2026.10`](https://github.com/OpenHFT/Chronicle-Queue/commit/efd3638f8868444ba74ede22a10c381f20f4ede8) · 提交 `efd3638` · [上游说明](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/README.adoc)

假设两个生产者分别写入 `A1、A2` 和 `B1、B2`。如果追加日志最终是 `A1 → B1 → B2 → A2`，从头起读的两个订阅者都应按这个顺序看到四条消息。一个订阅者读完 `B2` 时，另一个可以还停在 `A1`。对后一位订阅者，`B1` 仍然可读。

这个例子给出三个可验证的约束。每个生产者内部有序，同一队列的所有读者对顺序达成一致，每位读者有独立进度。并发写入时，另一种满足生产者内部顺序的交错也合法。全序由队列的发布过程决定，不能按生产者的时间戳重新排列。[上游读写语义](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/README.adoc?plain=1#L357-L404)

## 1. 从 Java 公共 API 看对象边界

上游通过目录打开队列，多个线程或同机进程可以访问同一个队列。每个工作线程持有自己的读写句柄。建议按文档上下文、句柄、队列的顺序释放资源。下表中的方法均来自 Java 参考版，ChroniclePulse 的接口与错误处理以[设计文档](design.md)为准。

| 想做什么 | Java 入口 | 调用者需要知道的行为 |
| --- | --- | --- |
| 打开本地队列 | [`ChronicleQueue.single(path)` 或 `singleBuilder(path).build()`](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/src/main/java/net/openhft/chronicle/queue/ChronicleQueue.java#L64-L132) | 建造器可设置滚动周期、映射块大小、索引间距和同步模式。已有目录会参与配置校验，不能假设每个进程能独立改变格式。 |
| 获取追加器 | [`queue.createAppender()`](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/src/main/java/net/openhft/chronicle/queue/ChronicleQueue.java#L178-L194) | 每次返回新句柄，由调用者管理生命周期。避免多线程共用一个追加器，也避免每写一条就重新创建。 |
| 写一条消息 | [`writeBytes(...)`](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/src/main/java/net/openhft/chronicle/queue/ExcerptAppender.java#L18-L50) 或 [`writingDocument()`](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/src/main/java/net/openhft/chronicle/queue/impl/single/StoreAppender.java#L517-L588) | 前者接受已有字节，后者提供上下文，通过 `wire()` 编码。按记录限定可写范围与生命周期。 |
| 取得写入位置 | [`appender.lastIndexAppended()` 与 `queue.lastIndex()`](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/docs/antora/modules/queue-operations/pages/indexing.adoc) | 前者针对该追加器，尚未写入时可能抛异常。后者观察整个队列，空队列返回 `-1`，并发追加时可能很快过时。 |
| 创建订阅 | [`queue.createTailer()` 或 `createTailer(id)`](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/src/main/java/net/openhft/chronicle/queue/ChronicleQueue.java#L134-L172) | 无名订阅默认从头读。相同名字可恢复已有进度。要独立跟踪就使用不同名字，句柄仍由单个线程使用。 |
| 尝试读取 | [`tailer.readingDocument()`](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/src/main/java/net/openhft/chronicle/queue/ExcerptTailer.java#L20-L58) | 先看 `isPresent()`，有记录才访问 `wire()`。无记录时可以稍后重试。默认跳过内部元数据。 |
| 定位与回放 | [`toStart()`、`toEnd()`、`moveToIndex(i)`、`direction(...)`](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/src/main/java/net/openhft/chronicle/queue/ExcerptTailer.java#L71-L170) | 正向 `toEnd()` 定位到已观察到的末条之后，反向定位到末条。`moveToIndex` 成功后下一次读包含目标记录，必须检查返回值。 |
| 使用类型化消息 | [`methodWriter(...)`](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/src/main/java/net/openhft/chronicle/queue/ChronicleQueue.java#L294-L348) 与 [`methodReader(...)`](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/README.adoc) | 将方法调用编码成事件，再按接口分派。行情协议可以借鉴这层适配，通用队列只需理解记录边界和字节。 |

**容易混淆的两个位置。** 处理读上下文时，`tailer.index()` 指向当前消息。上下文正常关闭后，它指向下一次要读的位置。记录处理日志时若在关闭后才取索引，排障时就可能追错一条。[`ExcerptTailer.index()` 契约](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/src/main/java/net/openhft/chronicle/queue/ExcerptTailer.java#L45-L57)

## 2. 多个写者如何发布完整记录

一份队列目录包含按周期滚动的 `.cq4` 数据文件和 `metadata.cq4t` 元数据。文件映射让本机读写者访问共享数据页。写锁协调多个追加器，读者按记录头判断可见性。普通读路径无需获取同一把追加锁。[存储与锁的演变](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/README.adoc?plain=1#L242-L251) · [`TableStoreWriteLock`](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/src/main/java/net/openhft/chronicle/queue/impl/single/TableStoreWriteLock.java#L20-L97)

以未启用双缓冲的普通数据记录为例，沿着源码可以找到以下步骤。

1. **确定写入位置。** [`prepareAndReturnWriteContext`](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/src/main/java/net/openhft/chronicle/queue/impl/single/StoreAppender.java#L550-L588) 获取写锁，检查当前周期，必要时切换文件，再准备上下文。两个追加器不会同时把同一片空间当作自己的记录。
2. **填充变长载荷。** 写入前为文档预留 4 字节头部，其中部分位用于状态。写入完成时才能确定实际长度。读者依据记录头判断是否有数据，不能仅凭映射长度判定可读范围。[上游文档格式说明](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/README.adoc?plain=1#L682-L718) · [读端对记录头的处理](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/src/main/java/net/openhft/chronicle/queue/impl/single/StoreTailer.java#L559-L589)
3. **发布或撤销。** 最外层写上下文关闭时，[`close`](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/src/main/java/net/openhft/chronicle/queue/impl/single/StoreAppender.java#L1244-L1310) 检查回滚标记。正常路径在 [`updateHeaderAndIndex`](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/src/main/java/net/openhft/chronicle/queue/impl/single/StoreAppender.java#L1354-L1397) 先更新记录头，再维护写位置和索引，最后清理并释放锁。主动放弃需要在关闭前标记 `rollbackOnClose()`。Java 异常展开也会调用资源的 `close()`，不能把抛异常本身视作回滚协议。
4. **处理可见记录。** 读者遇到暂无数据时返回空，遇到文件结束标记时尝试切换周期。正常关闭有效数据的读上下文才按读取方向推进，回滚路径可保留读取位置。[周期切换](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/src/main/java/net/openhft/chronicle/queue/impl/single/StoreTailer.java#L340-L389) · [`StoreTailerContext.close`](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/src/main/java/net/openhft/chronicle/queue/impl/single/StoreTailer.java#L1817-L1830)

> [!IMPORTANT]
> **发布可见、介质持久化、业务处理完成是三个不同事件。** 写上下文正常关闭让记录可供读取。上游另有 [`syncMode`](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/src/main/java/net/openhft/chronicle/queue/impl/single/SingleChronicleQueueBuilder.java#L1622-L1642) 配置和 [`sync()`](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/src/main/java/net/openhft/chronicle/queue/impl/single/StoreAppender.java#L1108-L1128) 路径。断电恢复范围取决于实际同步策略及底层存储。读进度与外部业务写入也没有自动组成原子事务。

**对 C++ 的直接启示。** 原子提交关注读者只能看到完整记录。可在填充中途暂停写者，检查所有读者，再分别注入撤销、进程退出和正常提交。还应覆盖记录已发布、索引尚未更新的窗口，确保恢复过程不会漏掉已提交消息。Java 的头部位布局与锁实现属于参考版本的内部细节。

## 3. 为什么能从中间开始读

### 滚动周期、映射块和索引

| 概念 | 作用 | 容易忽略的代价 |
| --- | --- | --- |
| [`rollCycle`](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/docs/antora/modules/configuration/pages/roll-cycle.adoc) | 决定何时切换数据文件。旧周期结束时使用 EOF 标记，后续消息进入新周期。 | 越频繁滚动，越要关注切换时的延迟和文件管理。历史回放依赖旧文件仍在。 |
| [`blockSize`](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/docs/antora/modules/configuration/pages/block-size.adoc) | 调节文件映射块大小。一个周期文件可以跨多个映射块。 | 块切换与文件滚动可能分别触发延迟尖峰，需要分开采样。 |
| [逻辑索引](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/docs/antora/modules/queue-operations/pages/indexing.adoc) | 64 位值编码周期和周期内序号，具体分位取决于滚动策略。 | 跨周期可能出现数值跳跃。不能把索引直接当字节偏移，也不能用两个索引相减推算消息数。 |
| [`SCQIndexing`](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/src/main/java/net/openhft/chronicle/queue/impl/single/SCQIndexing.java#L286-L396) | 通过两级索引找到目标附近的已知位置，再顺序扫描剩余记录。 | 一般而言，增大 `indexSpacing` 减少索引写入和占用，也可能增加定位后的扫描量。 |

例如，假定每隔 8 条建立一个索引项且相应索引完整。要定位周期内序号 19，先找到序号 16 的物理位置，再沿记录边界前进 3 条。对变长消息，无法用序号乘以固定长度来计算目标偏移。这个例子也给出一组有区分度的回放测试点，包括索引命中、索引间隙和跨文件首条。

`toEnd()` 还涉及并发边界。上游明确说明，它与追加操作之间没有原子快照保证，缓存的周期列表可能暂时看不到新文件。若业务要求“从某个精确切点开始”，应保存可验证的逻辑位置，并明确是否包含该位置。[`toEnd()` 的并发限制](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/src/main/java/net/openhft/chronicle/queue/ExcerptTailer.java#L108-L131)

### 有名字的订阅如何续读

[`SingleChronicleQueue.createTailer(id)`](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/src/main/java/net/openhft/chronicle/queue/impl/single/SingleChronicleQueue.java#L715-L762) 通过 [`IndexUpdaterFactory`](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/src/main/java/net/openhft/chronicle/queue/impl/single/namedtailer/IndexUpdaterFactory.java#L26-L98) 区分匿名与命名订阅。普通命名订阅在元数据中关联 `index.<id>`，重开时[从保存的索引定位](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/src/main/java/net/openhft/chronicle/queue/impl/single/StoreTailer.java#L86-L102)。下表用开头的日志演示正常关闭后的效果，假定四条记录均保留且进度已保存。

| 订阅 | 退出前的操作 | 重开后的第一条 |
| --- | --- | --- |
| `audit` | 从头读完 `A1、B1、B2` | `A2` |
| `stats` | 只读完 `A1` | `B1` |
| 匿名 | 同样读完 `A1`，然后销毁句柄 | 新建匿名订阅从 `A1` 重新开始 |

名字标识一份进度。若两个实例复用同名，不能据此推断出消费组负载均衡或互斥领取。上游还说明，主动定位也能改变命名进度，读取方向不会随重启保留。临时排查历史数据时宜另开匿名订阅，以免改动在线订阅的位置。[命名订阅说明](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/README.adoc?plain=1#L1020-L1059) · [上游重启测试](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/src/test/java/net/openhft/chronicle/queue/impl/single/RestartableTailerTest.java)

业务写入成功后、进度更新前发生崩溃，重启可能重放同一消息。反过来，提前保存进度可能让未完成的业务处理被跳过。ChroniclePulse 需要明确何时确认进度，并让调用者能用队列身份和记录位置识别重放。

## 4. Java API 如何映射到 C++ 提案

| Java 参考入口 | C++ 提议入口 | 迁移时需重新确认的行为 |
| --- | --- | --- |
| `singleBuilder`、`createAppender` | `Queue.open`、`Queue.appender` | 按容量切段，校验队列实例和布局版本，句柄由调用者独占 |
| `writeBytes`、`writingDocument` | `append`、`reserve` → `commit` | 普通追加直接返回序号，原位写视图析构时默认取消 |
| `readingDocument` | `poll` → `ReadView` → `advance` | 显式前进，未推进就释放视图时仍可重读 |
| `createTailer(id)` | `subscribe`、`checkpoint` | 同名只允许一个活动持有者，业务成功后显式保存下一位置 |
| `moveToIndex`、`toEnd` | `seek`、从末尾订阅 | 首版按连续序号正向读取，命名进度与临时回放分开 |

具体结果类型、失败路径和所有权见 [C++ 接口草案](design.md)。

## 5. 哪些机制值得带入课题

| 议题 | 参考版提供的依据 | ChroniclePulse 的验证重点 |
| --- | --- | --- |
| 生产者优先 | [追加日志吸收读者积压](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/README.adoc?plain=1#L161-L174)。持续写入依赖可用磁盘，写者仍有竞争与 I/O 开销。 | 暂停一个读者，观察发布速率、快读者延迟和磁盘增长。恢复后核对积压。另测磁盘满和写入失败。 |
| 原地读写 | 通过文档上下文直接操作映射区域。使用已有字节或额外编码缓冲时仍可能有复制。 | 标明减少了哪一次复制。测量视图存活跨越滚动的行为，以及写者在持锁期间填充大消息造成的等待。 |
| 写竞争 | [`doubleBuffer(true)`](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/src/main/java/net/openhft/chronicle/queue/impl/single/SingleChronicleQueueBuilder.java#L1413-L1432) 在竞争时允许先在私有缓冲区编码，再持锁复制。 | 额外复制可能换来更短持锁时间。分别测试短载荷和编码成本高的载荷，与直接写入比较。 |
| 批量提交 | 双缓冲解决单条记录的编码竞争，不能推出多条记录具有事务原子性。 | 独立定义批内可见顺序、失败后已提交数量与最长等待时间。对比吞吐量时同时观察批首消息的排队延迟。 |
| 后台预热 | 该版本的[预触页说明](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/docs/antora/modules/performance/pages/pretouching.adoc) 将手动 `pretouch()` 和自动预加载均列为 Enterprise 功能。[工厂入口](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/src/main/java/net/openhft/chronicle/queue/ChronicleQueue.java#L456-L469) 也标注版本限制。 | 独立设计可关闭的后台预热。重点比较新块首写、滚动窗口的高分位延迟、缺页次数和额外 CPU。 |
| 跨服务器 | [上游使用限制](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/README.adoc?plain=1#L152-L160) 要求本地文件系统，跨主机复制属于 [Enterprise 功能](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/README.adoc?plain=1#L299-L324)。 | 让未来的传输模块通过订阅接口读取已提交记录，另行定义网络确认、断线续传和重复处理。第一阶段验证接口解耦。 |

**预触页还需区分粒度。** 开源实现中的 [`MicroToucher`](https://github.com/OpenHFT/Chronicle-Queue/blob/efd3638f8868444ba74ede22a10c381f20f4ede8/src/main/java/net/openhft/chronicle/queue/impl/single/MicroToucher.java#L41-L113) 尝试触碰当前映射内的下一页，后台方法可请求异步同步。这与提前准备后续映射块或未来周期文件的覆盖范围不同。

参考版的延迟数字依赖其硬件、负载和测量边界。第二阶段需要在同一压力轨迹上对照 Auto Signal 的 SPMC 拓扑，并单独说明持久化、回放及广播语义的差异。具体执行见[对照实验协议](comparison.md)。
