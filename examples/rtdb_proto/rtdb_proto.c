/* SDBus RTDB 原型 — 跨进程 mmap 数据面验证（库能力演示，非库本体）
 *
 * 回答一个问题：Core 的实例/池/front 布局放进 MAP_SHARED 段，
 * 一写一读两个进程，pin/epoch/Dekker 协议是否原样成立？
 *
 * 做法（fork 形态，最简）：
 *   1. mmap 4MiB MAP_SHARED|MAP_ANONYMOUS 段，fork 后父子同址继承；
 *   2. 本文件的 sdbus_plat_alloc/free = 共享段 bump 分配器
 *      （等价 spec 02 §13-1 外部内存钩子的最小演示）——bus、domains、
 *      名字表、池、buffer 全部落段；
 *   3. 父进程 create/register/freeze 后才 fork（布局初始化无竞争）；
 *   4. 父写子读 300 拍：T1 同款金丝雀（每拍全域同标签，撕裂即失配）；
 *   5. 子进程校验单调 + 一致后 _exit(0)，父 waitpid 收尸。
 *
 * 前提（已在 spec 03 层证实）：原子面仅 _Atomic u32/void*，
 * x86-64/ARM64 全锁自由 —— 无 libatomic 进程本地锁；数据面零
 * mutex/tls。跨"无关进程"（shm_open 挂接）属 RTDB 产品层，不在
 * 本原型范围。
 *
 * 本文件自带 port 覆盖（alloc/now_us），编译时不得链入
 * plat_default.c（见 CMakeLists rtdb_proto target）。
 */
#include <sdbus/sdbus_ext.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* ---- port 覆盖：共享段 bump 分配器（spec 03 O5 替换位演示） ---- */
static uint8_t*  g_shm_base;
static size_t    g_shm_off;
static size_t    g_shm_size;

void* sdbus_plat_alloc(size_t n, size_t align)
{
    if (!g_shm_base) return NULL;              /* 段未映射：拒绝 */
    size_t a = align < 16 ? 16 : align;
    g_shm_off = (g_shm_off + a - 1) & ~(a - 1);
    if (g_shm_off + n > g_shm_size) return NULL;
    void* p = g_shm_base + g_shm_off;
    g_shm_off += n;
    return p;
}
void sdbus_plat_free(void* p) { (void)p; }     /* 段随 munmap 整体回收 */

uint64_t sdbus_plat_now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000) + (uint64_t)ts.tv_nsec / 1000;
}

/* ---- 点表：cellpack(U16x2) + power(F32x2)，金丝雀全域同拍同标签 ---- */
#define N_ITER 300

static sdbus_domain_t d_cell, d_pwr;

static int writer_loop(sdbus_t* bus)
{
    for (uint32_t k = 1; k <= N_ITER; k++) {
        sdbus_wr_ent_t cell[2] = {
            { .index = 0, .type = SDBUS_T_U16, .val.u16 = (uint16_t)k,
              .ts = k, .quality = 1 },
            { .index = 1, .type = SDBUS_T_U16, .val.u16 = (uint16_t)k,
              .ts = k, .quality = 1 },
        };
        sdbus_wr_ent_t pwr[2] = {
            { .index = 0, .type = SDBUS_T_F32, .val.f32 = (float)k,
              .ts = k, .quality = 1 },
            { .index = 1, .type = SDBUS_T_F32, .val.f32 = (float)k / 2.0f,
              .ts = k, .quality = 1 },
        };
        if (sdbus_write_frame(bus, d_cell, cell, 2)) return __LINE__;
        if (sdbus_write_frame(bus, d_pwr,  pwr,  2)) return __LINE__;
        if (sdbus_commit(bus))                        return __LINE__;
        if ((k & 7) == 0) usleep(200);   /* 偶尔让读者多读旧版（借用语义） */
    }
    return 0;
}

static int reader_check(sdbus_t* bus, uint32_t* last_k)
{
    /* cellpack：两 U16 必须同为拍标签 k；power：两 F32 必须半价关系
     * —— 撕裂版本会把不同拍的数据混进同一份快照，当场失配 */
    uint8_t vb[16]; uint32_t ts[2]; uint8_t q[2];
    sdbus_read_req_t rq = { .value_buf = vb, .value_cap = sizeof vb,
                            .ts_buf = ts, .quality_buf = q };
    sdbus_read_meta_t m;

    sdbus_snapshot_t* snap = sdbus_snapshot_ref(bus);
    if (!snap) return __LINE__;

    if (sdbus_snapshot_read(snap, d_cell, &rq, &m)) { sdbus_snapshot_unref(snap); return __LINE__; }
    uint16_t va, vb2;
    memcpy(&va, vb + 0, sizeof va);
    memcpy(&vb2, vb + 2, sizeof vb2);
    if (va != vb2) { sdbus_snapshot_unref(snap); return __LINE__; }
    if (va == 0) {   /* 首拍未发布：订阅者起始态，合法，本轮重试 */
        if (*last_k != 0) { sdbus_snapshot_unref(snap); return __LINE__; }
        sdbus_snapshot_unref(snap); return 0;
    }
    if (va < *last_k) { sdbus_snapshot_unref(snap); return __LINE__; } /* 单调 */
    *last_k = va;

    if (sdbus_snapshot_read(snap, d_pwr, &rq, &m)) { sdbus_snapshot_unref(snap); return __LINE__; }
    float p, i2;
    memcpy(&p, vb + 0, sizeof p);
    memcpy(&i2, vb + 4, sizeof i2);
    if (!(p > 0.0f) || p != i2 * 2.0f) { sdbus_snapshot_unref(snap); return __LINE__; }

    sdbus_snapshot_unref(snap);
    return 0;
}

/* ---- 对端崩溃场景（spec 02 §13-1 手术点 b 的行为边界实测） ----
 * 子进程抓一个快照（pin 住 buffer）后立刻 _exit —— 模拟读者暴死，
 * 其 refcnt 永不归零。验证：
 *   1. 父进程 commit 不受影响：pool_n=4 泄 1 剩 3，双缓冲轮转照活，
 *      不死锁不崩溃；
 *   2. stats.pinned 永久 >= 1（可观测的容量泄漏信号）；
 *   3. destroy 不可调用：debug 断言 pins==0 会触发 —— 调用方保证
 *      无人持有是 destroy 契约，跨进程形态下对端死亡检测/回收
 *      是 RTDB 服务层职责，不属 Core（结论随场景记录，不回避）。 */
static int crash_scenario(sdbus_t* bus)
{
    pid_t pid = fork();
    if (pid == 0) {                       /* 子：pin 一个快照后暴死 */
        sdbus_snapshot_t* s = sdbus_snapshot_ref(bus);
        (void)s;
        _exit(1);                         /* 故意不 unref */
    }
    int st = 0;
    waitpid(pid, &st, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 1) return __LINE__;

    for (uint32_t k = 1; k <= 50; k++) {  /* 崩溃后继续提交 */
        sdbus_wr_ent_t cell[2] = {
            { .index = 0, .type = SDBUS_T_U16, .val.u16 = (uint16_t)k,
              .ts = k, .quality = 1 },
            { .index = 1, .type = SDBUS_T_U16, .val.u16 = (uint16_t)k,
              .ts = k, .quality = 1 },
        };
        if (sdbus_write_frame(bus, d_cell, cell, 2)) return __LINE__;
        if (sdbus_commit(bus))            /* 3 活槽足够轮转，不该 E_BUSY */
            return __LINE__;
    }

    sdbus_stats_t stt;
    sdbus_get_stats(bus, &stt);
    if (stt.commits != 50) return __LINE__;
    if (stt.busy != 0)     return __LINE__;
    if (stt.pinned < 1)    return __LINE__;   /* 泄漏可观测 */

    printf("rtdb_proto crash-scenario: peer died holding snapshot; "
           "50 commits OK on shrunk pool, pinned=%u (leak visible)\n",
           stt.pinned);
    return 0;                             /* 不 destroy：见函数头注释 3 */
}

int main(int argc, char** argv)
{
    g_shm_size = 4u << 20;
    g_shm_base = mmap(NULL, g_shm_size, PROT_READ | PROT_WRITE,
                      MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (g_shm_base == MAP_FAILED) { perror("mmap"); return 1; }

    /* 父进程单线程完成构建：全部对象落共享段，fork 后双方可见 */
    sdbus_t* bus = sdbus_create(&(sdbus_config_t){ .pool_n = 4 });
    if (!bus) { fprintf(stderr, "create failed\n"); return 1; }

    sdbus_domain_desc_t dd_cell = { .name = "cellpack" };
    sdbus_point_desc_t pd_cell[] = {
        { .name = "cell_v", .type = SDBUS_T_U16 },
        { .name = "soc",    .type = SDBUS_T_U16 },
    };
    sdbus_domain_desc_t dd_pwr = { .name = "power" };
    sdbus_point_desc_t pd_pwr[] = {
        { .name = "p", .type = SDBUS_T_F32 },
        { .name = "i", .type = SDBUS_T_F32 },
    };
    d_cell = sdbus_register_domain(bus, &dd_cell);
    d_pwr  = sdbus_register_domain(bus, &dd_pwr);
    if (!d_cell || !d_pwr ||
        sdbus_register_points(bus, d_cell, pd_cell, 2) ||
        sdbus_register_points(bus, d_pwr,  pd_pwr,  2) ||
        sdbus_freeze(bus)) {
        fprintf(stderr, "build failed\n"); return 1;
    }

    if (argc > 1 && strcmp(argv[1], "crash") == 0) {   /* 崩溃场景 */
        int cr = crash_scenario(bus);
        if (cr) { fprintf(stderr, "crash scenario FAIL at line %d\n", cr);
                  return 1; }
        munmap(g_shm_base, g_shm_size);   /* 不 destroy，段整体回收 */
        return 0;
    }

    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return 1; }

    if (pid == 0) {                              /* ---- 子：读者 ---- */
        uint32_t last_k = 0;
        for (int i = 0; i < N_ITER * 4; i++) {
            int bad = reader_check(bus, &last_k);
            if (bad) { fprintf(stderr, "reader FAIL at line %d (k=%u)\n",
                               bad, last_k); _exit(2); }
        }
        _exit(0);                                /* 共享段不 destroy */
    }

    int bad = writer_loop(bus);                  /* ---- 父：写者 ---- */
    int st = 0;
    waitpid(pid, &st, 0);
    if (bad)               { fprintf(stderr, "writer FAIL at line %d\n", bad);   return 1; }
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)  { fprintf(stderr, "reader died\n"); return 1; }

    sdbus_destroy(bus);                          /* 段内对象统一 munmap */
    munmap(g_shm_base, g_shm_size);
    printf("rtdb_proto: %d commits cross-process, no tear, monotonic OK\n",
           N_ITER);
    return 0;
}
