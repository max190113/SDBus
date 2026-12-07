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

建表、生命周期、读写和快照使用 [`<sdbus/sdbus.h>`](include/sdbus/sdbus.h)。
需要订阅和运行诊断时，改用 [`<sdbus/sdbus_ext.h>`](include/sdbus/sdbus_ext.h)：
它已包含核心头，仍链接同一个库。

[单进程示例](examples/simple)（见其 [README](examples/simple/README.md)）还演示了设备适配器订阅期望值、宿主将实测值
回灌到另一个域。用 `ctest --test-dir build -R '^example$' -V` 查看输出。

## 构建

```bash
cmake -S . -B build && cmake --build build -j
cd build && ctest
```

平台形态：`-DSDBUS_PLAT=c11|mcu`；静态 schema 产品：
`-DSDBUS_CFG_STATIC_SCHEMA=1`（register 族返 ENOTSUP，布局走生成表）。

**本机跑 ASan 目标前必读**：`docs/testing.md` §ASLR——高熵随机化
会让 ASan 概率性挂死刷屏，项目内统一 `setarch $(uname -m) -R ctest`。

## 目录

| 路径 | 内容 |
|---|---|
| `include/sdbus/` | 公共 API（核心头和扩展头） |
| `src/core/` | 状态机 / 布局 / 池 / 读写 / 观测 |
| `src/platform/` | port 层：分配钩子 + 原子窄接口（spec 03） |
| `tools/gen_binding.py` | 点表（JSON/YAML）→ const 布局表 + 特化访问器 |
| `tests/` | p0~p4p4s（单元/并发/白盒）、TSan 脚本用例 |
| `examples/` | [simple/](examples/README.md)（单进程裸用）、[rtdb_proto/](examples/README.md)（跨进程 mmap 原型） |
| `scripts/` | TSan 运行、静态/动态体积对比 |
| `docs/spec/` | 00 概览 ~ 04 架构（决策与理由都在这） |
| `docs/testing.md` | 构建/测试操作手册 |
| `docs/dev-log.md` | 开发精髓：权衡点 / 亮点 / 踩坑 |

## 测试矩阵（ctest 10 项）

p0（骨架）· p1（数据面）· p2/p2_tsan（并发+TSan）· p3（观测）·
p4（静态 schema golden）· p4s（静态配置整库编译）· example ·
rtdb_proto / rtdb_crash（跨进程 + 对端崩溃）。

## 边界（诚实声明）

- RTDB（跨进程共享数据服务）是**下游应用**，不在本库交付面；
  `examples/rtdb_proto` 仅实证 Core 协议跨进程成立（fork 形态）。
  无关进程 shm_open 挂接与对端死亡回收的两个已知手术点见
  spec 02 §13-1。
- C++ 模板层 / Rust/Go 绑定属外部仓库（spec 02 §13-2）。
