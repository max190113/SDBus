/* SDBus Core 内部头 — 不安装，不外泄（spec 02 §2 分仓原则） */
#ifndef SDBUS_INTERNAL_H
#define SDBUS_INTERNAL_H

#include <sdbus/sdbus.h>
#include "sdbus_plat.h"

/* ---- magic ---- */
#define SDBUS_BUS_MAGIC    UINT32_C(0x53444255)  /* 'SDBU' */
#define SDBUS_DOMAIN_MAGIC UINT32_C(0x53444F4D)  /* 'SDOM' */

/* ---- 状态机（spec 04 §4.1） ---- */
typedef enum { SDBUS_S_BUILD = 0, SDBUS_S_RUN, SDBUS_S_DEAD } sdbus_state_t;

/* ---- 域内布局（freeze 期产出，spec 02 §3.1；即 gen_binding 的
 *      sdbus_layout_t 元素形状 — §13-3 约定：布局中间结果按此形状组织） */
typedef struct {
    size_t   value_off, value_size;  /* buffer data[] 内的域值区 */
    size_t   ts_off;                 /* 旁挂 ts[]，每点 u32 */
    size_t   quality_off;            /* 旁挂 quality[]，每点 u8 */
} sdbus_region_t;

/* ---- 域对象（opaque handle 本体，spec 02 §3.2；freeze 后全只读） ---- */
struct sdbus_domain_s {
    uint32_t              magic;
    char                  name[SDBUS_NAME_MAX];
    uint32_t              id;        /* freeze 期分配 */
    uint32_t              n_points;
    const sdbus_type_t*   types;     /* 每点类型（freeze 期定稿只读表） */
    char*                 names_blob;/* 点名打包 blob（register 期拷贝定稿，
                                        一整块连续，每点只花 strlen+1 字节） */
    const char* const*    pnames;    /* [n_points] 指向 blob 内各名；
                                        静态 schema 模式可为 NULL */
    sdbus_region_t        region;    /* 全零（域内布局已含绝对偏移） */
};

/* ---- 定长名字表槽（spec 02 §9） ---- */
typedef struct {
    uint32_t dom_id;                 /* UINT32_MAX = 空 */
} sdbus_slot_t;

typedef struct {
    uint32_t      cap;               /* 2×n_domains 上取整 2^n */
    uint32_t      mask;              /* cap-1（开地址，幂次容量） */
    uint32_t      n_used;
    sdbus_slot_t* slots;             /* [cap]，空=dom_id==EMPTY */
} sdbus_nametab_t;

/* ---- 版本缓冲（spec 02 §3.3；整个数据集一个版本） ---- */
#include "../platform/sdbus_atomic.h"

#define SDBUS_BUF_MAGIC UINT32_C(0x53444246)  /* 'SDBF' */
typedef struct {
    uint32_t     magic;
    sdbus_a_u32  refcnt;      /* 读者 pin 计数：加 relaxed / 减 release */
    sdbus_a_u32  epoch;       /* 每次发布 +1，杀 ABA；发布 release */
    sdbus_a_u64  seq;         /* 提交序号，单调。写者 rlx 定稿；get_stats
                                 诊断读非 front 的 pinned buffer —— "读到
                                 refcnt>0 后 pin 可能过期、buffer 被回收
                                 复写" 的 TOCTOU 窗口，故升格共享原子 */
    uint64_t     commit_ts;   /* ts_unit 粒度 */
    uint64_t     valid_thru;  /* 数据截至的提交序号（lazy 簿记，§5.1） */
    /* --- header end；cache line 对齐随 P2/O8 --- */
    uint8_t      data[];      /* 全域区段连续（布局见 sdbus_region_t）
                                 尾部附加 uint64_t dseq[] 与 last_update_ts[]
                                 （按域版本化新鲜度） */
} sdbuf_t;

/* 读与订阅共用的 pin/copy 路径。 */
sdbuf_t* sdbus_core_pin(sdbus_t* bus, uint32_t* retries);
void sdbus_core_unpin(sdbuf_t* b);
sdbus_status_t sdbus_core_copy_out(const sdbus_t* bus,
                                   const sdbus_domain_t dom,
                                   const sdbuf_t* b,
                                   sdbus_read_req_t* req,
                                   sdbus_read_meta_t* meta);

/* data 末尾的 per-domain 完整序号与最后更新时间，元数据起点 8 字节对齐。 */
#define SDBUF_META_OFF(data_size) \
    (((data_size) + 7u) & ~(size_t)7u)
#define SDBUF_DSEQ(b, data_size) \
    ((uint64_t*)((b)->data + SDBUF_META_OFF(data_size)))
#define SDBUF_LAST_UPDATE_TS(b, data_size, n_domains) \
    (SDBUF_DSEQ((b), (data_size)) + (n_domains))
#define SDBUF_TOTAL(bus) \
    (sizeof(sdbuf_t) + SDBUF_META_OFF((bus)->data_size) + \
     2u * sizeof(uint64_t) * (bus)->n_domains)

/* ---- 快照句柄（spec 02 §5.5；跨拍长持有） ---- */
#define SDBUS_SNAP_MAGIC UINT32_C(0x534E4150)  /* 'SNAP' */
typedef struct sdbus_snapshot_s {
    uint32_t magic;
    sdbus_t* bus;
    sdbuf_t* buf;
} sdbus_snapshot_t;

/* ---- 实例（spec 02 §3.4） ---- */
struct sdbus_s {
    uint32_t           magic;
    sdbus_a_u32        state;           /* sdbus_state_t 枚举值，原子：
                                           freeze 末 release 发布（建可见性链：
                                           domains 布局/池/front 先行），
                                           API 入口 acquire 检查（§7a：BUILD
                                           态新读者挡在 pin 之前） */
    sdbus_domain_t     domains;         /* [n_domains] */
    size_t             n_domains;
    sdbus_nametab_t    names;           /* freeze 构建，只读 */
    size_t             data_size;       /* 全域区段拼接总大小 */
    size_t             pool_total;      /* 建池时单 buffer 总字节数
                                           （reset 判断布局是否变化） */
    sdbus_ts_unit_t    ts_unit;
    uint32_t           pool_n_cfg;      /* create 期定死，跨 re-freeze 不变 */
    /* —— 数据面（freeze 建立）—— 跨线程共享仅 front 一个指针字 */
    sdbuf_t**          pool;            /* [pool_n] */
    sdbus_a_ptr        front;           /* 当前已发布版本（原子） */
    sdbus_a_ptr        back;            /* 在写版本（写者串行 rlx，
                                           get_stats 任意线程观测） */
    uint64_t           seq_gen;
    uint32_t           pub_gen;          /* 每次成功 freeze 递增，废弃旧订阅 */
    uint64_t           last_dirty[SDBUS_MAX_DOMAINS]; /* 每域最后写入的提交序号 */
    uint8_t            dirty[SDBUS_MAX_DOMAINS];      /* 本拍已写，一域一字节 */
    /* —— 观测计数（P3）—— 全 relaxed 原子（get_stats “任意线程”
     *     契约）：n_retries 读者累计、n_commits/n_busy 写者累计 */
    sdbus_a_u32        n_retries;   /* pin 双校验重试累计 */
    sdbus_a_u64        n_commits;   /* 成功 commit 累计 */
    sdbus_a_u32        n_busy;      /* commit E_BUSY 累计 */
    /* —— 静态 schema（P4）——域表所有权：
     *     1 = freeze_static 装配，types/pnames 指外部 const 布局表，
     *         destroy 不 free；动态 register 已被前置拒绝 */
    uint8_t            static_layout;
};

/* ---- 内部工具 ---- */
uint64_t sdbus_fnv1a64(const char* s, size_t len);
size_t   sdbus_type_size(sdbus_type_t t);
sdbus_status_t sdbus_domain_check(sdbus_t* bus, sdbus_domain_t dom,
                                  uint32_t need_state /* 0=任意 */);
sdbus_status_t sdbus_domain_check_impl(sdbus_t* bus, sdbus_domain_t dom,
                                       uint32_t need_state); /* builder.c */
sdbus_status_t sdbus_nametab_build(sdbus_t* bus);
sdbus_status_t sdbus_pool_init(sdbus_t* bus);   /* datalink.c：首次 freeze */
sdbus_status_t sdbus_pool_reset(sdbus_t* bus);  /* re-freeze 复用池（§7a） */
void           sdbus_pool_fini(sdbus_t* bus);

#endif /* SDBUS_INTERNAL_H */
