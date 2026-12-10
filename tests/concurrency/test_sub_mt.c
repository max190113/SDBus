/* SDBus 多订阅者并发测试 — spec 05 §3（订阅侧读者路径压测）
 *
 * 背景：p2/TSan 覆盖的是"单写者 + snapshot 读者"协议；订阅是另一条
 * 读者路径（pin → 判定/掩码 → 交付 → unpin，游标在调用方存储），
 * 此前零并发压测。本用例补齐：
 *   T-sub1 并发 poll_view × 并发 poll_copy × 写者 commit（TSan 主战场）
 *   T-sub2 帧内金丝雀一致（4 点同值，借用/复制两条路径都验）
 *   T-sub3 交付值与 seq 严格对应（value == BASE + seq：交付的确实是
 *          该 seq 的完整版本，无撕裂、无跨版本混合）
 *   T-sub4 每个游标交付 seq 严格递增（游标推进不回退）
 *   T-sub5 末态精确追平：写者停后在读者线程内排空订阅，join 后
 *          断言 last_seq == 终版 seq（确定性，不依赖调度时序）
 *
 * 组织与 test_p2 相同：一份源码两 target —— TSan（并发序）+
 * ASan+UBSan（内存/骨架）。无 sleep。进行时正确性（撕裂/回退）为零
 * 容忍硬失败；“读者中间进度”这类调度相关量不作断言，只作观测。 */
#include <sdbus/sdbus_ext.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <sched.h>
#include <string.h>

static _Atomic int g_fail = 0;
static _Atomic int g_done = 0;
static _Atomic int g_ready = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); \
                   atomic_fetch_add(&g_fail, 1); } } while (0)

#define NREAD 6
#define NVIEW 4
#define NCOPY 2
#define NTICK 1024
#define NBASE ((uint16_t)1000)
#define NCAN  4

/* ---- canary 域：4×U16 一帧同值 ---- */
static const sdbus_point_desc_t k_can[NCAN] = {
    { "c0", SDBUS_T_U16 }, { "c1", SDBUS_T_U16 },
    { "c2", SDBUS_T_U16 }, { "c3", SDBUS_T_U16 },
};

static sdbus_t* build_bus(void)
{
    sdbus_t* b = sdbus_create(&(sdbus_config_t){ .pool_n = 4 });
    if (!b) return NULL;
    sdbus_domain_t d = sdbus_register_domain(b,
        &(sdbus_domain_desc_t){ .name = "canary" });
    if (!d) return NULL;
    if (sdbus_register_points(b, d, k_can, NCAN)) return NULL;
    if (sdbus_freeze(b) != SDBUS_OK) return NULL;
    return b;
}

/* ---- 读者线程上下文（每线程私有；last_seq 无竞争） ---- */
typedef struct {
    int            idx;      /* 路径内编号（打印用） */
    sdbus_t*       bus;
    sdbus_domain_t dom;      /* copy 路径按域取；view 路径 interest=NULL */
    uint64_t       last_seq; /* 游标单调检查 */
} rd_t;

/* 校验：值-版本对应 + 帧内一致。seq==0 为 freeze 初始版，跳过。 */
static void verify(uint64_t seq, const uint16_t* v, const char* path, int who,
                   int line)
{
    if (seq == 0) return;
    if (v[0] != (uint16_t)(NBASE + seq) || v[0] != v[1] ||
        v[0] != v[2] || v[0] != v[3]) {
        printf("FAIL: %s[%d] torn/mismatch seq=%llu v=%u,%u,%u,%u (l%d)\n",
               path, who, (unsigned long long)seq,
               v[0], v[1], v[2], v[3], line);
        atomic_fetch_add(&g_fail, 1);
    }
}

/* 帧内一致（借用期校验，纯内存读；n_points 以域实际点数界走） */
static inline int coherent(const uint16_t* v, uint32_t n)
{
    return n >= NCAN && v[1] == v[0] && v[2] == v[0] && v[3] == v[0];
}

/* view 回调：借用只在回调期内有效 —— 只做纯内存读取。
 * 方案 B 后 seq 随视图入参：值-版本对应可在回调内当场校验。 */
static void view_cb(const sdbus_view_t* vw, void* udata)
{
    rd_t* rd = udata;
    if (!coherent((const uint16_t*)vw->value_buf, vw->n_points)) {
        printf("FAIL: view torn (coherence, l%d)\n", __LINE__);
        atomic_fetch_add(&g_fail, 1);
    }
    /* 版本身份经视图直读：seq 对应的值可当场校验（方案 B 的收益） */
    verify(vw->version.seq, (const uint16_t*)vw->value_buf, "view", rd->idx,
           __LINE__);
}

static void* view_thr(void* p)
{
    rd_t* rd = p;
    sdbus_sub_t sub;
    if (sdbus_sub_init(rd->bus, &sub, NULL, SDBUS_SUB_UPDATES, 0)
        != SDBUS_OK) {
        atomic_fetch_add(&g_fail, 1);
        return NULL;
    }
    atomic_fetch_add(&g_ready, 1);
    while (!atomic_load(&g_done) && atomic_load(&g_fail) == 0) {
        sdbus_poll_meta_t pm;
        if (sdbus_poll_view(rd->bus, &sub, view_cb, rd, &pm) != SDBUS_OK) {
            atomic_fetch_add(&g_fail, 1);
            return NULL;
        }
        if (pm.delivered) {
            /* 帧一致 + 值-版本对应已在 cb 内验证；这里只查游标单调 */
            if (pm.version.seq <= rd->last_seq) {
                printf("FAIL: view[%d] seq regress %llu -> %llu\n",
                       rd->idx, (unsigned long long)rd->last_seq,
                       (unsigned long long)pm.version.seq);
                atomic_fetch_add(&g_fail, 1);
                return NULL;
            }
            rd->last_seq = pm.version.seq;
        }
        sched_yield();
    }
    /* T-sub5 末态排空：退出主循环仅因 g_done（写者已停、无新版本），
     * poll 至 !delivered 即追平；订阅一次 poll 跳最新版，通常一两轮
     * 即收敛，64 为防御上限（真未追平由终局精确断言兜底）。 */
    for (int guard = 0; guard < 64 && atomic_load(&g_fail) == 0; guard++) {
        sdbus_poll_meta_t pm;
        if (sdbus_poll_view(rd->bus, &sub, view_cb, rd, &pm) != SDBUS_OK
            || (pm.delivered && pm.version.seq <= rd->last_seq)) {
            atomic_fetch_add(&g_fail, 1);
            return NULL;
        }
        if (!pm.delivered) break;
        rd->last_seq = pm.version.seq;
    }
    return NULL;
}

static void* copy_thr(void* p)
{
    rd_t* rd = p;
    sdbus_sub_t sub;
    if (sdbus_sub_init(rd->bus, &sub, NULL, SDBUS_SUB_UPDATES, 0)
        != SDBUS_OK) {
        atomic_fetch_add(&g_fail, 1);
        return NULL;
    }
    atomic_fetch_add(&g_ready, 1);
    while (!atomic_load(&g_done) && atomic_load(&g_fail) == 0) {
        uint16_t v[NCAN]; uint32_t ts[NCAN]; uint8_t q[NCAN];
        sdbus_poll_ent_t ent = {
            .dom = rd->dom,
            .req = { .value_buf = v, .value_cap = sizeof v,
                     .ts_buf = ts, .ts_cap = NCAN,
                     .quality_buf = q, .quality_cap = NCAN },
        };
        sdbus_poll_meta_t pm;
        if (sdbus_poll_copy(rd->bus, &sub, &ent, 1, &pm) != SDBUS_OK) {
            atomic_fetch_add(&g_fail, 1);
            return NULL;
        }
        if (pm.delivered) {
            verify(pm.version.seq, v, "copy", rd->idx, __LINE__);
            if (pm.version.seq <= rd->last_seq) {
                printf("FAIL: copy[%d] seq regress %llu -> %llu\n",
                       rd->idx, (unsigned long long)rd->last_seq,
                       (unsigned long long)pm.version.seq);
                atomic_fetch_add(&g_fail, 1);
                return NULL;
            }
            rd->last_seq = pm.version.seq;
        }
        sched_yield();
    }
    /* T-sub5 末态排空：同 view_thr，poll 至 !delivered 即追平 */
    for (int guard = 0; guard < 64 && atomic_load(&g_fail) == 0; guard++) {
        uint16_t v[NCAN]; uint32_t ts[NCAN]; uint8_t q[NCAN];
        sdbus_poll_ent_t ent = {
            .dom = rd->dom,
            .req = { .value_buf = v, .value_cap = sizeof v,
                     .ts_buf = ts, .ts_cap = NCAN,
                     .quality_buf = q, .quality_cap = NCAN },
        };
        sdbus_poll_meta_t pm;
        if (sdbus_poll_copy(rd->bus, &sub, &ent, 1, &pm) != SDBUS_OK
            || (pm.delivered && pm.version.seq <= rd->last_seq)) {
            atomic_fetch_add(&g_fail, 1);
            return NULL;
        }
        if (!pm.delivered) break;
        verify(pm.version.seq, v, "copy-drain", rd->idx, __LINE__);
        rd->last_seq = pm.version.seq;
    }
    return NULL;
}

int main(void)
{
    sdbus_t* b = build_bus();
    CHECK(b != NULL, "build_bus");
    sdbus_domain_t can = sdbus_domain_at(b, 0);   /* 首个注册域 */
    CHECK(can != 0, "canary domain");

    pthread_t th[NREAD];
    rd_t rd[NREAD];
    int spawned = 0;
    for (int i = 0; i < NREAD; i++) {
        rd[i] = (rd_t){ .idx = i < NVIEW ? i : i - NVIEW,
                        .bus = b, .dom = can, .last_seq = 0 };
        if (pthread_create(&th[i], NULL, i < NVIEW ? view_thr : copy_thr,
                           &rd[i]) != 0) {
            CHECK(0, "spawn reader");
            break;
        }
        spawned++;
    }
    while (atomic_load(&g_ready) != NREAD && !atomic_load(&g_fail))
        sched_yield();
    if (atomic_load(&g_fail)) {
        atomic_store(&g_done, 1);
        for (int i = 0; i < spawned; i++) pthread_join(th[i], NULL);
        sdbus_destroy(b);
        return 1;
    }

    /* 写者：主线程串行推进（与产品形态一致）。seq 规则：freeze 后
     * seq=0，第 n 次成功 commit → seq=n；E_BUSY（池尽）重试不推进，
     * 故可先按"本次成功后 seq"填帧。 */
    uint64_t ok = 0, busy = 0;
    for (int tick = 1; tick <= NTICK; tick++) {
        for (;;) {
            uint16_t val = (uint16_t)(NBASE + ok + 1);
            sdbus_wr_ent_t e[NCAN];
            for (int i = 0; i < NCAN; i++)
                e[i] = (sdbus_wr_ent_t){ .index = (uint32_t)i,
                                         .type = SDBUS_T_U16,
                                         .val.u16 = val,
                                         .ts = (uint32_t)tick,
                                         .quality = 3 };
            if (sdbus_write_frame(b, can, e, NCAN) != SDBUS_OK) {
                printf("FAIL: write_frame\n");
                return 1;
            }
            sdbus_status_t st = sdbus_commit(b);
            if (st == SDBUS_OK) { ok++; break; }
            if (st != SDBUS_E_BUSY) {
                printf("FAIL: commit st=%d\n", st);
                return 1;
            }
            busy++;
            sched_yield();
        }
    }
    atomic_store(&g_done, 1);
    for (int i = 0; i < NREAD; i++) pthread_join(th[i], NULL);

    /* 终局（T-sub5）：join 后无任何并发，游标必须精确追平终版 seq ——
     * 替代旧“≥1/2 水位”水位断言（该断言与调度相关，慢机/CI 争抢下
     * 读者可能一拍未中即被饿死，属伪失败）。 */
    for (int i = 0; i < NREAD; i++)
        CHECK(rd[i].last_seq == ok, "cursor caught up to final seq");
    /* busy 是调度相关观测：只打印样本，不作断言 */

    sdbus_destroy(b);
    if (atomic_load(&g_fail) == 0)
        printf("test_sub_mt: OK (%llu commits, %llu busy, %d readers)\n",
               (unsigned long long)ok, (unsigned long long)busy, NREAD);
    return atomic_load(&g_fail) ? 1 : 0;
}
