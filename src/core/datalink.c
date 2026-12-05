/* SDBus Core — 数据面：池初始化 / write_frame / commit（spec 02 §5.1）
 * P2 = 并发协议：refcnt/epoch/front 原子（pin 协议见 reader.c）。
 *
 * 对 spec §5.1 的一处实现期修正（E_BUSY 零副作用）：
 *   候选 back 的池扫描提前到发布之前 —— commit 要么完整成功
 *   （发布 + 新 back 就位），要么零副作用返回 E_BUSY；
 *   原顺序（先发布后扫描）在池尽时会产生"数据已发布却报错"的
 *   语义裂缝。已回写 spec §5.1。
 *
 * 发布点（单写者）：spec 伪码为 exchange，单写者下退化 store 即等价。 */
#include "sdbus_internal.h"
#include <string.h>

static void copy_domain(sdbuf_t* dst, const sdbuf_t* src, sdbus_domain_t dom)
{
    size_t off = dom->region.value_off;
    size_t end = dom->region.quality_off + dom->n_points;
    memcpy(dst->data + off, src->data + off, end - off);
}

/* ---- 池初始化（freeze 挂点调用） ---- */
sdbus_status_t sdbus_pool_init(sdbus_t* bus)
{
    /* 下界 3 = front + back + 至少一个回收槽：候选 back 必须同时排除
     * front 与 back（见 commit 注释），池小于 3 则永远无可提交候选 */
    if (bus->pool_n_cfg < 3) return SDBUS_E_INVAL;

    bus->pool = (sdbuf_t**)sdbus_plat_alloc(
        sizeof(sdbus_t*) * bus->pool_n_cfg, 0);
    if (!bus->pool) return SDBUS_E_INVAL;
    memset(bus->pool, 0, sizeof(sdbuf_t*) * bus->pool_n_cfg);

    for (uint32_t i = 0; i < bus->pool_n_cfg; i++) {
        /* 独立分配（连续大块留给 O5 巨页/静态段 port 位）
         * 尾部含 dseq[n_domains]（版本化新鲜度，§5.5） */
        sdbuf_t* b = (sdbuf_t*)sdbus_plat_alloc(SDBUF_TOTAL(bus), 0);
        if (!b) return SDBUS_E_INVAL;
        /* F1 初始化约定：全池清零 + valid_thru=0 + last_dirty 全 0
         * 三者一致 → 从未写过的域发布全零（合法快照），绝不发布残渣 */
        memset(b, 0, SDBUF_TOTAL(bus));
        b->magic = SDBUS_BUF_MAGIC;
        sdbus_a_init32(&b->refcnt, 0);
        sdbus_a_init32(&b->epoch, 0);
        bus->pool[i] = b;
    }
    bus->pool_total = SDBUF_TOTAL(bus);

    bus->seq_gen = 0;
    memset(bus->last_dirty, 0, sizeof bus->last_dirty);
    memset(bus->dirty_ts, 0, sizeof bus->dirty_ts);
    memset(bus->dirty, 0, sizeof bus->dirty);

    /* spec 04 §3.3 固化①：发布 seq=0 全零初始版本（epoch=1），
     * RUN 态首次 read 无需先经过 commit */
    sdbus_a_store_rlx32(&bus->pool[0]->epoch, 1);
    sdbus_a_store_rel_ptr(&bus->front, bus->pool[0]);
    bus->back = bus->pool[1];
    return SDBUS_OK;
}

/* ---- 池重置（re-freeze，spec 02 §7a：不释放池，复用） ----
 * deactivate→再 freeze 期间在飞读者不 UAF 的机制：
 *   BUILD 态新读者被状态机挡在 pin 之前，在飞 pin 必然有限并自行
 *   unpin → acquire 读到全部 refcnt==0 即与读者建立 happens-before，
 *   此后重置/重建均安全；
 *   布局未变（data_size/n_domains 不变）→ 原地重置，池地址不动；
 *   布局变了（deactivate 后增删域）→ 等归零后 fini+init 安全重建。
 *   持 snapshot 跨 deactivate 属契约违反（§7 debug assert），release
 *   构建表现为等待超时 E_BUSY（调用方 unref 后重试）。 */
static sdbus_status_t pool_drain(sdbus_t* bus)
{
    const uint64_t deadline_ms = 10;
    uint64_t t0 = sdbus_plat_now_us() / 1000u;

    for (;;) {
        uint32_t pinned = 0;
        for (uint32_t i = 0; i < bus->pool_n_cfg; i++)
            if (sdbus_a_load_acq32(&bus->pool[i]->refcnt)) { pinned = 1; break; }
        if (!pinned) return SDBUS_OK;
        if (sdbus_plat_now_us() / 1000u - t0 > deadline_ms)
            return SDBUS_E_BUSY;
    }
}

sdbus_status_t sdbus_pool_reset(sdbus_t* bus)
{
    sdbus_status_t rc = pool_drain(bus);
    if (rc) return rc;

    if (bus->pool_total != SDBUF_TOTAL(bus)) {   /* 布局变了：安全重建 */
        sdbus_pool_fini(bus);
        return sdbus_pool_init(bus);
    }

    for (uint32_t i = 0; i < bus->pool_n_cfg; i++) {
        sdbuf_t* b = bus->pool[i];
        memset(b, 0, SDBUF_TOTAL(bus));   /* 此刻无任何并发访问者 */
        b->magic = SDBUS_BUF_MAGIC;
        sdbus_a_init32(&b->refcnt, 0);
        sdbus_a_init32(&b->epoch, 0);
    }
    bus->seq_gen = 0;
    memset(bus->last_dirty, 0, sizeof bus->last_dirty);
    memset(bus->dirty_ts, 0, sizeof bus->dirty_ts);
    memset(bus->dirty, 0, sizeof bus->dirty);
    sdbus_a_store_rlx32(&bus->pool[0]->epoch, 1);   /* 重新发布初版 */
    sdbus_a_store_rel_ptr(&bus->front, bus->pool[0]);
    bus->back = bus->pool[1];
    return SDBUS_OK;
}

void sdbus_pool_fini(sdbus_t* bus)
{
    if (!bus->pool) return;
    for (uint32_t i = 0; i < bus->pool_n_cfg; i++)
        sdbus_plat_free(bus->pool[i]);
    sdbus_plat_free(bus->pool);
    bus->pool = NULL;
    sdbus_a_store_rlx_ptr(&bus->front, NULL);
    bus->back = NULL;
}

/* ---- write_frame ---- */
static size_t ent_write(uint8_t* base, sdbus_domain_t dom,
                        const sdbus_wr_ent_t* e, size_t off)
{
    size_t sz = sdbus_type_size(e->type);
    memcpy(base + off, &e->val, sz);        /* union 首址取 sz 字节 */
    memcpy(base + dom->region.ts_off + sizeof e->ts * e->index,
           &e->ts, sizeof e->ts);
    base[dom->region.quality_off + e->index] = e->quality;
    return off + sz;
}

static sdbus_status_t validate_frame(sdbus_domain_t dom,
                                     const sdbus_wr_ent_t* ents, size_t n,
                                     int replace)
{
    if (!ents || (replace && n != dom->n_points)) return SDBUS_E_INVAL;
    for (size_t i = 0; i < n; i++) {
        const sdbus_wr_ent_t* e = &ents[i];
        if (e->index >= dom->n_points) return SDBUS_E_RANGE;
        if ((replace && e->index != i) || e->type != dom->types[e->index])
            return SDBUS_E_INVAL;
    }
    return SDBUS_OK;
}

sdbus_status_t sdbus_write_frame(sdbus_t* bus, sdbus_domain_t dom,
                                 const sdbus_wr_ent_t* ents, size_t n)
{
    sdbus_status_t rc = sdbus_domain_check(bus, dom, SDBUS_S_RUN);
    if (rc) return rc;
    rc = validate_frame(dom, ents, n, 0);
    if (rc || !n) return rc;

    /* lazy 拷贝：本拍首次写该域且 back 落后时，先从 front 还原底版
     * （防上上拍数据残留在 back）。front 原子读（relaxed 足够：
     * write 与 commit 串行，仅取拷贝源） */
    sdbus_t* B = bus;
    sdbuf_t* b = B->back;
    if (!B->dirty[dom->id] && B->last_dirty[dom->id] > b->valid_thru) {
        sdbuf_t* f = (sdbuf_t*)sdbus_a_load_rlx_ptr(&B->front);
        copy_domain(b, f, dom);
    }

    for (size_t i = 0; i < n; i++) {
        size_t off = dom->region.value_off;
        for (uint32_t p = 0; p < ents[i].index; p++)
            off += sdbus_type_size(dom->types[p]);
        ent_write(b->data, dom, &ents[i], off);
    }

    B->dirty[dom->id] = 1;
    return SDBUS_OK;
}

sdbus_status_t sdbus_replace_domain(sdbus_t* bus, sdbus_domain_t dom,
                                    const sdbus_wr_ent_t* ents, size_t n)
{
    sdbus_status_t rc = sdbus_domain_check(bus, dom, SDBUS_S_RUN);
    if (rc) return rc;
    rc = validate_frame(dom, ents, n, 1);
    if (rc) return rc;

    size_t off = dom->region.value_off;
    for (size_t i = 0; i < n; i++)
        off = ent_write(bus->back->data, dom, &ents[i], off);
    bus->dirty[dom->id] = 1;
    return SDBUS_OK;
}

/* ---- 时间源：与 commit_ts 同源同粒度（ts_unit） ---- */
uint64_t sdbus_now(const sdbus_t* bus)
{
    uint64_t now = sdbus_plat_now_us();
    return (bus && bus->ts_unit == SDBUS_TS_MS) ? now / 1000u : now;
}

/* ---- commit ---- */
sdbus_status_t sdbus_commit(sdbus_t* bus)
{
    if (!bus || bus->magic != SDBUS_BUS_MAGIC) return SDBUS_E_INVAL;
    if (sdbus_a_load_acq32(&bus->state) != SDBUS_S_RUN) return SDBUS_E_NOTRUN;

    sdbuf_t* f = (sdbuf_t*)sdbus_a_load_rlx_ptr(&bus->front);
    /* 候选 back 先于发布确定（见文件头注释：E_BUSY 零副作用）。
     * 必须同时排除 front 与 back：读者 pin 的窗口是"验证 front 有效 →
     * refcnt++"，此时它已合法开始读但尚未计数；若只按 refcnt==0 判定，
     * 写者可能把当前 front 选作新 back 并覆写其数据区（真实数据竞争）。
     * front 是唯一可能被新 pin 的 buffer，排除它即封住该窗口；
     * epoch 双重校验只负责 buffer 再次成为 front 时的 ABA。
     * refcnt 必须 acquire 读：读到 0 要与最后一个读者的 release 递减
     * 建立 happens-before，否则"读者的数据读"与"写者随后的数据写"
     * 之间没有同步边（C11 模型下即数据竞争，TSan 会如实报告）。 */
    sdbuf_t* cand = NULL;
    for (uint32_t i = 0; i < bus->pool_n_cfg; i++) {
        sdbuf_t* p = bus->pool[i];
        if (p != bus->back && p != f &&
            sdbus_a_load_acq32(&p->refcnt) == 0)
            { cand = p; break; }
    }
    if (!cand) { bus->n_busy++; return SDBUS_E_BUSY; }

    /* 未写且落后的域在发布前沿用前台数据（T12）。 */
    for (size_t i = 0; i < bus->n_domains; i++) {
        if (!bus->dirty[i] && bus->last_dirty[i] > bus->back->valid_thru)
            copy_domain(bus->back, f, &bus->domains[i]);
    }

    /* 2. 定稿头 + 版本化新鲜度：dseq 随版本走（§5.5，T14 旧快照识别旧域） */
    sdbuf_t* pub = bus->back;
    pub->seq        = ++bus->seq_gen;
    pub->valid_thru = pub->seq;
    pub->commit_ts  = sdbus_now(bus);
    {
        /* 本拍写过的域（含先前 E_BUSY 未发布、随本拍补发的）记录更新时刻；
         * 未写的域沿用旧值，dts/dseq 保持原更新拍，读侧据此标 stale */
        uint64_t* dt = SDBUF_DTS(pub, bus->data_size);
        uint32_t* ds = SDBUF_DSEQ(pub, bus->data_size, bus->n_domains);
        for (size_t i = 0; i < bus->n_domains; i++) {
            if (bus->dirty[i]) {
                bus->last_dirty[i] = pub->seq;
                bus->dirty_ts[i] = pub->commit_ts;
            }
            dt[i] = bus->dirty_ts[i];
            ds[i] = (uint32_t)bus->last_dirty[i];
        }
    }

    /* 3/4. 发布（epoch 先于 front，顺序不可换——§5.4 双重校验前提） */
    sdbus_a_store_rel32(&pub->epoch, sdbus_a_load_rlx32(&pub->epoch) + 1);
    sdbus_a_store_rel_ptr(&bus->front, pub);   /* 单写者 store 即 exchange */
    bus->back = cand;

    /* 6. 清本拍 dirty */
    for (size_t i = 0; i < bus->n_domains; i++) bus->dirty[i] = 0;
    bus->n_commits++;                     /* 观测计数（宿主私有） */
    return SDBUS_OK;
}
