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

/* 域在 buffer 内的真实字节跨度：value_off → quality[] 末尾。
 * 不能写 value_size + 5*n_points —— 值区与 ts[] 之间有 1~3B
 * 对齐填充（compute_layout 按 4 对齐 ts_off），漏算即截断
 * quality[] 尾部（api-review §1.1） */
#define REGION_BYTES(d) \
    ((size_t)(d)->region.quality_off + (size_t)(d)->n_points \
     - (d)->region.value_off)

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
         * 尾部含按域版本序号与最后更新时间（版本化新鲜度）。
         * 半途 OOM → 立即回滚整池（§1.2）：失败保持零副作用
         * （pool=NULL），freeze 重试/deactivate/destroy 均安全 */
        sdbuf_t* b = (sdbuf_t*)sdbus_plat_alloc(SDBUF_TOTAL(bus),
                                                 SDBUS_ALIGN_U64);
        if (!b) { sdbus_pool_fini(bus); return SDBUS_E_INVAL; }
        /* 移植期自检：port 分配器违反对齐契约时在启动点 fail-fast
         *（api-review P1-2），而不是 ARMv7 ldrexd 路径上偶发 SIGBUS */
        if ((uintptr_t)b % SDBUS_ALIGN_U64) {
            sdbus_plat_free(b);
            sdbus_pool_fini(bus);
            return SDBUS_E_INVAL;
        }
        /* F1 初始化约定：全池清零 + valid_thru=0 + last_dirty 全 0
         * 三者一致 → 从未写过的域发布全零（合法快照），绝不发布残渣 */
        memset(b, 0, SDBUF_TOTAL(bus));
        b->magic = SDBUS_BUF_MAGIC;
        sdbus_a_init32(&b->refcnt, 0);
        sdbus_a_init32(&b->epoch, 0);
        sdbus_a_store_rlx64(&b->seq, 0); /* init 走 port 层（MCU 无 64bit
                                            原子指令，见 sdbus_atomic.h） */
        bus->pool[i] = b;
    }
    bus->pool_total     = SDBUF_TOTAL(bus);
    bus->pool_data_size = bus->data_size;
    bus->pool_n_domains = bus->n_domains;

    bus->seq_gen = 0;
    memset(bus->last_dirty, 0, sizeof bus->last_dirty);
    memset(bus->dirty, 0, sizeof bus->dirty);

    /* spec 04 §3.3 固化①：发布 seq=0 全零初始版本（epoch=1），
     * RUN 态首次 read 无需先经过 commit */
    sdbus_a_store_rlx32(&bus->pool[0]->epoch, 1);
    sdbus_a_store_rel_ptr(&bus->front, bus->pool[0]);
    sdbus_a_store_rlx_ptr(&bus->back, bus->pool[1]);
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
sdbus_status_t sdbus_pool_drain(sdbus_t* bus)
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
    sdbus_status_t rc = sdbus_pool_drain(bus);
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
        sdbus_a_store_rlx64(&b->seq, 0);   /* 同 pool_init：port 层初始化 */
    }
    bus->pool_data_size = bus->data_size;
    bus->pool_n_domains = bus->n_domains;
    bus->seq_gen = 0;
    memset(bus->last_dirty, 0, sizeof bus->last_dirty);
    memset(bus->dirty, 0, sizeof bus->dirty);
    sdbus_a_store_rlx32(&bus->pool[0]->epoch, 1);   /* 重新发布初版 */
    sdbus_a_store_rel_ptr(&bus->front, bus->pool[0]);
    sdbus_a_store_rlx_ptr(&bus->back, bus->pool[1]);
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
    sdbus_a_store_rlx_ptr(&bus->back, NULL);
}

/* ---- write_frame ----
 * 两段式：ent_check 整批校验（纯读）→ 通过后才动 staging。
 * 任一条目非法 = 整批拒绝，staging 零改动（spec 02 §7 零副作用）。 */
static sdbus_status_t ent_check(sdbus_domain_t dom,
                                const sdbus_wr_ent_t* e)
{
    if (e->index >= dom->n_points)          return SDBUS_E_RANGE;
    if (e->type >= SDBUS_T_COUNT ||
        e->type != dom->types[e->index])    return SDBUS_E_INVAL;  /* T15 */
    return SDBUS_OK;
}

static void ent_write(sdbus_t* bus, sdbus_domain_t dom,
                      const sdbus_wr_ent_t* e,
                      uint32_t* hint_idx, size_t* off_hint)
{
    /* 值区偏移：批次内紧接上一条（index 连续递增）时增量步进 O(1)；
     * 首条/乱序回退逐点累加 O(index)（整帧升序批次整体 O(n)，
     * 消除历史 O(n²)）。hint 只在本批内有效，不跨 write_frame。
     * 入参已由 ent_check 整批校验。 */
    size_t off;
    if (*hint_idx + 1 == e->index && *hint_idx != UINT32_MAX) {
        off = *off_hint + sdbus_type_size(dom->types[e->index - 1]);
    } else {
        off = dom->region.value_off;
        for (uint32_t p = 0; p < e->index; p++)
            off += sdbus_type_size(dom->types[p]);
    }
    *hint_idx = e->index;
    *off_hint = off;
    size_t sz = sdbus_type_size(e->type);

    uint8_t* base =
        ((sdbuf_t*)sdbus_a_load_rlx_ptr(&bus->back))->data;
    memcpy(base + off, &e->val, sz);        /* union 首址取 sz 字节 */
    /* ts 填充经 memcpy（严格别名，同 dseq 助手；4 字节常量折叠为 */
    /* 单条 32 位访存） */
    memcpy(base + dom->region.ts_off + 4u * e->index, &e->ts,
           sizeof e->ts);
    *(uint8_t* )(base + dom->region.quality_off + 1u * e->index) = e->quality;
}

sdbus_status_t sdbus_write_frame(sdbus_t* bus, sdbus_domain_t dom,
                                 const sdbus_wr_ent_t* ents, size_t n)
{
    sdbus_status_t rc = sdbus_domain_check(bus, dom, SDBUS_S_RUN);
    if (rc) return rc;
    if (!ents) return SDBUS_E_INVAL;
    if (n == 0) return SDBUS_OK;   /* 空批次 no-op：不还原底版、不置 dirty */

    /* 整批校验先于一切 staging 改动（含 lazy 还原）：任一条目非法
     * 即整批拒绝，已过条目不会随本拍 commit 发布 */
    for (size_t i = 0; i < n; i++)
        if ((rc = ent_check(dom, &ents[i]))) return rc;

    sdbus_t* B = bus;
    sdbuf_t* b = (sdbuf_t*)sdbus_a_load_rlx_ptr(&B->back);
    /* lazy 拷贝：back 落后于 front 时先整段还原底版
     * （防上上拍数据残留）。front 原子读（relaxed 足够：
     * write 与 commit 串行，仅取拷贝源）。
     * dirty=1（本拍已写过同一 staging back）时底版已是最新内容，
     * 直接叠加即可。判据与 commit 的 gap-copy 一致
     * （last_dirty > valid_thru 且 dirty 区分"pending 已发布"与
     * "pending 在本 staging"两态）。 */
    if (B->last_dirty[dom->id] > b->valid_thru && !B->dirty[dom->id]) {
        sdbuf_t* f = (sdbuf_t*)sdbus_a_load_rlx_ptr(&B->front);
        memcpy(b->data + dom->region.value_off,
               f->data + dom->region.value_off,
               REGION_BYTES(dom));
    }

    uint32_t hint_idx = UINT32_MAX;
    size_t off_hint = 0;
    for (size_t i = 0; i < n; i++)
        ent_write(bus, dom, &ents[i], &hint_idx, &off_hint);

    B->last_dirty[dom->id] = B->seq_gen + 1;    /* 待发布序号 */
    B->dirty[dom->id] = 1;
    return SDBUS_OK;
}

/* ---- 成块写（packed 源，扩大 copy 粒度） ----
 * 逐 entry 写的粒度上限由 wr_ent_t 的交错布局决定（源不可合并）；
 * packed API 让调用方直接提供稠密值串，目的端 value/ts/quality
 * 三段皆连续 → 以整段 memcpy/填充成帧。 */

sdbus_status_t sdbus_write_packed(sdbus_t* bus, sdbus_domain_t dom,
                                  uint32_t start, uint32_t count,
                                  const void* vals, size_t bytes,
                                  uint32_t ts, uint8_t quality)
{
    sdbus_status_t rc = sdbus_domain_check(bus, dom, SDBUS_S_RUN);
    if (rc) return rc;
    if (!vals || count == 0) return SDBUS_E_INVAL;
    if (start >= dom->n_points || count > dom->n_points - start)
        return SDBUS_E_RANGE;

    /* 片内声明类型必须同构，否则 packed 串的步进解释不成立；
     * bytes 容量契约 ≔ type_size×count（与读侧 value_cap 对称），
     * 调用侧元素尺寸理解错误直接拒收而非静默截断 */
    sdbus_type_t t = dom->types[start];
    for (uint32_t p = 1; p < count; p++)
        if (dom->types[start + p] != t) return SDBUS_E_INVAL;
    size_t sz = sdbus_type_size(t);
    if (bytes != sz * (size_t)count) return SDBUS_E_INVAL;

    sdbus_t* B = bus;
    sdbuf_t* b = (sdbuf_t*)sdbus_a_load_rlx_ptr(&B->back);
    /* 部分覆盖 → 先还原底版（判据同 write_frame 的 lazy 还原） */
    if (B->last_dirty[dom->id] > b->valid_thru && !B->dirty[dom->id]) {
        sdbuf_t* f = (sdbuf_t*)sdbus_a_load_rlx_ptr(&B->front);
        memcpy(b->data + dom->region.value_off,
               f->data + dom->region.value_off,
               REGION_BYTES(dom));
    }

    size_t off = dom->region.value_off;
    for (uint32_t p = 0; p < start; p++)
        off += sdbus_type_size(dom->types[p]);

    uint8_t* base = b->data;
    memcpy(base + off, vals, sz * (size_t)count);
    /* ts 填充：经 memcpy（严格别名，4 字节常量折叠为零开销） */
    for (uint32_t p = 0; p < count; p++)
        memcpy(base + dom->region.ts_off + 4u * (start + p), &ts, sizeof ts);
    memset(base + dom->region.quality_off + start, quality, count);

    B->last_dirty[dom->id] = B->seq_gen + 1;    /* 待发布序号 */
    B->dirty[dom->id] = 1;
    return SDBUS_OK;
}

sdbus_status_t sdbus_replace_packed(sdbus_t* bus, sdbus_domain_t dom,
                                    const void* vals, size_t bytes,
                                    uint32_t ts, uint8_t quality)
{
    sdbus_status_t rc = sdbus_domain_check(bus, dom, SDBUS_S_RUN);
    if (rc) return rc;
    if (!vals) return SDBUS_E_INVAL;
    /* bytes 容量契约：必须恰为全域值区（布局同 read value_buf） */
    if (bytes != dom->region.value_size) return SDBUS_E_INVAL;

    /* 全量覆盖 → 无需 lazy 还原：1 次 memcpy + ts/quality 填充 */
    uint8_t* base =
        ((sdbuf_t*)sdbus_a_load_rlx_ptr(&bus->back))->data;
    memcpy(base + dom->region.value_off, vals, dom->region.value_size);

    /* ts 填充：经 memcpy（严格别名，同上） */
    for (uint32_t p = 0; p < dom->n_points; p++)
        memcpy(base + dom->region.ts_off + 4u * p, &ts, sizeof ts);
    memset(base + dom->region.quality_off, quality, dom->n_points);

    bus->last_dirty[dom->id] = bus->seq_gen + 1;
    bus->dirty[dom->id] = 1;
    return SDBUS_OK;
}

/* ---- 公共时间源：与 commit_ts/last_update_ts 同源同粒度（ts_unit）。
 * 0555bf9 重构时误删函数体、仅存头文件声明（静态库零引用不报错、
 * CI 全绿，消费者链接期才炸 —— api-review P1-1）。现为防复发，
 * sdbus_commit 亦复用本函数：每次提交都是它的链接与运行覆盖。 ---- */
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

    /* 1. 补拷缺口域：隔拍未写的域从 front 兜底（T12）。
     * back 取原子读（写者串行值稳定；原子化是为 get_stats 的
     * 任意线程观测 —— §7.1） */
    sdbuf_t* f    = (sdbuf_t*)sdbus_a_load_rlx_ptr(&bus->front);
    sdbuf_t* back = (sdbuf_t*)sdbus_a_load_rlx_ptr(&bus->back);
    for (size_t i = 0; i < bus->n_domains; i++) {
        if (bus->last_dirty[i] > back->valid_thru && !bus->dirty[i])
            memcpy(back->data + bus->domains[i].region.value_off,
                   f->data + bus->domains[i].region.value_off,
                   REGION_BYTES(&bus->domains[i]));
    }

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
        if (p != back && p != f &&
            sdbus_a_load_acq32(&p->refcnt) == 0)
            { cand = p; break; }
    }
    if (!cand) { sdbus_a_fetch_add_rlx32(&bus->n_busy, 1);   /* 任意线程观测 */
                 return SDBUS_E_BUSY; }

    /* 2. 定稿头 + 版本化域新鲜度（旧快照识别旧域）：dseq 全量重写，
     * last_update_ts 先从上一版携带（未写域保持旧时间戳）、本拍
     * 脏域改成本次提交时刻。经 memcpy 助手读写（严格别名，见
     * sdbus_internal.h） */
    sdbuf_t* pub = back;
    uint64_t s = ++bus->seq_gen;
    sdbus_a_store_rlx64(&pub->seq, s);   /* 共享原子（get_stats 诊断读），rlx */
    pub->valid_thru = s;
    pub->commit_ts  = sdbus_now(bus);    /* 同源同粒度，时间源唯一化 */
    {
        for (size_t i = 0; i < bus->n_domains; i++) {
            sdbuf_dseq_set(pub, bus->data_size, i, bus->last_dirty[i]);
            sdbuf_ts_set(pub, bus->data_size, bus->n_domains, i,
                         bus->dirty[i] ? pub->commit_ts
                             : sdbuf_ts_get(f, bus->data_size,
                                            bus->n_domains, i));
        }
    }

    /* 3/4. 发布（epoch 先于 front，顺序不可换——§5.4 双重校验前提） */
    sdbus_a_store_rel32(&pub->epoch, sdbus_a_load_rlx32(&pub->epoch) + 1);
    sdbus_a_store_rel_ptr(&bus->front, pub);   /* 单写者 store 即 exchange */
    sdbus_a_store_rlx_ptr(&bus->back, cand);

    /* 6. 清本拍 dirty */
    for (size_t i = 0; i < bus->n_domains; i++) bus->dirty[i] = 0;
    sdbus_a_fetch_add_rlx64(&bus->n_commits, 1);  /* 任意线程观测 */
    return SDBUS_OK;
}
