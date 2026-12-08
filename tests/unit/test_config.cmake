set(PROBE_DIR "${BIN}/config-test")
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
        COMMAND python3 "${SRC}/tools/gen_binding.py" "${PROBE_DIR}/schema.json"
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
file(REMOVE_RECURSE "${PROBE_DIR}")
