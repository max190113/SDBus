#include <sdbus/sdbus.h>
#include "sdbus_plat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static size_t alloc_calls;
static size_t free_calls;
static size_t live_allocations;
static size_t fail_on_call;
static size_t misalign_on_call;

void* sdbus_plat_alloc(size_t n, size_t align)
{
    alloc_calls++;
    if (alloc_calls == fail_on_call) return NULL;
    if (align < sizeof(void*)) align = sizeof(void*);
    if (n > SIZE_MAX - align - sizeof(void*) - 1) return NULL;
    void* raw = malloc((n ? n : 1) + align + sizeof(void*) + 1);
    if (!raw) return NULL;
    uintptr_t start = (uintptr_t)raw + sizeof(void*);
    uintptr_t address = (start + align - 1) & ~(uintptr_t)(align - 1);
    if (alloc_calls == misalign_on_call) address++;
    void* p = (void*)address;
    memcpy((unsigned char*)p - sizeof raw, &raw, sizeof raw);
    live_allocations++;
    return p;
}

void sdbus_plat_free(void* p)
{
    if (!p) return;
    free_calls++;
    live_allocations--;
    void* raw;
    memcpy(&raw, (unsigned char*)p - sizeof raw, sizeof raw);
    free(raw);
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

static sdbus_t* populated_bus(void)
{
    const sdbus_config_t cfg = { .ts_unit = SDBUS_TS_US };
    sdbus_t* bus = sdbus_create(&cfg);
    if (!bus) return NULL;
    sdbus_domain_t dom = sdbus_register_domain(
        bus, &(sdbus_domain_desc_t){ .name = "values" });
    const sdbus_point_desc_t point = { "value", SDBUS_T_U32 };
    if (!dom || sdbus_register_points(bus, dom, &point, 1) != SDBUS_OK) {
        sdbus_destroy(bus);
        return NULL;
    }
    return bus;
}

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
    sdbus_read_batch_ent_t ent = { .dom = dom,
        .req = { .value_buf = &value, .value_cap = sizeof value }, .meta = &meta };
    size_t before_alloc = alloc_calls, before_free = free_calls;
    fail_on_call = alloc_calls + 1;
    CHECK(sdbus_read_batch(bus, &ent, 1, &version) == SDBUS_OK);
    CHECK(value == 0 && version.seq == 0 && meta.version.seq == 0);
    CHECK(sdbus_read_batch(bus, NULL, 0, &version) == SDBUS_OK);
    CHECK(alloc_calls == before_alloc && free_calls == before_free);
    sdbus_destroy(bus);
    CHECK(live_allocations == 0);

    /* register_points owns three allocations and must clean every partial state. */
    for (size_t failed_alloc = 1; failed_alloc <= 3; ++failed_alloc) {
        alloc_calls = free_calls = live_allocations = 0;
        fail_on_call = misalign_on_call = 0;
        bus = sdbus_create(&cfg);
        CHECK(bus != NULL);
        sdbus_domain_t dom = sdbus_register_domain(
            bus, &(sdbus_domain_desc_t){ .name = "values" });
        const sdbus_point_desc_t point = { "value", SDBUS_T_U32 };
        fail_on_call = alloc_calls + failed_alloc;
        CHECK(sdbus_register_points(bus, dom, &point, 1) == SDBUS_E_INVAL);
        CHECK(live_allocations == 2);
        fail_on_call = 0;
        CHECK(sdbus_register_points(bus, dom, &point, 1) == SDBUS_OK);
        sdbus_destroy(bus);
        CHECK(live_allocations == 0);
    }

    /* Both dynamic freeze and pool construction must be retryable after OOM. */
    for (size_t failed_alloc = 1; failed_alloc <= 6; ++failed_alloc) {
        alloc_calls = free_calls = live_allocations = 0;
        fail_on_call = misalign_on_call = 0;
        bus = populated_bus();
        CHECK(bus != NULL);
        fail_on_call = alloc_calls + failed_alloc;
        CHECK(sdbus_freeze(bus) == SDBUS_E_INVAL);
        fail_on_call = 0;
        CHECK(sdbus_freeze(bus) == SDBUS_OK);
        sdbus_destroy(bus);
        CHECK(live_allocations == 0);
    }

    /* A misaligned instance or pool buffer fails fast and releases its allocation. */
    alloc_calls = free_calls = live_allocations = 0;
    fail_on_call = 0;
    misalign_on_call = 1;
    CHECK(sdbus_create(&cfg) == NULL);
    CHECK(live_allocations == 0);
    misalign_on_call = 0;

    bus = populated_bus();
    CHECK(bus != NULL);
    misalign_on_call = alloc_calls + 3; /* names table, pool pointer array, buffer */
    CHECK(sdbus_freeze(bus) == SDBUS_E_INVAL);
    CHECK(live_allocations == 6); /* instance, domain table, points, names, pool */
    misalign_on_call = 0;
    CHECK(sdbus_freeze(bus) == SDBUS_OK);
    sdbus_destroy(bus);
    CHECK(live_allocations == 0);

    /* freeze_static rolls back partially assembled domains when pool init fails. */
    {
        static const sdbus_type_t types[] = { SDBUS_T_U32 };
        static const char* const names[] = { "value" };
        static const sdbus_layout_dom_t domain = {
            .name = "values", .n_points = 1, .types = types, .pnames = names,
            .value_off = 0, .value_size = 4, .ts_off = 4, .quality_off = 8,
        };
        static const sdbus_layout_t layout = {
            .n_domains = 1, .data_size = 9, .doms = &domain,
        };
        for (size_t failed_alloc = 2; failed_alloc <= 5; failed_alloc += 3) {
            alloc_calls = free_calls = live_allocations = 0;
            fail_on_call = misalign_on_call = 0;
            bus = sdbus_create(&cfg);
            CHECK(bus != NULL);
            fail_on_call = alloc_calls + failed_alloc;
            CHECK(sdbus_freeze_static(bus, &layout) == SDBUS_E_INVAL);
            CHECK(live_allocations == 3);
            fail_on_call = 0;
            CHECK(sdbus_freeze_static(bus, &layout) == SDBUS_OK);
            sdbus_destroy(bus);
            CHECK(live_allocations == 0);
        }
    }

    puts("create allocation failure cleanup: PASS");
    return 0;
}
