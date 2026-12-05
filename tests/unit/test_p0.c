/* SDBus P0 测试 — T7 状态机 / T8 伪 handle / T9 名字表（spec 02 §10）
 * 编译带 ASan+UBSan（CMake 已注入）。极简框架，P2 再换 stdint 级压测。 */
#include <sdbus/sdbus.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <inttypes.h>

static int g_fail = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); g_fail++; } \
} while (0)

static const sdbus_point_desc_t k_u16_pts[] = {
    { "cell_volt",  SDBUS_T_U16 }, { "cell_temp", SDBUS_T_I16 },
    { "soc",        SDBUS_T_U16 },
};
static const sdbus_point_desc_t k_f32_pts[] = {
    { "pack_p", SDBUS_T_F32 }, { "pack_i", SDBUS_T_F32 },
};

/* 构建一个标准两域实例 */
static sdbus_t* build_std(void)
{
    sdbus_t* b = sdbus_create(&(sdbus_config_t){ .pool_n = 4 });
    if (!b) return NULL;
    sdbus_domain_t d0 = sdbus_register_domain(b,
        &(sdbus_domain_desc_t){ .name = "cellpack" });
    sdbus_domain_t d1 = sdbus_register_domain(b,
        &(sdbus_domain_desc_t){ .name = "power" });
    if (!d0 || !d1) return NULL;
    if (sdbus_register_points(b, d0, k_u16_pts, 3)) return NULL;
    if (sdbus_register_points(b, d1, k_f32_pts, 2)) return NULL;
    return b;
}

/* ---- T7 状态机 ---- */
static void t7_state_machine(void)
{
    sdbus_t* b = build_std();
    CHECK(b != NULL, "create+register");

    /* BUILD 态调用运行期 API → NOTRUN */
    CHECK(sdbus_commit(b) == SDBUS_E_NOTRUN, "commit before freeze = NOTRUN");
    CHECK(sdbus_read(b, sdbus_domain_at(b, 0),
                     NULL, NULL) == SDBUS_E_NOTRUN, "read before freeze");
    CHECK(sdbus_deactivate(b) == SDBUS_E_NOTRUN, "deactivate in BUILD");

    /* freeze 成功 → RUN */
    CHECK(sdbus_freeze(b) == SDBUS_OK, "freeze ok");
    CHECK(sdbus_freeze(b) == SDBUS_E_NOTBUILD, "double freeze = NOTBUILD");
    CHECK(sdbus_deactivate(b) == SDBUS_OK, "deactivate in RUN");
    CHECK(sdbus_deactivate(b) == SDBUS_E_NOTRUN, "double deactivate");
    CHECK(sdbus_read(b, sdbus_domain_at(b, 0),
                     NULL, NULL) == SDBUS_E_NOTRUN, "read in BUILD = NOTRUN");
    CHECK(sdbus_freeze(b) == SDBUS_OK, "re-freeze");
    CHECK(sdbus_register_domain(b,
        &(sdbus_domain_desc_t){ .name = "late" }) == NULL,
        "register after RUN rejected");
    sdbus_destroy(b);

    /* 空实例 freeze 拒绝 */
    sdbus_t* e = sdbus_create(&(sdbus_config_t){ 0 });
    CHECK(sdbus_freeze(e) == SDBUS_E_INVAL, "empty freeze rejected");
    sdbus_destroy(e);

    /* 零点域 freeze 拒绝（注册了域但没注册点） */
    sdbus_t* z = sdbus_create(&(sdbus_config_t){ 0 });
    sdbus_register_domain(z, &(sdbus_domain_desc_t){ .name = "bare" });
    CHECK(sdbus_freeze(z) == SDBUS_E_INVAL, "domain-without-points rejected");
    sdbus_destroy(z);

    /* 参数错误 */
    CHECK(sdbus_create(NULL) == NULL, "create(NULL)");
    CHECK(sdbus_create(&(sdbus_config_t){ .ts_unit = 99 }) == NULL,
          "bad ts_unit");
}

/* ---- T8 伪 handle ---- */
static void t8_bad_handle(void)
{
    sdbus_t* b = build_std();
    CHECK(b && sdbus_freeze(b) == SDBUS_OK, "setup");

    /* 错位 magic：指向合法内存但 magic 不对（栈上伪造）+ 界外指针 */
    struct sdbus_domain_s* fake = (struct sdbus_domain_s*)(void*)&g_fail;
    CHECK(sdbus_domain_name(b, fake) == NULL, "garbage handle");
    CHECK(sdbus_domain_name(b, NULL) == NULL, "NULL handle");
    CHECK(sdbus_domain_name(b, (sdbus_domain_t)(uintptr_t)0xdeadbeef) == NULL,
          "wild pointer");
    CHECK(sdbus_domain_points(b, (sdbus_domain_t)(uintptr_t)0x1) == 0,
          "misaligned handle");
    CHECK(sdbus_domain_name(NULL, sdbus_domain_at(b, 0)) == NULL,
          "NULL bus");

    /* 好数据不受影响 */
    sdbus_domain_t d = sdbus_lookup_domain(b, "cellpack");
    CHECK(d && strcmp(sdbus_domain_name(b, d), "cellpack") == 0,
          "good handle still works");
    CHECK(sdbus_domain_points(b, d) == 3, "points count");
    sdbus_destroy(b);
}

/* ---- T9 名字表 ---- */
static void t9_nametab(void)
{
    sdbus_t* b = build_std();
    CHECK(b && sdbus_freeze(b) == SDBUS_OK, "setup");

    CHECK(sdbus_lookup_domain(b, "cellpack") != NULL, "hit 1");
    CHECK(sdbus_lookup_domain(b, "power") != NULL, "hit 2");
    CHECK(sdbus_lookup_domain(b, "nope") == NULL, "miss");
    CHECK(sdbus_lookup_domain(b, "") == NULL, "empty name");
    CHECK(sdbus_lookup_domain(b, "cellpac") == NULL, "prefix neq hit");
    CHECK(sdbus_lookup_domain(NULL, "x") == NULL, "NULL bus lookup");

    char toolong[SDBUS_NAME_MAX + 2];
    memset(toolong, 'a', sizeof toolong - 1);
    toolong[sizeof toolong - 1] = 0;
    CHECK(sdbus_lookup_domain(b, toolong) == NULL, "toolong rejected");

    /* 重名域 freeze 拒绝（nametab 构建期发现） */
    sdbus_t* r = sdbus_create(&(sdbus_config_t){ 0 });
    sdbus_register_domain(r, &(sdbus_domain_desc_t){ .name = "dup" });
    sdbus_register_domain(r, &(sdbus_domain_desc_t){ .name = "dup" });
    CHECK(sdbus_freeze(r) == SDBUS_E_INVAL, "duplicate name rejected");
    sdbus_destroy(r);

    /* 域名超长注册拒绝 */
    sdbus_t* l = sdbus_create(&(sdbus_config_t){ 0 });
    CHECK(sdbus_register_domain(l,
        &(sdbus_domain_desc_t){ .name = toolong }) == NULL,
        "toolong register rejected");
    sdbus_destroy(l);

    /* 内省自洽（T18 提前跑通 P0 部分）：偏移累加 == value_size */
    sdbus_domain_t d = sdbus_lookup_domain(b, "cellpack");
    sdbus_point_info_t pi;
    size_t total = 0;
    for (uint32_t i = 0; i < 3; i++) {
        CHECK(sdbus_point_info(b, d, i, &pi) == SDBUS_OK, "point_info");
        CHECK(pi.value_off == total, "dense offset");
        total += (pi.type == SDBUS_T_U16 || pi.type == SDBUS_T_I16) ? 2 : 0;
    }
    CHECK(total == sdbus_domain_value_size(b, d), "offset sum == value_size");
    CHECK(sdbus_domain_meta_size(b, d) == 3 * 4 + 3 * 1, "meta size");
    sdbus_destroy(b);
}

static void t_domain_capacity(void)
{
    sdbus_t* b = sdbus_create(&(sdbus_config_t){ .pool_n = 4 });
    CHECK(b != NULL, "create max-domain instance");
    if (!b) return;
    const sdbus_point_desc_t point = { "value", SDBUS_T_U32 };
    char name[16];
    for (uint32_t i = 0; i < SDBUS_MAX_DOMAINS; ++i) {
        snprintf(name, sizeof name, "domain%" PRIu32, i);
        sdbus_domain_t d = sdbus_register_domain(
            b, &(sdbus_domain_desc_t){ .name = name });
        CHECK(d != NULL, "register domain within configured capacity");
        CHECK(sdbus_register_points(b, d, &point, 1) == SDBUS_OK,
              "register point within configured capacity");
    }
    CHECK(sdbus_freeze(b) == SDBUS_OK, "freeze max-domain instance");
    for (uint32_t i = 0; i < SDBUS_MAX_DOMAINS; ++i) {
        snprintf(name, sizeof name, "domain%" PRIu32, i);
        sdbus_domain_t d = sdbus_lookup_domain(b, name);
        sdbus_point_info_t info;
        CHECK(d != NULL, "lookup domain within configured capacity");
        CHECK(sdbus_point_info(b, d, 0, &info) == SDBUS_OK &&
                  info.type == SDBUS_T_U32,
              "domain point data remains intact");
    }
    sdbus_destroy(b);
}

int main(void)
{
    t7_state_machine();
    t8_bad_handle();
    t9_nametab();
    t_domain_capacity();
    if (g_fail) { printf("%d FAILURES\n", g_fail); return 1; }
    printf("P0 tests: all passed\n");
    return 0;
}
