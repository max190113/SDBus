/* One Linux application owns both the SDBus instance and the RPMsg endpoint. */
#include <sdbus/sdbus_ext.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

enum { FRAME_SIZE = 12, VERSION = 1, SETPOINT = 1, REPORT = 2 };

struct commit_wakeup {
    int fd;
    int error;
};

static void notify_commit(uint64_t seq, void* udata)
{
    struct commit_wakeup* wakeup = udata;
    (void)seq;
    /* A full eventfd counter is already readable. Report other errors outside commit. */
    if (eventfd_write(wakeup->fd, 1) < 0 && errno != EAGAIN)
        wakeup->error = errno;
}

static int send_frame(int fd, const uint8_t frame[FRAME_SIZE])
{
    ssize_t n = write(fd, frame, FRAME_SIZE);
    if (n == FRAME_SIZE) return 0;
    if (n < 0) perror("write message");
    else fprintf(stderr, "short message write: %zd bytes\n", n);
    return -1;
}

static int wait_readable(int fd, const char* name)
{
    struct pollfd ready = { .fd = fd, .events = POLLIN };
    int rc = poll(&ready, 1, 1000);
    if (rc < 0) { perror(name); return -1; }
    if (rc == 0) { fprintf(stderr, "%s: timed out\n", name); return -1; }
    if (!(ready.revents & POLLIN)) {
        fprintf(stderr, "%s: not readable (poll revents=%#x)\n",
                name, (unsigned)ready.revents);
        return -1;
    }
    return 0;
}

static int receive_frame(int fd, uint8_t frame[FRAME_SIZE])
{
    if (wait_readable(fd, "poll message")) return -1;
    /* One read per packet; room for an extra byte detects oversized frames. */
    uint8_t packet[FRAME_SIZE + 1];
    ssize_t n = read(fd, packet, sizeof packet);
    if (n < 0) { perror("read message"); return -1; }
    if (n != FRAME_SIZE) {
        fprintf(stderr, "invalid message length (read %zd bytes)\n", n);
        return -1;
    }
    memcpy(frame, packet, FRAME_SIZE);
    return 0;
}

static int dispatch_setpoint(int fd, const struct commit_wakeup* wakeup,
                             sdbus_t* bus, sdbus_sub_t* sub, sdbus_domain_t desired,
                             uint8_t request[FRAME_SIZE])
{
    if (wakeup->error) {
        errno = wakeup->error;
        perror("signal commit eventfd");
        return -1;
    }
    if (wait_readable(wakeup->fd, "poll commit eventfd")) return -1;
    eventfd_t pending;
    if (eventfd_read(wakeup->fd, &pending) < 0) {
        perror("read commit eventfd");
        return -1;
    }

    uint16_t target;
    sdbus_poll_ent_t ent = {
        .dom = desired, .req = { .value_buf = &target, .value_cap = sizeof target },
    };
    sdbus_poll_meta_t meta;
    sdbus_status_t status = sdbus_poll_copy(bus, sub, &ent, 1, &meta);
    if (status != SDBUS_OK) {
        fprintf(stderr, "poll desired state: SDBus status %d\n", status);
        return -1;
    }
    if (!meta.delivered) return 0;

    /* The notification is bus-wide; only desired-state changes drive IPC. */
    request[0] = VERSION;
    request[1] = SETPOINT;
    request[2] = (uint8_t)target;
    request[3] = (uint8_t)(target >> 8);
    for (unsigned i = 0; i < 8; ++i)
        request[4 + i] = (uint8_t)(meta.version.seq >> (8 * i));
    return send_frame(fd, request) ? -1 : 1;
}

static int mock_pru(int fd)
{
    static const uint8_t expected[FRAME_SIZE] = { 1, 1, 0x34, 0x12, 1 };
    uint8_t frame[FRAME_SIZE];
    if (receive_frame(fd, frame)) return -1;
    if (memcmp(frame, expected, sizeof expected) != 0) {
        fprintf(stderr, "mock PRU: unexpected setpoint packet\n");
        return -1;
    }
    frame[1] = REPORT;
    frame[2] = 0xf8;
    frame[3] = 0x11; /* 4600 rpm; echo the request sequence unchanged. */
    return send_frame(fd, frame);
}

static int exchange(int fd, int mock_fd, struct commit_wakeup* wakeup)
{
    static const sdbus_point_desc_t point = { "rpm", SDBUS_T_U16 };
    sdbus_t* bus = sdbus_create(&(sdbus_config_t){ 0 });
    const char* step = "create bus";
    if (!bus) goto fail;

    step = "build desired and measured domains";
    sdbus_domain_t desired = sdbus_register_domain(bus,
        &(sdbus_domain_desc_t){ .name = "desired" });
    sdbus_domain_t measured = sdbus_register_domain(bus,
        &(sdbus_domain_desc_t){ .name = "measured" });
    if (!desired || !measured ||
        sdbus_register_points(bus, desired, &point, 1) != SDBUS_OK ||
        sdbus_register_points(bus, measured, &point, 1) != SDBUS_OK) goto fail;

    step = "configure commit notification and freeze";
    if (sdbus_set_commit_hook(bus, notify_commit, wakeup) != SDBUS_OK ||
        sdbus_freeze(bus) != SDBUS_OK) goto fail;

    step = "subscribe to desired state";
    uint32_t desired_id;
    uint8_t interest[2] = { 0 };
    sdbus_sub_t sub;
    if (sdbus_domain_id(bus, desired, &desired_id) != SDBUS_OK) goto fail;
    interest[desired_id] = 1;
    if (sdbus_sub_init(bus, &sub, interest, SDBUS_SUB_UPDATES, 0) != SDBUS_OK)
        goto fail;

    step = "publish setpoint";
    sdbus_wr_ent_t sample = {
        .index = 0, .type = SDBUS_T_U16, .val.u16 = 4660, .quality = 1,
    };
    if (sdbus_write_frame(bus, desired, &sample, 1) != SDBUS_OK ||
        sdbus_commit(bus) != SDBUS_OK) goto fail;

    step = "dispatch setpoint after commit notification";
    uint8_t request[FRAME_SIZE];
    if (dispatch_setpoint(fd, wakeup, bus, &sub, desired, request) != 1)
        goto fail;

    step = "receive report";
    uint8_t reply[FRAME_SIZE];
    if ((mock_fd >= 0 && mock_pru(mock_fd)) ||
        receive_frame(fd, reply)) goto fail;

    step = "validate report version, type and request sequence";
    if (reply[0] != VERSION || reply[1] != REPORT ||
        memcmp(reply + 4, request + 4, 8) != 0) goto fail;

    step = "publish measured state through the same writer";
    sample.val.u16 = (uint16_t)(reply[2] | ((uint16_t)reply[3] << 8));
    if (sdbus_write_frame(bus, measured, &sample, 1) != SDBUS_OK ||
        sdbus_commit(bus) != SDBUS_OK) goto fail;

    step = "consume report commit notification without sending another setpoint";
    if (dispatch_setpoint(fd, wakeup, bus, &sub, desired, request) != 0)
        goto fail;

    step = "read final snapshot";
    uint16_t target, actual;
    sdbus_read_batch_ent_t snapshot[] = {
        { .dom = desired,  .req = { .value_buf = &target, .value_cap = sizeof target } },
        { .dom = measured, .req = { .value_buf = &actual, .value_cap = sizeof actual } },
    };
    sdbus_version_t version;
    if (sdbus_read_batch(bus, snapshot, 2, &version) != SDBUS_OK) goto fail;
    if (mock_fd >= 0 && (target != 4660 || actual != 4600 || version.seq != 2)) {
        step = "check mock round trip";
        goto fail;
    }
    printf("desired=%u rpm, measured=%u rpm (snapshot %llu)\n",
           (unsigned)target, (unsigned)actual, (unsigned long long)version.seq);
    sdbus_destroy(bus);
    return 0;

fail:
    fprintf(stderr, "RPMsg example: %s failed\n", step);
    sdbus_destroy(bus);
    return 1;
}

int main(int argc, char** argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: %s <rpmsg-device | --self-test>\n", argv[0]);
        return 2;
    }
    int fds[2] = { -1, -1 };
    if (strcmp(argv[1], "--self-test") == 0) {
        if (socketpair(AF_UNIX, SOCK_DGRAM, 0, fds) < 0) {
            perror("socketpair");
            return 1;
        }
    } else {
        fds[0] = open(argv[1], O_RDWR | O_NONBLOCK);
        if (fds[0] < 0) { perror(argv[1]); return 1; }
    }

    struct commit_wakeup wakeup = { .fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC) };
    int rc = 1;
    if (wakeup.fd < 0) {
        perror("create commit eventfd");
    } else {
        rc = exchange(fds[0], fds[1], &wakeup);
        close(wakeup.fd);
    }
    close(fds[0]);
    if (fds[1] >= 0) close(fds[1]);
    return rc;
}
