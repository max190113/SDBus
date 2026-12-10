/* ESS 实时缓存模拟（bench）：大容量储能电站于 sdbus 单实例缓存场景。
 *
 * 场景模型（≈5MW/10MWh 站）：
 *   - 96 个电池簇域名 cluXXX：每簇 96 cell（8 包 × 12 cell）×2 点
 *     （volt u16 / temp i16）+ 8 包 ×7 点（soc/v/i/t/cycles/alarm/bal）
 *     + 簇级 8 点 = 256 点/簇
 *   - 10 个变流器域 pcsXXX（32 点 f32 混合）
 *   - 1 个关口表域 meter（48 点）、1 个 EMS 域 ems（96 点）
 *   合计 ~25k 测点；写侧每拍全量上送 + 1 次 commit（BMS 全量帧）；
 *   读侧：SCADA 订阅全量交付（poll_copy）、全网越限/坏质扫描（逐簇
 *   sdbus_read）、EMS 热点读。采集拍内联握手（写→交付→扫描→下拍），
 *   得到"一拍流水线"的端到端延迟与 100ms 采集周期下的占空比。
 *
 * usage: ess_sim [ticks]   （默认 4000 拍，前 200 拍预热不采样）
 */
#define _GNU_SOURCE
#include <sdbus/sdbus.h>
#include <sdbus/sdbus_ext.h>

#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum {
    CLUSTERS = 96, PACKS = 8, CELLS = PACKS * 12,  /* 96 cell/簇 */
    NP_CELL = 2 * CELLS,                           /* 192 */
    NP_PACK = PACKS * 7,                           /* 56 */
    NP_CLS  = 8,
    NP_CLU  = NP_CELL + NP_PACK + NP_CLS,          /* 256/簇 */
    N_PCS = 10, NP_PCS = 32, NP_METER = 48, NP_EMS = 96,
};
#define N_DOMAINS (CLUSTERS + N_PCS + 2)           /* 108 */

enum { VOLT_HI = 3450, VOLT_LO = 3050, QUAL_BAD = 8 };
enum { WARMUP = 200, MAX_SAMPLES = 8192, SAMPLE_EVERY = 16 };
static const int64_t CYCLE_TICKS = 4000;           /* 充放电伪周期 */

static const uint64_t NS_PER_SEC = UINT64_C(1000000000);

static sdbus_t *bus;
static sdbus_domain_t clu[CLUSTERS];
static sdbus_domain_t pcs[N_PCS];
static sdbus_domain_t meter_dom, ems_dom;

/* 簇状态即 packed 帧源：字段序 == 域点序（type-major），值区字节
 * 与 replace_packed 语义完全对齐（无 inter-padding，尾部断言护）。
 * 包点序与包名同步改为 type-major（见 build_cluster_template）。 */
typedef struct {
    uint32_t seed;
    uint16_t cell_v[CELLS];
    int16_t  cell_t[CELLS];
    uint16_t pack_soc[PACKS], pack_v[PACKS];
    int16_t  pack_i[PACKS], pack_t[PACKS];
    uint16_t cycles[PACKS];
    uint32_t pack_alarm[PACKS];
    int16_t  bal[PACKS];
    /* 簇级尾 8 点（u16×6, u32, i16，字段序=域点序，u32 自然对齐） */
    uint16_t cls_soc, cls_soh, cls_v;
    int16_t  cls_cur, cls_tmp, cls_np;
    uint32_t cls_alrm;
    int16_t  cls_bal;
} clu_state_t;

/* 帧前缀（cells+packs，512B）必须无 padding 地衔接簇级尾点 */
_Static_assert(offsetof(clu_state_t, bal) + PACKS * sizeof(int16_t) -
               offsetof(clu_state_t, cell_v) == (size_t)NP_CELL * 2 + PACKS * 16,
               "cluster frame prefix layout");
_Static_assert(offsetof(clu_state_t, cls_alrm) -
               offsetof(clu_state_t, cls_soc) == 12u,
               "cls tail layout");
_Static_assert(offsetof(clu_state_t, cell_v) -
               offsetof(clu_state_t, seed) == 4u,
               "frame base 4-aligned");

/* 成帧子视图：cell_v..cls_bal（去 seed 前缀，不含结构体尾部
 * padding），恰为域 value 区；尺寸不符会被 replace_packed 的
 * bytes 容量契约运行期拒收（sizeof 式算法会多算尾 padding） */
#define CLU_FRAME_BYTES \
    (offsetof(clu_state_t, cls_bal) + sizeof(int16_t) - \
     offsetof(clu_state_t, cell_v))

static clu_state_t cst[CLUSTERS];
static sdbus_wr_ent_t clu_ents[NP_CLU];            /* 注册模板（初建期用） */
static sdbus_wr_ent_t pcs_ents[NP_PCS], mt_ents[16], ems_ents[16];
static unsigned fault_c, fault_k;                  /* 本拍坏点（writer 私有） */
static uint32_t fault_tick;

static atomic_uint injected, scan_found;
static atomic_uint cur_mark, last_seen_mark;       /* 坏点注入标记去重 */

/* ---- 拍级握手：writer → {scada, scan} 全部完成才进下一拍 ---- */
static pthread_mutex_t tick_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t go_cv = PTHREAD_COND_INITIALIZER;
static pthread_cond_t done_cv = PTHREAD_COND_INITIALIZER;
static uint64_t go_seq, scada_done, scan_done;
static atomic_bool stop_flag = false;

typedef struct { uint64_t v[MAX_SAMPLES]; size_t n; } samples_t;
static samples_t tick_t, write_t, commit_t, poll_t, scan_t, hot_t;
static uint64_t commits, busy_commits, polls_delivered, polls_missed, scan_n,
                hot_reads, hot_ops, warn_cells;

static int clampi(int v, int lo, int hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

static uint32_t noise(uint32_t *s)
{
    uint32_t x = *s;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    return *s = x;
}

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * NS_PER_SEC + (uint64_t)t.tv_nsec;
}

static void check(int ok, const char *what)
{
    if (!ok) {
        fprintf(stderr, "ess_sim failed: %s\n", what);
        exit(EXIT_FAILURE);
    }
}

static void record(samples_t *s, uint64_t ns)
{
    check(s->n < MAX_SAMPLES, "sample capacity");
    s->v[s->n++] = ns;
}

/* ---- 簇点类型布局（type-major，与 clu_state_t 字段序一致）：
 *      cells 0..95 volt u16, 96..191 temp i16；
 *      packs 192..247 type-major（soc[8] u16, v[8] u16, i[8] i16,
 *      t[8] i16, cyc[8] u16, alr[8] u32, bal[8] i16）；
 *      簇级 248..255。 ---- */
static void build_cluster_template(void)
{
    uint32_t idx = 0;
    for (uint32_t i = 0; i < CELLS; ++i, ++idx)
        clu_ents[idx] = (sdbus_wr_ent_t){ .index = idx, .type = SDBUS_T_U16 };
    for (uint32_t i = 0; i < CELLS; ++i, ++idx)
        clu_ents[idx] = (sdbus_wr_ent_t){ .index = idx, .type = SDBUS_T_I16 };
    static const sdbus_type_t pt[7] = {
        SDBUS_T_U16, SDBUS_T_U16, SDBUS_T_I16, SDBUS_T_I16,
        SDBUS_T_U16, SDBUS_T_U32, SDBUS_T_I16
    };
    for (unsigned j = 0; j < 7; ++j)
        for (uint32_t p = 0; p < PACKS; ++p, ++idx)
            clu_ents[idx] = (sdbus_wr_ent_t){
                .index = idx, .type = pt[j], .quality = 255 };
    static const sdbus_type_t ct[8] = {
        SDBUS_T_U16, SDBUS_T_U16, SDBUS_T_U16, SDBUS_T_I16,
        SDBUS_T_I16, SDBUS_T_U16, SDBUS_T_U32, SDBUS_T_I16
    };
    for (uint32_t j = 0; j < 8; ++j, ++idx)
        clu_ents[idx] = (sdbus_wr_ent_t){
            .index = idx, .type = ct[j], .quality = 255 };
    check(idx == NP_CLU, "cluster template size");
}

static void init_states(void)
{
    for (unsigned c = 0; c < CLUSTERS; ++c) {
        cst[c].seed = 0x9E3779B9u ^ (c * UINT32_C(2654435761) + 1);
        for (unsigned i = 0; i < CELLS; ++i) {
            cst[c].cell_v[i] = (uint16_t)(3180 + (i % 13) * 2 +
                                          (int)(noise(&cst[c].seed) % 7));
            cst[c].cell_t[i] = (int16_t)(247 + (int)(noise(&cst[c].seed) % 7));
        }
        for (unsigned p = 0; p < PACKS; ++p) {
            cst[c].pack_soc[p] = 400 + (uint16_t)(noise(&cst[c].seed) % 5);
            cst[c].pack_v[p] = 3200;
            cst[c].pack_t[p] = 25;
            cst[c].pack_i[p] = 0;
            cst[c].cycles[p] = 120 + (uint16_t)(noise(&cst[c].seed) % 40);
            cst[c].bal[p] = 0;
        }
    }
}

/* 每拍状态演算（状态即 packed 帧，模块化 SOC、随机行走）；
 * 坏点注入仍由 writer 同线程在 replace 后单点覆盖 quality。 */
static void evolve_clusters(uint32_t tick)
{
    double phase = 2.0 * M_PI * (double)(tick % (uint32_t)CYCLE_TICKS) /
                   (double)CYCLE_TICKS;
    int soc_milli = 520 + (int)(280.0 * sin(phase));     /* 240..800 ‰ */
    int pack_i_a = (int)(120.0 * sin(phase));            /* 平均包电流 A */

    for (unsigned c = 0; c < CLUSTERS; ++c) {
        clu_state_t *st = &cst[c];
        int base = 3200 + (soc_milli - 520) / 25;
        for (unsigned k = 0; k < CELLS; ++k) {
            st->cell_v[k] = (uint16_t)clampi(
                (int)st->cell_v[k] + (base - (int)st->cell_v[k]) / 64 +
                    (int)(noise(&st->seed) % 7) - 3,
                2900, 3600);
        }
        for (unsigned k = 0; k < CELLS; ++k) {
            st->cell_t[k] = (int16_t)(st->cell_t[k] +
                (25 - st->cell_t[k]) / 128 + (int)(noise(&st->seed) % 3) - 1);
        }
        for (unsigned p = 0; p < PACKS; ++p) {
            st->pack_soc[p] = (uint16_t)clampi(
                (int)st->pack_soc[p] + (soc_milli - (int)st->pack_soc[p]) / 64,
                150, 900);
            st->pack_v[p] = (uint16_t)(3104 + st->pack_soc[p] * 25 / 100);
            st->pack_i[p] = (int16_t)(pack_i_a + (int)(noise(&st->seed) % 11) - 5);
            st->pack_t[p] = (int16_t)(25 + abs((int)st->pack_i[p]) / 32);
            st->bal[p] = (int16_t)(noise(&st->seed) % 3 - 1);
        }
        /* 簇级尾 8 点（字段序 = 域点序） */
        long long soc_sum = 0, v_sum = 0, t_sum = 0;
        for (unsigned p = 0; p < PACKS; ++p) {
            soc_sum += cst[c].pack_soc[p];
            v_sum += cst[c].pack_v[p];
            t_sum += cst[c].pack_t[p];
        }
        st->cls_soc = (uint16_t)(soc_sum / PACKS);
        st->cls_soh = 99;
        st->cls_v = (uint16_t)(v_sum / PACKS);
        st->cls_cur = (int16_t)(pack_i_a * PACKS);
        st->cls_tmp = (int16_t)(t_sum / PACKS);
        st->cls_np = 1;
        st->cls_alrm = 0;
        st->cls_bal = 0;
    }

    /* 周期注入坏点：某簇某 cell 电压越限（quality=2 由 writer 覆盖） */
    if (tick % 61 == 0) {
        unsigned c = (tick / 61) % CLUSTERS;
        unsigned k = (tick / 61) % CELLS;
        cst[c].cell_v[k] = 3500 + (unsigned)(noise(&cst[c].seed) % 20);
        fault_c = c; fault_k = k; fault_tick = tick;
        atomic_store(&cur_mark, c * CELLS + k + 1);
        atomic_fetch_add(&injected, 1);
    }
}

/* PCS / meter / EMS 模板 */
static void build_aux_templates(void)
{
    for (unsigned i = 0; i < NP_PCS; ++i)
        pcs_ents[i] = (sdbus_wr_ent_t){
            .index = i,
            .type = i == 8 ? SDBUS_T_U16 :
                    i == 9 ? SDBUS_T_U32 : SDBUS_T_F32,
            .val.f32 = 0, .quality = 255 };
    for (unsigned i = 0; i < 16; ++i)
        mt_ents[i] = (sdbus_wr_ent_t){
            .index = i,
            .type = i < 4 ? SDBUS_T_F32 :
                    i < 7 ? SDBUS_T_U16 : SDBUS_T_F32,
            .quality = 255 };
    /* ems 写 4 点：0=soc f32, 2=p f32, 5=env_t i16, 10=strategy i32 */
    ems_ents[0] = (sdbus_wr_ent_t){ .index = 0, .type = SDBUS_T_F32,
                                    .quality = 255 };
    ems_ents[1] = (sdbus_wr_ent_t){ .index = 2, .type = SDBUS_T_F32,
                                    .quality = 255 };
    ems_ents[2] = (sdbus_wr_ent_t){ .index = 5, .type = SDBUS_T_I16,
                                    .quality = 255 };
    ems_ents[3] = (sdbus_wr_ent_t){ .index = 10, .type = SDBUS_T_I32,
                                    .quality = 255 };
}

static void evolve_aux(uint32_t tick)
{
    double phase = 2.0 * M_PI * (double)(tick % (uint32_t)CYCLE_TICKS) /
                   (double)CYCLE_TICKS;
    double kw = 4000.0 * sin(phase);
    for (unsigned k = 0; k < N_PCS; ++k) {
        uint32_t seed = 0xABCDEF01u ^ (k * 31 + tick);
        pcs_ents[0].val.f32 = kw * 0.1f + (noise(&seed) % 40 - 20);
        pcs_ents[1].val.f32 = (float)(noise(&seed) % 300) - 150.0f;
        pcs_ents[2].val.f32 = 620.0f + (noise(&seed) % 8) - 4;
        pcs_ents[3].val.f32 = kw / 6.2f / 10.0f +
                              (float)(noise(&seed) % 30) / 10.0f;
        pcs_ents[4].val.f32 = 820.0f + (float)(noise(&seed) % 6) - 3;
        pcs_ents[5].val.f32 = (float)(noise(&seed) % 40) + 800;
        pcs_ents[6].val.f32 = 42.0f + (float)(noise(&seed) % 300) / 100;
        pcs_ents[7].val.f32 = 49.99f + (noise(&seed) % 5) / 100.0f;
        pcs_ents[8].val.u16 = 3;                       /* running */
        pcs_ents[9].val.u32 = (noise(&seed) % 200 == 0) ? 0x2u : 0;
        for (unsigned j = 0; j < 10; ++j) pcs_ents[j].ts = tick;
        noise(&seed); noise(&seed);                    /* 保持 seed 独立演变 */
    }
    mt_ents[0].val.f32 = kw;
    mt_ents[1].val.f32 = 120.0f;
    mt_ents[2].val.f32 = 49.99f + (float)(tick % 4) / 1000;
    mt_ents[3].val.f32 = 0.982f;
    for (unsigned j = 4; j < 7; ++j) mt_ents[j].val.u16 = 10210 + (tick % 9);
    for (unsigned j = 7; j < 16; ++j) mt_ents[j].val.f32 = kw / (float)j;
    for (unsigned j = 0; j < 16; ++j) mt_ents[j].ts = tick;

    double soc_sum = 0;
    for (unsigned c = 0; c < CLUSTERS; ++c)
        soc_sum += (double)cst[c].pack_soc[0] / 10.0;
    ems_ents[0].val.f32 = (float)(soc_sum / CLUSTERS);   /* 全站 SOC ‰ */
    ems_ents[1].val.f32 = (float)kw;                     /* 全站功率 kW */
    ems_ents[2].val.i16 = (int16_t)(25 + fabs(kw) / 3000.0);
    ems_ents[3].val.i32 = kw > 0 ? 2 : kw < 0 ? 1 : 0;   /* 充/放/停 */
    for (unsigned j = 0; j < 4; ++j) ems_ents[j].ts = tick;
}

/* ---- 读侧线程 ---- */

typedef struct {
    sdbus_poll_ent_t ents[N_DOMAINS];
    sdbus_sub_t sub;
    uint8_t *hot_val;
    size_t hot_cap;
    uint32_t sample_no;
} scada_ctx_t;

static void *scada_thread(void *arg)
{
    scada_ctx_t *ctx = arg;
    uint64_t seen = 0;
    for (;;) {
        pthread_mutex_lock(&tick_mu);
        while (!atomic_load(&stop_flag) && go_seq == seen)
            pthread_cond_wait(&go_cv, &tick_mu);
        if (atomic_load(&stop_flag) && go_seq == seen) {
            pthread_mutex_unlock(&tick_mu);
            break;
        }
        seen = go_seq;
        pthread_mutex_unlock(&tick_mu);

        ++ctx->sample_no;
        int sample = (ctx->sample_no % SAMPLE_EVERY == 0) &&
                     ctx->sample_no > WARMUP;
        uint64_t before = sample ? now_ns() : 0;

        sdbus_poll_meta_t meta;
        sdbus_status_t rc = sdbus_poll_copy(bus, &ctx->sub, ctx->ents,
                                            N_DOMAINS, &meta);
        check(rc == SDBUS_OK, "poll_copy");
        if (meta.delivered) ++polls_delivered; else ++polls_missed;
        if (sample) record(&poll_t, now_ns() - before);

        /* EMS 热点读（SCADA 总览页）：32 次/拍 */
        if (sample) {
            uint64_t hb = now_ns();
            sdbus_read_req_t req = {
                .value_buf = ctx->hot_val, .value_cap = ctx->hot_cap };
            for (int r = 0; r < 32; ++r) {
                rc = sdbus_read(bus, ems_dom, &req, NULL);
                check(rc == SDBUS_OK, "hot read");
                ++hot_ops;
            }
            hot_reads += 32;
            record(&hot_t, (now_ns() - hb) / 32);
        }

        uint64_t seq = meta.version.seq;
        pthread_mutex_lock(&tick_mu);
        scada_done = seq;
        pthread_cond_signal(&done_cv);
        pthread_mutex_unlock(&tick_mu);
    }
    return NULL;
}

typedef struct {
    void *val;
    uint32_t *ts;
    uint8_t *qual;
    size_t val_cap;
    uint32_t sample_no;
} scan_ctx_t;

static void *scan_thread(void *arg)
{
    scan_ctx_t *ctx = arg;
    uint64_t seen = 0;
    for (;;) {
        pthread_mutex_lock(&tick_mu);
        while (!atomic_load(&stop_flag) && go_seq == seen)
            pthread_cond_wait(&go_cv, &tick_mu);
        if (atomic_load(&stop_flag) && go_seq == seen) {
            pthread_mutex_unlock(&tick_mu);
            break;
        }
        seen = go_seq;
        pthread_mutex_unlock(&tick_mu);

        ++ctx->sample_no;
        int sample = (ctx->sample_no % SAMPLE_EVERY == 0) &&
                     ctx->sample_no > WARMUP;
        uint64_t before = sample ? now_ns() : 0;
        uint64_t seq = 0;

        for (unsigned c = 0; c < CLUSTERS; ++c) {
            sdbus_read_meta_t meta;
            sdbus_read_req_t req = {
                .value_buf = ctx->val, .value_cap = ctx->val_cap,
                .ts_buf = ctx->ts, .ts_cap = CELLS,
                .quality_buf = ctx->qual, .quality_cap = CELLS };
            sdbus_status_t rc = sdbus_read(bus, clu[c], &req, &meta);
            check(rc == SDBUS_OK, "scan read");
            seq = meta.version.seq;
            const uint16_t *v = ctx->val;
            for (unsigned k = 0; k < CELLS; ++k) {
                if (v[k] > VOLT_HI || v[k] < VOLT_LO ||
                    ctx->qual[k] < QUAL_BAD) {
                    ++warn_cells;
                    uint32_t mark = atomic_load(&cur_mark);
                    if (mark && mark != atomic_load(&last_seen_mark)) {
                        atomic_store(&last_seen_mark, mark);
                        atomic_fetch_add(&scan_found, 1);
                    }
                }
            }
        }
        ++scan_n;
        if (sample) record(&scan_t, now_ns() - before);

        pthread_mutex_lock(&tick_mu);
        scan_done = seq;
        pthread_cond_signal(&done_cv);
        pthread_mutex_unlock(&tick_mu);
    }
    return NULL;
}

/* ---- 报告 ---- */
static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void rep(const char *name, samples_t *s, int every)
{
    if (!s->n) { printf("%-16s (无采样)\n", name); return; }
    qsort(s->v, s->n, sizeof(uint64_t), cmp_u64);
    size_t p50 = (s->n * 50 + 99) / 100 - 1;
    size_t p99 = (s->n * 99 + 99) / 100 - 1;
    double avg = 0;
    for (size_t i = 0; i < s->n; ++i) avg += (double)s->v[i];
    avg /= (double)s->n;
    printf("%-16s n=%6zu p50=%9" PRIu64 " p99=%9" PRIu64 " max=%9" PRIu64
           " avg=%9.0f ns(每 %d 拍采样)\n",
           name, s->n, s->v[p50], s->v[p99], s->v[s->n - 1], avg, every);
}

int main(int argc, char **argv)
{
    uint32_t ticks = argc > 1 ? (uint32_t)strtoul(argv[1], NULL, 10) : 4000;
    check(ticks > WARMUP + SAMPLE_EVERY * 2, "ticks too few");
    check(ticks - WARMUP <= MAX_SAMPLES, "ticks too many");
    int err = setvbuf(stdout, NULL, _IOLBF, 0);
    (void)err;

    /* 点名表（注册指针被拷入，同一表可跨域复用） */
    static char clu_nm[NP_CLU][8], pcs_nm[NP_PCS][8];
    static char mt_nm[NP_METER][8], ems_nm[NP_EMS][8];
    static const char *pk_suf[7] = { "soc", "voc", "cur", "tmp",
                                     "cyc", "alr", "bal" };
    static const char *pk_clu[8] = { "c_soc", "c_soh", "c_voc", "c_cur",
                                     "c_tmp", "c_st", "c_alr", "c_bal" };
    for (unsigned i = 0; i < CELLS; ++i)
        snprintf(clu_nm[i], 8, "cv%02u", i);
    for (unsigned i = 0; i < CELLS; ++i)
        snprintf(clu_nm[CELLS + i], 8, "ct%02u", i);
    for (unsigned j = 0; j < 7; ++j)
        for (unsigned p = 0; p < PACKS; ++p)
            snprintf(clu_nm[NP_CELL + j * PACKS + p], 8, "p%u_%s", p,
                     pk_suf[j]);
    for (unsigned j = 0; j < 8; ++j)
        snprintf(clu_nm[NP_CELL + NP_PACK + j], 8, "%s", pk_clu[j]);
    static const char *pcs_nm0[10] = { "p_act", "p_rea", "ac_v", "ac_i",
                                       "dc_v", "dc_i", "t_ig", "ac_f",
                                       "state", "alrm" };
    for (unsigned i = 0; i < NP_PCS; ++i) {
        if (i < 10) snprintf(pcs_nm[i], 8, "%s", pcs_nm0[i]);
        else snprintf(pcs_nm[i], 8, "x%02u", i);
    }
    for (unsigned i = 0; i < NP_METER; ++i) snprintf(mt_nm[i], 8, "mts%02u", i);
    for (unsigned i = 0; i < NP_EMS; ++i) snprintf(ems_nm[i], 8, "ems%02u", i);

    /* 1. 构建：域 + 点注册 */
    bus = sdbus_create(&(sdbus_config_t){ .pool_n = 6 });
    check(bus != NULL, "sdbus_create");
    char name[16];
    build_cluster_template();   /* 先建模板，注册点表需要类型信息 */
    for (unsigned c = 0; c < CLUSTERS; ++c) {
        snprintf(name, sizeof name, "clu%03u", c);
        clu[c] = sdbus_register_domain(bus,
            &(sdbus_domain_desc_t){ .name = name });
        check(clu[c] != NULL, "register clu");
        static sdbus_point_desc_t pts[NP_CLU];
        for (uint32_t i = 0; i < NP_CLU; ++i)
            pts[i] = (sdbus_point_desc_t){
                .name = clu_nm[i], .type = clu_ents[i].type };
        check(sdbus_register_points(bus, clu[c], pts, NP_CLU) == SDBUS_OK,
              "register points");
    }
    for (unsigned k = 0; k < N_PCS; ++k) {
        snprintf(name, sizeof name, "pcs%02u", k);
        pcs[k] = sdbus_register_domain(bus,
            &(sdbus_domain_desc_t){ .name = name });
        check(pcs[k] != NULL, "register pcs");
        static sdbus_point_desc_t pts[NP_PCS];
        for (unsigned i = 0; i < NP_PCS; ++i)
            pts[i] = (sdbus_point_desc_t){ .name = pcs_nm[i] };
        for (unsigned i = 0; i < NP_PCS; ++i)
            pts[i].type = i == 8 ? SDBUS_T_U16 :
                          i == 9 ? SDBUS_T_U32 : SDBUS_T_F32;
        check(sdbus_register_points(bus, pcs[k], pts, NP_PCS) == SDBUS_OK,
              "register pcs points");
    }
    meter_dom = sdbus_register_domain(bus,
        &(sdbus_domain_desc_t){ .name = "meter" });
    ems_dom = sdbus_register_domain(bus,
        &(sdbus_domain_desc_t){ .name = "ems" });
    static sdbus_point_desc_t mt_pts[NP_METER], ems_pts[NP_EMS];
    for (unsigned i = 0; i < NP_METER; ++i)
        mt_pts[i] = (sdbus_point_desc_t){
            .name = mt_nm[i],
            .type = i < 4 ? SDBUS_T_F32 :
                    i < 7 ? SDBUS_T_U16 :
                    (i >= 26 && i < 30) ? SDBUS_T_F64 : SDBUS_T_F32 };
    for (unsigned i = 0; i < NP_EMS; ++i)
        ems_pts[i] = (sdbus_point_desc_t){
            .name = ems_nm[i],
            .type = i == 5 ? SDBUS_T_I16 :
                    (i >= 6 && i < 10) ? SDBUS_T_U32 :
                    i == 10 ? SDBUS_T_I32 : SDBUS_T_F32 };
    check(meter_dom && ems_dom, "register aux");
    check(sdbus_register_points(bus, meter_dom, mt_pts, NP_METER) == SDBUS_OK &&
          sdbus_register_points(bus, ems_dom, ems_pts, NP_EMS) == SDBUS_OK,
          "register aux points");

    check(sdbus_freeze(bus) == SDBUS_OK, "freeze");

    /* 内存足迹：单版本数据 + ×pool */
    double ver_bytes = 0, dom_meta = 0;
    for (uint32_t d = 0; d < sdbus_domain_count(bus); ++d) {
        sdbus_domain_t dom = sdbus_domain_at(bus, d);
        ver_bytes += (double)sdbus_domain_value_size(bus, dom);
        dom_meta += (double)sdbus_domain_meta_size(bus, dom);
    }
    printf("== ESS 实时缓存 sdbus 单实例模拟 ==\n");
    printf("域=%u 簇=%u cell=%u 测点=%.0f\n",
           sdbus_domain_count(bus), CLUSTERS, CLUSTERS * CELLS,
           (double)CLUSTERS * NP_CLU + N_PCS * NP_PCS + NP_METER + NP_EMS);
    printf("单版本数据: value=%.0f KiB meta=%.0f KiB 合计 %.1f KiB; "
           "pool_n=6 → 约 %.2f MiB\n",
           ver_bytes / 1024, dom_meta / 1024,
           (ver_bytes + dom_meta) / 1024,
           (ver_bytes + dom_meta) * 6 / 1048576);

    build_cluster_template();
    init_states();
    build_aux_templates();

    /* 种子写：freeze 后每域写一版并 commit（seq=0 全零版本之后） */
    evolve_clusters(1);
    evolve_aux(1);
    check(sdbus_domain_value_size(bus, clu[0]) == CLU_FRAME_BYTES,
          "clu packed frame layout");          /* 状态即帧：防控件序漂移 */
    for (unsigned c = 0; c < CLUSTERS; ++c)
        check(sdbus_replace_packed(bus, clu[c], &cst[c].cell_v,
                                   CLU_FRAME_BYTES, 1, 255) == SDBUS_OK,
              "seed clu");
    for (unsigned k = 0; k < N_PCS; ++k)
        check(sdbus_write_frame(bus, pcs[k], pcs_ents, 10) == SDBUS_OK, "seed pcs");
    check(sdbus_write_frame(bus, meter_dom, mt_ents, 16) == SDBUS_OK, "seed meter");
    check(sdbus_write_frame(bus, ems_dom, ems_ents, 4) == SDBUS_OK, "seed ems");
    check(sdbus_commit(bus) == SDBUS_OK, "seed commit");

    /* 2. 读侧准备 */
    static scada_ctx_t scada;
    static uint8_t interest[N_DOMAINS];
    memset(interest, 1, sizeof interest);
    check(sdbus_sub_init(bus, &scada.sub, interest,
                         SDBUS_SUB_UPDATES, 0) == SDBUS_OK, "sub_init");
    for (unsigned d = 0; d < N_DOMAINS; ++d) {
        sdbus_domain_t dom = sdbus_domain_at(bus, d);
        size_t cap = sdbus_domain_value_size(bus, dom);
        uint32_t np = sdbus_domain_points(bus, dom);
        scada.ents[d] = (sdbus_poll_ent_t){ .dom = dom };
        scada.ents[d].req.value_buf = malloc(cap);
        scada.ents[d].req.value_cap = cap;
        scada.ents[d].req.ts_buf = malloc(np * sizeof(uint32_t));
        scada.ents[d].req.ts_cap = np;
        scada.ents[d].req.quality_buf = malloc(np);
        scada.ents[d].req.quality_cap = np;
        check(scada.ents[d].req.value_buf && scada.ents[d].req.ts_buf &&
              scada.ents[d].req.quality_buf, "scada buffers");
    }
    scada.hot_cap = sdbus_domain_value_size(bus, ems_dom);
    scada.hot_val = malloc(scada.hot_cap);
    check(scada.hot_val != NULL, "hot buffer");

    size_t clu_cap = sdbus_domain_value_size(bus, clu[0]);
    static scan_ctx_t scanner;
    scanner.val_cap = clu_cap;
    scanner.val = malloc(clu_cap);
    scanner.ts = malloc(NP_CLU * sizeof(uint32_t));
    scanner.qual = malloc(NP_CLU);
    check(scanner.val && scanner.ts && scanner.qual, "scan buffers");

    pthread_t th_scada, th_scan;
    check(pthread_create(&th_scada, NULL, scada_thread, &scada) == 0,
          "spawn scada");
    check(pthread_create(&th_scan, NULL, scan_thread, &scanner) == 0,
          "spawn scan");

    /* 3. 数据面：每拍全量帧 + commit + 拍内握手 */
    printf("运行 %u 拍（全速背靠背）……\n", ticks);
    for (uint32_t t = 1; t <= ticks; ++t) {
        uint64_t t0 = now_ns();
        evolve_clusters(t);
        evolve_aux(t);

        uint64_t before = (t % SAMPLE_EVERY == 0 && t > WARMUP) ? now_ns() : 0;
        for (unsigned c = 0; c < CLUSTERS; ++c)
            check(sdbus_replace_packed(bus, clu[c], &cst[c].cell_v,
                                       CLU_FRAME_BYTES, t, 255) == SDBUS_OK,
                  "write clu");
        if (fault_tick == t) {   /* 坏点：值已随帧入，单点覆盖 quality=2 */
            sdbus_wr_ent_t fe = {
                .index = fault_k, .type = SDBUS_T_U16,
                .val.u16 = cst[fault_c].cell_v[fault_k],
                .ts = t, .quality = 2 };
            check(sdbus_write_frame(bus, clu[fault_c], &fe, 1) == SDBUS_OK,
                  "fault inject");
        }
        for (unsigned k = 0; k < N_PCS; ++k)
            check(sdbus_write_frame(bus, pcs[k], pcs_ents, 10) == SDBUS_OK,
                  "write pcs");
        check(sdbus_write_frame(bus, meter_dom, mt_ents, 16) == SDBUS_OK,
              "write meter");
        check(sdbus_write_frame(bus, ems_dom, ems_ents, 4) == SDBUS_OK,
              "write ems");
        if (before) record(&write_t, now_ns() - before);

        before = (t % SAMPLE_EVERY == 0 && t > WARMUP) ? now_ns() : 0;
        sdbus_status_t rc;
        do {
            rc = sdbus_commit(bus);
            if (rc == SDBUS_E_BUSY) { ++busy_commits; usleep(50); }
        } while (rc == SDBUS_E_BUSY);
        check(rc == SDBUS_OK, "commit");
        if (before) record(&commit_t, now_ns() - before);
        ++commits;

        /* 拍级握手等待读侧流水线完成 */
        pthread_mutex_lock(&tick_mu);
        uint64_t gs = ++go_seq;
        pthread_cond_broadcast(&go_cv);
        while (scada_done < gs || scan_done < gs)
            pthread_cond_wait(&done_cv, &tick_mu);
        pthread_mutex_unlock(&tick_mu);

        uint64_t t1 = now_ns();
        if (t > WARMUP) record(&tick_t, t1 - t0);
        /* usleep(0) — 全速背靠背 */
    }
    printf("停止，回收线程……\n");
    atomic_store(&stop_flag, true);
    pthread_mutex_lock(&tick_mu);
    pthread_cond_broadcast(&go_cv);
    pthread_mutex_unlock(&tick_mu);
    pthread_join(th_scada, NULL);
    pthread_join(th_scan, NULL);

    /* 4. 结果 */
    uint32_t meas_n = ticks - WARMUP;
    double sum_ns = 0;
    for (size_t i = 0; i < tick_t.n; ++i) sum_ns += (double)tick_t.v[i];
    printf("\n== 结果（%u 拍测量） ==\n", meas_n);
    printf("拍速率          %.1f 拍/s（背靠背极限）；100ms 采集周期占空比 "
           "= %.2f%%\n",
           sum_ns > 0 ? (double)meas_n * NS_PER_SEC / sum_ns : 0.0,
           sum_ns > 0 ? 100.0 * sum_ns / ((double)meas_n * 1e8) : 0.0);
    printf("commit 次数   总=%" PRIu64 " E_BUSY 重试=%" PRIu64 "\n",
           commits, busy_commits);
    printf("SCADA 全量交付: delivered=%" PRIu64 " missed=%" PRIu64
           "（pending 未到期）\n",
           polls_delivered, polls_missed);
    printf("告警扫描      全网 %u 簇 × %u cell/次；扫描=%" PRIu64
           " 次, 累计命中越限/坏质=%" PRIu64 "\n",
           CLUSTERS, CELLS, scan_n, warn_cells);
    printf("坏点注入      injected=%u, 扫描端确认=%u（逐事件去重）\n",
           atomic_load(&injected), atomic_load(&scan_found));
    printf("EMS 热点读    整域读 %" PRIu64 " 次\n", hot_ops);
    printf("\n延迟分布（纳秒）\n");
    rep("tick 全拍", &tick_t, SAMPLE_EVERY);
    rep("write 帧", &write_t, SAMPLE_EVERY);
    rep("commit", &commit_t, SAMPLE_EVERY);
    rep("SCADA 交付", &poll_t, SAMPLE_EVERY);
    rep("告警扫描", &scan_t, SAMPLE_EVERY);
    rep("热点读均", &hot_t, SAMPLE_EVERY);

    for (unsigned d = 0; d < N_DOMAINS; ++d) {
        free(scada.ents[d].req.value_buf);
        free(scada.ents[d].req.ts_buf);
        free(scada.ents[d].req.quality_buf);
    }
    free(scada.hot_val);
    free(scanner.val); free(scanner.ts); free(scanner.qual);
    sdbus_deactivate(bus);
    sdbus_destroy(bus);
    return 0;
}
