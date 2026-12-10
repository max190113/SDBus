# rtdb_proto — 跨进程 mmap 数据面原型

**库能力演示，非库本体。** 回答一个问题：Core 的实例/池/front 布局放进
`MAP_SHARED` 段，一写一读两个进程，pin/epoch/Dekker 协议是否原样成立？

## 做法（fork 形态，最简）

1. `mmap` 4 MiB `MAP_SHARED|MAP_ANONYMOUS` 段，fork 后父子同址继承；
2. 本文件覆盖 `sdbus_plat_alloc/free` 为共享段 bump 分配器（spec 03 O5
   替换位的最小演示）——bus、域、名字表、池、buffer 全部落段；
   因此 **编译时不得链入 `plat_default.c`**（见 CMakeLists 的
   `rtdb_proto` target）；
3. 父进程 `create/register/freeze` 完成后才 fork（布局初始化无竞争）；
4. 父写子读 300 拍：每拍全域同标签金丝雀（`cellpack` 两 U16 同值、
   `power` 两 F32 呈 2 倍关系），撕裂版本当场失配；偶发 `usleep`
   让读侧多读版本，验证批量复制一致性；
5. 子进程校验单调 + 一致后 `_exit(0)`，父 `waitpid` 收尸。

前提（spec 03 已证实）：原子面仅 `_Atomic` u32/void*，x86-64/ARM64
全锁自由，数据面零 mutex/tls。跨"无关进程"（`shm_open` 挂接）属 RTDB
产品层，不在本原型范围。

## 崩溃对端场景（`./rtdb_proto crash`）

子进程完成批量复制后退出；父进程继续提交并验证 `pinned == 0`。
本例不模拟进程在 API 内死亡；若在 pin 期间死亡，跨进程的回收仍需由
部署层处理。

## 构建与运行

```bash
cmake -S . -B build && cmake --build build -j
./build/rtdb_proto        # 正常跨进程写读验证
./build/rtdb_proto crash  # 对端崩溃场景
# ctest 入口（含两个场景）：
ctest --test-dir build -R '^rtdb' -V

# 独立工程形态（只编本例，个人 ctest：rtdb_proto / rtdb_crash）：
cmake -S examples/rtdb_proto -B /tmp/b-rtdb && cmake --build /tmp/b-rtdb -j
ctest --test-dir /tmp/b-rtdb
```

预期输出：

```text
rtdb_proto: 300 commits cross-process, no tear, monotonic OK
rtdb_proto crash-scenario: peer exited after copy; 50 commits OK, pinned=0
```
