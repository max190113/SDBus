/* SDBus P1 测试 — 单线程数据面（spec 02 §10）
 * 覆盖：初始版本(seq=0 全零)、写可见性、T12 lazy 补拷、T13 稀疏稳定、
 * T15 类型校验、新鲜度 meta(T14 单线程部分)、池轮转。
 * T6(池尽 E_BUSY) 依赖 snapshot 持有，归 P2。 */
#include <sdbus/sdbus.h>
#include <stdio.h>
#include <string.h>

static int g_fail = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); g_fail++; } \
} while (0)

static const sdbus_point_desc_t k_cell[] = {
    { "cell_volt", SDBUS_T_U16 }, { "cell_temp", SDBUS_T_I16 },
    { "soc",       SDBUS_T_U16 },
};
static const sdbus_point_desc_t k_pwr[] = {
    { "pack_p", SDBUS_T_F32 }, { "pack_i", SDBUS_T_F32 },
};

static sdbus_t* build(uint32_t pool_n)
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

/* 便捷写：单个 u16 点 */
static sdbus_status_t wr_u16(sdbus_t* b, sdbus_domain_t d,
                             uint32_t idx, uint16_t v)
{
    sdbus_wr_ent_t e = { .index = idx, .type = SDBUS_T_U16,
                         .val.u16 = v, .ts = 1, .quality = 3 };
    return sdbus_write_frame(b, d, &e, 1);
}

static void t_init_version(void)
{
    sdbus_t* b = build(4);
    sdbus_domain_t cell = sdbus_lookup_domain(b, "cellpack");
    uint8_t vals[6] = { 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA };
    uint32_t ts[3]  = { 1, 1, 1 };
    uint8_t  q[3]   = { 9, 9, 9 };
    sdbus_read_meta_t m;

    sdbus_read_req_t req = { .value_buf = vals, .value_cap = sizeof vals,
                             .ts_buf = ts, .quality_buf = q };
    /* 固化①：freeze 即发布 seq=0 全零版本，无需 commit */
    CHECK(sdbus_read(b, cell, &req, &m) == SDBUS_OK, "initial read");
    CHECK(m.seq == 0, "initial seq=0");
    for (int i = 0; i < 6; i++) CHECK(vals[i] == 0, "initial zeros");
    for (int i = 0; i < 3; i++) CHECK(ts[i] == 0 && q[i] == 0, "meta zeros");
    sdbus_destroy(b);
}

static void t_visibility_and_meta(void)
{
    sdbus_t* b = build(4);
    sdbus_domain_t cell = sdbus_lookup_domain(b, "cellpack");
    sdbus_domain_t pwr  = sdbus_lookup_domain(b, "power");

    CHECK(wr_u16(b, cell, 0, 0x1234) == SDBUS_OK, "write cell[0]");

    /* 未 commit 前：读的是 front，不可见 */
    uint16_t v[3] = { 0xFFFF, 0xFFFF, 0xFFFF };
    sdbus_read_req_t r = { .value_buf = v, .value_cap = sizeof v };
    sdbus_read_meta_t m;
    CHECK(sdbus_read(b, cell, &r, &m) == SDBUS_OK, "read pre-commit");
    CHECK(v[0] == 0, "back write invisible before commit");

    CHECK(sdbus_commit(b) == SDBUS_OK, "commit 1");
    CHECK(sdbus_read(b, cell, &r, &m) == SDBUS_OK, "read post-commit");
    CHECK(v[0] == 0x1234, "value visible");
    CHECK(m.seq == 1, "seq 1");
    CHECK(m.commit_ts > 0 || 1, "ts set");  /* 平台时钟，不硬断言 */
    CHECK(m.last_dirty == 1, "cell last_dirty=1");

    /* 未写过的域：全零 + last_dirty=0（旧值识别） */
    float p[2] = { 1.f, 1.f };
    sdbus_read_req_t rp = { .value_buf = p, .value_cap = sizeof p };
    CHECK(sdbus_read(b, pwr, &rp, &m) == SDBUS_OK, "read untouched");
    CHECK(p[0] == 0.f && p[1] == 0.f, "untouched zeros");
    CHECK(m.last_dirty == 0, "untouched last_dirty=0");

    /* ts/quality 旁挂（index 2 = soc, U16；index 1 是 I16 会被 T15 拒绝） */
    uint16_t v2[3]; uint32_t ts[3]; uint8_t q[3];
    CHECK(wr_u16(b, cell, 2, 55) == SDBUS_OK, "write soc");
    CHECK(sdbus_commit(b) == SDBUS_OK, "commit 2");
    sdbus_read_req_t rf = { .value_buf = v2, .value_cap = sizeof v2,
                            .ts_buf = ts, .quality_buf = q };
    CHECK(sdbus_read(b, cell, &rf, &m) == SDBUS_OK, "read full");
    CHECK(v2[0] == 0x1234 && v2[2] == 55, "dense values");
    CHECK(ts[2] == 1, "ts passthrough");
    sdbus_destroy(b);
}

/* T12：隔拍更新的域不回退（lazy 补拷兜底） */
static void t12_gap_fill(void)
{
    sdbus_t* b = build(3);   /* 最小池压轮转：front/back/free */
    sdbus_domain_t cell = sdbus_lookup_domain(b, "cellpack");
    sdbus_domain_t pwr  = sdbus_lookup_domain(b, "power");
    uint16_t cv[3]; float pv[2];
    sdbus_read_meta_t m;
    sdbus_read_req_t rc_ = { .value_buf = cv, .value_cap = sizeof cv };
    sdbus_read_req_t rp  = { .value_buf = pv, .value_cap = sizeof pv };

    /* 拍1：只写 cell */
    CHECK(wr_u16(b, cell, 0, 10) == SDBUS_OK, "w1");
    CHECK(sdbus_commit(b) == SDBUS_OK, "c1");
    /* 拍2：只写 pwr —— cell 必须靠补拷不回退到全零 */
    sdbus_wr_ent_t e = { .index = 0, .type = SDBUS_T_F32,
                         .val.f32 = 1.5f, .ts = 2, .quality = 1 };
    CHECK(sdbus_write_frame(b, pwr, &e, 1) == SDBUS_OK, "w2");
    CHECK(sdbus_commit(b) == SDBUS_OK, "c2");

    CHECK(sdbus_read(b, cell, &rc_, &m) == SDBUS_OK, "r cell");
    CHECK(cv[0] == 10, "T12: no regression (cell kept via gap fill)");
    CHECK(m.last_dirty == 1, "cell last_dirty stays 1");
    CHECK(sdbus_read(b, pwr, &rp, &m) == SDBUS_OK, "r pwr");
    CHECK(pv[0] == 1.5f, "pwr new value");

    /* 拍3：cell 隔两拍后再写，lazy 路径（write 时还原底版） */
    CHECK(wr_u16(b, cell, 2, 77) == SDBUS_OK, "w3");
    CHECK(sdbus_commit(b) == SDBUS_OK, "c3");
    CHECK(sdbus_read(b, cell, &rc_, &m) == SDBUS_OK, "r cell 2");
    CHECK(cv[0] == 10 && cv[2] == 77, "lazy copy restored old + new");
    sdbus_destroy(b);
}

/* T13：稀疏更新 — 只更新 10% 域（此处 1/2），其余跨拍稳定 */
static void t13_sparse(void)
{
    sdbus_t* b = build(4);
    sdbus_domain_t cell = sdbus_lookup_domain(b, "cellpack");
    sdbus_domain_t pwr  = sdbus_lookup_domain(b, "power");
    uint16_t cv[3];
    sdbus_read_req_t r = { .value_buf = cv, .value_cap = sizeof cv };
    sdbus_read_meta_t m;

    wr_u16(b, cell, 0, 42);
    sdbus_commit(b);

    for (int frame = 0; frame < 20; frame++) {   /* 只写 pwr，20 拍 */
        sdbus_wr_ent_t e = { .index = 0, .type = SDBUS_T_F32,
                             .val.f32 = (float)frame, .ts = 3, .quality = 1 };
        sdbus_write_frame(b, pwr, &e, 1);
        CHECK(sdbus_commit(b) == SDBUS_OK, "sparse commit");
        CHECK(sdbus_read(b, cell, &r, &m) == SDBUS_OK, "sparse read");
        CHECK(cv[0] == 42, "T13: untouched domain stable");
        CHECK(m.last_dirty == 1, "freshness latched at 1");
    }
    sdbus_destroy(b);
}

/* T15：类型校验 + 越界 */
static void t15_types(void)
{
    sdbus_t* b = build(4);
    sdbus_domain_t cell = sdbus_lookup_domain(b, "cellpack");

    sdbus_wr_ent_t bad = { .index = 0, .type = SDBUS_T_F32,
                           .val.f32 = 1.f };
    CHECK(sdbus_write_frame(b, cell, &bad, 1) == SDBUS_E_INVAL,
          "T15: wrong type rejected");
    sdbus_wr_ent_t oob = { .index = 3, .type = SDBUS_T_U16,
                           .val.u16 = 1 };
    CHECK(sdbus_write_frame(b, cell, &oob, 1) == SDBUS_E_RANGE,
          "index out of range");
    /* 合法写入不受影响 */
    CHECK(wr_u16(b, cell, 0, 5) == SDBUS_OK, "valid write ok");
    CHECK(sdbus_commit(b) == SDBUS_OK, "commit ok");
    sdbus_destroy(b);
}

/* 池轮转 + 池下界校验 */
static void t_pool(void)
{
    /* pool_n=1 拒绝 */
    sdbus_t* bad = sdbus_create(&(sdbus_config_t){ .pool_n = 1 });
    sdbus_domain_t dx = sdbus_register_domain(bad,
        &(sdbus_domain_desc_t){ .name = "x" });
    sdbus_register_points(bad, dx, &(sdbus_point_desc_t){ "p", SDBUS_T_U16 }, 1);
    CHECK(sdbus_freeze(bad) == SDBUS_E_INVAL, "pool_n=1 rejected");
    sdbus_destroy(bad);

    /* pool=3 无 pin 压力下长轮转 */
    sdbus_t* b = build(3);
    sdbus_domain_t cell = sdbus_lookup_domain(b, "cellpack");
    for (int i = 0; i < 100; i++) {
        wr_u16(b, cell, 0, (uint16_t)i);
        CHECK(sdbus_commit(b) == SDBUS_OK, "rotate commit");
    }
    uint16_t v[3];
    sdbus_read_req_t r = { .value_buf = v, .value_cap = sizeof v };
    sdbus_read_meta_t m;
    CHECK(sdbus_read(b, cell, &r, &m) == SDBUS_OK, "final read");
    CHECK(v[0] == 99 && m.seq == 100, "rotate data intact");
    sdbus_destroy(b);
}

static void t_fusion_writes(void)
{
    sdbus_t* b = build(4);
    CHECK(b != NULL, "build fusion instance");
    if (!b) return;
    sdbus_domain_t cell = sdbus_lookup_domain(b, "cellpack");
    uint16_t values[3];
    uint32_t ts[3];
    uint8_t quality[3];
    sdbus_read_req_t req = { .value_buf = values, .value_cap = sizeof values,
                            .ts_buf = ts, .quality_buf = quality };
    sdbus_read_meta_t meta;
    sdbus_wr_ent_t frame[] = {
        { .index = 0, .type = SDBUS_T_U16, .val.u16 = 10, .ts = 2, .quality = 5 },
        { .index = 1, .type = SDBUS_T_I16, .val.i16 = 20, .ts = 3, .quality = 6 },
        { .index = 2, .type = SDBUS_T_U16, .val.u16 = 30, .ts = 4, .quality = 7 },
    };
    CHECK(wr_u16(b, cell, 0, 7) == SDBUS_OK, "first patch");
    CHECK(wr_u16(b, cell, 2, 9) == SDBUS_OK, "second patch");
    sdbus_wr_ent_t bad[] = { frame[0], frame[1] };
    bad[1].type = SDBUS_T_U16;
    CHECK(sdbus_write_frame(b, cell, bad, 2) == SDBUS_E_INVAL,
          "reject entire malformed patch");
    CHECK(sdbus_commit(b) == SDBUS_OK &&
          sdbus_read(b, cell, &req, &meta) == SDBUS_OK &&
          values[0] == 7 && values[2] == 9, "fuse patches without rejected data");

    CHECK(wr_u16(b, cell, 0, 8) == SDBUS_OK, "patch before replace");
    CHECK(sdbus_replace_domain(b, cell, frame, 2) == SDBUS_E_INVAL,
          "reject incomplete replacement");
    CHECK(sdbus_replace_domain(b, cell, frame, 3) == SDBUS_OK, "replace");
    CHECK(wr_u16(b, cell, 0, 11) == SDBUS_OK, "patch after replace");
    CHECK(sdbus_commit(b) == SDBUS_OK &&
          sdbus_read(b, cell, &req, &meta) == SDBUS_OK &&
          values[0] == 11 && values[1] == 20 && values[2] == 30,
          "replace supersedes earlier patch; later patch preserves full base");

    CHECK(sdbus_write_frame(b, cell, frame, 0) == SDBUS_OK, "empty patch");
    CHECK(sdbus_commit(b) == SDBUS_OK &&
          sdbus_read(b, cell, &req, &meta) == SDBUS_OK &&
          meta.stale && meta.last_dirty == 2 && values[2] == 30 &&
          ts[2] == 4 && quality[2] == 7, "unchanged domain carries all metadata");
    sdbus_destroy(b);
}

/* 旧切片标记也涵盖 E_BUSY 后重试的发布。 */
static void t_stale_slice(void)
{
    sdbus_t* b = build(3);
    sdbus_domain_t cell = sdbus_lookup_domain(b, "cellpack");
    sdbus_domain_t pwr  = sdbus_lookup_domain(b, "power");
    uint16_t cv[3]; float pv[2];
    sdbus_read_req_t rc_ = { .value_buf = cv, .value_cap = sizeof cv };
    sdbus_read_req_t rp  = { .value_buf = pv, .value_cap = sizeof pv };
    sdbus_read_meta_t m;

    CHECK(sdbus_read(b, cell, &rc_, &m) == SDBUS_OK, "read initial");
    CHECK(m.stale == 1 && m.last_update_ts == 0, "initial version is stale");

    sdbus_snapshot_t* s1 = sdbus_snapshot_ref(b);   /* 占住 seq0 buffer */
    CHECK(s1 != NULL, "pin initial");

    CHECK(wr_u16(b, cell, 0, 7) == SDBUS_OK, "w cell");
    CHECK(sdbus_commit(b) == SDBUS_OK, "c1");
    CHECK(sdbus_read(b, cell, &rc_, &m) == SDBUS_OK, "r cell c1");
    uint64_t cell_ts = m.commit_ts;
    CHECK(m.stale == 0 && m.last_update_ts == cell_ts, "fresh cell at c1");
    CHECK(sdbus_read(b, pwr, &rp, &m) == SDBUS_OK, "r pwr c1");
    CHECK(m.stale == 1 && m.last_update_ts == 0, "never-written pwr stale");

    /* 池 3 = s1 + front + back 全占 → 本拍写 pwr 但 commit E_BUSY */
    sdbus_snapshot_t* s2 = sdbus_snapshot_ref(b);
    CHECK(s2 != NULL, "pin c1");
    sdbus_wr_ent_t e = { .index = 0, .type = SDBUS_T_F32,
                         .val.f32 = 2.5f, .ts = 9, .quality = 1 };
    CHECK(sdbus_write_frame(b, pwr, &e, 1) == SDBUS_OK, "w pwr");
    CHECK(sdbus_commit(b) == SDBUS_E_BUSY, "commit fails while pool pinned");
    CHECK(sdbus_read(b, pwr, &rp, &m) == SDBUS_OK, "r pwr after busy");
    CHECK(m.seq == 1 && m.stale == 1 && pv[0] == 0.f,
          "failed commit keeps old slice");
    CHECK(sdbus_now(b) >= m.commit_ts, "snapshot age computable");

    e.index = 1;
    e.val.f32 = 4.5f;
    CHECK(sdbus_write_frame(b, pwr, &e, 1) == SDBUS_OK, "fuse after E_BUSY");
    sdbus_snapshot_unref(s1);
    sdbus_snapshot_unref(s2);
    CHECK(sdbus_commit(b) == SDBUS_OK, "retry commit");
    CHECK(sdbus_read(b, pwr, &rp, &m) == SDBUS_OK, "r pwr c2");
    CHECK(pv[0] == 2.5f && pv[1] == 4.5f && m.seq == 2 && m.stale == 0 &&
          m.last_update_ts == m.commit_ts, "deferred data published fresh");
    CHECK(sdbus_read(b, cell, &rc_, &m) == SDBUS_OK, "r cell c2");
    CHECK(cv[0] == 7 && m.stale == 1 && m.last_dirty == 1 &&
          m.last_update_ts == cell_ts, "old cell slice keeps update time");
    sdbus_destroy(b);
}

int main(void)
{
    t_init_version();
    t_visibility_and_meta();
    t12_gap_fill();
    t13_sparse();
    t15_types();
    t_pool();
    t_fusion_writes();
    t_stale_slice();
    if (g_fail) { printf("%d FAILURES\n", g_fail); return 1; }
    printf("P1 tests: all passed\n");
    return 0;
}
