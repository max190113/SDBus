/* SDBus P2 测试 — 并发协议（spec 02 §10 测试矩阵）
 * 单线程语义：T3 pin 跳过 / T4 池轮转 / T5 跨拍一致 / T6 池尽 E_BUSY /
 *             T14 版本化新鲜度 dseq
 * 多线程：T1 无撕裂（4 读者 + 1 提交者，帧内金丝雀）
 *         T10/T17 不相交域并发写 + 串行 commit（TSan 主战场）
 *         T16 单向 deactivate 与活动读者并发
 * 同一份源码编成两个 target：TSan（并发序）与 ASan+UBSan（内存）。 */
#include <sdbus/sdbus.h>
#include "sdbus_internal.h"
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

/* T3：白盒读者 pin 住的 buffer 不被选作新 back（commit 绕过它） */
static void t3_pin_skip(void)
{
    sdbus_t* b = build_std(4);
    sdbus_domain_t cell = dom_at(b, "cellpack");
    uint16_t v[3];
    sdbus_read_req_t rq = { .value_buf = v, .value_cap = sizeof v };
    sdbus_read_meta_t m;

    wr_u16(b, cell, 0, 11);
    CHECK(sdbus_commit(b) == SDBUS_OK, "T3 c1");        /* front=pool[1] */

    uint32_t retries = 0;
    sdbuf_t* s = sdbus_core_pin(b, &retries);        /* pin pool[1] */
    CHECK(s != NULL, "T3 ref");

    /* pool=4：front/back 之外两块空闲，被 pin 的那块须被跳过；
     * 只要还有一块空槽，池就不会耗尽（持续轮转验证跳过逻辑） */
    for (int i = 0; i < 40; i++)
        CHECK(sdbus_commit(b) == SDBUS_OK, "T3 rotate skips pinned");

    CHECK(sdbus_core_copy_out(b, cell, s, &rq, &m) == SDBUS_OK, "T3 snap read");
    CHECK(v[0] == 11, "T3 snapshot sees its own version");
    sdbus_core_unpin(s);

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

/* T5：白盒 pin 跨多拍持有，读到的始终是取快照那一拍的版本 */
static void t5_cross_frame(void)
{
    sdbus_t* b = build_std(4);
    sdbus_domain_t cell = dom_at(b, "cellpack");
    uint16_t v[3];
    sdbus_read_req_t rq = { .value_buf = v, .value_cap = sizeof v };
    sdbus_read_meta_t m;

    wr_u16(b, cell, 0, 100);
    CHECK(sdbus_commit(b) == SDBUS_OK, "T5 c1");
    uint32_t retries = 0;
    sdbuf_t* s = sdbus_core_pin(b, &retries);
    CHECK(s != NULL, "T5 ref");

    for (int i = 0; i < 10; i++) {
        CHECK(wr_u16(b, cell, 0, (uint16_t)(200 + i)) == SDBUS_OK, "T5 w");
        CHECK(sdbus_commit(b) == SDBUS_OK, "T5 c");
    }
    for (int i = 0; i < 5; i++) {
        CHECK(sdbus_core_copy_out(b, cell, s, &rq, &m) == SDBUS_OK, "T5 snap");
        CHECK(v[0] == 100, "T5 snapshot value frozen");
        CHECK(m.version.seq == 1, "T5 snapshot seq frozen");
    }
    CHECK(sdbus_read(b, cell, &rq, &m) == SDBUS_OK, "T5 live read");
    CHECK(v[0] == 209 && m.version.seq == 11, "T5 live sees latest");
    sdbus_core_unpin(s);
    sdbus_destroy(b);
}

/* T6：池下界 3 = front+back+回收槽；白盒 pin 长期持有唯一回收槽 → 池尽 E_BUSY；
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
    uint32_t retries = 0;
    sdbuf_t* s = sdbus_core_pin(b, &retries);        /* pin 当前 front */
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

    sdbus_core_unpin(s);
    CHECK(sdbus_commit(b) == SDBUS_OK, "T6 commit resumes after unref");
    CHECK(sdbus_read(b, cell, &rq, &m) == SDBUS_OK, "T6 final read");
    CHECK(v[0] == 9, "T6 pending data published");
    sdbus_destroy(b);
}

/* T14：版本化新鲜度 —— 内部 pin 报旧拍的 last_dirty，新版报最新 */
static void t14_dseq(void)
{
    sdbus_t* b = build_std(4);
    sdbus_domain_t cell = dom_at(b, "cellpack");
    uint16_t v[3];
    sdbus_read_req_t rq = { .value_buf = v, .value_cap = sizeof v };
    sdbus_read_meta_t m, sm;

    wr_u16(b, cell, 0, 10);
    CHECK(sdbus_commit(b) == SDBUS_OK, "T14 c1");
    uint32_t retries = 0;
    sdbuf_t* s = sdbus_core_pin(b, &retries);       /* seq=1, cell dirty@1 */
    CHECK(s != NULL, "T14 ref");

    for (int i = 0; i < 4; i++) {                       /* → seq=5 */
        CHECK(wr_u16(b, cell, 0, (uint16_t)(20 + 10 * i)) == SDBUS_OK, "T14 w");
        CHECK(sdbus_commit(b) == SDBUS_OK, "T14 c");
    }

    CHECK(sdbus_core_copy_out(b, cell, s, &rq, &sm) == SDBUS_OK, "T14 snap read");
    CHECK(v[0] == 10, "T14 snapshot old value");
    CHECK(sm.version.seq == 1, "T14 snapshot old seq");
    CHECK(sm.last_dirty == 1, "T14 snapshot dseq==1 (old freshness)");

    CHECK(sdbus_read(b, cell, &rq, &m) == SDBUS_OK, "T14 live read");
    CHECK(v[0] == 50, "T14 live new value");
    CHECK(m.last_dirty == 5, "T14 live dseq==5");
    sdbus_core_unpin(s);
    sdbus_destroy(b);
}

static void t_snapshot_invalid(void)
{
    sdbus_t* b = build_std(3);
    sdbus_t* other = build_std(3);
    uint16_t cell[3] = { 11, 12, 13 };
    float pwr[2] = { 14, 15 };
    uint32_t ts[3] = { 16, 17, 18 };
    uint8_t quality[3] = { 19, 20, 21 };
    sdbus_read_meta_t meta[2], saved_meta[2];
    sdbus_version_t version = { 22, 23 };
    memset(meta, 0x5a, sizeof meta);
    memcpy(saved_meta, meta, sizeof meta);
    sdbus_read_batch_ent_t e[] = {
        { .dom = dom_at(b, "cellpack"),
          .req = { .value_buf = cell, .value_cap = sizeof cell,
                   .ts_buf = ts, .ts_cap = 3,
                   .quality_buf = quality, .quality_cap = 3 }, .meta = &meta[0] },
        { .dom = dom_at(b, "power"),
          .req = { .value_buf = pwr, .value_cap = sizeof pwr }, .meta = &meta[1] },
    };
    e[1].req.value_cap = sizeof pwr - 1;
    CHECK(sdbus_read_batch(b, e, 2, &version) == SDBUS_E_INVAL,
          "batch invalid second capacity");
    CHECK(cell[0] == 11 && cell[1] == 12 && cell[2] == 13 &&
          pwr[0] == 14 && pwr[1] == 15 && ts[0] == 16 &&
          ts[1] == 17 && ts[2] == 18 && quality[0] == 19 &&
          quality[1] == 20 && quality[2] == 21 &&
          memcmp(meta, saved_meta, sizeof meta) == 0 &&
          version.seq == 22 && version.commit_ts == 23,
          "invalid batch leaves all outputs unchanged");
    e[1].req.value_cap = sizeof pwr;
    e[1].dom = dom_at(other, "power");
    CHECK(sdbus_read_batch(b, e, 2, &version) == SDBUS_E_INVAL,
          "batch rejects foreign domain");
    CHECK(cell[0] == 11 && memcmp(meta, saved_meta, sizeof meta) == 0 &&
          version.seq == 22, "foreign domain leaves output unchanged");
    CHECK(sdbus_read_batch(b, NULL, 1, &version) == SDBUS_E_INVAL,
          "batch null array");
    CHECK(sdbus_read_batch(b, NULL, 0, &version) == SDBUS_OK &&
          version.seq == 0, "empty batch returns version");
    e[1].dom = dom_at(b, "power");
    e[1].req.value_buf = NULL;
    version.seq = 22;
    CHECK(sdbus_read_batch(b, e, 2, &version) == SDBUS_E_INVAL &&
          cell[0] == 11 && version.seq == 22, "null buffer leaves output intact");
    e[1].req.value_buf = pwr;
    CHECK(wr_u16(b, e[0].dom, 0, 42) == SDBUS_OK &&
          sdbus_commit(b) == SDBUS_OK, "batch metadata commit");
    CHECK(sdbus_read_batch(b, e, 2, &version) == SDBUS_OK &&
          cell[0] == 42 && ts[0] == 1 && quality[0] == 3 &&
          meta[0].last_dirty == 1 && meta[0].updated_this_seq == 1 &&
          meta[1].last_dirty == 0 && meta[1].updated_this_seq == 0 &&
          meta[0].version.seq == version.seq && meta[1].version.seq == version.seq &&
          meta[0].version.commit_ts == version.commit_ts &&
          meta[1].version.commit_ts == version.commit_ts,
          "batch values sidecars and per-domain freshness");
    CHECK(sdbus_deactivate(b) == SDBUS_OK, "batch deactivate");
    version.seq = 22;
    cell[0] = 11;
    CHECK(sdbus_read_batch(b, e, 2, &version) == SDBUS_E_NOTRUN &&
          cell[0] == 11 && version.seq == 22, "dead batch leaves outputs intact");
    sdbus_destroy(other);
    sdbus_destroy(b);
}

/* ================= 多线程 ================= */

#define NFRAMES 2000
typedef struct { sdbus_t* b; sdbus_domain_t dom; _Atomic int* stop; } rctx_t;
typedef struct { sdbus_t* b; sdbus_domain_t dom; _Atomic int* stop; } wctx_t;

typedef struct {
    sdbus_t* b;
    sdbus_domain_t a, bdom;
    _Atomic int stop;
    _Atomic unsigned reads, errors;
} batch_ctx_t;

static void* batch_reader(void* p)
{
    batch_ctx_t* c = p;
    uint16_t a[NCANARY], b[NCANARY];
    sdbus_read_meta_t ma, mb;
    sdbus_version_t version;
    sdbus_read_batch_ent_t e[] = {
        { .dom = c->a, .req = { .value_buf = a, .value_cap = sizeof a }, .meta = &ma },
        { .dom = c->bdom, .req = { .value_buf = b, .value_cap = sizeof b }, .meta = &mb },
    };
    while (!atomic_load(&c->stop)) {
        if (sdbus_read_batch(c->b, e, 2, &version) != SDBUS_OK) {
            atomic_fetch_add(&c->errors, 1);
            continue;
        }
        for (int i = 0; i < NCANARY; i++)
            if (a[i] != b[i] || a[i] != a[0])
                atomic_fetch_add(&c->errors, 1);
        if (ma.version.seq != version.seq || mb.version.seq != version.seq ||
            ma.version.commit_ts != version.commit_ts ||
            mb.version.commit_ts != version.commit_ts || a[0] != version.seq)
            atomic_fetch_add(&c->errors, 1);
        atomic_fetch_add(&c->reads, 1);
    }
    return NULL;
}

static void t_batch_concurrent(void)
{
    sdbus_t* b = build_multi(6, 2);
    batch_ctx_t c = { .b = b, .a = dom_at(b, "d0"), .bdom = dom_at(b, "d1") };
    pthread_t readers[3];
    int n = 0;
    for (; n < 3; n++) {
        if (pthread_create(&readers[n], NULL, batch_reader, &c) != 0) {
            CHECK(0, "batch reader create");
            break;
        }
    }
    if (!n) { sdbus_destroy(b); return; }
    while (atomic_load(&c.reads) == 0) sched_yield();
    for (uint16_t i = 1; i <= NFRAMES; i++) {
        CHECK(wr_all4(b, c.a, i) == SDBUS_OK && wr_all4(b, c.bdom, i) == SDBUS_OK,
              "batch writes");
        sdbus_status_t rc;
        do { rc = sdbus_commit(b); if (rc == SDBUS_E_BUSY) sched_yield(); }
        while (rc == SDBUS_E_BUSY);
        CHECK(rc == SDBUS_OK, "batch commit");
    }
    atomic_store(&c.stop, 1);
    for (int i = 0; i < n; i++) pthread_join(readers[i], NULL);
    CHECK(atomic_load(&c.reads) > 0 && atomic_load(&c.errors) == 0,
          "batch concurrent cross-domain consistency");
    sdbus_destroy(b);
}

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
    t_snapshot_invalid();

    t1_no_tearing();
    t_batch_concurrent();
    t10_disjoint();
    t16_deactivate_once();
    if (atomic_load(&g_fail)) {
        printf("%d FAILURES\n", atomic_load(&g_fail));
        return 1;
    }
    printf("P2 tests: all passed\n");
    return 0;
}
