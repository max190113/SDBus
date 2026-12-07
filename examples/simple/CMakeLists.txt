cmake_minimum_required(VERSION 3.16)
project(sdbus_example_standalone C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# ---- 源码根：示例作为独立工程时，直线引用仓库内的库源与头 ----
set(SDBUS_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..)

# 统一编译告警基线（与主工程一致）
add_compile_options(-Wall -Wextra -Wpedantic)

# ---- 编译期配置注入（与主工程同一个模板，动态构建默认） ----
configure_file(
    ${SDBUS_ROOT}/include/sdbus/sdbus_cfg.h.in
    ${CMAKE_CURRENT_BINARY_DIR}/generated/sdbus/sdbus_cfg.h
    @ONLY)

# ---- 平台选择（默认 C11 stdatomic） ----
set(SDBUS_PLAT "c11" CACHE STRING "platform port: c11 | mcu")

# ---- Core 库 ----
set(SDBUS_SRC
    ${SDBUS_ROOT}/src/core/instance.c
    ${SDBUS_ROOT}/src/core/builder.c
    ${SDBUS_ROOT}/src/core/nametab.c
    ${SDBUS_ROOT}/src/core/datalink.c
    ${SDBUS_ROOT}/src/core/reader.c
    ${SDBUS_ROOT}/src/core/subscribe.c
    ${SDBUS_ROOT}/src/core/observe.c
    ${SDBUS_ROOT}/src/platform/plat_default.c
)
if (SDBUS_PLAT STREQUAL "mcu")
    list(APPEND SDBUS_SRC ${SDBUS_ROOT}/src/platform/plat_mcu.c)
else ()
    list(APPEND SDBUS_SRC ${SDBUS_ROOT}/src/platform/plat_c11.c)
endif ()

find_package(Threads REQUIRED)

add_library(sdbus ${SDBUS_SRC})
target_include_directories(sdbus
    PUBLIC  ${SDBUS_ROOT}/include
            ${CMAKE_CURRENT_BINARY_DIR}/generated
    PRIVATE ${SDBUS_ROOT}/src/core
            ${SDBUS_ROOT}/src/platform)

add_executable(sdbus_example simple.c)
target_link_libraries(sdbus_example PRIVATE sdbus Threads::Threads)

# ---- ctest：退出码即通过判据，再钉住成功标记 ----
enable_testing()
add_test(NAME example COMMAND sdbus_example)
set_tests_properties(example PROPERTIES PASS_REGULAR_EXPRESSION "example: OK")
