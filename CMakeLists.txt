cmake_minimum_required(VERSION 3.16)
project(sdbus C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# ---- 编译期配置注入点（nanopb 式，spec 04 §6b）----
# 默认动态构建；静态 schema 模式由构建方在命令行注入:
#   cmake -DSDBUS_CFG_STATIC_SCHEMA=1 ...
set(SDBUS_CFG_STATIC_SCHEMA "0" CACHE STRING "0=runtime build, 1=gen_binding layout")
option(SDBUS_BUILD_BENCHMARKS "Build standalone Linux performance benchmarks" OFF)
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/include/sdbus/sdbus_cfg.h.in
    ${CMAKE_CURRENT_BINARY_DIR}/generated/sdbus/sdbus_cfg.h
    @ONLY)

# ---- warning 基线 ----
add_compile_options(-Wall -Wextra -Wpedantic)

# ---- 平台选择（spec 03：编译期 port，默认 C11 stdatomic）----
#   c11 : C11 stdatomic + malloc（Linux x86-64 / ARM64，多线程/多进程）
#   mcu : 单核降级（spec 03 O1/§5）—— 原子=屏障+临界区、静态 arena、
#         SysTick 时钟。⚠️ 仅限单核：多线程用例（p2/TSan/rtdb）不注册。
# 裸机交叉（CMAKE_SYSTEM_NAME=Generic，见 cmake/toolchain-cortex-m3.cmake）
# 强制 mcu，并链 ports/${SDBUS_BSP} 板级支持。
set(SDBUS_PLAT "c11" CACHE STRING "platform port: c11 | mcu")
if (CMAKE_SYSTEM_NAME STREQUAL "Generic")
    set(SDBUS_BAREMETAL ON)
    set(SDBUS_PLAT "mcu" CACHE STRING "platform port: c11 | mcu" FORCE)
else()
    set(SDBUS_BAREMETAL OFF)
endif()
if (NOT SDBUS_PLAT STREQUAL "c11" AND NOT SDBUS_PLAT STREQUAL "mcu")
    message(FATAL_ERROR "SDBUS_PLAT must be c11 or mcu (got '${SDBUS_PLAT}')")
endif()
if (SDBUS_PLAT STREQUAL "mcu")
    add_compile_definitions(SDBUS_PORT_SINGLE_CORE=1)
endif()

# ---- 源文件清单（库与测试共用：测试 target 直接编源码 → sanitizer
#      能真正插桩库代码；链接预编译 .a 会让被测代码逃过检查）----
set(SDBUS_SRC
    src/core/instance.c
    src/core/builder.c
    src/core/nametab.c
    src/core/datalink.c
    src/core/reader.c
    src/core/observe.c
)
if (SDBUS_PLAT STREQUAL "c11")
    list(APPEND SDBUS_SRC src/platform/plat_default.c src/platform/plat_c11.c)
else()
    list(APPEND SDBUS_SRC src/platform/plat_mcu.c)
endif()

# ---- Core 库 ----
add_library(sdbus ${SDBUS_SRC})
target_include_directories(sdbus
    PUBLIC  ${CMAKE_CURRENT_SOURCE_DIR}/include
            ${CMAKE_CURRENT_BINARY_DIR}/generated
    PRIVATE src/core src/platform)
target_compile_definitions(sdbus PRIVATE
    $<$<STREQUAL:${SDBUS_CFG_STATIC_SCHEMA},1>:SDBUS_CFG_STATIC_SCHEMA=1>)

# ---- 测试（T7/T8/T9 先行；后续阶段追加）----
enable_testing()

if (SDBUS_BAREMETAL)
    # 板级支持：向量表/启动/链接脚本；SysTick 由 plat_mcu 接管
    set(SDBUS_BSP_DIR ${CMAKE_CURRENT_SOURCE_DIR}/ports/${SDBUS_BSP})
    if (NOT EXISTS ${SDBUS_BSP_DIR}/startup.c)
        message(FATAL_ERROR "SDBUS_BSP '${SDBUS_BSP}' not found under ports/")
    endif()
    add_library(sdbus_bsp OBJECT ${SDBUS_BSP_DIR}/startup.c)
    if (SDBUS_BSP STREQUAL "mps2-an385")
        target_compile_definitions(sdbus PRIVATE SDBUS_MCU_CPU_HZ=25000000u)
        set(SDBUS_BSP_DEFS SDBUS_MCU_CPU_HZ=25000000u)   # SYSCLK 25 MHz
    endif()
    file(GLOB SDBUS_BSP_LD ${SDBUS_BSP_DIR}/*.ld)
else()
    find_package(Threads REQUIRED)
endif()

# 可执行用例公共设置：裸机去掉 sanitizer/Threads、挂 BSP 与链接脚本；
# 宿主按 ARGN 加 sanitizer。测试直接编源码 + 独立 include（不链
# libsdbus.a，见 SDBUS_SRC 注释）。
function(sdbus_setup_exe NAME)
    target_include_directories(${NAME} PRIVATE
        include ${CMAKE_CURRENT_BINARY_DIR}/generated src/core src/platform)
    if (SDBUS_BAREMETAL)
        target_sources(${NAME} PRIVATE $<TARGET_OBJECTS:sdbus_bsp>)
        target_compile_definitions(${NAME} PRIVATE ${SDBUS_BSP_DEFS})
        target_link_options(${NAME} PRIVATE -T${SDBUS_BSP_LD})
        set_target_properties(${NAME} PROPERTIES LINK_DEPENDS ${SDBUS_BSP_LD})
    else()
        target_link_libraries(${NAME} PRIVATE Threads::Threads)
        set(SAN_FLAGS ${ARGN})
        if (SAN_FLAGS)
            separate_arguments(SAN_LIST UNIX_COMMAND "${SAN_FLAGS}")
            target_compile_options(${NAME} PRIVATE ${SAN_LIST})
            target_link_options(${NAME} PRIVATE ${SAN_LIST})
        endif()
    endif()
    add_test(NAME ${NAME} COMMAND ${NAME})
    if (SDBUS_BAREMETAL)
        set_tests_properties(${NAME} PROPERTIES TIMEOUT 60)
    endif()
endfunction()

function(sdbus_add_test NAME SRC)
    add_executable(${NAME} ${SRC} ${SDBUS_SRC})
    sdbus_setup_exe(${NAME} ${ARGN})
endfunction()

set(SAN "-fsanitize=address,undefined")

sdbus_add_test(p0 tests/unit/test_p0.c "${SAN}")
sdbus_add_test(p1 tests/unit/test_p1.c "${SAN}")

# create() allocation failure cleanup uses a host allocator fault injector.
if (NOT SDBUS_BAREMETAL)
    set(ALLOC_FAIL_SRC ${SDBUS_SRC})
    list(REMOVE_ITEM ALLOC_FAIL_SRC src/platform/plat_default.c)
    add_executable(create_alloc_fail
        tests/unit/test_create_alloc_fail.c ${ALLOC_FAIL_SRC})
    sdbus_setup_exe(create_alloc_fail "${SAN}")
endif()

# P2：并发协议。内存安全用 ASan+UBSan 常规 target（含 T16）；
# 并发序用 TSan —— Ubuntu gcc-9 缺 libtsan_preinit.o，故走
# scripts/run_tsan.sh（clang 插桩，SDBUS_TEST_TSAN=1 关掉 T16）。
# 多线程用例只对 c11 port 有意义（单核 port 在多核宿主上 = 数据竞争）。
if (SDBUS_PLAT STREQUAL "c11")
    sdbus_add_test(p2 tests/concurrency/test_p2.c "${SAN}")
    add_test(NAME p2_tsan
             COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/run_tsan.sh
                     ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR})
endif()

# P3：观测接口（stats/validate/dump）+ 点名（白盒用例直连 internal）。
# ASan 默认带 LeakSanitizer = T11（泄漏干净）的常规验证通道。
sdbus_add_test(p3 tests/unit/test_p3.c "${SAN}")

# P4：静态 schema。生成器跑构建期（点表单一事实源 → const 布局表 +
# 特化访问器），T19 golden 与动态 freeze 逐字段互钉。生成产物走
# build/generated/schema，干净可重来。
set(GEN_SCHEMA_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated/schema)
add_custom_command(
    OUTPUT  ${GEN_SCHEMA_DIR}/demo_schema.c ${GEN_SCHEMA_DIR}/demo_schema.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${GEN_SCHEMA_DIR}
    COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_binding.py
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/unit/schema_demo.json
            -o ${GEN_SCHEMA_DIR}
    DEPENDS tools/gen_binding.py tests/unit/schema_demo.json
    COMMENT "gen_binding: schema_demo.json -> demo_schema.c/.h")
add_executable(p4 tests/unit/test_p4.c
                   ${GEN_SCHEMA_DIR}/demo_schema.c ${SDBUS_SRC})
target_include_directories(p4 PRIVATE ${GEN_SCHEMA_DIR})
sdbus_setup_exe(p4 "${SAN}")

# P4s：SDBUS_CFG_STATIC_SCHEMA=1 —— 同一份源码树在静态配置下整体编译
# （ABI 面完整 = 编译通过本身），ENOTSUP 契约 + 静态路径全功能。
# 体积/gc-sections 对比见 scripts/size_check.sh（非 ctest，构建形态不同）。
add_executable(p4s tests/unit/test_p4s.c
                    ${GEN_SCHEMA_DIR}/demo_schema.c ${SDBUS_SRC})
target_include_directories(p4s PRIVATE ${GEN_SCHEMA_DIR})
target_compile_definitions(p4s PRIVATE SDBUS_CFG_STATIC_SCHEMA=1)
sdbus_setup_exe(p4s "${SAN}")

sdbus_add_test(mcu_clock tests/unit/test_mcu_clock.c "${SAN}")

# RTDB 原型（库能力演示，非库本体）：跨进程 mmap 数据面验证。
# 注意：rtdb_proto.c 自带 port 覆盖（共享段 bump 分配器），
# 编译时必须去掉 plat_default.c，否则符号冲突。fork 双进程 = 多核
# 并发，仅 c11 port。
if (SDBUS_PLAT STREQUAL "c11")
    set(RTDB_PROTO_SRC ${SDBUS_SRC})
    list(REMOVE_ITEM RTDB_PROTO_SRC src/platform/plat_default.c)
    add_executable(rtdb_proto examples/rtdb_proto/rtdb_proto.c ${RTDB_PROTO_SRC})
    target_include_directories(rtdb_proto PRIVATE
        include ${CMAKE_CURRENT_BINARY_DIR}/generated src/core src/platform)
    target_link_libraries(rtdb_proto PRIVATE Threads::Threads)
    add_test(NAME rtdb_proto COMMAND rtdb_proto)
    add_test(NAME rtdb_crash COMMAND rtdb_proto crash)
endif()

# MCU 单核抢占：主循环写者+读者 vs SysTick ISR 读者（仅裸机，需真中断）
if (SDBUS_BAREMETAL)
    sdbus_add_test(mcu_isr tests/mcu/test_mcu_isr.c)
endif()

# ---- 示例（spec 02 §11：单进程裸用）----
add_executable(sdbus_example examples/simple.c)
target_link_libraries(sdbus_example PRIVATE sdbus)
if (SDBUS_BAREMETAL)
    target_sources(sdbus_example PRIVATE $<TARGET_OBJECTS:sdbus_bsp>)
    target_link_options(sdbus_example PRIVATE -T${SDBUS_BSP_LD})
    set_target_properties(sdbus_example PROPERTIES LINK_DEPENDS ${SDBUS_BSP_LD})
endif()
add_test(NAME example COMMAND sdbus_example)
if (SDBUS_BAREMETAL)
    set_tests_properties(example PROPERTIES TIMEOUT 60)
endif()

if (SDBUS_BUILD_BENCHMARKS)
    if (SDBUS_BAREMETAL OR NOT SDBUS_PLAT STREQUAL "c11")
        message(FATAL_ERROR "SDBUS_BUILD_BENCHMARKS requires a host c11 build")
    endif()
    add_executable(linux_perf tests/bench/linux_perf.c)
    target_link_libraries(linux_perf PRIVATE sdbus Threads::Threads)
endif()
