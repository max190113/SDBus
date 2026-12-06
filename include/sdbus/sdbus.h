/**
 * @file    sdbus.h
 * @brief   SDBus — SnapshotDomainBus 公开 API（唯一安装头，spec 01/02）
 *
 * 进程内被动原语库：无线程、无节奏、无 IPC。单写者发布版本化快照，
 * 任意多读者按版本一致性读取（spec 02 §4）。
 *
 * @section sec_conc 并发契约（spec 02 §4）
 *  - create/register/freeze/deactivate/destroy : 构建线程（外部串行）
 *  - write_frame/replace_domain/commit         : 宿主线程（外部串行）
 *  - read/snapshot/lookup/observe/poll         : 任意线程（freeze 后）
 *
 * @section sec_err 错误模型（spec 02 §7）
 *  全部 API 返回 sdbus_status_t（构建函数以 NULL 表示失败）；校验类
 * 失败保证零副作用（游标与池背板不动）。
 */
/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SDBUS_H
#define SDBUS_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>     /* 仅 sdbus_dump 需 FILE（观测设施，spec 02 §6） */
#include <sdbus/sdbus_cfg.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 常量与基础类型 ---- */

#define SDBUS_VERSION_MAJOR 0
#define SDBUS_VERSION_MINOR 1

/** 总线实例：不完全类型，句柄 opaque，内部结构对使用者隔离。 */
typedef struct sdbus_s sdbus_t;
/** 域句柄：BUILD 期 sdbus_register_domain() 产出，进程内唯一、
 *  跨 RUN 代不转移（re-freeze 后新代布局需重新注册/校验）。 */
typedef struct sdbus_domain_s* sdbus_domain_t;
/** 状态码，取值见 SDBUS_OK 起的错误枚举。 */
typedef int sdbus_status_t;

/** 错误码（spec 02 §7）。 */
enum {
    SDBUS_OK = 0,           /**< 成功 */
    SDBUS_E_INVAL,          /**< 参数/契约违反 */
    SDBUS_E_BUSY,           /**< 池尽（fail-fast，零副作用） */
    SDBUS_E_NOTRUN,         /**< BUILD 态调用运行期 API */
    SDBUS_E_NOTBUILD,       /**< RUN 态调用构建期 API */
    SDBUS_E_NOENT,          /**< lookup 未命中 */
    SDBUS_E_NAMETOOLONG,    /**< 名字超 SDBUS_NAME_MAX */
    SDBUS_E_FULL,           /**< 构建期配额满 */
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

/* ---- 配置 ---- */

/** 构建配置：sdbus_create() 传入，freeze 后不可变。 */
typedef struct {
    uint32_t        pool_n;   /**< 快照池 buffer 数；建议 3+H（H=长持
                                   快照数），0 → 编译期 SDBUS_POOL_N */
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
 * @param  cfg 配置指针，可 NULL（全默认）；仅创建期读取，不保存。
 * @return 总线句柄；失败返回 NULL（分配失败）。
 * @note   线程契约：构建线程调用（spec 02 §4）。
 */
sdbus_t*       sdbus_create(const sdbus_config_t* cfg);

/**
 * @brief  销毁总线实例。
 * @param  bus 总线句柄，NULL 为合法 no-op。
 * @note   线程契约：构建线程；须先 deactivate（§7a：不允许带 pin
 *         销毁——防御断言在 Core 内）。
 */
void           sdbus_destroy(sdbus_t* bus);

/**
 * @brief  BUILD→RUN：布局冻结、池就绪、发布 seq=0 初始全零版本。
 * @param  bus 总线句柄。
 * @retval SDBUS_OK         进入 RUN 态
 * @retval SDBUS_E_NOTBUILD 已在 RUN 态
 * @retval SDBUS_E_*        布局/配额校验失败，仍处 BUILD
 * @note   动态模式在此步计算布局（值区/ts/quality 三段拼接）。
 */
sdbus_status_t sdbus_freeze(sdbus_t* bus);

/**
 * @brief  RUN→BUILD（§7a）：等待 pin 清零后回 BUILD，池重置、
 *         pub_gen 自增（旧代订阅/快照全部失效）。
 * @param  bus 总线句柄。
 * @retval SDBUS_OK       回到 BUILD 态
 * @retval SDBUS_E_NOTRUN 本就处于 BUILD 态
 * @note   与运行期 API 的关系是控制面 vs 数据面的外部同步边界。
 */
sdbus_status_t sdbus_deactivate(sdbus_t* bus);

/* ---- BUILD 期注册（动态模式；SDBUS_CFG_STATIC_SCHEMA=1 不可用） ---- */

/**
 * @brief  注册一个域（动态模式）。域名进名字表，domain id 按注册序分配。
 * @param  bus  总线句柄（BUILD 态）。
 * @param  desc 域描述；name 拷入域对象，调用方释放后无引用。
 * @return 域句柄；失败返回 NULL（参数非法/配额满/重名/静态构建）。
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
 * @retval SDBUS_E_INVAL 参数非法
 * @retval SDBUS_E_FULL  点数配额满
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
 * @param  lay 布局表；名字拷入，调用返回后调用方可释放。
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

/** 点内省信息（F5；gen_binding 特化访问器的运行期对照物）。 */
typedef struct {
    const char*  name;        /**< 点名（未注册点名时为 NULL） */
    sdbus_type_t type;        /**< 值类型 */
    size_t       value_off;   /**< 域值区内偏移（字节） */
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

/** 单个写条目（sdbus_write_frame/replace_domain 的批次元素）。 */
typedef struct {
    uint32_t      index;    /**< 域内点序号（0 起） */
    sdbus_type_t  type;     /**< 运行期校验 == 声明类型（T15）；
                               编译期检查由 gen_binding 特化访问器提供 */
    sdbus_value_u val;      /**< 新值 */
    uint32_t      ts;       /**< 采集时刻，ts_unit 粒度；语义调用方定 */
    uint8_t       quality;  /**< 逐点质量（0 最差；业务阈值调用方定） */
} sdbus_wr_ent_t;

/**
 * @brief  局部修改：整批校验后写入（未写的点保留底版值）。
 * @param  dom  目标域句柄。
 * @param  ents 待写条目数组；非 NULL 的空批次（n==0）为 no-op。
 * @param  n    批次长度。
 * @retval SDBUS_OK      全批写入 staging
 * @retval SDBUS_E_INVAL 类型不符/越界/参数非法（整批拒绝，零副作用）
 * @note   仅宿主线程；写的是 staging 版本，须 @ref sdbus_commit 后才
 *         对读者可见。
 */
sdbus_status_t sdbus_write_frame(sdbus_t* bus, sdbus_domain_t dom,
                                 const sdbus_wr_ent_t* ents, size_t n);

/**
 * @brief  整域替换：按 index 从 0 起顺序提供域的所有测点，不拷旧底版。
 * @return 语义同 sdbus_write_frame()。
 * @retval SDBUS_E_INVAL 未覆盖全部点或类型不符
 */
sdbus_status_t sdbus_replace_domain(sdbus_t* bus, sdbus_domain_t dom,
                                    const sdbus_wr_ent_t* ents, size_t n);

/**
 * @brief  提交：staging → 原子发布完整快照（seq 递增，读者可见边界）。
 * @retval SDBUS_OK       发布成功
 * @retval SDBUS_E_BUSY   池尽（读者长持挤兑；零副作用，自助重试）
 * @retval SDBUS_E_NOTRUN 构建态（未 freeze）
 * @note   仅宿主线程；E_BUSY 属正常流控，重试不丢数据。
 */
sdbus_status_t sdbus_commit(sdbus_t* bus);

/**
 * @brief  与 commit_ts/last_update_ts 同源同粒度的当前时间
 *         （ts_unit），供消费者计算快照/域年龄。任意线程可调用。
 */
uint64_t       sdbus_now(const sdbus_t* bus);

/* ---- 读路径 ---- */

/** 读请求：调用方提供出参缓冲（容量契约见成员注释）。 */
typedef struct {
    void*    value_buf;   /**< 出：稠密值区整段 */
    size_t   value_cap;   /**< value_buf 容量（字节），
                              必须 ≥ sdbus_domain_value_size() */
    uint32_t* ts_buf;     /**< 出：旁挂 ts[]（域点数个），可 NULL */
    uint8_t*  quality_buf;/**< 出：旁挂 quality[]（域点数个），可 NULL */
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

/**
 * 快照句柄：不完全类型（opaque）。ref/unref 通道由 Core 持有句柄；
 * 借用交付不经句柄——poll_view 作用域回调内完成 pin/读/unpin，
 * 借用的存活期被 API 形状钉死在本次调用内（spec 05 §3），类型不公开。
 */
typedef struct sdbus_snapshot_s sdbus_snapshot_t;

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
 * @brief  取可跨拍持有的只读快照（pin 当前版本，直到 unref）。
 * @return 快照句柄；池尽/E_NOTRUN 返回 NULL。
 * @warning 长持暴露会压缩候选池（commit 端 E_BUSY 提前），用完即还。
 */
sdbus_snapshot_t* sdbus_snapshot_ref(sdbus_t* bus);

/**
 * @brief  从快照读指定域（版本 = ref 时刻冻结的 seq）。
 * @return 语义同 sdbus_read()；快照跨代已失效时返回 E_INVAL。
 * @note   任意线程；同一快照可并发读（只读引用）。
 */
sdbus_status_t    sdbus_snapshot_read(const sdbus_snapshot_t* snap,
                                      sdbus_domain_t dom,
                                      sdbus_read_req_t* req,
                                      sdbus_read_meta_t* meta);

/** @brief 归还快照（与 ref 配对）；NULL 合法 no-op。 */
void              sdbus_snapshot_unref(sdbus_snapshot_t* snap);

/* ---- 订阅与 poll（spec 05 §3；订阅对象在调用方存储，零堆分配）----
 * 数据路径：宿主串行融合写入 → commit 原子发布完整快照 →
 * 订阅者 pin 后按同一版本判定到期与域更新状态并交付。
 * 订阅由调用方持有与串行使用；不同订阅可并行；Core 不建订阅者列表。 */

/** 订阅交付模式。 */
typedef enum {
    SDBUS_SUB_UPDATES = 0,   /**< 任一关注域随成功 commit 更新则交付 */
    SDBUS_SUB_PERIODIC = 1,  /**< 每 N 拍交付一次（关注域未更新也交付） */
} sdbus_sub_mode_t;

/**
 * 订阅游标：调用方存储（固定大小，零堆分配），sdbus_sub_init 之后
 * 除 magic/owner_* 外的字段 Core 可改写，调用方不要直接读写。
 * @warning 禁止 memcpy 复制已 init 的订阅；一个订阅同一时刻只允许
 *          一个线程使用（不同订阅可并行）。
 * @note    interest 按域 ID 索引；每个交付项/视图独立报告 changed，
 *          不受域数或位图宽度限制。
 */
typedef struct {
    uint8_t   interest[SDBUS_MAX_DOMAINS]; /**< 域 id → 1=关注 */
    uint32_t  n_interest;   /**< 关注域计数 */
    uint8_t   mode;         /**< sdbus_sub_mode_t 值 */
    uint32_t  every_n;      /**< PERIODIC 模式的 N >= 1 */
    uint64_t  base_seq;     /**< 建立时版本序号（周期相位原点） */
    uint64_t  last_seq;     /**< 最近成功交付版本；初始 = base_seq */
    void*     owner_bus;    /**< 绑定的 bus（RUN 生命周期内有效） */
    uint32_t  owner_gen;    /**< bus->pub_gen 建立快照，跨代即失效 */
    uint32_t  magic;        /**< 内部契约（勿动） */
} sdbus_sub_t;

/**
 * @brief  建立订阅（游标初始化）。
 * @param  bus      总线句柄（RUN 态）。
 * @param  sub      调用方提供的订阅对象（本调用清零重填）。
 * @param  interest [域数] 的 0/1 数组；NULL = 全关注。
 * @param  mode     交付模式。
 * @param  every_n  PERIODIC 模式周期（≥1；UPDATES 忽略）。
 * @retval SDBUS_OK       建立成功，base/last_seq = 当前发布版本
 * @retval SDBUS_E_INVAL  参数非法
 * @retval SDBUS_E_NOTRUN 构建态
 * @note   **不隐式交付当前版本** —— 需要初始全量的调用方在建游标时
 *         用 sdbus_read/snapshot 读取同一基准，避免"先读后另取基准"
 *         留出空档（spec 05 §3）。
 */
sdbus_status_t sdbus_sub_init(sdbus_t* bus, sdbus_sub_t* sub,
                              const uint8_t* interest,
                              sdbus_sub_mode_t mode, uint32_t every_n);

/** 单域复制交付项（sdbus_poll_copy 的批次元素）。 */
typedef struct {
    sdbus_domain_t   dom;    /**< 必须在订阅掩码内 */
    sdbus_read_req_t req;    /**< 调用方缓冲，同 sdbus_read 容量契约 */
    uint8_t          changed;/**< 出：相对本次 pin 的版本，该域自上次交付后更新 */
} sdbus_poll_ent_t;

/** poll 元数据（copy/view 共用）。 */
typedef struct {
    sdbus_version_t version; /**< 本次判定版本（delivered=0 亦有值） */
    uint32_t delivered;      /**< 0 = 未到期或校验失败，游标未推进 */
    uint64_t skipped;        /**< 本次交付跳过的版本数（UPDATES：
                                 seq−last_seq−1；PERIODIC：跳过的周期数） */
} sdbus_poll_meta_t;

/**
 * @brief  复制式交付：把关注域的值/ts/quality 从同一次 pin 的版本
 *         拷入各 req 缓冲（版本一致；不补发中间版本）。
 * @param  ents 交付项数组，n>0 时非 NULL。
 * @param  n    交付项数。
 * @param  meta 可 NULL。
 * @retval SDBUS_OK  delivered=1 成功交付（游标推进）或
 *                   delivered=0 未到期（游标不动）
 * @retval SDBUS_E_INVAL/E_RANGE 校验失败（零副作用）
 * @note   校验全部先于 pin（同 commit 的 E_BUSY 纪律：游标与背板
 *         不动）；changed 对每个 ents 项报告 pin 版本相对 last_seq 的
 *         更新状态，即使 delivered=0 也有效；成功交付才推进 last_seq。
 */
sdbus_status_t sdbus_poll_copy(sdbus_t* bus, sdbus_sub_t* sub,
                               sdbus_poll_ent_t* ents, size_t n,
                               sdbus_poll_meta_t* meta);

/**
 * 交付视图（poll_view 回调入参）：Core 数据与用户上下文（udata）
 * 分离；Core 拥有、@b 仅回调期内有效。
 */
typedef struct {
    /* 本次交付的版本身份 */
    sdbus_domain_t  dom;         /**< 本切片所属域 */
    sdbus_version_t version;     /**< 交付所用版本身份 */

    /* 本版本内本域的只读切片（布局调用方注册时已知） */
    const void*     value_buf;   /**< 域值区起点 */
    const uint32_t* ts;          /**< 旁挂采集时刻 ts[n_points] */
    const uint8_t*  quality;     /**< 旁挂逐点质量 quality[n_points] */
    uint32_t        n_points;    /**< 本域点数（= sdbus_domain_points） */

    /* 域级辅助判断（免去逐点扫描的常用判定） */
    uint8_t worst_quality;       /**< 本切片最差点质量（逐点 min） */
    uint8_t updated_this_seq;    /**< 1 = 本域在该版本更新；seq=0 时为 0 */
    uint8_t changed;             /**< 1 = 本域自订阅上次成功交付后更新 */
} sdbus_view_t;

/**
 * @brief  作用域借用回调：fn 对每个关注域调用一次，收到该版本的
 *         只读视图 sdbus_view_t。
 * @param  view  只读视图；value/ts/quality 指向版本 buffer，回调返回
 *               即失活——把指针存出回调即违约。
 * @param  udata 调用方上下文（Core 原样透传，与 view 分离）。
 * @note   只应做纯内存操作（现场编码/复制）；阻塞（如发送）发生在
 *         返回后，无长持借用的口子。
 */
typedef void (*sdbus_view_fn)(const sdbus_view_t* view, void* udata);

/**
 * @brief  只读借用交付（作用域回调，spec 05 §3）：pin/逐关注域回调/
 *         unpin 在一次调用内闭环，借用存活期被 API 形状钉死，不
 *         产生句柄、无长持口子。
 * @param  fn    回调，非 NULL。
 * @param  udata 透传上下文。
 * @param  meta  可 NULL。
 * @retval SDBUS_OK       delivered=1 已回调交付（游标推进）/
 *                        delivered=0 未到期
 * @retval SDBUS_E_INVAL  fn 为 NULL 或契约违反（含跨代旧游标）
 * @retval SDBUS_E_NOTRUN pin 期间被 deactivate（§7a）
 * @note   校验先于 pin；未到期不调 fn、游标不动；fn 全部返回后才
 *         推进 last_seq 并解 pin。每个视图分别给出 updated_this_seq
 *         与 changed。
 */
sdbus_status_t sdbus_poll_view(sdbus_t* bus, sdbus_sub_t* sub,
                               sdbus_view_fn fn, void* udata,
                               sdbus_poll_meta_t* meta);

/* ---- 观测（P3） ---- */

/** 运行统计（诊断/健康监控）。 */
typedef struct {
    uint32_t pinned;      /**< 当前被 pin 的 buffer 数 */
    uint32_t free;        /**< 空闲候选数（refcnt==0 且非 front/back） */
    uint64_t front_seq;   /**< 当前发布版本 seq */
    uint64_t commits;     /**< 成功 commit 累计 */
    uint32_t busy;        /**< commit E_BUSY 累计 */
    uint32_t retries;     /**< pin 双校验重试累计 */
    uint64_t pinned_gap;  /**< front_seq − 最老被 pin 版本 seq；单调
                              增长 ⇒ 疑似忘 unref（RocksDB 快照年龄
                              监控同构） */
} sdbus_stats_t;

/** @brief 取运行统计快照（任意线程）。 */
void           sdbus_get_stats(sdbus_t* bus, sdbus_stats_t* out);

/** @brief 文本 dump（内部池/域状态，调试用；输出格式非契约）。 */
void           sdbus_dump(sdbus_t* bus, FILE* fp);

/**
 * @brief  分层自校验（域/布局/名字表/池）。
 * @retval SDBUS_OK    全部通过
 * @retval SDBUS_E_INVAL 发现不一致（细节可通过 sdbus_dump 观测）
 */
sdbus_status_t sdbus_validate(sdbus_t* bus);

#ifdef __cplusplus
} /* extern "C" */
#endif
#endif /* SDBUS_H */
