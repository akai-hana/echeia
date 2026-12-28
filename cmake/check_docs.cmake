# SPDX-License-Identifier: MPL-2.0
# Check that normative docs avoid project-lineage wording and that every
# public identifier in include/*.h is documented in the manpage.
if(NOT DEFINED SOURCE_DIR)
    message(FATAL_ERROR "SOURCE_DIR is required")
endif()

file(READ "${SOURCE_DIR}/README.md" _readme)
file(READ "${SOURCE_DIR}/man/echeia.3" _manpage)
string(TOLOWER "${_readme}" _readme_lower)
string(TOLOWER "${_manpage}" _man_lower)
string(REGEX MATCH "opengl|polychroma|raylib|steam|review|legacy" _bad_readme
    "${_readme_lower}")
string(REGEX MATCH "opengl|polychroma|raylib|steam|review|legacy" _bad_man
    "${_man_lower}")
if(_bad_readme OR _bad_man)
    message(FATAL_ERROR
        "Banned project-lineage wording found in README.md or man/echeia.3")
endif()

file(GLOB _headers "${SOURCE_DIR}/include/*.h")
file(GLOB _sources "${SOURCE_DIR}/src/*.c" "${SOURCE_DIR}/src/*.h")
foreach(_file ${_headers} ${_sources})
    file(READ "${_file}" _text)
    string(TOLOWER "${_text}" _lower)
    string(REGEX MATCH "opengl|polychroma|raylib|steam|review|legacy"
        _bad "${_lower}")
    if(_bad)
        message(FATAL_ERROR "${_file} contains banned wording '${_bad}'")
    endif()
endforeach()

set(_public_tokens "")
foreach(_header ${_headers})
    file(READ "${_header}" _text)
    string(REGEX MATCHALL "ech_[A-Za-z0-9_]+|ECH_[A-Za-z0-9_]+|ECHEIA_HAS_DEFAULT_RENDERER"
        _matches "${_text}")
    list(APPEND _public_tokens ${_matches})
endforeach()
list(REMOVE_DUPLICATES _public_tokens)

set(_missing "")
foreach(_token ${_public_tokens})
    if(_token MATCHES "_H$" OR _token MATCHES "_$")
        continue()
    endif()
    string(REGEX MATCH "(^|[^A-Za-z0-9_])${_token}([^A-Za-z0-9_]|$)"
        _hit "${_manpage}")
    if(NOT _hit)
        list(APPEND _missing ${_token})
    endif()
endforeach()
if(_missing)
    list(SORT _missing)
    message(FATAL_ERROR
        "Public identifiers missing from man/echeia.3: ${_missing}")
endif()

list(LENGTH _public_tokens _count)
message(STATUS "Documentation check passed (${_count} public identifiers)")
