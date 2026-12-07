# Cortex-M3 裸机交叉 + qemu-system-arm（mps2-an385）验证 toolchain
# 用法：
#   cmake -S . -B build-cm3 -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-cortex-m3.cmake
#   cmake --build build-cm3 -j && ctest --test-dir build-cm3 --output-on-failure
# 说明：
#   - 依赖：gcc-arm-none-eabi + libnewlib-arm-none-eabi + qemu-system-arm
#   - CMAKE_SYSTEM_NAME=Generic 触发 CMakeLists 的裸机分支：强制
#     SDBUS_PLAT=mcu（单核原子 + 静态 arena + SysTick），链 ports/ 下 BSP，
#     只注册单线程用例 + ISR 抢占用例（无 pthread/fork/sanitizer）
#   - stdio/exit 走 semihosting（newlib rdimon），ctest 经 qemu 直跑
set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_PROCESSOR arm)

set(CMAKE_C_COMPILER arm-none-eabi-gcc)
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)

set(CMAKE_C_FLAGS_INIT "-mcpu=cortex-m3 -mthumb -ffunction-sections -fdata-sections -DSDBUS_MCU_BARE")
set(CMAKE_EXE_LINKER_FLAGS_INIT "--specs=rdimon.specs -nostartfiles -Wl,--gc-sections")

set(SDBUS_BSP "mps2-an385" CACHE STRING "bare-metal board support (ports/<bsp>)")

find_program(QEMU_SYSTEM_ARM qemu-system-arm)
set(CMAKE_CROSSCOMPILING_EMULATOR
    ${QEMU_SYSTEM_ARM} -M mps2-an385 -display none -monitor none -serial none
    -semihosting-config enable=on,target=native -kernel)
