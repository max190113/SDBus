/* SDBus Core — 实例生命周期与状态机（spec 02 §6 / spec 04 §4.1）
 * 迁移表逐行对应 spec 04 §4.1；错误码见 sdbus.h enum。 */
#include "sdbus_internal.h"
#include <string.h>
#include <assert.h>

sdbus_t* sdbus_create(const sdbus_config_t* cfg)
{
    if (!cfg) return NULL;
    if (cfg->ts_unit != SDBUS_TS_US && cfg->ts_unit != SDBUS_TS_MS)
        return NULL;
    /* 池下界 3（front+back+回收槽，见 pool_init）：配置错误在
     * create 入口即拒绝（§1.3 fail-fast），不延迟到 freeze */
    if (cfg->pool_n && cfg->pool_n < 3) return NULL;

    sdbus_t* bus = (sdbus_t*)sdbus_plat_alloc(sizeof *bus, SDBUS_ALIGN_U64);
    if (!bus) return NULL;
    /* 同 buffer：sdbus_t 含 64 位原子（n_commits），对齐契约见
     * sdbus_internal.h（api-review P1-2 补查：实例本体也受影响） */
    if ((uintptr_t)bus % SDBUS_ALIGN_U64) {
        sdbus_plat_free(bus);
        return NULL;
    }
    memset(bus, 0, sizeof *bus);

    bus->magic       = SDBUS_BUS_MAGIC;
    sdbus_a_init32(&bus->state, SDBUS_S_BUILD);
    sdbus_a_init32(&bus->pub_gen, 0);   /* 共享原子（freeze 写 / poll 读） */
    sdbus_a_init32(&bus->q_refs, 0);    /* lookup 在飞计数（freeze 前 drain） */
    sdbus_a_init32(&bus->n_retries, 0);
    /* MCU 兼容：u64 计数初始化走 port 层 store（MCU 无 64bit 原子指令） */
    sdbus_a_store_rlx64(&bus->n_commits, 0);
    sdbus_a_init32(&bus->n_busy, 0);
    bus->ts_unit     = cfg->ts_unit;
    bus->pool_n_cfg  = cfg->pool_n ? cfg->pool_n : SDBUS_POOL_N;

    /* 域配额一次性分配（动态模式；spec 02 §3.4 domains 数组） */
    bus->domains = (sdbus_domain_t)sdbus_plat_alloc(
        sizeof *bus->domains * SDBUS_MAX_DOMAINS, 0);
    if (!bus->domains) { sdbus_plat_free(bus); return NULL; }
    memset(bus->domains, 0,
           sizeof *bus->domains * SDBUS_MAX_DOMAINS);
    return bus;
}

void sdbus_destroy(sdbus_t* bus)
{
    /* §7a："debug 构建断言全部 buffer pins==0"；release 尽力跳过检查。
     * destroy 前调用方必须 unref 全部 snapshot / 等待在飞 read 结束。 */
    if (!bus || bus->magic != SDBUS_BUS_MAGIC) return;
#ifndef NDEBUG
    if (bus->pool)
        for (uint32_t i = 0; i < bus->pool_n_cfg; i++)
            assert(sdbus_a_load_acq32(&bus->pool[i]->refcnt) == 0);
    /* 控制面同理：在飞 lookup 退出后才能 destroy（free slots） */
    assert(sdbus_a_load_acq32(&bus->q_refs) == 0);
#endif
    sdbus_a_store_rel32(&bus->state, SDBUS_S_DEAD);
    sdbus_a_fence_sc();   /* 同 deactivate：封 destroy 前在飞访问的 SB 窗口 */
    sdbus_pool_fini(bus);            /* 池随实例释放（§7a：destroy 才释放） */
    if (!bus->static_layout)         /* P4：静态装配的 types/pnames 指外部 const，
                                        所有权未转移，不 free */
        for (size_t i = 0; i < bus->n_domains; i++) {
            sdbus_plat_free((void*)bus->domains[i].types);
            sdbus_plat_free(bus->domains[i].names_blob);
            sdbus_plat_free((void*)bus->domains[i].pnames);
        }
    sdbus_plat_free(bus->domains);
    sdbus_plat_free(bus->names.slots);
    sdbus_plat_free(bus);
}

sdbus_status_t sdbus_deactivate(sdbus_t* bus)
{
    if (!bus || bus->magic != SDBUS_BUS_MAGIC) return SDBUS_E_INVAL;
    if (sdbus_a_load_acq32(&bus->state) != SDBUS_S_RUN) return SDBUS_E_NOTRUN;
    sdbus_a_store_rel32(&bus->state, SDBUS_S_BUILD);   /* §7a：此后新读者挡在 pin 前 */
    /* SC 栅栏封 SB 窗口：无此栅栏时“store BUILD 在本核写缓冲、
     * drain 已读到过期 refcnt/q_refs==0”的交织在 TSO 硬件上存在，
     * 在飞读者可能携已计数的 pin/lookup 撞上 rebuild/fini 的释放。
     * 栅栏使“状态字先于计数读全局可见”，单向即有效（deactivate
     * 为冷路径，不影响读者热路径）。与 freeze 侧的 pool_drain/
     * q_drain 及 pin/lookup 的计数配对共同构成闭环 */
    sdbus_a_fence_sc();
    return SDBUS_OK;
}
