/* SDBus Core — 读路径（spec 02 §5.2/§5.4/§5.5，P2）
 * pin 双重校验协议（front/epoch）；读与批量快照均在调用内 unpin。 */
#include "sdbus_internal.h"
#include <string.h>

/* ---- pin / unpin（spec 02 §5.2 伪码） ----
 * 读到稳定 buffer 即 pin 成功；unpin 前 buffer 不会被选为新 back。
 * 生命周期结束不复用或释放池；调用方必须在 destroy 前停止所有读者。 */
sdbuf_t* sdbus_core_pin(sdbus_t* bus, uint32_t* retries)
{
    if (sdbus_a_load_acq32(&bus->state) != SDBUS_S_RUN) return NULL;
    for (;;) {
        sdbuf_t* b = (sdbuf_t*)sdbus_a_load_sc_ptr(&bus->front);
        uint32_t e = sdbus_a_load_rlx32(&b->epoch);
        sdbus_a_fetch_add_sc32(&b->refcnt, 1);
        /* 双重校验：front 承载主安全，epoch 杀 ABA（§5.2） */
        if (sdbus_a_load_acq32(&b->epoch) != e) {
            sdbus_a_fetch_sub_rel32(&b->refcnt, 1);
            (*retries)++;
            sdbus_a_fetch_add_rlx32(&bus->n_retries, 1);
            continue;
        }
        if ((sdbuf_t*)sdbus_a_load_sc_ptr(&bus->front) != b) {
            sdbus_a_fetch_sub_rel32(&b->refcnt, 1);
            (*retries)++;
            sdbus_a_fetch_add_rlx32(&bus->n_retries, 1);
            continue;
        }
        /* 若生命周期已关闭，撤销本次 pin；pool 仍由调用方负责销毁。 */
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

/* 从已 pin 的 buffer 拷出。 */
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
        /* 版本化新鲜度与值来自同一版本。 */
        meta->version.seq       = sdbus_a_load_rlx64(&b->seq);
        meta->version.commit_ts = b->commit_ts;
        meta->last_dirty  = sdbuf_dseq_get(b, bus->data_size, dom->id);
        meta->last_update_ts =
            sdbuf_ts_get(b, bus->data_size, bus->n_domains, dom->id);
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

/* 所有请求先校验，一次 pin 后复制全部域。 */
sdbus_status_t sdbus_snapshot_copy(sdbus_t* bus, sdbus_snapshot_ent_t* ents,
                                   size_t n, sdbus_version_t* version)
{
    if (!bus || bus->magic != SDBUS_BUS_MAGIC) return SDBUS_E_INVAL;
    if (sdbus_a_load_acq32(&bus->state) != SDBUS_S_RUN) return SDBUS_E_NOTRUN;
    if (n && !ents) return SDBUS_E_INVAL;
    for (size_t i = 0; i < n; i++) {
        sdbus_domain_t dom = ents[i].dom;
        sdbus_status_t rc = sdbus_domain_check(bus, dom, SDBUS_S_RUN);
        if (rc) return rc;
        if (!ents[i].req.value_buf ||
            ents[i].req.value_cap < dom->region.value_size)
            return SDBUS_E_INVAL;
    }
    uint32_t retries = 0;
    sdbuf_t* b = sdbus_core_pin(bus, &retries);
    if (!b) return SDBUS_E_NOTRUN;
    for (size_t i = 0; i < n; i++) {
        sdbus_core_copy_out(bus, ents[i].dom, b, &ents[i].req, ents[i].meta);
        if (ents[i].meta) ents[i].meta->was_retried = retries;
    }
    if (version) {
        version->seq = sdbus_a_load_rlx64(&b->seq);
        version->commit_ts = b->commit_ts;
    }
    sdbus_core_unpin(b);
    return SDBUS_OK;
}
