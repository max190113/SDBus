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

Use [`<sdbus/sdbus.h>`](include/sdbus/sdbus.h) for the core API (schema,
lifecycle, reads, writes, and snapshots). For subscriptions and diagnostics,
include [`<sdbus/sdbus_ext.h>`](include/sdbus/sdbus_ext.h) instead; it includes
the core header and uses the same library.

The [in-process example](examples/simple) (see its
[README](examples/simple/README.md)) also shows a device adapter
subscribing to a desired value and the host publishing the measured value
back to a separate domain. Run it with `ctest --test-dir build -R '^example$' -V`.

## Build & test

```bash
cmake -S . -B build && cmake --build build -j
cd build && ctest
```

Flavors:

| Option | Meaning |
|---|---|
| `-DSDBUS_PLAT=c11\|mcu` | platform allocation layer (default `c11`) |
| `-DSDBUS_CFG_STATIC_SCHEMA=1` | static-schema build: register-family APIs return `ENOTSUP`, layout comes from generated tables |
| `-DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-aarch64.cmake` | AArch64 cross build, tests run under `qemu-aarch64-static` |

> **Note (ASan on high-entropy ASLR kernels):** sanitizer targets can die
> probabilistically with `DEADLYSIGNAL` when ASLR entropy is high. The
> project runs tests via `setarch $(uname -m) -R ctest`. See
> [docs/testing.md](docs/testing.md) — CI does this for you.

TSan is exercised by a standalone clang script (Ubuntu's gcc-9 lacks
`libtsan_preinit.o`); it is wired into `ctest` as the `p2_tsan` test.

## Directory layout

| Path | Contents |
|---|---|
| `include/sdbus/` | public API (core and extension headers) |
| `src/core/` | state machine / layout / pool / read-write / metrics |
| `src/platform/` | porting layer: allocation hooks + narrow atomic interface |
| `tools/gen_binding.py` | point tables (JSON/YAML) -> `const` layout tables + typed accessors |
| `tests/` | p0…p4s (unit / concurrency / whitebox), TSan case |
| `examples/` | [simple/](examples/README.md) (in-process), [rtdb_proto/](examples/README.md) (cross-process mmap prototype) |
| `scripts/` | TSan runner, static/dynamic size comparison |
| `docs/spec/` | specs 00–04 — decisions and rationale (in Chinese) |
| `docs/testing.md` | build/test operations manual (in Chinese) |
| `docs/dev-log.md` | development log: trade-offs / highlights / pitfalls (in Chinese) |

## Test matrix (`ctest`, 10 tests)

`p0` skeleton · `p1` data plane · `p2`/`p2_tsan` concurrency + TSan ·
`p3` metrics · `p4` static-schema golden · `p4s` whole-lib static build ·
`example` · `rtdb_proto` / `rtdb_crash` cross-process + peer-crash
behavioral contract.

CI runs the full matrix on x86-64 (gcc, sanitizers) and AArch64
(cross-gcc under `qemu-user`).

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
