# SDBus Spec 04 — 架构视图（目录 / 架构图 / 时序 / 状态机）

本文是 spec 00~03 的图形化总览与结构固化，供评审与新人入手；
无新增决策（除标注「本文固化」的两处细节）。

## 1. 仓库目录结构

```
SDBus/
├── include/sdbus/
│   ├── sdbus.h                  # 核心 API：建表、生命周期、读写与快照
│   ├── sdbus_ext.h              # 扩展 API：订阅与运行诊断，包含核心头
│   ├── sdbus_cfg.h              # 独立配置入口及默认值
│   └── sdbus_cfg.h.in           # CMake 共享构建配置模板
├── src/
│   ├── core/                    # 平台无关核心（只依赖 src/platform）
│   │   ├── instance.c           #   create / destroy / 状态机
│   │   ├── builder.c            #   域注册、freeze：布局计算+名字表+池分配
│   │   ├── nametab.c            #   freeze 期静态 hash 表（只读查询）
│   │   ├── datalink.c           #   write_frame / commit / 池管理（含 lazy 拷贝）
│   │   ├── reader.c             #   pin 协议 / read / snapshot
│   │   └── observe.c            #   stats / dump / validate
│   └── platform/
│       ├── sdbus_plat.h         #   port 契约：原子/屏障/拷贝/ts 源/分配钩子
│       ├── plat_default.c       #   correct-but-slow 默认实现（weak 覆盖位）
│       ├── sdbus_atomic.h        #   C11/GNU 原子窄接口；MCU u64 关中断保护
│       └── plat_mcu.c           #   静态 arena 分配和 SysTick 时间源
├── tests/
│   ├── unit/                    #   T7 T8 T9 T15 T18（无并发依赖）
│   ├── concurrency/             #   T1~T6 T10 T16 T17（TSan/ASan/UBSan CI）
│   └── stress/                  #   T13 稀疏更新压测、T14 新鲜度长跑
├── examples/
│   ├── bare/                    #   单进程裸用（P3 交付的最小样例）
│   └── freshness/               #   新鲜度消费示范（last_dirty / valid_thru）
├── tools/
│   ├── gen_binding.py           #   点表→生成 .c/.h（布局表及域消息体）
│   ├── point_table.schema.json  #   点表结构校验
│   └── templates/              #   Jinja2 C 源文件与头文件模板
├── docs/spec/                   #   00 边界 / 01 API 模型 / 02 Core 设计 /
│                                #   03 Port / 04 本文
├── CMakeLists.txt               #   纯库构建无额外依赖；port 由编译期开关选择
└── Makefile                     #   MCU 侧极简构建入口（可裁剪 tests/）
```

分仓原则：`src/core` 不 include 任何系统头（经 `sdbus_plat.h` 间接）；
公开 C ABI 由 `sdbus.h` 和 `sdbus_ext.h` 声明，二者链接同一个库；
内部头不对应用公开。

## 2. 架构总图

```mermaid
flowchart TB
    subgraph UP["上层应用 / 绑定层（Core 之外，另仓）"]
        RTDB["RTDB（第一个应用：拍节奏/N×10ms 切片/mmap 旁路）"]
        CPP["C++ 用户（直接 include 生成的 .h）/ Rust / Go（C ABI FFI）"]
        L4["L4 通道进程 / 诊断工具"]
    end

    subgraph CORE["SDBus Core —— 被动原语库（无线程、无节奏、无 IPC）"]
        direction TB
        API["C ABI: sdbus.h / sdbus_ext.h"]
        LIFE["instance + builder + nametab<br/>BUILD 期：注册→freeze→布局/名字表/池"]
        WRITE["datalink: write_frame / commit<br/>lazy 域拷贝 + 发布"]
        READ["reader: pin(双校验) / read / snapshot"]
        OBS["observe: stats / dump / validate"]
        POOL["buffer 池（pool_n = 3+H）<br/>front 原子指针 | epoch | refcnt"]
    end

    subgraph PORT["platform port（spec 03，编译期选择）"]
        ATOM["原子/屏障<br/>(C11 | 单核降级)"]
        COPY["拷贝后端<br/>(memcpy | AVX/NEON/DMA)"]
        TS["时间源<br/>(vDSO | cycle)"]
        HOOK["分配钩子<br/>(malloc | 静态段/shm)"]
    end

    UP --> API
    API --> LIFE
    API --> WRITE
    API --> READ
    API --> OBS
    LIFE --> POOL
    WRITE --> POOL
    READ --> POOL
    CORE --> PORT
```

三个要点在图上可直读：

1. **唯一跨模块边界 = C ABI**：上层（含 RTDB）按需包含核心头或扩展头；
   内部模块划分是实现细节。
2. **全部并发集中在 POOL 一个方框**：跨线程共享仅 3 个字
   （front / refcnt / epoch，spec 02 §5.4），上下游模块皆单线程或无状态。
3. **平台差异全部下沉 PORT**：core 编译期选定 port，无运行时探测。

## 3. 时序设计

### 3.1 写入 → 提交 → 发布（宿主线程，写/commit 外部串行）

```mermaid
sequenceDiagram
    participant H as 宿主导线程
    participant D as datalink
    participant BK as back buffer
    participant FT as front（原子）

    H->>D: write_frame(dom, ents, n)
    D->>D: last_dirty[dom] > back.valid_thru ?
    alt 隔拍后首次写该域
        D->>BK: 从 front 补拷同域区段（还原最新底版）
    end
    D->>BK: 写值区 + ts[]/quality[]（逐条校验 index/类型）
    Note over D: last_dirty[dom] = seq+1；dirty[dom] = 1

    H->>D: commit()
    D->>D: 池扫描寻找新 back（refcnt==0 且 ≠front/back）
    loop 池尽且 busy handler 返回 RETRY
        D-->>H: 同步调用 handler(attempt)
        Note over H: handler 可等待/退避，再要求同一次 commit 重试
        H->>D: 返回 RETRY
        D->>D: 重新扫描池
    end
    alt 池尽
        D-->>H: E_BUSY（未注册 handler 或 handler 返回 STOP）
    else 成功
        D->>BK: 补拷缺口域并写入新版本元数据
        D->>BK: epoch+1（release）
        D->>FT: 原子切换 front 到原 back
        D->>D: 候选槽就位为新 back
        D-->>H: OK
    end
```

### 3.2 读者 pin（任意线程；read / read_batch 共用，含重试路径）

```mermaid
sequenceDiagram
    participant R as 任意读者线程
    participant FT as front（原子）
    participant B as buffer b

    R->>FT: load acquire → b
    R->>B: epoch load（relaxed，安全性锚定上一行 acquire）
    R->>B: refcnt +1（relaxed）
    alt 双重校验：epoch 已变 或 front ≠ b
        R->>B: refcnt −1（release）
        Note over R: goto retry（读路径自带重试，无需上层干预）
        R->>FT: 重新 load → 新版本
    else 双重校验通过
        R->>B: 安全读值区/ts/quality（unpin 前保证不被改写）
        R->>B: 一次复制一个或多个域后 refcnt −1
    end
```

### 3.3 生命周期与在飞读者（spec 02 §7a）

```mermaid
sequenceDiagram
    participant H as 宿主（生命周期所有者）
    participant R as 读者线程
    participant S as Core 实例

    H->>S: create → BUILD
    H->>S: register_domain / register_points ×N
    H->>S: freeze（发布 seq=0 全零初始版本）→ RUN
    R->>S: read_batch → 校验并 pin 当前版本
    H->>S: deactivate → DEAD（不再接受新运行操作）
    Note over S: 已在飞的复制可完成，池保留到 destroy
    R->>S: 复制所有域并 unpin 后返回
    H->>S: 停止其他 API 调用并 destroy（debug 断言全部 pins==0）
    H->>H: 布局变化时另建实例 B：BUILD → RUN
```

**本文固化之一**：freeze 的动作包含**发布 seq=0 的全零初始版本**
（epoch=1，front 指向一个清零 buffer），因此 RUN 态下首次 read 无需
先经过一次 commit —— 与 F1 清零约定、T16（commit 后读全零）自洽，
此前 spec 02 未显式写明。

## 4. 状态机设计

### 4.1 实例状态机

```mermaid
stateDiagram-v2
    [*] --> BUILD: create
    BUILD --> BUILD: register_domain / register_points
    BUILD --> RUN: freeze<br/>(布局+名字表+池清零+发布 seq=0)
    RUN --> DEAD: deactivate<br/>(保留布局/池到 destroy)
    BUILD --> DEAD: destroy
    RUN --> DEAD: destroy<br/>(先外部停止所有 API 调用)

    note right of RUN
        唯一数据面运行态
        write/commit（宿主串行）
        read/snapshot/lookup/observe（任意线程）
    end note
```

迁移表（API × 守卫 × 动作 × 错误码）：

| 当前态 | 事件/API | 守卫 | 次态 | 动作 / 错误 |
|---|---|---|---|---|
| BUILD | register_domain / points | 配额未满、名字合法 | BUILD | 追加描述；违者 EINVAL / ENAMETOOLONG |
| BUILD | freeze | — | RUN | 布局计算、构建名字表、池清零、发布 seq=0 初始版 |
| RUN | write_frame / commit | 宿主串行契约 | RUN | §3.1 时序；池尽默认 E_BUSY，可选 handler 重试 |
| RUN | read / read_batch 等 | — | RUN | pin 协议；BUILD 早期调用者此处不可能 |
| BUILD | read / read_batch | — | BUILD | 返回 ENOTRUN（§7a 一致错误路径） |
| RUN | deactivate | — | DEAD | 禁止新运行操作；布局、名字表和池保留 |
| BUILD/RUN/DEAD | destroy | 外部停止所有 API 调用；debug pins==0 | 已释放 | 释放池与实例；断言失败 → abort+诊断 |

要点：**状态只能在宿主（生命周期所有者）线程推进**；读者线程对状态机
只读；销毁前的调用排空由宿主负责。

### 4.2 buffer 状态机（池成员的一生）

```mermaid
stateDiagram-v2
    [*] --> FREE: freeze 清零初始化
    FREE --> BACK: commit 池扫描选中（refcnt==0 且 ≠front）
    BACK --> FRONT: epoch+1 → exchange 发布
    FRONT --> FREE: 被换下 且 refcnt==0（下一拍即可复用）
    FRONT --> GHOST: 被换下 时仍有在飞 pin
    GHOST --> FREE: 最后一个 unpin（release）
    note right of GHOST
        GHOST 期间绝不被改写（§5.4 正确性）
        FRONT 可同时被多读者叠加 pin
        （refcnt 只影响回收，不影响角色）
    end note
```

与图形学 swap-chain 的同构对照：FREE=可回收、BACK=离屏渲染中、
FRONT=已上屏、GHOST=in-flight fence 未过。池尺寸公式
池至少 3 块；多个在飞读者可能同时 pin 不同旧版本，需按并发量和
调用时长配置池，池尽时 commit 默认返回 E_BUSY。若注册 busy handler，
可在同一次 commit 调用中等待并重试；读侧只释放槽位，不驱动发布。

### 4.3 两个状态机的正交关系

实例态（BUILD/RUN/DEAD）与 buffer 态（FREE/BACK/FRONT/GHOST）**相互独立**：
deactivate 只关闭运行入口，不触碰 buffer 态——已 pin 的 buffer 停留
GHOST，直到在飞读者 unpin；destroy 前宿主必须排空所有读者。

## 5. 内存布局（图示）

```
sdbus_t 实例                          池（pool_n 个，连续分配）
┌──────────────────────┐             ┌─────────┬─────────┬─────────┬───┐
│ state / domains[]    │             │ sdbuf_t │ sdbuf_t │ sdbuf_t │…  │
│ nametab(只读)        │             └────┬────┴─────────┴─────────┴───┘
│ data_size / pool     │                  │ refcnt · epoch · seq
│ _Atomic front ───────┼──────────────►───┤ commit_ts · valid_thru
│ back / seq_gen       │                  ├─────────────────────────────┐
│ last_dirty[n_dom]    │                  │ data[]（全域区段连续拼接）│
│ dirty[n_dom]         │                  │  dom0值区│dom0 ts[]│dom0 q[]│
└──────────────────────┘                  │  dom1值区│dom1 ts[]│dom1 q[]│
                                          │  ...                       │
                                          └─────────────────────────────┘
```

- header 与 `data[]` 的边界按 cache line 对齐（spec 03 常量）。
- 全部域只读元数据在实例侧；buffer 内只有数据，无指针 →
  天然可整体 mmap / 序列化，衔接 §13 create_in_region 钩子。

## 6. 实现语言决策（记录，非新决策）

决策不变：**Core = C11 实现 + C ABI；编译期特化归生成层**。
分层理由（详细论证见会话记录，此处存档要点）：

1. **ABI 是防火墙，实现语言是可替换件**：C ABI 定死后，未来用任何
   语言重写 Core 内部都不影响使用者——语言选择不是一次性赌博。
2. **热点是 memcpy + 3 个原子字**，不是类型分发：模板在热路径无物可优化。
3. **类型化读写采用「点表→gen_binding→域消息体」**：
   点表本质是数据（寄存器表/IDL），不是语言类型系统；Core 内省 API
   （spec 02 §6）即 codegen 的输入。生成的 .h 保持 C++-clean，
   C++/Rust/Go 均经 C 头或 C ABI 消费，不设语言特化生成目标（§6a）。
4. MCU 工具链 / 认证 / 绑定友好性偏向 C11 freestanding 子集。

### 6a. 编译期特化管线（分支消除的正解位置）

「泛型 + constexpr 编译期分支检测」的实质 = **特化**：把 (type, index)
从运行期值变成编译期常量，`switch(type)` 自然消失。两条实现路线——
codegen（protobuf/DBC/ASN.1 一系，工业界主流）与 C++ 模板——产物等价；
但**点表单一事实源必须是数据**，模板路线免不了「表→编译期表述」的
转换步骤，只能改变生成目标格式，改变不了「需要生成」本身。故特化
统一由生成器承担：

```
点表(数据) → tools/gen_binding.py
   └→ C/MCU：生成 .c+.h —— schema_init() 自动填表
              + packed 域消息体与接线校验
              （schema 固定时，freeze 布局/名字表亦可构建期算好生成
               const 表，固件砍掉 BUILD 期逻辑）
```

- 生成代码保持 **C++-clean**（无 VLAs、显式转换、`extern "C"` 守卫）：
  C++ 用户直接 include 生成的 .h，即获得全部编译期检查与零分支访问
  ——**不设 C++ 模板生成目标**（其相对生成 C 头的边际收益≈0，
  却多一条要测的编译路径）。
- Rust/Go：将来有真实需求时走 cgo/C-FFI 包生成的 C ABI，同样不经
  语言特化层。
- 点表结构由 `tools/point_table.schema.json` 校验；Python 负责布局和符号检查，
  Jinja2 模板只负责渲染 C。两项 Python 依赖均只用于构建期。

Core 保留运行期注册 ABI 的硬理由：**动态 schema 部署**（Linux 侧新通道
接入是运行期行为，无法 codegen）→ 编译期特化只能是 Core 之上的可选层。

### 6b. 编译期配置：`SDBUS_CFG_STATIC_SCHEMA`（nanopb 式裁剪位）

切面论证：Core 的类型本就是声明式常量，真正的分野是 **schema 构建时机**
（运行期计算 vs 构建期生成），故开关名不叫 dynamic types。

| 配置 | 语义 |
|---|---|
| `=0`（默认） | 动态构建：register_* + freeze 现算布局/名字表 |
| `=1`（MCU） | 静态 schema：`sdbus_freeze_static` 装入 gen_binding
                预计算 const 布局表；省去动态注册和布局计算，
                仍校验布局、构建名字表并分配缓冲池 |

- 配置经 `include/sdbus/sdbus_cfg.h` 注入（默认值 + 可选项目配置头）；
  CMake 将共享配置传播给库与应用。实现使用数值 `#if`，不以 `#ifdef`
  判断开关；**不用条件编译从 sdbus.h 挖函数**——动态 API 在
  静态模式返回 ENOTSUP，ABI 面与测试矩阵保持单一。
- 一致性闭环（T19，gen_binding 落地时启用）：生成器产出的布局表
  必须逐字段等于 freeze 现算结果（golden test），生成器 bug 无处藏。
- 详见 spec 02 §13-3。

后手（P1 benchmark 后再定）：若生成层 + 按域类型已知后写路径仍有
残留 switch，Core 增加按类型分组的写 API（如 `sdbus_write_u16s`）、
纯 C 内消分支，与模板例化等价。
