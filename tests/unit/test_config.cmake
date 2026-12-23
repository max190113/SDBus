set(PROBE_DIR "${BIN}/config-test")
set(GEN "${SRC}/tools/gen_binding.py")
file(MAKE_DIRECTORY "${PROBE_DIR}")
file(WRITE "${PROBE_DIR}/probe.c" "#include <sdbus/sdbus_ext.h>\nint main(void) { return 0; }\n")
file(WRITE "${PROBE_DIR}/custom.h" "#define SDBUS_MAX_DOMAINS 7\n#define SDBUS_CFG_STATIC_SCHEMA 1\n")

function(check_config NAME EXPECT_ERROR)
    execute_process(
        COMMAND "${CC}" -std=gnu99 -pedantic-errors -fsyntax-only
            "-I${SRC}/include" "-I${BIN}/generated" "-I${PROBE_DIR}"
            ${ARGN} "${PROBE_DIR}/probe.c"
        RESULT_VARIABLE STATUS OUTPUT_VARIABLE OUTPUT ERROR_VARIABLE ERROR)
    if (EXPECT_ERROR)
        if (STATUS EQUAL 0 OR NOT ERROR MATCHES "differs from the library build")
            message(FATAL_ERROR "${NAME}: expected a configuration mismatch\n${OUTPUT}${ERROR}")
        endif()
    elseif (NOT STATUS EQUAL 0)
        message(FATAL_ERROR "${NAME}: ${OUTPUT}${ERROR}")
    endif()
endfunction()

check_config(source_only FALSE)
check_config(custom_header FALSE "-DSDBUS_CONFIG_HEADER=\"custom.h\"")
set(BUILD_HEADER "-DSDBUS_CONFIG_HEADER=\"sdbus/sdbus_build_cfg.h\"")
check_config(cmake_header FALSE "${BUILD_HEADER}")
foreach(SETTING IN ITEMS SDBUS_NAME_MAX SDBUS_MAX_DOMAINS SDBUS_POOL_N)
    check_config("${SETTING}" TRUE "${BUILD_HEADER}" "-D${SETTING}=0")
endforeach()
check_config(static_schema TRUE -DSDBUS_BUILD_STATIC_SCHEMA=1 -DSDBUS_CFG_STATIC_SCHEMA=0)

string(REPEAT "a" 40 LONG_NAME)
file(WRITE "${PROBE_DIR}/schema.json"
    "{\"schema\":\"limits\",\"domains\":[{\"name\":\"${LONG_NAME}\",\"points\":[{\"name\":\"p\",\"type\":\"U16\"}]}]}\n")
function(check_generator EXPECT_ERROR)
    execute_process(
        COMMAND "${PYTHON}" "${GEN}" "${PROBE_DIR}/schema.json"
            -o "${PROBE_DIR}" ${ARGN}
        RESULT_VARIABLE STATUS OUTPUT_VARIABLE OUTPUT ERROR_VARIABLE ERROR)
    if (EXPECT_ERROR)
        if (STATUS EQUAL 0 OR NOT ERROR MATCHES "gen_binding: error:")
            message(FATAL_ERROR "generator accepted an oversized name\n${OUTPUT}${ERROR}")
        endif()
    elseif (NOT STATUS EQUAL 0)
        message(FATAL_ERROR "generator: ${OUTPUT}${ERROR}")
    endif()
endfunction()
check_generator(TRUE)
check_generator(FALSE --name-max 64)
execute_process(
    COMMAND "${CC}" -std=gnu99 -pedantic-errors -fsyntax-only
        "-I${SRC}/include" -DSDBUS_NAME_MAX=64 "${PROBE_DIR}/limits_schema.c"
    RESULT_VARIABLE STATUS OUTPUT_VARIABLE OUTPUT ERROR_VARIABLE ERROR)
if (NOT STATUS EQUAL 0)
    message(FATAL_ERROR "custom-limit schema did not compile\n${OUTPUT}${ERROR}")
endif()
string(REPEAT "\\u4e2d" 11 LONG_NAME)
file(WRITE "${PROBE_DIR}/schema.json"
    "{\"schema\":\"limits\",\"domains\":[{\"name\":\"${LONG_NAME}\",\"points\":[{\"name\":\"p\",\"type\":\"U16\"}]}]}\n")
check_generator(TRUE)

function(check_bad_schema INPUT EXPECT_ERROR)
    file(WRITE "${PROBE_DIR}/invalid.json" "${INPUT}")
    execute_process(
        COMMAND "${PYTHON}" "${GEN}" "${PROBE_DIR}/invalid.json"
            --name invalid -o "${PROBE_DIR}"
        RESULT_VARIABLE STATUS OUTPUT_VARIABLE OUTPUT ERROR_VARIABLE ERROR)
    string(FIND "${ERROR}" "${EXPECT_ERROR}" FOUND)
    if (STATUS EQUAL 0 OR FOUND EQUAL -1 OR
        EXISTS "${PROBE_DIR}/invalid_schema.c" OR EXISTS "${PROBE_DIR}/invalid_schema.h")
        message(FATAL_ERROR "expected invalid schema diagnostic '${EXPECT_ERROR}' and no output files\n${OUTPUT}${ERROR}")
    endif()
endfunction()
check_bad_schema([=[{"domains":[]}]=] ":$.domains:")
check_bad_schema([=[{"domains":[{"name":"a","points":{}}]}]=] ":$.domains[0].points:")
check_bad_schema([=[{"domains":[{"name":"a","points":[{"name":"p","type":"I64"}]}]}]=]
    ":$.domains[0].points[0].type:")
check_bad_schema([=[{"version":1.0,"domains":[{"name":"a","points":[{"name":"p","type":"U16"}]}]}]=]
    "version")

file(WRITE "${PROBE_DIR}/collision.json" [=[
{
    "schema": "collision_test",
    "domains": [
        {"name": "dom", "points": [{"name": "p", "type": "U16"}]},
        {"name": "value_bytes", "points": [{"name": "p", "type": "U16"}]},
        {"name": "domain_id", "points": [{"name": "p", "type": "U16"}]},
        {"name": "p_idx", "points": [{"name": "p", "type": "U16"}]}
    ]
}
]=])
execute_process(
    COMMAND "${PYTHON}" "${GEN}" "${PROBE_DIR}/collision.json"
        -o "${PROBE_DIR}"
    RESULT_VARIABLE STATUS OUTPUT_VARIABLE OUTPUT ERROR_VARIABLE ERROR)
if (NOT STATUS EQUAL 0)
    message(FATAL_ERROR "symbol-collision schema generation failed\n${OUTPUT}${ERROR}")
endif()
file(WRITE "${PROBE_DIR}/collision.c"
    "#include \"collision_test_schema.h\"\n"
    "typedef char domain_ids_are_distinct[\n"
    "    COLLISION_TEST_DOM_DOMAIN_ID == 0 &&\n"
    "    COLLISION_TEST_VALUE_BYTES_DOMAIN_ID == 1 &&\n"
    "    COLLISION_TEST_DOMAIN_ID_DOMAIN_ID == 2 &&\n"
    "    COLLISION_TEST_P_IDX_DOMAIN_ID == 3 ? 1 : -1];\n"
    "typedef char message_and_point_constants_are_distinct[\n"
    "    COLLISION_TEST_DOM_VALUE_BYTES == 2 &&\n"
    "    COLLISION_TEST_DOMAIN_ID_VALUE_BYTES == 2 &&\n"
    "    COLLISION_TEST_DOMAIN_ID_P_IDX == 0 ? 1 : -1];\n"
    "int main(void) { return 0; }\n")
execute_process(
    COMMAND "${CC}" -std=gnu99 -pedantic-errors -fsyntax-only
        "-I${SRC}/include" "-I${PROBE_DIR}" "${PROBE_DIR}/collision.c"
    RESULT_VARIABLE STATUS OUTPUT_VARIABLE OUTPUT ERROR_VARIABLE ERROR)
if (NOT STATUS EQUAL 0)
    message(FATAL_ERROR "generated domain and message symbols collide\n${OUTPUT}${ERROR}")
endif()

file(WRITE "${PROBE_DIR}/collision.json" [=[
{
    "schema": "symbol_test",
    "domains": [
        {"name": "check_pack", "points": [{"name": "p", "type": "U16"}]},
        {"name": "pack_msg_t", "points": [{"name": "p", "type": "U16"}]}
    ]
}
]=])
execute_process(
    COMMAND "${PYTHON}" "${GEN}" "${PROBE_DIR}/collision.json"
        -o "${PROBE_DIR}"
    RESULT_VARIABLE STATUS OUTPUT_VARIABLE OUTPUT ERROR_VARIABLE ERROR)
if (STATUS EQUAL 0 OR NOT ERROR MATCHES "gen_binding: error:.*symbol_test_check_pack_msg_t" OR
    EXISTS "${PROBE_DIR}/symbol_test_schema.h" OR EXISTS "${PROBE_DIR}/symbol_test_schema.c")
    message(FATAL_ERROR "expected the generator to reject a typedef/function collision before writing\n${OUTPUT}${ERROR}")
endif()

set(OLD "${PROBE_DIR}/old.json")
set(NEW "${PROBE_DIR}/new.json")
set(P "{\"name\":\"p\",\"type\":\"U16\"}")
set(Q "{\"name\":\"q\",\"type\":\"U32\"}")
function(write_schema PATH VERSION POINTS)
    file(WRITE "${PATH}"
        "{\"schema\":\"diff_test\",\"version\":${VERSION},\"domains\":[{\"name\":\"a\",\"points\":[${POINTS}]}]}\n")
endfunction()
function(check_diff EXPECT_RESULT EXPECT_FAILURE)
    execute_process(COMMAND "${PYTHON}" "${GEN}" "${OLD}" --diff "${NEW}"
        RESULT_VARIABLE STATUS OUTPUT_VARIABLE OUTPUT ERROR_VARIABLE ERROR
        OUTPUT_STRIP_TRAILING_WHITESPACE)
    if (NOT OUTPUT STREQUAL EXPECT_RESULT OR
        (EXPECT_FAILURE AND STATUS EQUAL 0) OR
        (NOT EXPECT_FAILURE AND NOT STATUS EQUAL 0))
        message(FATAL_ERROR "schema diff: expected ${EXPECT_RESULT}, failure=${EXPECT_FAILURE}; got ${STATUS}: ${OUTPUT} ${ERROR}")
    endif()
endfunction()
function(read_id OUTPUT PATH)
    execute_process(COMMAND "${PYTHON}" "${GEN}" "${PATH}" -o "${PROBE_DIR}" ${ARGN}
        RESULT_VARIABLE STATUS ERROR_VARIABLE ERROR OUTPUT_QUIET)
    if (NOT STATUS EQUAL 0)
        message(FATAL_ERROR "schema ID generation failed: ${ERROR}")
    endif()
    file(STRINGS "${PROBE_DIR}/diff_test_schema.h" ID REGEX "^#define DIFF_TEST_SCHEMA_ID ")
    if (NOT ID MATCHES "^#define DIFF_TEST_SCHEMA_ID \"[0-9a-f]+\"$")
        message(FATAL_ERROR "missing schema ID: ${ID}")
    endif()
    set("${OUTPUT}" "${ID}" PARENT_SCOPE)
endfunction()
write_schema("${OLD}" 1 "${P}")
write_schema("${NEW}" 1 "${P},${Q}")
check_diff(additive FALSE)
read_id(OLD_ID "${OLD}")
read_id(NEW_ID "${NEW}")
file(READ "${PROBE_DIR}/diff_test_schema.h" CAST_HEADER)
read_id(FUNC_ID "${NEW}" --unpack func)
file(READ "${PROBE_DIR}/diff_test_schema.h" FUNC_HEADER)
if (OLD_ID STREQUAL NEW_ID OR NOT NEW_ID STREQUAL FUNC_ID OR
    CAST_HEADER MATCHES "diff_test_unpack_a" OR NOT FUNC_HEADER MATCHES "diff_test_unpack_a")
    message(FATAL_ERROR "schema ID or unpack mode does not match the point table")
endif()
write_schema("${NEW}" 1 "${Q},${P}")
check_diff(breaking TRUE)
write_schema("${NEW}" 2 "${Q},${P}")
check_diff(breaking FALSE)
write_schema("${OLD}" 1 "${P},${Q}")
write_schema("${NEW}" 1 "${Q},${P}")
check_diff(breaking TRUE)
write_schema("${NEW}" 1 "${P}")
check_diff(breaking TRUE)
write_schema("${NEW}" 1 "${P},{\"name\":\"q\",\"type\":\"U16\"}")
check_diff(breaking TRUE)
write_schema("${NEW}" 1 "${P},{\"name\":\"renamed\",\"type\":\"U32\"}")
check_diff(breaking TRUE)
write_schema("${NEW}" 1 "${P},${Q}")
check_diff(unchanged FALSE)
file(REMOVE_RECURSE "${PROBE_DIR}")
