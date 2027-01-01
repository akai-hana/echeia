# SPDX-License-Identifier: MPL-2.0
# Generate a single-header, single-source distribution of Echeia.
if(NOT DEFINED SOURCE_DIR OR NOT DEFINED OUTPUT_DIR)
    message(FATAL_ERROR "SOURCE_DIR and OUTPUT_DIR are required")
endif()
file(MAKE_DIRECTORY "${OUTPUT_DIR}")

function(_echeia_read_stripped path out_var)
    file(READ "${path}" _text)
    string(REGEX REPLACE "#[ \t]*include[ \t]+\"echeia[^\"]*\"" "" _text "${_text}")
    set(${out_var} "${_text}" PARENT_SCOPE)
endfunction()

set(_header "/* SPDX-License-Identifier: MPL-2.0 */\n")
string(APPEND _header
    "/* Amalgamated Echeia public API. Generated; do not edit. */\n")
foreach(_name
        include/echeia.h
        include/echeia_renderer.h
        include/echeia_offline.h
        include/echeia_backend.h
        include/echeia_simple.h)
    _echeia_read_stripped("${SOURCE_DIR}/${_name}" _part)
    string(APPEND _header "${_part}\n")
endforeach()
file(WRITE "${OUTPUT_DIR}/echeia.h" "${_header}")

set(_source "/* SPDX-License-Identifier: MPL-2.0 */\n")
string(APPEND _source
    "/* Amalgamated Echeia implementation. Generated; do not edit. */\n"
    "#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)\n"
    "#define _POSIX_C_SOURCE 200809L\n"
    "#endif\n"
    "#include \"echeia.h\"\n\n")
foreach(_name
        src/echeia_internal.h
        src/echeia_default_internal.h
        src/echeia.c
        src/echeia_simple.c
        src/echeia_offline.c
        src/echeia_alsa.c
        src/echeia_pipewire.c
        src/echeia_wasapi.c
        src/echeia_coreaudio.c
        src/echeia_mix.c
        src/echeia_default.c)
    _echeia_read_stripped("${SOURCE_DIR}/${_name}" _part)
    string(APPEND _source "${_part}\n")
endforeach()
file(WRITE "${OUTPUT_DIR}/echeia.c" "${_source}")
