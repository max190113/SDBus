#define _GNU_SOURCE
#include <sdbus/sdbus.h>

#include <inttypes.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { DOMAINS = 20, POINTS = 32, READERS = 4, BATCH = 256 };
enum {
    READ_SAMPLE_EVERY = 4093,
    WRITE_SAMPLE_EVERY = 127,
    MAX_SAMPLES = 100000
};
static const uint64_t NS_PER_SEC = UINT64_C(1000000000);
static const uint64_t WARMUP_NS = UINT64_C(300000000);
static const uint64_t MEASURE_NS = UINT64_C(2000000000);

struct worker {
    uint64_t samples[MAX_SAMPLES];
    size_t sample_count;
    uint64_t ops;
    uint64_t busy;
    uint64_t end_ns;
    int cpu;
};

static sdbus_t *bus;
static sdbus_domain_t domains[DOMAINS];
static struct worker writer;
static struct worker readers[READERS];
static unsigned reader_count;
static unsigned dirty_domains;
static sdbus_status_t (*write_domain)(sdbus_t*, sdbus_domain_t,
                                       const sdbus_wr_ent_t*, size_t);
static uint64_t start_ns;
static uint64_t warm_end_ns;
static uint64_t stop_ns;

static void check(int ok, const char *what)
{
    if (!ok) {
        fprintf(stderr, "benchmark failed: %s\n", what);
        exit(EXIT_FAILURE);
    }
}

static uint64_t now_ns(void)
{
    struct timespec t;
    check(clock_gettime(CLOCK_MONOTONIC, &t) == 0, "clock_gettime");
    return (uint64_t)t.tv_sec * NS_PER_SEC + (uint64_t)t.tv_nsec;
}

static void pin_and_wait(int cpu)
{
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    check(pthread_setaffinity_np(pthread_self(), sizeof(set), &set) == 0,
          "pthread_setaffinity_np");
    struct timespec deadline = {
        .tv_sec = (time_t)(start_ns / NS_PER_SEC),
        .tv_nsec = (long)(start_ns % NS_PER_SEC)
    };
    int rc;
    do {
        rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &deadline, NULL);
    } while (rc == EINTR);
    check(rc == 0, "clock_nanosleep");
}

static void record_latency(struct worker *w, uint64_t before)
{
    check(w->sample_count < MAX_SAMPLES, "sample capacity");
    w->samples[w->sample_count++] = now_ns() - before;
}

static void prepare_frame(sdbus_wr_ent_t *frame)
{
    for (unsigned p = 0; p < POINTS; ++p) {
        frame[p] = (sdbus_wr_ent_t){
            .index = p, .type = SDBUS_T_U32, .val.u32 = 1, .quality = 1
        };
    }
}

static void *read_loop(void *arg)
{
    struct worker *w = arg;
    pin_and_wait(w->cpu);
    uint32_t values[POINTS];
    sdbus_read_req_t req = {
        .value_buf = values,
        .value_cap = sizeof(values)
    };

    while (now_ns() < warm_end_ns) {
        for (unsigned j = 0; j < BATCH; ++j) {
            unsigned d = (unsigned)(w->ops % DOMAINS);
            sdbus_status_t rc = sdbus_read(bus, domains[d], &req, NULL);
            check(rc == SDBUS_OK, "warmup sdbus_read");
            check(values[0] != 0 && values[0] == values[POINTS - 1],
                  "warmup read canary");
            ++w->ops;
        }
    }

    w->ops = 0;
    while (now_ns() < stop_ns) {
        for (unsigned j = 0; j < BATCH; ++j) {
            unsigned d = (unsigned)(w->ops % DOMAINS);
            uint64_t before = (w->ops % READ_SAMPLE_EVERY == 0) ? now_ns() : 0;
            sdbus_status_t rc = sdbus_read(bus, domains[d], &req, NULL);
            if (before) record_latency(w, before);
            check(rc == SDBUS_OK, "sdbus_read");
            check(values[0] != 0 && values[0] == values[POINTS - 1],
                  "read canary");
            ++w->ops;
        }
    }
    w->end_ns = now_ns();
    return NULL;
}

static void write_loop(void)
{
    pin_and_wait(writer.cpu);
    sdbus_wr_ent_t frame[POINTS];
    prepare_frame(frame);

    while (now_ns() < warm_end_ns) {
        for (unsigned j = 0; j < BATCH; ++j) {
            for (unsigned d = 0; d < dirty_domains; ++d)
                check(write_domain(bus, domains[d], frame, POINTS) == SDBUS_OK,
                      "warmup domain write");
            sdbus_status_t rc = sdbus_commit(bus);
            check(rc == SDBUS_OK || (rc == SDBUS_E_BUSY && reader_count != 0),
                  "warmup sdbus_commit");
        }
    }

    uint64_t attempts = 0;
    while (now_ns() < stop_ns) {
        for (unsigned j = 0; j < BATCH; ++j, ++attempts) {
            uint32_t value = (uint32_t)(attempts + 2);
            for (unsigned p = 0; p < POINTS; ++p) frame[p].val.u32 = value;
            unsigned first = (unsigned)(attempts * dirty_domains % DOMAINS);
            uint64_t before =
                (attempts % WRITE_SAMPLE_EVERY == 0) ? now_ns() : 0;
            for (unsigned d = first; d < first + dirty_domains; ++d)
                check(write_domain(bus, domains[d % DOMAINS], frame, POINTS)
                          == SDBUS_OK,
                      "domain write");
            sdbus_status_t rc = sdbus_commit(bus);
            if (rc == SDBUS_OK) {
                if (before) record_latency(&writer, before);
                ++writer.ops;
            } else {
                check(rc == SDBUS_E_BUSY && reader_count != 0, "sdbus_commit");
                ++writer.busy;
            }
        }
    }
    writer.end_ns = now_ns();
}

static int compare_ns(const void *lhs, const void *rhs)
{
    uint64_t a = *(const uint64_t *)lhs;
    uint64_t b = *(const uint64_t *)rhs;
    return (a > b) - (a < b);
}

static void report(const char *label, uint64_t ops, uint64_t busy,
                   uint64_t duration_ns, uint64_t *samples, size_t count)
{
    check(duration_ns > 0 && count > 0, "empty measurement");
    qsort(samples, count, sizeof(*samples), compare_ns);
    size_t p50 = (count * 50 + 99) / 100 - 1;
    size_t p99 = (count * 99 + 99) / 100 - 1;
    double busy_pct = 100.0 * (double)busy / (double)(ops + busy);
    printf("%s ops=%" PRIu64 " ops_per_sec=%.0f busy=%" PRIu64
           " busy_pct=%.5f samples=%zu p50_ns=%" PRIu64 " p99_ns=%" PRIu64 "\n",
           label, ops, (double)ops * NS_PER_SEC / (double)duration_ns,
           busy, busy_pct, count, samples[p50], samples[p99]);
}

static int parse_cpu(const char *text)
{
    char *end;
    long cpu = strtol(text, &end, 10);
    check(end != text && *end == '\0' && cpu >= 0 && cpu < CPU_SETSIZE,
          "invalid CPU id");
    return (int)cpu;
}

int main(int argc, char **argv)
{
    check(argc >= 3,
          "usage: linux_perf read|full|sparse|full-replace|sparse-replace CPU"
          " | concurrent WRITER_CPU READER_CPU...");
    int read_only = strcmp(argv[1], "read") == 0;
    int concurrent = strcmp(argv[1], "concurrent") == 0;
    int full_replace = strcmp(argv[1], "full-replace") == 0;
    int sparse_replace = strcmp(argv[1], "sparse-replace") == 0;
    int full = strcmp(argv[1], "full") == 0 || full_replace;
    check(read_only || concurrent || full || sparse_replace ||
              strcmp(argv[1], "sparse") == 0,
          "unknown workload");
    check(argc == (concurrent ? 2 + READERS + 1 : 3), "wrong CPU argument count");
    reader_count = concurrent ? READERS : 0;
    dirty_domains = full ? DOMAINS : 2;
    write_domain = full_replace || sparse_replace ? sdbus_replace_domain
                                                  : sdbus_write_frame;
    writer.cpu = parse_cpu(argv[2]);
    for (unsigned i = 0; i < reader_count; ++i)
        readers[i].cpu = parse_cpu(argv[3 + i]);

    bus = sdbus_create(&(sdbus_config_t){ .pool_n = 4 });
    check(bus != NULL, "sdbus_create");
    sdbus_point_desc_t points[POINTS];
    char point_names[POINTS][16];
    for (unsigned p = 0; p < POINTS; ++p) {
        snprintf(point_names[p], sizeof(point_names[p]), "p%u", p);
        points[p] = (sdbus_point_desc_t){
            .name = point_names[p], .type = SDBUS_T_U32
        };
    }
    for (unsigned d = 0; d < DOMAINS; ++d) {
        char name[16];
        snprintf(name, sizeof(name), "domain%u", d);
        domains[d] = sdbus_register_domain(
            bus, &(sdbus_domain_desc_t){ .name = name });
        check(domains[d] != NULL, "sdbus_register_domain");
        check(sdbus_register_points(bus, domains[d], points, POINTS) == SDBUS_OK,
              "sdbus_register_points");
    }
    check(sdbus_freeze(bus) == SDBUS_OK, "sdbus_freeze");
    sdbus_wr_ent_t frame[POINTS];
    prepare_frame(frame);
    for (unsigned d = 0; d < DOMAINS; ++d)
        check(sdbus_write_frame(bus, domains[d], frame, POINTS) == SDBUS_OK,
              "seed write_frame");
    check(sdbus_commit(bus) == SDBUS_OK, "seed commit");

    start_ns = now_ns() + UINT64_C(100000000);
    warm_end_ns = start_ns + WARMUP_NS;
    stop_ns = warm_end_ns + MEASURE_NS;
    pthread_t threads[READERS];
    for (unsigned i = 0; i < reader_count; ++i)
        check(pthread_create(&threads[i], NULL, read_loop, &readers[i]) == 0,
              "pthread_create");
    if (read_only) {
        readers[0].cpu = writer.cpu;
        read_loop(&readers[0]);
    } else {
        write_loop();
    }
    for (unsigned i = 0; i < reader_count; ++i)
        check(pthread_join(threads[i], NULL) == 0, "pthread_join");

    uint64_t duration = MEASURE_NS;
    if (read_only) {
        report("read", readers[0].ops, 0, duration,
               readers[0].samples, readers[0].sample_count);
    } else {
        report("write_commit", writer.ops, writer.busy, duration,
               writer.samples, writer.sample_count);
    }
    if (concurrent) {
        static uint64_t merged[READERS * MAX_SAMPLES];
        size_t used = 0;
        uint64_t ops = 0;
        for (unsigned i = 0; i < READERS; ++i) {
            memcpy(merged + used, readers[i].samples,
                   readers[i].sample_count * sizeof(*merged));
            used += readers[i].sample_count;
            ops += readers[i].ops;
        }
        report("read_4_threads", ops, 0, duration, merged, used);
    }
    sdbus_destroy(bus);
    return 0;
}
