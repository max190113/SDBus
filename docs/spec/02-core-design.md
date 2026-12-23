# SDBus Spec 02 — Core 详细设计（原型实施依据）

依据 spec 00/01 已定稿的模型，本文给出可实施的完整设计。
抽象本质：**单写者-多读者-版本化快照**（类 RCU 发布 + 引用计数回收，
进程内形态，无锁）。

## 1. 范围与非目标

- 实现：进程内被动原语库（无线程、无节奏、无 IPC）。
- 非目标：引擎/切片节奏（归上层 RTDB）、mmap 跨进程契约、指针表布局
  （原型仅实现连续布局，指针表为 v0.2 扩展位）、Push、事件通道。

## 2. 文件与模块布局

```
include/sdbus/sdbus.h        # 核心 API：建表、生命周期、读写与快照
include/sdbus/sdbus_ext.h    # 扩展 API：订阅与运行诊断，包含核心头
src/core/
  instance.c                 # create/destroy/状态机
  builder.c                  # 域注册、freeze（布局计算+名字表构建+池分配）
  nametab.c                  # freeze 期静态 hash 表（只读查询）
  datalink.c                 # write_frame / commit / 池管理
  reader.c                   # pin 协议 / 单域与多域读取
  observe.c                  # stats / dump / validate
src/platform/sdbus_plat.h    # 原子与屏障抽象（C11 stdatomic，无原子时口移植）
tests/                       # 单测 + 压测，见 §10
```

## 3. 核心数据结构

### 3.1 域 = 类型化稠密区段（值区与元数据分离）

不做全局统一条目：每个域按声明类型稠密布局，本质是一段编译期已知的
struct（对标 SunSpec 寄存器块）。ts/quality/新鲜度旁挂为平行数组，
不混入值区——值区密度最优、直接承载寄存器语义、可 mmap。

生成器按点表为每个域生成一个 packed 消息体。值字段紧排，`ts[]` 之前保留
Core 的 0–3 字节对齐填充，`quality[]` 紧随其后；消息体不含下一域前的
尾部填充。生成头逐字段断言偏移和大小；域索引使用 `X_<DOM>_DOMAIN_ID`，
与消息大小和点下标后缀区分。点内省的 `value_off` 只供诊断，
消费方按消息体字段名读写，不按偏移访问。

```c
demo_cellpack_msg_t msg DEMO_MSG_ALIGN = { 0 };
sdbus_read_req_t req;
/* 先检查 demo_check_cellpack(bus) == NULL，再绑定并检查各调用返回值。 */
sdbus_status_t rc = demo_read_req_cellpack(&msg, &req);
if (rc == SDBUS_OK)
    rc = sdbus_read(bus, cell, &req, NULL);
/* 读成功后直接访问 msg.p_cell_volt、msg.ts[DEMO_CELLPACK_CELL_VOLT_IDX] 等。
 * 写侧可用 sdbus_replace_packed(bus, cell, &msg, DEMO_CELLPACK_VALUE_BYTES, ts, q)
 * 写入值区；ts、q 是本次整域写入使用的统一元数据。 */
```

`*_read_req_*` 校验消息体地址的 4 字节对齐，确保 `ts_buf` 合法；packed
数组的元素不保证对齐。不要把 packed 值字段的地址直接传给 DMA/SIMD 等
要求对齐的接口。`*_check_*` 是逐域接线校验：比较该域的位置、名称、点数
和声明顺序中的点名/类型，失败时返回第一个不一致的预期域名或 `域.点`。
它不校验整个 bus，也不拒绝额外域。

默认 `--unpack cast` 不生成转换函数。`--unpack func`（也可用
`--unpack-domain cellpack=func` 覆盖单域）额外生成 pack/unpack，
读写不含对齐填充的 `value_size + 5*N` 字节 blob。消息体和 blob 均为主机序，
仅约定同架构部署；外部消费者应使用应用出口的只读编码器，不改变总线格式。

生成头的 `*_SCHEMA_ID` 为规范化点表内容的 SHA-256。JSON/YAML 点表可添加
整数 `version`（缺省为 0）；`python3 tools/gen_binding.py old.json --diff new.json`
把已有域的点尾追加、末尾追加域分类为 `additive`，其余结构变更为 `breaking`。
`breaking` 未严格增加版本号则构建检查失败。`additive` 是点表演进分类，
**不**表示新旧消息体布局或 blob 可以互换。

```c
typedef enum { SDBUS_T_BOOL, SDBUS_T_U16, SDBUS_T_I16, SDBUS_T_U32,
               SDBUS_T_I32, SDBUS_T_F32, SDBUS_T_F64, SDBUS_T_BLOB8 } sdbus_type_t;

typedef struct { const char* name; sdbus_type_t type; } sdbus_point_desc_t;
/* 偏移由 freeze 按对齐规则自动计算，一次性成型 */

typedef struct {                 /* freeze 期产出的域内布局 */
    size_t   value_off, value_size;   /* 值区（稠密打包） */
    size_t   ts_off;                  /* 旁挂 ts[]    , u32, us/ms 实例级二选一 */
    size_t   quality_off;             /* 旁挂 quality[], u8  */
} sdbus_region_t;
```

- ts 粒度为**实例级配置**（u32，US 或 MS 二选一），回绕语义随配置声明。
- 类型是数据不是代码：MCU 固定类型不依赖 C++；**C++ 模板层为可选封装**
  （非 Core 依赖），提供编译期类型化访问（呼应 doc1「C++ 封装层」分工）。
- `last_dirty`（每域，§5）是**硬需求元数据**（按域新鲜度/旧数据识别，
  储能场景刚需），同时兼作 lazy 拷贝簿记。

### 3.2 域对象（同时即 opaque handle）

```c
struct sdbus_domain_s {          /* 定义藏 .c，公开为不完全类型 */
    uint32_t magic;              /* SDBUS_DOMAIN_MAGIC，解引用前校验 */
    char     name[SDBUS_NAME_MAX];
    uint32_t id;                 /* 域编号（freeze 期分配） */
    uint32_t n_points;
    const sdbus_type_t* types;   /* 每点声明类型（freeze 期只读表） */
    sdbus_region_t region;       /* §3.1 布局 */
    sdbus_meta_tag_t* tags;      /* 元数据标签（部件树等，仅可查询） */
};
/* 注：域对象 freeze 后全只读；last_dirty 等易变运行态放实例侧（§3.4），
   保证域表可整体映射/序列化。 */
```

测点以**域内下标**寻址，不设 point 级 handle（write 条目自带 index）。

### 3.3 版本缓冲（整个数据集一个版本）

版本粒度 = **全数据集**；同一版本保证发布一致，不保证各测点采集时刻相同。
每个 buffer = header + 全部域连续区段拼接。

```c
typedef struct {
    uint32_t           magic;
    _Atomic uint32_t   refcnt;   /* 读者 pin 计数 */
    _Atomic uint32_t   epoch;    /* 每次发布 +1，杀 ABA */
    uint64_t           seq;      /* 提交序号，单调 */
    uint64_t           commit_ts;/* 提交时刻宿主时间戳（ts_unit 粒度） */
    uint64_t           valid_thru; /* 数据截至的提交序号（lazy 簿记，§5.1） */
    /* --- header end, cache line aligned --- */
    uint8_t            data[];   /* 全域区段连续存储 */
    /* data 尾部另附 uint64_t dseq[n_domains] 与
       uint64_t last_update_ts[n_domains]，随版本保存域级新鲜度。 */
} sdbuf_t;
```

### 3.4 实例

```c
struct sdbus_s {
    sdbus_state_t state;             /* BUILD / RUN / DEAD */
    sdbus_domain_t*  domains; size_t n_domains;
    sdbus_nametab_t  names;          /* freeze 期构建，只读 */
    size_t           data_size;      /* data[] 大小（布局计算结果） */
    sdbuf_t**        pool; uint32_t pool_n;   /* ≥3，freeze 配置（见 5.1 池下界） */
    _Atomic sdbuf_t* front;          /* 唯一跨线程共享指针 */
    sdbuf_t*         back;           /* 宿主私有，非原子 */
    uint64_t         seq_gen;
    /* —— 以下均为宿主线程私有（不跨线程发布，无需原子）—— */
    uint64_t*        last_dirty;     /* [n_domains] 每域最后写入的提交序号
                                         每元素单写者（该域的写线程），无竞争 */
    uint8_t*         dirty;          /* [n_domains] 本拍已写标志，一域一字节
                                         （不用位图：多线程写不同域时同字置位是
                                          C11 数据竞争；一域一字节则天然无共享） */
};
```

## 4. 线程契约（API 分类表）

| API | 允许调用者 | 原因 |
|---|---|---|
| create / register_* / freeze / deactivate | 单线程（构建期外部同步） | 状态机构建段 |
| write_frame / commit | **单线程或外部串行化** | 都操作 back，commit 发布 back，并发会撕裂快照 |
| write_frame（不同域）×N 线程 | 允许 | 区段内存不相交（可选声明，v0 标注但压测覆盖） |
| read / 多域批量读取 | 任意线程（RUN 态） | pin 协议保护 |
| lookup / observe 族 | 任意线程（lookup 仅 RUN 态） | freeze 后布局与名字表不可变；销毁必须与全部 API 调用外部同步 |

## 5. 并发协议（本文核心）

### 5.1 数据面写入与发布（宿主线程，write/commit 串行）

```
write_frame(dom, ents, n):                        # 写当前 back
  foreach e in ents:
    校验 e.index < n_points 且值类型 == 声明类型        # 类型安全
    if bus->last_dirty[dom->id] > back->valid_thru:    # lazy 拷贝
        memcpy(back->region[dom] ← front->region[dom]) # 先还原最新底版
    写值区（按 type 定长）+ ts[]/quality[] 旁挂
  bus->last_dirty[dom->id] = seq_gen + 1           # 记为待发布序号
  dirty[dom->id] = 1

commit():
  1. 选候选 back：扫描 pool，取 refcnt==0（seq_cst 读）且
     ≠ 当前 back 且 ≠ 当前 front 者
     无 → 默认返回 SDBUS_E_BUSY；已配置处理器则由它决定是否重扫
     两条排除与 seq_cst 均不可省，论证见 §5.4。
     候选确定先于补拷和发布；无槽时 staging、版本和 dirty 不变。
  2. 补拷缺口：扫描全部域，凡 last_dirty[id] > back->valid_thru
     且 dirty[id]==0 的域 → 从 front 补拷进 back（防隔拍更新回退）
  3. back->seq = ++seq_gen; valid_thru = seq; commit_ts = now
  4. atomic_store(&back->epoch, epoch+1, release)   # 见 5.4 论证
  5. atomic_store(&front, back, seq_cst)
     back = 候选（步骤 1 已确定）
  6. 清本拍 dirty[]；通知成功提交

freeze 初始化约定（正确性必需）：freeze 时全部池 buffer 整体清零，
各 buffer valid_thru=0，实例 last_dirty[] 全 0 —— 三者一致则 lazy 判定
自洽，从未写过的域发布全零（合法快照），绝不会发布未初始化内存。
```

- lazy 语义：**连续更新的域**在 write 时顺手还原底版（摊入写路径）；
  **隔拍更新的域**由 commit 补拷兜底 → 发布版对全部域均为最新已提交值。
- 补扫 O(n_domains)（几百域 ≈ µs），实际拷贝量只发生在稀疏更新场景。
- **可选同步等待**：用 `sdbus_set_busy_handler` 在 BUILD 态配置。每次扫描
  池尽时，在提交线程调用处理器。返回 `SDBUS_BUSY_STOP` 则 `commit` 返回
  `SDBUS_E_BUSY`；返回 `SDBUS_BUSY_RETRY` 则由同一次 `commit` 重扫池，
  找到空槽才发布。不配置时只扫描一次。
- 处理器可休眠或退避，让读者有机会释放槽位；等待策略与截止时间由应用
  决定。库不主动休眠、不启动后台任务，处理器也不得重入同一 bus 的写入、
  提交或生命周期 API。`attempt` 在每次 `commit` 内从 0 开始。
- 池大小：`pool_n = 2(前台+后台) + 1(回收槽) + H(并发持有旧版本的读者)`，
  **  H 可配置**（freeze），默认 pool_n=4（H=1）。**下界 = 3**：候选 back
  必须同时排除 front 与 back，池不足 3 则永远没有可提交候选，`pool_n<3`
  在 freeze 期即返回 E_INVAL。

### 5.2 读者 pin（单域与多域读取共用）

```
pin():
retry:
  b = atomic_load(&front, seq_cst)
  e = atomic_load(&b->epoch, relaxed)   # relaxed 安全依赖上一行的 acquire
  atomic_fetch_add(&b->refcnt, 1, seq_cst)
  /* 三重校验 */
  if (atomic_load(&b->epoch, acquire) != e)  { unpin; goto retry; }
  if (atomic_load(&front, seq_cst) != b)     { unpin; goto retry; }
  if (atomic_load(&state,  acquire) != RUN)  { unpin; return NULL; }
  return b                       # 已 pin，数据保证在 unpin 前不被回收

unpin(b): atomic_fetch_sub(&b->refcnt, 1, release)
```

**为何第一步 epoch 可用 relaxed**：b 的 epoch 自增发生在「发布 b」的
seq_cst store 之前（commit 步骤 3→4 顺序）；读者前一行 seq_cst 读到
front==b 即与该 store 建立同步，测序其后的 epoch 读必然看到自增后的
值，不会读到过期值。**前提不可破坏**：front 的 acquire 与「epoch 自增
先于 exchange」这两点 jointly 保证，任何一处被"优化"都会翻车。

### 5.3 回收

无显式回收动作：被 pin 的旧 front 因 refcnt>0 不会在 §5.1 步骤 4 被选中；
读取结束后 unpin 到 0，下一次 commit 的池扫描自然取回。读路径零写共享内存
（refcnt 除外），多读者完全并行。

### 5.4 正确性论证（两段）

**为何 pin 后安全**：buffer 被改写的唯一途径是被选为新 back（§5.1-2），
前提是 refcnt==0、≠ back 且 ≠ front。读者通过校验后持有 refcnt≥1 →
候选扫描永远跳过它 → 改写不可能发生。

**为何候选必须排除当前 front**：扫描到零之后，读者仍可成功 pin
尚未撤下的 front。若允许回收当前 front，写者可在未再次检查引用计数的
情况下覆写该读者已持有的缓冲。

**为何 pin 与回收必须共用 seq_cst 顺序**：只用 acquire/release 时可能出现
store-buffering 结果：读者增加 refcnt 后仍验证到旧 front，写者发布新 front
后仍读到旧的 refcnt=0。现在 front 的 pin 读取/发布、refcnt 增加/候选扫描
都进入同一个 C11 seq_cst 全序。若读者验证仍看到旧 front，其验证及前面的
refcnt 增加必排在发布之前；写者随后扫描就不能把该 buffer 当作无人 pin。
若写者扫描先于增加，则后续验证不会读到已撤下的那次发布；若同一地址
再次发布，验证的 acquire 语义会同步该次发布之前完成的写入。最后一个
读者的 release 减计数仍与回收侧 acquire/seq_cst 读同步，保证之前的数据读
先于复用写入。

**为何双重校验必要**：
- `front!=b` 校验承载主要安全性——若读者在 t0 读到 front==b 后 commit
  发生，b 被换下并可能改写；校验时 front 已 ≠ b → 重试。该校验与回收顺序
  使用 seq_cst，排除 stale-validation/stale-refcnt 的双重观察。
- `epoch` 校验杀 ABA——池小、指针会复用（front: b→c→b），仅比指针会
  误判；b 每次发布 epoch+1，两周期内 epoch 必变 → 重试。
- epoch 在发布前（步骤 2，先于步骤 3）自增，保证读者在步骤 3 可见新
  front 之前，任何路径读到的 epoch 都已是新值。

内存序总结：front 的 pin 读、发布及 refcnt 加/候选扫描使用 seq_cst；
epoch 仍按发布前递增、发布 release 的顺序校验，refcnt 减仍为 release。

**epoch u32 回绕无害论证**：ABA 防护只需在**单次 pin 尝试窗口**
（两次校验 + 取数，µs 级）内区分同一 buffer 的两次发布。回绕造成
误判需要该窗口内发生 2³² 次发布（每次含 µs 级 commit），物理不可能，
故 u32 足够且更友好于 32 位平台（64 位原子可能退化为锁）。

### 5.5 单域与多域读取、新鲜度暴露

```
read(bus,dom,req,meta):    b=pin → 值区/ts[]/quality[] 拷入调用方缓冲 → unpin
批量读取(bus, requests):   先校验全部请求 → b=pin → 从同一版本拷出所有域 → unpin
```

新鲜度硬需求落地：meta 携带 `commit_seq / commit_ts / 该域 last_dirty`，
消费方可判定「本版本里哪些域是旧值、旧到第几拍」。

**实现注记（版本化新鲜度）**：`last_dirty` 不能从实例的 `bus->last_dirty[]`
读（那是写者的当前状态，可能与读者 pin 的版本不一致）。做法是在 buffer 的 data 尾部
追加 `uint64_t dseq[n_domains]` 与 `uint64_t last_update_ts[n_domains]`
（§3.3）。commit 发布时复制前版的更新时间，并对本拍更新的域写入本版
`commit_ts`；读侧从 pin 到的版本读取两者，报告该版本内
各域的最后更新序号与时间。

### 5.6 多版本机制定位（业界对照）

本质 = 多版本保留 + 无锁发布 + 延迟回收（迷你 MVCC）：

| 机制 | 业界对应 | 取舍 |
|---|---|---|
| 无锁发布 | Linux RCU assign/dereference | front 原子指针 + release/acquire，同构 |
| 延迟回收 | RCU 宽限期 / liburcu EBR | **引用计数替代**：池有界+提交串行，回收判定即时 |
| 读者登记 | Hazard Pointers | 不用：每读者槽位 MCU 不友好，双校验已覆盖 |
| ABA 防护 | tagged pointer | buffer epoch（§5.4） |
| N 深版本 | 图形学 swap chain + GPU fence | 贴切同构：swap chain=池，fence=refcnt，in-flight=被pin |
| 按行版本链 | PostgreSQL xmin/xmax | 不用：整版本切换+拷贝出，免可见性判定 |
| seqlock | — | Core 不用（不确定重试），留给 mmap 旁路 |

后置优化（多核 Linux 才有意义）：refcnt 缓存行分片 / EBR 降读端争用。

**开源吸收对照（2026-12 调研）**：
- **liburcu**（QSBR/signal/mb/membarrier 多 flavor）：QSBR 读端零原子
  开销，但要求读者线程登记 + 周期上报静止点 —— 与本 Core「任意线程
  任意时刻 read」契约冲突，故机制不吸收；QSBR 仅列为多核 O2 备选
  （读端争用实测成为瓶颈时替换）。其「每架构内存序表」即本仓库
  TSan 跨编译验证（scripts/run_tsan.sh, clang）的方法论源头。
- **ck_epoch / folly hazptr**（EBR / Hazard Pointers）：主体机制不吸收
  —— 池 ≤16，cand 扫描即时。实践吸收计数器独占缓存行（→O8）。
- **kernel percpu-refcount**：O7「refcnt 分片」的 SOTA 参考；其
  无争用每 CPU 分片 / 争用自动退化原子的策略，优于静态分片。
- **iceoryx** chunk 池：工业级最近同类（chunk header 自校验 + 引用
  计数 + 宿主线程发布，协议骨架与本设计同构）。吸收 chunk header
  全字段自校验 → P3 sdbus_validate；其后台清理线程（RouDi）不吸收
  （Core 为被动库，无线程）。
- **kernel seqcount_latch**（双缓冲 + 读者按 seq 奇偶选槽，不重试）：
  Core 用 copy-out 无需；为 **L3 mmap 旁路读协议首选候选** —— 读者
  最坏拿到完整旧版本（比较 seq 即知），优于整帧 seqlock 的重试风暴。
  预研项留 RTDB spec。另注：C11/Rust 标准内存模型下 seqlock 的裸读
  原则上是数据竞争 UB（内核靠 -fno-strict-aliasing 类手段豁免），
  这是 Core 不用 seqlock 的第二个理由。
- **DPDK rte_ring**（u32 单调 head/tail 无 ABA）：per-buffer epoch 已
  覆盖且与池扫描配合更简单，不吸收。
- 共同结论：通用库的主体复杂度服务于「任意线程可写 / 无界并发 /
  无界对象池」，与本 Core 三约束（单写者 + 整版本 + 有界小池）错位，
  机制级吸收有限、实践级吸收实惠。

**多版本保留库对照（2026-12 二轮，聚焦保留策略本身）**：
- **LMDB**（COW B-tree MVCC + 共享内存 reader table）：单写者 / 读者
  不阻塞写者 / 回收延后，三条与本地设计同构，机制无新增；其 reader
  table 的设计动机（避免读者登记争用共享缓存行）印证 O7 应前置。
- **RocksDB**（seq 定可见性 + GetSnapshot 句柄钉序列号，compaction
  保持不低于最老快照）：机制同构 seq+refcnt；吸收其长尾教训的解法
  ——读者持有的版本年龄可观测而非更复杂回收器。落地：
  `sdbus_stats_t` 增 `pinned_gap = front_seq − min(被
  pin buffer 的 seq)`；被 pin buffer 的 seq 不可变（不选 back），扫描
  零风险零状态。PostgreSQL/InnoDB vacuum 停滞同病根，同解。
- **Cyclone/Fast DDS**（HISTORY.KEEP_LAST depth N + TRANSIENT_LOCAL）：
  “总线+N 深历史”的工业同类；其迟到者 bootstrap 语义（新订阅者接入先
  取全量快照）记入 RTDB 预研：接入可用多域批量读取。
- **持久化数据结构**（Clojure persistent vector 一族）：结构共享每版本
  O(log n) 增量 —— 拒绝：稠密小结构 + MCU，指针追逐败给连续 memcpy；
  域粒度 lazy 拷贝已是正确的增量粒度。

## 6. 完整 API 清单

```c
typedef void (*sdbus_commit_hook_fn)(uint64_t seq, void* udata);
typedef enum { SDBUS_BUSY_STOP = 0, SDBUS_BUSY_RETRY } sdbus_busy_action_t;
typedef sdbus_busy_action_t (*sdbus_busy_handler_fn)(uint32_t attempt, void*);

/* 生命周期与状态机 */
sdbus_t*       sdbus_create(const sdbus_config_t* cfg);   /* pool_n/名字上限等 */
void           sdbus_destroy(sdbus_t*);
/* BUILD 期设置；成功发布后在提交线程同步通知，通知可合并，不是事件队列。 */
sdbus_status_t sdbus_set_commit_hook(sdbus_t*, sdbus_commit_hook_fn, void*);
sdbus_status_t sdbus_set_busy_handler(sdbus_t*, sdbus_busy_handler_fn, void*);
sdbus_status_t sdbus_freeze(sdbus_t*);          /* BUILD→RUN */
sdbus_status_t sdbus_deactivate(sdbus_t*);      /* RUN→DEAD；不释放资源 */

/* BUILD 期注册（类型化声明） */
sdbus_domain_t sdbus_register_domain(sdbus_t*, const sdbus_domain_desc_t*);
sdbus_status_t sdbus_register_points(sdbus_t*, sdbus_domain_t,
                                     const sdbus_point_desc_t*, size_t n);

/* 内省（任意线程，只读；C++ 模板层与 Rust/Go 绑定的生成依据） */
uint32_t       sdbus_domain_count(sdbus_t*);
sdbus_domain_t sdbus_domain_at(sdbus_t*, uint32_t i);       /* 0..count-1 */
typedef struct { const char* name; sdbus_type_t type;
                 size_t value_off; } sdbus_point_info_t;
sdbus_status_t sdbus_point_info(sdbus_t*, sdbus_domain_t,
                                uint32_t index, sdbus_point_info_t* out);
size_t         sdbus_domain_value_size(sdbus_t*, sdbus_domain_t);
size_t         sdbus_domain_meta_size(sdbus_t*, sdbus_domain_t); /* ts+q 旁挂尺寸 */

/* 只读查询（freeze 后任意时刻） */
sdbus_domain_t sdbus_lookup_domain(sdbus_t*, const char* name);
const char*    sdbus_domain_name(sdbus_t*, sdbus_domain_t);
uint32_t       sdbus_domain_points(sdbus_t*, sdbus_domain_t);
sdbus_status_t sdbus_domain_tags(sdbus_t*, sdbus_domain_t, /* 迭代元数据标签 */ ...);

/* 配置（create 时传入，freeze 后不可变） */
typedef struct {
    uint32_t       pool_n;      /* 建议 3+H；默认 4（见 §5.1 公式） */
    sdbus_ts_unit_t ts_unit;    /* SDBUS_TS_US / SDBUS_TS_MS，默认 US */
    /* name_max 等见 §3 */
} sdbus_config_t;

/* 写路径（宿主线程；类型按声明校验，联合体仅在调用边界存在） */
typedef struct { uint32_t index; sdbus_value_u val;
                 uint32_t ts; uint8_t quality; } sdbus_wr_ent_t;
sdbus_status_t sdbus_write_frame(sdbus_t*, sdbus_domain_t,
                                 const sdbus_wr_ent_t*, size_t n);
sdbus_status_t sdbus_commit(sdbus_t*);

/* 读路径（任意线程；值区原样拷贝，保布局，访问用类型内联取值器） */
typedef struct {
    void*    value_buf;  size_t value_cap;  /* 出：稠密值区 */
    uint32_t* ts_buf;    size_t ts_cap;    /* 出：旁挂 ts[]，容量为元素数 */
    uint8_t*  quality_buf;
    size_t   quality_cap;                    /* 出：quality[] 容量为元素数 */
} sdbus_read_req_t;
typedef struct { uint64_t seq, commit_ts; } sdbus_version_t;
typedef struct {
    sdbus_version_t version;
    uint64_t last_dirty, last_update_ts;
    int was_retried;
    uint8_t updated_this_seq;
} sdbus_read_meta_t;
sdbus_status_t     sdbus_read(sdbus_t*, sdbus_domain_t,
                              sdbus_read_req_t*, sdbus_read_meta_t*);
typedef struct {
    sdbus_domain_t dom;
    sdbus_read_req_t req;
    sdbus_read_meta_t* meta; /* 可 NULL */
} sdbus_read_batch_ent_t;
sdbus_status_t     sdbus_read_batch(sdbus_t*, sdbus_read_batch_ent_t*,
                                       size_t n, sdbus_version_t* version);

/* 观测（任意线程，只读） */
typedef struct {
    uint32_t pinned;      /* 当前被 pin 的 buffer 数 */
    uint32_t free;        /* 可作 commit 候选的空槽（与 §5.3 判定同式） */
    uint64_t front_seq;   /* 最新已发布版本号 */
    uint64_t commits;     /* 累计 commit 成功数（宿主私有） */
    uint32_t retries;     /* pin 双重校验不一致重试累计（原子） */
    uint32_t busy;        /* 提交尝试池尽次数（含同一次 commit 的重试） */
    uint64_t pinned_gap;  /* front_seq − 最老被 pin 序；长期增长可提示读者停滞 */
} sdbus_stats_t;
void           sdbus_get_stats(sdbus_t*, sdbus_stats_t*);
void           sdbus_dump(sdbus_t*, FILE*);    /* 人读观测：状态/stats/池/域 */
sdbus_status_t sdbus_validate(sdbus_t*);   /* 分层自校验：bus→域→布局→名→池 */
```

## 7. 错误模型

- 返回 `sdbus_status_t`：`SDBUS_OK / EINVAL(参数/契约) / EBUSY(池尽) /
  ENOTRUN|ENOTBUILD(状态机错位) / ENAMETOOLONG / ENOENT(lookup未命中)`。
- 契约违反（同域并发写、在飞读取时 destroy）在 debug 构建用
  assert 拦截，release 构建尽力返回错误。
- 不设 errno、不分配于读路径。

### 7a. 单向生命周期与在飞读者

- **实例只冻结一次**：`BUILD → RUN → DEAD`。`deactivate` 原子关闭 RUN
  并进入 DEAD；之后注册与 freeze 都拒绝。布局变化由上层创建新实例处理。
- **deactivate 不释放资源**：已在飞的读操作可完成，布局和池保持不变。
- **destroy 才释放池与实例**：调用方必须先停止所有 API 调用；
  debug 构建断言 buffer pins 为零。销毁不与读者并发。
- 单向状态移除 re-freeze 专用的 `q_refs`、`pub_gen`、控制面 drain、
  pool drain/reset 及其重建期间的快照布局保护。数据面 pin/refcnt 仍负责
  运行期 buffer 回收与读取期间的短暂持有。
- **状态可见性**：freeze 末尾 release 发布 RUN；运行 API acquire 检查状态。
  DEAD 之后实例内存仍由所有者持有，直到 destroy。

## 8. 平台抽象

完整 port 契约与平台特有优化项清单（O1~O8：原子降级、refcnt 分片、
拷贝后端、ts 源、巨页池、pause、预取、缓存行常量）见
**spec 03（平台 Port 与优化项）**。本文仅约定：port 只影响内部实现，
默认实现 correct-but-slow 并跑全量测试；可选优化后置于 P2/P3。

## 9. 名字表

freeze 时 key 全集已知 → 构建定长开地址表（构建期保证零冲突，容量
2×n_domains 上取整，hash 用 FNV-1a 64 截断）；运行时只读、无再散列。
即 spec 01「初始化构建、运行期只读」的落地形态（真·完美 hash 可后续
替换实现，接口不变）。

## 10. 测试计划（映射不变量）

| # | 用例 | 验证 |
|---|---|---|
| T1 | 4读者+1提交者，写入携带帧序的金丝雀，读者校验全域一致 | 无撕裂（核心不变量） |
| T2 | T1 的 TSan/ASan/UBSan 全绿 | 协议内存序正确 |
| T3 | 池=4，旧 front 被 pin → commit 连续轮转均跳过该块；unpin 后恢复 | §5.3 回收 |
| T4 | 池=3 无 pin 连续轮转 50 拍无 EBUSY；双 commit b→c→b，慢读者不误读 | epoch 杀 ABA |
| T5 | 多域批量读与并发 commit，读出域均来自同一版本 | 跨域一致性 |
| T6 | 池=3 + 在飞读者占用候选槽 → commit EBUSY（零副作用）后恢复 | 满策略 |
| T7 | freeze 后注册 / RUN 前 commit → 状态机错误码 | 状态机 |
| T8 | 伪 handle（含错位 magic）→ EINVAL，不崩溃 | opaque 校验 |
| T9 | 名字表：命中/未命中/超长名 assert | 寻址 |
| T10 | 多线程 write_frame 不相交域 + 串行 commit | 线程契约 |
| T11 | 泄漏干净：ASan 测试目标默认随 LeakSanitizer；读路径不分配 | 内存 |
| T12 | 隔拍更新：域在拍 N 更新、拍 N+1/N+2 跳过，发布值不回退 | lazy 补拷正确性 |
| T13 | 稀疏更新压测：仅 10% 域更新，其余域跨多拍值稳定 | lazy + last_dirty |
| T14 | 新鲜度：meta.last_dirty 与读取版本的写入历史一致 | 新鲜度硬需求 |
| T15 | 类型校验：错型写入返回 EINVAL，不越界 | 类型化域安全 |
| T16 | 活动读者与单向 deactivate 并发安全；实例不能重新 freeze | lifecycle test |
| T17 | 4 线程 write_frame 不同域（一域一线程）+ 串行 commit，TSan 干净 | dirty 一域一字节无竞争 |
| T18 | 内省自洽：point_info 偏移总和 == domain_value_size，绑定层可完整生成 | F5 |
| T19 | 生成布局表与 freeze 现算结果逐字段相等（n_domains/data_size/域区域四字段/每点 type/点名），外加坏表拒绝、静态/动态不混用、重装、生成访问器偏移 == point_info 报信偏移 | 静态模式 golden（§13-3）——**已落地**（test_p4） |

## 11. 实施阶段

- **P0** 骨架：types/config/create/builder/freeze/名字表 + T7 T8 T9
- **P1** 单线程数据面：write/commit/read 数值正确，双 buffer 轮转
- **P2** 并发：pin 协议 + 池 + T1~T6 T10（含 TSan CI 脚本）
- **P3** 观测：stats/dump/validate + T11 + 示例（单进程裸用 example）——**已完成**（ctest 6/6；点名 blob、pinned_gap、分层自校验均落地）
- **P4** 静态 schema：tools/gen_binding.py（JSON 必收/YAML 可选）+ freeze_static + T19 golden + 类型化域消息体。构建期生成 const 布局表，动态/静态两实现由 golden 逐字段互钉。

## 12. 已定决策记录（原开放点，2026-11-30 全部拍板）

1. 存储 = **类型化域**（值区稠密 + ts/quality 旁挂平行数组；ts 为实例级
   US/MS 二选一，u32）——拒绝全局统一 24B 条目。
2. 实现 = **C 实现 + C ABI**，C++ 模板层为可选封装（非 Core 依赖）。
3. 拷贝 = **lazy 域级拷贝 + commit 补拷缺口域**（拒绝 v0 全量拷贝），
   `last_dirty` 同时作为按域新鲜度元数据随 meta 暴露（储能硬需求）。
4. 池 = **pool_n = 3 + H 可配置**（H=并发持有旧版本的读者数），默认 4；
   耗尽默认 fail-fast 返回 E_BUSY；可选由 busy handler 等待并重试。
- 并发正确性 = pin 双重校验（front + epoch），见 §5.4；
  多版本机制业界对照见 §5.6。
5. 点名 = **register 期打包进域对象**（char blob + 指针表，
   `pnames[i]` 指向 blob 内各名），拒绝运行期点级 lookup：
   gen_binding 生成期使用，运行期零查找成本；静态 schema 模式下
   `pnames=NULL`、名字由外部布局表持有。

## 13. 预留扩展钩子（不在 v0 实现，但 API 位置占住）

1. **外部内存来源**：`sdbus_create_in_region(void* mem, size_t sz, const
   sdbus_config_t*)` —— 实例与池建在调用方提供的内存（共享内存段 / MCU
   静态段）。为 RTDB 跨进程 mmap 形态预留：届时进程间直接共享池与
   front，Core 无需 API 手术。v0 仅在内部实现上保证：实例不持有 malloc
   指针以外的隐藏分配依赖（分配统一走 plat 钩子 §spec03 O5）。

   **原型实证与边界（examples/rtdb_proto，fork 形态）**：plat_alloc 覆盖为
   MAP_SHARED 段 bump 分配器，实例/池/front 全落段，父写子读 300 拍
   T1 金丝雀无撕裂、单调。证明的是**协议本身跨进程成立**——pin/epoch/
   Dekker 与原子内存序在进程边界原样工作（原子面窄成 u32/void* 锁自由
   + 数据面零 mutex/tls 是前提）。

   fork 形态**不代表**产品化就绪，两个已知手术点（"Core 零改动"仅在
   fork 下成立）：
   a. **指针绝对性**：`front`/`domains`/buffer 指针均为绝对虚拟地址，
      fork 后恰好同址继承所以成立；shm_open 无关进程挂接时两端地址
      可不同 → 全部指针失效。产品方案二选一：MAP_FIXED 约定地址
      （脆弱，地址冲突无解），或库内部指针改段内偏移（侵入式重构，
      §13-1 真实的手术量在此）。
   b. **对端崩溃**：读者 crash 时其 pin 的 buffer refcnt 永不归零 →
      池永久缩容、destroy 的 pins==0 断言触发。跨进程形态下对端死亡
      是一等公民场景，需要 epoch 心跳/健康检查协议，属 RTDB 服务层。
2. **C++ 模板层与 Rust/Go 绑定**：依据 §6 内省接口（domain_at /
   point_info / value_size）在构建期生成类型化访问，属外部仓库。
3. **静态 schema 模式（MCU 裁剪位）**：编译期配置
   `SDBUS_CFG_STATIC_SCHEMA`（sdbus_cfg.h 注入，默认 0）。=1 时 Core
   接受 gen_binding 预计算的 const 布局表：新增
   `sdbus_freeze_static(sdbus_t*, const sdbus_layout_t*)`——freeze
   退化为校验+装配+发布（O(1)），布局算法/名字表构建/构建期分配被
   链接器 GC 回收。动态注册 API 在该模式下返回 ENOTSUP（不上 #ifdef
   挖 ABI 面，测试矩阵保持单一）。**P4 已落地主体**：freeze_static
   实现于 builder.c（安全底线校验：区间按序不重叠、不越 data_size、
   点尺寸和 == value_size、溢出回绕检测；types/pnames 零拷指向外部
   const，`static_layout` 标记位控制 destroy 不误释放），生成器
   tools/gen_binding.py（JSON Schema 校验点表、Jinja2 渲染 C；YAML 可选），golden
   互钉见 T19。ENOTSUP 裁剪与 gc-sections 已在宿主机实测
   （test p4s：全库 -DSDBUS_CFG_STATIC_SCHEMA=1 编译 + ENOTSUP 契约 +
   静态路径全功能，ctest 第 8 项；scripts/size_check.sh：register 族与
   freeze[compute_layout] 符号在链接图中消失）。注：小 demo 下静态版
   text/data 略大（schema 表 + 校验代码），净收益在 MCU —— 表落
   flash、构建期零 malloc、freeze O(1)。测试矩阵保持单一 ABI 面：
   p4（动态）与 p4s（静态配置）都用完整源码树编译。
