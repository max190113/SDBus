/* SDBus Core — freeze 期名字表（spec 02 §9）
 * 定长开地址（线性探测），构建期不保证零冲突但保证：
 *   - 容量 ≥ 2×n_domains（负载 < 0.5）
 *   - 构建后只读、无再散列
 * hash = FNV-1a 64 截断；空槽 dom_id == EMPTY。
 * 真·完美 hash 为后续可替换实现，接口不变（spec 02 §9）。 */
#include "sdbus_internal.h"
#include <string.h>

#define SDBUS_NAMETAB_EMPTY UINT32_MAX

static uint32_t hash_name(const sdbus_nametab_t* nt, const char* name)
{
    /* 截断到表容量位宽（mask 为 2^n-1） */
    return (uint32_t)(sdbus_fnv1a64(name, strlen(name)) & nt->mask);
}

sdbus_status_t sdbus_nametab_build(sdbus_t* bus)
{
    sdbus_nametab_t* nt = &bus->names;

    /* re-freeze 安全：deactivate→freeze 往返不泄漏（§7a，T16 场景） */
    sdbus_plat_free(nt->slots);
    nt->slots = NULL;

    /* 容量 = ≥2×n 的最小 2 幂 */
    uint32_t need = (uint32_t)bus->n_domains * 2;
    uint32_t cap  = 8;
    while (cap < need) cap <<= 1;

    nt->slots = (sdbus_slot_t*)sdbus_plat_alloc(cap * sizeof *nt->slots, 0);
    if (!nt->slots) return SDBUS_E_INVAL;
    for (uint32_t i = 0; i < cap; i++) nt->slots[i].dom_id = SDBUS_NAMETAB_EMPTY;
    nt->cap    = cap;
    nt->mask   = cap - 1;
    nt->n_used = 0;

    for (size_t i = 0; i < bus->n_domains; i++) {
        const char* name = bus->domains[i].name;
        uint32_t h = hash_name(nt, name);
        for (uint32_t probe = 0; probe < cap; probe++) {
            sdbus_slot_t* s = &nt->slots[(h + probe) & nt->mask];
            if (s->dom_id == SDBUS_NAMETAB_EMPTY) {
                s->dom_id = (uint32_t)i;
                nt->n_used++;
                break;
            }
            if (strcmp(bus->domains[s->dom_id].name, name) == 0)
                return SDBUS_E_INVAL;          /* 重名 — freeze 拒绝 */
        }
    }
    return SDBUS_OK;
}

/* ---- 公开查询 ---- */
sdbus_domain_t sdbus_lookup_domain(sdbus_t* bus, const char* name)
{
    if (!bus || bus->magic != SDBUS_BUS_MAGIC) return NULL;
    /* 快速拒绝（非权威判定，见下）：BUILD 态（首建未 freeze /
     * re-freeze 重建窗口）无名字服务 */
    if (sdbus_a_load_acq32(&bus->state) != SDBUS_S_RUN) return NULL;
    if (!name || !name[0] || strlen(name) >= SDBUS_NAME_MAX) return NULL;

    /* §7a 同型 Dekker 配对（lookup 为"任意线程（freeze 后）"契约，
     * spec 02 §4）：在飞 lookup 与 re-freeze 的 nametab 重建
     * （free + realloc slots）竞争 = use-after-free。与数据面 pin
     * 协议同一纪律：
     *   读者：q_refs++ (rlx) → 复核 state (acq)
     *   重置：state→BUILD (rel) → drain q_refs (acq) → 重建表
     * 读者看到 RUN，其 q_refs++ 必先于 freeze 的 drain 读 →
     * freeze 等它退出后才 free slots；否则读者看到 BUILD 自行
     * 退出返回 NULL。
     * 进入保护圈之后才允许触碰 nt 的任何共享字段（slots/cap/mask
     * —— TSan 实测：圈外的 nt->slots 普通读仍撞 rebuild 的 free，
     * 这正是第一版改法被抓住的缺陷） */
    /* SC 计数加：与 deactivate/destroy 的 SC fence 成对（x86 零成本，
     * ARM 全屏障），封弱序硬件上的 store-buffering 窗口 */
    sdbus_a_fetch_add_sc32(&bus->q_refs, 1);
    if (sdbus_a_load_acq32(&bus->state) != SDBUS_S_RUN) {
        sdbus_a_fetch_sub_rel32(&bus->q_refs, 1);
        return NULL;
    }

    sdbus_nametab_t* nt = &bus->names;
    sdbus_domain_t hit = NULL;
    if (nt->slots) {
        uint32_t h = hash_name(nt, name);
        for (uint32_t probe = 0; probe < nt->cap; probe++) {
            sdbus_slot_t* s = &nt->slots[(h + probe) & nt->mask];
            if (s->dom_id == SDBUS_NAMETAB_EMPTY) break;   /* miss */
            if (strcmp(bus->domains[s->dom_id].name, name) == 0) {
                hit = &bus->domains[s->dom_id];
                break;
            }
        }
    }
    sdbus_a_fetch_sub_rel32(&bus->q_refs, 1);
    return hit;
}
