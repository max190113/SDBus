/* 默认 port：correct-but-slow（spec 03 §2） */
#include "sdbus_plat.h"
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

void* sdbus_plat_alloc(size_t n, size_t align)
{
    /* P0 内存量小且对齐 ≤ alignof(max_align_t)，posix_memaligned 足够；
     * 巨页/静态段属 port 覆盖位（spec 03 O5），不进默认实现。 */
    (void)align;
    return malloc(n);
}

void sdbus_plat_free(void* p) { free(p); }

uint64_t sdbus_plat_now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000) + (uint64_t)ts.tv_nsec / 1000;
}
