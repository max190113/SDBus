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
        if ((k & 7) == 0) usleep(200);   /* 偶尔让读者多读版本 */
    }
    return 0;
}

static int reader_check(sdbus_t* bus, uint32_t* last_k)
{
    /* cellpack：两 U16 必须同为拍标签 k；power：两 F32 必须半价关系
     * —— 撕裂版本会把不同拍的数据混进同一份快照，当场失配 */
    uint16_t cell[2]; float pwr[2];
    sdbus_snapshot_ent_t ents[] = {
        { .dom = d_cell, .req = { .value_buf = cell, .value_cap = sizeof cell } },
        { .dom = d_pwr, .req = { .value_buf = pwr, .value_cap = sizeof pwr } },
    };
    if (sdbus_snapshot_copy(bus, ents, 2, NULL)) return __LINE__;
    if (cell[0] != cell[1] || pwr[0] != (float)cell[0] ||
        pwr[1] * 2.0f != pwr[0]) return __LINE__;
    if (cell[0] < *last_k) return __LINE__;
    *last_k = cell[0];
    return 0;
}

/* 完成复制后对端退出：调用返回时不留 pin。若进程在 API 内死亡，
 * 跨进程 pin 回收仍需由部署层负责。 */
static int crash_scenario(sdbus_t* bus)
{
    pid_t pid = fork();
    if (pid < 0) return __LINE__;
    if (pid == 0) {
        uint32_t last = 0;
        _exit(reader_check(bus, &last) ? 2 : 1);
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
    if (stt.pinned != 0)   return __LINE__;

    printf("rtdb_proto crash-scenario: peer exited after copy; "
           "50 commits OK, pinned=%u\n", stt.pinned);
    return 0;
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
        sdbus_destroy(bus);
        munmap(g_shm_base, g_shm_size);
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
