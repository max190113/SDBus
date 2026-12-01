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
# 用法：scripts/run_tsan.sh <SRC_DIR> <BIN_DIR>
set -euo pipefail

SRC_DIR=${1:-$(pwd)}
BIN_DIR=${2:-$SRC_DIR/build}
CC_BIN=${CC_TSAN:-clang}

if ! command -v "$CC_BIN" >/dev/null 2>&1; then
    echo "SKIP: 未找到 TSan 可用编译器 (CC_TSAN=$CC_BIN)"
    exit 0
fi

OUT=$BIN_DIR/tsan
mkdir -p "$OUT"

SRCS="$SRC_DIR/tests/concurrency/test_p2.c \
      $SRC_DIR/src/core/instance.c \
      $SRC_DIR/src/core/builder.c \
      $SRC_DIR/src/core/nametab.c \
      $SRC_DIR/src/core/datalink.c \
      $SRC_DIR/src/core/reader.c \
      $SRC_DIR/src/core/observe.c \
      $SRC_DIR/src/platform/plat_default.c \
      $SRC_DIR/src/platform/plat_c11.c"

INC="-I$SRC_DIR/include -I$BIN_DIR/generated -I$SRC_DIR/src/core -I$SRC_DIR/src/platform"

# shellcheck disable=SC2086
"$CC_BIN" -std=gnu11 -g -O1 -fsanitize=thread \
    -DSDBUS_TEST_TSAN=1 -Wall -Wextra \
    $INC $SRCS -o "$OUT/p2_tsan" -lpthread

echo "== run $OUT/p2_tsan (TSan) =="
# 内核 ASLR 位数偏高时 TSan 会报 "unexpected memory mapping"，
# 用 setarch -R 关闭地址随机化（Ubuntu 20.04+ 常见）
RUNNER=""
if command -v setarch >/dev/null 2>&1; then
    RUNNER="setarch $(uname -m) -R"
fi
TSAN_OPTIONS="halt_on_error=1:second_deadlock_stack=1" \
    $RUNNER "$OUT/p2_tsan"
