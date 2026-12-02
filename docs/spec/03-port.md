# SDBus Spec 03 — 平台 Port 与优化项清单

依据 spec 00「逻辑模型不变，允许因地制宜的平台差异」。本文列出 Core 内
**本质上依赖硬件特征**的优化项，并给出 port 层封装契约。

## 1. 原则

- port 只影响**内部实现**，不改变 API/语义/正确性论证（spec 02 §5.4 不因平台削弱）。
- **必选 port**（语义需要）：无它无法实现。**可选优化 port**（能力槽）：
  weak 默认实现保证任何平台可编译且正确，只是慢。
- 选择方式：编译期（`SDBUS_PORT_*` 宏 + 能力探测头），
  不做运行时探测——Core 是嵌入式优先库，二进制体积与确定性优先。

## 2. 优化项清单（按收益排序）

| # | 优化项 | 依赖的硬件特征 | 默认实现 | 优化后 | 收益 | port 槽位 | 类别 |
|---|---|---|---|---|---|---|---|
| O1 | 原子/屏障降级 | x86-TSO：acquire=普通 mov；ARM64：ldar/stlr；**单核 MCU：原子=普通变量+编译器屏障** | C11 seq_cst | 按内存模型降级；单核全免 | 读路径原子开销 ~20 cycle → 0~1；单核近乎全免（数量级） | `plat_atomic` | 必选 |
| O2 | refcnt 缓存行争用 | 多核（几十读线程时 fetch_add 乒乓） | 单缓存行 refcnt | 分片计数 / EBR epoch | 多核高并发读吞吐倍增 | `plat_rcu` | 可选（默认关，仅多核 Linux） |
| O3 | 拷贝后端 | x86 AVX / ARM NEON（libc 已含）；大块拷贝用 NT store 防缓存污染；MCU 大区段 DMA | `memcpy` | 按尺寸分派：小块内联、大块 NT store | 大域 lazy 拷贝吞吐 +30~100%，不污染前台 buffer 缓存 | `plat_copy` | 可选（尺寸自适应） |
| O4 | 时间戳源 | Linux vDSO（~20ns）| RTOS 硬件 cycle counter | cycle counter + 换算 | 每测点/每拍 ts 开销 百 ns 级 → ~10ns | `plat_time` | 必选 |
| O5 | 池分配与对齐 | Linux：`aligned_alloc` + `MADV_HUGEPAGE` + `mlock`；MCU：静态段固定地址 | malloc | 巨页+锁页 | 消除 TLB miss 与缺页抖动 → 尾延迟稳定 | `plat_pool` | 可选（freeze 期，Linux 默认开） |
| O6 | 自旋 pause | x86 `pause` / ARM `yield` | 空操作 | pause 指令 | pin 重试时降低 SMT 争用 | `plat_pause` | 必选（默认 inline 空） |
| O7 | 预取 | cache 预取指令 | 空操作 | commit 补扫位图、域区段拷贝源预取 | commit/补拷延迟 -10~30% | `plat_prefetch` | 可选（默认关） |
| O8 | 缓存行常量 | 64B 典型 / 128B（Apple M 系） | 编译期宏 | — | 正确性：防伪共享（buffer header 对齐依赖） | `plat_const` | 必选 |

**明确不进 port**（评估后拒绝）：
- futex/唤醒：读路径无锁、E_BUSY 由宿主决策，Core 无等待点；
- `mprotect` 发布戏法：页权限切换 µs 级且易错，不如原子指针；
- NUMA 绑定：属 RTDB 部署层调优，不是 Core 原语。

## 3. Port 接口契约

```c
/* src/platform/sdbus_plat.h —— 必选（必选 port，8 组） */
sdb_load_acq / sdb_store_rel / sdb_xchg_rel          /* O1 */
sdb_fetch_add / sdb_fetch_sub_rel                    /* O1 */
sdb_barrier_compiler                                 /* O1 单核 */
sdb_now_ts(unit)                                     /* O4 */
sdb_pause / sdb_prefetch_r / SDB_CACHE_LINE          /* O6 O7 O8 */
sdb_alloc_aligned / sdb_free_aligned                 /* O5 基础 */

/* 能力槽（可选 port，weak 默认实现，永不改变语义） */
SDB_WEAK void sdb_plat_copy(void* dst, const void* src, size_t n);  /* O3 默认=memcpy */
SDB_WEAK sdb_rcu_ctx_t* sdb_plat_rcu_register(void);               /* O2 默认=直接refcnt */
```

默认实现总在任何平台可用且正确（correct-but-slow），平台 port 只做覆盖。
单测矩阵要求：**默认实现全量跑一遍 T1~T15**，各平台 port 再各跑一遍——
保证「优化路径错误」与「协议错误」可区分定位。

## 4. 平台矩阵

| 平台 | 必选 port 实现 | 可选默认 |
|---|---|---|
| Linux x86-64 | C11 stdatomic，O1 降级 acquire/release | O2 关、O3 自适应、O5 开、O7 关 |
| Linux ARM64 | C11（映射 ldar/stlr） | 同上 |
| RTOS（Zephyr/FreeRTOS） | k_cycle_get / hw timer | 全关 |
| 裸机单核 MCU | `SDBUS_PORT_SINGLE_CORE`：原子=volatile + 编译器屏障，RMW 关中断（Cortex-M PRIMASK）；O5=静态 arena（ISR 安全）；O4=SysTick + 64 位毫秒计数（两个 32 位字） | 全关 |

## 5. 单核开关的风险控制

O1 的单核形态是收益最大的优化（原子全部消失），但**多核下误用 = 数据损坏**，
无法仅靠编译期保证。约定：

- 由**使用方显式声明**（不自动探测）：构建期 `-DSDBUS_PLAT=mcu` →
  `SDBUS_PORT_SINGLE_CORE=1`。（原拟 `sdbus_config_t.single_core` 运行期
  字段 + validate 警告：已改为编译期——原子层是 inline 头，运行期字段
  无法切换实现，且 spec 03 §1 本就要求编译期选择、不做运行时探测。）
- `mcu` 形态不注册多线程/多进程用例（p2/p2_tsan/rtdb_*）；Linux CI 的
  c11 x86-64 + AArch64（qemu-user）两条线专门回归多核，防「图省事全平台开单核」。
- 单核上真实的并发是 **ISR 抢占线程态**：RMW 必须关中断（线程态与 ISR
  读者同时 pin 同一 refcnt）；且 snapshot_ref/unref 在读路径分配/释放
  句柄，故 MCU 分配器同样必须 ISR 安全（P5 实测踩出，见 dev-log K12）。
  `tests/mcu/test_mcu_isr.c` 在 qemu Cortex-M3 上以 SysTick 读者验证。
- SysTick 的硬件周期仍为 1 ms，软件时间以高低两个 32 位字累计，低字进位
  时递增高字，避免约 49.7 天后时间倒退。`tests/unit/test_mcu_clock.c`
  覆盖进位与挂起 tick 边界的纯算术；真实中断延迟仍需目标板测量。

## 6. 实施排期

port 层随 P0 骨架一次成型（必选 8 组 + weak 机制）；O2/O3/O5/O7 各平台
优化实现**后置于 P2/P3 之后**——先让默认实现把协议钉死，再逐项换刀，
每换一项跑全量 T1~T15 + 对比基准（tests/bench 留基准位）。
