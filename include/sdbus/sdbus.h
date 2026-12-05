/* SPDX-License-Identifier: Apache-2.0 */
/* SDBus — SnapshotDomainBus Core 公开 API（唯一安装头，spec 01/02）
 *
 * 进程内被动原语库：无线程、无节奏、无 IPC。
 * 并发契约（spec 02 §4）：
 *   - create/register/freeze/deactivate/destroy : 构建线程（外部串行）
 *   - write_frame/replace_domain/commit         : 宿主线程（外部串行）
 *   - read/snapshot/lookup/observe              : 任意线程（freeze 后）
 * P0 范围：生命周期 + 注册 + freeze + 名字表（datalink/reader 为占位）。
 */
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

typedef struct sdbus_s sdbus_t;                 /* 不完全类型，opaque */
typedef struct sdbus_domain_s* sdbus_domain_t;  /* freeze 期产出 handle */
typedef int sdbus_status_t;                     /* 见 §7 错误模型 */

enum {
    SDBUS_OK = 0,
    SDBUS_E_INVAL,        /* 参数/契约违反 */
    SDBUS_E_BUSY,         /* 池尽（fail-fast） */
    SDBUS_E_NOTRUN,       /* BUILD 态调用运行期 API（§7a） */
    SDBUS_E_NOTBUILD,     /* RUN 态调用构建期 API */
    SDBUS_E_NOENT,        /* lookup 未命中 */
    SDBUS_E_NAMETOOLONG,  /* 名字超 SDBUS_NAME_MAX */
    SDBUS_E_FULL,         /* 构建期配额满 */
    SDBUS_E_RANGE,        /* 越界 */
    SDBUS_E_NOTSUP,       /* 静态 schema 模式下动态注册不可用 */
};

typedef enum {
    SDBUS_T_BOOL = 0, SDBUS_T_U16, SDBUS_T_I16, SDBUS_T_U32,
    SDBUS_T_I32, SDBUS_T_F32, SDBUS_T_F64, SDBUS_T_BLOB8,
    SDBUS_T_COUNT
} sdbus_type_t;

typedef enum { SDBUS_TS_US = 0, SDBUS_TS_MS } sdbus_ts_unit_t;

/* ---- 配置（create 传入，freeze 后不可变） ---- */
typedef struct {
    uint32_t       pool_n;    /* 建议 3+H，默认 0 → SDBUS_POOL_N */
    sdbus_ts_unit_t ts_unit;  /* ts 旁挂粒度，默认 SDBUS_TS_US */
} sdbus_config_t;

/* ---- 构建期描述子 ---- */
typedef struct {
    const char*    name;                    /* 域名，唯一定位键 */
} sdbus_domain_desc_t;

typedef struct {
    const char*    name;      /* 点名（域内唯一；信息性，不参与寻址） */
    sdbus_type_t   type;
} sdbus_point_desc_t;

/* ---- 生命周期与状态机 ---- */
sdbus_t*       sdbus_create(const sdbus_config_t* cfg); /* NULL=EINVAL */
void           sdbus_destroy(sdbus_t* bus);
sdbus_status_t sdbus_freeze(sdbus_t* bus);              /* BUILD→RUN */
sdbus_status_t sdbus_deactivate(sdbus_t* bus);          /* RUN→BUILD，§7a */

/* ---- BUILD 期注册（动态模式；SDBUS_CFG_STATIC_SCHEMA=1 时 ENOTSUP） ---- */
sdbus_domain_t sdbus_register_domain(sdbus_t* bus,
                                     const sdbus_domain_desc_t* desc);
sdbus_status_t sdbus_register_points(sdbus_t* bus, sdbus_domain_t dom,
                                     const sdbus_point_desc_t* pts,
                                     size_t n);

/* ---- 静态 schema（spec 02 §13-3 / spec 04 §6a）----
 * gen_binding 预计算布局表（点表单一事实源 → 生成器 → const 表），
 * freeze 退化为校验+装配+发布：无布局计算、无点名打包、无构建期分配。
 * 与动态 freeze 的逐字段等价由 T19 golden 保证（生成器 bug 无处藏）。 */
typedef struct {
    const char*          name;         /* 域名（拷入域对象） */
    uint32_t             n_points;
    const sdbus_type_t*  types;        /* [n_points]，外部 const，所有权不转移 */
    const char* const*   pnames;       /* [n_points] 点名，可 NULL */
    /* 布局三段（与动态 compute_layout 同规则生成；运行期只校验不重叠不
     * 越界做安全底线，对齐等价性交给 T19 而非运行期） */
    size_t               value_off, value_size;
    size_t               ts_off, quality_off;
} sdbus_layout_dom_t;

typedef struct {
    uint32_t                  n_domains;
    size_t                    data_size;  /* 全域拼接总大小 */
    const sdbus_layout_dom_t* doms;       /* [n_domains]，域序即 id，区间按序 */
} sdbus_layout_t;

sdbus_status_t sdbus_freeze_static(sdbus_t* bus, const sdbus_layout_t* lay);

/* ---- 只读查询（freeze 后任意线程） ---- */
sdbus_domain_t sdbus_lookup_domain(sdbus_t* bus, const char* name);
const char*    sdbus_domain_name(sdbus_t* bus, sdbus_domain_t dom);
uint32_t       sdbus_domain_points(sdbus_t* bus, sdbus_domain_t dom);
uint32_t       sdbus_domain_count(sdbus_t* bus);
sdbus_domain_t sdbus_domain_at(sdbus_t* bus, uint32_t i);

/* 内省（F5，gen_binding 生成依据） */
typedef struct {
    const char*  name;
    sdbus_type_t type;
    size_t       value_off;   /* 域值区内偏移 */
} sdbus_point_info_t;
sdbus_status_t sdbus_point_info(sdbus_t* bus, sdbus_domain_t dom,
                                uint32_t index, sdbus_point_info_t* out);
size_t         sdbus_domain_value_size(sdbus_t* bus, sdbus_domain_t dom);
size_t         sdbus_domain_meta_size(sdbus_t* bus, sdbus_domain_t dom);

/* ---- 写路径（P1 实现；P0 占位） ---- */
typedef union {
    uint8_t  b; uint16_t u16; int16_t i16; uint32_t u32;
    int32_t  i32; float f32; double f64; uint8_t blob8[8];
} sdbus_value_u;

typedef struct {
    uint32_t      index;
    sdbus_type_t  type;       /* 运行期校验 == 声明类型（T15）；
                                 编译期检查由 gen_binding 特化访问器提供 */
    sdbus_value_u val;
    uint32_t      ts;         /* ts_unit 粒度，域级语义由调用方定 */
    uint8_t       quality;
} sdbus_wr_ent_t;

/* 局部修改：整批校验后写入；非 NULL 的空批次为 no-op。 */
sdbus_status_t sdbus_write_frame(sdbus_t* bus, sdbus_domain_t dom,
                                 const sdbus_wr_ent_t* ents, size_t n);
/* 整域替换：按 index 从 0 起顺序提供域的所有测点，不拷旧底版。 */
sdbus_status_t sdbus_replace_domain(sdbus_t* bus, sdbus_domain_t dom,
                                    const sdbus_wr_ent_t* ents, size_t n);
sdbus_status_t sdbus_commit(sdbus_t* bus);

/* 与 commit_ts / last_update_ts 同源同粒度的当前时间（ts_unit），
 * 供消费者计算快照/域年龄；任意线程可调用 */
uint64_t       sdbus_now(const sdbus_t* bus);

/* ---- 读路径（P1/P2 实现；P0 占位） ---- */
typedef struct {
    void*    value_buf;  size_t value_cap;  /* 出：稠密值区整段 */
    uint32_t* ts_buf;                      /* 出：旁挂 ts[]，可 NULL */
    uint8_t*  quality_buf;                 /* 出：旁挂 quality[]，可 NULL */
} sdbus_read_req_t;

typedef struct {
    uint64_t seq, commit_ts;
    uint32_t last_dirty;
    int      was_retried;
    /* 旧切片标记（沿用上一次更新的值时置位）：
     *   stale=1 ⇔ 本版本未更新该域（last_dirty != seq），或 seq==0；
     *   last_update_ts = 该域最后一次随 commit 发布时的 commit_ts
     *   （ts_unit 粒度；从未更新为 0）。
     * 总线停更（commit 连续失败/宿主卡住）时 stale 不会变化，
     * 须用 sdbus_now(bus) - commit_ts 判断快照年龄。 */
    uint64_t last_update_ts;
    uint8_t  stale;
} sdbus_read_meta_t;

typedef struct sdbus_snapshot_s sdbus_snapshot_t;

sdbus_status_t    sdbus_read(sdbus_t* bus, sdbus_domain_t dom,
                             sdbus_read_req_t* req, sdbus_read_meta_t* meta);
sdbus_snapshot_t* sdbus_snapshot_ref(sdbus_t* bus);
sdbus_status_t    sdbus_snapshot_read(const sdbus_snapshot_t* snap,
                                      sdbus_domain_t dom,
                                      sdbus_read_req_t* req,
                                      sdbus_read_meta_t* meta);
void              sdbus_snapshot_unref(sdbus_snapshot_t* snap);

/* ---- 观测（P3） ---- */
typedef struct {
    uint32_t pinned;      /* 当前被 pin 的 buffer 数 */
    uint32_t free;        /* 空闲候选数（refcnt==0 且非 front/back） */
    uint64_t front_seq;   /* 当前发布版本 seq */
    uint64_t commits;     /* 成功 commit 累计 */
    uint32_t busy;        /* commit E_BUSY 累计 */
    uint32_t retries;     /* pin 双校验重试累计 */
    uint64_t pinned_gap;  /* front_seq −最老被pin版本 seq；单调增长 ⇒
                              疑似忘 unref（RocksDB 快照年龄监控同构） */
} sdbus_stats_t;
void           sdbus_get_stats(sdbus_t* bus, sdbus_stats_t* out);
void           sdbus_dump(sdbus_t* bus, FILE* fp);
sdbus_status_t sdbus_validate(sdbus_t* bus);   /* 分层自校验（域/布局/名字表/池） */

#ifdef __cplusplus
} /* extern "C" */
#endif
#endif /* SDBUS_H */
