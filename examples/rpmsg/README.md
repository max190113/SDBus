# In-process RPMsg example

The Linux application owns both a local SDBus instance and an RPMsg endpoint.
Before `freeze`, it registers a commit hook that only signals a nonblocking
`eventfd`. After a commit, the application drains the notification and uses
`sdbus_poll_copy` on a desired-speed subscription. It sends a setpoint over
RPMsg only when that subscription delivers, after `poll_copy` has released
the snapshot. The same writer validates and commits the measured-speed
reply; this also signals the hook but does not trigger another send.

There is no standalone bridge process or extra thread. The PRU firmware only
needs RPMsg and the message format below; it does not link SDBus.

```sh
cmake -S . -B build
cmake --build build --target sdbus_rpmsg_example
ctest --test-dir build -R '^example_rpmsg$' --output-on-failure
# On hardware, with firmware running and an endpoint already configured:
./build/sdbus_rpmsg_example /dev/rpmsg0
```

The target is built on Linux with `BUILD_TESTING=ON` and dynamic schema
(`SDBUS_CFG_STATIC_SCHEMA=0`). CTest uses `--self-test`, a datagram socket pair
and an inline mock PRU. This verifies commit notifications, the packet format,
and SDBus write-back without feeding the reply back to the PRU. It does not
test the kernel driver.

Use the read/write endpoint exposed by your kernel and firmware, not the
RPMsg control device. The path is platform-dependent (for example
`/dev/rpmsg0` or, on some TI kernels, `/dev/rpmsg_pru30`). The example does not
load PRU firmware or create an endpoint. Run only against firmware implementing
this demo protocol, not an endpoint connected to a live actuator.

Each packet is exactly 12 bytes; do not send a C struct or SDBus buffer:

| Offset | Format | Meaning |
|---|---|---|
| 0 | `u8` | Protocol version: `1` |
| 1 | `u8` | `1`: setpoint (Linux to PRU); `2`: report (PRU to Linux) |
| 2 | `u16`, little-endian | Desired or measured speed in rpm |
| 4 | `u64`, little-endian | Linux snapshot sequence; echoed unchanged in the reply |

Firmware should validate the length, version, and type, then reply on the same
channel with its measured value and the echoed sequence. The Linux example
requests nonblocking I/O, waits up to one second for a reply, and reports
transport errors rather than retrying. In a long-running application, monitor
both `eventfd` and RPMsg readiness in the existing event loop (or isolate
blocking drivers on an I/O thread). Treat the notification count as a wake-up,
not a per-version queue: the subscription delivers the latest matching
snapshot. Keep one serialized SDBus writer and keep IPC out of the commit hook.
