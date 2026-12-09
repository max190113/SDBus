/* SDBus Core 内部头 — 不安装，不外泄（spec 02 §2 分仓原则） */
#ifndef SDBUS_INTERNAL_H
#define SDBUS_INTERNAL_H

#include <sdbus/sdbus.h>
#include "sdbus_plat.h"
#include <string.h>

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
    uint32_t              id;        /* freeze 期分配 */
    uint32_t              n_points;
    char                  name[SDBUS_NAME_MAX];
    const sdbus_type_t*   types;     /* 每点类型（freeze 期定稿只读表） */
    char*                 names_blob;/* 点名打包 blob（register 期拷贝定稿，
                                        一整块连续，每点只花 strlen+1 字节） */
    const char* const*    pnames;    /* [n_points] 指向 blob 内各名；
                                        静态 schema 模式可为 NULL */
    sdbus_region_t        region;    /* 域内布局已含绝对偏移 */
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
    uint8_t      data[];      /* 全域区段连续（布局见 sdbus_region_t）
                                 尾部附加 uint64_t dseq[] 与 last_update_ts[]
                                 （按域版本化新鲜度） */
} sdbuf_t;

/* GNU99-compatible check: data and its trailing uint64_t arrays share 8-byte alignment. */
typedef char sdbuf_data_alignment_check[offsetof(sdbuf_t, data) % 8u == 0 ? 1 : -1];

/* 分配对齐契约（api-review P1-2）：sdbuf_t 头内含 64 位共享原子
 * （seq），尾部元数据也是 uint64_t 数组；上断言只锁"相对偏移"，基址
 * 对齐必须由分配方按此值显式请求。ARMv7 上 gcc 把 64 位原子编成
 * ldrexd/strexd（要求 8 字节对齐，非对齐 = UNDEFINED/alignment fault，
 * 表现为 SIGBUS 而非变慢）；glibc malloc 在 32 位恰给 8 只是巧合，
 * 换 newlib/自研池（最小对齐 4）即翻车 —— 这正是 spec 03 MCU 目标场。 */
#define SDBUS_ALIGN_U64 8u

/* 读与订阅共用的 pin/copy 路径。 */
sdbuf_t* sdbus_core_pin(sdbus_t* bus, uint32_t* retries);
void sdbus_core_unpin(sdbuf_t* b);
sdbus_status_t sdbus_core_copy_out(const sdbus_t* bus,
                                   const sdbus_domain_t dom,
                                   const sdbuf_t* b,
                                   sdbus_read_req_t* req,
                                   sdbus_read_meta_t* meta);

/* data 尾部的 per-domain 完整序号与最后更新时间，元数据起点 8 字节对齐。
 *
 * 严格别名（api-review P2）：data 是 uint8_t 对象，直接以 uint64_t*
 * 解引用违反 C11 别名规则（编译器有权将 data 区字节写与这里的 64 位
 * 写重排）；统一改 memcpy 读写，-O2 下折叠为单条 64 位访存，零运行时
 * 代价。禁止再引入 uint64_t* 直指 data 区的写法。 */
#define SDBUF_META_OFF(data_size) \
    (((data_size) + 7u) & ~(size_t)7u)
#define SDBUF_TOTAL(bus) \
    (sizeof(sdbuf_t) + SDBUF_META_OFF((bus)->data_size) + \
     2u * sizeof(uint64_t) * (bus)->n_domains)

static inline uint64_t sdbuf_dseq_get(const sdbuf_t* b, size_t data_size,
                                      size_t dom_id)
{
    uint64_t v;
    memcpy(&v, b->data + SDBUF_META_OFF(data_size)
                   + sizeof v * dom_id, sizeof v);
    return v;
}

static inline void sdbuf_dseq_set(sdbuf_t* b, size_t data_size,
                                  size_t dom_id, uint64_t v)
{
    memcpy(b->data + SDBUF_META_OFF(data_size) + sizeof v * dom_id,
           &v, sizeof v);
}

/* last_update_ts[]：排在 dseq[] 之后的第二个 uint64_t 数组 */
static inline uint64_t sdbuf_ts_get(const sdbuf_t* b, size_t data_size,
                                    size_t n_domains, size_t dom_id)
{
    uint64_t v;
    memcpy(&v, b->data + SDBUF_META_OFF(data_size)
                   + sizeof v * (n_domains + dom_id), sizeof v);
    return v;
}

static inline void sdbuf_ts_set(sdbuf_t* b, size_t data_size,
                                size_t n_domains, size_t dom_id, uint64_t v)
{
    memcpy(b->data + SDBUF_META_OFF(data_size)
             + sizeof v * (n_domains + dom_id), &v, sizeof v);
}

/* ---- 快照句柄（spec 02 §5.5；跨拍长持有） ---- */
#define SDBUS_SNAP_MAGIC UINT32_C(0x534E4150)  /* 'SNAP' */
struct sdbus_snapshot_s {
    uint32_t magic;
    sdbus_t* bus;
    sdbuf_t* buf;
};

/* ---- 实例（spec 02 §3.4） ---- */
struct sdbus_s {
    uint32_t           magic;
    sdbus_a_u32        state;           /* sdbus_state_t 枚举值，原子：
                                           freeze 末 release 发布（建可见性链：
                                           domains 布局/池/front 先行），
                                           API 入口 acquire 检查（§7a：BUILD
                                           态新读者挡在 pin 之前） */
    uint32_t           pool_n_cfg;      /* create 期定死，跨 re-freeze 不变 */
    sdbus_a_u32        pub_gen;         /* 每次成功 freeze 递增（BUILD 态写），
                                           废弃旧订阅。poll/sub_init 读者在
                                           RUN 态读，但越过入口 state 检查
                                           后可能读到并发 freeze 的自增
                                           （deactivate→freeze 窗口，正式
                                           数据竞争，后果被 pin 内 state
                                           复核兜底）→ 升格共享原子 rlx
                                           （同 seq 的 TOCTOU 先例） */
    sdbus_ts_unit_t    ts_unit;
    uint8_t            static_layout;  /* 静态 schema 的域表不由实例释放 */

    size_t             n_domains;
    sdbus_domain_t     domains;         /* [n_domains] */
    sdbus_nametab_t    names;           /* freeze 构建，只读 */
    size_t             data_size;       /* 全域区段拼接总大小 */
    size_t             pool_total;      /* 建池时单 buffer 总字节数
                                           （reset 判断布局是否变化） */
    size_t             pool_data_size;  /* 当前池匹配的数据区大小（供
                                           BUILD 态跨拍 snapshot_read） */
    size_t             pool_n_domains;  /* 当前池匹配的域数 */

    /* —— 数据面（freeze 建立）—— */
    sdbuf_t**          pool;            /* [pool_n] */
    sdbus_a_ptr        front;           /* 当前已发布版本（原子） */
    sdbus_a_ptr        back;            /* 在写版本（写者串行 rlx，
                                           get_stats 任意线程观测） */
    uint64_t           seq_gen;

    /* —— 观测计数（P3）—— 全 relaxed 原子（get_stats “任意线程”
     *     契约）：n_retries 读者累计、n_commits/n_busy 写者累计 */
    sdbus_a_u64        n_commits;   /* 成功 commit 累计 */
    sdbus_a_u32        n_retries;   /* pin 双校验重试累计 */
    sdbus_a_u32        n_busy;      /* commit E_BUSY 累计 */
    sdbus_a_u32        q_refs;      /* 控制面在飞查询计数（lookup 的
                                       §7a 配对：加 rlx / 减 rel /
                                       freeze 前 acquire drain ——
                                       在飞 lookup 与 nametab 重建
                                       互斥，封 rebuild 窗口 UAF） */

    /* —— 每域提交簿记（与 n_domains 同索引）—— */
    uint64_t           last_dirty[SDBUS_MAX_DOMAINS]; /* 最后写入的提交序号 */
    uint8_t            dirty[SDBUS_MAX_DOMAINS];      /* 本拍已写，一域一字节 */
};
/* 同 sdbuf 检查：实例本体的 64 位原子（n_commits）也要求 8 字节
 * 对齐 —— 分配方按 SDBUS_ALIGN_U64 请求（instance.c）*/
typedef char sdbus_n_commits_align_check[offsetof(struct sdbus_s, n_commits) % 8u == 0 ? 1 : -1];

/* ---- 内部工具 ---- */
uint64_t sdbus_fnv1a64(const char* s, size_t len);
size_t   sdbus_type_size(sdbus_type_t t);
sdbus_status_t sdbus_domain_check(sdbus_t* bus, sdbus_domain_t dom,
                                  uint32_t need_state /* 0=任意 */);
sdbus_status_t sdbus_nametab_build(sdbus_t* bus);
sdbus_status_t sdbus_pool_init(sdbus_t* bus);   /* datalink.c：首次 freeze */
sdbus_status_t sdbus_pool_drain(sdbus_t* bus);  /* freeze 前等全部 pin 归零 */
sdbus_status_t sdbus_pool_reset(sdbus_t* bus);  /* re-freeze 复用池（§7a） */
void           sdbus_pool_fini(sdbus_t* bus);

#endif /* SDBUS_INTERNAL_H */
