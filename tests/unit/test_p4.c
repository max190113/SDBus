/* SDBus P4 静态 schema 测试 — T19 golden + freeze_static 契约 + 生成代码可用性
 * T19 核心：同一份点表，动态 freeze 现算布局 == freeze_static 装生成表，
 * 逐字段相等。生成端基准 = tools/gen_binding.py 的 compute_layout 翻译，
 * 两侧实现一旦漂移，这里当场失败（生成器 bug 不流到现场）。 */
#include <sdbus/sdbus_ext.h>
#include "sdbus_internal.h"
#include "demo_schema.h"
#include <stdio.h>
#include <string.h>

static int g_fail = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); g_fail++; } } \
    while (0)

static sdbus_wr_ent_t ent(uint32_t i, sdbus_type_t t, uint32_t v)
{
    sdbus_wr_ent_t e = { .index = i, .type = t, .ts = 1, .quality = 3 };
    switch (t) {
    case SDBUS_T_U16: e.val.u16 = (uint16_t)v; break;
    case SDBUS_T_I16: e.val.i16 = (int16_t)v;  break;
    case SDBUS_T_F32: e.val.f32 = (float)v / 2.0f; break;
    default: e.val.u32 = v; break;
    }
    return e;
}

static void wr_commit(sdbus_t* b, sdbus_domain_t d, sdbus_type_t t,
                      uint32_t idx, uint32_t v)
{
    sdbus_wr_ent_t e = ent(idx, t, v);
    CHECK(sdbus_write_frame(b, d, &e, 1) == SDBUS_OK, "p4 write");
    CHECK(sdbus_commit(b) == SDBUS_OK, "p4 commit");
}

/* ---- T19 golden：动态现算 == 静态生成表，逐字段 ---- */
static void t19_golden(void)
{
    sdbus_t* a = sdbus_create(&(sdbus_config_t){ .pool_n = 4 });  /* 动态 */
    sdbus_t* b = sdbus_create(&(sdbus_config_t){ .pool_n = 4 });  /* 静态 */
    CHECK(a && b, "T19 create");
    CHECK(sdbus_schema_demo_init(a) == SDBUS_OK, "T19 schema_init（动态注册）");
    CHECK(sdbus_freeze(a) == SDBUS_OK, "T19 freeze A");
    CHECK(sdbus_freeze_static(b, &sdbus_schema_demo) == SDBUS_OK,
          "T19 freeze_static B");

    CHECK(a->n_domains == b->n_domains, "T19 n_domains");
    CHECK(a->data_size == b->data_size, "T19 data_size");

    for (uint32_t i = 0; i < a->n_domains; i++) {
        sdbus_domain_t da = &a->domains[i], db = &b->domains[i];
        CHECK(strcmp(da->name, db->name) == 0, "T19 domain name");
        CHECK(da->n_points == db->n_points, "T19 n_points");
        CHECK(da->region.value_off   == db->region.value_off,   "T19 value_off");
        CHECK(da->region.value_size  == db->region.value_size,  "T19 value_size");
        CHECK(da->region.ts_off      == db->region.ts_off,      "T19 ts_off");
        CHECK(da->region.quality_off == db->region.quality_off, "T19 quality_off");
        for (uint32_t p = 0; p < da->n_points; p++) {
            CHECK(da->types[p] == db->types[p], "T19 point type");
            CHECK(da->pnames && db->pnames &&
                  strcmp(da->pnames[p], db->pnames[p]) == 0, "T19 point name");
        }
    }

    /* 行为等价：同写入序列 → 两边都能走完写读路径（布局一致的运行期证明
 * 更细的逐字段值比对在 t_generated_code 用生成访问器做） */
    sdbus_domain_t ca = sdbus_lookup_domain(a, "cellpack");
    sdbus_domain_t cb = sdbus_lookup_domain(b, "cellpack");
    CHECK(ca && cb, "T19 lookup both");
    wr_commit(a, ca, SDBUS_T_U16, 0, 3201);
    wr_commit(b, cb, SDBUS_T_U16, 0, 3201);

    sdbus_destroy(a);
    sdbus_destroy(b);     /* static_layout 路径：LSan 验证不 free 外部 const */
}

/* ---- freeze_static 契约与错误路径 ---- */static void t_static_contract(void)
{
    sdbus_t* b = sdbus_create(&(sdbus_config_t){ .pool_n = 4 });
    CHECK(b != NULL, "sc create");

    CHECK(sdbus_freeze_static(NULL, &sdbus_schema_demo) == SDBUS_E_INVAL,
          "sc NULL bus");
    CHECK(sdbus_freeze_static(b, NULL) == SDBUS_E_INVAL, "sc NULL layout");

    /* 动态注册过 → 拒（静态/动态不混用） */
    CHECK(sdbus_schema_demo_init(b) == SDBUS_OK, "sc dynamic reg");
    CHECK(sdbus_freeze_static(b, &sdbus_schema_demo) == SDBUS_E_INVAL,
          "sc rejects mixed");

    /* 坏表变体：局部拷贝改字段 */
    sdbus_destroy(b);
    b = sdbus_create(&(sdbus_config_t){ .pool_n = 4 });

    /* 坏表变体：基于生成表浅拷贝改一个字段 */
    sdbus_layout_dom_t doms[2];
    memcpy(doms, sdbus_schema_demo.doms, sizeof doms);
    sdbus_layout_t lay = { 2, sdbus_schema_demo.data_size, doms };

    doms[0].value_size += 2;                       /* 点尺寸和不等 */
    CHECK(sdbus_freeze_static(b, &lay) == SDBUS_E_INVAL, "sc vsz mismatch");
    doms[0].value_size -= 2;

    doms[1].value_off = doms[0].quality_off;       /* 区间重叠 */
    CHECK(sdbus_freeze_static(b, &lay) == SDBUS_E_INVAL, "sc overlap");
    doms[1].value_off = sdbus_schema_demo.doms[1].value_off;

    lay.data_size = 8;                             /* 越界 */
    CHECK(sdbus_freeze_static(b, &lay) == SDBUS_E_INVAL, "sc out of bounds");
    lay.data_size = sdbus_schema_demo.data_size;

    doms[0].name = "";                             /* 空名 */
    CHECK(sdbus_freeze_static(b, &lay) == SDBUS_E_INVAL, "sc empty name");
    doms[0].name = sdbus_schema_demo.doms[0].name;

    /* 正常装配 → 状态机路径 */
    CHECK(sdbus_freeze_static(b, &lay) == SDBUS_OK, "sc freeze ok");
    CHECK(sdbus_freeze(b) == SDBUS_E_NOTBUILD, "sc freeze while RUN → NOTBUILD");
    CHECK(sdbus_register_domain(b, &(sdbus_domain_desc_t){ .name = "x" })
          == NULL, "sc register rejected in RUN");
    CHECK(sdbus_freeze_static(b, &sdbus_schema_demo) == SDBUS_E_NOTBUILD,
          "sc reject while RUN");

    /* deactivate → 同表重装（re-freeze 静态版）。且此刻动态 freeze
     * 也必须被 static_layout 守卫拒掉（静态装配过的 bus 终生不走
     * compute_layout，杜绝两种布局来源混装） */
    CHECK(sdbus_deactivate(b) == SDBUS_OK, "sc deactivate");
    CHECK(sdbus_freeze(b) == SDBUS_E_INVAL, "sc freeze rejected after static");
    CHECK(sdbus_freeze_static(b, &sdbus_schema_demo) == SDBUS_OK,
          "sc re-freeze same table");
    CHECK(sdbus_validate(b) == SDBUS_OK, "sc validate after refreeze");

    sdbus_destroy(b);

    /* NULL doms / 0 域 / 超配额 */
    sdbus_t* c = sdbus_create(&(sdbus_config_t){ .pool_n = 4 });
    CHECK(sdbus_freeze_static(c, &(sdbus_layout_t){ 0, 0, NULL })
          == SDBUS_E_INVAL, "sc zero domains");
    sdbus_destroy(c);
}

/* ---- 生成代码端到端：特化访问器 + 观测联动 ---- */
static void t_generated_code(void)
{
    sdbus_t* b = sdbus_create(&(sdbus_config_t){ .pool_n = 4 });
    CHECK(sdbus_freeze_static(b, &sdbus_schema_demo) == SDBUS_OK, "gc freeze");
    sdbus_domain_t cell = sdbus_domain_at(b, DEMO_DOM_CELLPACK);
    sdbus_domain_t pwr  = sdbus_domain_at(b, DEMO_DOM_POWER);
    CHECK(cell && pwr, "gc domain_at by generated id");

    /* 写满三点 + 提交（I16 负温走负值路径） */
    sdbus_wr_ent_t e[3] = {
        { .index = 0, .type = SDBUS_T_U16, .val.u16 = 3210, .ts = 1, .quality = 3 },
        { .index = 1, .type = SDBUS_T_I16, .val.i16 = -40,  .ts = 1, .quality = 3 },
        { .index = 2, .type = SDBUS_T_U16, .val.u16 = 77,   .ts = 1, .quality = 3 },
    };
    CHECK(sdbus_write_frame(b, cell, e, 3) == SDBUS_OK, "gc write");
    CHECK(sdbus_commit(b) == SDBUS_OK, "gc commit");

    uint8_t vb[64]; uint32_t ts[8]; uint8_t q[8];
    sdbus_read_req_t rq = { .value_buf = vb, .value_cap = sizeof vb,
                            .ts_buf = ts, .quality_buf = q };
    sdbus_read_meta_t m;
    CHECK(sdbus_read(b, cell, &rq, &m) == SDBUS_OK, "gc read");
    CHECK(sdbusd_cellpack_cell_volt(vb) == 3210, "gc accessor u16");
    CHECK(sdbusd_cellpack_cell_temp(vb) == -40,   "gc accessor i16 neg");
    CHECK(sdbusd_cellpack_soc(vb) == 77,          "gc accessor soc");

    /* 访问器内嵌偏移 == point_info 报信偏移（生成器 ↔ 运行时互检） */
    sdbus_point_info_t info;
    CHECK(sdbus_point_info(b, cell, 0, &info) == SDBUS_OK
          && info.value_off == 0, "gc off via API==gen[0]");
    CHECK(sdbus_point_info(b, cell, 1, &info) == SDBUS_OK
          && info.value_off == 2, "gc off via API==gen[1]");
    CHECK(sdbus_point_info(b, cell, 2, &info) == SDBUS_OK
          && info.value_off == 4, "gc off via API==gen[2]");

    /* 点名透出（生成 sdbn 数组 → point_info） */
    sdbus_point_info_t pi;
    CHECK(sdbus_point_info(b, cell, 0, &pi) == SDBUS_OK && pi.name &&
          strcmp(pi.name, "cell_volt") == 0, "gc point name via introspect");
    CHECK(sdbus_validate(b) == SDBUS_OK, "gc validate");
    sdbus_stats_t st;
    sdbus_get_stats(b, &st);
    CHECK(st.commits == 1 && st.front_seq == 1, "gc stats counts");
    sdbus_destroy(b);
}

int main(void)
{
    t19_golden();
    t_static_contract();
    t_generated_code();

    if (g_fail) { printf("%d FAILURES\n", g_fail); return 1; }
    printf("P4 tests: all passed\n");
    return 0;
}
