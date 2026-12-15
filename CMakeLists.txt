cmake_minimum_required(VERSION 3.10)
project(draugr VERSION 0.1.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

include(CheckCCompilerFlag)

# Warnings as errors for clean code
add_compile_options(-Wall -Wextra -Wunused -Werror -pedantic)

option(ENABLE_ASAN "Enable Address Sanitizer" OFF)
option(DRAUGR_USE_MALLOC "Use standard malloc/calloc/realloc/free instead of arena allocator" OFF)

if(ENABLE_ASAN)
    add_compile_options(-fsanitize=address -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address)
endif()

# Compiler support alone does not establish the deployment CPU's ISA.
option(DRAUGR_ARENA_AVX2 "Require AVX2 for the x86-64 arena bitmap scan" OFF)
if(DRAUGR_ARENA_AVX2)
    if(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
        message(FATAL_ERROR "DRAUGR_ARENA_AVX2 requires an x86-64 target")
    endif()
    check_c_compiler_flag(-mavx2 HAS_AVX2)
    if(NOT HAS_AVX2)
        message(FATAL_ERROR "DRAUGR_ARENA_AVX2 requires compiler support for -mavx2")
    endif()
endif()

# Source properties are local to the directory that compiles arena.c.
function(draugr_configure_arena_source)
    if(DRAUGR_ARENA_AVX2)
        set_property(SOURCE "${PROJECT_SOURCE_DIR}/src/arena.c" APPEND_STRING PROPERTY COMPILE_FLAGS " -mavx2")
    endif()
endfunction()
draugr_configure_arena_source()

# Determine source files based on mode
if(DRAUGR_USE_MALLOC)
    add_compile_options(-DDRAUGR_USE_MALLOC)
    message(STATUS "Building with DRAUGR_USE_MALLOC: using stdlib allocators (arena excluded)")
    set(DRAUGR_SOURCES src/ht.c src/ht_cache.c src/util.c src/htc.c src/htc_kv.c
                        src/cuckoo_filter.c src/bloom_filter.c src/vacuum_filter.c src/rsqf_filter.c src/cqf_filter.c src/infinifilter.c src/memento_filter.c)
else()
    message(STATUS "Building with arena allocator (default)")
    set(DRAUGR_SOURCES src/ht.c src/ht_cache.c src/util.c src/arena.c src/htc.c src/htc_kv.c
                       src/cuckoo_filter.c src/bloom_filter.c src/vacuum_filter.c src/rsqf_filter.c src/cqf_filter.c src/infinifilter.c src/memento_filter.c)
endif()

add_library(draugr ${DRAUGR_SOURCES})
target_link_libraries(draugr m)

option(HTC_STATS "Enable performance counters" OFF)
if(HTC_STATS)
  target_compile_definitions(draugr PRIVATE HTC_STATS)
endif()

target_include_directories(draugr
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

option(BUILD_TESTS "Build tests" ON)

# Testing
if(BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
