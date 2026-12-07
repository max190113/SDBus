cmake_minimum_required(VERSION 3.16)
project(rtdb_proto_standalone C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(SDBUS_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..)

add_compile_options(-Wall -Wextra -Wpedantic)

configure_file(
    ${SDBUS_ROOT}/include/sdbus/sdbus_cfg.h.in
    ${CMAKE_CURRENT_BINARY_DIR}/generated/sdbus/sdbus_cfg.h
    @ONLY)

set(SDBUS_PLAT "c11" CACHE STRING "platform port: c11 | mcu")

# rtdb_proto.c 自带 port 覆盖（共享段 bump 分配器），必须去掉
# plat_default.c，否则 sdbus_plat_* 符号冲突（与主工程同款约束）
set(SDBUS_SRC
    ${SDBUS_ROOT}/src/core/instance.c
    ${SDBUS_ROOT}/src/core/builder.c
    ${SDBUS_ROOT}/src/core/nametab.c
    ${SDBUS_ROOT}/src/core/datalink.c
    ${SDBUS_ROOT}/src/core/reader.c
    ${SDBUS_ROOT}/src/core/subscribe.c
    ${SDBUS_ROOT}/src/core/observe.c
)
if (SDBUS_PLAT STREQUAL "mcu")
    list(APPEND SDBUS_SRC ${SDBUS_ROOT}/src/platform/plat_mcu.c)
else ()
    list(APPEND SDBUS_SRC ${SDBUS_ROOT}/src/platform/plat_c11.c)
endif ()

add_library(sdbus ${SDBUS_SRC})
target_include_directories(sdbus
    PUBLIC  ${SDBUS_ROOT}/include
            ${CMAKE_CURRENT_BINARY_DIR}/generated
    PRIVATE ${SDBUS_ROOT}/src/core
            ${SDBUS_ROOT}/src/platform)

add_executable(rtdb_proto rtdb_proto.c)
target_link_libraries(rtdb_proto PRIVATE sdbus)

# ---- ctest：两个场景（正常跨进程写读 / 对端崩溃边界） ----
enable_testing()
add_test(NAME rtdb_proto COMMAND rtdb_proto)
add_test(NAME rtdb_crash  COMMAND rtdb_proto crash)
