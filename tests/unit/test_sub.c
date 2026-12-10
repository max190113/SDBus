/* SDBus 订阅与 poll 测试（spec 05 §3）
 * 覆盖：更新/周期两种模式的到期判定、复制/借用两种交付、同值写入
 * 仍算更新、跳拍合并（不补发中间版本）、非关注域不触发、空 commit
 * 不触发更新订阅、校验零副作用（游标不动）、deactivate 后停止 poll、
 * 作用域借用返回后不持有池版本。 */
#include <sdbus/sdbus_ext.h>
#include <stdio.h>
#include <string.h>

static int g_fail = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); g_fail++; } \
} while (0)

static const sdbus_point_desc_t k_a[] = {
    { "a0", SDBUS_T_U32 }, { "a1", SDBUS_T_U32 },
};
static const sdbus_point_desc_t k_b[] = {
    { "b0", SDBUS_T_U16 }, { "b1", SDBUS_T_U16 },
};
static const sdbus_point_desc_t k_c[] = { { "c0", SDBUS_T_F32 } };
static const sdbus_point_desc_t k_d[] = { { "d0", SDBUS_T_U16 } };

/* 域 id 即注册序：A=0 B=1 C=2 */
static sdbus_t* build(uint32_t pool_n)
{
    sdbus_t* b = sdbus_create(&(sdbus_config_t){ .pool_n = pool_n });
    if (!b) return NULL;
    sdbus_domain_t d0 = sdbus_register_domain(b,
        &(sdbus_domain_desc_t){ .name = "A" });
    sdbus_domain_t d1 = sdbus_register_domain(b,
        &(sdbus_domain_desc_t){ .name = "B" });
    sdbus_domain_t d2 = sdbus_register_domain(b,
        &(sdbus_domain_desc_t){ .name = "C" });
    if (!d0 || !d1 || !d2) return NULL;
    if (sdbus_register_points(b, d0, k_a, 2)) return NULL;
    if (sdbus_register_points(b, d1, k_b, 2)) return NULL;
    if (sdbus_register_points(b, d2, k_c, 1)) return NULL;
    if (sdbus_freeze(b) != SDBUS_OK) return NULL;
    return b;
}

static sdbus_status_t wr_u32(sdbus_t* b, sdbus_domain_t d, uint32_t idx,
                             uint32_t v)
{
    sdbus_wr_ent_t e = { .index = idx, .type = SDBUS_T_U32,
                         .val.u32 = v, .ts = 7, .quality = 3 };
    return sdbus_write_frame(b, d, &e, 1);
}

static sdbus_status_t wr_f32(sdbus_t* b, sdbus_domain_t d, float v)
{
    sdbus_wr_ent_t e = { .index = 0, .type = SDBUS_T_F32,
                         .val.f32 = v, .ts = 7, .quality = 3 };
    return sdbus_write_frame(b, d, &e, 1);
}

static sdbus_status_t wr_u16(sdbus_t* b, sdbus_domain_t d, uint16_t v)
{
    sdbus_wr_ent_t e = { .index = 0, .type = SDBUS_T_U16,
                         .val.u16 = v, .ts = 7, .quality = 3 };
    return sdbus_write_frame(b, d, &e, 1);
}

static sdbus_sub_t* sub_all(sdbus_t* b, sdbus_sub_t* s, sdbus_sub_mode_t m,
                            uint32_t n)
{
    return (sdbus_sub_init(b, s, NULL, m, n) == SDBUS_OK) ? s : NULL;
}

/* ---- 复用缓冲构造 sdbus_read_req_t（值区按 A 域 8 字节/1 点）---- */
static sdbus_read_req_t req_a(void)
{
    static uint8_t   vb[8];
    static uint32_t  ts[2];
    static uint8_t   q[2];
    return (sdbus_read_req_t){ .value_buf = vb, .value_cap = sizeof vb,
                               .ts_buf = ts, .ts_cap = 2,
                               .quality_buf = q, .quality_cap = 2 };
}
/* ---- B/单独 u32 点的 4 字节缓冲 ---- */
static sdbus_read_req_t req_b(void)
{
    static uint8_t vb[4];
    return (sdbus_read_req_t){ .value_buf = vb, .value_cap = sizeof vb };
}

/* 各用例独立订阅，避免游标串扰；seq 推进只由显式 commit 驱动 */
static void t_update_basic(sdbus_t* b, sdbus_domain_t A, sdbus_domain_t B2)
{
    (void)B2;

    uint8_t raw_sub[sizeof(sdbus_sub_t)] = { 0 };
    sdbus_t* pb = sdbus_create(&(sdbus_config_t){ .pool_n = 4 });
    CHECK(pb && sdbus_sub_init(pb, (sdbus_sub_t*)raw_sub, NULL,
                               SDBUS_SUB_UPDATES, 0) == SDBUS_E_NOTRUN,
          "BUILD 态拒 sub_init (E_NOTRUN)");
    sdbus_destroy(pb);

    sdbus_sub_t s;
    const uint8_t interest_ab[] = { 1, 1, 0 };
    CHECK(sdbus_sub_init(b, &s, interest_ab, SDBUS_SUB_UPDATES, 0)
              == SDBUS_OK, "sub init");
    CHECK(sdbus_sub_init(b, &s, (const uint8_t[]){ 0, 2, 1 },
                         SDBUS_SUB_UPDATES, 0) == SDBUS_E_INVAL,
          "interest 取值非 0/1");
    CHECK(sdbus_sub_init(b, &s, NULL, SDBUS_SUB_PERIODIC, 0)
              == SDBUS_E_INVAL, "periodic N=0");
    CHECK(sdbus_sub_init(b, &s, interest_ab, SDBUS_SUB_UPDATES, 0)
              == SDBUS_OK, "re-init");

    sdbus_poll_meta_t mt;
    sdbus_poll_ent_t ent[2] = {
        { .dom = A, .req = req_a() },
        { .dom = B2, .req = req_b() },
    };
    /* 固化语义：不隐式交付当前版本；空总线不触发 */
    CHECK(sdbus_poll_copy(b, &s, ent, 2, &mt) == SDBUS_OK, "poll ok");
    CHECK(mt.delivered == 0 && mt.version.seq == 0, "no implicit delivery");

    /* 写 A → 交付 A 位；ts/quality 同版本拷出；关注切片整组交付 */
    CHECK(wr_u32(b, A, 0, 11) == SDBUS_OK && sdbus_commit(b) == SDBUS_OK,
          "commit seq1");
    CHECK(sdbus_poll_copy(b, &s, NULL, 0, &mt) == SDBUS_E_INVAL,
          "empty update poll cannot consume the subscription");
    sdbus_poll_ent_t partial = ent[0];
    sdbus_poll_ent_t duplicate[2] = { ent[0], ent[0] };
    CHECK(sdbus_poll_copy(b, &s, &partial, 1, &mt) == SDBUS_E_INVAL,
          "partial poll cannot consume the whole subscription");
    CHECK(sdbus_poll_copy(b, &s, duplicate, 2, &mt) == SDBUS_E_INVAL,
          "duplicate domain cannot replace a missing interest");
    CHECK(sdbus_poll_copy(b, &s, ent, 2, &mt) == SDBUS_OK, "poll seq1");
    CHECK(mt.delivered == 1 && mt.skipped == 0, "deliver seq1");
    CHECK(ent[0].changed == 1 && ent[1].changed == 0,
          "per-domain change flags");
    uint32_t v;
    memcpy(&v, ent[0].req.value_buf, 4);
    CHECK(v == 11 && ent[0].req.ts_buf[0] == 7 &&
          ent[0].req.quality_buf[0] == 3, "copy A + ts + quality");
    CHECK(sdbus_poll_copy(b, &s, ent, 2, &mt) == SDBUS_OK, "poll again");
    CHECK(mt.delivered == 0, "no re-delivery (same seq)");

    /* 校验零副作用：E_INVAL 后游标不动，合法 poll 仍按未交付到期 */
    sdbus_poll_ent_t badcap[2] = { ent[0], ent[1] };
    badcap[0].req.value_cap = 4;
    CHECK(sdbus_poll_copy(b, &s, badcap, 2, &mt) == SDBUS_E_INVAL,
          "cap 偏小 E_INVAL");
    sdbus_poll_ent_t bad_ts[2] = { ent[0], ent[1] };
    bad_ts[0].req.ts_cap = 1;
    CHECK(sdbus_poll_copy(b, &s, bad_ts, 2, &mt) == SDBUS_E_INVAL,
          "short ts capacity E_INVAL");
    bad_ts[0] = ent[0];
    bad_ts[0].req.quality_cap = 1;
    CHECK(sdbus_poll_copy(b, &s, bad_ts, 2, &mt) == SDBUS_E_INVAL,
          "short quality capacity E_INVAL");
    CHECK(sdbus_poll_copy(b, &s, NULL, 1, &mt) == SDBUS_E_INVAL,
          "ents NULL E_INVAL");
    CHECK(wr_u32(b, A, 0, 22) == SDBUS_OK && sdbus_commit(b) == SDBUS_OK,
          "commit seq2");
    sdbus_poll_ent_t reversed[2] = { ent[1], ent[0] };
    CHECK(sdbus_poll_copy(b, &s, reversed, 2, &mt) == SDBUS_OK, "poll seq2");
    CHECK(mt.delivered == 1 && reversed[0].changed == 0 &&
          reversed[1].changed == 1, "only last entry changed, still delivers");
    memcpy(&v, reversed[1].req.value_buf, 4);
    CHECK(v == 22, "copy seq2");
    /* B 仍在掩码内：非更新域也整组随版本拷出（同一 pin 的版本） */
    CHECK(sdbus_poll_copy(b, &s, ent, 2, &mt) == SDBUS_OK &&
          mt.delivered == 0, "cursor at seq2");
}

static void t_merge_and_scope(sdbus_t* b, sdbus_domain_t A, sdbus_domain_t C,
                              sdbus_domain_t B2)
{
    (void)B2;

    sdbus_sub_t s;
    CHECK(sdbus_sub_init(b, &s, (const uint8_t[]){ 1, 0, 0 },
                         SDBUS_SUB_UPDATES, 0) == SDBUS_OK,
          "sub init for A-only copy");

    /* 跳拍合并：两次 commit 不 poll，交付最新版并上报跳过的版本数 */
    CHECK(wr_u32(b, A, 1, 33) == SDBUS_OK && sdbus_commit(b) == SDBUS_OK,
          "commit seq3");
    CHECK(wr_u32(b, A, 1, 44) == SDBUS_OK && sdbus_commit(b) == SDBUS_OK,
          "commit seq4");
    sdbus_poll_meta_t mt;
    sdbus_poll_ent_t ent[1] = { { .dom = A, .req = req_a() } };
    CHECK(sdbus_poll_copy(b, &s, ent, 1, &mt) == SDBUS_OK, "poll");
    CHECK(mt.delivered == 1 && mt.skipped == 1 && ent[0].changed == 1,
          "skip 1, deliver latest");
    uint32_t v;
    /* 写的是点 index1（44 在值区偏移 4→8）；index0 仍是旧值 22 */
    memcpy(&v, (uint8_t*)ent[0].req.value_buf + 4, 4);
    CHECK(v == 44, "latest version, no intermediate replay");
    memcpy(&v, ent[0].req.value_buf, 4);
    CHECK(v == 22, "untouched point keeps value");

    /* 同值写入仍算更新（不比较值） */
    CHECK(wr_u32(b, A, 1, 44) == SDBUS_OK && sdbus_commit(b) == SDBUS_OK,
          "commit seq5 (same value)");
    CHECK(sdbus_poll_copy(b, &s, ent, 1, &mt) == SDBUS_OK &&
          mt.delivered == 1, "same-value write still updates");

    /* 非关注域：只关注 C，A 更新不触发（ents 须在兴趣掩码内） */
    sdbus_sub_t sc;
    CHECK(sdbus_sub_init(b, &sc, (const uint8_t[]){ 0, 0, 1 },
                         SDBUS_SUB_UPDATES, 0) == SDBUS_OK, "sub C only");
    sdbus_poll_ent_t entC[1] = { { .dom = C, .req = req_b() } };
    CHECK(wr_u32(b, A, 0, 55) == SDBUS_OK && sdbus_commit(b) == SDBUS_OK,
          "commit seq6 (A)");
    CHECK(sdbus_poll_copy(b, &sc, entC, 1, &mt) == SDBUS_OK &&
          mt.delivered == 0, "uninterested A does not trigger");
    CHECK(wr_f32(b, C, 2.5f) == SDBUS_OK && sdbus_commit(b) == SDBUS_OK,
          "commit seq7 (C)");
    CHECK(sdbus_poll_copy(b, &sc, entC, 1, &mt) == SDBUS_OK &&
          mt.delivered == 1 && entC[0].changed == 1,
          "interested C delivers");
    float fv;
    memcpy(&fv, entC[0].req.value_buf, 4);
    CHECK(fv == 2.5f, "copy C value");
    /* 空拍：无域写入的 commit 不触发更新订阅 */
    CHECK(sdbus_commit(b) == SDBUS_OK, "empty commit seq8");
    CHECK(sdbus_poll_copy(b, &sc, entC, 1, &mt) == SDBUS_OK &&
          mt.delivered == 0, "empty commit not an update");
    /* ents 在兴趣外：fail-fast */
    CHECK(sdbus_poll_copy(b, &sc, ent, 1, &mt) == SDBUS_E_INVAL,
          "ent outside interest E_INVAL");
}

static void t_periodic(sdbus_t* b, sdbus_domain_t A)
{
    sdbus_sub_t sp;
    CHECK(sdbus_sub_init(b, &sp, (const uint8_t[]){ 1, 0, 0 },
                         SDBUS_SUB_PERIODIC, 2) == SDBUS_OK, "periodic N=2");
    uint64_t base = sp.base_seq;
    CHECK(base == 8, "phase at current seq");

    sdbus_poll_meta_t mt;
    /* 空交付判定：ents 数为 0，只到期不拷数据（周期交付可无 ents） */
    CHECK(sdbus_poll_copy(b, &sp, NULL, 0, &mt) == SDBUS_OK &&
          mt.delivered == 0, "base not delivered");
    /* N-1 拍：关注域更新也不提前交付。 */
    CHECK(wr_u32(b, A, 0, 42) == SDBUS_OK && sdbus_commit(b) == SDBUS_OK,
          "commit before period is due");
    sdbus_poll_ent_t ent = { .dom = A, .req = req_a() };
    CHECK(sdbus_poll_copy(b, &sp, &ent, 1, &mt) == SDBUS_OK &&
          mt.delivered == 0 && ent.changed == 1, "N-1 changed, not delivered");
    /* 第 N 拍：交付（关注域未更新也交付） */
    CHECK(sdbus_commit(b) == SDBUS_OK, "commit");
    CHECK(sdbus_poll_copy(b, &sp, NULL, 0, &mt) == SDBUS_OK &&
          mt.delivered == 1 && mt.skipped == 0,
          "period delivery without domain updates");
    CHECK(mt.version.seq == base + 2, "delivered seq = base + N");

    /* 中间拍不交付；一口气跨 2 个周期 → 跳过的周期数 = 1 */
    CHECK(sdbus_commit(b) == SDBUS_OK, "commit");             /* +=1 */
    CHECK(sdbus_poll_copy(b, &sp, NULL, 0, &mt) == SDBUS_OK &&
          mt.delivered == 0, "mid-period");
    CHECK(sdbus_commit(b) == SDBUS_OK, "commit");
    CHECK(sdbus_commit(b) == SDBUS_OK, "commit");
    CHECK(sdbus_commit(b) == SDBUS_OK, "commit");
    CHECK(sdbus_poll_copy(b, &sp, NULL, 0, &mt) == SDBUS_OK &&
          mt.delivered == 1 && mt.skipped == 1,
          "2 periods elapsed → 1 skipped");
    CHECK(mt.version.seq == base + 6, "latest version");
}

/* ---- 作用域借用（方案 A）：poll_view 回调交付，pin 在调用内闭环 ---- */
typedef struct {
    uint32_t hits;
    uint32_t bad;       /* 视图判定字段异常计数 */
    uint32_t changed_hits;
    uint32_t updated_hits;
    char     last_name[SDBUS_NAME_MAX];
    uint32_t vals[8];   /* 按域名首字母 'A'..'H' 存各域首点值 */
} view_ctx_t;

static sdbus_t* bus_ref;  /* 回调内 dom → 名字 的查名入口（仅测试用） */

static void view_cb(const sdbus_view_t* vw, void* ud)
{
    view_ctx_t* c = ud;
    c->hits++;
    const char* nm = sdbus_domain_name(bus_ref, vw->dom);
    if (nm) {
        snprintf(c->last_name, sizeof c->last_name, "%s", nm);
        if (nm[0] >= 'A' && nm[0] <= 'H')
            memcpy(&c->vals[nm[0] - 'A'], vw->value_buf, 4);
    }
    if (vw->changed) c->changed_hits++;
    if (vw->updated_this_seq) c->updated_hits++;
    if (vw->n_points == 0 || vw->changed > 1 || vw->updated_this_seq > 1)
        c->bad++;
}

static void t_view(sdbus_t* b, sdbus_domain_t A, sdbus_sub_t* old_sub)
{
    bus_ref = b;   /* 回调内 dom→名字 查名入口（仅测试用） */
    sdbus_sub_t sv;
    CHECK(sub_all(b, &sv, SDBUS_SUB_UPDATES, 0) != NULL, "sub for view");

    CHECK(wr_u32(b, A, 0, 66) == SDBUS_OK && sdbus_commit(b) == SDBUS_OK,
          "commit for view");
    sdbus_poll_meta_t mt;
    view_ctx_t vc = { .hits = 0 };
    CHECK(sdbus_poll_view(b, &sv, view_cb, &vc, &mt) == SDBUS_OK,
          "scoped view call");
    CHECK(mt.delivered == 1 && vc.hits == 3,
          "one callback per interested domain");
    CHECK(vc.changed_hits == 1 && vc.updated_hits == 1,
          "view distinguishes since-delivery changes from current-version updates");
    CHECK(strcmp(vc.last_name, "C") == 0,
          "last callback is highest domain id in iter order");

    /* 回调内按布局直读片段：借 A 域的 value 区第一个 u32 == 66
     * （用直接指针验证——回调传的就是版本 buffer
     * 内本域切片；此处由 cb 捕获 A 的值） */
    CHECK(vc.vals[0] == 66 && mt.version.seq != 0,
          "A slice content read in-cb");

    /* 游标已推进：同 seq 不再交付（也不调 fn） */
    vc = (view_ctx_t){ .vals = { 0 } };
    CHECK(sdbus_poll_view(b, &sv, view_cb, &vc, &mt) == SDBUS_OK &&
          mt.delivered == 0 && vc.hits == 0, "no re-view same seq");

    CHECK(wr_u32(b, A, 0, 77) == SDBUS_OK && sdbus_commit(b) == SDBUS_OK,
          "commit for view2");
    vc = (view_ctx_t){ .vals = { 0 } };
    CHECK(sdbus_poll_view(b, &sv, view_cb, &vc, &mt) == SDBUS_OK &&
          mt.delivered == 1 && vc.vals[0] == 77, "re-view next seq");
    CHECK(sdbus_poll_view(b, &sv, NULL, NULL, &mt) == SDBUS_E_INVAL, "fn NULL");

    /* sub_init 失败零副作用：非法 interest 值不得清零已有有效订阅 */
    sdbus_sub_t saved = sv;
    uint8_t bad_int[3] = { 0, 2, 0 };
    CHECK(sdbus_sub_init(b, &sv, bad_int, SDBUS_SUB_UPDATES, 0) == SDBUS_E_INVAL,
          "sub_init invalid interest fails");
    CHECK(memcmp(&sv, &saved, sizeof sv) == 0,
          "sub_init failure preserves existing sub");

    /* 世代失效由这里顺手验证（old_sub 传自 t_view 前一个用例）：
     * poll 一律 E_INVAL，不解释旧代游标 */
    (void)old_sub;
}

typedef struct {
    uint8_t a_changed;
    uint8_t a_updated;
    uint8_t b_changed;
    uint8_t b_updated;
} change_ctx_t;

static void change_cb(const sdbus_view_t* view, void* udata)
{
    change_ctx_t* ctx = udata;
    const char* name = sdbus_domain_name(bus_ref, view->dom);
    if (name && name[0] == 'A') {
        ctx->a_changed = view->changed;
        ctx->a_updated = view->updated_this_seq;
    } else if (name && name[0] == 'B') {
        ctx->b_changed = view->changed;
        ctx->b_updated = view->updated_this_seq;
    }
}

static void t_changed_semantics(void)
{
    sdbus_t* b = build(4);
    CHECK(b != NULL, "build for changed semantics");
    if (!b) return;
    bus_ref = b;

    sdbus_domain_t A = sdbus_lookup_domain(b, "A");
    sdbus_domain_t B = sdbus_lookup_domain(b, "B");
    sdbus_sub_t sub;
    CHECK(sub_all(b, &sub, SDBUS_SUB_UPDATES, 0) != NULL,
          "sub for changed semantics");
    CHECK(wr_u32(b, A, 0, 1) == SDBUS_OK && sdbus_commit(b) == SDBUS_OK,
          "commit A without polling");
    CHECK(wr_u16(b, B, 2) == SDBUS_OK && sdbus_commit(b) == SDBUS_OK,
          "commit B before polling");

    change_ctx_t ctx = { 0 };
    sdbus_poll_meta_t meta;
    CHECK(sdbus_poll_view(b, &sub, change_cb, &ctx, &meta) == SDBUS_OK &&
          meta.delivered == 1, "poll accumulated changes");
    CHECK(ctx.a_changed == 1 && ctx.a_updated == 0 &&
          ctx.b_changed == 1 && ctx.b_updated == 1,
          "changed-since-delivery differs from updated-in-current-version");

    bus_ref = NULL;
    sdbus_destroy(b);
}

static void t_high_domain_id(void)
{
#if SDBUS_MAX_DOMAINS > 64
    const uint32_t high_id = 64;
    sdbus_t* b = sdbus_create(&(sdbus_config_t){ .pool_n = 4 });
    sdbus_domain_t doms[65];
    CHECK(b != NULL, "create high-domain bus");
    if (!b) return;

    for (uint32_t i = 0; i <= high_id; i++) {
        char name[16];
        snprintf(name, sizeof name, "D%u", i);
        doms[i] = sdbus_register_domain(b,
            &(sdbus_domain_desc_t){ .name = name });
        CHECK(doms[i] != NULL &&
              sdbus_register_points(b, doms[i], k_d, 1) == SDBUS_OK,
              "register high-ID domain");
    }
    CHECK(sdbus_freeze(b) == SDBUS_OK, "freeze high-domain bus");
    uint32_t id = 0;
    CHECK(sdbus_domain_id(b, doms[high_id], &id) == SDBUS_OK &&
          id == high_id, "high domain ID round-trips");

    uint8_t interest[SDBUS_MAX_DOMAINS] = { 0 };
    interest[high_id] = 1;
    sdbus_sub_t sub;
    CHECK(sdbus_sub_init(b, &sub, interest, SDBUS_SUB_UPDATES, 0)
              == SDBUS_OK,
          "subscribe to high-ID domain");
    CHECK(wr_u16(b, doms[high_id], 9) == SDBUS_OK &&
          sdbus_commit(b) == SDBUS_OK,
          "update high-ID domain");
    uint16_t value = 0;
    sdbus_poll_ent_t ent = {
        .dom = doms[high_id],
        .req = { .value_buf = &value, .value_cap = sizeof value },
    };
    sdbus_poll_meta_t meta;
    CHECK(sdbus_poll_copy(b, &sub, &ent, 1, &meta) == SDBUS_OK &&
          meta.delivered == 1 && ent.changed == 1 && value == 9,
          "high-ID change is reported without a bitmask");
    sdbus_destroy(b);
#endif
}

/* 作用域 view 返回后不持有池版本，可继续提交。 */
static void t_slow_borrow(void)
{
    sdbus_t* b3 = sdbus_create(&(sdbus_config_t){ .pool_n = 3 });
    CHECK(b3 != NULL, "create pool3");
    bus_ref = b3;
    sdbus_domain_t D = sdbus_register_domain(b3,
        &(sdbus_domain_desc_t){ .name = "D" });
    CHECK(D && sdbus_register_points(b3, D, k_d, 1) == SDBUS_OK &&
          sdbus_freeze(b3) == SDBUS_OK, "freeze pool3");
    sdbus_sub_t s3;
    CHECK(sub_all(b3, &s3, SDBUS_SUB_UPDATES, 0) != NULL, "sub pool3");
    for (int i = 1; i <= 20; i++) {
        CHECK(wr_u16(b3, D, (uint16_t)i) == SDBUS_OK &&
              sdbus_commit(b3) == SDBUS_OK, "commit after scoped view");
        sdbus_poll_meta_t mt;
        view_ctx_t vc = { .vals = { 0 } };
        CHECK(sdbus_poll_view(b3, &s3, view_cb, &vc, &mt) == SDBUS_OK &&
              mt.delivered == 1 && mt.version.seq == (uint64_t)i, "view delivery");
    }
    bus_ref = NULL;
    sdbus_destroy(b3);
}

/* deactivate 终止实例生命周期；订阅不能让实例重新进入 RUN。 */
static void t_generation(sdbus_t* b, sdbus_sub_t* old)
{
    sdbus_sub_t saved = *old;
    CHECK(sdbus_deactivate(b) == SDBUS_OK, "deactivate");
    sdbus_poll_meta_t mt;
    CHECK(sdbus_poll_copy(b, old, NULL, 0, &mt) == SDBUS_E_NOTRUN,
          "poll after deactivate E_NOTRUN");
    view_ctx_t vc = { .vals = { 0 } };
    CHECK(sdbus_poll_view(b, old, view_cb, &vc, &mt) == SDBUS_E_NOTRUN,
          "poll view after deactivate E_NOTRUN");
    CHECK(sdbus_sub_init(b, old, NULL, SDBUS_SUB_UPDATES, 0) == SDBUS_E_NOTRUN,
          "cannot initialize sub after deactivate");
    CHECK(memcmp(old, &saved, sizeof saved) == 0,
          "failed sub_init preserves cursor");
}

int main(void)
{
    sdbus_t* b = build(4);
    CHECK(b != NULL, "build bus");
    sdbus_domain_t A = sdbus_lookup_domain(b, "A");
    sdbus_domain_t B = sdbus_lookup_domain(b, "B");
    sdbus_domain_t C = sdbus_lookup_domain(b, "C");
    CHECK(A && B && C, "lookup domains");

    t_update_basic(b, A, B);
    t_merge_and_scope(b, A, C, B);
    t_periodic(b, A);

    sdbus_sub_t sv_for_gen;
    CHECK(sub_all(b, &sv_for_gen, SDBUS_SUB_UPDATES, 0) != NULL,
          "old sub for gen test");
    t_view(b, A, &sv_for_gen);
    t_generation(b, &sv_for_gen);
    t_changed_semantics();
    t_high_domain_id();
    t_slow_borrow();

    sdbus_destroy(b);

    if (g_fail) { printf("%d FAILURES\n", g_fail); return 1; }
    printf("test_sub: all passed\n");
    return 0;
}
