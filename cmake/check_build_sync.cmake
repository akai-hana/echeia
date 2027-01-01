# SPDX-License-Identifier: MPL-2.0
# Keep CMake and Zig source/header inventories in sync.
if(NOT DEFINED SOURCE_DIR)
    message(FATAL_ERROR "SOURCE_DIR is required")
endif()
file(READ "${SOURCE_DIR}/CMakeLists.txt" _cmake)
file(READ "${SOURCE_DIR}/build.zig" _zig)

function(_echeia_inventory text pattern out_var)
    string(REGEX MATCHALL "${pattern}" _matches "${text}")
    list(REMOVE_DUPLICATES _matches)
    list(SORT _matches)
    set(${out_var} "${_matches}" PARENT_SCOPE)
endfunction()

_echeia_inventory("${_cmake}" "src/echeia_[a-z_]+\\.c" _cmake_sources)
_echeia_inventory("${_zig}" "src/echeia_[a-z_]+\\.c" _zig_sources)
if(NOT _cmake_sources STREQUAL _zig_sources)
    message(FATAL_ERROR
        "Source inventories differ.\nCMake: ${_cmake_sources}\nZig: ${_zig_sources}")
endif()

_echeia_inventory("${_cmake}" "include/echeia[a-z_]*\\.h" _cmake_headers)
_echeia_inventory("${_zig}" "include/echeia[a-z_]*\\.h" _zig_headers)
if(NOT _cmake_headers STREQUAL _zig_headers)
    message(FATAL_ERROR
        "Header inventories differ.\nCMake: ${_cmake_headers}\nZig: ${_zig_headers}")
endif()
