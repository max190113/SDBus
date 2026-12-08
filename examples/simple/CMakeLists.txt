cmake_minimum_required(VERSION 3.16)
project(sdbus_example_standalone C)

set(BUILD_TESTING OFF)
add_subdirectory(../.. sdbus EXCLUDE_FROM_ALL)

add_executable(sdbus_example simple.c)
target_link_libraries(sdbus_example PRIVATE sdbus)

# ---- ctest：退出码即通过判据，再钉住成功标记 ----
enable_testing()
add_test(NAME example COMMAND sdbus_example)
set_tests_properties(example PROPERTIES PASS_REGULAR_EXPRESSION "example: OK")
