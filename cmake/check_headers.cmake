# SPDX-License-Identifier: MPL-2.0
# Compile standalone public headers and both include orders.
if(NOT DEFINED SOURCE_DIR OR NOT DEFINED COMPILER)
    message(FATAL_ERROR "SOURCE_DIR and COMPILER are required")
endif()
if(NOT DEFINED WORK_DIR)
    set(WORK_DIR "${SOURCE_DIR}/build-header-check")
endif()
file(MAKE_DIRECTORY "${WORK_DIR}")

set(_cases
    "standalone_echeia.h|#include <echeia.h>\n"
    "standalone_echeia_renderer.h|#include <echeia_renderer.h>\n"
    "standalone_echeia_offline.h|#include <echeia_offline.h>\n"
    "standalone_echeia_backend.h|#include <echeia_backend.h>\n"
    "standalone_echeia_all.h|#include <echeia_all.h>\n"
    "order_echeia_then_renderer|#include <echeia.h>\n#include <echeia_renderer.h>\n"
    "order_renderer_then_echeia|#include <echeia_renderer.h>\n#include <echeia.h>\n"
)

set(_is_msvc OFF)
if(DEFINED COMPILER_ID AND COMPILER_ID STREQUAL "MSVC")
    set(_is_msvc ON)
endif()

foreach(_case ${_cases})
    string(REPLACE "|" ";" _parts "${_case}")
    list(GET _parts 0 _name)
    list(GET _parts 1 _include)
    set(_src "${WORK_DIR}/${_name}.c")
    set(_obj "${WORK_DIR}/${_name}.obj")
    file(WRITE "${_src}" "${_include}int main(void) { return 0; }\n")
    if(_is_msvc)
        set(_args /nologo /W4 /WX "/I${SOURCE_DIR}/include" /c "${_src}"
            "/Fo${_obj}")
        foreach(_inc IN LISTS COMPILER_INCLUDE_DIRS)
            if(NOT _inc STREQUAL "")
                list(APPEND _args "/I${_inc}")
            endif()
        endforeach()
    else()
        set(_args -std=c11 -Wall -Wextra -Wpedantic -Werror
            "-I${SOURCE_DIR}/include" -c "${_src}" -o "${_obj}")
    endif()
    execute_process(COMMAND "${COMPILER}" ${_args}
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "Header check '${_name}' failed:\n${_out}\n${_err}")
    endif()
endforeach()
message(STATUS "Public header self-containment checks passed")
