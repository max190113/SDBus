cmake_minimum_required(VERSION 3.16)
project(sdbus C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# ---- 编译期配置注入点（nanopb 式，spec 04 §6b）----
# 默认动态构建；静态 schema 模式由构建方在命令行注入:
#   cmake -DSDBUS_CFG_STATIC_SCHEMA=1 ...
set(SDBUS_CFG_STATIC_SCHEMA "0" CACHE STRING "0=runtime build, 1=gen_binding layout")
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/include/sdbus/sdbus_cfg.h.in
    ${CMAKE_CURRENT_BINARY_DIR}/generated/sdbus/sdbus_cfg.h
    @ONLY)

# ---- warning 基线 ----
add_compile_options(-Wall -Wextra -Wpedantic)

# ---- 平台选择（spec 03：编译期 port，默认 C11 stdatomic）----
set(SDBUS_PLAT "c11" CACHE STRING "platform port: c11 | mcu")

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
    src/platform/plat_default.c
    $<$<STREQUAL:${SDBUS_PLAT},c11>:src/platform/plat_c11.c>
    $<$<STREQUAL:${SDBUS_PLAT},mcu>:src/platform/plat_mcu.c>
)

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

find_package(Threads REQUIRED)

# 测试公共：直接编源码 + 独立 include（不链 libsdbus.a，见 SDBUS_SRC 注释）
function(sdbus_add_test NAME SRC)
    add_executable(${NAME} ${SRC} ${SDBUS_SRC})
    target_include_directories(${NAME} PRIVATE
        include ${CMAKE_CURRENT_BINARY_DIR}/generated src/core src/platform)
    target_link_libraries(${NAME} PRIVATE Threads::Threads)
    add_test(NAME ${NAME} COMMAND ${NAME})
    set(SAN_FLAGS ${ARGN})
    if (SAN_FLAGS)
        separate_arguments(SAN_LIST UNIX_COMMAND "${SAN_FLAGS}")
        target_compile_options(${NAME} PRIVATE ${SAN_LIST})
        target_link_options(${NAME} PRIVATE ${SAN_LIST})
    endif()
endfunction()

sdbus_add_test(p0 tests/unit/test_p0.c "-fsanitize=address,undefined")
sdbus_add_test(p1 tests/unit/test_p1.c "-fsanitize=address,undefined")

# P2：并发协议。内存安全用 ASan+UBSan 常规 target（含 T16）；
# 并发序用 TSan —— Ubuntu gcc-9 缺 libtsan_preinit.o，故走
# scripts/run_tsan.sh（clang 插桩，SDBUS_TEST_TSAN=1 关掉 T16）
sdbus_add_test(p2 tests/concurrency/test_p2.c "-fsanitize=address,undefined")
add_test(NAME p2_tsan
         COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/run_tsan.sh
                 ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR})

# P5：订阅与 poll（更新/周期、复制/作用域借用）。
sdbus_add_test(test_sub tests/unit/test_sub.c)
sdbus_add_test(test_sub_mt tests/concurrency/test_sub_mt.c)

# P3：观测接口（stats/validate/dump）+ 点名（白盒用例直连 internal）。
# ASan 默认带 LeakSanitizer = T11（泄漏干净）的常规验证通道。
sdbus_add_test(p3 tests/unit/test_p3.c "-fsanitize=address,undefined")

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
target_include_directories(p4 PRIVATE
    include ${CMAKE_CURRENT_BINARY_DIR}/generated ${GEN_SCHEMA_DIR}
    src/core src/platform)
target_link_libraries(p4 PRIVATE Threads::Threads)
target_compile_options(p4 PRIVATE -fsanitize=address,undefined)
target_link_options(p4 PRIVATE -fsanitize=address,undefined)
add_test(NAME p4 COMMAND p4)

# P4s：SDBUS_CFG_STATIC_SCHEMA=1 —— 同一份源码树在静态配置下整体编译
# （ABI 面完整 = 编译通过本身），ENOTSUP 契约 + 静态路径全功能。
# 体积/gc-sections 对比见 scripts/size_check.sh（非 ctest，构建形态不同）。
add_executable(p4s tests/unit/test_p4s.c
                    ${GEN_SCHEMA_DIR}/demo_schema.c ${SDBUS_SRC})
target_include_directories(p4s PRIVATE
    include ${CMAKE_CURRENT_BINARY_DIR}/generated ${GEN_SCHEMA_DIR}
    src/core src/platform)
target_compile_definitions(p4s PRIVATE SDBUS_CFG_STATIC_SCHEMA=1)
target_link_libraries(p4s PRIVATE Threads::Threads)
target_compile_options(p4s PRIVATE -fsanitize=address,undefined)
target_link_options(p4s PRIVATE -fsanitize=address,undefined)
add_test(NAME p4s COMMAND p4s)

# RTDB 原型（库能力演示，非库本体）：跨进程 mmap 数据面验证。
# 注意：rtdb_proto.c 自带 port 覆盖（共享段 bump 分配器），
# 编译时必须去掉 plat_default.c，否则符号冲突。
set(RTDB_PROTO_SRC ${SDBUS_SRC})
list(REMOVE_ITEM RTDB_PROTO_SRC src/platform/plat_default.c)
add_executable(rtdb_proto examples/rtdb_proto/rtdb_proto.c ${RTDB_PROTO_SRC})
target_include_directories(rtdb_proto PRIVATE
    include ${CMAKE_CURRENT_BINARY_DIR}/generated src/core src/platform)
target_link_libraries(rtdb_proto PRIVATE Threads::Threads)
add_test(NAME rtdb_proto COMMAND rtdb_proto)
add_test(NAME rtdb_crash COMMAND rtdb_proto crash)

# ---- 示例（spec 02 §11：单进程裸用）----
add_executable(sdbus_example examples/simple.c)
target_link_libraries(sdbus_example PRIVATE sdbus)
add_test(NAME example COMMAND sdbus_example)
