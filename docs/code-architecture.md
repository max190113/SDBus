# SDBus 代码架构导览

> 面向想研究本库实现的读者。定位：**spec 的代码映射**——`docs/spec/` 讲"为什么这样设计"，
> 本文讲"代码落在哪里、按什么顺序读、哪些纪律藏在哪几行"。
> 前置：单写者多读者、无锁快照发布的被动原语库（无线程、无定时器、无订阅者列表）。

## 1. 全景：一条数据的生命周期

```mermaid
flowchart LR
    W[写线程] -->|write_frame/packed/replace_packed| B[back 缓冲 staging]
    B -->|commit: gap-copy + 发布| F[front 缓冲 已发布]
    F -->|core_pin epoch 双校验| R[读者 N 个]
    F -->|snapshot_ref 长持| S[快照]
    F -->|poll_copy/poll_view| SB[订阅者]
```

一次"拍"（tick）= 写线程对 staging 打点 → `commit` 原子翻新 front → 所有读者在
**同一次拍摄**的版本上各取所需。Core 对节奏零感知：谁调 commit 谁定义"拍"。

## 2. 目录与分仓

```
include/sdbus/    公开门面：sdbus.h（核心 API）、sdbus_ext.h（订阅/观测）、cfg 模板
src/core/           核心逻辑，不碰平台，不安装不外泄 internal 头
  instance.c        生命周期状态机 create/destroy/deactivate
  builder.c         构建期：注册、compute_layout、freeze / freeze_static
  nametab.c         域名→id 哈希表（freeze 期构建，构建后只读）
  datalink.c        数据面：池管理 + 三写入口 + commit 发布
  reader.c          读路径：pin 协议 + read + snapshot 族
  subscribe.c       订阅判定与交付（对象存调用方，零堆分配）
  observe.c         内省与观测：get_stats/validate/dump
  sdbus_internal.h  全部核心数据结构（只许 core 内部 include）
src/platform/       Port 层：plat_default（宿主）/ plat_mcu（裸机）/ sdbus_atomic.h
tools/              gen_binding.py：schema JSON → 静态布局表
tests/              unit（单线程）/ concurrency（多线程）/ mcu / bench
```

分仓纪律与 spec 03 O1 对应：**public 头不含内部结构**、**internal 头不被平台层依赖**、
平台层只依赖 `sdbus_plat.h`（20 行契约）+ `sdbus_atomic.h`（原子窄接口）。

## 3. 核心数据结构（`sdbus_internal.h`）

### 3.1 sdbus_t —— 总控

| 字段 | 作用 |
|---|---|
| `state`（原子 u32） | BUILD/RUN/DEAD；freeze 末 **release 发布**，API 入口 acquire 检查——这是全库最重要的可见性链 |
| `domains[]` | 域表，freeze 后只读（含 types/pnames） |
| `names` | 域名哈希表（开地址，线性探测，负载 <0.5） |
| `pool[]` | `pool_n` 块等大小版本缓冲；`pool_n_cfg` create 期定死 |
| `front` / `back`（原子指针） | 已发布版本 / 在写 staging。front 是读者安全的唯一凭据 |
| `seq_gen` | 提交序号发生器，commit 时递增 |
| `pub_gen` | 每次成功 freeze +1，订阅对象跨代即 fail-fast |
| `dirty[]` / `last_dirty[]` | 每域"本拍已写"标记 / "最后写入的提交序号" → lazy 底版还原判据 |
| `n_commits/n_busy/n_retries` | 全原子观测计数（TSan 认可的任意线程读法） |
| `static_layout` | freeze_static 装配标记 → destroy 时跳过 free（零拷数据存活契约） |

### 3.2 sdbuf_t —— 版本缓冲

```
[magic|refcnt|epoch|seq|commit_ts|valid_thru] header
[data 全域区段连续] [对齐填充] [dseq[] 每域版本] [last_update_ts[] 每域新鲜度]
```

- `epoch`：每次发布 +1，**杀 ABA**（buffer 回收复用后指针相同内容已变）
- `refcnt`：读者 pin 计数，**加 relaxed / 减 release**
- `valid_thru`：数据截至的提交序号，lazy 簿记的另一半
- `seq`：升格为共享原子——get_stats 诊断读非 front 的 pinned buffer 存在 TOCTOU 窗口
- `data` 起点和尾部两个 `uint64_t` 数组均须保持 8 字节对齐；不对内部结构使用 `packed`。

### 3.3 布局（sdbus_domain_t.region）

域内三段：`value_off`（点序紧密排列，按最大类型对齐）/ `ts_off`（每点 u32）/ `quality_off`（每点 u8）。
域间 8 对齐拼接成 `data_size`。

域对象按标识/尺寸、名称、类型与名称表、区域布局分组；实例按生命周期/配置、
域与布局、版本池、观测计数、逐域提交簿记分组。各组内兼顾自然对齐与填充，
名字表的容量、探测掩码、已用槽计数等元数据集中放在槽指针之前。公开结构体
的字段顺序不变。

## 4. 必读协议一：pin/epoch 无锁读（`reader.c` L8-45）

```mermaid
sequenceDiagram
    participant R as 读者
    participant B as buffer(front)
    participant W as 写线程(commit)
    R->>B: load-acq front → f₀
    R->>B: epoch++ (relaxed, refcnt)
    R->>R: ① epoch 变了? → 回退重试
    R->>R: ② front != f₀? → 回退重试
    R->>R: ③ state==RUN? → 否则 unpin 返 E_NOTRUN
    R->>B: 双校验通过：安全拷出
    W->>B: epoch+1 (release)
    W->>W: front = 新候选 (release)
```

三条校验各守一个洞：

1. **epoch 变了** → buffer 被发布过后又回流复写（ABA 实锤），重试；
2. **front 变了** → 主安全退路：只要 front 还指这块就能读；
3. **RUN 复核（Dekker 配对）**：读者"refcnt++ → 读 state"，重置方"store state(release) → 读 refcnt"。
   缺这条，freeze 的 drain 会漏掉刚过状态检查、尚未计数的读者（§7a）。

**为何 ③ 的 state 是 release/acquire**：freeze 发布 state 与布局同链——读者 acquire 看到
RUN 即可安全读新布局。unpin 用 fetch_sub release，与 commit 候选扫描的 **acquire 读 refcnt**
建 happens-before（C11 模型下否则即数据竞争，TSan 如实报告——这是被 test_stats_race 钉死过的坑）。

## 5. 必读协议二：三写入口与 lazy 还原（`datalink.c`）

### 5.1 覆盖粒度分工

| 入口 | 粒度 | 成帧 |
|---|---|---|
| `write_frame` L166 | 稀疏散点/逐点 ts·quality | 两段式：ent_check 整批校验（**类型不符整批拒绝零副作用**）→ ent_write；批内 index 连续走偏移增量步进（O(1)，历史 O(n²) 的修复） |
| `write_packed` L210 | 域内同型连片 | 同构校验 + bytes 契约 → 1 memcpy + ts 填充 + quality memset |
| `replace_packed` L255 | 整域替换 | 全量覆盖**无需 lazy 还原** |

三入口同拍可叠加（replace 后 write_frame 补 quality 不触发还原）。

### 5.2 lazy 底版还原（back 比 front 旧的问题）

```c
if (B->last_dirty[dom->id] > b->valid_thru && !B->dirty[dom->id])
    memcpy(back ← front, REGION_BYTES(dom));   /* 该域上上次拍摄后本 staging 从未写过 */
```

back 是复用的 staging：未写的点残留的是**两拍前**的数据，必须从 front 归位。
`dirty` 标志区分"pending 已发布"与"pending 在本 staging"两态。
`valid_thru`/`last_dirty` 都挂在 buffer 上随版本走， donc 判据天然跨 re-freeze 正确。

### 5.3 commit 发布顺序（L280-366，顺序铁律）

1. gap-copy（T12）：隔拍未写的域从 front 兜底拷入 back；
2. **候选 back 预扫描**（E_BUSY 零副作用）：扫描提前到发布前——池尽时要么完整成功要么零副作用，
   杜绝"数据已发布却报错"的语义裂缝；候选**同时排除 front 与 back**——排除 front 封住
   "读者已验 front 尚未 refcnt++"的窗口；
3. 定稿头：seq=++seq_gen、valid_thru、commit_ts、dseq[]/last_update_ts[] 版本化刷新；
4. **epoch 先于 front，顺序不可换**（L360 注释）——这是 §5.4 双重校验成立的前提；
5. 清 dirty，计数，返回。

```mermaid
flowchart LR
    A[gap-copy 隔拍兜底] --> B[预扫描候选 back<br/>排除 front+back, refcnt==0]
    B -->|无候选| Z[E_BUSY 零副作用]
    B -->|有| C[定稿 seq/valid_thru/ts + dseq]
    C --> D[epoch++ release]
    D --> E[front=新候选 release]
    E --> F[back=新候选 rlx]
    F --> G[清 dirty, n_commits++]
```

## 6. 必读协议三：订阅判定（`subscribe.c` spec 05 §3）

- 订阅对象 `sdbus_sub_t` **存调用方**——commit 永远 O(1)，无列表无遍历；
- `base_seq`（相位原点）在 sub_init 时经 **pin 协议**读（不裸读 front.seq——§7.2 修复）；
- 到期判定：
  - UPDATES：`changed = 每域 dseq[] > last_seq`（**同值写入也算更新**）；
  - PERIODIC：整数除法相位 `q = (seq − base_seq) / every_n`，`due = q_now > q_last`；
- 交付从**同一次 pin 的版本**拷出：版本一致、不补发中间版本（跳拍合并）、成功才推进游标；
- 校验全部先于 pin（与 commit E_BUSY 同纪律），失败零副作用游标不动；
- poll_view 借用回调把存活期钉死在调用内，三层新鲜信号 `changed / updated_this_seq / worst_quality`。

## 7. 必读协议四：快照与 deactivate（`reader.c` + `instance.c`）

- `snapshot_ref` = pin 当前 front 并**长持**：不占候选池（ref>0 的块 commit 自动排除），
  池尽压力体现在写端 E_BUSY；
- deactivate（§7a）**只原子翻 state**；drain/pool 重置/pub_gen++ 全部**延迟到下次 freeze**：
  已 pin 的快照在 BUILD 态仍可读，freeze 遇未释放 pin → drain 10ms 超时返 E_BUSY（调用方
  unref 后重试），助记：`deactivate → freeze E_BUSY → snapshot_unref → freeze OK`；
- 布局变化（re-register 后）→ 池 fini+init 重建；布局不变 → 复用。

## 8. 状态机与构建期（`instance.c` + `builder.c`）

```mermaid
stateDiagram-v2
    [*] --> BUILD : sdbus_create(cfg)
    BUILD --> BUILD : register / freeze_static 校验失败留在 BUILD
    BUILD --> RUN : freeze（compute_layout → nametab → pool → state release）
    RUN --> BUILD : deactivate（只翻 state，drain 延迟）
    BUILD --> RUN : 再 freeze（drain 等 pin 归零 → 池复用或重建）
    BUILD --> [*] : destroy
```

- 守卫进位：BUILD 调运行 API → E_NOTRUN；RUN 调构建 API → E_NOTBUILD；
  伪 handle/magic 破坏 → E_INVAL（test_p0/p6 钉死）；
- `compute_layout`（builder L203-219）：点序紧密、ts 4 对齐、域间 8 对齐；
- `freeze_static`：从 `sdbus_layout_t`（gen_binding.py 产出）**零拷装配**——types/pnames 指
  外部 const，须存活至 destroy（destroy 按 static_layout 跳 free）；校验含三段自序/相邻不交
  （免 O(n²) 全域相交检测）/无符号回绕；池与 RUN 发布与动态 freeze 完全同路 → 两条路径
  读侧行为逐字段可比（test_p4 golden）；
- 重名域在 **freeze 期** nametab 探测拒绝（BUILD 期允许同名共存——注册只查非空/超长）。

## 9. 平台 Port（`src/platform/`）

| 件 | 角色 |
|---|---|
| `sdbus_plat.h` | Port 契约 P0：`plat_alloc/free` + `plat_now_us`，全文 20 行 |
| `sdbus_atomic.h` | 原子窄接口：C11 `stdatomic` 或 GNU `__atomic`，内存序相同；`SDBUS_MCU_BARE`（toolchain-cortex-m3 注入）时 u64 仍由 PRIMASK 关中断保护 |
| `plat_default.c` | 宿主 correct-but-slow：posix_memalign + CLOCK_MONOTONIC |
| `plat_mcu.c` | 裸机（mps2-an385）：默认 512KB 静态 arena + 整块复用空闲链 + bump 分配；块头跨度和 payload 均 8 对齐；SysTick 1µs 惰性启动时基 |

平台选源以 `CMAKE_SYSTEM_NAME=="Generic"` 分流（toolchain-cortex-m3.cmake 设 Generic → plat_mcu）。
旧 `SDBUS_PLAT` 不再作为有效开关。公共配置入口是 `sdbus_cfg.h`；
直接集成源码时可用 `SDBUS_CONFIG_HEADER` 覆盖默认值，CMake target 则传播同一份
构建配置，拒绝应用侧不匹配的名称/域数/池大小设置。

内部结构保持自然对齐，不使用 `packed`。MCU 块头去掉了多余填充字段，
Cortex-M3 上为 8 字节；实例的 64 位计数集中在一起，减少字段间填充。
版本缓冲的 `data[]` 起点仍须保持 8 对齐，供尾部的 64 位域元数据使用。

## 10. 按什么顺序读代码

Day 1 建立"协议直觉"（§3-§5 对应）：

1. `sdbus_internal.h` 全文——把字段和 §3 对上
2. `reader.c`（~150 行）——pin 协议全貌
3. `datalink.c` 的 commit（L280-366）——发布顺序铁律
4. `datalink.c` 的三个写入口——对照三粒度分工与 lazy 判据

Day 2 建立"生命周期直觉"（§7-§8 对应）：

5. `instance.c` 全文——状态机与守卫
6. `builder.c` compute_layout + freeze_static 校验谱
7. `subscribe.c` judge_due + 交付路径
8. `nametab.c`（~90 行）收尾

按测试对照读（每条协议都有钉死它的测试）：

| 协议点 | 钉死的测试 |
|---|---|
| pin 双校验/无撕裂 | `concurrency/test_p2.c` T1 金丝雀 |
| lazy 还原/隔拍兜底 | `unit/test_p1.c` T12/T13 |
| 订阅两模式/游标零副作用 | `unit/test_sub.c` |
| deactivate→freeze E_BUSY 往返 | `unit/test_p6.c` F 段 |
| freeze_static==动态 golden | `unit/test_p4.c` T19 |
| 状态机/伪 handle | `unit/test_p0.c` |
| 观测竞争回归 | `concurrency/test_stats_race.c` |
| 全部错误/边界守卫 | `unit/test_p6.c`（770/780=98% 行覆盖主贡献者） |

## 11. 构建与验证入口

```bash
cmake -S . -B build && cmake --build build -j8   # 宿主默认 ASan+UBSan
cd build && ctest                                 # 15 target 全跑
# 覆盖率（必须 setarch：WSL2 高熵 ASLR 会让 ASan shadow memory 失败）
cmake -S . -B build-cov -DCMAKE_C_FLAGS="--coverage -g -O0"
setarch $(uname -m) -R ctest --test-dir build-cov
python3 scripts/covagg.py                        # 行覆盖汇总（当前 770/780 = 98%）
bash scripts/run_tsan.sh                          # TSan（clang，独立 flag）
cmake -S . -B build-cm3 -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-cortex-m3.cmake   # 裸机矩阵
```

测试目标**直接编源码**而非链 .a——预编译库会让被测代码逃过 sanitizer 检查（CMakeLists L26 注释）。

## 12. 藏在注释里的纪律清单（grep 锚点）

| 纪律 | 位置 |
|---|---|
| E_BUSY 零副作用（先预扫描后发布） | `datalink.c` 文件头 L4-9 |
| 校验整批拒绝零副作用 | `write_frame` L173-176 |
| epoch 先于 front 不可换 | `commit` L360-364 |
| 候选排除 front + refcnt acquire 读 | `commit` L318-340 |
| §7a Dekker 配对 | `reader.c` L8-14 |
| REGION_BYTES 值区/ts 间 1~3B 填充坑 | `sdbus_internal.h` L11-18 |
| O(n²)→增量步进 | `ent_write` L139-163 |
| seq 升格原子（TOCTOU 诊断读） | `sdbus_internal.h` L57-60 |
| lazy 判据两态区分 | `write_frame` L182-190 |

## 13. 延伸阅读

- `docs/spec/02-core-design.md`：并发协议原稿（spec §5）
- `docs/spec/04-architecture.md`：架构总图与状态机设计
- `docs/spec/05-subscriptions-proposal.md`：订阅语义（新鲜度=查询不调度）
- `docs/testing.md`：构建矩阵与运行细节（ASan×高熵、TSan 环境、体积裁剪）
- `docs/api-review.md`：一次完整 API 审查的缺陷清单与修复记录（历史坑索引）
