/* MCU 单核 port（spec 03 O1/O4/O5；SDBUS_PLAT=mcu）
 *
 * - 原子层：SDBUS_PORT_SINGLE_CORE 形态，见 sdbus_atomic.h；
 * - O5 分配：静态 arena 上的 first-fit 分配器（无 malloc/sbrk 依赖，
 *   确定性 O(块数)，free 即时合并相邻空闲块 → deactivate/re-freeze
 *   改布局时池重建不会把 arena 越吃越小）。容量编译期定：
 *   SDBUS_MCU_ARENA_SIZE（默认 32 KiB）。除构建期外，snapshot_ref/
 *   unref 在读路径上分配/释放句柄，而读者可在 ISR 中 —— 故 alloc/free
 *   整体在临界区内（与原子 RMW 同一 SDBUS_PLAT_CRIT_*），关中断时长
 *   = 一次 arena 遍历，随块数线性（构建期块数固定，可预算）；
 * - O4 时间源：Cortex-M 上由 SysTick 提供（定义 SDBUS_MCU_CPU_HZ 时
 *   本文件首次取时自行配置 SysTick 为 1 kHz，BSP 须把 SysTick 向量接到
 *   sdbus_mcu_systick_isr）；宿主等价构建走 CLOCK_MONOTONIC。
 *   RTOS 或已占用 SysTick 的系统：不定义 SDBUS_MCU_CPU_HZ，自行实现
 *   sdbus_plat_now_us（本文件全部 port 函数为 weak，可逐个覆盖）。
 *   pool_drain 依赖时钟前进做超时，常数时钟 = deactivate 后 re-freeze
 *   遇残留 pin 时死循环，故不提供"返回 0"的默认实现。 */
#include "sdbus_plat.h"
#include "sdbus_atomic.h"   /* SDBUS_PLAT_CRIT_ENTER/EXIT */
#include "plat_mcu_clock.h"
#include <stddef.h>
#include <stdint.h>

#define SDBUS_WEAK __attribute__((weak))

/* ---- O5：静态 arena first-fit ---- */
#ifndef SDBUS_MCU_ARENA_SIZE
#define SDBUS_MCU_ARENA_SIZE (32u * 1024u)
#endif

#define ARENA_ALIGN 8u   /* ≥ Cortex-M/宿主上 double/u64 对齐 */
#define HDR_SIZE    8u   /* 块头：size(含头，ARENA_ALIGN 倍数) | used 位 */
#define BLK_USED    1u

_Static_assert(SDBUS_MCU_ARENA_SIZE % ARENA_ALIGN == 0,
               "SDBUS_MCU_ARENA_SIZE must be a multiple of 8");

static _Alignas(ARENA_ALIGN) uint8_t g_arena[SDBUS_MCU_ARENA_SIZE];
static int g_arena_ready;

static inline uint32_t* blk_hdr(size_t off) { return (uint32_t*)(g_arena + off); }

static void* arena_alloc(size_t need)
{
    if (!g_arena_ready) {
        *blk_hdr(0) = SDBUS_MCU_ARENA_SIZE;
        g_arena_ready = 1;
    }
    for (size_t off = 0; off < SDBUS_MCU_ARENA_SIZE;) {
        uint32_t h = *blk_hdr(off);
        size_t sz = h & ~(uint32_t)BLK_USED;
        if (!(h & BLK_USED)) {
            /* 惰性合并后继空闲块 */
            while (off + sz < SDBUS_MCU_ARENA_SIZE &&
                   !(*blk_hdr(off + sz) & BLK_USED))
                sz += *blk_hdr(off + sz);
            *blk_hdr(off) = (uint32_t)sz;
            if (sz >= need) {
                if (sz - need >= HDR_SIZE + ARENA_ALIGN) {   /* 切分 */
                    *blk_hdr(off + need) = (uint32_t)(sz - need);
                    sz = need;
                }
                *blk_hdr(off) = (uint32_t)sz | BLK_USED;
                return g_arena + off + HDR_SIZE;
            }
        }
        off += sz;
    }
    return NULL;
}

SDBUS_WEAK void* sdbus_plat_alloc(size_t n, size_t align)
{
    if (align > ARENA_ALIGN) return NULL;  /* Core 只要自然对齐 */
    if (n == 0) n = 1;
    if (n > SDBUS_MCU_ARENA_SIZE) return NULL;
    size_t need = (n + HDR_SIZE + ARENA_ALIGN - 1) & ~(size_t)(ARENA_ALIGN - 1);

    uint32_t s;
    SDBUS_PLAT_CRIT_ENTER(s);
    void* p = arena_alloc(need);
    SDBUS_PLAT_CRIT_EXIT(s);
    return p;
}

SDBUS_WEAK void sdbus_plat_free(void* p)
{
    if (!p) return;
    uint8_t* u = (uint8_t*)p;
    if (u < g_arena + HDR_SIZE || u >= g_arena + SDBUS_MCU_ARENA_SIZE) return;
    uint32_t s;
    SDBUS_PLAT_CRIT_ENTER(s);
    *blk_hdr((size_t)(u - g_arena) - HDR_SIZE) &= ~(uint32_t)BLK_USED;
    SDBUS_PLAT_CRIT_EXIT(s);
}

/* ---- O4：时间源 ---- */
#if defined(__ARM_ARCH_PROFILE) && __ARM_ARCH_PROFILE == 'M'

#ifdef SDBUS_MCU_CPU_HZ
#define SYST_CSR  (*(volatile uint32_t*)0xE000E010u)
#define SYST_RVR  (*(volatile uint32_t*)0xE000E014u)
#define SYST_CVR  (*(volatile uint32_t*)0xE000E018u)
#define SCB_ICSR  (*(volatile uint32_t*)0xE000ED04u)
#define ICSR_PENDSTSET (1u << 26)

#define TICKS_PER_MS ((uint32_t)(SDBUS_MCU_CPU_HZ / 1000u))
_Static_assert(SDBUS_MCU_CPU_HZ / 1000u - 1u <= 0xFFFFFFu,
               "SysTick reload is 24-bit: SDBUS_MCU_CPU_HZ too high for 1 kHz");

static sdbus_mcu_clock_ms_t g_ms;

void sdbus_mcu_systick_isr(void) { sdbus_mcu_clock_tick(&g_ms); }

SDBUS_WEAK uint64_t sdbus_plat_now_us(void)
{
    if (!(SYST_CSR & 1u)) {                 /* 首次取时：1 kHz，处理器时钟，开中断 */
        SYST_RVR = TICKS_PER_MS - 1u;
        SYST_CVR = 0;
        SYST_CSR = 0x7u;
    }
    uint32_t hi, lo, cvr, pend, hi_after, lo_after;
    do {
        hi   = g_ms.high;
        lo   = g_ms.low;
        cvr  = SYST_CVR;
        pend = SCB_ICSR & ICSR_PENDSTSET;
        lo_after = g_ms.low;
        hi_after = g_ms.high;
    } while (hi != hi_after || lo != lo_after);
    return sdbus_mcu_clock_to_us(hi, lo, cvr, TICKS_PER_MS, pend != 0);
}
#endif /* SDBUS_MCU_CPU_HZ：未定义则由 port 提供 sdbus_plat_now_us */

#elif defined(__unix__)
#include <time.h>

SDBUS_WEAK uint64_t sdbus_plat_now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000) + (uint64_t)ts.tv_nsec / 1000;
}
#endif
