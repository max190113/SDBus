# SDBus

[![CI](https://github.com/max190113/SDBus/actions/workflows/ci.yml/badge.svg)](https://github.com/max190113/SDBus/actions/workflows/ci.yml)

[English](README.md)

面向 BMS/储能的**轻量快照域数据总线**：单写多读、无锁、零拷贝读。
C11 + C ABI，单进程裸用 / MCU 静态段 / 共享内存形态共用同一 Core。

## 一分钟理解

- 数据按**类型化域**组织（cellpack、power……），每域值区稠密、
  ts/quality 旁挂；
- 写方 `write_frame` + `commit` 发布整拍，读者 `read`/`snapshot_read`
  拿到无撕裂的整版本（pin/epoch 协议，无锁）；
- 点表定义 → 一次 `freeze` 定布局；或用生成器预计算成 `const` 表
  `freeze_static` 装入（MCU：表落 flash、构建期零 malloc）。

```c
sdbus_t* bus = sdbus_create(&(sdbus_config_t){ .pool_n = 4 });
sdbus_domain_desc_t dd = { .name = "cellpack" };
sdbus_point_desc_t pts[] = { { .name="cell_v", .type=SDBUS_T_U16 } };
sdbus_domain_t d = sdbus_register_domain(bus, &dd);
sdbus_register_points(bus, d, pts, 1);
sdbus_freeze(bus);                       /* → RUN，任意线程读 */
```

完整 API：`include/sdbus/sdbus.h`。

## 构建

```bash
cmake -S . -B build && cmake --build build -j
cd build && ctest
```

平台形态：`-DSDBUS_PLAT=c11|mcu`（`mcu` = **单核** port：原子降级为
编译器屏障 + 关中断 RMW、静态 arena 分配、SysTick 时钟；多线程用例
不注册）。交叉：`cmake/toolchain-aarch64.cmake`（AArch64 Linux，
qemu-user）、`cmake/toolchain-cortex-m3.cmake`（Cortex-M3 裸机，强制
mcu，`qemu-system-arm -M mps2-an385` + semihosting 跑 ctest）。
静态 schema 产品：
`-DSDBUS_CFG_STATIC_SCHEMA=1`（register 族返 ENOTSUP，布局走生成表）。

**本机跑 ASan 目标前必读**：`docs/testing.md` §ASLR——高熵随机化
会让 ASan 概率性挂死刷屏，项目内统一 `setarch $(uname -m) -R ctest`。

## 目录

| 路径 | 内容 |
|---|---|
| `include/sdbus/` | 公共 API（单头） |
| `src/core/` | 状态机 / 布局 / 池 / 读写 / 观测 |
| `src/platform/` | port 层：分配钩子 + 原子窄接口（c11 / 单核 mcu，spec 03） |
| `ports/mps2-an385/` | qemu 裸机 BSP：向量表、启动、链接脚本 |
| `tools/gen_binding.py` | 点表（JSON/YAML）→ const 布局表 + 特化访问器 |
| `tests/` | p0~p4s（单元/并发/白盒）、TSan 脚本用例、`mcu/` ISR 抢占用例 |
| `examples/` | `simple.c`（单进程裸用）、`rtdb_proto/`（跨进程 mmap 原型） |
| `scripts/` | TSan 运行、静态/动态体积对比 |
| `docs/spec/` | 00 概览 ~ 04 架构（决策与理由都在这） |
| `docs/testing.md` | 构建/测试操作手册 |
| `docs/dev-log.md` | 开发精髓：权衡点 / 亮点 / 踩坑 |

## 测试矩阵

p0（骨架）· p1（数据面）· create_alloc_fail（分配故障注入）·
mcu_clock（SysTick 回绕计算）·
p2/p2_tsan（并发+TSan）· p3（观测）·
p4（静态 schema golden）· p4s（静态配置整库编译）· example ·
rtdb_proto / rtdb_crash（跨进程 + 对端崩溃）—— c11 port 共 12 项。

Cortex-M3 裸机跑单线程子集（p0 p1 p3 p4 p4s mcu_clock example）+ `mcu_isr`：
主循环写+读，SysTick ISR 读者抢占并跨 tick 长持快照。

## 边界（诚实声明）

- RTDB（跨进程共享数据服务）是**下游应用**，不在本库交付面；
  `examples/rtdb_proto` 仅实证 Core 协议跨进程成立（fork 形态）。
  无关进程 shm_open 挂接与对端死亡回收的两个已知手术点见
  spec 02 §13-1。
- C++ 模板层 / Rust/Go 绑定属外部仓库（spec 02 §13-2）。
