/* SDBus P3 测试 — 观测接口与点名（spec 02 §6/§10：T11/T18 + stats/validate/
 * dump + 点名决策落地）
 * 白盒部分：直接 include internal 触发分层自校验的被踩坏路径。 */
#include <sdbus/sdbus_ext.h>
#include "sdbus_internal.h"
#include <stdio.h>
#include <string.h>

static int g_fail = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); g_fail++; } } \
    while (0)

/* ---- 建库（cellpack 3 点混型 + power 2 点） ---- */
static const sdbus_point_desc_t k_cell[] = {
    { "cell_volt", SDBUS_T_U16 }, { "cell_temp", SDBUS_T_I16 },
    { "soc",       SDBUS_T_U16 },
};
static const sdbus_point_desc_t k_pwr[] = {
    { "pack_p", SDBUS_T_F32 }, { "pack_i", SDBUS_T_F32 },
};

static sdbus_t* build_std_with_hooks(uint32_t pool_n,
                                     sdbus_commit_hook_fn commit_hook, void* commit_data,
                                     sdbus_busy_handler_fn handler, void* busy_data)
{
    sdbus_t* b = sdbus_create(&(sdbus_config_t){ .pool_n = pool_n });
    if (!b) return NULL;
    if (sdbus_set_commit_hook(b, commit_hook, commit_data) != SDBUS_OK ||
        sdbus_set_busy_handler(b, handler, busy_data) != SDBUS_OK) {
        sdbus_destroy(b);
        return NULL;
    }
    sdbus_domain_t d0 = sdbus_register_domain(b,
        &(sdbus_domain_desc_t){ .name = "cellpack" });
    sdbus_domain_t d1 = sdbus_register_domain(b,
        &(sdbus_domain_desc_t){ .name = "power" });
    if (!d0 || !d1) return NULL;
    if (sdbus_register_points(b, d0, k_cell, 3)) return NULL;
    if (sdbus_register_points(b, d1, k_pwr, 2)) return NULL;
    if (sdbus_freeze(b) != SDBUS_OK) return NULL;
    return b;
}

static sdbus_t* build_std(uint32_t pool_n)
{
    return build_std_with_hooks(pool_n, NULL, NULL, NULL, NULL);
}

static void count_commit_hook(uint64_t seq, void* udata)
{
    uint64_t* last_seq = (uint64_t*)udata;
    *last_seq = seq;
}

static sdbus_domain_t dom_at(sdbus_t* b, const char* n)
{ return sdbus_lookup_domain(b, n); }

static sdbus_wr_ent_t ent_u16(uint32_t i, uint16_t v)
{
    return (sdbus_wr_ent_t){ .index = i, .type = SDBUS_T_U16,
                             .val.u16 = v, .ts = 1, .quality = 3 };
}

/* T18 + 点名：point_info 逐点核对名字/类型/偏移，偏移累加+末点尺寸
 * == domain_value_size（绑定层可完整生成的依据） */
static void t18_introspect(void)
{
    sdbus_t* b = build_std(4);
    CHECK(b != NULL, "T18 build");
    struct { const char* dom; const sdbus_point_desc_t* pts; size_t n; } doms[] = {
        { "cellpack", k_cell, 3 }, { "power", k_pwr, 2 },
    };
    for (int g = 0; g < 2; g++) {
        sdbus_domain_t d = dom_at(b, doms[g].dom);
        CHECK(d != NULL, "T18 dom");

        size_t expect_off = 0;
        for (uint32_t i = 0; i < doms[g].n; i++) {
            sdbus_point_info_t pi;
            CHECK(sdbus_point_info(b, d, i, &pi) == SDBUS_OK, "T18 info rc");
            CHECK(pi.name != NULL && strcmp(pi.name, doms[g].pts[i].name) == 0,
                  "T18 point name preserved");
            CHECK(pi.type == doms[g].pts[i].type, "T18 point type");
            CHECK(pi.value_off == expect_off, "T18 dense offsets");
            expect_off += sdbus_type_size(pi.type);
        }
        CHECK(expect_off == sdbus_domain_value_size(b, d),
              "T18 offset sum == value_size");
        sdbus_point_info_t pi;
        CHECK(sdbus_point_info(b, d, (uint32_t)doms[g].n, &pi) == SDBUS_E_RANGE,
              "T18 out-of-range index");
    }
    sdbus_destroy(b);
}

/* stats：计数器/pin/gap/busy 全字段行为 */
static void t_stats(void)
{
    sdbus_t* b = build_std(4);
    sdbus_domain_t cell = dom_at(b, "cellpack");
    sdbus_stats_t st;

    sdbus_get_stats(b, &st);
    CHECK(st.commits == 0 && st.front_seq == 0 && st.busy == 0,
          "stats initial zero");
    CHECK(st.pinned == 0 && st.pinned_gap == 0, "stats initial no pin");
    CHECK(st.free >= 1, "stats initial has spare");

    sdbus_wr_ent_t e = ent_u16(0, 1);
    for (int i = 0; i < 3; i++) {
        CHECK(sdbus_write_frame(b, cell, &e, 1) == SDBUS_OK, "st write");
        CHECK(sdbus_commit(b) == SDBUS_OK, "st commit");
    }
    sdbus_get_stats(b, &st);
    CHECK(st.commits == 3 && st.front_seq == 3, "stats counts commits/seq");

    /* 白盒 pin → gap 随后续 commit 增长；unref → 归零 */
    uint32_t retries = 0;
    sdbuf_t* s = sdbus_core_pin(b, &retries);   /* pin seq=3 版本 */
    CHECK(s != NULL, "st internal pin");
    sdbus_get_stats(b, &st);
    CHECK(st.pinned == 1 && st.pinned_gap == 0, "stats pin visible, gap 0");

    CHECK(sdbus_write_frame(b, cell, &e, 1) == SDBUS_OK, "st write 2");
    CHECK(sdbus_commit(b) == SDBUS_OK, "st commit 4");
    sdbus_get_stats(b, &st);
    CHECK(st.commits == 4 && st.front_seq == 4, "stats after 4th");
    CHECK(st.pinned == 1 && st.pinned_gap == 1,
          "stats gap detects pinned old version");

    sdbus_core_unpin(s);
    sdbus_get_stats(b, &st);
    CHECK(st.pinned == 0 && st.pinned_gap == 0, "stats gap cleared after unref");

    /* busy：pool=3 + 持快照到唯一空隙耗尽 → E_BUSY 计数 */
    uint64_t hook_seq = 0;
    sdbus_t* b3 = build_std_with_hooks(3, count_commit_hook, &hook_seq, NULL, NULL);
    sdbus_domain_t c3 = dom_at(b3, "cellpack");
    sdbus_wr_ent_t e3 = ent_u16(0, 5);
    CHECK(sdbus_write_frame(b3, c3, &e3, 1) == SDBUS_OK, "busy w1");
    CHECK(sdbus_commit(b3) == SDBUS_OK, "busy c1");
    CHECK(hook_seq == 1, "hook notified successful commit before busy");
    sdbuf_t* s3 = sdbus_core_pin(b3, &retries);
    CHECK(s3 != NULL, "busy pin");
    CHECK(sdbus_write_frame(b3, c3, &e3, 1) == SDBUS_OK, "busy w2");
    CHECK(sdbus_commit(b3) == SDBUS_OK, "busy c2 spare");
    CHECK(hook_seq == 2, "hook notified second successful commit");
    CHECK(sdbus_write_frame(b3, c3, &e3, 1) == SDBUS_OK, "busy w3");
    CHECK(sdbus_commit(b3) == SDBUS_E_BUSY, "busy exhausted");
    CHECK(hook_seq == 2, "E_BUSY does not notify");
    CHECK(sdbus_write_frame(b3, c3, &e3, 1) == SDBUS_OK, "busy w4");
    CHECK(sdbus_commit(b3) == SDBUS_E_BUSY, "busy still exhausted");
    CHECK(hook_seq == 2, "repeated E_BUSY does not notify");
    sdbus_get_stats(b3, &st);
    CHECK(st.busy >= 2, "stats busy count");
    sdbus_core_unpin(s3);
    CHECK(sdbus_commit(b3) == SDBUS_OK, "busy resume");
    CHECK(hook_seq == 3, "hook resumes after successful commit");
    sdbus_destroy(b3);
    sdbus_destroy(b);
}

struct busy_log {
    sdbus_busy_action_t action;
    unsigned calls;
    sdbuf_t* pin;
};

static sdbus_busy_action_t on_busy(uint32_t attempt, void* udata)
{
    struct busy_log* log = udata;
    CHECK(attempt == log->calls++, "handler attempt is local to commit");
    if (log->action == SDBUS_BUSY_RETRY && log->calls >= 2) {
        if (!log->pin) return SDBUS_BUSY_STOP;
        sdbus_core_unpin(log->pin);  /* 模拟等待期间读者释放槽位 */
        log->pin = NULL;
    }
    return log->action;
}

static void t_busy_handler(void)
{
    struct busy_log log = { .action = SDBUS_BUSY_STOP };
    uint64_t hook_seq = 0;
    sdbus_t* b = build_std_with_hooks(3, count_commit_hook, &hook_seq, on_busy, &log);
    CHECK(b != NULL, "busy handler build");
    if (!b) return;
    sdbus_domain_t cell = dom_at(b, "cellpack");
    sdbus_domain_t power = dom_at(b, "power");
    uint32_t retries = 0;

    sdbuf_t* pin = sdbus_core_pin(b, &retries);   /* 最初版本跨过一次发布 */
    CHECK(pin != NULL, "busy handler pin");
    if (!pin) { sdbus_destroy(b); return; }
    float pwr[2] = { 12.5f, 4.0f };
    CHECK(sdbus_replace_packed(b, power, pwr, sizeof pwr, 10, 3) == SDBUS_OK,
          "stage base power");
    CHECK(sdbus_commit(b) == SDBUS_OK && hook_seq == 1 && log.calls == 0,
          "publish without contention");

    sdbus_wr_ent_t e = ent_u16(0, 42);
    CHECK(sdbus_write_frame(b, cell, &e, 1) == SDBUS_OK, "stage cell");
    CHECK(sdbus_commit(b) == SDBUS_E_BUSY && log.calls == 1, "STOP logs only");
    CHECK(hook_seq == 1, "STOP does not publish");
    log.calls = 0;
    log.action = (sdbus_busy_action_t)-1;
    CHECK(sdbus_commit(b) == SDBUS_E_INVAL && hook_seq == 1,
          "invalid busy action does not publish");
    log.calls = 0;
    log.action = SDBUS_BUSY_RETRY;
    CHECK(sdbus_commit(b) == SDBUS_E_BUSY && log.calls == 2 && hook_seq == 1,
          "handler can stop after a retry");
    log.calls = 0;
    log.pin = pin;
    CHECK(sdbus_commit(b) == SDBUS_OK && log.calls == 2 && hook_seq == 2,
          "same commit publishes after reader releases");
    if (log.pin) sdbus_core_unpin(log.pin);

    uint16_t values[3] = { 0 };
    sdbus_read_req_t req = { .value_buf = values, .value_cap = sizeof values };
    sdbus_read_meta_t meta;
    CHECK(sdbus_read(b, cell, &req, &meta) == SDBUS_OK && meta.version.seq == 2 &&
          values[0] == 42, "retry preserves staged writes");
    float read_pwr[2] = { 0 };
    req = (sdbus_read_req_t){ .value_buf = read_pwr, .value_cap = sizeof read_pwr };
    CHECK(sdbus_read(b, power, &req, &meta) == SDBUS_OK &&
          read_pwr[0] == pwr[0] && read_pwr[1] == pwr[1] && meta.last_dirty == 1,
          "retry carries forward unchanged domain");
    sdbus_stats_t stats;
    sdbus_get_stats(b, &stats);
    CHECK(stats.busy == 6 && stats.commits == 2, "stats count failed slot scans");
    sdbus_destroy(b);
}

/* 配池规则：R 个在飞读者各占一个不同的旧版本并轮换时，
 * pool_n=R+3 永不 E_BUSY，pool_n=R+2 可被挤兑（sdbus.h pool_n 注释） */
static int busy_under_readers(uint32_t pool_n, uint32_t readers)
{
    sdbus_t* b = build_std(pool_n);
    if (!b) return -1;
    sdbus_domain_t c = dom_at(b, "cellpack");
    sdbuf_t* pins[8] = { 0 };
    uint32_t retries = 0, held = 0;
    int busy = 0;
    for (uint16_t v = 1; v <= 64; v++) {
        /* 最老的读者读完离开，新读者 pin 当前版本 */
        if (held == readers) {
            sdbus_core_unpin(pins[0]);
            memmove(pins, pins + 1, sizeof pins[0] * --held);
        }
        pins[held++] = sdbus_core_pin(b, &retries);
        /* 连发两版：第二次提交时 R 个 pin 全部落在非 front/back 旧版本 */
        for (int k = 0; k < 2 && !busy; k++) {
            sdbus_wr_ent_t e = ent_u16(0, v);
            if (sdbus_write_frame(b, c, &e, 1) != SDBUS_OK) busy = -1;
            else {
                sdbus_status_t rc = sdbus_commit(b);
                if (rc == SDBUS_E_BUSY) busy = 1;
                else if (rc != SDBUS_OK) busy = -1;
            }
        }
        if (busy) break;
    }
    for (uint32_t i = 0; i < held; i++) sdbus_core_unpin(pins[i]);
    sdbus_destroy(b);
    return busy;
}

static void t_busy_sizing(void)
{
    for (uint32_t r = 1; r <= 5; r++) {
        CHECK(busy_under_readers(r + 3, r) == 0, "pool_n=readers+3 never busy");
        CHECK(busy_under_readers(r + 2, r) == 1, "pool_n=readers+2 can be busy");
    }
}

/* validate：分层自校验（正常路径 + 白盒踩坏各层） */
static void t_validate(void)
{
    /* BUILD 态（注册后 freeze 前）：域表活、池未建 → OK */
    sdbus_t* b = sdbus_create(&(sdbus_config_t){ .pool_n = 4 });
    CHECK(b != NULL, "va create");
    sdbus_domain_t d = sdbus_register_domain(b,
        &(sdbus_domain_desc_t){ .name = "cellpack" });
    CHECK(d != NULL, "va reg dom");
    CHECK(sdbus_register_points(b, d, k_cell, 3) == SDBUS_OK, "va reg pts");
    CHECK(sdbus_validate(b) == SDBUS_OK, "va BUILD ok");

    CHECK(sdbus_freeze(b) == SDBUS_OK, "va freeze");
    CHECK(sdbus_validate(b) == SDBUS_OK, "va RUN ok");

    CHECK(sdbus_validate(NULL) == SDBUS_E_INVAL, "va NULL handle");
    {   /* 垃圾 handle：可读但非 sdbus 内存 → magic 校验拒绝（不保证
         * 不可读指针不崩——那是 OS 页保护的事，不是库的契约） */
        static uint64_t junk[8] = { 0xdeadbeef };
        CHECK(sdbus_validate((sdbus_t*)(void*)junk) == SDBUS_E_INVAL,
              "va bogus handle");
    }

    /* 白盒：踩坏域层 → 报错且不崩，恢复后转绿（本库单域，
     * 踩 domains[0]） */
    uint32_t keep = b->domains[0].magic;
    b->domains[0].magic = 0;
    CHECK(sdbus_validate(b) == SDBUS_E_INVAL, "va detects broken domain");
    b->domains[0].magic = keep;
    CHECK(sdbus_validate(b) == SDBUS_OK, "va recovers after fix");

    /* 白盒：踩坏池层（buffer magic） */
    uint32_t kbuf = b->pool[0]->magic;
    b->pool[0]->magic = 0;
    CHECK(sdbus_validate(b) == SDBUS_E_INVAL, "va detects broken buffer");
    b->pool[0]->magic = kbuf;
    CHECK(sdbus_validate(b) == SDBUS_OK, "va recovers buffer");

    /* 白盒：踩坏布局层（value_size 与点尺寸和不符） */
    size_t keep_vs = b->domains[0].region.value_size;
    b->domains[0].region.value_size += 1;
    CHECK(sdbus_validate(b) == SDBUS_E_INVAL, "va detects broken layout");
    b->domains[0].region.value_size = keep_vs;
    CHECK(sdbus_validate(b) == SDBUS_OK, "va recovers layout");

    sdbus_destroy(b);
}

/* dump：跑通且产出内容（写到临时文件核字节数） */
static void t_dump(void)
{
    sdbus_t* b = build_std(4);
    sdbus_domain_t cell = dom_at(b, "cellpack");
    sdbus_wr_ent_t e = ent_u16(0, 42);
    CHECK(sdbus_write_frame(b, cell, &e, 1) == SDBUS_OK, "dp write");
    CHECK(sdbus_commit(b) == SDBUS_OK, "dp commit");
    uint32_t retries = 0;
    sdbuf_t* s = sdbus_core_pin(b, &retries);
    CHECK(s != NULL, "dp internal pin");

    FILE* fp = fopen("sdbus-test-dump.out", "w+");
    CHECK(fp != NULL, "dp output");
    if (!fp) { sdbus_core_unpin(s); sdbus_destroy(b); return; }
    sdbus_dump(b, fp);                 /* 不崩即过半 */
    sdbus_dump(NULL, fp);              /* 坏 handle 路径 */
    sdbus_dump(b, NULL);               /* fp NULL 路径 */
    long n = ftell(fp);
    CHECK(n > 0, "dump produced output");
    rewind(fp);
    char buf[512];
    int saw_front = 0, saw_dom = 0, saw_buf = 0;
    while (fgets(buf, sizeof buf, fp)) {
        if (strstr(buf, "front_seq=")) saw_front = 1;
        if (strstr(buf, "dom["))       saw_dom = 1;
        if (strstr(buf, "buf["))       saw_buf = 1;
    }
    CHECK(saw_front && saw_dom && saw_buf, "dump covers stats/pool/domains");
    fclose(fp);
    remove("sdbus-test-dump.out");
    sdbus_core_unpin(s);
    sdbus_destroy(b);
}

int main(void)
{
    t18_introspect();
    t_stats();
    t_busy_handler();
    t_busy_sizing();
    t_validate();
    t_dump();

    if (g_fail) { printf("%d FAILURES\n", g_fail); return 1; }
    printf("P3 tests: all passed\n");
    return 0;
}
