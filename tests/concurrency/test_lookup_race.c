/* SDBus 控制面并发窗口回归（lookup × re-freeze，追加审计发现）
 *
 * 公开 API 层面复现（组织与 test_p2/test_stats_race 相同：
 * 本 target = ASan+UBSan 骨架，并发序由 scripts/run_tsan.sh 的
 * TSan pass 覆盖；修复前该场景 TSan 报 pub_gen 数据竞争、
 * ASan 高概率 slots use-after-free）：
 *   T-lr1 读者线程循环 lookup("cell") × 构建线程循环
 *        deactivate→freeze（布局不变，走 pool_reset 复用路径）
 *        （修复前：freeze 的 nametab_build free+realloc slots
 *         与并发 probe 竞争 = UAF；pub_gen plain 写读 = 竞争）
 *   T-lr2 BUILD 窗口语义：门控 RUN 后 lookup 返回 NULL 而非旧表
 * oracle：命中结果域名一致；freeze 循环全成功（q_refs drain
 *        无超时）；收尾终态查询命中
 * tick 计数驱动、无 sleep 依赖，CI 稳定。 */
#include <sdbus/sdbus.h>
#include <sdbus/sdbus_ext.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static _Atomic int g_stop = 0;
static _Atomic int g_fail = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); \
                   atomic_fetch_add(&g_fail, 1); } } while (0)

#define NCYC 20000

static sdbus_t*       g_bus;
static sdbus_domain_t g_dom;

static const sdbus_point_desc_t k_pts[2] = {
    { "v0", SDBUS_T_U16 }, { "v1", SDBUS_T_U16 },
};

static void* reader(void* p)
{
    (void)p;
    while (!atomic_load(&g_stop)) {
        sdbus_domain_t d = sdbus_lookup_domain(g_bus, "cell");
        /* NULL 仅合法出现在 BUILD 门控窗口（name 恒定非空、
         * RUN 态必命中）；命中则域名必须一致 */
        if (d)
            CHECK(strcmp(sdbus_domain_name(g_bus, d), "cell") == 0,
                  "hit name mismatch");
    }
    return NULL;
}

static void* stats_reader(void* p)
{
    (void)p;
    while (!atomic_load(&g_stop)) {
        sdbus_stats_t st;
        sdbus_get_stats(g_bus, &st);
        CHECK(st.pinned <= 4, "stats pinned sane");
    }
    return NULL;
}

int main(void)
{
    g_bus = sdbus_create(&(sdbus_config_t){ .pool_n = 4 });
    CHECK(g_bus, "create");

    sdbus_domain_desc_t dd = { .name = "cell" };
    g_dom = sdbus_register_domain(g_bus, &dd);
    CHECK(g_dom, "register");
    CHECK(sdbus_register_points(g_bus, g_dom, k_pts, 2) == SDBUS_OK, "pts");
    CHECK(sdbus_freeze(g_bus) == SDBUS_OK, "freeze");

    pthread_t rd, srd;
    CHECK(pthread_create(&rd, NULL, reader, NULL) == 0, "thr");
    CHECK(pthread_create(&srd, NULL, stats_reader, NULL) == 0, "stats thr");

    /* 构建线程：re-freeze 循环（q_refs drain 亚微秒级查询，
     * 不应出现 E_BUSY；出现即配对协议退化） */
    for (int i = 0; i < NCYC; i++) {
        CHECK(sdbus_deactivate(g_bus) == SDBUS_OK, "deactivate");
        sdbus_status_t rc = sdbus_freeze(g_bus);
        CHECK(rc == SDBUS_OK, "freeze in cycle");
        if (rc != SDBUS_OK) break;
    }
    atomic_store(&g_stop, 1);
    pthread_join(rd, NULL);
    pthread_join(srd, NULL);

    /* 终态：RUN 下查询必须命中且句柄稳定 */
    CHECK(sdbus_lookup_domain(g_bus, "cell") == g_dom, "post-join hit");

    sdbus_destroy(g_bus);

    if (atomic_load(&g_fail)) { printf("FAILED\n"); return 1; }
    printf("test_lookup_race: all ok\n");
    return 0;
}
