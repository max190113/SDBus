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

sdbus_status_t sdbus_set_commit_hook(sdbus_t* bus,
                                     sdbus_commit_hook_fn fn, void* udata)
{
    if (!bus || bus->magic != SDBUS_BUS_MAGIC) return SDBUS_E_INVAL;
    if (sdbus_a_load_acq32(&bus->state) != SDBUS_S_BUILD)
        return SDBUS_E_NOTBUILD;
    bus->commit_hook = fn;
    bus->commit_hook_udata = fn ? udata : NULL;
    return SDBUS_OK;
}

sdbus_status_t sdbus_set_busy_handler(sdbus_t* bus,
                                      sdbus_busy_handler_fn fn, void* udata)
{
    if (!bus || bus->magic != SDBUS_BUS_MAGIC) return SDBUS_E_INVAL;
    if (sdbus_a_load_acq32(&bus->state) != SDBUS_S_BUILD)
        return SDBUS_E_NOTBUILD;
    bus->busy_handler = fn;
    bus->busy_handler_udata = fn ? udata : NULL;
    return SDBUS_OK;
}

void sdbus_destroy(sdbus_t* bus)
{
    /* destroy 前调用方必须停止所有 API 调用。 */
    if (!bus || bus->magic != SDBUS_BUS_MAGIC) return;
    sdbus_a_store_rel32(&bus->state, SDBUS_S_DEAD);
#ifndef NDEBUG
    if (bus->pool)
        for (uint32_t i = 0; i < bus->pool_n_cfg; i++)
            assert(sdbus_a_load_acq32(&bus->pool[i]->refcnt) == 0);
#endif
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
    /* 单向关闭：不释放布局或池；在飞读者可完成，后续只能 destroy。 */
    sdbus_a_store_rel32(&bus->state, SDBUS_S_DEAD);
    return SDBUS_OK;
}
