cmake_minimum_required(VERSION 3.15)
project(kickalloc VERSION 0.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Defines CMAKE_INSTALL_INCLUDEDIR etc. -- needed by the lib's INSTALL_INTERFACE
# include path, so it must come before add_subdirectory(lib).
include(GNUInstallDirs)

# Find conan-generated CMake package configs in the build directory
list(APPEND CMAKE_FIND_ROOT_PATH ${CMAKE_BINARY_DIR})

option(BUILD_UNIT_TESTS "Build unit tests" OFF)
option(BUILD_BENCHMARKS "Build benchmarks (requires Google Benchmark)" OFF)
# Diagnostic counters. MUST be uniform across every TU in a program: it changes
# FixedPool's layout, so a mismatch is an ODR violation. Propagated PUBLICly
# (below) so all consumers of the target inherit one value.
option(KICKALLOC_ENABLE_STATS "Build allocation stats counters (off for hard-RT)" ON)
# Builds the kickalloc_malloc target AND rebinds the library's internal
# system-heap calls to glibc's __libc_* so the override cannot recurse.
option(KICKALLOC_OVERRIDE_MALLOC "Build the malloc-family override target (glibc only)" OFF)
option(ENABLE_TSAN      "Enable ThreadSanitizer" OFF)
option(ENABLE_ASAN      "Enable AddressSanitizer" OFF)
option(ENABLE_UBSAN     "Enable UndefinedBehaviorSanitizer" OFF)
option(ENABLE_WERROR    "Treat warnings as errors (CI)" OFF)

if(NOT MSVC)
    add_compile_options(-Wall -Wextra)
    if(ENABLE_WERROR)
        add_compile_options(-Werror)
    endif()
endif()

# TSAN cannot share a process with ASAN/UBSAN runtimes; ASAN+UBSAN together is fine.
if(ENABLE_TSAN AND (ENABLE_ASAN OR ENABLE_UBSAN))
    message(FATAL_ERROR "ENABLE_TSAN cannot be combined with ENABLE_ASAN or ENABLE_UBSAN")
endif()

if(ENABLE_TSAN)
    add_compile_options(-fsanitize=thread -g)
    add_link_options(-fsanitize=thread)
endif()

if(ENABLE_ASAN)
    add_compile_options(-fsanitize=address -g)
    add_link_options(-fsanitize=address)
endif()

if(ENABLE_UBSAN)
    add_compile_options(-fsanitize=undefined -g)
    add_link_options(-fsanitize=undefined)
endif()

add_subdirectory(lib)

# --- Install, pkg-config, find_package ---
include(cmake/install.cmake)

# --- Tests ---
if(BUILD_UNIT_TESTS)
    find_package(GTest REQUIRED CONFIG)
    enable_testing()
    add_subdirectory(tests)
endif()

# --- Benchmarks ---
if(BUILD_BENCHMARKS)
    find_package(benchmark REQUIRED CONFIG)
    add_subdirectory(benchmarks)
endif()
