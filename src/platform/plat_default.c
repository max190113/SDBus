/* 默认 port：correct-but-slow（spec 03 §2） */
#include "sdbus_plat.h"
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

void* sdbus_plat_alloc(size_t n, size_t align)
{
    /* 对齐 ≤ malloc 既有保证（max_align_t，含 align=0）直接 malloc；
     * 更大对齐走 posix_memalign —— 修复 §7.3：不再丢弃 align 参数
     * （契约-实现断裂是 UB 温床）。巨页/静态段属 port 覆盖位
     * （spec 03 O5），不进默认实现。 */
    if (align <= _Alignof(max_align_t)) return malloc(n);
    void* p = NULL;
    return (posix_memalign(&p, align, n) == 0) ? p : NULL;
}

void sdbus_plat_free(void* p) { free(p); }

uint64_t sdbus_plat_now_us(void)
{
    struct timespec ts;
    /* seccomp/沙箱拦截等失败路径：返回 0 = 无时间戳，
     * 不读未初始化栈值（§7.6，UB） */
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * UINT64_C(1000000) + (uint64_t)ts.tv_nsec / 1000;
}
