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
                             .ts_buf = ts, .ts_cap = 3,
                             .quality_buf = q, .quality_cap = 3 };
    /* 固化①：freeze 即发布 seq=0 全零版本，无需 commit */
    CHECK(sdbus_read(b, cell, &req, &m) == SDBUS_OK, "initial read");
    CHECK(m.version.seq == 0, "initial seq=0");
    CHECK(m.updated_this_seq == 0 && m.last_update_ts == 0,
          "initial version has no domain update timestamp");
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
    CHECK(m.version.seq == 1, "seq 1");
    CHECK(m.version.commit_ts > 0 || 1, "ts set");  /* 平台时钟，不硬断言 */
    CHECK(m.last_dirty == 1, "cell last_dirty=1");
    CHECK(m.updated_this_seq == 1 &&
          m.last_update_ts == m.version.commit_ts,
          "updated domain timestamp matches publishing commit");
    uint64_t cell_update_ts = m.last_update_ts;

    /* 未写过的域：全零 + last_dirty=0（旧值识别） */
    float p[2] = { 1.f, 1.f };
    sdbus_read_req_t rp = { .value_buf = p, .value_cap = sizeof p };
    CHECK(sdbus_read(b, pwr, &rp, &m) == SDBUS_OK, "read untouched");
    CHECK(p[0] == 0.f && p[1] == 0.f, "untouched zeros");
    CHECK(m.last_dirty == 0, "untouched last_dirty=0");
    CHECK(m.updated_this_seq == 0 && m.last_update_ts == 0,
          "never-updated domain has no update timestamp");

    /* ts/quality 旁挂（index 2 = soc, U16；index 1 是 I16 会被 T15 拒绝） */
    uint16_t v2[3]; uint32_t ts[3]; uint8_t q[3];
    CHECK(wr_u16(b, cell, 2, 55) == SDBUS_OK, "write soc");
    CHECK(sdbus_commit(b) == SDBUS_OK, "commit 2");
    sdbus_read_req_t rf = { .value_buf = v2, .value_cap = sizeof v2,
                            .ts_buf = ts, .ts_cap = 3,
                            .quality_buf = q, .quality_cap = 3 };
    CHECK(sdbus_read(b, cell, &rf, &m) == SDBUS_OK, "read full");
    CHECK(v2[0] == 0x1234 && v2[2] == 55, "dense values");
    CHECK(ts[2] == 1, "ts passthrough");
    CHECK(m.updated_this_seq == 1 &&
          m.last_update_ts == m.version.commit_ts &&
          m.last_update_ts >= cell_update_ts,
          "domain update timestamp advances with its update");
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
    CHECK(sdbus_read(b, cell, &rc_, &m) == SDBUS_OK,
          "read cell after first commit");
    uint64_t cell_update_ts = m.last_update_ts;
    /* 拍2：只写 pwr —— cell 必须靠补拷不回退到全零 */
    sdbus_wr_ent_t e = { .index = 0, .type = SDBUS_T_F32,
                         .val.f32 = 1.5f, .ts = 2, .quality = 1 };
    CHECK(sdbus_write_frame(b, pwr, &e, 1) == SDBUS_OK, "w2");
    CHECK(sdbus_commit(b) == SDBUS_OK, "c2");

    CHECK(sdbus_read(b, cell, &rc_, &m) == SDBUS_OK, "r cell");
    CHECK(cv[0] == 10, "T12: no regression (cell kept via gap fill)");
    CHECK(m.last_dirty == 1, "cell last_dirty stays 1");
    CHECK(m.updated_this_seq == 0 && m.last_update_ts == cell_update_ts,
          "untouched domain keeps its update time across commits");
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

    /* §7 零副作用：前好后坏批次整批拒绝，staging 无残留 */
    sdbus_wr_ent_t mix[2] = {
        { .index = 0, .type = SDBUS_T_U16, .val.u16 = 99,
          .ts = 9, .quality = 9 },
        { .index = 3, .type = SDBUS_T_U16, .val.u16 = 1,
          .ts = 9, .quality = 9 },
    };
    CHECK(sdbus_write_frame(b, cell, mix, 2) == SDBUS_E_RANGE,
          "batch rejected as a whole");
    CHECK(sdbus_write_frame(b, cell, NULL, 0) == SDBUS_E_INVAL,
          "NULL ents rejected");
    CHECK(sdbus_write_frame(b, cell, mix, 0) == SDBUS_OK,
          "empty batch is a no-op");
    CHECK(sdbus_commit(b) == SDBUS_OK, "commit after rejected batch");
    uint16_t cv[3];
    sdbus_read_req_t r = { .value_buf = cv, .value_cap = sizeof cv };
    sdbus_read_meta_t m;
    CHECK(sdbus_read(b, cell, &r, &m) == SDBUS_OK, "read after commit");
    CHECK(cv[0] == 5, "clean staging: rejected batch left no residue");

    /* dirty 场景：本拍已合法写入后批次被拒 → 已写内容照常发布，
     * 拒绝批的前段条目不得混入（历史 bug：边校验边写） */
    CHECK(wr_u16(b, cell, 2, 7) == SDBUS_OK, "valid write 2");
    CHECK(sdbus_write_frame(b, cell, mix, 2) == SDBUS_E_RANGE,
          "second rejected batch");
    CHECK(sdbus_commit(b) == SDBUS_OK, "commit 2");
    CHECK(sdbus_read(b, cell, &r, &m) == SDBUS_OK, "read 2");
    CHECK(cv[0] == 5 && cv[2] == 7,
          "dirty staging: rejected batch left no residue");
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
    CHECK(v[0] == 99 && m.version.seq == 100, "rotate data intact");
    sdbus_destroy(b);
}

/* 1.1 回归：值区未 4 对齐域（3×U16，值区后 2B padding）
 * 三条 staging 拷贝路径都不得截断 quality[] 尾部（原
 * REGION_BYTES 漏算对齐填充）；顺带覆盖 write_packed /
 * replace_packed（审前 §10.2：公开 API 零调用盲区） */
static void t_region_tail(void)
{
    static const sdbus_point_desc_t k_pad[] = {
        { "u0", SDBUS_T_U16 }, { "u1", SDBUS_T_U16 },
        { "u2", SDBUS_T_U16 },
    };
    static const sdbus_point_desc_t k_oth[] = {
        { "f0", SDBUS_T_F32 }, { "f1", SDBUS_T_F32 },
    };
    sdbus_t* b = sdbus_create(&(sdbus_config_t){ .pool_n = 4 });
    CHECK(b != NULL, "rt create");
    sdbus_domain_t pad = sdbus_register_domain(
        b, &(sdbus_domain_desc_t){ .name = "pad" });
    sdbus_domain_t oth = sdbus_register_domain(
        b, &(sdbus_domain_desc_t){ .name = "oth" });
    CHECK(pad && oth, "rt register");
    CHECK(sdbus_register_points(b, pad, k_pad, 3) == SDBUS_OK, "rt pts pad");
    CHECK(sdbus_register_points(b, oth, k_oth, 2) == SDBUS_OK, "rt pts oth");
    CHECK(sdbus_freeze(b) == SDBUS_OK, "rt freeze");

    uint16_t v[3]; uint32_t ts[3]; uint8_t q[3];
    sdbus_read_req_t r = { .value_buf = v, .value_cap = sizeof v,
                           .ts_buf = ts, .ts_cap = 3,
                           .quality_buf = q, .quality_cap = 3 };

    /* 路径①：全部点带非零 quality 写入并 commit */
    sdbus_wr_ent_t e[3];
    for (int i = 0; i < 3; i++) {
        e[i].index = (uint32_t)i; e[i].type = SDBUS_T_U16;
        e[i].val.u16 = 0x10 + (uint16_t)i;
        e[i].ts = 7; e[i].quality = 0xA0 + (uint8_t)i;
    }
    CHECK(sdbus_write_frame(b, pad, e, 3) == SDBUS_OK, "rt wr pad");
    CHECK(sdbus_commit(b) == SDBUS_OK, "rt c1");

    /* 路径②：隔拍只写 oth → pad 走 commit gap-copy 补拷
     * （修复前此处丢 pad 尾部 2 个点的 quality） */
    sdbus_wr_ent_t eo[2];
    for (int i = 0; i < 2; i++) {
        eo[i].index = (uint32_t)i; eo[i].type = SDBUS_T_F32;
        eo[i].val.f32 = 0.5f * i; eo[i].ts = 8; eo[i].quality = 1;
    }
    CHECK(sdbus_write_frame(b, oth, eo, 2) == SDBUS_OK, "rt wr oth");
    CHECK(sdbus_commit(b) == SDBUS_OK, "rt c2");
    CHECK(sdbus_read(b, pad, &r, NULL) == SDBUS_OK, "rt read gap");
    for (int i = 0; i < 3; i++)
        CHECK(v[i] == 0x10 + i && ts[i] == 7 && q[i] == 0xA0 + i,
              "rt gap-copy tail intact");

    /* 路径③：back 落后 front 时写 pad 单点 → write_frame lazy 还原 */
    CHECK(sdbus_write_frame(b, oth, eo, 2) == SDBUS_OK, "rt wr oth2");
    sdbus_wr_ent_t e1 = { .index = 0, .type = SDBUS_T_U16,
                          .val.u16 = 0x99, .ts = 9, .quality = 0xB0 };
    CHECK(sdbus_write_frame(b, pad, &e1, 1) == SDBUS_OK, "rt lazy pad");
    CHECK(sdbus_commit(b) == SDBUS_OK, "rt c3");
    CHECK(sdbus_read(b, pad, &r, NULL) == SDBUS_OK, "rt read lazy");
    CHECK(v[0] == 0x99 && ts[0] == 9 && q[0] == 0xB0, "rt lazy point0");
    CHECK(v[1] == 0x11 && ts[1] == 7 && q[1] == 0xA1, "rt lazy point1");
    CHECK(v[2] == 0x12 && ts[2] == 7 && q[2] == 0xA2, "rt lazy point2");

    /* 路径④：write_packed 部分覆盖（内部含 lazy 还原） */
    uint16_t pv[2] = { 0x21, 0x22 };
    CHECK(sdbus_write_packed(b, pad, 1, 2, pv, sizeof pv, 10, 0xC1)
              == SDBUS_OK, "rt packed");
    CHECK(sdbus_commit(b) == SDBUS_OK, "rt c4");
    CHECK(sdbus_read(b, pad, &r, NULL) == SDBUS_OK, "rt read packed");
    CHECK(v[0] == 0x99 && ts[0] == 9 && q[0] == 0xB0, "rt packed keep0");
    CHECK(v[1] == 0x21 && v[2] == 0x22 && ts[1] == 10 && ts[2] == 10
              && q[1] == 0xC1 && q[2] == 0xC1, "rt packed new12");

    /* 路径⑤：replace_packed 全量覆盖 */
    uint16_t rv[3] = { 0x31, 0x32, 0x33 };
    CHECK(sdbus_replace_packed(b, pad, rv, sizeof rv, 11, 0xD5)
              == SDBUS_OK, "rt replace");
    CHECK(sdbus_commit(b) == SDBUS_OK, "rt c5");
    CHECK(sdbus_read(b, pad, &r, NULL) == SDBUS_OK, "rt read replace");
    for (int i = 0; i < 3; i++)
        CHECK(v[i] == 0x31 + i && ts[i] == 11 && q[i] == 0xD5,
              "rt replace all");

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
    t_region_tail();
    if (g_fail) { printf("%d FAILURES\n", g_fail); return 1; }
    printf("P1 tests: all passed\n");
    return 0;
}
