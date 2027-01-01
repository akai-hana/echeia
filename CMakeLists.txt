# SPDX-License-Identifier: MPL-2.0
cmake_minimum_required(VERSION 3.16)

# include/echeia.h is the canonical version source.
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/include/echeia.h" ECHEIA_VERSION_HEADER)
foreach(_part MAJOR MINOR PATCH)
    string(REGEX MATCH
        "#define ECH_VERSION_${_part}[ \t]+([0-9]+)"
        _match "${ECHEIA_VERSION_HEADER}")
    if(NOT _match)
        message(FATAL_ERROR "Could not parse ECH_VERSION_${_part} from include/echeia.h")
    endif()
    set(ECHEIA_VERSION_${_part} "${CMAKE_MATCH_1}")
endforeach()
set(ECHEIA_VERSION
    "${ECHEIA_VERSION_MAJOR}.${ECHEIA_VERSION_MINOR}.${ECHEIA_VERSION_PATCH}")

project(echeia VERSION ${ECHEIA_VERSION} LANGUAGES C)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(ECHEIA_BUILD_TESTS_DEFAULT ON)
else()
    set(ECHEIA_BUILD_TESTS_DEFAULT OFF)
endif()
option(ECHEIA_BUILD_TESTS "Build Echeia tests" ${ECHEIA_BUILD_TESTS_DEFAULT})
option(ECHEIA_BUILD_EXAMPLES "Build Echeia examples" ${ECHEIA_BUILD_TESTS_DEFAULT})
option(ECHEIA_BUILD_BENCHMARKS "Build Echeia microbenchmarks" OFF)
option(ECHEIA_BUILD_AMALGAMATION
    "Generate and test the optional single-file distribution" OFF)
option(BUILD_SHARED_LIBS "Build Echeia as a shared library" OFF)
option(ECHEIA_ENABLE_DEFAULT_RENDERER
    "Build the built-in default renderer and voice API" ON)

set(ECHEIA_ENABLE_PIPEWIRE "AUTO" CACHE STRING
    "Enable the PipeWire backend on Linux: AUTO, ON, or OFF")
set_property(CACHE ECHEIA_ENABLE_PIPEWIRE PROPERTY STRINGS AUTO ON OFF)
set(ECHEIA_ENABLE_ALSA "AUTO" CACHE STRING
    "Enable the ALSA backend on Linux: AUTO, ON, or OFF")
set_property(CACHE ECHEIA_ENABLE_ALSA PROPERTY STRINGS AUTO ON OFF)

function(_echeia_normalize_backend_state var out)
    string(TOUPPER "${${var}}" _state)
    if(_state STREQUAL "" OR _state STREQUAL "AUTO")
        set(_normalized AUTO)
    elseif(_state MATCHES "^(ON|TRUE|YES|1)$")
        set(_normalized ON)
    elseif(_state MATCHES "^(OFF|FALSE|NO|0)$")
        set(_normalized OFF)
    else()
        message(FATAL_ERROR
            "${var} must be AUTO, ON, or OFF (got '${${var}}')")
    endif()
    set(${out} "${_normalized}" PARENT_SCOPE)
endfunction()

_echeia_normalize_backend_state(ECHEIA_ENABLE_PIPEWIRE ECHEIA_PIPEWIRE_STATE)
_echeia_normalize_backend_state(ECHEIA_ENABLE_ALSA ECHEIA_ALSA_STATE)

function(_echeia_detect_linux_backend
    option_var state_var module package label built_var)
    if(${state_var} STREQUAL "OFF")
        message(STATUS
            "Echeia: ${label} backend disabled by ${option_var}=OFF")
        return()
    endif()
    if(PkgConfig_FOUND)
        pkg_check_modules(${module} QUIET IMPORTED_TARGET ${package})
        if(${module}_FOUND)
            set(${built_var} ON PARENT_SCOPE)
            set(_requires "${ECHEIA_PC_REQUIRES_PRIVATE}")
            list(APPEND _requires ${package})
            set(ECHEIA_PC_REQUIRES_PRIVATE "${_requires}" PARENT_SCOPE)
        elseif(${state_var} STREQUAL "ON")
            message(FATAL_ERROR
                "${option_var}=ON but ${package} was not found")
        else()
            message(STATUS
                "Echeia: ${package} not found; ${label} backend disabled")
        endif()
    elseif(${state_var} STREQUAL "ON")
        message(FATAL_ERROR
            "${option_var}=ON but pkg-config was not found")
    else()
        message(STATUS
            "Echeia: pkg-config not found; ${label} backend disabled")
    endif()
endfunction()

set(ECHEIA_CORE_SOURCES
    src/echeia.c
    src/echeia_simple.c
    src/echeia_offline.c
)
if(ECHEIA_ENABLE_DEFAULT_RENDERER)
    list(APPEND ECHEIA_CORE_SOURCES
        src/echeia_mix.c
        src/echeia_default.c
    )
endif()
set(ECHEIA_BACKEND_SOURCES
    src/echeia_alsa.c
    src/echeia_pipewire.c
    src/echeia_wasapi.c
    src/echeia_coreaudio.c
)
set(ECHEIA_SOURCES ${ECHEIA_CORE_SOURCES} ${ECHEIA_BACKEND_SOURCES})

set(ECHEIA_PC_CFLAGS "")
if(NOT BUILD_SHARED_LIBS)
    string(APPEND ECHEIA_PC_CFLAGS " -DECH_STATIC=1")
endif()
if(NOT ECHEIA_ENABLE_DEFAULT_RENDERER)
    string(APPEND ECHEIA_PC_CFLAGS " -DECH_HAS_DEFAULT_RENDERER=0")
endif()
string(STRIP "${ECHEIA_PC_CFLAGS}" ECHEIA_PC_CFLAGS)

set(ECHEIA_PC_REQUIRES_PRIVATE "")
set(ECHEIA_PC_LIBS_PRIVATE "")
set(ECHEIA_CMAKE_DEPS "")
set(ECHEIA_BUILT_PIPEWIRE OFF)
set(ECHEIA_BUILT_ALSA OFF)
set(ECHEIA_BUILT_WASAPI OFF)
set(ECHEIA_BUILT_COREAUDIO OFF)

if(WIN32)
    set(ECHEIA_BUILT_WASAPI ON)
    set(ECHEIA_PC_LIBS_PRIVATE "-lole32 -loleaut32 -luuid")
elseif(APPLE)
    set(ECHEIA_BUILT_COREAUDIO ON)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
        find_package(Threads REQUIRED)
    endif()
    set(ECHEIA_PC_LIBS_PRIVATE
        "-framework AudioToolbox -framework CoreAudio -framework CoreFoundation")
    if(TARGET Threads::Threads)
        string(APPEND ECHEIA_CMAKE_DEPS "find_dependency(Threads)\n")
    endif()
else()
    find_package(Threads REQUIRED)
    set(ECHEIA_PC_LIBS_PRIVATE "-lm -lpthread")
    string(APPEND ECHEIA_CMAKE_DEPS "find_dependency(Threads)\n")

    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        if(NOT ECHEIA_PIPEWIRE_STATE STREQUAL "OFF" OR
           NOT ECHEIA_ALSA_STATE STREQUAL "OFF")
            find_package(PkgConfig QUIET)
        endif()

        _echeia_detect_linux_backend(
            ECHEIA_ENABLE_PIPEWIRE ECHEIA_PIPEWIRE_STATE
            PIPEWIRE libpipewire-0.3 PipeWire ECHEIA_BUILT_PIPEWIRE)
        _echeia_detect_linux_backend(
            ECHEIA_ENABLE_ALSA ECHEIA_ALSA_STATE
            ALSA alsa ALSA ECHEIA_BUILT_ALSA)

        if(ECHEIA_BUILT_PIPEWIRE OR ECHEIA_BUILT_ALSA)
            string(PREPEND ECHEIA_CMAKE_DEPS "find_dependency(PkgConfig)\n")
            if(ECHEIA_BUILT_PIPEWIRE)
                string(APPEND ECHEIA_CMAKE_DEPS
                    "pkg_check_modules(PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3)\n")
            endif()
            if(ECHEIA_BUILT_ALSA)
                string(APPEND ECHEIA_CMAKE_DEPS
                    "pkg_check_modules(ALSA REQUIRED IMPORTED_TARGET alsa)\n")
            endif()
        endif()
    else()
        if(ECHEIA_PIPEWIRE_STATE STREQUAL "ON" OR
           ECHEIA_ALSA_STATE STREQUAL "ON")
            message(FATAL_ERROR
                "PipeWire and ALSA backends are only supported on Linux")
        endif()
    endif()
endif()

function(_echeia_configure_library target)
    target_compile_features(${target} PUBLIC c_std_11)
    set_target_properties(${target} PROPERTIES
        C_STANDARD 11
        C_STANDARD_REQUIRED YES
        C_EXTENSIONS NO
        POSITION_INDEPENDENT_CODE ON
        C_VISIBILITY_PRESET hidden
    )
    if(BUILD_SHARED_LIBS)
        target_compile_definitions(${target} PRIVATE ECH_BUILDING_LIBRARY=1)
    else()
        target_compile_definitions(${target} PUBLIC ECH_STATIC=1)
    endif()
    target_include_directories(${target} PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    )
    if(ECHEIA_ENABLE_DEFAULT_RENDERER)
        target_compile_definitions(${target} PUBLIC ECH_HAS_DEFAULT_RENDERER=1)
    else()
        target_compile_definitions(${target} PUBLIC ECH_HAS_DEFAULT_RENDERER=0)
    endif()
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4)
        if(CMAKE_C_COMPILER_ID STREQUAL "MSVC")
            target_compile_options(${target} PRIVATE /experimental:c11atomics)
        endif()
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endfunction()

add_library(echeia ${ECHEIA_SOURCES})
add_library(echeia::echeia ALIAS echeia)
_echeia_configure_library(echeia)
if(BUILD_SHARED_LIBS AND ECHEIA_BUILD_TESTS)
    target_compile_definitions(echeia PRIVATE ECH_INTERNAL_VISIBLE=1)
endif()

add_library(echeia_core ${ECHEIA_CORE_SOURCES})
add_library(echeia::core ALIAS echeia_core)
_echeia_configure_library(echeia_core)
set_target_properties(echeia_core PROPERTIES
    OUTPUT_NAME echeia_core
    EXPORT_NAME core
)
if(UNIX)
    target_link_libraries(echeia_core PUBLIC m)
endif()
if(APPLE AND TARGET Threads::Threads)
    target_link_libraries(echeia_core PUBLIC Threads::Threads)
endif()

if(WIN32)
    target_compile_definitions(echeia PRIVATE ECHEIA_HAS_WASAPI=1)
    target_link_libraries(echeia PUBLIC ole32 oleaut32 uuid)
elseif(APPLE)
    target_compile_definitions(echeia PRIVATE ECHEIA_HAS_COREAUDIO=1)
    target_link_libraries(echeia PUBLIC
        "-framework AudioToolbox"
        "-framework CoreAudio"
        "-framework CoreFoundation"
    )
    if(TARGET Threads::Threads)
        target_link_libraries(echeia PUBLIC Threads::Threads)
    endif()
else()
    target_link_libraries(echeia PUBLIC Threads::Threads m)
    if(ECHEIA_BUILT_PIPEWIRE)
        target_compile_definitions(echeia PRIVATE ECHEIA_HAS_PIPEWIRE=1)
        target_link_libraries(echeia PUBLIC PkgConfig::PIPEWIRE)
    endif()
    if(ECHEIA_BUILT_ALSA)
        target_compile_definitions(echeia PRIVATE ECHEIA_HAS_ALSA=1)
        target_link_libraries(echeia PUBLIC PkgConfig::ALSA)
    endif()
endif()

if(WIN32)
    set(_echeia_pc_dir "${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_LIBDIR}/pkgconfig")
elseif(IS_ABSOLUTE "${CMAKE_INSTALL_LIBDIR}")
    set(_echeia_pc_dir "${CMAKE_INSTALL_LIBDIR}/pkgconfig")
else()
    set(_echeia_pc_dir "${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_LIBDIR}/pkgconfig")
endif()
file(RELATIVE_PATH ECHEIA_PC_PREFIX_REL "${_echeia_pc_dir}" "${CMAKE_INSTALL_PREFIX}")
string(REGEX REPLACE "/$" "" ECHEIA_PC_PREFIX_REL "${ECHEIA_PC_PREFIX_REL}")
set(ECHEIA_PC_PREFIX "\${pcfiledir}/${ECHEIA_PC_PREFIX_REL}")
if(IS_ABSOLUTE "${CMAKE_INSTALL_LIBDIR}")
    set(ECHEIA_PC_LIBDIR "${CMAKE_INSTALL_LIBDIR}")
else()
    set(ECHEIA_PC_LIBDIR "\${prefix}/${CMAKE_INSTALL_LIBDIR}")
endif()
if(IS_ABSOLUTE "${CMAKE_INSTALL_INCLUDEDIR}")
    set(ECHEIA_PC_INCLUDEDIR "${CMAKE_INSTALL_INCLUDEDIR}")
else()
    set(ECHEIA_PC_INCLUDEDIR "\${prefix}/${CMAKE_INSTALL_INCLUDEDIR}")
endif()
string(JOIN " " ECHEIA_PC_REQUIRES_PRIVATE_STRING
    ${ECHEIA_PC_REQUIRES_PRIVATE})
configure_file(echeia.pc.in echeia.pc @ONLY)

set(ECHEIA_CORE_PC_CFLAGS "${ECHEIA_PC_CFLAGS}")
if(UNIX)
    set(ECHEIA_CORE_PC_LIBS_PRIVATE "-lm")
else()
    set(ECHEIA_CORE_PC_LIBS_PRIVATE "")
endif()
configure_file(echeia_core.pc.in echeia_core.pc @ONLY)

set(ECHEIA_CMAKE_INSTALL_DIR "${CMAKE_INSTALL_LIBDIR}/cmake/echeia")
set(ECHEIA_CMAKE_CONFIG "${CMAKE_CURRENT_BINARY_DIR}/echeiaConfig.cmake")
set(ECHEIA_CMAKE_VERSION "${CMAKE_CURRENT_BINARY_DIR}/echeiaConfigVersion.cmake")
configure_package_config_file(
    cmake/echeiaConfig.cmake.in
    "${ECHEIA_CMAKE_CONFIG}"
    INSTALL_DESTINATION "${ECHEIA_CMAKE_INSTALL_DIR}"
)
if(PROJECT_VERSION_MAJOR EQUAL 0)
    set(ECHEIA_CMAKE_COMPATIBILITY SameMinorVersion)
else()
    set(ECHEIA_CMAKE_COMPATIBILITY SameMajorVersion)
endif()
write_basic_package_version_file(
    "${ECHEIA_CMAKE_VERSION}"
    VERSION "${PROJECT_VERSION}"
    COMPATIBILITY "${ECHEIA_CMAKE_COMPATIBILITY}"
)

install(TARGETS echeia echeia_core EXPORT echeiaTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(FILES
    include/echeia.h
    include/echeia_renderer.h
    include/echeia_offline.h
    include/echeia_backend.h
    include/echeia_simple.h
    include/echeia_all.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(FILES LICENSE README.md DESTINATION "${CMAKE_INSTALL_DOCDIR}")
install(FILES man/echeia.3 DESTINATION "${CMAKE_INSTALL_MANDIR}/man3")
install(EXPORT echeiaTargets
    FILE echeiaTargets.cmake
    NAMESPACE echeia::
    DESTINATION "${ECHEIA_CMAKE_INSTALL_DIR}"
)
install(FILES
    "${ECHEIA_CMAKE_CONFIG}"
    "${ECHEIA_CMAKE_VERSION}"
    DESTINATION "${ECHEIA_CMAKE_INSTALL_DIR}"
)
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/echeia.pc"
    "${CMAKE_CURRENT_BINARY_DIR}/echeia_core.pc"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/pkgconfig"
)

if(ECHEIA_BUILD_AMALGAMATION)
    set(ECHEIA_AMALGAMATION_DIR
        "${CMAKE_CURRENT_BINARY_DIR}/amalgamation")
    set(ECHEIA_AMALGAMATION_HEADER
        "${ECHEIA_AMALGAMATION_DIR}/echeia.h")
    set(ECHEIA_AMALGAMATION_SOURCE
        "${ECHEIA_AMALGAMATION_DIR}/echeia.c")
    add_custom_command(
        OUTPUT "${ECHEIA_AMALGAMATION_HEADER}" "${ECHEIA_AMALGAMATION_SOURCE}"
        COMMAND "${CMAKE_COMMAND}"
            "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DOUTPUT_DIR=${ECHEIA_AMALGAMATION_DIR}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/amalgamate.cmake"
        DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/cmake/amalgamate.cmake"
            include/echeia.h
            include/echeia_renderer.h
            include/echeia_offline.h
            include/echeia_backend.h
            include/echeia_simple.h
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
            src/echeia_default.c
        COMMENT "Generating amalgamated echeia.h and echeia.c"
        VERBATIM
    )
    add_custom_target(echeia_amalgamate
        DEPENDS "${ECHEIA_AMALGAMATION_HEADER}" "${ECHEIA_AMALGAMATION_SOURCE}")
    file(MAKE_DIRECTORY "${ECHEIA_AMALGAMATION_DIR}")
    add_library(echeia_amalgamated STATIC
        "${ECHEIA_AMALGAMATION_SOURCE}"
        "${ECHEIA_AMALGAMATION_HEADER}")
    add_dependencies(echeia_amalgamated echeia_amalgamate)
    target_include_directories(echeia_amalgamated PRIVATE
        "${ECHEIA_AMALGAMATION_DIR}")
    target_compile_features(echeia_amalgamated PUBLIC c_std_11)
    set_target_properties(echeia_amalgamated PROPERTIES
        C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
    if(BUILD_SHARED_LIBS)
        target_compile_definitions(echeia_amalgamated PRIVATE
            ECH_BUILDING_LIBRARY=1)
    else()
        target_compile_definitions(echeia_amalgamated PUBLIC ECH_STATIC=1)
    endif()
    if(ECHEIA_ENABLE_DEFAULT_RENDERER)
        target_compile_definitions(echeia_amalgamated PRIVATE
            ECH_HAS_DEFAULT_RENDERER=1)
    else()
        target_compile_definitions(echeia_amalgamated PRIVATE
            ECH_HAS_DEFAULT_RENDERER=0)
    endif()
    if(MSVC)
        target_compile_options(echeia_amalgamated PRIVATE /W4)
        if(CMAKE_C_COMPILER_ID STREQUAL "MSVC")
            target_compile_options(echeia_amalgamated PRIVATE
                /experimental:c11atomics)
        endif()
    else()
        target_compile_options(echeia_amalgamated PRIVATE
            -Wall -Wextra -Wpedantic)
    endif()
    if(WIN32)
        target_compile_definitions(echeia_amalgamated PRIVATE
            ECHEIA_HAS_WASAPI=1)
        target_link_libraries(echeia_amalgamated PUBLIC ole32 oleaut32 uuid)
    elseif(APPLE)
        target_compile_definitions(echeia_amalgamated PRIVATE
            ECHEIA_HAS_COREAUDIO=1)
        target_link_libraries(echeia_amalgamated PUBLIC
            "-framework AudioToolbox"
            "-framework CoreAudio"
            "-framework CoreFoundation")
    else()
        target_link_libraries(echeia_amalgamated PUBLIC m)
        if(ECHEIA_BUILT_PIPEWIRE)
            target_compile_definitions(echeia_amalgamated PRIVATE
                ECHEIA_HAS_PIPEWIRE=1)
            target_link_libraries(echeia_amalgamated PUBLIC
                PkgConfig::PIPEWIRE)
        endif()
        if(ECHEIA_BUILT_ALSA)
            target_compile_definitions(echeia_amalgamated PRIVATE
                ECHEIA_HAS_ALSA=1)
            target_link_libraries(echeia_amalgamated PUBLIC PkgConfig::ALSA)
        endif()
    endif()
    file(WRITE "${ECHEIA_AMALGAMATION_DIR}/smoke.c"
        "#include \"echeia.h\"\n"
        "int main(void) {\n"
        "    if (ech_has_default_renderer() != (ECH_TEST_DEFAULT_RENDERER))"
        " return 1;\n"
        "    return 0;\n"
        "}\n"
    )
    add_executable(echeia_amalgamation_smoke
        "${ECHEIA_AMALGAMATION_DIR}/smoke.c")
    add_dependencies(echeia_amalgamation_smoke echeia_amalgamate)
    target_include_directories(echeia_amalgamation_smoke PRIVATE
        "${ECHEIA_AMALGAMATION_DIR}")
    if(ECHEIA_ENABLE_DEFAULT_RENDERER)
        target_compile_definitions(echeia_amalgamation_smoke PRIVATE
            ECH_TEST_DEFAULT_RENDERER=1)
    else()
        target_compile_definitions(echeia_amalgamation_smoke PRIVATE
            ECH_TEST_DEFAULT_RENDERER=0)
    endif()
    target_link_libraries(echeia_amalgamation_smoke PRIVATE
        echeia_amalgamated)
endif()

if(ECHEIA_BUILD_EXAMPLES)
    add_executable(echeia_custom_renderer_example examples/custom_renderer.c)
    target_link_libraries(echeia_custom_renderer_example PRIVATE echeia)
    if(MSVC)
        target_compile_options(echeia_custom_renderer_example PRIVATE /W4)
    else()
        target_compile_options(echeia_custom_renderer_example PRIVATE
            -Wall -Wextra -Wpedantic)
    endif()
    if(ECHEIA_ENABLE_DEFAULT_RENDERER)
        add_executable(echeia_quickstart_example examples/quickstart.c)
        target_link_libraries(echeia_quickstart_example PRIVATE echeia)
        if(MSVC)
            target_compile_options(echeia_quickstart_example PRIVATE /W4)
        else()
            target_compile_options(echeia_quickstart_example PRIVATE
                -Wall -Wextra -Wpedantic)
        endif()
    endif()
endif()

if(ECHEIA_BUILD_BENCHMARKS)
    add_executable(echeia_bench benchmarks/bench_echeia.c)
    target_link_libraries(echeia_bench PRIVATE echeia)
    if(MSVC)
        target_compile_options(echeia_bench PRIVATE /W4)
    else()
        target_compile_options(echeia_bench PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()

if(ECHEIA_BUILD_TESTS)
    enable_testing()
    add_executable(test_echeia tests/test_echeia.c)
    target_include_directories(test_echeia PRIVATE src)
    target_link_libraries(test_echeia PRIVATE echeia)
    if(MSVC)
        target_compile_options(test_echeia PRIVATE /W4)
        if(CMAKE_C_COMPILER_ID STREQUAL "MSVC")
            target_compile_options(test_echeia PRIVATE /experimental:c11atomics)
        endif()
    else()
        target_compile_options(test_echeia PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    if(ECHEIA_BUILT_PIPEWIRE)
        target_compile_definitions(test_echeia PRIVATE ECHEIA_HAS_PIPEWIRE=1)
    endif()
    if(ECHEIA_BUILT_ALSA)
        target_compile_definitions(test_echeia PRIVATE ECHEIA_HAS_ALSA=1)
    endif()
    if(ECHEIA_BUILT_WASAPI)
        target_compile_definitions(test_echeia PRIVATE ECHEIA_HAS_WASAPI=1)
    endif()
    if(ECHEIA_BUILT_COREAUDIO)
        target_compile_definitions(test_echeia PRIVATE ECHEIA_HAS_COREAUDIO=1)
    endif()
    if(UNIX AND NOT APPLE AND CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_definitions(test_echeia PRIVATE ECH_TEST_LINK_WRAP=1)
        target_link_options(test_echeia PRIVATE
            "-Wl,--wrap=malloc"
            "-Wl,--wrap=calloc"
            "-Wl,--wrap=realloc"
            "-Wl,--wrap=free"
            "-Wl,--wrap=posix_memalign"
        )
    endif()
    add_test(NAME test_echeia COMMAND test_echeia)
    if(TARGET echeia_custom_renderer_example)
        add_test(NAME custom_renderer_example
            COMMAND echeia_custom_renderer_example)
    endif()
    if(TARGET echeia_quickstart_example)
        add_test(NAME quickstart_example
            COMMAND echeia_quickstart_example)
    endif()
    add_test(NAME version_consistency
        COMMAND "${CMAKE_COMMAND}"
            "-DEXPECTED_VERSION=${PROJECT_VERSION}"
            "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_version.cmake"
    )
    add_test(NAME doc_symbols
        COMMAND "${CMAKE_COMMAND}"
            "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_docs.cmake"
    )
    add_test(NAME build_inventory_sync
        COMMAND "${CMAKE_COMMAND}"
            "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_build_sync.cmake"
    )
    if(TARGET echeia_amalgamation_smoke)
        add_test(NAME amalgamation_smoke
            COMMAND echeia_amalgamation_smoke)
    endif()
    add_test(NAME header_self_containment
        COMMAND "${CMAKE_COMMAND}"
            "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DCOMPILER=${CMAKE_C_COMPILER}"
            "-DCOMPILER_ID=${CMAKE_C_COMPILER_ID}"
            "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/header-check"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_headers.cmake"
    )
    find_program(MANDOC_EXECUTABLE mandoc)
    if(MANDOC_EXECUTABLE)
        add_test(NAME manpage_lint
            COMMAND "${MANDOC_EXECUTABLE}" -Tlint -Werror
                "${CMAKE_CURRENT_SOURCE_DIR}/man/echeia.3"
        )
    endif()
endif()
