/* SDBus P2 测试 — 并发协议（spec 02 §10 测试矩阵）
 * 单线程语义：T3 pin 跳过 / T4 池轮转 / T5 跨拍一致 / T6 池尽 E_BUSY /
 *             T14 版本化新鲜度 dseq
 * 多线程：T1 无撕裂（4 读者 + 1 提交者，帧内金丝雀）
 *         T10/T17 不相交域并发写 + 串行 commit（TSan 主战场）
 *         T16 单向 deactivate 与活动读者并发
 * 同一份源码编成两个 target：TSan（并发序）与 ASan+UBSan（内存）。 */
#include <sdbus/sdbus.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sched.h>

static _Atomic int g_fail = 0;
static _Atomic uint64_t g_reads = 0;
static _Atomic uint64_t g_torn  = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); \
                   atomic_fetch_add(&g_fail, 1); } } while (0)
#define TCHECK(cond, msg, line) do { \
    if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, line); \
                   atomic_fetch_add(&g_fail, 1); } } while (0)

/* ---- 建库 ---- */
static const sdbus_point_desc_t k_cell[] = {
    { "cell_volt", SDBUS_T_U16 }, { "cell_temp", SDBUS_T_I16 },
    { "soc",       SDBUS_T_U16 },
};
static const sdbus_point_desc_t k_pwr[] = {
    { "pack_p", SDBUS_T_F32 }, { "pack_i", SDBUS_T_F32 },
};

/* 4×U16 金丝雀域：一帧把 4 点写成同一值 → 读者校验帧内一致（无撕裂） */
#define NCANARY 4
static const sdbus_point_desc_t k_4x[NCANARY] = {
    { "c0", SDBUS_T_U16 }, { "c1", SDBUS_T_U16 },
    { "c2", SDBUS_T_U16 }, { "c3", SDBUS_T_U16 },
};

static sdbus_t* build_std(uint32_t pool_n)
{
    sdbus_t* b = sdbus_create(&(sdbus_config_t){ .pool_n = pool_n });
    if (!b) return NULL;
    sdbus_domain_t d0 = sdbus_register_domain(b,
        &(sdbus_domain_desc_t){ .name = "cellpack" });
    sdbus_domain_t d1 = sdbus_register_domain(b,
        &(sdbus_domain_desc_t){ .name = "power" });
    if (!d0 || !d1) return NULL;
    if (sdbus_register_points(b, d0, k_cell, 3)) return NULL;
    if (sdbus_register_points(b, d1, k_pwr, 2)) return NULL;
    if (sdbus_freeze(b) != SDBUS_OK) return NULL;
    return b;
}

static sdbus_t* build_canary(uint32_t pool_n)
{
    sdbus_t* b = sdbus_create(&(sdbus_config_t){ .pool_n = pool_n });
    if (!b) return NULL;
    sdbus_domain_t d = sdbus_register_domain(b,
        &(sdbus_domain_desc_t){ .name = "canary" });
    if (!d) return NULL;
    if (sdbus_register_points(b, d, k_4x, NCANARY)) return NULL;
    if (sdbus_freeze(b) != SDBUS_OK) return NULL;
    return b;
}

/* n 个域，每域 4×U16（T10 不相交域并发写） */
static sdbus_t* build_multi(uint32_t pool_n, uint32_t ndom)
{
    sdbus_t* b = sdbus_create(&(sdbus_config_t){ .pool_n = pool_n });
    if (!b) return NULL;
    static char names[4][8];
    for (uint32_t i = 0; i < ndom; i++) {
        snprintf(names[i], sizeof names[i], "d%u", (unsigned)i);
        sdbus_domain_t d = sdbus_register_domain(b,
            &(sdbus_domain_desc_t){ .name = names[i] });
        if (!d || sdbus_register_points(b, d, k_4x, NCANARY)) return NULL;
    }
    if (sdbus_freeze(b) != SDBUS_OK) return NULL;
    return b;
}

static sdbus_status_t wr_u16(sdbus_t* b, sdbus_domain_t d,
                             uint32_t idx, uint16_t v)
{
    sdbus_wr_ent_t e = { .index = idx, .type = SDBUS_T_U16,
                         .val.u16 = v, .ts = 1, .quality = 3 };
    return sdbus_write_frame(b, d, &e, 1);
}

/* 一帧写满 4 点同一值（帧内一致性的写入侧） */
static sdbus_status_t wr_all4(sdbus_t* b, sdbus_domain_t d, uint16_t v)
{
    sdbus_wr_ent_t e[NCANARY];
    for (int i = 0; i < NCANARY; i++) {
        e[i].index = (uint32_t)i; e[i].type = SDBUS_T_U16;
        e[i].val.u16 = v; e[i].ts = 1; e[i].quality = 3;
    }
    return sdbus_write_frame(b, d, e, NCANARY);
}

static sdbus_domain_t dom_at(sdbus_t* b, const char* n)
{ return sdbus_lookup_domain(b, n); }

/* ================= 单线程 ================= */

/* T3：snapshot 持有者 pin 住的 buffer 不被选作新 back（commit 绕过它） */
static void t3_pin_skip(void)
{
    sdbus_t* b = build_std(4);
    sdbus_domain_t cell = dom_at(b, "cellpack");
    uint16_t v[3];
    sdbus_read_req_t rq = { .value_buf = v, .value_cap = sizeof v };
    sdbus_read_meta_t m;

    wr_u16(b, cell, 0, 11);
    CHECK(sdbus_commit(b) == SDBUS_OK, "T3 c1");        /* front=pool[1] */

    sdbus_snapshot_t* s = sdbus_snapshot_ref(b);        /* pin pool[1] */
    CHECK(s != NULL, "T3 ref");

    /* pool=4：front/back 之外两块空闲，被 pin 的那块须被跳过；
     * 只要还有一块空槽，池就不会耗尽（持续轮转验证跳过逻辑） */
    for (int i = 0; i < 40; i++)
        CHECK(sdbus_commit(b) == SDBUS_OK, "T3 rotate skips pinned");

    CHECK(sdbus_snapshot_read(s, cell, &rq, &m) == SDBUS_OK, "T3 snap read");
    CHECK(v[0] == 11, "T3 snapshot sees its own version");
    sdbus_snapshot_unref(s);

    CHECK(sdbus_commit(b) == SDBUS_OK, "T3 commit after unref");
    sdbus_destroy(b);
}

/* T4：无 pin 时池长轮转不产生 E_BUSY，数据与 seq 正确 */
static void t4_rotation(void)
{
    sdbus_t* b = build_std(3);
    sdbus_domain_t cell = dom_at(b, "cellpack");
    for (int i = 0; i < 50; i++) {
        CHECK(wr_u16(b, cell, 0, (uint16_t)i) == SDBUS_OK, "T4 w");
        CHECK(sdbus_commit(b) == SDBUS_OK, "T4 commit no EBUSY");
    }
    uint16_t v[3];
    sdbus_read_req_t rq = { .value_buf = v, .value_cap = sizeof v };
    sdbus_read_meta_t m;
    CHECK(sdbus_read(b, cell, &rq, &m) == SDBUS_OK, "T4 read");
    CHECK(v[0] == 49 && m.version.seq == 50, "T4 data/seq intact after cycles");
    sdbus_destroy(b);
}

/* T5：snapshot 跨多拍持有，读到的始终是取快照那一拍的版本 */
static void t5_cross_frame(void)
{
    sdbus_t* b = build_std(4);
    sdbus_domain_t cell = dom_at(b, "cellpack");
    uint16_t v[3];
    sdbus_read_req_t rq = { .value_buf = v, .value_cap = sizeof v };
    sdbus_read_meta_t m;

    wr_u16(b, cell, 0, 100);
    CHECK(sdbus_commit(b) == SDBUS_OK, "T5 c1");
    sdbus_snapshot_t* s = sdbus_snapshot_ref(b);
    CHECK(s != NULL, "T5 ref");

    for (int i = 0; i < 10; i++) {
        CHECK(wr_u16(b, cell, 0, (uint16_t)(200 + i)) == SDBUS_OK, "T5 w");
        CHECK(sdbus_commit(b) == SDBUS_OK, "T5 c");
    }
    for (int i = 0; i < 5; i++) {
        CHECK(sdbus_snapshot_read(s, cell, &rq, &m) == SDBUS_OK, "T5 snap");
        CHECK(v[0] == 100, "T5 snapshot value frozen");
        CHECK(m.version.seq == 1, "T5 snapshot seq frozen");
    }
    CHECK(sdbus_read(b, cell, &rq, &m) == SDBUS_OK, "T5 live read");
    CHECK(v[0] == 209 && m.version.seq == 11, "T5 live sees latest");
    sdbus_snapshot_unref(s);
    sdbus_destroy(b);
}

/* T6：池下界 3 = front+back+回收槽；快照长期持有唯一回收槽 → 池尽 E_BUSY；
 * unref 后恢复。注意：首次 commit 仍可前进（快照 pin 的是旧 front，回收槽
 * 另有一块），只有在旧 front 变成"唯一空隙"时才耗尽。 */
static void t6_busy(void)
{
    sdbus_t* b = build_std(3);
    sdbus_domain_t cell = dom_at(b, "cellpack");
    uint16_t v[3];
    sdbus_read_req_t rq = { .value_buf = v, .value_cap = sizeof v };
    sdbus_read_meta_t m;

    wr_u16(b, cell, 0, 7);
    CHECK(sdbus_commit(b) == SDBUS_OK, "T6 c1");
    sdbus_snapshot_t* s = sdbus_snapshot_ref(b);        /* pin 当前 front */
    CHECK(s != NULL, "T6 ref");

    wr_u16(b, cell, 0, 8);
    CHECK(sdbus_commit(b) == SDBUS_OK, "T6 c2 uses spare slot");
    uint64_t seq_before = 0;
    CHECK(sdbus_read(b, cell, &rq, &m) == SDBUS_OK, "T6 pre read");
    seq_before = m.version.seq;
    CHECK(v[0] == 8, "T6 c2 published");

    wr_u16(b, cell, 0, 9);
    CHECK(sdbus_commit(b) == SDBUS_E_BUSY, "T6 pool exhausted");
    /* E_BUSY 零副作用：版本未发布、pending 未生效 */
    CHECK(sdbus_read(b, cell, &rq, &m) == SDBUS_OK, "T6 read after busy");
    CHECK(m.version.seq == seq_before && v[0] == 8,
          "T6 EBUSY published nothing");

    sdbus_snapshot_unref(s);
    CHECK(sdbus_commit(b) == SDBUS_OK, "T6 commit resumes after unref");
    CHECK(sdbus_read(b, cell, &rq, &m) == SDBUS_OK, "T6 final read");
    CHECK(v[0] == 9, "T6 pending data published");
    sdbus_destroy(b);
}

/* T14：版本化新鲜度 —— 旧快照报旧拍的 last_dirty，新版报最新 */
static void t14_dseq(void)
{
    sdbus_t* b = build_std(4);
    sdbus_domain_t cell = dom_at(b, "cellpack");
    uint16_t v[3];
    sdbus_read_req_t rq = { .value_buf = v, .value_cap = sizeof v };
    sdbus_read_meta_t m, sm;

    wr_u16(b, cell, 0, 10);
    CHECK(sdbus_commit(b) == SDBUS_OK, "T14 c1");
    sdbus_snapshot_t* s = sdbus_snapshot_ref(b);       /* seq=1, cell dirty@1 */
    CHECK(s != NULL, "T14 ref");

    for (int i = 0; i < 4; i++) {                       /* → seq=5 */
        CHECK(wr_u16(b, cell, 0, (uint16_t)(20 + 10 * i)) == SDBUS_OK, "T14 w");
        CHECK(sdbus_commit(b) == SDBUS_OK, "T14 c");
    }

    CHECK(sdbus_snapshot_read(s, cell, &rq, &sm) == SDBUS_OK, "T14 snap read");
    CHECK(v[0] == 10, "T14 snapshot old value");
    CHECK(sm.version.seq == 1, "T14 snapshot old seq");
    CHECK(sm.last_dirty == 1, "T14 snapshot dseq==1 (old freshness)");

    CHECK(sdbus_read(b, cell, &rq, &m) == SDBUS_OK, "T14 live read");
    CHECK(v[0] == 50, "T14 live new value");
    CHECK(m.last_dirty == 5, "T14 live dseq==5");
    sdbus_snapshot_unref(s);
    sdbus_destroy(b);
}

/* ================= 多线程 ================= */

#define NFRAMES 2000
typedef struct { sdbus_t* b; sdbus_domain_t dom; _Atomic int* stop; } rctx_t;
typedef struct { sdbus_t* b; sdbus_domain_t dom; _Atomic int* stop; } wctx_t;

/* T1 写者：每拍把 4 点写成同值（帧内金丝雀），池尽则重试（零副作用） */
static void* t1_writer(void* p)
{
    wctx_t* c = (wctx_t*)p;
    for (uint32_t f = 1; f <= NFRAMES; f++) {
        while (wr_all4(c->b, c->dom, (uint16_t)f) != SDBUS_OK)
            TCHECK(0, "T1 write failed", __LINE__);
        for (;;) {
            sdbus_status_t r = sdbus_commit(c->b);
            if (r == SDBUS_OK) break;
            if (r != SDBUS_E_BUSY) { TCHECK(0, "T1 commit err", __LINE__); break; }
            sched_yield();               /* 池尽：等读者 unpin 后重试 */
        }
    }
    atomic_store(c->stop, 1);
    return NULL;
}

/* T1 读者：任一时刻读到的 4 点必须同值（否则 = 撕裂） */
static void* t1_reader(void* p)
{
    rctx_t* c = (rctx_t*)p;
    uint16_t v[NCANARY];
    sdbus_read_req_t rq = { .value_buf = v, .value_cap = sizeof v };
    sdbus_read_meta_t m;
    uint64_t torn = 0, n = 0;

    while (!atomic_load_explicit(c->stop, memory_order_relaxed)) {
        if (sdbus_read(c->b, c->dom, &rq, &m) != SDBUS_OK) continue;
        n++;
        for (int i = 1; i < NCANARY; i++)
            if (v[i] != v[0]) { torn++; break; }
    }
    atomic_fetch_add(&g_torn, torn);
    atomic_fetch_add(&g_reads, n);
    return NULL;
}

static void t1_no_tearing(void)
{
    sdbus_t* b = build_canary(6);
    sdbus_domain_t d = dom_at(b, "canary");
    _Atomic int stop = 0;

    pthread_t rs[4], wt;
    wctx_t wc = { b, d, &stop };
    rctx_t rc = { b, d, &stop };

    for (int i = 0; i < 4; i++)
        pthread_create(&rs[i], NULL, t1_reader, &rc);
    pthread_create(&wt, NULL, t1_writer, &wc);

    pthread_join(wt, NULL);
    for (int i = 0; i < 4; i++) pthread_join(rs[i], NULL);

    CHECK(atomic_load(&g_torn) == 0, "T1 no torn read (frame consistency)");
    CHECK(atomic_load(&g_reads) > 0, "T1 readers made progress");
    printf("  T1: %llu reads, 0 torn\n",
           (unsigned long long)atomic_load(&g_reads));

    /* 终态一致 */
    uint16_t v[NCANARY];
    sdbus_read_req_t rq = { .value_buf = v, .value_cap = sizeof v };
    sdbus_read_meta_t m;
    CHECK(sdbus_read(b, d, &rq, &m) == SDBUS_OK, "T1 final read");
    CHECK(m.version.seq == NFRAMES, "T1 all frames committed");
    sdbus_destroy(b);
}

/* T10/T17：4 线程各写不相交域 + barrier，主线程串行 commit */
#define NROUNDS 200
#define NWORKERS 4
typedef struct {
    sdbus_t* b; sdbus_domain_t dom; uint16_t val; int rounds;
    pthread_barrier_t* bar;
} t10ctx_t;

static void* t10_worker(void* p)
{
    t10ctx_t* c = (t10ctx_t*)p;
    for (int r = 0; r < c->rounds; r++) {
        if (wr_all4(c->b, c->dom, (uint16_t)(c->val + (uint16_t)r))
            != SDBUS_OK)
            TCHECK(0, "T10 write failed", __LINE__);
        pthread_barrier_wait(c->bar);        /* 本拍写齐 */
        pthread_barrier_wait(c->bar);        /* 等主线程 commit 完成 */
    }
    return NULL;
}

static void t10_disjoint(void)
{
    sdbus_t* b = build_multi(6, NWORKERS);
    pthread_barrier_t bar;
    pthread_barrier_init(&bar, NULL, NWORKERS + 1);

    pthread_t ts[NWORKERS];
    t10ctx_t c[NWORKERS];

    for (int i = 0; i < NWORKERS; i++) {
        c[i] = (t10ctx_t){ b, dom_at(b, i == 0 ? "d0" : i == 1 ? "d1"
                                     : i == 2 ? "d2" : "d3"),
                           (uint16_t)(10 * i), NROUNDS, &bar };
        pthread_create(&ts[i], NULL, t10_worker, &c[i]);
    }
    for (int r = 0; r < NROUNDS; r++) {
        pthread_barrier_wait(&bar);          /* 等全部写完 */
        CHECK(sdbus_commit(b) == SDBUS_OK, "T10 serial commit");
        pthread_barrier_wait(&bar);
    }
    for (int i = 0; i < NWORKERS; i++) pthread_join(ts[i], NULL);
    pthread_barrier_destroy(&bar);

    /* 各域终值 = 各自最后拍的值（隔离性） */
    for (int i = 0; i < NWORKERS; i++) {
        uint16_t v[NCANARY];
        sdbus_read_req_t rq = { .value_buf = v, .value_cap = sizeof v };
        sdbus_read_meta_t m;
        sdbus_domain_t d = dom_at(b, i == 0 ? "d0" : i == 1 ? "d1"
                                  : i == 2 ? "d2" : "d3");
        CHECK(sdbus_read(b, d, &rq, &m) == SDBUS_OK, "T10 read back");
        uint16_t want = (uint16_t)(10 * i + NROUNDS - 1);
        for (int k = 0; k < NCANARY; k++)
            CHECK(v[k] == want, "T10 disjoint domain isolated");
        CHECK(m.last_dirty == (uint64_t)NROUNDS, "T10 dseq per-domain");
    }
    sdbus_destroy(b);
}

/* T16: one-way deactivate while transient readers are active. */
static _Atomic uint32_t g_lifecycle_started;

static void* lifecycle_reader(void* p)
{
    rctx_t* c = (rctx_t*)p;
    uint16_t values[3];
    sdbus_read_req_t req = { .value_buf = values, .value_cap = sizeof values };
    sdbus_read_meta_t meta;

    sdbus_status_t rc = sdbus_read(c->b, c->dom, &req, &meta);
    if (rc != SDBUS_OK)
        TCHECK(0, "T16 initial read", __LINE__);
    atomic_fetch_add(&g_lifecycle_started, 1);

    while (!atomic_load_explicit(c->stop, memory_order_relaxed)) {
        rc = sdbus_read(c->b, c->dom, &req, &meta);
        if (rc != SDBUS_OK && rc != SDBUS_E_NOTRUN)
            TCHECK(0, "T16 read after deactivate", __LINE__);
    }
    return NULL;
}

static void t16_deactivate_once(void)
{
    sdbus_t* b = build_std(4);
    sdbus_domain_t cell = dom_at(b, "cellpack");
    _Atomic int stop = 0;
    atomic_store(&g_lifecycle_started, 0);

    pthread_t readers[3];
    rctx_t ctx = { b, cell, &stop };
    size_t n_readers = 0;
    for (; n_readers < 3; n_readers++) {
        if (pthread_create(&readers[n_readers], NULL, lifecycle_reader, &ctx)) {
            CHECK(0, "T16 create reader");
            break;
        }
    }

    while (atomic_load(&g_lifecycle_started) != n_readers) sched_yield();
    CHECK(sdbus_deactivate(b) == SDBUS_OK, "T16 deactivate");
    atomic_store(&stop, 1);
    for (size_t i = 0; i < n_readers; i++) pthread_join(readers[i], NULL);

    uint16_t values[3];
    sdbus_read_req_t req = { .value_buf = values, .value_cap = sizeof values };
    sdbus_read_meta_t meta;
    CHECK(sdbus_read(b, cell, &req, &meta) == SDBUS_E_NOTRUN,
          "T16 read after joined readers");
    CHECK(sdbus_freeze(b) == SDBUS_E_NOTBUILD, "T16 cannot restart");
    sdbus_destroy(b);
}

int main(void)
{
    t3_pin_skip();
    t4_rotation();
    t5_cross_frame();
    t6_busy();
    t14_dseq();

    t1_no_tearing();
    t10_disjoint();
    t16_deactivate_once();
    if (atomic_load(&g_fail)) {
        printf("%d FAILURES\n", atomic_load(&g_fail));
        return 1;
    }
    printf("P2 tests: all passed\n");
    return 0;
}
