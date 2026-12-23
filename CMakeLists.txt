cmake_minimum_required(VERSION 3.16)
project(sdbus C)

set(CMAKE_C_STANDARD_REQUIRED ON)
if (NOT DEFINED CMAKE_C_STANDARD)
    set(CMAKE_C_STANDARD 11)
    # Older compilers may accept GNU11 without providing C11 atomics.
    if (c_std_11 IN_LIST CMAKE_C_COMPILE_FEATURES)
        include(CheckCSourceCompiles)
        check_c_source_compiles([=[
            #include <stdint.h>
            #include <stdatomic.h>
            #ifdef __STDC_NO_ATOMICS__
            #error C11 atomics unavailable
            #endif
            int main(void) {
                _Atomic uint32_t value;
                atomic_init(&value, 0);
                return atomic_load_explicit(&value, memory_order_relaxed) != 0;
            }
        ]=] SDBUS_HAS_C11_ATOMICS)
    endif()
    if (NOT SDBUS_HAS_C11_ATOMICS)
        set(CMAKE_C_STANDARD 99)
        message(STATUS "C11 atomics unavailable; using GNU99 for SDBus")
    endif()
endif()

# ---- Shared build configuration (also propagated to consumers) ----
set(SDBUS_CFG_STATIC_SCHEMA "0" CACHE STRING "0=runtime build, 1=gen_binding layout")
if (NOT SDBUS_CFG_STATIC_SCHEMA MATCHES "^[01]$")
    message(FATAL_ERROR "SDBUS_CFG_STATIC_SCHEMA must be 0 or 1")
endif()
set(SDBUS_NAME_MAX "32" CACHE STRING "maximum name size including NUL")
set(SDBUS_MAX_DOMAINS "64" CACHE STRING "maximum number of domains")
set(SDBUS_POOL_N "4" CACHE STRING "default buffer pool size")
set(SDBUS_MCU_CPU_HZ "25000000" CACHE STRING "MCU CPU clock in Hz")
set(SDBUS_MCU_ARENA "524288" CACHE STRING "MCU arena size in bytes")
foreach(setting IN ITEMS SDBUS_NAME_MAX SDBUS_MAX_DOMAINS SDBUS_POOL_N
                         SDBUS_MCU_CPU_HZ SDBUS_MCU_ARENA)
    if (NOT "${${setting}}" MATCHES "^[1-9][0-9]*$")
        message(FATAL_ERROR "${setting} must be a positive decimal integer")
    endif()
endforeach()
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/include/sdbus/sdbus_cfg.h.in
    ${CMAKE_CURRENT_BINARY_DIR}/generated/sdbus/sdbus_build_cfg.h
    @ONLY)
add_library(sdbus_build_config INTERFACE)
target_include_directories(sdbus_build_config INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_BINARY_DIR}/generated)
target_compile_definitions(sdbus_build_config INTERFACE
    SDBUS_CONFIG_HEADER="sdbus/sdbus_build_cfg.h")

# ---- warning 基线 ----
add_compile_options(-Wall -Wextra -pedantic)

if (DEFINED SDBUS_PLAT)
    message(WARNING "SDBUS_PLAT is obsolete and ignored; select a platform using a toolchain file")
endif()

# ---- 源文件清单（库与测试共用：测试 target 直接编源码 → sanitizer
#      能真正插桩库代码；链接预编译 .a 会让被测代码逃过检查）----
set(SDBUS_SRC
    src/core/instance.c
    src/core/builder.c
    src/core/nametab.c
    src/core/datalink.c
    src/core/reader.c
    src/core/subscribe.c
    src/core/observe.c
)

# 平台选源：裸机（toolchain-cortex-m3，CMAKE_SYSTEM_NAME=Generic）走 MCU
# port 实装；宿主走 correct-but-slow 默认 port（spec 03 §2）
if (CMAKE_SYSTEM_NAME STREQUAL "Generic")
    list(APPEND SDBUS_SRC src/platform/plat_mcu.c)
else()
    list(APPEND SDBUS_SRC src/platform/plat_default.c)
endif()

# ---- Core 库 ----
add_library(sdbus ${SDBUS_SRC})
target_include_directories(sdbus
    PRIVATE src/core src/platform)
target_link_libraries(sdbus PUBLIC sdbus_build_config)
target_compile_definitions(sdbus PUBLIC
    SDBUS_BUILD_STATIC_SCHEMA=${SDBUS_CFG_STATIC_SCHEMA})

include(CTest)
if (NOT BUILD_TESTING)
    return()
endif()
find_package(Python3 REQUIRED COMPONENTS Interpreter)
if (CMAKE_SYSTEM_NAME STREQUAL "Generic")
    add_library(sdbus_bsp STATIC ports/mps2-an385/startup.c)
    set(SDBUS_TEST_SAN "")
else()
    find_package(Threads REQUIRED)
    set(SDBUS_TEST_SAN "-fsanitize=address,undefined")
endif()

# 测试公共：直接编源码 + 独立 include（不链 libsdbus.a，见 SDBUS_SRC 注释）
function(sdbus_add_test NAME SRC STATIC_SCHEMA)
    add_executable(${NAME} ${SRC} ${SDBUS_SRC})
    target_include_directories(${NAME} PRIVATE src/core src/platform)
    target_link_libraries(${NAME} PRIVATE sdbus_build_config)
    target_compile_definitions(${NAME} PRIVATE SDBUS_BUILD_STATIC_SCHEMA=${STATIC_SCHEMA})
    if (CMAKE_SYSTEM_NAME STREQUAL "Generic")
        target_link_libraries(${NAME} PRIVATE sdbus_bsp)
        target_link_options(${NAME} PRIVATE
            -T${CMAKE_CURRENT_SOURCE_DIR}/ports/mps2-an385/mps2_an385.ld)
    else()
        target_link_libraries(${NAME} PRIVATE Threads::Threads)
    endif()
    add_test(NAME ${NAME} COMMAND ${NAME})
    set_tests_properties(${NAME} PROPERTIES TIMEOUT 60)
    set(SAN_FLAGS ${ARGN})
    if (SAN_FLAGS)
        separate_arguments(SAN_LIST UNIX_COMMAND "${SAN_FLAGS}")
        target_compile_options(${NAME} PRIVATE ${SAN_LIST})
        target_link_options(${NAME} PRIVATE ${SAN_LIST})
    endif()
endfunction()

# Static-schema products must not run tests that require dynamic registration.
if (NOT SDBUS_CFG_STATIC_SCHEMA)
    sdbus_add_test(p0 tests/unit/test_p0.c 0 "${SDBUS_TEST_SAN}")
    sdbus_add_test(p1 tests/unit/test_p1.c 0 "${SDBUS_TEST_SAN}")
endif()

if (NOT SDBUS_CFG_STATIC_SCHEMA AND NOT CMAKE_SYSTEM_NAME STREQUAL "Generic")
    if (CMAKE_C_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang)$")
        sdbus_add_test(p1_gnu99 tests/unit/test_p1.c 0 "${SDBUS_TEST_SAN}")
        set_target_properties(p1_gnu99 PROPERTIES C_STANDARD 99 C_EXTENSIONS ON)
        target_compile_options(p1_gnu99 PRIVATE -pedantic-errors)
    endif()

    sdbus_add_test(p2 tests/concurrency/test_p2.c 0 "${SDBUS_TEST_SAN}")
    # TSan uses clang separately; GCC 9 may lack libtsan_preinit.o.
    add_test(NAME p2_tsan
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/run_tsan.sh
                ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR})
    set_tests_properties(p2_tsan PROPERTIES SKIP_RETURN_CODE 77)
    sdbus_add_test(test_sub tests/unit/test_sub.c 0 "${SDBUS_TEST_SAN}")
    sdbus_add_test(test_sub_mt tests/concurrency/test_sub_mt.c 0 "${SDBUS_TEST_SAN}")
    sdbus_add_test(test_stats_race tests/concurrency/test_stats_race.c 0 "${SDBUS_TEST_SAN}")
    # lookup × 生命周期关闭：不可变布局下并发查询安全
    sdbus_add_test(test_lookup_race tests/concurrency/test_lookup_race.c 0 "${SDBUS_TEST_SAN}")
    sdbus_add_test(p3 tests/unit/test_p3.c 0 "${SDBUS_TEST_SAN}")
    sdbus_add_test(test_p6 tests/unit/test_p6.c 0 "${SDBUS_TEST_SAN}")
    # 全公共入口真实调用的链接防裁剪（sdbus_now 误删复发护栏，api-review P1-1）
    sdbus_add_test(test_api_link tests/unit/test_api_link.c 0 "${SDBUS_TEST_SAN}")

    # The allocation-failure test supplies its own platform hooks.
    set(CORE_ONLY_SRC ${SDBUS_SRC})
    list(REMOVE_ITEM CORE_ONLY_SRC src/platform/plat_default.c)
    add_executable(create_alloc_fail tests/unit/test_create_alloc_fail.c ${CORE_ONLY_SRC})
    target_include_directories(create_alloc_fail PRIVATE src/core src/platform)
    target_link_libraries(create_alloc_fail PRIVATE sdbus_build_config Threads::Threads)
    target_compile_definitions(create_alloc_fail PRIVATE SDBUS_BUILD_STATIC_SCHEMA=0)
    target_compile_options(create_alloc_fail PRIVATE ${SDBUS_TEST_SAN})
    target_link_options(create_alloc_fail PRIVATE ${SDBUS_TEST_SAN})
    add_test(NAME create_alloc_fail COMMAND create_alloc_fail)
endif()
# P4：静态 schema。生成器跑构建期（点表单一事实源 → const 布局表 +
# 域消息体），T19 golden 与动态 freeze 逐字段互钉。生成产物走
# build/generated/schema，干净可重来。
set(GEN_SCHEMA_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated/schema)
add_custom_command(
    OUTPUT  ${GEN_SCHEMA_DIR}/demo_schema.c ${GEN_SCHEMA_DIR}/demo_schema.h
    COMMAND ${CMAKE_COMMAND} -E make_directory ${GEN_SCHEMA_DIR}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_binding.py
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/unit/schema_demo.json
            -o ${GEN_SCHEMA_DIR} --name-max ${SDBUS_NAME_MAX}
            --unpack-domain cellpack=func
    DEPENDS tools/gen_binding.py tools/point_table.schema.json
            tools/templates/schema.c.j2 tools/templates/schema.h.j2
            .clang-format tests/unit/schema_demo.json
    COMMENT "gen_binding: schema_demo.json -> demo_schema.c/.h"
    VERBATIM)
add_custom_target(sdbus_test_schema
    DEPENDS ${GEN_SCHEMA_DIR}/demo_schema.c ${GEN_SCHEMA_DIR}/demo_schema.h)
if (NOT SDBUS_CFG_STATIC_SCHEMA AND NOT CMAKE_SYSTEM_NAME STREQUAL "Generic")
    sdbus_add_test(p4 "tests/unit/test_p4.c;${GEN_SCHEMA_DIR}/demo_schema.c"
                  0 "${SDBUS_TEST_SAN}")
    add_dependencies(p4 sdbus_test_schema)
    target_include_directories(p4 PRIVATE ${GEN_SCHEMA_DIR})
endif()

# P4s：SDBUS_CFG_STATIC_SCHEMA=1 —— 同一份源码树在静态配置下整体编译
# （ABI 面完整 = 编译通过本身），ENOTSUP 契约 + 静态路径全功能。
# 体积/gc-sections 对比见 scripts/size_check.sh（非 ctest，构建形态不同）。
sdbus_add_test(p4s "tests/unit/test_p4s.c;${GEN_SCHEMA_DIR}/demo_schema.c"
              1 "${SDBUS_TEST_SAN}")
add_dependencies(p4s sdbus_test_schema)
target_include_directories(p4s PRIVATE ${GEN_SCHEMA_DIR})

if (CMAKE_SYSTEM_NAME STREQUAL "Generic")
    sdbus_add_test(test_mcu_alloc tests/mcu/test_mcu_alloc.c ${SDBUS_CFG_STATIC_SCHEMA})
elseif (NOT SDBUS_CFG_STATIC_SCHEMA)
    # The RTDB example supplies its own shared-memory allocator.
    set(RTDB_PROTO_SRC ${SDBUS_SRC})
    list(REMOVE_ITEM RTDB_PROTO_SRC src/platform/plat_default.c)
    add_executable(rtdb_proto examples/rtdb_proto/rtdb_proto.c ${RTDB_PROTO_SRC})
    target_include_directories(rtdb_proto PRIVATE src/core src/platform)
    target_link_libraries(rtdb_proto PRIVATE sdbus_build_config Threads::Threads)
    target_compile_definitions(rtdb_proto PRIVATE SDBUS_BUILD_STATIC_SCHEMA=0)
    add_test(NAME rtdb_proto COMMAND rtdb_proto)
    add_test(NAME rtdb_crash COMMAND rtdb_proto crash)

    add_executable(sdbus_example examples/simple/simple.c)
    target_link_libraries(sdbus_example PRIVATE sdbus)
    add_test(NAME example COMMAND sdbus_example)

    if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_executable(sdbus_rpmsg_example examples/rpmsg/rpmsg.c)
        target_link_libraries(sdbus_rpmsg_example PRIVATE sdbus rt)
        add_test(NAME example_rpmsg COMMAND sdbus_rpmsg_example --self-test)
        set_tests_properties(example_rpmsg PROPERTIES TIMEOUT 5)
    endif()
endif()
if (NOT CMAKE_CROSSCOMPILING)
    add_test(NAME test_config
        COMMAND ${CMAKE_COMMAND}
            -DCC=${CMAKE_C_COMPILER}
            -DSRC=${CMAKE_CURRENT_SOURCE_DIR}
            -DBIN=${CMAKE_CURRENT_BINARY_DIR}
            -DPYTHON=${Python3_EXECUTABLE}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/unit/test_config.cmake)
endif()
