/* SDBus Core — 订阅与 poll（spec 05 §3）
 *
 * 复用现有快照池与 pin 协议（reader.c 助手）：poll 先 pin 一个当前
 * 快照，再用**这个版本**判定到期与域更新状态并交付。无结果或校验
 * 失败不推进游标；成功交付（last_seq 推进）只发生在 pin 之后。
 *
 * 订阅对象在调用方存储（零堆分配），Core 不建订阅者列表——commit
 * 因此保持 O(1)，永不遍历订阅者（spec 05 §5）。 */
#include <sdbus/sdbus_ext.h>
#include "sdbus_internal.h"
#include <string.h>

#define SDBUS_SUB_MAGIC UINT32_C(0x53554200)   /* 'SUB\0' */

/* ---- 建立订阅（RUN 生命周期内；spec 05 §3）---- */
sdbus_status_t sdbus_sub_init(sdbus_t* bus, sdbus_sub_t* sub,
                              const uint8_t* interest,
                              sdbus_sub_mode_t mode, uint32_t every_n)
{
    if (!bus || bus->magic != SDBUS_BUS_MAGIC || !sub) return SDBUS_E_INVAL;
    if (sdbus_a_load_acq32(&bus->state) != SDBUS_S_RUN) return SDBUS_E_NOTRUN;
    if (mode != SDBUS_SUB_UPDATES && mode != SDBUS_SUB_PERIODIC)
        return SDBUS_E_INVAL;
    if (mode == SDBUS_SUB_PERIODIC && every_n == 0) return SDBUS_E_INVAL;

    /* 全量校验先于任何写入（追加审计 P1-3：原实现先 memset 再校验
     * interest，非法值返回 E_INVAL 时已摧毁调用方既有的 sub 游标，
     * 违反零副作用契约） */
    if (interest)
        for (size_t i = 0; i < bus->n_domains; i++)
            if (interest[i] > 1) return SDBUS_E_INVAL;

    /* 清零后填：订阅绑定这个唯一 RUN 生命周期。
     * base/last_seq = 当前发布版本；**不隐式交付当前版本**——要初始
     * 全量的调用方在建游标时读同一基准（spec 05 §3 counterpart） */
    sdbus_sub_t initialized;
    memset(&initialized, 0, sizeof initialized);
    for (size_t i = 0; i < bus->n_domains; i++) {
        uint8_t v = interest ? interest[i] : 1;
        initialized.interest[i] = v;
        if (v) initialized.n_interest++;
    }

    /* 基准版本经 pin 协议读：refcnt 挡住回收 + 与发布 release 链建立
     * happens-before，seq 读无竞争。pin 内部复核 state。 */
    uint32_t retries = 0;
    sdbuf_t* f = sdbus_core_pin(bus, &retries);
    if (!f) return SDBUS_E_NOTRUN;
    uint64_t s0 = sdbus_a_load_rlx64(&f->seq);
    initialized.base_seq  = s0;
    initialized.last_seq  = s0;
    sdbus_core_unpin(f);
    initialized.mode      = (uint8_t)mode;
    initialized.every_n   = every_n;
    initialized.owner_bus = bus;
    initialized.magic     = SDBUS_SUB_MAGIC;
    *sub = initialized;
    return SDBUS_OK;
}

/* ---- 入口契约：bus 活 + RUN + 订阅属本代（spec 05 §3）---- */
static sdbus_status_t poll_entry(sdbus_t* bus, const sdbus_sub_t* sub)
{
    if (!bus || bus->magic != SDBUS_BUS_MAGIC) return SDBUS_E_INVAL;
    if (sdbus_a_load_acq32(&bus->state) != SDBUS_S_RUN) return SDBUS_E_NOTRUN;
    if (!sub || sub->magic != SDBUS_SUB_MAGIC) return SDBUS_E_INVAL;
    if (sub->owner_bus != (void*)bus)
        return SDBUS_E_INVAL;
    return SDBUS_OK;
}

static int has_changes(const sdbus_t* bus, const sdbus_sub_t* sub,
                       const sdbuf_t* b)
{
    for (size_t i = 0; i < bus->n_domains; i++)
        if (sub->interest[i] &&
            sdbuf_dseq_get(b, bus->data_size, i) > sub->last_seq)
            return 1;
    return 0;
}

/* pin 后统一判定到期，并写入 poll 级元数据 */
static int judge_due(const sdbus_sub_t* sub, const sdbuf_t* b,
                     uint64_t seq, int any_changed, sdbus_poll_meta_t* meta)
{
    int due;
    uint64_t skipped = 0;

    if (sub->mode == SDBUS_SUB_UPDATES) {
        due = any_changed;                  /* 不比较值，同值写入也是更新 */
        if (due) skipped = seq - sub->last_seq - 1;
    } else {
        /* 周期相位以 base_seq 为原点（订阅建立时的版本），整数除法 */
        uint64_t q_now  = (seq - sub->base_seq) / sub->every_n;
        uint64_t q_last = (sub->last_seq - sub->base_seq) / sub->every_n;
        due = (q_now > q_last);             /* 关注域未更新也交付 */
        if (due) skipped = q_now - q_last - 1;
    }

    if (meta) {
        memset(meta, 0, sizeof *meta);
        meta->version.seq       = seq;
        meta->version.commit_ts = b->commit_ts;
        meta->delivered = due ? 1u : 0u;
        if (due) meta->skipped = skipped;
    }
    return due;
}

/* ---- 复制式交付 ---- */
sdbus_status_t sdbus_poll_copy(sdbus_t* bus, sdbus_sub_t* sub,
                               sdbus_poll_ent_t* ents, size_t n,
                               sdbus_poll_meta_t* meta)
{
    sdbus_status_t rc = poll_entry(bus, sub);
    if (rc) return rc;

    /* 参数校验全部先于 pin：E_INVAL/E_RANGE 零副作用（与 commit 的
     * E_BUSY 零副作用同一纪律——游标与后台都不动） */
    if (n && !ents) return SDBUS_E_INVAL;
    if (n && n != sub->n_interest) return SDBUS_E_INVAL;
    if (!n && sub->n_interest && sub->mode == SDBUS_SUB_UPDATES)
        return SDBUS_E_INVAL;
    uint8_t seen[SDBUS_MAX_DOMAINS] = { 0 };
    for (size_t k = 0; k < n; k++) {
        sdbus_domain_t dom = ents[k].dom;
        rc = sdbus_domain_check(bus, dom, SDBUS_S_RUN);
        if (rc) return rc;
        if (!sub->interest[dom->id]) return SDBUS_E_INVAL;
        if (seen[dom->id]) return SDBUS_E_INVAL;
        seen[dom->id] = 1;
        const sdbus_read_req_t* rq = &ents[k].req;
        if (!sdbus_read_req_valid(dom, rq)) return SDBUS_E_INVAL;
    }

    uint32_t retries = 0;
    sdbuf_t* b = sdbus_core_pin(bus, &retries);
    if (!b) return SDBUS_E_NOTRUN;          /* pin 期间被 deactivate（§7a） */

    const uint64_t seq = sdbus_a_load_rlx64(&b->seq);
    int any_changed = 0;
    for (size_t k = 0; k < n; k++) {
        int changed = sdbuf_dseq_get(b, bus->data_size, ents[k].dom->id)
                      > sub->last_seq;
        ents[k].changed = (uint8_t)changed;
        any_changed |= changed;
    }

    int due = judge_due(sub, b, seq, any_changed, meta);
    if (!due) { sdbus_core_unpin(b); return SDBUS_OK; }   /* 游标不动 */

    /* 交付 = 关注域从同一次 pin 的版本拷出（版本一致；不补发中间版本），
     * 拷出不可能失败（容量已校验）→ 成功交付推进 last_seq */
    for (size_t k = 0; k < n; k++)
        sdbus_core_copy_out(bus, ents[k].dom, b, &ents[k].req, NULL);
    sub->last_seq = seq;
    sdbus_core_unpin(b);
    return SDBUS_OK;
}

/* ---- 只读借用交付（作用域回调，方案 A 2026-12-06）：pin 在本次
 * 调用内闭环，借用存活期被 API 形状钉死，不产生句柄、无长持口子 ---- */
sdbus_status_t sdbus_poll_view(sdbus_t* bus, sdbus_sub_t* sub,
                               sdbus_view_fn fn, void* udata,
                               sdbus_poll_meta_t* meta)
{
    sdbus_status_t rc = poll_entry(bus, sub);
    if (rc) return rc;
    if (!fn) return SDBUS_E_INVAL;

    uint32_t retries = 0;
    sdbuf_t* b = sdbus_core_pin(bus, &retries);
    if (!b) return SDBUS_E_NOTRUN;          /* pin 期间被 deactivate（§7a） */

    const uint64_t seq = sdbus_a_load_rlx64(&b->seq);
    int any_changed = sub->mode == SDBUS_SUB_UPDATES && has_changes(bus, sub, b);
    int due = judge_due(sub, b, seq, any_changed, meta);
    if (!due) { sdbus_core_unpin(b); return SDBUS_OK; }   /* 游标不动 */

    /* 逐关注域回调：交付该版本内本域的只读视图 sdbus_view_t（版本
     * 一致；未更新的域照常交付，updated_this_seq 与 changed 分别表示
     * 本版本内更新与上次交付以来的更新）。
     * 回调内只应做纯内存操作（现场编码/复制）；回调返回后立即
     * 解 pin——借用不可越出本函数（spec 05 §3） */
    for (size_t i = 0; i < bus->n_domains; i++) {
        if (!sub->interest[i]) continue;
        sdbus_domain_t dom = &bus->domains[i];
        uint64_t dseq = sdbuf_dseq_get(b, bus->data_size, i);

        sdbus_view_t vw;
        vw.dom        = dom;
        vw.version.seq       = seq;
        vw.version.commit_ts = b->commit_ts;
        vw.value_buf  = b->data + dom->region.value_off;
        vw.ts         = (const uint32_t*)(b->data + dom->region.ts_off);
        vw.quality    = b->data + dom->region.quality_off;
        vw.n_points   = dom->n_points;
        vw.updated_this_seq =
            (uint8_t)(vw.version.seq != 0 && dseq == vw.version.seq);
        vw.changed = (uint8_t)(dseq > sub->last_seq);

        /* worst_quality = 本切片最差点质量。 */
        uint8_t worst = 0xFFu;
        for (uint32_t j = 0; j < vw.n_points; j++)
            if (vw.quality[j] < worst) worst = vw.quality[j];
        vw.worst_quality = worst;

        fn(&vw, udata);
    }
    sub->last_seq = seq;
    sdbus_core_unpin(b);
    return SDBUS_OK;
}
