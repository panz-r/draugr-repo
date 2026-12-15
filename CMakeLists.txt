cmake_minimum_required(VERSION 3.21)
project(draugr VERSION 0.1.0 LANGUAGES C)

# Use the GCC/Clang C11 dialect with extensions on GNU/Linux. All other
# compile/link options are target-scoped.
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

# Allow subdirectories to include() cmake/*.cmake modules directly.
set(CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/cmake" ${CMAKE_MODULE_PATH})

include(CheckCCompilerFlag)
find_package(Threads REQUIRED)

# Alignment-sensitive casts can conceal an invalid assumption about an
# enclosing allocation or member layout.  Keep the diagnostic target-scoped:
# GCC provides the stricter form, while Clang's portable spelling is already
# strict enough for its supported targets.
set(DRAUGR_ALIGNMENT_WARNING_FLAGS)
if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
    list(APPEND DRAUGR_ALIGNMENT_WARNING_FLAGS -Wcast-align=strict)
elseif(CMAKE_C_COMPILER_ID MATCHES "Clang")
    list(APPEND DRAUGR_ALIGNMENT_WARNING_FLAGS -Wcast-align)
endif()

# ─── Library target ──────────────────────────────────────────────────
option(ENABLE_ASAN "Enable Address Sanitizer" OFF)
option(
    ENABLE_UBSAN
    "Enable Undefined Behavior Sanitizer"
    OFF)
option(
    ENABLE_TSAN
    "Enable Thread Sanitizer"
    OFF)
option(
    ENABLE_COVERAGE
    "Enable GCC/Clang source coverage instrumentation"
    OFF)
option(DRAUGR_USE_MALLOC "Use standard malloc/calloc/realloc/free instead of arena allocator" OFF)
option(HTC_STATS "Enable performance counters" OFF)
option(
    HT_ECRD_TELEMETRY
    "Enable optional E-CRD telemetry and formatting APIs"
    OFF)
option(DRAUGR_BCF_LOCK_BENCHMARK
    "Enable thread-local BCF lock accounting for contention experiments" OFF)
option(DRAUGR_BCF_GROWTH_BENCHMARK
    "Enable cold-path BCF managed-growth component accounting" OFF)
option(DRAUGR_BCF_MERGE_BENCHMARK
    "Enable cold-path BCF managed-merge path accounting" OFF)
option(DRAUGR_BCF_SANITIZER_DISABLE_LEAKS
    "Disable LeakSanitizer in the BCF CTest sanitizer profile" OFF)
option(DRAUGR_BCF_PERSISTENCE
    "Build the optional BCF byte-buffer persistence module" OFF)

include(Sanitizer)

set(BCF_CORE_SOURCES
    src/bcf_filter.c src/bcf_fixed_hot.c src/bcfx_filter.c
    src/bcf_query.c src/bcf_gate.c src/bcf_policy.c
    src/bcf_fixed_management.c src/bcfx_management.c)
list(TRANSFORM BCF_CORE_SOURCES PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/")

add_library(draugr STATIC
    src/ht.c src/ht_cache.c src/ht_ecrd.c src/util.c
    src/htc.c src/htc_kv.c
    src/cuckoo_filter.c src/bloom_filter.c src/vacuum_filter.c
    src/rsqf_filter.c src/cqf_filter.c src/infinifilter.c
    src/memento_filter.c
    ${BCF_CORE_SOURCES}
)

# Warnings as errors — target-scoped so they don't leak to subdirectories
target_compile_options(draugr PRIVATE
    -Wall -Wextra -Wunused -Werror -pedantic
)

draugr_apply_sanitizer_compile(draugr)

if(ENABLE_COVERAGE)
    target_compile_options(draugr PRIVATE -O0 -g --coverage)
    target_link_options(draugr INTERFACE --coverage)
endif()

# Keep this focused on BCF's explicitly aligned bucket/gate storage. Other
# library components have independent packed-buffer diagnostics to address.
if(DRAUGR_ALIGNMENT_WARNING_FLAGS)
    set_source_files_properties(
        ${BCF_CORE_SOURCES}
        src/bcf_filter_persistence.c
        PROPERTIES COMPILE_OPTIONS "${DRAUGR_ALIGNMENT_WARNING_FLAGS}")
endif()

# Managed BCF52T/BCF52TX handles own POSIX admission-gate synchronization.
# Propagate that static-library dependency to applications which use them.
target_link_libraries(draugr PRIVATE m Threads::Threads)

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

if(DRAUGR_BCF_PERSISTENCE)
    target_sources(draugr PRIVATE src/bcf_filter_persistence.c)
endif()

if(DRAUGR_BCF_LOCK_BENCHMARK)
    target_compile_definitions(draugr PRIVATE DRAUGR_BCF_LOCK_BENCHMARK)
endif()
if(DRAUGR_BCF_GROWTH_BENCHMARK)
    target_compile_definitions(draugr PRIVATE DRAUGR_BCF_GROWTH_BENCHMARK)
endif()
if(DRAUGR_BCF_MERGE_BENCHMARK)
    target_compile_definitions(draugr PRIVATE DRAUGR_BCF_MERGE_BENCHMARK)
endif()

message(STATUS "BCF fixed and variable-X implementations enabled")

set(DRAUGR_BUILD_BCF_AVX2_TU OFF)

if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|i.86")
    check_c_compiler_flag(-mavx2 HAS_AVX2)
    check_c_compiler_flag(-mavx512bw HAS_AVX512BW)

    if(HAS_AVX2)
        # BCF dispatches target-attributed kernels at runtime.
        set(DRAUGR_BUILD_BCF_AVX2_TU ON)
        target_compile_definitions(draugr PRIVATE
            DRAUGR_BCF_AVX2=ON
            DRAUGR_BCF_BCF36_AVX2_IMPLEMENTED=1
            DRAUGR_BCF_RUNTIME_DISPATCH)
        message(STATUS "BCF x86 AVX2 multiversion kernels enabled")
    endif()

    if(HAS_AVX512BW)
        target_compile_definitions(draugr PRIVATE DRAUGR_BCF_AVX512=ON)
        message(STATUS "BCF x86 AVX-512BW multiversion kernels enabled")
    endif()
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|ARM64")
    message(STATUS "NEON available for arena slab bitmap scan; BCF36 query kernel enabled")
endif()

# Source properties are local to the directory that compiles arena.c.
function(draugr_configure_arena_source)
    if(DRAUGR_ARENA_AVX2)
        set_property(SOURCE "${PROJECT_SOURCE_DIR}/src/arena.c" APPEND PROPERTY COMPILE_OPTIONS -mavx2)
    endif()
endfunction()
draugr_configure_arena_source()

# DRAUGR_USE_MALLOC: compile definition only — arena.c is always compiled
# so test_ht_arena.c can exercise arena-backed paths regardless of mode.
if(DRAUGR_USE_MALLOC)
    target_compile_definitions(draugr PRIVATE DRAUGR_USE_MALLOC)
    message(STATUS "Building with DRAUGR_USE_MALLOC: using stdlib allocators")
else()
    message(STATUS "Building with arena allocator (default)")
endif()
target_sources(draugr PRIVATE src/arena.c)

if(HTC_STATS)
    target_compile_definitions(draugr PUBLIC HTC_STATS)
endif()
if(HT_ECRD_TELEMETRY)
    target_compile_definitions(draugr PUBLIC HT_ECRD_TELEMETRY)
endif()

target_include_directories(draugr
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

# ─── Benchmark targets ─────────────────────────────────────────────
option(BUILD_BENCHMARKS "Build benchmarks" ON)

if(DRAUGR_SANITIZER_ENABLED AND BUILD_BENCHMARKS)
    message(FATAL_ERROR
        "Sanitized builds require BUILD_BENCHMARKS=OFF; benchmarks are not instrumented")
endif()

# ─── Test targets ────────────────────────────────────────────────────
# Declared BEFORE add_subdirectory(benchmarks) so the benchmarks tree can
# register its own CTest entries against the project's real option.
option(BUILD_TESTS "Build tests" ON)
if(BUILD_TESTS)
    enable_testing()
endif()

if(BUILD_BENCHMARKS)
    add_subdirectory(benchmarks)
endif()

if(BUILD_TESTS)
    add_subdirectory(tests)
endif()
