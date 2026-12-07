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
   让读侧多读旧版，顺带压借用语义；
5. 子进程校验单调 + 一致后 `_exit(0)`，父 `waitpid` 收尸。

前提（spec 03 已证实）：原子面仅 `_Atomic` u32/void*，x86-64/ARM64
全锁自由，数据面零 mutex/tls。跨"无关进程"（`shm_open` 挂接）属 RTDB
产品层，不在本原型范围。

## 崩溃对端场景（`./rtdb_proto crash`）

子进程 pin 一个快照后不 unref 直接 `_exit`，模拟读者暴死。实测行为边界：

1. 父进程 commit 不受影响：`pool_n=4` 泄 1 剩 3，双缓冲轮转照活，
   不死锁不崩溃；
2. `stats.pinned` 永久 ≥ 1 —— 泄漏是可观测的容量信号，不藏不发；
3. `destroy` 不可调用（debug 断言 pins==0 会触发）："调用方保证无人
   持有"是 destroy 契约；跨进程形态下对端死亡检测/回收是 RTDB
   服务层职责，不属 Core（结论随场景记录，不回避）。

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
rtdb_proto crash-scenario: peer died holding snapshot; 50 commits OK on
shrunk pool, pinned=1 (leak visible)
```
