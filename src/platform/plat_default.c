/* 默认 port：correct-but-slow（spec 03 §2） */
#include "sdbus_plat.h"
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

void* sdbus_plat_alloc(size_t n, size_t align)
{
#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
    const size_t malloc_align = _Alignof(max_align_t);
#else
    /* C99 无 max_align_t；大于指针大小的对齐交给 posix_memalign。 */
    const size_t malloc_align = sizeof(void*);
#endif
    if (align <= malloc_align) return malloc(n);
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
