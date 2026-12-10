/**
 * @file    sdbus_ext.h
 * @brief   SDBus 扩展 API：订阅交付与运行诊断。
 *
 * 复用 sdbus.h 的总线、域和版本类型，链接同一个 SDBus 库。
 */
/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SDBUS_EXT_H
#define SDBUS_EXT_H

#include <stdio.h>
#include <sdbus/sdbus.h>

#ifdef __cplusplus
extern "C" {
#endif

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
 * 除 magic/owner_bus/owner_gen 外的字段 Core 可改写，调用方不要直接读写。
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
    void*     owner_bus;    /**< 绑定的 bus（实例生命周期内有效） */
    uint32_t  owner_gen;    /**< 保留字段；当前实例只有一个 RUN 生命周期 */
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
 * @note   **不隐式交付当前版本** —— 需要初始全量时可先建订阅再复制当前版本；
 *         复制和建订阅不是原子操作，调用方需按版本去重或协调写者。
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
 *         n>0 时 ents 必须恰好覆盖每个关注域一次，防止漏交付的域更新被
 *         全局游标消费；仅 PERIODIC 模式允许 n=0 作只判到期/推进游标用。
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
                              增长 ⇒ 可能存在慢的在飞读取或回调 */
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
#endif /* SDBUS_EXT_H */
