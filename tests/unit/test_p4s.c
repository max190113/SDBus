/* SDBus 静态配置模式测试 — SDBUS_CFG_STATIC_SCHEMA=1 整库编译 +
 * ENOTSUP 契约 + 静态路径全功能回归。
 * 本文件与整个 SDBUS_SRC 在 -DSDBUS_CFG_STATIC_SCHEMA=1 下编译：
 * 编译通过本身 = ABI 面完整（无 #ifdef 挖洞导致的编译错）。 */
#include <sdbus/sdbus_ext.h>
#include "demo_schema.h"
#include <stdio.h>
#include <string.h>

static int g_fail = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); g_fail++; } } \
    while (0)

int main(void)
{
    sdbus_t* b = sdbus_create(&(sdbus_config_t){ .pool_n = 4 });
    CHECK(b != NULL, "create");

    /* 动态注册族 → ENOTSUP（spec 02 §13-3：静态配置不挖 ABI 面） */
    sdbus_domain_desc_t dd = { .name = "cellpack" };
    CHECK(sdbus_register_domain(b, &dd) == NULL, "register_domain stub NULL");
    sdbus_point_desc_t pd[] = { { .name = "x", .type = SDBUS_T_U16 } };
    CHECK(sdbus_register_points(b, NULL, pd, 1) == SDBUS_E_NOTSUP,
          "register_points NOTSUP");

    /* 动态 freeze 不可达：没注册过任何域 → E_INVAL（0 域拒） */
    CHECK(sdbus_freeze(b) == SDBUS_E_INVAL, "dynamic freeze unreachable");

    /* 静态路径全功能 */
    CHECK(sdbus_freeze_static(b, &sdbus_schema_demo) == SDBUS_OK, "freeze_static");
    sdbus_domain_t cell = sdbus_domain_at(b, DEMO_DOM_CELLPACK);
    sdbus_domain_t pwr  = sdbus_domain_at(b, DEMO_DOM_POWER);
    CHECK(cell && pwr, "domain_at");

    sdbus_wr_ent_t e[3] = {
        { .index = 0, .type = SDBUS_T_U16, .val.u16 = 3210, .ts = 1, .quality = 3 },
        { .index = 1, .type = SDBUS_T_I16, .val.i16 = -40,  .ts = 1, .quality = 3 },
        { .index = 2, .type = SDBUS_T_U16, .val.u16 = 77,   .ts = 1, .quality = 3 },
    };
    CHECK(sdbus_write_frame(b, cell, e, 3) == SDBUS_OK, "write");
    CHECK(sdbus_commit(b) == SDBUS_OK, "commit");

    uint8_t vb[64]; uint32_t ts[8]; uint8_t q[8];
    sdbus_read_req_t rq = { .value_buf = vb, .value_cap = sizeof vb,
                            .ts_buf = ts, .ts_cap = 8,
                            .quality_buf = q, .quality_cap = 8 };
    sdbus_read_meta_t m;
    CHECK(sdbus_read(b, cell, &rq, &m) == SDBUS_OK, "read");
    CHECK(sdbusd_cellpack_cell_volt(vb) == 3210, "accessor volt");
    CHECK(sdbusd_cellpack_cell_temp(vb) == -40,  "accessor temp neg");
    CHECK(sdbusd_cellpack_soc(vb) == 77,         "accessor soc");

    CHECK(sdbus_validate(b) == SDBUS_OK, "validate");
    sdbus_stats_t st;
    sdbus_get_stats(b, &st);
    CHECK(st.commits == 1 && st.front_seq == 1, "stats");

    sdbus_destroy(b);     /* LSan：外部 const 不 free 不崩 */

    if (g_fail) { printf("%d FAILURES\n", g_fail); return 1; }
    printf("P4-static tests: all passed\n");
    return 0;
}
