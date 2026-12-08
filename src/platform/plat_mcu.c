/* MCU 裸机 port（spec 03：静态 arena + SysTick；O5 不依赖宿主堆）
 *
 * 目标板：mps2-an385（Cortex-M3，qemu-system-arm semihosting）。
 * - alloc/free：.bss 静态 arena + 整块复用空闲链（首次适配；不切分不
 *   合并——池块尺寸拟静态，释放即归还整块，复用零内部碎片）。
 *   对齐上限 8（MCU 无 >8 对齐需求；cache 对齐属宿主 port 位）。
 * - now_us：SysTick 1µs 中断节拍（BSP SysTick_Handler →
 *   sdbus_mcu_systick_isr），中断自增不丢拍；首次调用惰性启动。
 *   时基精度受 qemu 时钟模型约束，对 commit_ts 的 ms/µs 粒度足够。
 */
#include "sdbus_plat.h"
#include <sdbus/sdbus_cfg.h>
#include <stdint.h>
#include <stddef.h>

/* ---------- SysTick µs 时基 ---------- */
#define SYSTICK_CTRL (*(volatile uint32_t*)0xE000E010u)
#define SYSTICK_LOAD (*(volatile uint32_t*)0xE000E014u)
#define SYSTICK_VAL  (*(volatile uint32_t*)0xE000E018u)
#define SYSTICK_CTRL_ON 0x7u    /* ENABLE | TICKINT | CLKSOURCE(cpu) */

static volatile uint32_t g_tick_us;  /* isr 每 1µs ++；单核 u32 读原子 */
static uint32_t g_tick_on;

void sdbus_mcu_systick_isr(void) { g_tick_us++; }

/* ---------- 静态 arena（spec 03 O5） ---------- */
static union { uint64_t pad; uint8_t bytes[SDBUS_MCU_ARENA]; } g_arena;

typedef struct fb {          /* 空闲块头（与 payload 同在 8 对齐位） */
    uint32_t sz;             /* 本块总长（含头） */
    struct fb* next;
} fb_t;

static fb_t*     g_free;     /* 释放归还的整块空闲链 */
static uint8_t*  g_bump;     /* 空闲链不足时向前 bump */

#define ARENA_BEGIN ((uint8_t*)g_arena.bytes)
#define ARENA_END   (ARENA_BEGIN + SDBUS_MCU_ARENA)

static size_t up8(size_t n) { return (n + 7u) & ~(size_t)7u; }
#define BLOCK_HEADER_SIZE up8(sizeof(fb_t))

void* sdbus_plat_alloc(size_t n, size_t align)
{
    /* MCU port 对齐上限 8（max_align_t 等价）；>8 对齐归还宿主/静态段 port */
    if (align > 8) return NULL;
    if (n > ((SDBUS_MCU_ARENA - BLOCK_HEADER_SIZE) & ~(size_t)7u))
        return NULL;

    /* 1) 空闲链整块复用（payload = 头后 8B；align>8 已拒绝 → 无中间偏移） */
    for (fb_t *prev = NULL, *b = g_free; b; prev = b, b = b->next) {
        if (b->sz - BLOCK_HEADER_SIZE >= n) {
            if (prev) prev->next = b->next; else g_free = b->next;
            return (uint8_t*)b + BLOCK_HEADER_SIZE;
        }
    }

    /* 2) bump 开新块：[fb_t 头][payload]，前沿 8 对齐（≤7B 残渣不回收） */
    if (!g_bump) g_bump = ARENA_BEGIN;
    uint8_t* hdr = g_bump;
    size_t total = BLOCK_HEADER_SIZE + up8(n);
    if (total > (size_t)(ARENA_END - hdr)) return NULL;
    fb_t* b = (fb_t*)hdr;
    b->sz = (uint32_t)total;
    b->next = NULL;
    g_bump = hdr + total;
    return hdr + BLOCK_HEADER_SIZE;
}

void sdbus_plat_free(void* p)
{
    if (!p) return;
    fb_t* b = (fb_t*)((uint8_t*)p - BLOCK_HEADER_SIZE);
    b->next = g_free;
    g_free = b;
}

uint64_t sdbus_plat_now_us(void)
{
    if (!g_tick_on) {                       /* 惰性启动（首个 commit 前） */
        SYSTICK_LOAD = SDBUS_MCU_CPU_HZ / 1000000u - 1u;  /* 24bit 内 */
        SYSTICK_VAL  = 0;
        g_tick_on   = 1;
        SYSTICK_CTRL = SYSTICK_CTRL_ON;
    }
    /* 节拍差一次的竞态容忍：换拍则余数按 0 计（±1µs） */
    uint32_t hi  = g_tick_us;
    uint32_t val = SYSTICK_VAL;
    if (g_tick_us != hi) { hi = g_tick_us; val = 0; }
    return (uint64_t)hi
         + (SYSTICK_LOAD - val) / (SDBUS_MCU_CPU_HZ / 1000000u);
}
