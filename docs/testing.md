# SDBus 构建与测试指南

## 构建

```sh
cmake -B build && cmake --build build      # C11, -Wall -Wextra -Wpedantic
```

要求 CMake ≥ 3.16。配置头 `sdbus_cfg.h` 由 CMake 生成进 `build/generated/`。

## 跑测试

```sh
cd build && setarch $(uname -m) -R ctest --output-on-failure
```

测试矩阵（c11 port 12 项）：

| 用例 | 内容 | Sanitizer |
|---|---|---|
| p0 / p1 | 构建期契约 / 单线程数据面 | ASan + UBSan |
| create_alloc_fail | create() 两阶段分配失败及销毁清理 | ASan + UBSan |
| mcu_clock | SysTick 32 位毫秒计数回绕及挂起 tick 换算 | ASan + UBSan |
| p2 | 并发协议（4 读者 + 1 写者等） | ASan + UBSan |
| p2_tsan | 同 p2 源码，TSan 复验 | TSan（clang，见下） |
| p3 | 观测接口（stats/validate/dump/点名） | ASan + UBSan（含 LSan） |
| p4 / p4s | 静态 schema golden / 静态配置整库编译 | ASan + UBSan |
| example | 单进程裸用示例 | 无 |
| rtdb_proto / rtdb_crash | fork 跨进程原型 / 对端崩溃契约 | 无 |

`-DSDBUS_PLAT=mcu`（单核 port）只注册单线程子集 p0/p1/create_alloc_fail/p3/p4/p4s/mcu_clock/example
——单核原子形态在多核宿主上跑多线程用例 = 数据竞争，不是有效测试。

## MCU 单核 port：Cortex-M3 裸机 + qemu-system-arm

依赖：`sudo apt install gcc-arm-none-eabi libnewlib-arm-none-eabi qemu-system-arm`

```sh
cmake -S . -B build-cm3 -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-cortex-m3.cmake
cmake --build build-cm3 -j && ctest --test-dir build-cm3 --output-on-failure
```

- 板子：`mps2-an385`（Cortex-M3，25 MHz），BSP 在 `ports/mps2-an385/`；
  stdio 与退出码走 semihosting（newlib rdimon），ctest 经
  `CMAKE_CROSSCOMPILING_EMULATOR` 直接调 qemu，`main` 返回非 0 /
  HardFault → qemu 非 0 退出。
- 用例：单线程子集 + `mcu_isr`（主循环写+读 vs SysTick ISR 读者跨 tick
  长持快照，金丝雀/单调/pins 归零）。不跑 sanitizer（裸机无运行时）。
- `mcu_clock` 覆盖 32 位低字进位、挂起 tick 的周期中点边界及进位时换算；
  QEMU 回归集成后的 Cortex-M 路径，但不会等待真实 49.7 天回绕，也不测
  实际芯片的最坏中断延迟。后者需要目标板和逻辑分析仪/硬件计时。
- 单跑某个用例：
  `qemu-system-arm -M mps2-an385 -display none -monitor none -serial none -semihosting-config enable=on,target=native -kernel build-cm3/mcu_isr`

## ⚠️ 本机必读：ASan/LSan × 高熵 ASLR 会挂死刷屏

**症状**：直接 `./p3` 或裸 `ctest` 无输出卡死，终端被
`AddressSanitizer:DEADLYSIGNAL` 刷屏直至超时（`Terminated`）。
之前误判为"偶现"，实际必现于高熵 ASLR 内核。

**根因**：内核 6.x 默认 `vm.mmap_rnd_bits` 可达 28/32，地址随机化范围
过大，ASan 启动时预留连续 shadow memory 失败 → 运行时自身段错误 →
信号处理器再踩坏映射 → 无限递归刷屏。**与被测代码无关**，任何 ASan
程序在此环境下都可能触发。

**验证**：`sysctl vm.mmap_rnd_bits`（本机若 ≥ 28 即中招）。

**解法**（任选其一）：

```sh
# 每次（项目内统一做法，无需 root）：
setarch $(uname -m) -R ctest ...        # -R = 关闭本次运行的地址随机化

# 永久（需 root，全局生效）：
sudo sysctl -w vm.mmap_rnd_bits=28
```

## TSan（p2_tsan）

Ubuntu 20.04 的 gcc-9 缺 `libtsan_preinit.o`（打包缺陷），故 TSan 走
独立脚本，默认 `CC_TSAN=clang`：

```sh
scripts/run_tsan.sh . build
```

原理与局限见脚本头注释（源码直编保证插桩；T16 守卫原因）。

## 体积对比（scripts/size_check.sh）

静态/动态配置的最小 demo 对比（-Os + gc-sections），验证
`SDBUS_CFG_STATIC_SCHEMA=1` 下 register 族与 freeze（含 compute_layout）
被链接器 GC：

```bash
./scripts/size_check.sh
# 关键输出：
#   sdbus_register_domain  dyn=1 static=0   ← 被裁掉
#   sdbus_freeze           dyn=1 static=0   ← 被裁掉（compute_layout 内联其中）
```

小 demo 下 static 版 text/data 反而略大（schema 表 + freeze_static 校验
代码的体积）——真实收益在 MCU：schema 表落 flash、构建期零 malloc、
freeze O(1)。解读已内置于脚本输出。

## Linux C11 性能基准（非 CI）

Release 构建并启用独立基准目标：

```sh
cmake -S . -B build-perf -DCMAKE_BUILD_TYPE=Release \
  -DSDBUS_PLAT=c11 -DSDBUS_BUILD_BENCHMARKS=ON
cmake --build build-perf --target linux_perf -j
```

选择本机允许的 CPU ID；不同物理核上固定线程可减少迁核噪声。每个 case
先预热 300 ms，再测 2 s；读路径每 4093 次操作、写路径每 127 次
操作采一个延迟样本，兼顾低采样开销与写路径 P99 的样本量。命令：

```sh
./build-perf/linux_perf read 2
./build-perf/linux_perf full 2
./build-perf/linux_perf sparse 2
./build-perf/linux_perf full-replace 2
./build-perf/linux_perf sparse-replace 2
./build-perf/linux_perf concurrent 2 4 6 8 10
```

工作负载有 20 个域、每域 32 个 U32 点。`full` 每帧写 20 个域，
`sparse` 每帧写 2/20 域（10%）；对应的 `-replace` 用例使用同样的数据和域
分布，将 `write_frame` 换成 `replace_domain`。并发 case 是一个写者加四个独立读者。
输出吞吐、成功 commit 的 E_BUSY 比例及抽样 P50/P99 纳秒值；写延迟样本只
统计成功 commit。延迟是端到端 `read` 或域写入加 `commit` 的 API 路径，
仅代表运行机器与配置，不视为跨机器性能保证；此微基准不测 MCU 中断时延。

## 调试技巧（配合 ASan）

```sh
# gdb 下 LSan 不工作（ptrace 冲突），必须关掉：
ASAN_OPTIONS=detect_leaks=0 gdb -batch -ex run -ex "bt 15" --args ./p3
```

拿到原生栈后按层定位：`observe.c:sdbus_validate` 栈顶多为白盒测试
踩坏的 handle（契约边界见 spec 02 §6 validate 注释）。
