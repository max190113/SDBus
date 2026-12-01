# AArch64 交叉 + qemu-user 验证 toolchain
# 用法：
#   cmake -S . -B build-arm -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-aarch64.cmake \
#         -DSDBUS_PLAT=mcu
#   cmake --build build-arm -j && cd build-arm && ctest
# 说明：
#   - gcc 9.4（与宿主 gcc-9 同代，告警面一致）
#   - CMAKE_CROSSCOMPILING_EMULATOR 让 ctest 直接经 qemu 跑产物
#   - binfmt_misc(qemu-user-static) 已注册时产物也可直接执行
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

set(CMAKE_C_COMPILER aarch64-linux-gnu-gcc)
set(CMAKE_C_COMPILER_WORKS 1)

find_program(QEMU_AARCH64 qemu-aarch64-static)
set(CMAKE_CROSSCOMPILING_EMULATOR ${QEMU_AARCH64} -L /usr/aarch64-linux-gnu)

set(CMAKE_FIND_ROOT_PATH /usr/aarch64-linux-gnu)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
