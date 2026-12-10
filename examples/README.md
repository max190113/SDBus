# SDBus examples

| Example | Binary | Demonstrates |
|---|---|---|
| [simple/](simple/README.md) | `sdbus_example` | in-process single-writer flow: schema → freeze → write/commit → snapshot → stats/dump, plus a desired/measured write-back loop |
| [rpmsg/](rpmsg/README.md) | `sdbus_rpmsg_example` | in-process RPMsg bridge using a commit hook and a desired-state subscription, with a hardware-free round trip |
| [rtdb_proto/](rtdb_proto/README.md) | `rtdb_proto` | Core layout in a `MAP_SHARED` segment, one writer / one reader across processes (fork form) |

All examples are wired into CMake and `ctest`:

```bash
cmake -S . -B build && cmake --build build -j
ctest --test-dir build -R '^example|^rtdb' -V   # run them directly
```

The `simple` and `rtdb_proto` directories are also **standalone CMake projects** that
compile the library sources from the repo root and register their own
`ctest` cases:

```bash
cmake -S examples/simple     -B /tmp/b-simple     && \
  cmake --build /tmp/b-simple -j && ctest --test-dir /tmp/b-simple
cmake -S examples/rtdb_proto -B /tmp/b-rtdb      && \
  cmake --build /tmp/b-rtdb -j && ctest --test-dir /tmp/b-rtdb
```
