# SDBus Spec 01 — Core API 接口模型（定稿）

本章只定模型与契约，不定内存布局与算法（归 spec 04 / L3）。

## 1. 实例模型

- 所有运行期 API 第一个参数为显式实例：`sdbus_t*`（opaque）。
- 支持创建多个实例（多站点 / 测试隔离由调用者自行组织）。
- 单实例是调用者用法，不在 API 层区分，仅在 example 演示。

## 2. 构建期状态机

```
BUILD → freeze() → RUN → deactivate() → DEAD
```

- BUILD：注册域 / 信号 / 布局策略，数据结构可动态构建。
- freeze()：生成运行期只读结构（名字表 / 布局 / 元数据），此后不可变。
- RUN：实时读写路径，全部使用 handle；运行期只读查询接口可用。
- deactivate()：关闭实例并进入 DEAD；不释放池，已 pin 的 snapshot 仍可读。
- DEAD：不可重新 freeze 或修改布局；释放所有 snapshot 并停止 API 调用后 destroy。
- 布局变化通过创建新实例完成；需要切换时由上层协调新旧实例，不在原实例复用池。

静态头文件注册与 YAML + 代码生成两种配置方式均产出同一 BUILD 入口，
运行期 Core 无差异。

## 3. 标识与寻址

- **信号用字符串名标识**；字符串→handle 解析只发生在初始化阶段。
- freeze 时 key 全集已知，构建**只读**名字表（建议完美 hash：无冲突、确定性、可校验）。
- lookup 运行期保留，仅供调试 / 启动期 / 非热路径；实时路径禁止依赖 lookup，
  应用代码在初始化后直接持有 handle。
- **handle = opaque 指针**（不完全类型 `typedef struct sdbus_*_s* sdbus_*_t`，
  定义藏在 .c）：不可伪造、进程内天然唯一、解引用可校验。
- **handle 仅本进程内有效**：跨进程 / 跨启动 / 持久化只允许携带名字，
  接入方自行 lookup 取本进程 handle；跨边界传 handle 视为未定义行为。
- 名字最大长度受限，编译期 assert 校验。

## 4. 数据组织：域为唯一组织

- **域（Domain）是最小一致性与所有权单元**（对标 SunSpec 模块 / 寄存器域）。
  一个域仅允许一个生产者，规则上消灭同域多写竞争。
- 原「设备→部件→测点」树不再作为独立寻址组织；部件层级等业务语义降为
  域 / 信号的**元数据标签**（可查询、可过滤，不参与寻址）。
- **槽位降为域内布局策略**，freeze 时静态选定：
  - 连续区段布局：域为定长连续内存，整域 memcpy，快照友好，可 mmap；
  - 指针表布局：测点独立条目，支持跨设备聚合域等灵活场景。
- 测点条目定长（type + value + quality + timestamp 语义），运行期零分配、可 mmap。

## 5. 并发模型（唯一机制）

- **唯一并发协议**：引用计数 pin/unpin + 后台 buffer 池 + 原子前台指针。
  无全局锁、无 seq 校验重试协议（后者仅属于 mmap 旁路契约，见 §8）。
- 读端 pin = 单条原子递增；多个读者可同时 pin 同一版本，读路径完全并行。
- 被提交切换时仍被 pin 的版本不参与复用，计数归零后 buffer 回池；
  buffer 池大小 freeze 时按配置确定。

## 5a. Core = 纯被动原语库（无线程、无节奏）

- **Core 不创建任何线程**，所有 API 在调用者上下文内同步完成。
- 融合节奏、切片周期（如 RTDB 的 10ms tick / N×10ms）、是否切片，
  均为**上层应用的策略**，不进 Core。
- 快照切换由宿主显式驱动：

```c
sdbus_status_t sdbus_commit(sdbus_t*);   /* 后台buffer→原子切前台，一次调用内完成 */
```

- `write_frame` 写入的是当前后台 buffer；`commit` 原子切换前台版本。
  "多帧融合"即宿主在两次 commit 之间多次 write_frame，语义由组合产生。
- 谁链接 Core 谁就是宿主：单进程裸用、RTDB、测试框架均成立。

## 6. 读路径

主路径（拷贝式，安全默认）：

```c
sdbus_status_t sdbus_read(sdbus_t*, sdbus_domain_t, void* dst,
                          size_t cap, sdbus_read_meta_t* meta);
```

- 内部实现：pin → copy → unpin，单次调用内完成；
- 返回即与库解耦（数据归调用方所有），不存在借用窗口；
- 读请求不进入写路径，多读者并行。

可选借用（跨窗口长持有，即「引用计数版本」可选模块）：

```c
sdbus_snapshot_t* sdbus_domain_ref(sdbus_t*, sdbus_domain_t);
void              sdbus_snapshot_unref(sdbus_snapshot_t*);
```

- 持有期间该版本保证不被后台覆盖；供比对 / 审计等需长持旧版本的场景；
- 调用方必须配对 unref；漏 unref = buffer 泄漏，提前 unref 后访问 = 未定义行为；
- 两个 API 共享同一 refcount 协议，区别仅在于 unpin 由谁调用。

## 7. 写路径

- 写入单位：**域 + batch**（`write_frame(bus, domain, entries[], n)`，n=1 即单点，
  不设独立单点 API）。
- 状态写为覆盖语义、fire-and-forget，无确认无等待（保证写延迟不变量）。
- 可选事件通道（不丢事件语义、有界队列、满策略由调用方选择）为可选模块，
  且**不得**让阻塞策略作用于状态写路径。

## 8. 零拷贝与跨进程（部署层旁路，不进 Core API）

- mmap 直读属于 Linux 多进程部署形态的旁路路径：消费者自 mmap，
  按公开的内存布局 + ptr+seq 原子编码契约做一致性校验（seqlock 语义）。
- Core 不提供、不感知该路径；Core API（read/ref）为唯一进程内契约。

## 9. 观测接口（预留）

- 日志、按名字查 handle、按 handle 查名字与元数据、快照 dump、
  引用计数 / buffer 池健康度。全部只读，不进入数据路径。
