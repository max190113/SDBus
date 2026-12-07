/* SDBus Core — 读路径（spec 02 §5.2/§5.4/§5.5，P2）
 * pin 双重校验协议（front/epoch），read 与 snapshot_ref 共用；
 * read 瞬态 pin 拷出即 unpin，snapshot 族 pin 跨拍长持有。 */
#include "sdbus_internal.h"
#include <string.h>

/* ---- pin / unpin（spec 02 §5.2 伪码 + §7a 状态复核） ----
 * 读到稳定 buffer 即 pin 成功；unpin 前 buffer 不会被选为新 back。
 * 末尾的 state 复核是 §7a 的关键配对（Dekker 型）：
 *   读者：refcnt++ (relaxed) → load state (acquire)
 *   重置：store state (release) → load refcnt (acquire)
 * 若读者看到 RUN，则其 refcnt++ 必定先于 drain 的 refcnt 读（drain 会
 * 等它 unpin）；否则读者看到 BUILD 自行 unpin 返回 ENOTRUN。
 * 缺这一条，freeze 的 drain 可能漏掉"刚过状态检查、尚未计数"的读者。 */
sdbuf_t* sdbus_core_pin(sdbus_t* bus, uint32_t* retries)
{
    for (;;) {
        sdbuf_t* b = (sdbuf_t*)sdbus_a_load_acq_ptr(&bus->front);
        uint32_t e = sdbus_a_load_rlx32(&b->epoch);
        sdbus_a_fetch_add_rlx32(&b->refcnt, 1);
        /* 双重校验：front 承载主安全，epoch 杀 ABA（§5.2） */
        if (sdbus_a_load_acq32(&b->epoch) != e) {
            sdbus_a_fetch_sub_rel32(&b->refcnt, 1);
            (*retries)++;
            sdbus_a_fetch_add_rlx32(&bus->n_retries, 1);
            continue;
        }
        if ((sdbuf_t*)sdbus_a_load_acq_ptr(&bus->front) != b) {
            sdbus_a_fetch_sub_rel32(&b->refcnt, 1);
            (*retries)++;
            sdbus_a_fetch_add_rlx32(&bus->n_retries, 1);
            continue;
        }
        /* §7a 复核：deactivate 后不再 pin，交由调用方返回 ENOTRUN */
        if (sdbus_a_load_acq32(&bus->state) != SDBUS_S_RUN) {
            sdbus_a_fetch_sub_rel32(&b->refcnt, 1);
            return NULL;
        }
        return b;
    }
}

void sdbus_core_unpin(sdbuf_t* b)
{
    sdbus_a_fetch_sub_rel32(&b->refcnt, 1);
}

/* 从已 pin 的 buffer 拷出（read 与 snapshot_read 共用） */
sdbus_status_t sdbus_core_copy_out(const sdbus_t* bus,
                                   const sdbus_domain_t dom,
                                   const sdbuf_t* b,
                                   sdbus_read_req_t* req,
                                   sdbus_read_meta_t* meta)
{
    memcpy(req->value_buf, b->data + dom->region.value_off,
           dom->region.value_size);
    if (req->ts_buf)
        memcpy(req->ts_buf, b->data + dom->region.ts_off,
               sizeof(uint32_t) * dom->n_points);
    if (req->quality_buf)
        memcpy(req->quality_buf, b->data + dom->region.quality_off,
               dom->n_points);

    if (meta) {
        /* 版本化新鲜度：dseq 随版本走，旧快照如实报旧拍（§5.5/T14） */
        meta->version.seq       = sdbus_a_load_rlx64(&b->seq);
        meta->version.commit_ts = b->commit_ts;
        meta->last_dirty  = SDBUF_DSEQ(b, bus->data_size)[dom->id];
        meta->last_update_ts =
            SDBUF_LAST_UPDATE_TS(b, bus->data_size, bus->n_domains)[dom->id];
        meta->updated_this_seq =
            (uint8_t)(meta->version.seq != 0
                      && meta->last_dirty == meta->version.seq);
        meta->was_retried = 0;
    }
    return SDBUS_OK;
}

/* ---- read：瞬态 pin，拷出即 unpin ---- */
sdbus_status_t sdbus_read(sdbus_t* bus, sdbus_domain_t dom,
                          sdbus_read_req_t* req, sdbus_read_meta_t* meta)
{
    sdbus_status_t rc = sdbus_domain_check(bus, dom, SDBUS_S_RUN);
    if (rc) return rc;
    if (!req || !req->value_buf ||
        req->value_cap < dom->region.value_size) return SDBUS_E_INVAL;

    uint32_t retries = 0;
    sdbuf_t* b = sdbus_core_pin(bus, &retries);
    if (!b) return SDBUS_E_NOTRUN;      /* §7a：pin 期间被 deactivate */
    rc = sdbus_core_copy_out(bus, dom, b, req, meta);
    if (meta) meta->was_retried = retries;
    sdbus_core_unpin(b);
    return rc;
}

/* ---- snapshot 族：pin 跨拍长持有（§5.5） ---- */
sdbus_snapshot_t* sdbus_snapshot_ref(sdbus_t* bus)
{
    if (!bus || bus->magic != SDBUS_BUS_MAGIC ||
        sdbus_a_load_acq32(&bus->state) != SDBUS_S_RUN) return NULL;

    uint32_t retries = 0;
    sdbuf_t* b = sdbus_core_pin(bus, &retries);
    if (!b) return NULL;               /* §7a：pin 期间被 deactivate */

    sdbus_snapshot_t* snap =
        (sdbus_snapshot_t*)sdbus_plat_alloc(sizeof *snap, 0);
    if (!snap) { sdbus_core_unpin(b); return NULL; }  /* alloc 失败含首试即败 */
    snap->magic = SDBUS_SNAP_MAGIC;
    snap->bus   = bus;
    snap->buf   = b;
    return snap;
}

sdbus_status_t sdbus_snapshot_read(const sdbus_snapshot_t* snap,
                                   sdbus_domain_t dom,
                                   sdbus_read_req_t* req,
                                   sdbus_read_meta_t* meta)
{
    /* magic 校验自身即防野指针值/已 unref 的 snap（T8 同型） */
    if (!snap || snap->magic != SDBUS_SNAP_MAGIC) return SDBUS_E_INVAL;
    /* 域必须属于本 bus（state=0：跨 deactivate 的 BUILD 态读取合法，
     * §7a——池未释放，snapshot 已 pin 的 buffer 内容稳定） */
    sdbus_status_t rc = sdbus_domain_check(snap->bus, dom, 0);
    if (rc) return rc;
    if (!req || !req->value_buf ||
        req->value_cap < dom->region.value_size) return SDBUS_E_INVAL;

    return sdbus_core_copy_out(snap->bus, dom, snap->buf, req, meta);
}

void sdbus_snapshot_unref(sdbus_snapshot_t* snap)
{
    if (!snap || snap->magic != SDBUS_SNAP_MAGIC) return;
    snap->magic = 0;          /* 双 unref 二次进入时 magic 失配被挡 */
    sdbus_core_unpin(snap->buf);
    sdbus_plat_free(snap);
}
