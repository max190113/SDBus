/* SDBus 并发观测/订阅入口竞争回归（api-review §7.1/§7.2）
 *
 * 公开 API 层面复现（TSan 主战场；组织与 test_p2 相同：
 * 本 target = ASan+UBSan 骨架，并发序由 scripts/run_tsan.sh 的
 * TSan pass 覆盖）：
 *   T-sr1 并发 get_stats × 写者 commit
 *        （修复前：front->seq / n_commits / back 三处数据竞争）
 *   T-sr2 并发 sub_init × 写者 commit
 *        （修复前：无 pin 读 front->seq）
 * oracle：front_seq / commits 采样单调不减；
 *         收尾全量核对（commits+busy == 写次数、终值一致）
 * tick 计数驱动、无 sleep 依赖，CI 稳定。 */
#include <sdbus/sdbus.h>
#include <sdbus/sdbus_ext.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>

static _Atomic int g_done = 0;
static _Atomic int g_fail = 0;
static _Atomic long g_last_ok = -1;   /* 最后一次成功 commit 的 tick */

#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); \
                   atomic_fetch_add(&g_fail, 1); } } while (0)

#define NTICK 20000
#define NBASE 1000

static sdbus_t*       g_bus;
static sdbus_domain_t g_dom;

static const sdbus_point_desc_t k_can[4] = {
    { "c0", SDBUS_T_U16 }, { "c1", SDBUS_T_U16 },
    { "c2", SDBUS_T_U16 }, { "c3", SDBUS_T_U16 },
};

static void* writer(void* p)
{
    (void)p;
    sdbus_wr_ent_t e[4];
    for (long i = 0; i < NTICK; i++) {
        for (int j = 0; j < 4; j++) {
            e[j].index   = (uint32_t)j;
            e[j].type    = SDBUS_T_U16;
            e[j].val.u16 = (uint16_t)(NBASE + i);
            e[j].ts      = 1;
            e[j].quality = 4;
        }
        sdbus_write_frame(g_bus, g_dom, e, 4);
        /* E_BUSY 下本次 tick 数据不发布（commit 即发布单元）；
         * 记录最后成功 tick，终帧值以它为准（而非 commits 计数） */
        if (sdbus_commit(g_bus) == SDBUS_OK)
            atomic_store(&g_last_ok, i);
    }
    atomic_store(&g_done, 1);
    return NULL;
}

static void* stats_thr(void* p)
{
    (void)p;
    uint64_t last_seq = 0, last_commits = 0;
    while (!atomic_load(&g_done)) {
        sdbus_stats_t st;
        sdbus_get_stats(g_bus, &st);
        CHECK(st.front_seq >= last_seq, "front_seq monotonic");
        CHECK(st.commits   >= last_commits, "commits monotonic");
        last_seq = st.front_seq;
        last_commits = st.commits;
    }
    return NULL;
}

static void* sub_thr(void* p)
{
    (void)p;
    while (!atomic_load(&g_done)) {
        sdbus_sub_t sub;
        sdbus_status_t rc = sdbus_sub_init(g_bus, &sub, NULL,
                                           SDBUS_SUB_UPDATES, 0);
        CHECK(rc == SDBUS_OK, "sub_init during concurrent commit");
        if (rc != SDBUS_OK) break;

        uint16_t v[4]; uint32_t ts[4]; uint8_t q[4];
        sdbus_read_req_t rq = { .value_buf = v, .value_cap = sizeof v,
                                .ts_buf = ts, .ts_cap = 4,
                                .quality_buf = q, .quality_cap = 4 };
        sdbus_poll_ent_t ent = { .dom = g_dom, .req = rq };
        sdbus_poll_meta_t pm;
        (void)sdbus_poll_copy(g_bus, &sub, &ent, 1, &pm);
    }
    return NULL;
}

static void* dump_thr(void* p)
{
    (void)p;
    FILE* fp = tmpfile();
    CHECK(fp != NULL, "tmpfile for concurrent dump");
    if (!fp) return NULL;

    while (!atomic_load(&g_done)) {
        rewind(fp);
        sdbus_dump(g_bus, fp);
    }
    fclose(fp);
    return NULL;
}

int main(void)
{
    g_bus = sdbus_create(&(sdbus_config_t){ .pool_n = 4 });
    CHECK(g_bus != NULL, "create");
    g_dom = sdbus_register_domain(g_bus,
        &(sdbus_domain_desc_t){ .name = "canary" });
    CHECK(g_dom != NULL, "register_domain");
    CHECK(sdbus_register_points(g_bus, g_dom, k_can, 4) == SDBUS_OK,
          "register_points");
    CHECK(sdbus_freeze(g_bus) == SDBUS_OK, "freeze");

    pthread_t w, s1, s2, s3, s4;
    pthread_create(&w,  NULL, writer,     NULL);
    pthread_create(&s1, NULL, stats_thr,  NULL);
    pthread_create(&s2, NULL, stats_thr,  NULL);
    pthread_create(&s3, NULL, sub_thr,    NULL);
    pthread_create(&s4, NULL, dump_thr,   NULL);
    pthread_join(w, NULL);
    pthread_join(s1, NULL);
    pthread_join(s2, NULL);
    pthread_join(s3, NULL);
    pthread_join(s4, NULL);

    /* 收尾 oracle：单写者已停 → 统计与数据终态唯一确定 */
    sdbus_stats_t st;
    sdbus_get_stats(g_bus, &st);
    CHECK(st.commits + st.busy == NTICK, "commits+busy == writes");
    CHECK(st.pinned == 0 && st.free >= 1, "pool drained");

    uint16_t v[4]; uint32_t ts[4]; uint8_t q[4];
    sdbus_read_req_t r = { .value_buf = v, .value_cap = sizeof v,
                           .ts_buf = ts, .ts_cap = 4,
                           .quality_buf = q, .quality_cap = 4 };
    sdbus_read_meta_t m;
    CHECK(sdbus_read(g_bus, g_dom, &r, &m) == SDBUS_OK, "final read");
    CHECK(m.version.seq == st.commits, "front seq == commits");
    long last_ok = atomic_load(&g_last_ok);
    printf("stats-race: commits=%llu busy=%u last_ok_tick=%ld\n",
           (unsigned long long)st.commits, (unsigned)st.busy, last_ok);
    for (int j = 0; j < 4; j++)
        CHECK(v[j] == (uint16_t)(NBASE + last_ok) && q[j] == 4,
              "final canary frame intact");

    sdbus_destroy(g_bus);
    if (atomic_load(&g_fail)) {
        printf("%d FAILURES\n", atomic_load(&g_fail));
        return 1;
    }
    printf("stats-race tests: all passed\n");
    return 0;
}
