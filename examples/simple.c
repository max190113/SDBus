/* SDBus example — 单进程裸用（spec 02 §11 P3 交付）
 * 典型 BMS 采样回路：注册 → freeze → N 拍写+commit → 快照跨拍读 →
 * stats/dump → destroy。只依赖公开头，任何线程模型从 Core 视角都成立。 */
#include <sdbus/sdbus.h>
#include <stdio.h>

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
    printf("example: OK\n");
    return 0;
}
