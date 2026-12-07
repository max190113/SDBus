/* SDBus example — 单进程裸用（spec 02 §11 P3 交付）
 * 典型 BMS 采样回路：注册 → freeze → N 拍写+commit → 快照跨拍读 →
 * stats/dump → destroy。另演示设定值下发与实测回灌。 */
#include <sdbus/sdbus_ext.h>
#include <stdio.h>
#include <string.h>

static void copy_percent(const sdbus_view_t* view, void* out)
{
    memcpy(out, view->value_buf, sizeof(uint16_t));
}

static int writeback_demo(void)
{
    static const sdbus_point_desc_t point[] = {
        { "percent", SDBUS_T_U16 },
    };
    sdbus_t* bus = sdbus_create(&(sdbus_config_t){ .pool_n = 4 });
    const char* step = "create bus";
    if (!bus) goto fail;

    step = "build desired and measured domains";
    sdbus_domain_t desired = sdbus_register_domain(bus,
        &(sdbus_domain_desc_t){ .name = "desired" });
    sdbus_domain_t measured = sdbus_register_domain(bus,
        &(sdbus_domain_desc_t){ .name = "measured" });
    if (!desired || !measured ||
        sdbus_register_points(bus, desired, point, 1) != SDBUS_OK ||
        sdbus_register_points(bus, measured, point, 1) != SDBUS_OK ||
        sdbus_freeze(bus) != SDBUS_OK) goto fail;

    /* Only desired state drives device I/O; the UI can display both domains. */
    step = "initialize subscriptions";
    uint32_t desired_id;
    uint8_t device_interest[2] = { 0 };
    sdbus_sub_t device_sub, ui_sub;
    if (sdbus_domain_id(bus, desired, &desired_id) != SDBUS_OK) goto fail;
    device_interest[desired_id] = 1;
    if (sdbus_sub_init(bus, &device_sub, device_interest,
                       SDBUS_SUB_UPDATES, 0) != SDBUS_OK ||
        sdbus_sub_init(bus, &ui_sub, NULL,
                       SDBUS_SUB_UPDATES, 0) != SDBUS_OK) goto fail;

    const sdbus_wr_ent_t request = {
        .index = 0, .type = SDBUS_T_U16, .val.u16 = 80,
        .ts = 1, .quality = 1,
    };
    step = "stage desired state";
    if (sdbus_write_frame(bus, desired, &request, 1) != SDBUS_OK) goto fail;

    uint16_t outgoing = 0;
    sdbus_poll_meta_t poll;
    step = "check uncommitted state is invisible";
    if (sdbus_poll_view(bus, &device_sub, copy_percent, &outgoing, &poll)
            != SDBUS_OK || poll.delivered) goto fail;

    step = "publish and receive desired state";
    if (sdbus_commit(bus) != SDBUS_OK ||
        sdbus_poll_view(bus, &device_sub, copy_percent, &outgoing, &poll)
            != SDBUS_OK || !poll.delivered || outgoing != request.val.u16)
        goto fail;

    /* Simulated device I/O runs after the callback has released its view. */
    printf("device adapter: send desired=%u%% (seq=%llu)\n", (unsigned)outgoing,
           (unsigned long long)poll.version.seq);

    /* The host publishes the report through the same serialized writer path. */
    const sdbus_wr_ent_t report = {
        .index = 0, .type = SDBUS_T_U16, .val.u16 = 78,
        .ts = 2, .quality = 1,
    };
    step = "publish measured state";
    if (sdbus_write_frame(bus, measured, &report, 1) != SDBUS_OK ||
        sdbus_commit(bus) != SDBUS_OK) goto fail;

    step = "check feedback does not trigger another send";
    if (sdbus_poll_view(bus, &device_sub, copy_percent, &outgoing, &poll)
            != SDBUS_OK || poll.delivered) goto fail;

    step = "copy desired and measured state from one version";
    uint16_t target = 0, actual = 0;
    sdbus_poll_ent_t displayed[] = {
        { .dom = desired,  .req = { .value_buf = &target, .value_cap = sizeof target } },
        { .dom = measured, .req = { .value_buf = &actual, .value_cap = sizeof actual } },
    };
    if (sdbus_poll_copy(bus, &ui_sub, displayed, 2, &poll) != SDBUS_OK ||
        !poll.delivered || target != request.val.u16 || actual != report.val.u16)
        goto fail;

    printf("UI: desired=%u%%, measured=%u%% (seq=%llu)\n",
           (unsigned)target, (unsigned)actual, (unsigned long long)poll.version.seq);

    sdbus_destroy(bus);
    return 0;

fail:
    fprintf(stderr, "writeback demo: %s failed\n", step);
    sdbus_destroy(bus);
    return 1;
}

int main(void)
{
    /* 1. 构建期：声明 schema（域 + 点） */
    sdbus_t* bus = sdbus_create(&(sdbus_config_t){ .pool_n = 4 });
    if (!bus) return 1;

    sdbus_domain_t cell = sdbus_register_domain(bus,
        &(sdbus_domain_desc_t){ .name = "cellpack" });
    if (!cell) return 1;
    static const sdbus_point_desc_t pts[] = {
        { "cell_volt", SDBUS_T_U16 },
        { "cell_temp", SDBUS_T_I16 },
        { "soc",       SDBUS_T_U16 },
    };
    if (sdbus_register_points(bus, cell, pts, 3) != SDBUS_OK) return 1;
    if (sdbus_freeze(bus) != SDBUS_OK) return 1;   /* seq=0 全零版本已发布 */

    /* 2. 数据面：模拟 10 拍采样（写 + 提交） */
    for (uint16_t tick = 1; tick <= 10; tick++) {
        sdbus_wr_ent_t e[3] = {
            { .index = 0, .type = SDBUS_T_U16, .val.u16 = 3200 + tick,
              .ts = tick, .quality = 3 },
            { .index = 1, .type = SDBUS_T_I16, .val.i16 = 25 + (int16_t)tick,
              .ts = tick, .quality = 3 },
            { .index = 2, .type = SDBUS_T_U16, .val.u16 = 80 + tick,
              .ts = tick, .quality = 3 },
        };
        if (sdbus_write_frame(bus, cell, e, 3) != SDBUS_OK) return 1;
        if (sdbus_commit(bus) != SDBUS_OK) return 1;
    }

    /* 3. 快照：跨拍持有，读到的永远是取快照那一刻的版本 */
    sdbus_snapshot_t* snap = sdbus_snapshot_ref(bus);   /* pin seq=10 */
    if (!snap) return 1;
    for (uint16_t k = 11; k <= 20; k++) {               /* 继续推进 10 拍 */
        sdbus_wr_ent_t e = { .index = 0, .type = SDBUS_T_U16,
                             .val.u16 = 3200 + k, .ts = k, .quality = 3 };
        if (sdbus_write_frame(bus, cell, &e, 1) != SDBUS_OK) return 1;
        if (sdbus_commit(bus) != SDBUS_OK) return 1;
    }

    uint16_t v[3]; uint32_t ts[3]; uint8_t q[3];
    sdbus_read_req_t rq = { .value_buf = v, .value_cap = sizeof v,
                            .ts_buf = ts, .quality_buf = q };
    sdbus_read_meta_t m;

    if (sdbus_snapshot_read(snap, cell, &rq, &m) != SDBUS_OK) return 1;
    printf("snapshot : seq=%llu volt=%u (frozen at tick 10)\n",
           (unsigned long long)m.version.seq, v[0]);

    if (sdbus_read(bus, cell, &rq, &m) != SDBUS_OK) return 1;
    printf("live read: seq=%llu volt=%u (tick 20)\n",
           (unsigned long long)m.version.seq, v[0]);
    sdbus_snapshot_unref(snap);                    /* 快照归还，池恢复 */

    /* 4. 观测：stats 与 dump */
    sdbus_stats_t st;
    sdbus_get_stats(bus, &st);
    printf("stats    : commits=%llu front_seq=%llu free=%u pinned_gap=%llu\n",
           (unsigned long long)st.commits,
           (unsigned long long)st.front_seq,
           st.free, (unsigned long long)st.pinned_gap);

    printf("---- sdbus_dump ----\n");
    sdbus_dump(bus, stdout);
    printf("--------------------\n");
    if (sdbus_validate(bus) != SDBUS_OK) {
        printf("validate : FAILED\n");
        return 1;
    }
    printf("validate : OK\n");

    sdbus_destroy(bus);
    if (writeback_demo() != 0) return 1;
    printf("example: OK\n");
    return 0;
}
