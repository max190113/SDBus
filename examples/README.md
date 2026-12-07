# SDBus examples

| Example | Binary | Demonstrates |
|---|---|---|
| [simple/](simple/README.md) | `sdbus_example` | in-process single-writer flow: schema → freeze → write/commit → snapshot → stats/dump, plus a desired/measured write-back loop |
| [rtdb_proto/](rtdb_proto/README.md) | `rtdb_proto` | Core layout in a `MAP_SHARED` segment, one writer / one reader across processes (fork form) |

All examples are wired into CMake and `ctest`:

```bash
cmake -S . -B build && cmake --build build -j
ctest --test-dir build -R '^example$|^rtdb' -V   # run them directly
```

Each example directory is also a **standalone CMake project** — it
compiles the library sources from the repo root and registers its own
`ctest` cases:

```bash
cmake -S examples/simple     -B /tmp/b-simple     && \
  cmake --build /tmp/b-simple -j && ctest --test-dir /tmp/b-simple
cmake -S examples/rtdb_proto -B /tmp/b-rtdb      && \
  cmake --build /tmp/b-rtdb -j && ctest --test-dir /tmp/b-rtdb
```

Each example directory is also a **standalone CMake project** — it compiles
the library sources from the repo root and registers its own `ctest` cases:

```bash
cmake -S examples/simple     -B /tmp/b-simple     && cmake --build /tmp/b-simple     -j && ctest --test-dir /tmp/b-simple -V
cmake -S examples/rtdb_proto -B /tmp/b-rtdb_proto && cmake --build /tmp/b-rtdb_proto -j && ctest --test-dir /tmp/b-rtdb_proto -V
```
