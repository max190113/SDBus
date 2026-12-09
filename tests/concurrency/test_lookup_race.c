/* Concurrent lookup and observation while the RUN lifetime is closed.
 * The frozen layout remains immutable until all callers join and destroy runs. */
#include <sdbus/sdbus.h>
#include <sdbus/sdbus_ext.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static _Atomic int g_stop = 0;
static _Atomic int g_fail = 0;
static _Atomic uint32_t g_started = 0;
static _Atomic uint32_t g_lookups = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); \
                   atomic_fetch_add(&g_fail, 1); } } while (0)

static sdbus_t* g_bus;

static const sdbus_point_desc_t k_pts[2] = {
    { "v0", SDBUS_T_U16 }, { "v1", SDBUS_T_U16 },
};

static void* reader(void* p)
{
    (void)p;
    atomic_fetch_add(&g_started, 1);
    while (!atomic_load(&g_stop)) {
        sdbus_domain_t d = sdbus_lookup_domain(g_bus, "cell");
        if (d) {
            CHECK(strcmp(sdbus_domain_name(g_bus, d), "cell") == 0,
                  "hit name mismatch");
            atomic_fetch_add(&g_lookups, 1);
        }
    }
    return NULL;
}

static void* stats_reader(void* p)
{
    (void)p;
    atomic_fetch_add(&g_started, 1);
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
    sdbus_domain_t dom = sdbus_register_domain(g_bus, &dd);
    CHECK(dom, "register");
    CHECK(sdbus_register_points(g_bus, dom, k_pts, 2) == SDBUS_OK, "pts");
    CHECK(sdbus_freeze(g_bus) == SDBUS_OK, "freeze");

    pthread_t rd, srd;
    CHECK(pthread_create(&rd, NULL, reader, NULL) == 0, "reader thread");
    CHECK(pthread_create(&srd, NULL, stats_reader, NULL) == 0, "stats thread");

    while (atomic_load(&g_started) != 2 ||
           atomic_load(&g_lookups) < 1000) { }

    CHECK(sdbus_deactivate(g_bus) == SDBUS_OK, "deactivate");
    CHECK(sdbus_lookup_domain(g_bus, "cell") == NULL,
          "lookup rejected after deactivate");
    CHECK(sdbus_freeze(g_bus) == SDBUS_E_NOTBUILD,
          "instance cannot restart");

    atomic_store(&g_stop, 1);
    pthread_join(rd, NULL);
    pthread_join(srd, NULL);

    sdbus_destroy(g_bus);

    if (atomic_load(&g_fail)) { printf("FAILED\n"); return 1; }
    printf("test_lookup_race: all ok\n");
    return 0;
}
