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
    "standalone_echeia_simple.h|#include <echeia_simple.h>\n"
    "standalone_echeia_all.h|#include <echeia_all.h>\n"
    "order_echeia_then_renderer|#include <echeia.h>\n#include <echeia_renderer.h>\n"
    "order_renderer_then_echeia|#include <echeia_renderer.h>\n#include <echeia.h>\n"
)

set(_is_msvc OFF)
if(DEFINED COMPILER_ID AND COMPILER_ID STREQUAL "MSVC")
    set(_is_msvc ON)
endif()

if(_is_msvc)
    # Invoking cl.exe directly does not inherit the Visual Studio include
    # environment, so compile through a generated CMake build instead.
    set(_proj_dir "${WORK_DIR}/msvc-project")
    file(MAKE_DIRECTORY "${_proj_dir}")
    set(_target_names "")
    foreach(_case ${_cases})
        string(REPLACE "|" ";" _parts "${_case}")
        list(GET _parts 0 _name)
        list(GET _parts 1 _include)
        string(REPLACE "." "_" _target "${_name}")
        file(WRITE "${_proj_dir}/${_target}.c"
            "${_include}int main(void) { return 0; }\n")
        list(APPEND _target_names "${_target}")
    endforeach()
    file(WRITE "${_proj_dir}/CMakeLists.txt"
"cmake_minimum_required(VERSION 3.16)
project(echeia_header_check LANGUAGES C)
if(MSVC)
    set(_check_opts /W4 /WX)
else()
    set(_check_opts -Wall -Wextra -Wpedantic -Werror)
endif()
foreach(_name IN ITEMS ${_target_names})
    add_library(\${_name} OBJECT \"\${_name}.c\")
    target_include_directories(\${_name} PRIVATE \"\${SOURCE_DIR}/include\")
    target_compile_options(\${_name} PRIVATE \${_check_opts})
    set_property(TARGET \${_name} PROPERTY C_STANDARD 11)
    set_property(TARGET \${_name} PROPERTY C_STANDARD_REQUIRED ON)
    set_property(TARGET \${_name} PROPERTY C_EXTENSIONS OFF)
endforeach()
")
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -S "${_proj_dir}" -B "${_proj_dir}/build"
            "-DCMAKE_C_COMPILER=${COMPILER}"
            "-DSOURCE_DIR=${SOURCE_DIR}"
            "-DCMAKE_BUILD_TYPE=Debug"
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR
            "Configuring MSVC header checks failed:\n${_out}\n${_err}")
    endif()
    execute_process(
        COMMAND "${CMAKE_COMMAND}" --build "${_proj_dir}/build"
            --config Debug
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR
            "MSVC header self-containment checks failed:\n${_out}\n${_err}")
    endif()
else()
    foreach(_case ${_cases})
        string(REPLACE "|" ";" _parts "${_case}")
        list(GET _parts 0 _name)
        list(GET _parts 1 _include)
        set(_src "${WORK_DIR}/${_name}.c")
        set(_obj "${WORK_DIR}/${_name}.obj")
        file(WRITE "${_src}" "${_include}int main(void) { return 0; }\n")
        set(_args -std=c11 -Wall -Wextra -Wpedantic -Werror
            "-I${SOURCE_DIR}/include" -c "${_src}" -o "${_obj}")
        execute_process(COMMAND "${COMPILER}" ${_args}
            RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
        if(NOT _rc EQUAL 0)
            message(FATAL_ERROR
                "Header check '${_name}' failed:\n${_out}\n${_err}")
        endif()
    endforeach()
endif()
message(STATUS "Public header self-containment checks passed")
