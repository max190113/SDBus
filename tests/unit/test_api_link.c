/* API 链接冒烟测试 — 公共入口"真实调用"覆盖
 *
 * 背景（api-review P1-1）：sdbus_now 曾被误删函数体、只余头文件声明。
 * 静态库零引用不报错 + CI 全绿，消费者链接期才 undefined reference。
 * (void)fn 式"取地址防裁剪"无效 —— 编译器可把未调用的函数指针折
 * 叠掉，只有真实调用才钉住符号。
 *
 * 本测试分两段：
 *   L1 每个公共 API 至少一次真实调用（NULL/非法参拒收路径）
 *   L2 最小 happy path 全链路（create→注册→freeze→写→commit→
 *      读/快照/订阅/观测→deactivate→destroy）
 *
 * 不做时基值断言（沙箱时钟可能恒 0），只做同源单调性。 */
#include <sdbus/sdbus.h>
#include <sdbus/sdbus_ext.h>
#include <stdio.h>
#include <string.h>

#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); return 1; } \
} while (0)

static int g_view_cb_calls;
static int g_view_cb_bad;
static uint32_t g_commit_hook_calls;
static uint64_t g_commit_hook_seq;
static void commit_hook(uint64_t seq, void* udata)
{
    uint32_t* calls = (uint32_t*)udata;
    (*calls)++;
    g_commit_hook_calls++;
    g_commit_hook_seq = seq;
}

static void view_cb(const sdbus_view_t* vw, void* udata)
{
    (void)udata;
    g_view_cb_calls++;
    if (vw->n_points != 2) {
        printf("FAIL: view n_points=%u\n", (unsigned)vw->n_points);
        g_view_cb_bad = 1;
    }
}

int main(void)
{
    /* ---- L1: 全 API 真实调用（NULL/非法参拒收） ---- */
    sdbus_config_t cfg_bad = { .pool_n = 1, .ts_unit = SDBUS_TS_US };
    CHECK(sdbus_create(NULL) == NULL, "create(NULL)");
    CHECK(sdbus_create(&cfg_bad) == NULL, "create(pool_n<3)");

    CHECK(sdbus_freeze(NULL) == SDBUS_E_INVAL, "freeze(NULL)");
    CHECK(sdbus_set_commit_hook(NULL, NULL, NULL) == SDBUS_E_INVAL,
          "set_commit_hook(NULL)");
    CHECK(sdbus_deactivate(NULL) == SDBUS_E_INVAL, "deactivate(NULL)");
    CHECK(sdbus_register_domain(NULL, NULL) == NULL, "register_domain(NULL)");
    CHECK(sdbus_freeze_static(NULL, NULL) == SDBUS_E_INVAL, "freeze_static(NULL)");
    CHECK(sdbus_lookup_domain(NULL, "x") == NULL, "lookup_domain(NULL)");
    CHECK(sdbus_domain_name(NULL, NULL) == NULL, "domain_name(NULL)");
    CHECK(sdbus_domain_points(NULL, NULL) == 0, "domain_points(NULL)");
    CHECK(sdbus_domain_count(NULL) == 0, "domain_count(NULL)");
    CHECK(sdbus_domain_at(NULL, 0) == NULL, "domain_at(NULL)");
    CHECK(sdbus_domain_value_size(NULL, NULL) == 0, "domain_value_size(NULL)");
    CHECK(sdbus_domain_meta_size(NULL, NULL) == 0, "domain_meta_size(NULL)");
    CHECK(sdbus_write_frame(NULL, NULL, NULL, 0) == SDBUS_E_INVAL, "write_frame(NULL)");
    CHECK(sdbus_write_packed(NULL, NULL, 0, 0, NULL, 0, 0, 0)
          == SDBUS_E_INVAL, "write_packed(NULL)");
    CHECK(sdbus_replace_packed(NULL, NULL, NULL, 0, 0, 0)
          == SDBUS_E_INVAL, "replace_packed(NULL)");
    CHECK(sdbus_commit(NULL) == SDBUS_E_INVAL, "commit(NULL)");
    CHECK(sdbus_read(NULL, NULL, NULL, NULL) == SDBUS_E_INVAL, "read(NULL)");
    CHECK(sdbus_read_batch(NULL, NULL, 0, NULL) == SDBUS_E_INVAL, "read_batch(NULL)");
    CHECK(sdbus_sub_init(NULL, NULL, NULL, SDBUS_SUB_UPDATES, 0)
          == SDBUS_E_INVAL, "sub_init(NULL)");
    CHECK(sdbus_poll_copy(NULL, NULL, NULL, 0, NULL) == SDBUS_E_INVAL, "poll_copy(NULL)");
    CHECK(sdbus_poll_view(NULL, NULL, NULL, NULL, NULL) == SDBUS_E_INVAL, "poll_view(NULL)");
    sdbus_get_stats(NULL, NULL);                     /* 防御 no-op */
    sdbus_dump(NULL, NULL);                          /* 防御 no-op */
    CHECK(sdbus_validate(NULL) == SDBUS_E_INVAL, "validate(NULL)");
    sdbus_destroy(NULL);                             /* no-op 契约 */

    uint32_t id = 0xdeadbeef;
    CHECK(sdbus_domain_id(NULL, NULL, &id) == SDBUS_E_INVAL, "domain_id(NULL)");
    sdbus_point_info_t pi;
    CHECK(sdbus_point_info(NULL, NULL, 0, &pi) == SDBUS_E_INVAL, "point_info(NULL)");
    (void)sdbus_now(NULL);                           /* NULL 契约：按 µs 返回 */

    /* ---- L2: 最小 happy path 全链路 ---- */
    sdbus_t* b = sdbus_create(&(sdbus_config_t){ .pool_n = 3 });
    CHECK(b != NULL, "create");
    uint32_t hook_calls = 0;
    CHECK(sdbus_set_commit_hook(b, commit_hook, &hook_calls) == SDBUS_OK,
          "set commit hook");

    sdbus_domain_t dom = sdbus_register_domain(
        b, &(sdbus_domain_desc_t){ .name = "link" });
    CHECK(dom != NULL, "register_domain");
    const sdbus_point_desc_t pts[2] = {
        { "p0", SDBUS_T_U32 }, { "p1", SDBUS_T_U32 },
    };
    CHECK(sdbus_register_points(b, dom, pts, 2) == SDBUS_OK, "register_points");
    CHECK(sdbus_freeze(b) == SDBUS_OK, "freeze");
    CHECK(sdbus_set_commit_hook(b, NULL, NULL) == SDBUS_E_NOTBUILD,
          "commit hook immutable after freeze");

    CHECK(sdbus_lookup_domain(b, "link") == dom, "lookup_domain hit");
    CHECK(sdbus_lookup_domain(b, "nope") == NULL, "lookup_domain miss");
    CHECK(sdbus_domain_id(b, dom, &id) == SDBUS_OK && id == 0, "domain_id");
    const char* nm = sdbus_domain_name(b, dom);
    CHECK(nm && strcmp(nm, "link") == 0, "domain_name");
    CHECK(sdbus_domain_count(b) == 1, "domain_count");
    CHECK(sdbus_domain_points(b, dom) == 2, "domain_points");
    CHECK(sdbus_domain_at(b, 0) == dom, "domain_at");
    CHECK(sdbus_domain_at(b, 1) == NULL, "domain_at oob");
    CHECK(sdbus_point_info(b, dom, 0, &pi) == SDBUS_OK
          && pi.type == SDBUS_T_U32 && pi.value_off == 0
          && pi.name && strcmp(pi.name, "p0") == 0, "point_info");
    CHECK(sdbus_domain_value_size(b, dom) == 2 * sizeof(uint32_t),
          "value_size");
    CHECK(sdbus_domain_meta_size(b, dom) == 2 * sizeof(uint32_t) + 2,
          "meta_size");                              /* ts[2]u32 + q[2]u8 */

    /* 订阅先于首个 commit 建立基准（spec 05 §3） */
    sdbus_sub_t sub;
    CHECK(sdbus_sub_init(b, &sub, NULL, SDBUS_SUB_UPDATES, 0) == SDBUS_OK,
          "sub_init");

    /* 三个写入入口叠加 + 两次提交 */
    const uint32_t whole[2] = { 7, 8 };
    CHECK(sdbus_replace_packed(b, dom, whole, sizeof whole, 1, 1) == SDBUS_OK,
          "replace_packed");
    CHECK(sdbus_commit(b) == SDBUS_OK, "commit 1");
    CHECK(hook_calls == 1 && g_commit_hook_calls == 1 &&
          g_commit_hook_seq == 1, "hook sees first published version");
    sdbus_wr_ent_t e = { .index = 0, .type = SDBUS_T_U32,
                         .val.u32 = 100, .ts = 5, .quality = 3 };
    CHECK(sdbus_write_frame(b, dom, &e, 1) == SDBUS_OK, "write_frame");
    const uint32_t one = 200;
    CHECK(sdbus_write_packed(b, dom, 1, 1, &one, sizeof one, 5, 3) == SDBUS_OK,
          "write_packed");
    CHECK(sdbus_commit(b) == SDBUS_OK, "commit 2");
    CHECK(hook_calls == 2 && g_commit_hook_calls == 2 &&
          g_commit_hook_seq == 2, "hook sees second published version");

    /* 活值读 */
    uint32_t v[2]; uint32_t ts[2]; uint8_t q[2];
    sdbus_read_req_t req = { .value_buf = v, .value_cap = sizeof v,
                             .ts_buf = ts, .ts_cap = 2,
                             .quality_buf = q, .quality_cap = 2 };
    sdbus_read_meta_t meta;
    CHECK(sdbus_read(b, dom, &req, &meta) == SDBUS_OK, "read");
    CHECK(v[0] == 100 && v[1] == 200, "read values");
    CHECK(meta.version.seq == 2, "read seq");
    CHECK(meta.updated_this_seq == 1 && meta.last_dirty == 2,
          "read freshness");

    /* 快照批量复制 */
    sdbus_read_batch_ent_t se = { .dom = dom, .req = req, .meta = &meta };
    sdbus_version_t version;
    CHECK(sdbus_read_batch(b, &se, 1, &version) == SDBUS_OK
          && v[0] == 100 && v[1] == 200 && meta.version.seq == 2
          && version.seq == 2, "read_batch");

    /* 订阅：view 交付一次 → copy 追平（无新版不再交付） */
    g_view_cb_calls = 0;
    sdbus_poll_meta_t pm;
    CHECK(sdbus_poll_view(b, &sub, view_cb, NULL, &pm) == SDBUS_OK
          && pm.delivered == 1 && g_view_cb_calls == 1 && !g_view_cb_bad,
          "poll_view");
    sdbus_poll_ent_t ent = { .dom = dom,
                             .req = { .value_buf = v, .value_cap = sizeof v,
                                      .ts_buf = ts, .ts_cap = 2,
                                      .quality_buf = q, .quality_cap = 2 } };
    CHECK(sdbus_poll_copy(b, &sub, &ent, 1, &pm) == SDBUS_OK
          && pm.delivered == 0 && ent.changed == 0, "poll_copy drained");

    /* 观测面 */
    sdbus_stats_t st;
    sdbus_get_stats(b, &st);
    CHECK(st.front_seq == 2 && st.commits == 2, "get_stats");
    CHECK(sdbus_validate(b) == SDBUS_OK, "validate");
    sdbus_dump(b, NULL);                             /* fp=NULL 防御 no-op */
    uint64_t t0 = sdbus_now(b), t1 = sdbus_now(b);   /* 同源单调 */
    CHECK(t1 >= t0, "now monotonic");

    CHECK(sdbus_deactivate(b) == SDBUS_OK, "deactivate");
    CHECK(sdbus_commit(b) == SDBUS_E_NOTRUN && hook_calls == 2,
          "failed commit does not notify");
    sdbus_destroy(b);
    sdbus_destroy(NULL);                             /* 幂等 no-op 再验 */

    printf("test_api_link: OK (all public entries linked & exercised)\n");
    return 0;
}
