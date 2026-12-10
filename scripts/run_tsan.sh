#!/usr/bin/env bash
# SDBus TSan CI 脚本（spec 02 §10：P2 并发 + TSan）
#
# 为什么不走 CMake target：Ubuntu 20.04 的 gcc-9 缺 libtsan_preinit.o
# （打包缺陷），clang 的 libclang_rt.tsan 可用。CMake 不支持按 target
# 指定不同编译器，故 TSan 单独成脚本；默认 CC_TSAN=clang。
#
# 测试源码直接编入（不链 libsdbus.a），保证库代码真被插桩。
# SDBUS_TEST_TSAN=1 关闭 T16（re-freeze 与 layout 重算属 §4 控制面
# 契约边界，TSan 会如实报告该边界，非协议缺陷；T16 由 ASan target 覆盖）。
#
# §9.1 修复：库源与测试清单不再硬编码（旧清单连 subscribe.c 都没有，
# 订阅路径结构性进不了门禁）——
#   库源 = src/core 全量 + hosted 平台文件（find 自动收集，新增文件自动进门禁）
#   测试 = tests/concurrency/*.c 逐个独立编译运行
#
# 用法：scripts/run_tsan.sh <SRC_DIR> <BIN_DIR>
set -euo pipefail

SRC_DIR=${1:-$(pwd)}
BIN_DIR=${2:-$SRC_DIR/build}
CC_BIN=${CC_TSAN:-clang}

if ! command -v "$CC_BIN" >/dev/null 2>&1; then
    echo "SKIP: 未找到 TSan 可用编译器 (CC_TSAN=$CC_BIN)"
    exit 77
fi

OUT=$BIN_DIR/tsan
mkdir -p "$OUT"

# 库源：core 全量 + hosted 平台（对齐 CMake 的宿主源文件清单）
CORE_SRCS=$(find "$SRC_DIR/src/core" -name '*.c' | LC_ALL=C sort
            find "$SRC_DIR/src/platform" -maxdepth 1 \
                 -name 'plat_default.c' \
                 | LC_ALL=C sort)

INC="-I$SRC_DIR/include -I$BIN_DIR/generated -I$SRC_DIR/src/core -I$SRC_DIR/src/platform"

# 内核 ASLR 位数偏高时 TSan 会报 "unexpected memory mapping"，
# 用 setarch -R 关闭地址随机化（Ubuntu 20.04+ 常见）
RUNNER=""
if command -v setarch >/dev/null 2>&1; then
    RUNNER="setarch $(uname -m) -R"
fi

shopt -s nullglob
for t in "$SRC_DIR"/tests/concurrency/*.c; do
    name=$(basename "$t" .c)
    bin="$OUT/${name}_tsan"
    # shellcheck disable=SC2086
    "$CC_BIN" -std=gnu11 -g -O1 -fsanitize=thread \
        -DSDBUS_TEST_TSAN=1 -Wall -Wextra \
        '-DSDBUS_CONFIG_HEADER="sdbus/sdbus_build_cfg.h"' \
        $INC "$t" $CORE_SRCS -o "$bin" -lpthread
    echo "== run $bin (TSan) =="
    # shellcheck disable=SC2086
    TSAN_OPTIONS="halt_on_error=1:second_deadlock_stack=1" \
        $RUNNER "$bin"
done

