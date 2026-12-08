cmake_minimum_required(VERSION 3.16)
project(rtdb_proto_standalone C)

if (NOT DEFINED CMAKE_C_STANDARD)
    set(CMAKE_C_STANDARD 11)
endif()
set(CMAKE_C_STANDARD_REQUIRED ON)

set(BUILD_TESTING OFF)
add_subdirectory(../.. sdbus EXCLUDE_FROM_ALL)

# rtdb_proto.c 自带 port 覆盖（共享段 bump 分配器），必须去掉
# plat_default.c，否则 sdbus_plat_* 符号冲突（与主工程同款约束）
get_target_property(SDBUS_ROOT sdbus SOURCE_DIR)
get_target_property(SDBUS_SRC sdbus SOURCES)
list(REMOVE_ITEM SDBUS_SRC src/platform/plat_default.c)
list(TRANSFORM SDBUS_SRC PREPEND "${SDBUS_ROOT}/")
add_executable(rtdb_proto rtdb_proto.c ${SDBUS_SRC})
target_include_directories(rtdb_proto PRIVATE ${SDBUS_ROOT}/src/core ${SDBUS_ROOT}/src/platform)
target_link_libraries(rtdb_proto PRIVATE sdbus_build_config)
target_compile_definitions(rtdb_proto PRIVATE SDBUS_BUILD_STATIC_SCHEMA=0)

# ---- ctest：两个场景（正常跨进程写读 / 对端崩溃边界） ----
enable_testing()
add_test(NAME rtdb_proto COMMAND rtdb_proto)
add_test(NAME rtdb_crash  COMMAND rtdb_proto crash)
