/**
 * @file    sdbus.h
 * @brief   SDBus — SnapshotDomainBus 核心 API（spec 01/02）
 *
 * 进程内被动原语库：无线程、无节奏、无 IPC。单写者发布版本化快照，
 * 任意多读者按版本一致性读取（spec 02 §4）。
 * 订阅和运行诊断见 sdbus_ext.h。
 *
 * @section sec_conc 并发契约（spec 02 §4）
 *  - create/register/freeze/deactivate/destroy : 生命周期线程（外部串行）
 *  - write_frame/write_packed/replace_packed/commit : 宿主线程（外部串行）
 *  - read/read_batch/lookup                    : 任意线程（RUN 态）
 *
 * @section sec_err 错误模型（spec 02 §7）
 *  全部 API 返回 sdbus_status_t（构建函数以 NULL 表示失败）；校验类
 * 失败保证零副作用。
 */
/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SDBUS_H
#define SDBUS_H

#include <stddef.h>
#include <stdint.h>
#include <sdbus/sdbus_cfg.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 常量与基础类型 ---- */

#define SDBUS_VERSION_MAJOR 0
#define SDBUS_VERSION_MINOR 1

/** 总线实例：不完全类型，句柄 opaque，内部结构对使用者隔离。 */
typedef struct sdbus_s sdbus_t;
/** 域句柄：BUILD 期 sdbus_register_domain() 产出，仅在所属实例存活期间有效。 */
typedef struct sdbus_domain_s* sdbus_domain_t;
/** 状态码，取值见 SDBUS_OK 起的错误枚举。 */
typedef int sdbus_status_t;

/** 错误码（spec 02 §7）。 */
enum {
    SDBUS_OK = 0,           /**< 成功 */
    SDBUS_E_INVAL,          /**< 参数/契约违反 */
    SDBUS_E_BUSY,           /**< 池尽（fail-fast，零副作用） */
    SDBUS_E_NOTRUN,         /**< 非 RUN 态调用运行期 API */
    SDBUS_E_NOTBUILD,       /**< 非 BUILD 态调用构建期 API */
    SDBUS_E_NOENT,          /**< 预留（lookup 未命中现以 NULL 表示） */
    SDBUS_E_NAMETOOLONG,    /**< 预留（名字超长现并入 E_INVAL） */
    SDBUS_E_FULL,           /**< 预留（配额满现并入 E_INVAL） */
    SDBUS_E_RANGE,          /**< 越界 */
    SDBUS_E_NOTSUP,         /**< 静态 schema 模式下动态注册不可用 */
};

/** 测点值类型。 */
typedef enum {
    SDBUS_T_BOOL = 0, SDBUS_T_U16, SDBUS_T_I16, SDBUS_T_U32,
    SDBUS_T_I32, SDBUS_T_F32, SDBUS_T_F64, SDBUS_T_BLOB8,
    SDBUS_T_COUNT
} sdbus_type_t;

/** ts 旁挂（采集时刻）粒度。 */
typedef enum { SDBUS_TS_US = 0, SDBUS_TS_MS } sdbus_ts_unit_t;

/**
 * 成功发布新版本后的同步通知回调。
 * 回调运行在调用 sdbus_commit() 的线程中；seq 是已发布版本号。
 */
typedef void (*sdbus_commit_hook_fn)(uint64_t seq, void* udata);

typedef enum {
    SDBUS_BUSY_STOP = 0,    /**< 本次返回 SDBUS_E_BUSY */
    SDBUS_BUSY_RETRY,       /**< 由同一次 commit 重新扫描池 */
} sdbus_busy_action_t;

/** 池尽时在提交线程同步调用；attempt 为本次 commit 的第几次池尽（从 0 开始，饱和计数）。 */
typedef sdbus_busy_action_t (*sdbus_busy_handler_fn)(uint32_t attempt, void* udata);

/* ---- 配置 ---- */

/** 构建配置：sdbus_create() 传入，freeze 后不可变。 */
typedef struct {
    uint32_t        pool_n;   /**< 快照池 buffer 数，至少 3；0 → 编译期 SDBUS_POOL_N。
                                   每个在飞读调用（read/read_batch/poll_copy 等）
                                   最多占 1 个槽，front/back 各占 1 个：
                                   pool_n ≥ 最大并发读调用数 + 3 时 commit
                                   永不返回 E_BUSY（默认 4 → 1 个并发读者） */
    sdbus_ts_unit_t ts_unit;  /**< ts 旁挂粒度，默认 SDBUS_TS_US */
} sdbus_config_t;

/* ---- 构建期描述子 ---- */

/** 域描述：sdbus_register_domain() 入参。 */
typedef struct {
    const char* name;         /**< 域名，唯一定位键（进名字表） */
} sdbus_domain_desc_t;

/** 点描述：sdbus_register_points() 入参。 */
typedef struct {
    const char*  name;        /**< 点名（域内唯一；信息性，不参与寻址） */
    sdbus_type_t type;        /**< 值类型（决定布局宽度） */
} sdbus_point_desc_t;

/* ---- 生命周期与状态机 ---- */

/**
 * @brief  创建总线实例（BUILD 态）。
 * @param  cfg 配置指针，必须非 NULL；仅创建期读取，不保存。
 * @return 总线句柄；失败返回 NULL（cfg 非法/分配失败）。
 * @note   线程契约：构建线程调用（spec 02 §4）。
 */
sdbus_t*       sdbus_create(const sdbus_config_t* cfg);

/**
 * @brief  销毁总线实例并释放其全部资源。
 * @param  bus 总线句柄，NULL 为合法 no-op。
 * @note   销毁前必须停止所有 API 调用。可从任意状态
 *         调用；RUN 态下也可先用 deactivate 停止 RUN-only 操作。
 */
void           sdbus_destroy(sdbus_t* bus);

/**
 * @brief  BUILD→RUN：布局冻结、池就绪、发布 seq=0 初始全零版本。
 * @param  bus 总线句柄。
 * @retval SDBUS_OK         进入 RUN 态
 * @retval SDBUS_E_NOTBUILD 当前不在 BUILD 态
 * @retval SDBUS_E_*        布局/配额校验失败，仍处 BUILD
 * @note   动态模式在此步计算布局（值区/ts/quality 三段拼接）。
 */
sdbus_status_t sdbus_freeze(sdbus_t* bus);

/**
 * @brief  配置成功提交通知回调（仅 BUILD 态）。
 * @param  fn    回调；NULL 表示不配置通知。
 * @param  udata 原样传给回调，须至少存活到 bus 销毁。
 * @retval SDBUS_OK       配置成功
 * @retval SDBUS_E_INVAL  bus 无效
 * @retval SDBUS_E_NOTBUILD bus 不处于 BUILD 态
 * @note   freeze 后不可更改。每次 sdbus_commit() 成功发布后同步调用，
 *         失败提交不会通知；回调应快速、非阻塞，不得重入写入/提交 API。
 *         通知可合并，消费者应读取最新快照，而非将其当作事件队列。
 */
sdbus_status_t sdbus_set_commit_hook(sdbus_t* bus,
                                     sdbus_commit_hook_fn fn, void* udata);

/**
 * @brief 配置池尽处理器（仅 BUILD 态）；fn 为 NULL 时不等待。
 * @note  udata 原样传给处理器，须至少存活到 bus 销毁。处理器可等待
 *        或退避，再返回 RETRY；由外层 commit 重试。不得重入同一 bus
 *        的写入、提交或生命周期 API。建议设置截止时间，并在重试前
 *        给读者运行机会；库不设置超时，也不代替处理器休眠。
 * @retval SDBUS_OK         配置成功
 * @retval SDBUS_E_INVAL    bus 无效
 * @retval SDBUS_E_NOTBUILD bus 不处于 BUILD 态
 */
sdbus_status_t sdbus_set_busy_handler(sdbus_t* bus,
                                      sdbus_busy_handler_fn fn, void* udata);

/**
 * @brief  RUN→DEAD：原子关闭实例；布局与池保留到 destroy。
 * @param  bus 总线句柄。
 * @retval SDBUS_OK       进入 DEAD 态
 * @retval SDBUS_E_NOTRUN 当前不处于 RUN 态
 * @note   不释放内存；已在飞的读调用可完成。此实例不能再 freeze 或注册；
 *         布局变化请创建新实例。
 */
sdbus_status_t sdbus_deactivate(sdbus_t* bus);

/* ---- BUILD 期注册（动态模式；SDBUS_CFG_STATIC_SCHEMA=1 不可用） ---- */

/**
 * @brief  注册一个域（动态模式）。域名进名字表，domain id 按注册序分配。
 * @param  bus  总线句柄（BUILD 态）。
 * @param  desc 域描述；name 拷入域对象，调用方释放后无引用。
 * @return 域句柄；失败返回 NULL（参数非法/配额满/静态构建）。
 *         重名不在本步拦截——延迟到 freeze 建名字表时以
 *         E_INVAL 拒绝（nametab）。
 */
sdbus_domain_t sdbus_register_domain(sdbus_t* bus,
                                     const sdbus_domain_desc_t* desc);

/**
 * @brief  为域批量注册测点（动态模式）。
 * @param  bus 总线句柄（BUILD 态）。
 * @param  dom 目标域句柄。
 * @param  pts 点描述数组；name/type 拷入，所有权不转移。
 * @param  n   数组长度（n>0 时 pts 必须非 NULL）。
 * @retval SDBUS_OK      成功
 * @retval SDBUS_E_NOTBUILD 当前不在 BUILD 态
 * @retval SDBUS_E_INVAL 参数非法/分配失败（含点名/类型非法）
 */
sdbus_status_t sdbus_register_points(sdbus_t* bus, sdbus_domain_t dom,
                                     const sdbus_point_desc_t* pts,
                                     size_t n);

/* ---- 静态 schema（spec 02 §13-3 / spec 04 §6a）----
 * gen_binding 预计算布局表（点表单一事实源 → 生成器 → const 表），
 * freeze 退化为校验+装配+发布：无布局计算、无点名打包、无构建期分配。
 * 与动态 freeze 的逐字段等价由 T19 golden 保证（生成器 bug 无处藏）。 */

/** 静态布局中的单域描述（由 tools/gen_binding.py 生成）。 */
typedef struct {
    const char*          name;       /**< 域名（拷入域对象） */
    uint32_t             n_points;   /**< 点数 */
    const sdbus_type_t*  types;      /**< [n_points]，外部 const，所有权不转移 */
    const char* const*   pnames;     /**< [n_points] 点名，可 NULL */
    /* 布局三段（与动态 compute_layout 同规则生成；运行期只校验不重叠
     * 不越界做安全底线，对齐等价性交给 T19 golden 而非运行期） */
    size_t               value_off;  /**< 值区在 data 块内的偏移 */
    size_t               value_size; /**< 值区大小（字节） */
    size_t               ts_off;     /**< ts 旁挂区偏移 */
    size_t               quality_off;/**< quality 旁挂区偏移 */
} sdbus_layout_dom_t;

/** 静态布局整体（sdbus_freeze_static() 入参）。 */
typedef struct {
    uint32_t                  n_domains; /**< 域数；域序即 domain id */
    size_t                    data_size; /**< 全域拼接总大小（字节） */
    const sdbus_layout_dom_t* doms;      /**< [n_domains]，区间按序不重叠 */
} sdbus_layout_t;

/**
 * @brief  静态 schema 冻结：校验外部布局表后装配发布（无运行期计算）。
 * @param  bus 总线句柄（BUILD 态）。
 * @param  lay 布局表。name 拷入域对象，lay/doms 数组返回后可释放；
 *         但 types/pnames（及指向的点名字符串）零拷指向外部
 *         const，须存活至 sdbus_destroy，调用方不可提前释放。
 * @retval SDBUS_OK         进入 RUN 态
 * @retval SDBUS_E_INVAL    布局非法（重叠/越界/域数超限）
 * @retval SDBUS_E_NOTBUILD 已在 RUN 态
 */
sdbus_status_t sdbus_freeze_static(sdbus_t* bus, const sdbus_layout_t* lay);

/* ---- 只读查询（freeze 后任意线程） ---- */

/**
 * @brief  按域名查域句柄。
 * @param  bus  总线句柄（RUN 态）。
 * @param  name 域名。
 * @return 域句柄；未命中返回 NULL（错误码通道不置位）。
 * @note   任意线程；仅在 RUN 态可查。freeze 后名字表不可变；
 *         生命周期结束后返回 NULL。
 */
sdbus_domain_t sdbus_lookup_domain(sdbus_t* bus, const char* name);

/**
 * @brief  域句柄 → 域名。
 * @return 指向域对象内存储的域名字符串（生命周期同 bus）；参数非法
 *         返回 NULL。
 */
const char*    sdbus_domain_name(sdbus_t* bus, sdbus_domain_t dom);

/**
 * @brief  查询域 ID（注册序 / 静态布局序）。
 * @param  out 输出 ID，非 NULL。
 * @retval SDBUS_OK      成功
 * @retval SDBUS_E_INVAL 域句柄或参数非法
 */
sdbus_status_t sdbus_domain_id(sdbus_t* bus, sdbus_domain_t dom,
                               uint32_t* out);

/** @brief 域内测点数。 */
uint32_t       sdbus_domain_points(sdbus_t* bus, sdbus_domain_t dom);

/** @brief 域总数。 */
uint32_t       sdbus_domain_count(sdbus_t* bus);

/**
 * @brief  按 id 取域句柄（id = 注册序 / 静态布局序）。
 * @return 域句柄；越界返回 NULL。
 */
sdbus_domain_t sdbus_domain_at(sdbus_t* bus, uint32_t i);

/** 点内省信息（F5；生成 schema 的运行期对照物）。 */
typedef struct {
    const char*  name;        /**< 点名（未注册点名时为 NULL） */
    sdbus_type_t type;        /**< 值类型 */
    size_t       value_off;   /**< 诊断：域值区内偏移（字节），非逐点读写入口 */
} sdbus_point_info_t;

/**
 * @brief  查询域内第 index 个测点的内省信息。
 * @param  out 输出缓冲，非 NULL。
 * @retval SDBUS_OK      成功
 * @retval SDBUS_E_INVAL 参数非法
 * @retval SDBUS_E_RANGE index 越界
 */
sdbus_status_t sdbus_point_info(sdbus_t* bus, sdbus_domain_t dom,
                                uint32_t index, sdbus_point_info_t* out);

/** @brief 域值区大小（字节）。 */
size_t         sdbus_domain_value_size(sdbus_t* bus, sdbus_domain_t dom);

/** @brief 域旁挂元数据区大小（ts + quality，字节）。 */
size_t         sdbus_domain_meta_size(sdbus_t* bus, sdbus_domain_t dom);

/* ---- 写路径 ---- */

/** 写入值 union（按声明类型取用）。 */
typedef union {
    uint8_t  b; uint16_t u16; int16_t i16; uint32_t u32;
    int32_t  i32; float f32; double f64; uint8_t blob8[8];
} sdbus_value_u;

/** 单个写条目（sdbus_write_frame 的批次元素）。 */
typedef struct {
    uint32_t      index;    /**< 域内点序号（0 起） */
    sdbus_type_t  type;     /**< 运行期校验 == 声明类型（T15） */
    sdbus_value_u val;      /**< 新值 */
    uint32_t      ts;       /**< 采集时刻，ts_unit 粒度；语义调用方定 */
    uint8_t       quality;  /**< 逐点质量（0 最差；业务阈值调用方定） */
} sdbus_wr_ent_t;

/**
 * @brief  局部修改（逐点条目）：整批校验后写入（未写的点保留
 *         底版值）。适合稀疏散点 / 逐点定制 ts·quality 的场景。
 * @param  dom  目标域句柄。
 * @param  ents 待写条目数组；非 NULL 的空批次（n==0）为 no-op。
 * @param  n    批次长度。
 * @retval SDBUS_OK      全批写入 staging
 * @retval SDBUS_E_INVAL 类型不符/参数非法（整批拒绝，零副作用）
 * @retval SDBUS_E_RANGE index 越界（同上，整批拒绝）
 * @note   仅宿主线程；写的是 staging 版本，须 @ref sdbus_commit 后才
 *         对读者可见。
 *
 * 写路径三个入口按"南向帧的覆盖粒度"选择：
 *   - 稀疏散点 / 逐点 ts·quality  → @ref sdbus_write_frame
 *   - 域内同型连片（一帧=小子集） → @ref sdbus_write_packed
 *   - 一帧=整域（帧域对齐）       → @ref sdbus_replace_packed
 * 三者可在同一拍对同一域叠加（依次生效），随 commit 一起发布。
 */
sdbus_status_t sdbus_write_frame(sdbus_t* bus, sdbus_domain_t dom,
                                 const sdbus_wr_ent_t* ents, size_t n);

/**
 * @brief  连片 packed 写（一帧=域内小子集）：points [start,
 *         start+count) 运行期校验为同构类型；vals 为按声明类型
 *         紧密排列的 count 个值（宿主端序），bytes 容量契约必须
 *         恰为 type_size×count（与读侧 value_cap 同型对称，尺寸
 *         理解错误直接拒绝而非静默截断）。ts/quality 以单值填充
 *         整片；个别点需变量时叠加 @ref sdbus_write_frame 覆盖。
 * @retval SDBUS_OK       整片写入 staging
 * @retval SDBUS_E_RANGE  越界
 * @retval SDBUS_E_INVAL  片内类型不同构 / bytes 不符 / 参数非法
 * @note   部分覆盖语义同 @ref sdbus_write_frame（未写的点保留
 *         底版值）。大批量同型测点（如 96 路电芯电压）比逐
 *         条目写快一个量级。
 */
sdbus_status_t sdbus_write_packed(sdbus_t* bus, sdbus_domain_t dom,
                                  uint32_t start, uint32_t count,
                                  const void* vals, size_t bytes,
                                  uint32_t ts, uint8_t quality);

/**
 * @brief  整域替换（一帧=整域，packed 值区）：vals 为全域稠密值串，
 *         bytes 容量契约必须恰为 @ref sdbus_domain_value_size()，
 *         布局与 sdbus_read 的 value_buf 完全对称（采集态结构体
 *         字段序对齐点序即帧源）。全量覆盖 → 不拷底版；1 次
 *         memcpy + 2 次填充成帧。ts/quality 单值填充整片。
 * @retval SDBUS_OK       替换写入 staging
 * @retval SDBUS_E_INVAL  bytes 不符 / 参数非法（零副作用）
 * @note   同拍可用 @ref sdbus_write_frame 对个别点覆盖
 *         quality/ts（叠加，不触发底版还原）。
 */
sdbus_status_t sdbus_replace_packed(sdbus_t* bus, sdbus_domain_t dom,
                                    const void* vals, size_t bytes,
                                    uint32_t ts, uint8_t quality);

/**
 * @brief  提交：staging → 原子发布完整快照（seq 递增，读者可见边界）。
 * @retval SDBUS_OK       发布成功
 * @retval SDBUS_E_BUSY   池尽，未配置处理器或处理器返回 STOP
 * @retval SDBUS_E_NOTRUN 非 RUN 态
 * @retval SDBUS_E_INVAL  bus 无效或回调返回非法动作
 * @note   仅宿主线程。未配置处理器时只扫描一次；配置后本次调用
 *         可同步等待并重试，成功才发布。E_BUSY 时 staging 原样保留。
 *         按 sdbus_config_t.pool_n 规则配池可从结构上排除 E_BUSY。
 */
sdbus_status_t sdbus_commit(sdbus_t* bus);

/**
 * @brief  与 commit_ts/last_update_ts 同源同粒度的当前时间
 *         （ts_unit），供消费者计算快照/域年龄。任意线程可调用。
 */
uint64_t       sdbus_now(const sdbus_t* bus);

/* ---- 读路径 ---- */

/** 读请求：调用方提供出参缓冲及容量；非 NULL 旁挂缓冲也会验证容量。 */
typedef struct {
    void*    value_buf;   /**< 出：稠密值区整段 */
    size_t   value_cap;   /**< value_buf 容量（字节），
                              必须 ≥ sdbus_domain_value_size() */
    uint32_t* ts_buf;     /**< 出：旁挂 ts[]（域点数个），可 NULL */
    size_t   ts_cap;      /**< ts_buf 容量（元素数）；非 NULL 时必须 ≥ 域点数 */
    uint8_t*  quality_buf;/**< 出：旁挂 quality[]（域点数个），可 NULL */
    size_t   quality_cap; /**< quality_buf 容量（元素数）；非 NULL 时必须 ≥ 域点数 */
} sdbus_read_req_t;

/** 快照版本身份：序号与发布时间始终成对。 */
typedef struct {
    uint64_t seq;             /**< 提交序号 */
    uint64_t commit_ts;       /**< 该版本发布时刻（ts_unit） */
} sdbus_version_t;

/** 读出元数据（活值读与快照读共用）。 */
typedef struct {
    sdbus_version_t version;  /**< 读到的版本身份 */
    uint64_t last_dirty;      /**< 本域最近更新版本号 */
    int      was_retried;     /**< pin 双校验重试发生过（诊断用） */
    uint64_t last_update_ts;  /**< 本域最后一次随 commit 发布的 commit_ts
                                 （ts_unit 粒度；从未更新为 0） */
    uint8_t  updated_this_seq;/**< 1 = 本域在该版本更新；seq=0 时为 0。
                                 是否过期须结合 last_update_ts 与当前时间判断。 */
} sdbus_read_meta_t;

/** 批量快照的一项；meta 可为 NULL。 */
typedef struct {
    sdbus_domain_t dom;
    sdbus_read_req_t req;
    sdbus_read_meta_t* meta;
} sdbus_read_batch_ent_t;

/**
 * @brief  活值读：pin 当前发布版本读出指定域（值/ts/quality）。
 * @param  dom  目标域句柄。
 * @param  req  请求/出参缓冲，value_buf 非 NULL。
 * @param  meta 可 NULL（不要元数据时）。
 * @retval SDBUS_OK       成功（meta 已填充）
 * @retval SDBUS_E_INVAL  缓冲不足/参数非法
 * @retval SDBUS_E_NOTRUN 构建态
 * @note   任意线程；返回即完成拷出，不持有池引用。
 */
sdbus_status_t    sdbus_read(sdbus_t* bus, sdbus_domain_t dom,
                             sdbus_read_req_t* req, sdbus_read_meta_t* meta);

/**
 * @brief  无分配批量复制多个域的同一发布版本。
 * @param  ents 请求数组；n=0 时可为 NULL，仅返回版本。
 * @param  version 可为 NULL；非 NULL 时返回共同版本身份。
 * @retval SDBUS_E_INVAL 参数非法或任一输出缓冲不足，所有输出不变。
 * @retval SDBUS_E_NOTRUN 实例非 RUN，所有输出不变。
 * @note   每项非 NULL 的 ts_buf/quality_buf 须分别提供足够的元素容量；
 *         输出缓冲、元数据、version 和请求数组不得相互重叠。
 *         先校验全部请求，一次 pin/copy/unpin；返回后不持有历史版本。
 *         任意线程调用，destroy 前必须停止所有 API 调用。
 */
sdbus_status_t    sdbus_read_batch(sdbus_t* bus, sdbus_read_batch_ent_t* ents,
                                   size_t n, sdbus_version_t* version);

#ifdef __cplusplus
} /* extern "C" */
#endif
#endif /* SDBUS_H */
