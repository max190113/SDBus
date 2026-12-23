# SDBus

[![CI](https://github.com/max190113/SDBus/actions/workflows/ci.yml/badge.svg)](https://github.com/max190113/SDBus/actions/workflows/ci.yml)

[中文说明 (Chinese)](README.zh-CN.md)

A lightweight **snapshot-domain data bus** for BMS / energy-storage systems:
single-writer / multi-reader, lock-free, consistent batch reads. C11 with a plain
C ABI — the same core runs in-process, on MCUs (static flash-resident
schema), and over shared memory.

## Understand it in a minute

- Data lives in **typed domains** (e.g. `cellpack`, `power`); each domain
  has a dense value area with per-point `ts`/`quality` sidecar metadata.
- The writer publishes whole frames via `write_frame` + `commit`; readers
  get a consistent, tear-free snapshot through a pin/epoch protocol —
  no locks; batch snapshots copy multiple domains from one version without allocation.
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

Tests and standalone schema generation need host Python 3 with
[Jinja2, jsonschema, and clang-format](tools/requirements.txt). The generator
formats both C outputs using the repository's `.clang-format` before writing them.
Install the tools in your Python environment; PyYAML is optional for `.yaml` input.

```bash
python3 -m pip install -r tools/requirements.txt
cmake -S . -B build && cmake --build build -j
cd build && ctest
```

For cross builds, the generator still runs on the build host. Use
`-DPython3_EXECUTABLE=/path/to/python3` to select an interpreter explicitly.
Library-only builds and generated C code do not need Python.

Flavors:

| Option | Meaning |
|---|---|
| `-DSDBUS_CFG_STATIC_SCHEMA=1` | static-schema build: register-family APIs return `ENOTSUP`, layout comes from generated tables |
| `-DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-aarch64.cmake` | AArch64 cross build, tests run under `qemu-aarch64-static` |
| `-DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-cortex-m3.cmake` | Cortex-M3 port, tests run under `qemu-system-arm` |
| `-DCMAKE_C_STANDARD=99` | explicitly select GNU99 for a bare-metal build |
| `-DBUILD_TESTING=OFF` | library only: no tests, examples, BSP or schema generator |

Bare-metal builds without an explicit C standard prefer C11 atomics and
fall back to GNU99 if unavailable. GNU99 uses `__atomic` builtins (GCC
4.7 or later), with the same memory ordering. Cortex-M still protects
64-bit counters with interrupt masking, without a 64-bit atomic library.

The [configuration header](include/sdbus/sdbus_cfg.h) works directly from
source, without CMake. For a custom configuration, define
`SDBUS_CONFIG_HEADER="project_sdbus_cfg.h"` for **every** library and
application translation unit. Keep `SDBUS_CFG_STATIC_SCHEMA` numeric (`0` or `1`).

CMake accepts `SDBUS_NAME_MAX`, `SDBUS_MAX_DOMAINS`, `SDBUS_POOL_N`,
`SDBUS_MCU_CPU_HZ` and `SDBUS_MCU_ARENA` as cache options. Link against the
`sdbus` target to inherit its configuration; conflicting name/domain/pool
settings are compile errors. In particular, changing `SDBUS_MAX_DOMAINS`
changes the public subscription layout, so rebuild both the library and
the application. Non-CMake schema generation can use `--name-max` to match
the configured name limit.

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
| `tools/gen_binding.py` | point tables (JSON/YAML) -> `const` layouts, typed domain messages and schema checks |
| `tests/` | p0…p4s (unit / concurrency / whitebox), TSan case |
| `examples/` | [simple/](examples/README.md) (in-process), [rtdb_proto/](examples/README.md) (cross-process mmap prototype) |
| `scripts/` | TSan runner, static/dynamic size comparison |
| `docs/spec/` | specs 00–04 — decisions and rationale (in Chinese) |
| `docs/testing.md` | build/test operations manual (in Chinese) |
| `docs/dev-log.md` | development log: trade-offs / highlights / pitfalls (in Chinese) |

## Test matrix highlights

`p0` skeleton · `p1`/`p1_gnu99` data plane · `p2`/`p2_tsan` concurrency + TSan ·
`p3` metrics · `p4` static-schema golden · `p4s` whole-lib static build ·
`example` · `rtdb_proto` / `rtdb_crash` cross-process + peer-crash
behavioral contract.

CI covers x86-64 sanitizers, AArch64 (`qemu-user`), and Cortex-M3
(`qemu-system-arm`, C11/GNU99, dynamic/static schema). MCU allocation
tests cover 8-byte alignment, reuse and oversized requests.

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
