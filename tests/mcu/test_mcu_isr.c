/* SDBus 裸机单核抢占测试（Cortex-M3 toolchain，qemu-system-arm mps2-an385）
 *
 * 单核上真实存在的并发形态不是多线程，而是"线程态被 ISR 抢占"：
 *   - 主循环：写者（write_frame + commit）兼线程态读者（sdbus_read）；
 *   - SysTick ISR（1 kHz）：每 tick 批量复制两个域。
 * 验证单核原子形态（屏障 + PRIMASK 临界区 RMW）下协议成立：
 *   T1 金丝雀（同拍同标签，撕裂即失配）/ 版本单调 / 结束时
 *   stats.pinned==0（线程态与 ISR 的 refcnt 加减无丢失更新）。 */
#include <sdbus/sdbus_ext.h>
#include <stdio.h>
#include <string.h>

extern void (*volatile bsp_tick_hook)(void);

#define ISR_TICKS  400   /* ISR 读者运行的 tick 数（qemu 虚拟时钟 ≈ ms） */
#define MIN_ISR_READS 50   /* 抢占必须真实发生过，否则用例无意义 */

static sdbus_t*       g_bus;
static sdbus_domain_t g_cell, g_pwr;

static volatile uint32_t g_isr_reads, g_isr_fail_line, g_isr_last_k;

/* 校验 cellpack 两点同标签 + power 与之同拍；返回失败行号或 0 */
static uint32_t check_snapshot(uint32_t* k_out)
{
    uint16_t c[2]; float p[2];
    sdbus_snapshot_ent_t ents[] = {
        { .dom = g_cell, .req = { .value_buf = c, .value_cap = sizeof c } },
        { .dom = g_pwr, .req = { .value_buf = p, .value_cap = sizeof p } },
    };
    if (sdbus_snapshot_copy(g_bus, ents, 2, NULL)) return __LINE__;
    if (c[0] != c[1])               return __LINE__;
    if (p[0] != (float)c[0])        return __LINE__;
    if (p[1] != (float)c[0] / 2.0f) return __LINE__;
    *k_out = c[0];
    return 0;
}

static void isr_reader(void)
{
    if (g_isr_fail_line || g_isr_reads >= ISR_TICKS) return;

    uint16_t c[2];
    sdbus_read_req_t rq = { .value_buf = c, .value_cap = sizeof c };
    sdbus_read_meta_t m;
    if (sdbus_read(g_bus, g_cell, &rq, &m)) { g_isr_fail_line = __LINE__; return; }
    if (c[0] != c[1])                       { g_isr_fail_line = __LINE__; return; }
    if (c[0] < g_isr_last_k)                { g_isr_fail_line = __LINE__; return; }
    g_isr_last_k = c[0];

    uint32_t k;
    uint32_t bad = check_snapshot(&k);
    if (bad) { g_isr_fail_line = bad; return; }

    g_isr_reads++;
}

static int writer_tick(uint32_t k, uint32_t* busy)
{
    sdbus_wr_ent_t cell[2] = {
        { .index = 0, .type = SDBUS_T_U16, .val.u16 = (uint16_t)k, .ts = k, .quality = 1 },
        { .index = 1, .type = SDBUS_T_U16, .val.u16 = (uint16_t)k, .ts = k, .quality = 1 },
    };
    sdbus_wr_ent_t pwr[2] = {
        { .index = 0, .type = SDBUS_T_F32, .val.f32 = (float)k,        .ts = k, .quality = 1 },
        { .index = 1, .type = SDBUS_T_F32, .val.f32 = (float)k / 2.0f, .ts = k, .quality = 1 },
    };
    if (sdbus_write_frame(g_bus, g_cell, cell, 2)) return __LINE__;
    if (sdbus_write_frame(g_bus, g_pwr,  pwr,  2)) return __LINE__;
    sdbus_status_t rc = sdbus_commit(g_bus);
    if (rc == SDBUS_E_BUSY) { (*busy)++; return 0; }   /* fail-fast 合法，下拍重提 */
    return rc ? __LINE__ : 0;
}

int main(void)
{
    g_bus = sdbus_create(&(sdbus_config_t){ .pool_n = 4 });
    if (!g_bus) { printf("FAIL: create\n"); return 1; }
    static const sdbus_point_desc_t pc[] = { { "cell_v", SDBUS_T_U16 }, { "soc", SDBUS_T_U16 } };
    static const sdbus_point_desc_t pp[] = { { "p", SDBUS_T_F32 }, { "i", SDBUS_T_F32 } };
    g_cell = sdbus_register_domain(g_bus, &(sdbus_domain_desc_t){ .name = "cellpack" });
    g_pwr  = sdbus_register_domain(g_bus, &(sdbus_domain_desc_t){ .name = "power" });
    if (!g_cell || !g_pwr ||
        sdbus_register_points(g_bus, g_cell, pc, 2) ||
        sdbus_register_points(g_bus, g_pwr,  pp, 2) ||
        sdbus_freeze(g_bus)) { printf("FAIL: build\n"); return 1; }

    /* commit 会取 commit_ts：plat_mcu 在首次取时惰性启动 SysTick，
     * 先空提交一拍（全零版本，金丝雀校验对 0 同样成立）再挂 ISR 读者 */
    if (sdbus_commit(g_bus)) { printf("FAIL: first commit\n"); return 1; }
    bsp_tick_hook = isr_reader;

    uint32_t k = 0, busy = 0, thr_last = 0, thr_reads = 0;
    /* u16 标签上限前停：标签回绕会被单调校验误判 */
    while (g_isr_reads < ISR_TICKS && !g_isr_fail_line && k < 65000u) {
        k++;
        int bad = writer_tick(k, &busy);
        if (bad) { printf("FAIL: writer line %d (k=%lu)\n", bad, (unsigned long)k); return 1; }

        /* 线程态读者：与 ISR 读者对同一 refcnt 做 RMW（PRIMASK 临界区覆盖） */
        uint32_t tk;
        uint32_t tb = check_snapshot(&tk);
        if (tb)            { printf("FAIL: thread reader line %lu\n", (unsigned long)tb); return 1; }
        if (tk < thr_last) { printf("FAIL: thread reader not monotonic\n"); return 1; }
        thr_last = tk; thr_reads++;
    }
    bsp_tick_hook = NULL;
    if (g_isr_fail_line) { printf("FAIL: isr reader line %lu\n", (unsigned long)g_isr_fail_line); return 1; }
    if (g_isr_reads < MIN_ISR_READS) {
        printf("FAIL: only %lu ISR reads — SysTick not preempting writer?\n",
               (unsigned long)g_isr_reads);
        return 1;
    }

    sdbus_stats_t st;
    sdbus_get_stats(g_bus, &st);
    if (st.pinned != 0)        { printf("FAIL: pinned=%lu after all reads (lost RMW?)\n", (unsigned long)st.pinned); return 1; }
    if (st.commits == 0)       { printf("FAIL: no commits\n"); return 1; }
    if (sdbus_validate(g_bus)) { printf("FAIL: validate\n"); return 1; }
    sdbus_destroy(g_bus);

    printf("MCU ISR test: commits=%lu busy=%lu thread_reads=%lu isr_reads=%lu "
           "retries=%lu — no tear, monotonic, pins balanced\n",
           (unsigned long)st.commits, (unsigned long)busy, (unsigned long)thr_reads,
           (unsigned long)g_isr_reads, (unsigned long)st.retries);
    return 0;
}
