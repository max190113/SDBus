/* SDBus P6 测试 — 错误/边界路径补测（api-review 覆盖缺口矩阵回落）
 * 覆盖面：BUILD 态守卫、注册/配额/名字表异常、freeze_static 迷你布局、
 * 写路径契约拒绝（frame/packed/replace）、快照 API 守卫、池 pin 阻塞
 * E_BUSY、单向 deactivate、validate 定向破坏、周期订阅、
 * ts_unit=MS、平台对齐分配。 */
#include <sdbus/sdbus_ext.h>
#include "sdbus_internal.h"
#include <stdio.h>
#include <string.h>
#include <stdint.h>

static int g_fail = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); g_fail++; } \
} while (0)

/* ---- 夹具 ---- */
static sdbus_t* mk_bus(uint32_t pool_n, sdbus_ts_unit_t unit)
{
    sdbus_config_t c;
    memset(&c, 0, sizeof c);
    c.pool_n  = pool_n;
    c.ts_unit = unit;
    return sdbus_create(&c);
}

static sdbus_domain_t reg_dom(sdbus_t* b, const char* name,
                              const sdbus_point_desc_t* pts, uint32_t n)
{
    sdbus_domain_desc_t d = { .name = name };
    sdbus_domain_t dom = sdbus_register_domain(b, &d);
    if (!dom) return NULL;
    if (sdbus_register_points(b, dom, pts, n) != SDBUS_OK) return NULL;
    return dom;
}

static sdbus_wr_ent_t ent(uint32_t i, sdbus_type_t t, uint32_t v)
{
    sdbus_wr_ent_t e;
    memset(&e, 0, sizeof e);
    e.index   = i;
    e.type    = t;
    e.ts      = 1;
    e.quality = 3;
    switch (t) {
    case SDBUS_T_U16: e.val.u16 = (uint16_t)v; break;
    case SDBUS_T_I16: e.val.i16 = (int16_t)v;  break;
    case SDBUS_T_F32: e.val.f32 = (float)v;    break;
    default:          e.val.u32 = v;           break;
    }
    return e;
}

int main(void)
{
    /* ================= A. BUILD 态守卫 ================= */
    sdbus_point_desc_t p5[5] = {
        { "v0", SDBUS_T_U16 }, { "v1", SDBUS_T_F32 }, { "v2", SDBUS_T_BOOL },
        { "v3", SDBUS_T_F64 }, { "v4", SDBUS_T_BLOB8 },
    };
    sdbus_t* bb = mk_bus(4, SDBUS_TS_US);
    CHECK(bb, "A create");
    CHECK(!sdbus_create(NULL), "A create null");

    sdbus_domain_t d0 = reg_dom(bb, "build", p5, 5);
    CHECK(d0, "A dom big-types");            /* BOOL/F64/BLOB8 尺寸注册路径 */

    CHECK(sdbus_register_points(bb, d0, p5, 5) == SDBUS_E_INVAL, "A pts dup");
    CHECK(sdbus_register_points(bb, d0, NULL, 5) == SDBUS_E_INVAL, "A pts null");

    sdbus_wr_ent_t we = ent(0, SDBUS_T_U16, 1);
    CHECK(sdbus_write_frame(bb, d0, &we, 1) == SDBUS_E_NOTRUN, "A write notrun");
    CHECK(sdbus_write_frame(bb, d0, &we, 0) == SDBUS_E_NOTRUN, "A write notrun0");
    CHECK(sdbus_commit(bb) == SDBUS_E_NOTRUN, "A commit notrun");

    sdbus_stats_t st;
    sdbus_get_stats(bb, &st);                /* BUILD：池未建，全零 */
    CHECK(st.commits == 0, "A stats build");
    sdbus_get_stats(NULL, &st);              /* 坏句柄：静默 no-op */
    sdbus_get_stats(bb, NULL);

    CHECK(sdbus_domain_count(bb) == 1, "A count");
    CHECK(sdbus_domain_count(NULL) == 0, "A count null");
    CHECK(!sdbus_domain_at(bb, 1), "A at oob");
    CHECK(!sdbus_domain_at(NULL, 0), "A at null");

    CHECK(!sdbus_lookup_domain(bb, "build"), "A lookup prefreeze");
    CHECK(!sdbus_lookup_domain(bb, NULL), "A lookup nullname");
    CHECK(!sdbus_lookup_domain(NULL, "x"), "A lookup nullbus");

    CHECK(sdbus_domain_value_size(bb, NULL) == 0, "A vs null");
    CHECK(sdbus_domain_meta_size(bb, NULL) == 0, "A ms null");
    CHECK(sdbus_domain_points(bb, NULL) == 0, "A np null");

    sdbus_point_info_t pi;
    CHECK(sdbus_point_info(bb, d0, 3, NULL) == SDBUS_E_INVAL, "A pi nullout");
    CHECK(sdbus_point_info(bb, d0, 5, &pi) == SDBUS_E_RANGE, "A pi oob");

    CHECK(bb->pool == NULL, "A pool prefreeze");
    CHECK(sdbus_validate(bb) == SDBUS_OK, "A validate build");
    CHECK(sdbus_deactivate(NULL) == SDBUS_E_INVAL, "A deact null");
    sdbus_destroy(NULL);

    /* ================= B. 注册守卫 ================= */
    {
        sdbus_t* gb = mk_bus(4, SDBUS_TS_US);
        CHECK(gb, "B create");
        CHECK(!sdbus_register_domain(gb, NULL), "B desc null");
        sdbus_domain_desc_t dn = { .name = NULL };
        CHECK(!sdbus_register_domain(gb, &dn), "B name null");
        sdbus_domain_desc_t de = { .name = "" };
        CHECK(!sdbus_register_domain(gb, &de), "B name empty");

        char ln[SDBUS_NAME_MAX * 2];
        memset(ln, 'a', sizeof ln);
        ln[sizeof ln - 1] = 0;
        sdbus_domain_desc_t dl = { .name = ln };
        CHECK(!sdbus_register_domain(gb, &dl), "B name long");

        sdbus_point_desc_t pgood = { "x", SDBUS_T_U16 };
        sdbus_point_desc_t plong = { ln, SDBUS_T_U16 };
        sdbus_point_desc_t pnull = { NULL, SDBUS_T_U16 };
        sdbus_point_desc_t pbad  = { "bad", (sdbus_type_t)0xF0 };
        sdbus_domain_t dg = sdbus_register_domain(
            gb, &(sdbus_domain_desc_t){ .name = "g1" });
        CHECK(dg, "B dom");
        CHECK(sdbus_register_points(gb, dg, &plong, 1) == SDBUS_E_INVAL, "B pn long");
        CHECK(sdbus_register_points(gb, dg, &pnull, 1) == SDBUS_E_INVAL, "B pn null");
        CHECK(sdbus_register_points(gb, dg, &pbad, 1) == SDBUS_E_INVAL, "B type bad");
        CHECK(sdbus_register_points(gb, dg, &pgood, 1) == SDBUS_OK,
              "B valid points after rejected registrations");
        sdbus_destroy(gb);
    }

    /* ================= C. 配额 + 名字表 ================= */
    {
        sdbus_t* qb = mk_bus(4, SDBUS_TS_US);
        CHECK(qb, "C create");
        char nm[16];
        sdbus_point_desc_t qpt = { "q", SDBUS_T_U16 };
        for (uint32_t i = 0; i < SDBUS_MAX_DOMAINS; i++) {
            snprintf(nm, sizeof nm, "d%u", (unsigned)i);
            sdbus_domain_desc_t qd = { .name = nm };
            CHECK(sdbus_register_domain(qb, &qd), "C quota ok");
            sdbus_domain_t qd2 = sdbus_lookup_domain(qb, nm);  /* BUILD：未建表 */
            (void)qd2;
            CHECK(sdbus_register_points(qb, sdbus_domain_at(qb, i), &qpt, 1)
                  == SDBUS_OK, "C pts");
        }
        snprintf(nm, sizeof nm, "d65");
        sdbus_domain_desc_t qd65 = { .name = nm };
        CHECK(!sdbus_register_domain(qb, &qd65), "C quota full");
        CHECK(sdbus_freeze(qb) == SDBUS_OK, "C freeze");
        CHECK(sdbus_lookup_domain(qb, "d7") == sdbus_domain_at(qb, 7), "C hit");
        CHECK(!sdbus_lookup_domain(qb, "nope"), "C miss");
        CHECK(!sdbus_lookup_domain(qb, ""), "C miss empty");
        CHECK(!sdbus_lookup_domain(qb, nm), "C miss len");
        CHECK(sdbus_validate(qb) == SDBUS_OK, "C validate");
        sdbus_deactivate(qb);
        sdbus_destroy(qb);
    }

    /* ================= D. 重名域 → freeze 拒绝 ================= */
    {
        sdbus_t* db = mk_bus(4, SDBUS_TS_US);
        CHECK(db, "D create");
        sdbus_point_desc_t dpt = { "x", SDBUS_T_U16 };
        CHECK(reg_dom(db, "same", &dpt, 1), "D dom1");
        CHECK(reg_dom(db, "same", &dpt, 1), "D dom2");
        CHECK(sdbus_freeze(db) == SDBUS_E_INVAL, "D dup freeze");
        sdbus_destroy(db);
    }

    /* ================= E. freeze_static：校验全谱 + 迷你布局 ================= */
    {
        static const sdbus_type_t  st_t_u[2]  = { SDBUS_T_U16, SDBUS_T_U16 };
        static const char* const   st_pn[2]   = { "a", "b" };
        static const sdbus_type_t  st_t_bad[2] = { SDBUS_T_U16, (sdbus_type_t)0xF0 };
        static const sdbus_layout_dom_t lay_ok = {
            .name = "st", .n_points = 2, .types = st_t_u, .pnames = st_pn,
            .value_off = 0, .value_size = 4, .ts_off = 4, .quality_off = 12,
        };
        static const sdbus_layout_t lay_v = { .n_domains = 1, .data_size = 14,
                                              .doms = &lay_ok };
        sdbus_layout_dom_t lk = lay_ok;
        sdbus_layout_t lv = lay_v;

        sdbus_t* sb = mk_bus(4, SDBUS_TS_US);
        CHECK(sb, "E create");
        CHECK(sdbus_freeze_static(NULL, &lay_v) == SDBUS_E_INVAL, "E null bus");
        CHECK(sdbus_freeze_static(sb, NULL) == SDBUS_E_INVAL, "E null lay");
        lv.doms = NULL;
        CHECK(sdbus_freeze_static(sb, &lv) == SDBUS_E_INVAL, "E doms null");
        lv = lay_v; lv.n_domains = 0;
        CHECK(sdbus_freeze_static(sb, &lv) == SDBUS_E_INVAL, "E n 0");
        lv = lay_v; lv.n_domains = (uint32_t)SDBUS_MAX_DOMAINS + 1;
        CHECK(sdbus_freeze_static(sb, &lv) == SDBUS_E_INVAL, "E n over");
        lv = lay_v;

        lk.name = "";
        lv.doms = &lk;
        CHECK(sdbus_freeze_static(sb, &lv) == SDBUS_E_INVAL, "E name empty");
        lk.name = "this-name-is-way-way-too-long-for-sdbus-name-field-x";
        CHECK(sdbus_freeze_static(sb, &lv) == SDBUS_E_INVAL, "E name long");
        lk = lay_ok; lk.types = NULL; lv.doms = &lk;
        CHECK(sdbus_freeze_static(sb, &lv) == SDBUS_E_INVAL, "E types null");
        lk = lay_ok; lk.n_points = 0;
        CHECK(sdbus_freeze_static(sb, &lv) == SDBUS_E_INVAL, "E np 0");
        lk = lay_ok; lk.types = st_t_bad; lk.value_size = 5;   /* 尺寸冲突 */
        CHECK(sdbus_freeze_static(sb, &lv) == SDBUS_E_INVAL, "E type bad");
        lk = lay_ok; lk.value_size = 8;                        /* 和 != value_size */
        CHECK(sdbus_freeze_static(sb, &lv) == SDBUS_E_INVAL, "E vsz mis");
        lk = lay_ok; lk.ts_off = 2;                            /* ts < value 尾 */
        CHECK(sdbus_freeze_static(sb, &lv) == SDBUS_E_INVAL, "E order");
        lk = lay_ok; lk.ts_off = 5; lk.quality_off = 13;
        lv.data_size = 16;
        CHECK(sdbus_freeze_static(sb, &lv) == SDBUS_E_INVAL,
              "E unaligned timestamp offset");
        lv = lay_v;
        lv.data_size = SIZE_MAX;
        CHECK(sdbus_freeze_static(sb, &lv) == SDBUS_E_INVAL,
              "E buffer allocation size overflow");
        lv = lay_v;
        lk = lay_ok; lk.value_off = 8;                         /* 越过 data_size 尾 */
        lv.doms = &lk;
        CHECK(sdbus_freeze_static(sb, &lv) == SDBUS_E_INVAL, "E over");
        lv = lay_v; lv.data_size = 4;                          /* quality 越界 */
        CHECK(sdbus_freeze_static(sb, &lv) == SDBUS_E_INVAL, "E tail");

        CHECK(sdbus_freeze_static(sb, &lay_v) == SDBUS_OK, "E ok");
        CHECK(sdbus_freeze_static(sb, &lay_v) == SDBUS_E_NOTBUILD, "E rerun");
        sdbus_deactivate(sb);
        sdbus_destroy(sb);
    }

    /* ================= F. RUN 态：写路径守卫 + 快照 + E_BUSY ================= */
    sdbus_point_desc_t mono_pts[4] = {
        { "m0", SDBUS_T_U16 }, { "m1", SDBUS_T_U16 },
        { "m2", SDBUS_T_U16 }, { "m3", SDBUS_T_U16 },
    };
    sdbus_point_desc_t mix_pts[3] = {
        { "x0", SDBUS_T_U16 }, { "x1", SDBUS_T_F32 }, { "x2", SDBUS_T_U16 },
    };
    sdbus_t* wb = mk_bus(4, SDBUS_TS_US);
    CHECK(wb, "F create");
    sdbus_domain_t dmono = reg_dom(wb, "mono", mono_pts, 4);
    sdbus_domain_t dmix  = reg_dom(wb, "mix", mix_pts, 3);
    CHECK(dmono && dmix, "F doms");
    CHECK(sdbus_freeze(wb) == SDBUS_OK, "F freeze");
    sdbus_domain_t dmono2 = sdbus_lookup_domain(wb, "mono");
    sdbus_domain_t dmix2  = sdbus_lookup_domain(wb, "mix");
    CHECK(dmono2 == dmono && dmix2 == dmix, "F lookup hit");

    /* 写帧守卫 */
    sdbus_wr_ent_t fw[2];
    fw[0] = ent(0, SDBUS_T_U16, 7);
    fw[1] = ent(9, SDBUS_T_U16, 1);                       /* index 越界 */
    CHECK(sdbus_write_frame(wb, dmono, NULL, 1) == SDBUS_E_INVAL, "F wf null");
    CHECK(sdbus_write_frame(wb, dmono, fw, 2) == SDBUS_E_RANGE, "F wf range");
    fw[1] = ent(1, SDBUS_T_F32, 1);                       /* 类型不符 → 整批拒 */
    CHECK(sdbus_write_frame(wb, dmono, fw, 2) == SDBUS_E_INVAL, "F wf type");
    CHECK(sdbus_write_frame(wb, dmono, fw, 0) == SDBUS_OK, "F wf empty");

    /* packed 守卫 */
    uint16_t pv4[4] = { 1, 2, 3, 4 };
    CHECK(sdbus_write_packed(wb, dmono, 0, 4, NULL, 8, 1, 0) == SDBUS_E_INVAL,
          "F wp null");
    CHECK(sdbus_write_packed(wb, dmono, 0, 0, pv4, 8, 1, 0) == SDBUS_E_INVAL,
          "F wp n0");
    CHECK(sdbus_write_packed(wb, dmono, 4, 1, pv4, 2, 1, 0) == SDBUS_E_RANGE,
          "F wp start");
    CHECK(sdbus_write_packed(wb, dmono, 3, 2, pv4, 4, 1, 0) == SDBUS_E_RANGE,
          "F wp span");
    CHECK(sdbus_write_packed(wb, dmix, 0, 3, pv4, 12, 1, 0) == SDBUS_E_INVAL,
          "F wp mixed");
    CHECK(sdbus_write_packed(wb, dmono, 0, 2, pv4, 3, 1, 0) == SDBUS_E_INVAL,
          "F wp bytes");
    /* 部分覆盖写：commit 后新 back 落后于 last_dirty → 触发惰性还原 */
    CHECK(sdbus_write_packed(wb, dmono, 0, 4, pv4, 8, 11, 2) == SDBUS_OK, "F wp full");
    CHECK(sdbus_commit(wb) == SDBUS_OK, "F commit1");
    uint16_t pv2[2] = { 9, 9 };
    CHECK(sdbus_write_packed(wb, dmono, 1, 2, pv2, 4, 12, 1) == SDBUS_OK, "F wp part");
    /* replace 守卫 + happy */
    CHECK(sdbus_replace_packed(wb, dmono, NULL, 8, 1, 0) == SDBUS_E_INVAL, "F rp null");
    CHECK(sdbus_replace_packed(wb, dmono, pv4, 7, 1, 0) == SDBUS_E_INVAL, "F rp bytes");
    /* replace = 整域替换：值全量覆写 {1,2,3,4}，ts/quality 单值填满整片 */
    CHECK(sdbus_replace_packed(wb, dmono, pv4, 8, 13, 2) == SDBUS_OK, "F rp ok");
    CHECK(sdbus_commit(wb) == SDBUS_OK, "F commit2");

    /* 读回验证（含 meta） */
    uint16_t rv[4]; uint32_t rts[4]; uint8_t rq[4];
    sdbus_read_req_t rr = { .value_buf = rv, .value_cap = sizeof rv,
                            .ts_buf = rts, .ts_cap = 4,
                            .quality_buf = rq, .quality_cap = 4 };
    sdbus_read_meta_t rm;
    CHECK(sdbus_read(wb, dmono, &rr, &rm) == SDBUS_OK, "F read");
    CHECK(rv[0] == 1 && rv[1] == 2 && rv[2] == 3 && rv[3] == 4, "F read vals");
    CHECK(rts[0] == 13 && rts[2] == 13 && rq[3] == 2, "F read tsq");
    rr.ts_cap = 3;
    CHECK(sdbus_read(wb, dmono, &rr, &rm) == SDBUS_E_INVAL, "F read ts cap");
    rr.ts_cap = 4;
    rr.quality_cap = 3;
    CHECK(sdbus_read(wb, dmono, &rr, &rm) == SDBUS_E_INVAL,
          "F read quality cap");
    rr.quality_cap = 4;
    rr.value_cap = 4;                                     /* 容量不足 */
    CHECK(sdbus_read(wb, dmono, &rr, &rm) == SDBUS_E_INVAL, "F read cap");

    /* 查询 happy（F 段补口径） */
    uint32_t idv = 0;
    CHECK(sdbus_domain_id(wb, dmono, &idv) == SDBUS_OK && idv == 0, "F id");
    CHECK(sdbus_domain_points(wb, dmono) == 4, "F np");
    CHECK(sdbus_domain_value_size(wb, dmono) == 8, "F vs");
    CHECK(sdbus_domain_meta_size(wb, dmono) == 4 * 5, "F ms");
    CHECK(sdbus_point_info(wb, dmono, 2, &pi) == SDBUS_OK, "F pi ok");
    CHECK(pi.name && strcmp(pi.name, "m2") == 0 && pi.value_off == 4, "F pi field");

    /* 跨总线域句柄：防护性 0 值 */
    CHECK(sdbus_domain_value_size(wb, d0) == 0, "F cross vs");
    CHECK(sdbus_domain_meta_size(wb, d0) == 0, "F cross ms");
    CHECK(sdbus_write_frame(wb, d0, fw, 2) != SDBUS_OK, "F cross wf");

    /* 订阅（PERIODIC 语义） */
    sdbus_sub_t sub;
    const uint8_t mono_interest[] = { 1, 0 };
    CHECK(sdbus_sub_init(wb, &sub, mono_interest, SDBUS_SUB_PERIODIC, 1) == SDBUS_OK,
          "F sub init");   /* every_n=1：base 相位下首拍未到期、commit 后到期 */
    sdbus_poll_meta_t pm;
    sdbus_poll_ent_t pe;
    uint16_t sv[4];
    memset(&pe, 0, sizeof pe);
    pe.dom = dmono;
    pe.req.value_buf = sv; pe.req.value_cap = sizeof sv;
    CHECK(sdbus_poll_copy(wb, &sub, &pe, 1, &pm) == SDBUS_OK, "F poll1");
    CHECK(pm.delivered == 0, "F poll not-due");           /* bseq==last 相位 */
    CHECK(sdbus_poll_copy(wb, &sub, &pe, 1, NULL) == SDBUS_OK, "F poll2");
    CHECK(sdbus_poll_copy(wb, &sub, NULL, 1, &pm) == SDBUS_E_INVAL, "F poll null");
    CHECK(sdbus_poll_copy(wb, NULL, &pe, 1, &pm) == SDBUS_E_INVAL, "F poll nosub");
    CHECK(sdbus_commit(wb) == SDBUS_OK, "F commit3");
    CHECK(sdbus_poll_copy(wb, &sub, &pe, 1, &pm) == SDBUS_OK, "F poll3");
    CHECK(pm.delivered == 1 && sv[0] == 1, "F poll due");  /* 到期交付 */

    /* 批量快照守卫与成功路径 */
    sdbus_read_batch_ent_t se = { .dom = dmono,
        .req = { .value_buf = rv, .value_cap = sizeof rv,
                 .ts_buf = rts, .ts_cap = 4,
                 .quality_buf = rq, .quality_cap = 4 }, .meta = &rm };
    CHECK(sdbus_read_batch(NULL, &se, 1, NULL) == SDBUS_E_INVAL, "F snap null");
    CHECK(sdbus_read_batch(wb, &se, 1, NULL) == SDBUS_OK, "F snap ok");
    CHECK(rm.version.seq >= 1 && rv[0] == 1, "F snap vals");
    se.req.ts_cap = 3;
    CHECK(sdbus_read_batch(wb, &se, 1, NULL) == SDBUS_E_INVAL,
          "F snap ts cap");
    se.req.ts_cap = 4;
    se.req.quality_cap = 3;
    CHECK(sdbus_read_batch(wb, &se, 1, NULL) == SDBUS_E_INVAL,
          "F snap quality cap");
    se.req.quality_cap = 4;
    se.req.value_buf = NULL;
    CHECK(sdbus_read_batch(wb, &se, 1, NULL) == SDBUS_E_INVAL, "F snap buf");
    se.req.value_buf = rv; se.req.value_cap = 4;
    CHECK(sdbus_read_batch(wb, &se, 1, NULL) == SDBUS_E_INVAL, "F snap cap");

    /* 关闭前的统计值可读。 */
    sdbus_get_stats(wb, NULL);
    sdbus_get_stats(wb, &st);
    CHECK(st.commits >= 3, "F stats commits");
    CHECK(st.busy == 0, "F stats busy");

    /* deactivate 进入 DEAD，后续批量快照不可读。 */
    CHECK(sdbus_deactivate(wb) == SDBUS_OK, "F deact");
    CHECK(sdbus_poll_copy(wb, &sub, &pe, 1, &pm) == SDBUS_E_NOTRUN,
          "F poll dead");
    se.req.value_cap = sizeof rv;
    CHECK(sdbus_read_batch(wb, &se, 1, NULL) == SDBUS_E_NOTRUN,
          "F snapshot after deactivate");
    CHECK(sdbus_freeze(wb) == SDBUS_E_NOTBUILD, "F cannot refreeze");
    CHECK(sdbus_validate(wb) == SDBUS_OK, "F validate dead");

    sdbus_dump(wb, stdout);
    sdbus_dump(wb, NULL);

    /* ================= G. validate 定向破坏（分层定位） ================= */
    {
        CHECK(sdbus_validate(wb) == SDBUS_OK, "G base");
        sdbus_a_store_rlx32(&wb->state, (uint32_t)SDBUS_S_DEAD + 1);
        CHECK(sdbus_validate(wb) == SDBUS_E_INVAL, "G state");
        sdbus_a_store_rlx32(&wb->state, SDBUS_S_RUN);

        sdbus_domain_t gdom = sdbus_domain_at(wb, 0);
        uint32_t gmagic = gdom->magic;
        gdom->magic = 0;
        CHECK(sdbus_validate(wb) == SDBUS_E_INVAL, "G dmagic");
        gdom->magic = gmagic;
        uint32_t gid = gdom->id;
        gdom->id = 9;
        CHECK(sdbus_validate(wb) == SDBUS_E_INVAL, "G id");
        gdom->id = gid;
        char gname = gdom->name[0];
        gdom->name[0] = 0;
        CHECK(sdbus_validate(wb) == SDBUS_E_INVAL, "G name");
        gdom->name[0] = gname;
        sdbus_type_t* gtp = (sdbus_type_t*)(void*)gdom->types;
        sdbus_type_t gtype = gtp[0];
        gtp[0] = (sdbus_type_t)0xF0;
        CHECK(sdbus_validate(wb) == SDBUS_E_INVAL, "G type");
        gtp[0] = gtype;

        size_t gnd = wb->n_domains;
        wb->n_domains = 0;
        CHECK(sdbus_validate(wb) == SDBUS_E_INVAL, "G nd 0");
        wb->n_domains = (uint32_t)SDBUS_MAX_DOMAINS + 1;
        CHECK(sdbus_validate(wb) == SDBUS_E_INVAL, "G nd over");
        wb->n_domains = gnd;

        void* gslots = wb->names.slots;
        wb->names.slots = NULL;
        CHECK(sdbus_validate(wb) == SDBUS_E_INVAL, "G slots");
        wb->names.slots = gslots;
        size_t gpt = wb->pool_total;
        wb->pool_total = gpt + 1;
        CHECK(sdbus_validate(wb) == SDBUS_E_INVAL, "G total");
        wb->pool_total = gpt;
        sdbuf_t* gf = (sdbuf_t*)sdbus_a_load_rlx_ptr(&wb->front);
        sdbus_a_store_rlx_ptr(&wb->front, NULL);
        CHECK(sdbus_validate(wb) == SDBUS_E_INVAL, "G front null");
        sdbus_a_store_rlx_ptr(&wb->front, gf);
        sdbuf_t* gp0 = wb->pool[0];
        wb->pool[0] = wb->pool[1];                       /* front 不在池内 */
        CHECK(sdbus_validate(wb) == SDBUS_E_INVAL, "G front notpool");
        wb->pool[0] = gp0;
        CHECK(sdbus_validate(wb) == SDBUS_OK, "G final");
    }

    /* ================= H. ts_unit=MS ================= */
    {
        sdbus_t* mb = mk_bus(3, SDBUS_TS_MS);
        CHECK(mb, "H create");
        sdbus_point_desc_t mpt[2] = { { "u0", SDBUS_T_U16 }, { "u1", SDBUS_T_U16 } };
        sdbus_domain_t md = reg_dom(mb, "u", mpt, 2);
        CHECK(md, "H dom");
        CHECK(sdbus_freeze(mb) == SDBUS_OK, "H freeze");
        sdbus_wr_ent_t mw = ent(0, SDBUS_T_U16, 5);
        CHECK(sdbus_write_frame(mb, md, &mw, 1) == SDBUS_OK, "H write");
        CHECK(sdbus_commit(mb) == SDBUS_OK, "H commit");
        uint16_t mv[2]; uint32_t mts[2];
        sdbus_read_req_t mr = { .value_buf = mv, .value_cap = sizeof mv,
                                .ts_buf = mts, .ts_cap = 2,
                                .quality_buf = NULL };
        sdbus_read_meta_t mm;
        CHECK(sdbus_read(mb, md, &mr, &mm) == SDBUS_OK, "H read");
        CHECK(mm.version.commit_ts > 0, "H ms ts set");
        sdbus_deactivate(mb);
        sdbus_destroy(mb);
    }

    /* ================= I. 平台分配对齐 ================= */
    {
        void* q = sdbus_plat_alloc(32, 64);
        CHECK(q && ((uintptr_t)q % 64) == 0, "I align 64");
        sdbus_plat_free(q);
        void* q2 = sdbus_plat_alloc(8, 4);
        CHECK(q2, "I align small");
        sdbus_plat_free(q2);
    }

    /* 池大小计算在元数据规模溢出时必须拒绝，且不分配部分池。 */
    {
        sdbus_t* overflow_bus = mk_bus(3, SDBUS_TS_US);
        CHECK(overflow_bus, "I overflow create");
        overflow_bus->n_domains = 1;
        overflow_bus->data_size = SIZE_MAX;
        CHECK(sdbus_pool_init(overflow_bus) == SDBUS_E_INVAL,
              "I pool size overflow rejected");
        overflow_bus->n_domains = 0;
        overflow_bus->data_size = 0;
        sdbus_destroy(overflow_bus);
    }

    /* ================= J. 审计回归（溢出/重装/批量快照） ================= */
    {
        /* J1: freeze_static 偏移回绕拒绝 */
        static const sdbus_type_t jt[1] = { SDBUS_T_U32 };
        sdbus_t* sb = mk_bus(3, SDBUS_TS_US);
        CHECK(sb, "J1 create");
        sdbus_layout_dom_t bad_wrap = {
            .name = "w", .n_points = 1, .types = jt,
            .value_off = SIZE_MAX - 2, .value_size = 4,
            .ts_off = 0, .quality_off = 4,
        };
        sdbus_layout_t lay_wrap = { .n_domains = 1, .data_size = 64, .doms = &bad_wrap };
        CHECK(sdbus_freeze_static(sb, &lay_wrap) == SDBUS_E_INVAL, "J1 wrap");

        /* J2: freeze_static 重名预检零副作用（失败后可正常 freeze_static） */
        sdbus_layout_dom_t dup_doms[2] = {
            { .name = "d0", .n_points = 1, .types = jt,
              .value_off = 0, .value_size = 4, .ts_off = 4, .quality_off = 8 },
            { .name = "d0", .n_points = 1, .types = jt,
              .value_off = 16, .value_size = 4, .ts_off = 20, .quality_off = 24 },
        };
        sdbus_layout_t lay_dup = { .n_domains = 2, .data_size = 32, .doms = dup_doms };
        CHECK(sdbus_freeze_static(sb, &lay_dup) == SDBUS_E_INVAL, "J2 dup reject");

        /* J3: 静态布局冻结后不可原地换布局或重新进入 RUN */
        sdbus_layout_dom_t two_doms[2] = {
            { .name = "d0", .n_points = 1, .types = jt,
              .value_off = 0, .value_size = 4, .ts_off = 4, .quality_off = 8 },
            { .name = "d1", .n_points = 1, .types = jt,
              .value_off = 16, .value_size = 4, .ts_off = 20, .quality_off = 24 },
        };
        sdbus_layout_t lay2 = { .n_domains = 2, .data_size = 32, .doms = two_doms };
        CHECK(sdbus_freeze_static(sb, &lay2) == SDBUS_OK, "J3 freeze 2");
        sdbus_domain_t old_d1 = sdbus_lookup_domain(sb, "d1");
        CHECK(old_d1 != NULL, "J3 d1 exists");
        CHECK(sdbus_deactivate(sb) == SDBUS_OK, "J3 deactivate");
        sdbus_layout_t lay1 = { .n_domains = 1, .data_size = 16, .doms = two_doms };
        CHECK(sdbus_freeze_static(sb, &lay1) == SDBUS_E_NOTBUILD,
              "J3 reject in-place layout change");
        sdbus_wr_ent_t jw = ent(0, SDBUS_T_U32, 42);
        CHECK(sdbus_write_frame(sb, old_d1, &jw, 1) == SDBUS_E_NOTRUN,
              "J3 writes rejected after deactivate");
        sdbus_destroy(sb);

        /* J4: register_points 乘法溢出拒绝 */
        sdbus_t* ob = mk_bus(3, SDBUS_TS_US);
        sdbus_domain_desc_t odd = { .name = "ovf" };
        sdbus_domain_t od = sdbus_register_domain(ob, &odd);
        sdbus_point_desc_t op = { "p0", SDBUS_T_U32 };
        CHECK(sdbus_register_points(ob, od, &op, SIZE_MAX / sizeof(sdbus_type_t) + 1)
                  == SDBUS_E_INVAL, "J4 mul overflow");
        sdbus_destroy(ob);

#if SIZE_MAX <= UINT32_MAX
        /* 32-bit: pool pointer-array size multiplication must fail before alloc. */
        sdbus_t* pool_overflow = mk_bus(UINT32_MAX, SDBUS_TS_US);
        sdbus_point_desc_t pool_pt = { "p0", SDBUS_T_U32 };
        CHECK(pool_overflow != NULL, "J4 pool overflow create");
        if (pool_overflow) {
            CHECK(reg_dom(pool_overflow, "pool", &pool_pt, 1) != NULL,
                  "J4 pool overflow domain");
            CHECK(sdbus_freeze(pool_overflow) == SDBUS_E_INVAL,
                  "J4 pool pointer-array overflow");
            sdbus_destroy(pool_overflow);
        }
#endif

        /* J5: DEAD 生命周期不能追加新域或读批量快照。 */
        sdbus_t* xb = mk_bus(3, SDBUS_TS_US);
        sdbus_point_desc_t xpt[1] = { { "x0", SDBUS_T_U32 } };
        sdbus_domain_t xd0 = reg_dom(xb, "x0", xpt, 1);
        CHECK(sdbus_freeze(xb) == SDBUS_OK, "J5 freeze 1");
        CHECK(sdbus_register_points(xb, xd0, xpt, 1) == SDBUS_E_NOTBUILD,
              "J5 cannot register points in RUN");
        sdbus_wr_ent_t xw = ent(0, SDBUS_T_U32, 0x1234);
        CHECK(sdbus_write_frame(xb, xd0, &xw, 1) == SDBUS_OK &&
              sdbus_commit(xb) == SDBUS_OK, "J5 commit");
        CHECK(sdbus_deactivate(xb) == SDBUS_OK, "J5 deactivate");
        CHECK(sdbus_register_points(xb, xd0, xpt, 1) == SDBUS_E_NOTBUILD,
              "J5 cannot register points in DEAD");
        CHECK(sdbus_register_domain(xb,
                  &(sdbus_domain_desc_t){ .name = "x1" }) == NULL,
              "J5 cannot register after deactivate");
        CHECK(sdbus_freeze(xb) == SDBUS_E_NOTBUILD, "J5 cannot refreeze");
        uint32_t xv = 0;
        sdbus_read_req_t xr = { .value_buf = &xv, .value_cap = sizeof xv };
        sdbus_read_meta_t xm;
        sdbus_read_batch_ent_t xe = { .dom = xd0, .req = xr, .meta = &xm };
        CHECK(sdbus_read_batch(xb, &xe, 1, NULL) == SDBUS_E_NOTRUN,
              "J5 dead snapshot rejected");
        sdbus_destroy(xb);
    }

    /* ================= 收尾 ================= */
    sdbus_deactivate(wb);
    sdbus_destroy(wb);
    sdbus_destroy(bb);                                   /* BUILD 态销毁 */

    printf(g_fail ? "test_p6: FAILED (%d)\n" : "test_p6: all passed\n", g_fail);
    return g_fail ? 1 : 0;
}
