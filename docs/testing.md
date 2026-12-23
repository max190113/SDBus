# SDBus 构建与测试指南

## 构建

```sh
python3 -m pip install -r tools/requirements.txt
cmake -B build && cmake --build build      # C11 或 GNU99，-Wall -Wextra -pedantic
```

测试构建（含交叉编译）和 `scripts/size_check.sh` 在宿主运行点表生成器。
`-DPython3_EXECUTABLE=/path/to/python3` 可指定 CMake 使用的解释器；
直接运行脚本时使用 PATH 上的 `python3`。只构建库无需安装 Python 依赖。

要求 CMake ≥ 3.16。源码中的 `include/sdbus/sdbus_cfg.h` 提供默认配置；
CMake 将本次配置生成到 `build/generated/sdbus/sdbus_build_cfg.h`，
经 `sdbus` target 传播给应用。应用不应私自覆盖影响 ABI 的宏。
非 CMake 工程可在全部编译单元中统一指定 `SDBUS_CONFIG_HEADER`。
未指定 `CMAKE_C_STANDARD` 时优先使用 C11 原子；不可用时自动回退
GNU99 与 GNU `__atomic` 内建操作。显式指定标准不会被自动覆盖。
不支持 C11 原子的旧编译器应使用 `-DBUILD_TESTING=OFF` 构建产品库；
并发测试源码本身依赖 C11 原子。

`-DBUILD_TESTING=OFF` 只构建库，适用于产品工程。测试开启时，
静态 schema 配置只运行静态路径测试，不运行依赖动态注册的用例。
用 `-DSDBUS_CFG_STATIC_SCHEMA=0|1` 选择，禁止用“是否定义宏”表示开关。

## 跑测试

```sh
cd build && setarch $(uname -m) -R ctest --output-on-failure
```

主要测试：

| 用例 | 内容 | Sanitizer |
|---|---|---|
| p0 / p1 | 构建期契约 / 单线程数据面 | ASan + UBSan |
| p1_gnu99 | 用 GNU99 重编整库并重跑 p1 | ASan + UBSan |
| p2 | 并发协议（4 读者 + 1 写者等） | ASan + UBSan |
| p2_tsan | 同 p2 源码，TSan 复验 | TSan（clang，见下） |
| p3 | 观测接口（stats/validate/dump/点名） | ASan + UBSan（含 LSan） |
| p4s | 静态 schema 的注册拒绝、装配、读写和观测 | 宿主 ASan + UBSan / MCU |
| test_config | 自定义配置、编译期冲突拒绝、点表结构校验和版本比较 | 编译 / 生成检查 |
| test_mcu_alloc | MCU 分配/复用 8 字节对齐、超大请求和 64 位访问 | QEMU |
| example | 单进程裸用示例 | 无 |

### Cortex-M3 / GNU99

```sh
cmake -S . -B build-cm3 -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-cortex-m3.cmake \
    -DCMAKE_C_STANDARD=99
cmake --build build-cm3 -j
ctest --test-dir build-cm3 --output-on-failure
```

CI 交叉覆盖 C11/GNU99 与动态/静态 schema；不依赖 `SDBUS_PLAT`。
自动回退可用新的构建目录、不指定 `CMAKE_C_STANDARD` 并向工具链 C flags
追加 `-D__STDC_NO_ATOMICS__=1` 验证：配置输出应选择 GNU99。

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
找不到 `CC_TSAN` 指定的编译器时，CTest 将该测试标记为跳过，而非通过。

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

脚本从源码独立生成 schema、编译并运行两个 demo；任何 API 失败或裁剪结果
不符都会报错。静态表可放只读存储，省去动态注册和布局计算，但仍会校验点表、
构建名字表与分配缓冲池，因此 `freeze_static` 不是零分配或 O(1)。

## 调试技巧（配合 ASan）

```sh
# gdb 下 LSan 不工作（ptrace 冲突），必须关掉：
ASAN_OPTIONS=detect_leaks=0 gdb -batch -ex run -ex "bt 15" --args ./p3
```

拿到原生栈后按层定位：`observe.c:sdbus_validate` 栈顶多为白盒测试
踩坏的 handle（契约边界见 spec 02 §6 validate 注释）。
