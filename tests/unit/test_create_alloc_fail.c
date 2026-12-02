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

    puts("create allocation failure cleanup: PASS");
    return 0;
}
