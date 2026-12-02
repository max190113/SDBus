# SDBus

[![CI](https://github.com/max190113/SDBus/actions/workflows/ci.yml/badge.svg)](https://github.com/max190113/SDBus/actions/workflows/ci.yml)

[中文说明 (Chinese)](README.zh-CN.md)

A lightweight **snapshot-domain data bus** for BMS / energy-storage systems:
single-writer / multi-reader, lock-free, zero-copy reads. C11 with a plain
C ABI — the same core runs in-process, on MCUs (static flash-resident
schema), and over shared memory.

## Understand it in a minute

- Data lives in **typed domains** (e.g. `cellpack`, `power`); each domain
  has a dense value area with per-point `ts`/`quality` sidecar metadata.
- The writer publishes whole frames via `write_frame` + `commit`; readers
  get a consistent, tear-free snapshot through a pin/epoch protocol —
  no locks, no copies.
- Define your points, then `freeze` to fix the layout; or precompute the
  layout into `const` tables with the generator and `freeze_static` at
  boot (MCU flavor: tables in flash, zero malloc, O(1) freeze).

```c
sdbus_t* bus = sdbus_create(&(sdbus_config_t){ .pool_n = 4 });
sdbus_domain_desc_t dd = { .name = "cellpack" };
sdbus_point_desc_t pts[] = { { .name="cell_v", .type=SDBUS_T_U16 } };
sdbus_domain_t d = sdbus_register_domain(bus, &dd);
sdbus_register_points(bus, d, pts, 1);
sdbus_freeze(bus);                       /* -> RUN, read from any thread */
```

Full API: [`include/sdbus/sdbus.h`](include/sdbus/sdbus.h).

## Build & test

```bash
cmake -S . -B build && cmake --build build -j
cd build && ctest
```

Flavors:

| Option | Meaning |
|---|---|
| `-DSDBUS_PLAT=c11\|mcu` | platform port (default `c11`). `mcu` = **single-core** port: atomics become compiler barriers + IRQ-masked RMW, static-arena allocator, SysTick clock. Multi-threaded tests are not registered for `mcu` |
| `-DSDBUS_CFG_STATIC_SCHEMA=1` | static-schema build: register-family APIs return `ENOTSUP`, layout comes from generated tables |
| `-DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-aarch64.cmake` | AArch64 Linux cross build (`c11` port), tests run under `qemu-aarch64-static` |
| `-DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-cortex-m3.cmake` | Cortex-M3 bare-metal build (forces `mcu`), tests run on `qemu-system-arm -M mps2-an385` via semihosting |

> **Note (ASan on high-entropy ASLR kernels):** sanitizer targets can die
> probabilistically with `DEADLYSIGNAL` when ASLR entropy is high. The
> project runs tests via `setarch $(uname -m) -R ctest`. See
> [docs/testing.md](docs/testing.md) — CI does this for you.

TSan is exercised by a standalone clang script (Ubuntu's gcc-9 lacks
`libtsan_preinit.o`); it is wired into `ctest` as the `p2_tsan` test.

## Directory layout

| Path | Contents |
|---|---|
| `include/sdbus/` | public API (single header) |
| `src/core/` | state machine / layout / pool / read-write / metrics |
| `src/platform/` | porting layer: allocation hooks + narrow atomic interface (`c11` / single-core `mcu`) |
| `ports/mps2-an385/` | bare-metal BSP for qemu: vector table, startup, linker script |
| `tools/gen_binding.py` | point tables (JSON/YAML) -> `const` layout tables + typed accessors |
| `tests/` | p0…p4s (unit / concurrency / whitebox), TSan case, `mcu/` ISR-preemption case |
| `examples/` | `simple.c` (in-process), `rtdb_proto/` (cross-process mmap prototype) |
| `scripts/` | TSan runner, static/dynamic size comparison |
| `docs/spec/` | specs 00–04 — decisions and rationale (in Chinese) |
| `docs/testing.md` | build/test operations manual (in Chinese) |
| `docs/dev-log.md` | development log: trade-offs / highlights / pitfalls (in Chinese) |

## Test matrix

`p0` skeleton · `p1` data plane · `create_alloc_fail` allocation fault
injection · `mcu_clock` SysTick rollover arithmetic ·
`p2`/`p2_tsan` concurrency + TSan ·
`p3` metrics · `p4` static-schema golden · `p4s` whole-lib static build ·
`example` · `rtdb_proto` / `rtdb_crash` cross-process + peer-crash
behavioral contract — 12 tests on the `c11` port.

The Cortex-M3 bare-metal build runs the single-threaded subset (`p0` `p1`
`p3` `p4` `p4s` `mcu_clock` `example`) plus `mcu_isr`: the main loop writes
and reads while a SysTick ISR reader preempts it and holds snapshots across
ticks.

CI runs x86-64 (gcc, sanitizers, host-equivalent `mcu`), AArch64
(cross-gcc under `qemu-user`) and Cortex-M3 (`arm-none-eabi-gcc` under
`qemu-system-arm`).

## Scope & honest boundaries

- **RTDB** (a cross-process shared data service) is a *downstream
  application* built on this library, not part of its deliverable. The
  `examples/rtdb_proto` prototype exists to demonstrate that the core
  protocol works across processes (fork form). Detaching via `shm_open`
  from unrelated processes and peer-crash recovery are known surgery
  points, documented in `docs/spec/02-core-design.md` §13-1 (Chinese).
- The C++ template layer and Rust/Go bindings live outside this repo
  (spec 02 §13-2).
- Core specs and the dev log are currently written in Chinese.

## License

[MIT](LICENSE)
