#include <sdbus/sdbus.h>
#include "sdbus_plat.h"
#include <stdio.h>
#include <stdlib.h>

static size_t alloc_calls;
static size_t free_calls;
static size_t live_allocations;
static size_t fail_on_call;

void* sdbus_plat_alloc(size_t n, size_t align)
{
    (void)align;
    alloc_calls++;
    if (alloc_calls == fail_on_call) return NULL;
    void* p = malloc(n ? n : 1);
    if (p) live_allocations++;
    return p;
}

void sdbus_plat_free(void* p)
{
    if (!p) return;
    free_calls++;
    live_allocations--;
    free(p);
}

uint64_t sdbus_plat_now_us(void)
{
    return 0;
}

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "FAIL:%d: %s\n", __LINE__, #expr); \
        return 1; \
    } \
} while (0)

int main(void)
{
    const sdbus_config_t cfg = { .ts_unit = SDBUS_TS_US };

    fail_on_call = 1;
    CHECK(sdbus_create(&cfg) == NULL);
    CHECK(alloc_calls == 1 && free_calls == 0 && live_allocations == 0);

    alloc_calls = free_calls = live_allocations = 0;
    fail_on_call = 2;
    CHECK(sdbus_create(&cfg) == NULL);
    CHECK(alloc_calls == 2 && free_calls == 1 && live_allocations == 0);

    alloc_calls = free_calls = live_allocations = 0;
    fail_on_call = 0;
    sdbus_t* bus = sdbus_create(&cfg);
    CHECK(bus != NULL);
    CHECK(alloc_calls == 2 && live_allocations == 2);
    sdbus_destroy(bus);
    CHECK(free_calls == 2 && live_allocations == 0);

    bus = sdbus_create(&cfg);
    CHECK(bus != NULL);
    sdbus_domain_t dom = sdbus_register_domain(bus,
        &(sdbus_domain_desc_t){ .name = "values" });
    const sdbus_point_desc_t point = { "value", SDBUS_T_U32 };
    CHECK(dom && sdbus_register_points(bus, dom, &point, 1) == SDBUS_OK);
    CHECK(sdbus_freeze(bus) == SDBUS_OK);
    uint32_t value = 99;
    sdbus_read_meta_t meta;
    sdbus_version_t version;
    sdbus_snapshot_ent_t ent = { .dom = dom,
        .req = { .value_buf = &value, .value_cap = sizeof value }, .meta = &meta };
    size_t before_alloc = alloc_calls, before_free = free_calls;
    fail_on_call = alloc_calls + 1;
    CHECK(sdbus_snapshot_copy(bus, &ent, 1, &version) == SDBUS_OK);
    CHECK(value == 0 && version.seq == 0 && meta.version.seq == 0);
    CHECK(sdbus_snapshot_copy(bus, NULL, 0, &version) == SDBUS_OK);
    CHECK(alloc_calls == before_alloc && free_calls == before_free);
    sdbus_destroy(bus);
    CHECK(live_allocations == 0);

    puts("create allocation failure cleanup: PASS");
    return 0;
}
