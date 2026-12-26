# SPDX-License-Identifier: MPL-2.0
# Keep include/echeia.h, build.zig.zon, tests, README.md, and man/echeia.3 in
# sync.
if(NOT DEFINED EXPECTED_VERSION OR NOT DEFINED SOURCE_DIR)
    message(FATAL_ERROR "EXPECTED_VERSION and SOURCE_DIR are required")
endif()

file(READ "${SOURCE_DIR}/include/echeia.h" _header)
foreach(_part MAJOR MINOR PATCH)
    string(REGEX MATCH "#define ECH_VERSION_${_part}[ \t]+([0-9]+)" _m "${_header}")
    if(NOT _m)
        message(FATAL_ERROR "Missing ECH_VERSION_${_part} in include/echeia.h")
    endif()
    set(_h_${_part} "${CMAKE_MATCH_1}")
endforeach()
set(_header_version "${_h_MAJOR}.${_h_MINOR}.${_h_PATCH}")
if(NOT _header_version STREQUAL EXPECTED_VERSION)
    message(FATAL_ERROR
        "Header version ${_header_version} does not match project version ${EXPECTED_VERSION}")
endif()

file(READ "${SOURCE_DIR}/build.zig.zon" _zon)
if(NOT _zon MATCHES "\\.version[ \t]*=[ \t]*\"([^\"]+)\"")
    message(FATAL_ERROR "Missing .version in build.zig.zon")
endif()
if(NOT CMAKE_MATCH_1 STREQUAL EXPECTED_VERSION)
    message(FATAL_ERROR
        "build.zig.zon version ${CMAKE_MATCH_1} does not match ${EXPECTED_VERSION}")
endif()

file(READ "${SOURCE_DIR}/tests/echeia_zig_test.zig" _zig_test)
if(NOT _zig_test MATCHES "expectEqualStrings\\(\"([0-9]+\\.[0-9]+\\.[0-9]+)\", echeia\\.version_string\\)")
    message(FATAL_ERROR "Missing version expectation in tests/echeia_zig_test.zig")
endif()
if(NOT CMAKE_MATCH_1 STREQUAL EXPECTED_VERSION)
    message(FATAL_ERROR
        "tests/echeia_zig_test.zig version ${CMAKE_MATCH_1} does not match ${EXPECTED_VERSION}")
endif()

file(READ "${SOURCE_DIR}/README.md" _readme)
string(FIND "${_readme}" "Current release: ${EXPECTED_VERSION}" _readme_version_pos)
if(_readme_version_pos EQUAL -1)
    message(FATAL_ERROR "README.md is missing the current release version")
endif()

file(READ "${SOURCE_DIR}/man/echeia.3" _manpage)
string(FIND "${_manpage}" "Echeia ${EXPECTED_VERSION}" _manpage_version_pos)
if(_manpage_version_pos EQUAL -1)
    message(FATAL_ERROR "man/echeia.3 is missing version ${EXPECTED_VERSION}")
endif()

message(STATUS "Echeia version ${EXPECTED_VERSION} is consistent")
