# ─── Benchmark Module ─────────────────────────────────────────────
#
# Provides dr_add_benchmark() for building performance benchmarks
# with aggressive optimization defaults.
#
# Usage:
#   dr_add_benchmark(bench_htc SRCS bench_htc.c LINK_OPTS pthread)
#   dr_add_benchmark(my_bench SRCS my_bench.c
#                    COMPILE_OPTS -DMY_SPECIAL_FLAG
#                    LINK_OPTS my_lib)
#
# Per-executable defaults avoid host-specific ISA tuning. The benchmark preset
# applies native tuning and IPO/LTO to both the library and benchmark drivers;
# applying those flags only here would leave libdraugr unspecialized.
# Default benchmark flags:
#   -O3 -DNDEBUG -fomit-frame-pointer
#   (No sanitizers, no debug symbols, no warnings-as-errors)
#
# Each benchmark can override any flag via COMPILE_OPTS / LINK_OPTS.
#
# To run all benchmarks:
#   cmake --build . --target run_benchmarks
# Or run a single benchmark:
#   ./benchmarks/bench_htc -t 4 -n 1000000

# ─── Default benchmark flags ──────────────────────────────────────
set(_BENCH_DEFAULT_COMPILE_FLAGS
    -O3 -DNDEBUG -fomit-frame-pointer
)

# ─── Register a benchmark executable ──────────────────────────────
function(dr_add_benchmark NAME)
    cmake_parse_arguments(BENCH "" "" "SRCS;COMPILE_OPTS;LINK_OPTS" ${ARGN})

    add_executable(${NAME} ${BENCH_SRCS})

    # Apply default benchmark flags
    target_compile_options(${NAME} PRIVATE ${_BENCH_DEFAULT_COMPILE_FLAGS})
    # Apply benchmark-specific overrides (append, so they take effect)
    if(BENCH_COMPILE_OPTS)
        target_compile_options(${NAME} PRIVATE ${BENCH_COMPILE_OPTS})
    endif()
    if(BENCH_LINK_OPTS)
        target_link_options(${NAME} PRIVATE ${BENCH_LINK_OPTS})
    endif()

    # Link the library
    target_link_libraries(${NAME} draugr)

    # Add to the benchmark run target
    list(APPEND _BENCH_TARGETS ${NAME})
    set(_BENCH_TARGETS "${_BENCH_TARGETS}" PARENT_SCOPE)

    message(STATUS "Benchmark added: ${NAME}")
endfunction()

# ─── Create the run_all_benchmarks target ─────────────────────────
function(run_all_benchmarks)
    if(NOT _BENCH_TARGETS)
        message(WARNING "No benchmarks registered — run_benchmarks target is a no-op")
        return()
    endif()

    set(_SCRIPT "${CMAKE_BINARY_DIR}/run_all_benchmarks.sh")
    if(CMAKE_CONFIGURATION_TYPES)
        set(_SCRIPT "${CMAKE_BINARY_DIR}/run_all_benchmarks-$<CONFIG>.sh")
    endif()
    set(_driver "#!/bin/bash\nset -euo pipefail\n\n")
    string(APPEND _driver "echo '=== Benchmarks start ==='\n")
    string(APPEND _driver "echo 'Compiler: ${CMAKE_C_COMPILER_ID} ${CMAKE_C_COMPILER_VERSION}'\n\n")
    foreach(_bench IN LISTS _BENCH_TARGETS)
        string(APPEND _driver "echo '--- ${_bench} ---'\n")
        string(APPEND _driver "\"$<TARGET_FILE:${_bench}>\"\n\n")
    endforeach()
    string(APPEND _driver "echo '=== Benchmarks complete ==='\n")
    file(GENERATE OUTPUT "${_SCRIPT}" CONTENT "${_driver}"
         FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE
                          GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)

    add_custom_target(run_benchmarks
        COMMAND "${_SCRIPT}"
        DEPENDS ${_BENCH_TARGETS}
        WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
        COMMENT "Running all benchmarks sequentially..."
        USES_TERMINAL
        VERBATIM
    )
endfunction()
