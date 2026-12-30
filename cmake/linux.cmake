# The Linux build, included by CMakeLists.txt instead of the Windows targets. So far: the code both
# systems share, and its tests. A file with a system half is listed with its _linux.cpp.
#   cmake -S . -B <build dir> -G Ninja && cmake --build <build dir> && <build dir>/ombra-tests

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

find_package(Threads REQUIRED)

add_library(ombra_common INTERFACE)
target_compile_definitions(ombra_common INTERFACE _GNU_SOURCE _FILE_OFFSET_BITS=64)
target_compile_options(ombra_common INTERFACE -Wall -Wextra)
target_include_directories(ombra_common INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
    "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_link_libraries(ombra_common INTERFACE Threads::Threads)

# As in CMakeLists.txt: the version is known at configure time, the commit is read at every build.
set(OMBRA_PUBLISHER "Zyrecx" CACHE STRING "Publisher name")
set(OMBRA_SENTRY_DSN "" CACHE STRING "Sentry DSN for crash reports; release builds only")
configure_file(cmake/version_defs.h.in "${CMAKE_CURRENT_BINARY_DIR}/generated/ombra/version_defs.h" @ONLY)
set(OMBRA_BUILD_INFO "${CMAKE_CURRENT_BINARY_DIR}/generated/ombra/build_info.h")
add_custom_target(ombra_build_info
    COMMAND "${CMAKE_COMMAND}" -DSRC=${CMAKE_CURRENT_SOURCE_DIR} -DOUT=${OMBRA_BUILD_INFO}
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/build_info.cmake"
    BYPRODUCTS "${OMBRA_BUILD_INFO}"
    COMMENT "Reading the git commit"
    VERBATIM)

add_library(ombra_core STATIC
    src/ombra/addon_path.cpp
    src/ombra/config.cpp
    src/ombra/config_linux.cpp
    src/ombra/games.cpp
    src/ombra/hotkey_spec.cpp
    src/ombra/hud_layout.cpp
    src/ombra/i18n.cpp
    src/ombra/i18n_linux.cpp
    src/ombra/json.cpp
    src/ombra/log.cpp
    src/ombra/log_linux.cpp
    src/ombra/panel_layout.cpp
    src/ombra/paths.cpp
    src/ombra/paths_linux.cpp
    src/ombra/util.cpp
    src/ombra/util_linux.cpp
    src/ombra/version.cpp
    src/ombra/window_target.cpp)
target_link_libraries(ombra_core PUBLIC ombra_common)
add_dependencies(ombra_core ombra_build_info)

# The translations, where a program run from the build folder looks for them (i18n_linux.cpp).
file(CREATE_LINK "${CMAKE_CURRENT_SOURCE_DIR}/lang" "${CMAKE_CURRENT_BINARY_DIR}/lang" SYMBOLIC)

add_executable(ombra-tests
    tests/main_linux.cpp
    tests/support/test_env_linux.cpp
    tests/config_linux_tests.cpp
    tests/config_tests.cpp
    tests/hotkey_spec_tests.cpp
    tests/hud_layout_tests.cpp
    tests/i18n_linux_tests.cpp
    tests/i18n_tests.cpp
    tests/json_tests.cpp
    tests/log_tests.cpp
    tests/panel_layout_tests.cpp
    tests/paths_linux_tests.cpp
    tests/window_target_tests.cpp)
target_include_directories(ombra-tests PRIVATE tests)
target_link_libraries(ombra-tests PRIVATE ombra_core)
