cmake_minimum_required(VERSION 3.16)
project(echeia VERSION 0.1.0 LANGUAGES C)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(ECHEIA_BUILD_TESTS_DEFAULT ON)
else()
    set(ECHEIA_BUILD_TESTS_DEFAULT OFF)
endif()
option(ECHEIA_BUILD_TESTS "Build Echeia tests" ${ECHEIA_BUILD_TESTS_DEFAULT})

set(ECHEIA_SOURCES
    src/echeia.c
    src/echeia_mix.c
    src/echeia_offline.c
)

set(ECHEIA_PC_LIBS "")
set(ECHEIA_CMAKE_DEPS "")
set(ECHEIA_BUILT_PIPEWIRE OFF)
set(ECHEIA_BUILT_ALSA OFF)
set(ECHEIA_BUILT_WASAPI OFF)
set(ECHEIA_BUILT_COREAUDIO OFF)

if(WIN32)
    list(APPEND ECHEIA_SOURCES src/echeia_wasapi.c)
    set(ECHEIA_BUILT_WASAPI ON)
    set(ECHEIA_PC_LIBS "-lole32 -loleaut32 -luuid")
    set(ECHEIA_CMAKE_DEPS "find_dependency(Threads)\n")
elseif(APPLE)
    list(APPEND ECHEIA_SOURCES src/echeia_coreaudio.c)
    set(ECHEIA_BUILT_COREAUDIO ON)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
        find_package(Threads REQUIRED)
    endif()
    set(ECHEIA_PC_LIBS
        "-framework AudioToolbox -framework CoreAudio -framework CoreFoundation")
    if(TARGET Threads::Threads)
        string(APPEND ECHEIA_CMAKE_DEPS "find_dependency(Threads)\n")
    endif()
else()
    find_package(Threads REQUIRED)
    set(ECHEIA_PC_LIBS "-lm -lpthread")
    string(APPEND ECHEIA_CMAKE_DEPS "find_dependency(Threads)\n")

    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        find_package(PkgConfig QUIET)
        if(PkgConfig_FOUND)
            pkg_check_modules(PIPEWIRE QUIET IMPORTED_TARGET libpipewire-0.3)
            if(PIPEWIRE_FOUND)
                list(APPEND ECHEIA_SOURCES src/echeia_pipewire.c)
                set(ECHEIA_BUILT_PIPEWIRE ON)
                set(ECHEIA_PC_LIBS "${ECHEIA_PC_LIBS} -lpipewire-0.3")
                string(APPEND ECHEIA_CMAKE_DEPS
                    "find_dependency(PkgConfig)\n"
                    "pkg_check_modules(PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3)\n"
                )
            else()
                message(STATUS "Echeia: libpipewire-0.3 not found; PipeWire backend disabled")
            endif()

            pkg_check_modules(ALSA QUIET IMPORTED_TARGET alsa)
            if(ALSA_FOUND)
                list(APPEND ECHEIA_SOURCES src/echeia_alsa.c)
                set(ECHEIA_BUILT_ALSA ON)
                set(ECHEIA_PC_LIBS "${ECHEIA_PC_LIBS} -lasound")
                string(APPEND ECHEIA_CMAKE_DEPS
                    "find_dependency(PkgConfig)\n"
                    "pkg_check_modules(ALSA REQUIRED IMPORTED_TARGET alsa)\n"
                )
            else()
                message(STATUS "Echeia: alsa not found; ALSA backend disabled")
            endif()
        else()
            message(STATUS "Echeia: pkg-config not found; PipeWire and ALSA backends disabled")
        endif()
    endif()
endif()

add_library(echeia STATIC ${ECHEIA_SOURCES})
add_library(echeia::echeia ALIAS echeia)
target_compile_features(echeia PUBLIC c_std_11)
set_target_properties(echeia PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED YES
    C_EXTENSIONS NO
    POSITION_INDEPENDENT_CODE ON
)
target_include_directories(echeia PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
if(MSVC)
    target_compile_options(echeia PRIVATE /W4)
else()
    target_compile_options(echeia PRIVATE -Wall -Wextra -Wpedantic)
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
configure_file(echeia.pc.in echeia.pc @ONLY)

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

install(TARGETS echeia EXPORT echeiaTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
)
install(FILES include/echeia.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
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
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/echeia.pc"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/pkgconfig"
)

if(ECHEIA_BUILD_TESTS)
    enable_testing()
    add_executable(test_echeia tests/test_echeia.c)
    target_include_directories(test_echeia PRIVATE src)
    target_link_libraries(test_echeia PRIVATE echeia)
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
        )
    endif()
    add_test(NAME test_echeia COMMAND test_echeia)
endif()
