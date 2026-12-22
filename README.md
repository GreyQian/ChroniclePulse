<div align="center">

# ChroniclePulse

**一份追加日志，让每个订阅者按自己的进度读取和回放。**

![目标平台 Linux](https://img.shields.io/badge/platform-Linux-263747?style=flat-square&logo=linux&logoColor=white)
![目标语言 C++20 或 23](https://img.shields.io/badge/C%2B%2B-20%20%2F%2023-1769AA?style=flat-square&logo=cplusplus)
![并发模型 MPMC 广播](https://img.shields.io/badge/model-MPMC%20broadcast-087F78?style=flat-square)
![当前阶段 设计](https://img.shields.io/badge/status-design-D97706?style=flat-square)

[上游 API 分析](docs/chronicle-queue.md) · [设计提案](docs/design.md) · [Agent 开发计划](docs/plan.md) · [开发 Prompt](docs/agent-prompts.md) · [验收指南](docs/acceptance.md) · [对比实验](docs/comparison.md)

</div>

ChroniclePulse 是一个 Linux C++ 消息队列课题，借鉴 [OpenHFT Chronicle Queue](https://github.com/OpenHFT/Chronicle-Queue) 的追加日志模型。第一阶段面向任意二进制消息，验证多线程和同机多进程下的广播、全序与恢复。第二阶段把行情回放接到队列外部，在生产等效压力下与 Auto Signal 对比。

> [!NOTE]
> 当前版本仅含需求、设计与验证方案。尚无可构建的队列、测试结果或性能结论。项目不要求兼容 Chronicle Queue 的文件格式。

## 一条消息会被谁读到

假设两个生产者各发送两条消息。下图展示一种合法的提交顺序。每个订阅者都能读到完整序列，快慢只影响自己的读取位置。

```mermaid
flowchart LR
    A["生产者 A<br/>A1 → A2"] --> L
    B["生产者 B<br/>B1 → B2"] --> L
    L["追加日志 · 提交顺序<br/>0 A1 · 1 B1 · 2 B2 · 3 A2"]
    L --> T["实时订阅<br/>等待序号 4"]
    L --> N["命名订阅<br/>重启后从 2 续读"]
    L --> R["匿名回放<br/>从 0 开始"]
    classDef log fill:#0f766e,stroke:#115e59,color:#fff
    class L log
```

如果命名订阅者已保存「下一条读 2」，它重启后先读 B2，再读 A2。即使它停机，生产者仍可在存储可用时继续追加。序号表示队列内的提交顺序，行情时间戳可以乱序。

## 两阶段交付

| 阶段 | 要回答的问题 | 完成依据 |
| --- | --- | --- |
| **01 · 通用队列** | 多个写者怎样提交变长记录？订阅者能否独立追尾、回放、断点续读？ | [并发与故障验收](docs/acceptance.md)验证每个订阅者的完整序列，给出吞吐、尾延迟和资源基线 |
| **02 · 行情对照** | 在同一生产负载下，单写多读的 Auto Signal 与 ChroniclePulse 各自能承受多大压力？ | [配对实验协议](docs/comparison.md)固定输入与订阅拓扑，分别报告共同能力、额外能力和结果限制 |

### 设计取舍

- **先保证提交正确。** 首版建议串行化写入临界区，读者独立检查已提交记录。写者之间可能竞争，慢读者不参与写入确认。
- **用存储换取回放。** 默认保留全部历史。空间不足时明确报错，禁止静默覆盖。进程内可见、跨进程可见与断电后可恢复分别验证。
- **低延迟要有对照。** 先测普通复制路径，再逐项评估后台预热、借用式读取、原位写入和批量发布，单列首次写入与切段尖峰。
- **隔离行情和传输。** 核心只处理字节、序号和游标。行情编解码、基准工具和未来的跨机转发位于外围，可独立裁剪。

## 从哪里开始

| 读者 | 建议路径 |
| --- | --- |
| 了解 Chronicle Queue | 读 [Java API 与源码分析](docs/chronicle-queue.md)，再看 [C++ 接口与边界](docs/design.md) |
| 接手开发的 Agent | 复制 [启动或续接 Prompt](docs/agent-prompts.md)，按 [开发计划](docs/plan.md) 从 M0 开始，每次完成一个可独立验证的任务 |
| 负责评审或验收 | 先检查 [验收用例和判定规则](docs/acceptance.md)，再核对 [生产压力输入与实验报告](docs/comparison.md) |

生产消息分布、峰值速率、Auto Signal 的交付语义和业务时延预算仍待实测或确认。在这些输入齐备前，合成负载仅用于验证实验方法。
