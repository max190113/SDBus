# SDBus

[![CI](https://github.com/max190113/SDBus/actions/workflows/ci.yml/badge.svg)](https://github.com/max190113/SDBus/actions/workflows/ci.yml)

[English](README.md)

面向 BMS/储能的**轻量快照域数据总线**：单写多读、无锁、批量一致读。
C11 + C ABI，单进程裸用 / MCU 静态段 / 共享内存形态共用同一 Core。

## 一分钟理解

- 数据按**类型化域**组织（cellpack、power……），每域值区稠密、
  ts/quality 旁挂；
- 写方 `write_frame` + `commit` 发布整拍，读者 `read`/`read_batch`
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

测试构建和独立运行生成器需要宿主 Python 3 及
[Jinja2、jsonschema、clang-format](tools/requirements.txt)，可安装在虚拟环境中。
生成器按仓库的 `.clang-format` 格式化 `.c/.h` 后再写出。
仅在输入 `.yaml` 点表时额外需要 PyYAML。

```bash
python3 -m pip install -r tools/requirements.txt
cmake -S . -B build && cmake --build build -j
cd build && ctest
```

交叉编译时生成器仍在构建宿主运行，可用 `-DPython3_EXECUTABLE=/path/to/python3`
指定解释器。已生成的 C 代码和纯库构建不依赖 Python。

平台由 toolchain 选择：宿主默认 port，Cortex-M3 使用
`-DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-cortex-m3.cmake`。静态 schema 产品：
`-DSDBUS_CFG_STATIC_SCHEMA=1`（register 族返 ENOTSUP，布局走生成表）。
只编库用 `-DBUILD_TESTING=OFF`，不构建测试、示例、BSP，也不运行生成器。

裸机构建未指定 C 标准时优先用 C11 原子，不支持则自动回退到 GNU99；
也可用 `-DCMAKE_C_STANDARD=99` 显式选择。GNU99 路径要求编译器支持
`__atomic`（GCC 4.7 起），内存序不变。Cortex-M 的 64 位计数仍由
关中断保护，不依赖 64 位原子库。

编译期配置入口为[独立头文件](include/sdbus/sdbus_cfg.h)，不依赖 CMake
也能直接使用默认值。自定义时，为库和应用的**全部编译单元**统一定义
`SDBUS_CONFIG_HEADER="project_sdbus_cfg.h"`，在该项目头中覆盖配置；
`SDBUS_CFG_STATIC_SCHEMA` 始终使用数值 `0/1`。

CMake 支持 `SDBUS_NAME_MAX`、`SDBUS_MAX_DOMAINS`、`SDBUS_POOL_N`、
`SDBUS_MCU_CPU_HZ`、`SDBUS_MCU_ARENA` 配置项。链接 `sdbus` target
会自动继承构建配置；名称/域数/池大小与库冲突时编译报错。
尤其 `SDBUS_MAX_DOMAINS` 会改变公共订阅结构体布局，调整后必须同时重编库和应用。
非 CMake 工程运行生成器时，用 `--name-max` 与配置中的名称上限保持一致。

**本机跑 ASan 目标前必读**：`docs/testing.md` §ASLR——高熵随机化
会让 ASan 概率性挂死刷屏，项目内统一 `setarch $(uname -m) -R ctest`。

## 目录

| 路径 | 内容 |
|---|---|
| `include/sdbus/` | 公共 API（核心头和扩展头） |
| `src/core/` | 状态机 / 布局 / 池 / 读写 / 观测 |
| `src/platform/` | port 层：分配钩子 + 原子窄接口（spec 03） |
| `tools/gen_binding.py` | 点表（JSON/YAML）→ const 布局表、域消息体、schema 校验 |
| `tests/` | p0~p4p4s（单元/并发/白盒）、TSan 脚本用例 |
| `examples/` | [simple/](examples/README.md)（单进程裸用）、[rtdb_proto/](examples/README.md)（跨进程 mmap 原型） |
| `scripts/` | TSan 运行、静态/动态体积对比 |
| `docs/spec/` | 00 概览 ~ 04 架构（决策与理由都在这） |
| `docs/testing.md` | 构建/测试操作手册 |
| `docs/dev-log.md` | 开发精髓：权衡点 / 亮点 / 踩坑 |

## 主要测试

p0（骨架）· p1/p1_gnu99（数据面）· p2/p2_tsan（并发+TSan）· p3（观测）·
p4（静态 schema golden）· p4s（静态配置整库编译）· example ·
rtdb_proto / rtdb_crash（跨进程 + 对端崩溃）。

## 边界（诚实声明）

- RTDB（跨进程共享数据服务）是**下游应用**，不在本库交付面；
  `examples/rtdb_proto` 仅实证 Core 协议跨进程成立（fork 形态）。
  无关进程 shm_open 挂接与对端死亡回收的两个已知手术点见
  spec 02 §13-1。
- C++ 模板层 / Rust/Go 绑定属外部仓库（spec 02 §13-2）。
