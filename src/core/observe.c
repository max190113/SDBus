/* SDBus Core — 只读查询与观测（spec 02 §6）
 * 内省 API（F5）P0 即真实实现：gen_binding 的生成依据，T18 钉死。 */
#include <sdbus/sdbus_ext.h>
#include "sdbus_internal.h"
#include <string.h>

const char* sdbus_domain_name(sdbus_t* bus, sdbus_domain_t dom)
{
    return (sdbus_domain_check(bus, dom, SDBUS_STATE_ANY) == SDBUS_OK)
               ? dom->name : NULL;
}

sdbus_status_t sdbus_domain_id(sdbus_t* bus, sdbus_domain_t dom,
                               uint32_t* out)
{
    sdbus_status_t rc = sdbus_domain_check(bus, dom, SDBUS_STATE_ANY);
    if (rc) return rc;
    if (!out) return SDBUS_E_INVAL;
    *out = dom->id;
    return SDBUS_OK;
}

uint32_t sdbus_domain_points(sdbus_t* bus, sdbus_domain_t dom)
{
    return (sdbus_domain_check(bus, dom, SDBUS_STATE_ANY) == SDBUS_OK)
               ? dom->n_points : 0;
}

uint32_t sdbus_domain_count(sdbus_t* bus)
{
    return (bus && bus->magic == SDBUS_BUS_MAGIC &&
            sdbus_a_load_acq32(&bus->state) != SDBUS_S_DEAD)
            ? (uint32_t)bus->n_domains : 0;
}

sdbus_domain_t sdbus_domain_at(sdbus_t* bus, uint32_t i)
{
    if (!bus || bus->magic != SDBUS_BUS_MAGIC) return NULL;
    if (i >= bus->n_domains) return NULL;
    return &bus->domains[i];
}

sdbus_status_t sdbus_point_info(sdbus_t* bus, sdbus_domain_t dom,
                                uint32_t index, sdbus_point_info_t* out)
{
    sdbus_status_t rc = sdbus_domain_check(bus, dom, SDBUS_STATE_ANY);
    if (rc) return rc;
    if (!out) return SDBUS_E_INVAL;
    if (index >= dom->n_points) return SDBUS_E_RANGE;

    /* 域内点偏移：稠密累加（布局规则与 compute_layout 同源，
     * T18 断言两者一致） */
    size_t off = 0;
    for (uint32_t p = 0; p < index; p++)
        off += sdbus_type_size(dom->types[p]);

    out->name      = dom->pnames ? dom->pnames[index] : NULL;
    out->type      = dom->types[index];
    out->value_off = off;
    return SDBUS_OK;
}

size_t sdbus_domain_value_size(sdbus_t* bus, sdbus_domain_t dom)
{
    return (sdbus_domain_check(bus, dom, SDBUS_STATE_ANY) == SDBUS_OK)
               ? dom->region.value_size : 0;
}

size_t sdbus_domain_meta_size(sdbus_t* bus, sdbus_domain_t dom)
{
    if (sdbus_domain_check(bus, dom, SDBUS_STATE_ANY) != SDBUS_OK) return 0;
    return (size_t)dom->n_points * sizeof(uint32_t)   /* ts[] */
         + (size_t)dom->n_points * sizeof(uint8_t);   /* quality[] */
}

/* ---- 观测（P3） ---- */
void sdbus_get_stats(sdbus_t* bus, sdbus_stats_t* out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!bus || bus->magic != SDBUS_BUS_MAGIC) return;

    /* 先 acquire 查 state==RUN，与 freeze 末 release 建立可见性链，
     * 避免首次 freeze 期间并发读 bus->pool 构成数据竞争 */
    if (sdbus_a_load_acq32(&bus->state) != SDBUS_S_RUN) return;

    /* front 经 pin 协议读（§7.1 修复）：refcnt 挡住回收 + 与发布
     * release 链建立 happens-before，seq 读无竞争；计数器全
     * relaxed 原子 —— “任意线程”契约下与并发 commit 无数据竞争 */
    uint32_t retries = 0;
    sdbuf_t* f = sdbus_core_pin(bus, &retries);
    if (!f) return;                 /* pin 期间 deactivate：全零输出 */

    out->front_seq = sdbus_a_load_rlx64(&f->seq);
    out->commits   = sdbus_a_load_rlx64(&bus->n_commits);
    out->busy      = sdbus_a_load_rlx32(&bus->n_busy);
    out->retries   = sdbus_a_load_rlx32(&bus->n_retries);

    /* 持有 f 的 pin 期间扫描池；destroy 必须等所有 API 调用结束。 */

    /* pinned / pinned_gap（spec 02 §5.6 RocksDB 吸收）：注意
     * 「读到 refcnt>0 后持有者可能已 unpin、写者可能已把该 buffer
     * 选作新 back 并覆写 seq」—— TOCTOU 窗口，故 seq 为共享原子，
     * 此处 rlx 读；读到旧值/新值都只是瞬时噪声，min 语义不变；
     * gap 持续单调增长 = 忘 unref 的泄漏信号 */
    int have_pin = 0; uint64_t min_pin = 0;
    for (uint32_t i = 0; i < bus->pool_n_cfg; i++) {
        sdbuf_t* p = bus->pool[i];
        uint32_t rc = sdbus_a_load_acq32(&p->refcnt);
        if (p == f && rc > 0) rc--;    /* 扣除 get_stats 自身的临时 pin */
        if (rc > 0) {
            out->pinned++;
            uint64_t s = sdbus_a_load_rlx64(&p->seq);
            if (!have_pin || s < min_pin)
                { min_pin = s; have_pin = 1; }
        }
    }
    if (have_pin && out->front_seq > min_pin)
        out->pinned_gap = out->front_seq - min_pin;

    /* free：与 commit 候选判定同式（排除 front/back，§5.4 两排除）。
     * back 与并发 commit 的切换竞争 → 原子读（§7.1） */
    sdbuf_t* back = (sdbuf_t*)sdbus_a_load_rlx_ptr(&bus->back);
    for (uint32_t i = 0; i < bus->pool_n_cfg; i++) {
        sdbuf_t* p = bus->pool[i];
        if (p != back && p != f &&
            sdbus_a_load_acq32(&p->refcnt) == 0)
            out->free++;
    }
    sdbus_core_unpin(f);   /* 保护圈出口：pool 扫描全部完成后才释放 */
}

/* iceoryx chunk-header 式分层自校验（spec 02 §5.6 吸收）：
 * bus → 域表 → 布局 → 名字表 → 池，逐层核对，被踩坏能定位到层 */
sdbus_status_t sdbus_validate(sdbus_t* bus)
{
    if (!bus || bus->magic != SDBUS_BUS_MAGIC) return SDBUS_E_INVAL;
    uint32_t st = sdbus_a_load_acq32(&bus->state);
    if (st > SDBUS_S_DEAD) return SDBUS_E_INVAL;

    if (bus->n_domains == 0 || bus->n_domains > SDBUS_MAX_DOMAINS)
        return SDBUS_E_INVAL;

    for (size_t i = 0; i < bus->n_domains; i++) {
        sdbus_domain_t d = &bus->domains[i];
        if (d->magic != SDBUS_DOMAIN_MAGIC) return SDBUS_E_INVAL;
        if (d->id != (uint32_t)i) return SDBUS_E_INVAL;
        if (d->name[0] == '\0' || !memchr(d->name, 0, SDBUS_NAME_MAX))
            return SDBUS_E_INVAL;                 /* 名空或无终结 */
        if (!d->n_points || !d->types) return SDBUS_E_INVAL;

        /* T18 不变量：点尺寸总和 == 布局求得的 value_size。
         * 布局在 freeze 才定稿（register 仍可加点），BUILD 态跳过 */
        size_t vsz = 0;
        for (uint32_t p = 0; p < d->n_points; p++) {
            if (sdbus_type_size(d->types[p]) == 0) return SDBUS_E_INVAL;
            vsz += sdbus_type_size(d->types[p]);
        }
        if (st == SDBUS_S_RUN && d->region.value_size != vsz)
            return SDBUS_E_INVAL;
    }

    if (st == SDBUS_S_RUN) {                       /* RUN 态才有完整面 */
        if (!bus->names.slots ||
            bus->names.n_used != (uint32_t)bus->n_domains)
            return SDBUS_E_INVAL;
        if (!bus->pool) return SDBUS_E_INVAL;
        size_t expected_total;
        if (!sdbuf_total_size(bus->data_size, bus->n_domains,
                              &expected_total) ||
            bus->pool_total != expected_total)
            return SDBUS_E_INVAL;

        sdbuf_t* f = (sdbuf_t*)sdbus_a_load_acq_ptr(&bus->front);
        if (!f) return SDBUS_E_INVAL;
        int front_in_pool = 0;
        for (uint32_t i = 0; i < bus->pool_n_cfg; i++) {
            if (bus->pool[i]->magic != SDBUS_BUF_MAGIC) return SDBUS_E_INVAL;
            if (bus->pool[i] == f) front_in_pool = 1;
        }
        if (!front_in_pool) return SDBUS_E_INVAL;
    }
    return SDBUS_OK;
}

void sdbus_dump(sdbus_t* bus, FILE* fp)
{
    if (!fp) return;
    if (!bus || bus->magic != SDBUS_BUS_MAGIC) {
        fprintf(fp, "sdbus: <bad handle>\n");
        return;
    }
    static const char* k_st[] = { "BUILD", "RUN", "DEAD" };
    uint32_t s = sdbus_a_load_acq32(&bus->state);
    fprintf(fp, "sdbus %p state=%s domains=%zu data_size=%zu pool_n=%u\n",
            (void*)bus, k_st[s <= SDBUS_S_DEAD ? s : 2],
            bus->n_domains, bus->data_size, (unsigned)bus->pool_n_cfg);

    sdbus_stats_t st;
    sdbus_get_stats(bus, &st);
    fprintf(fp,
        "  front_seq=%llu commits=%llu busy=%u retries=%u"
        " pinned=%u free=%u pinned_gap=%llu\n",
        (unsigned long long)st.front_seq,
        (unsigned long long)st.commits, (unsigned)st.busy,
        (unsigned)st.retries, (unsigned)st.pinned, (unsigned)st.free,
        (unsigned long long)st.pinned_gap);

    if (bus->pool)
        for (uint32_t i = 0; i < bus->pool_n_cfg; i++) {
            sdbuf_t* p = bus->pool[i];
            fprintf(fp,
                "  buf[%u] magic=%08x refcnt=%u epoch=%u seq=%llu"
                " valid_thru=%llu\n",
                (unsigned)i, (unsigned)p->magic,
                (unsigned)sdbus_a_load_acq32(&p->refcnt),
                (unsigned)sdbus_a_load_rlx32(&p->epoch),
                (unsigned long long)sdbus_a_load_rlx64(&p->seq),
                (unsigned long long)sdbus_a_load_rlx64(&p->valid_thru));
        }

    for (size_t i = 0; i < bus->n_domains; i++) {
        sdbus_domain_t d = &bus->domains[i];
        fprintf(fp,
            "  dom[%zu] name=%s points=%u value_off=%zu value_size=%zu"
            " ts_off=%zu quality_off=%zu\n",
            i, d->name, (unsigned)d->n_points, d->region.value_off,
            d->region.value_size, d->region.ts_off,
            d->region.quality_off);
    }
}
