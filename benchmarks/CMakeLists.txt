# ─── Benchmarks ───────────────────────────────────────────────────
include("${CMAKE_SOURCE_DIR}/cmake/Benchmark.cmake")

# Columns: operations,capacity,cpu_ns,wall_ns,misses,digest,bare_resident_bytes
dr_add_benchmark(bench_ht_churn SRCS bench_ht_churn.c LINK_OPTS "-lpthread")
# Combining extended modes with the original driver regressed collision timing
# ~30% through LTO reachability. Separate executables reuse the same source.
dr_add_benchmark(bench_ht_churn_hover SRCS bench_ht_churn.c
    COMPILE_OPTS -DDRAUGR_HT_EXTENDED_BENCH LINK_OPTS "-lpthread")
dr_add_benchmark(bench_ht_churn_work SRCS bench_ht_churn.c
    ${PROJECT_SOURCE_DIR}/src/ht.c
    COMPILE_OPTS -DDRAUGR_HT_WORK_COUNTERS LINK_OPTS "-lpthread")
if(DRAUGR_USE_MALLOC)
    target_compile_definitions(bench_ht_churn_work PRIVATE DRAUGR_USE_MALLOC)
endif()

# ── HTC benchmark ──
dr_add_benchmark(bench_htc
    SRCS bench_htc.c
    LINK_OPTS "-lpthread"
)

if(BUILD_TESTS)
    add_test(NAME ht_churn_protocol
        COMMAND ${CMAKE_COMMAND} -DBENCH=$<TARGET_FILE:bench_ht_churn_hover>
                -P ${CMAKE_CURRENT_SOURCE_DIR}/check_ht_churn.cmake)
    set_tests_properties(ht_churn_protocol PROPERTIES LABELS "ht;unit-fast")
    add_test(NAME htc_benchmark_protocol
        COMMAND ${CMAKE_COMMAND} -DBENCH=$<TARGET_FILE:bench_htc>
                -P ${CMAKE_CURRENT_SOURCE_DIR}/check_htc_benchmark.cmake)
    set_tests_properties(htc_benchmark_protocol PROPERTIES LABELS "htc;unit-fast")
endif()

# E-CRD microbenchmarks and deterministic policy workloads. E-CRD is not
# compared with ht_cache/LRU because their contracts and invariants differ.
dr_add_benchmark(bench_ecrd
    SRCS bench_ecrd.c ecrd_alloc_tracker.c
    LINK_OPTS "-Wl,--wrap,malloc,--wrap,calloc,--wrap,realloc,--wrap,free"
)
target_sources(bench_ecrd PRIVATE ../src/ht_ecrd.c)
target_compile_definitions(
    bench_ecrd PRIVATE HT_ECRD_BENCH HT_ECRD_TELEMETRY)
if(BUILD_TESTS)
    add_executable(
        test_ecrd_benchmark_workloads
        bench_ecrd.c ecrd_alloc_tracker.c)
    target_sources(test_ecrd_benchmark_workloads PRIVATE ../src/ht_ecrd.c)
    target_compile_options(
        test_ecrd_benchmark_workloads
        PRIVATE -UNDEBUG -Wall -Wextra -Wunused -Werror -pedantic)
    target_compile_definitions(
        test_ecrd_benchmark_workloads
        PRIVATE HT_ECRD_BENCH HT_ECRD_TELEMETRY HT_ECRD_DEBUG)
    if(DRAUGR_USE_MALLOC)
        target_compile_definitions(
            test_ecrd_benchmark_workloads PRIVATE DRAUGR_USE_MALLOC)
    endif()
    if(ENABLE_ASAN OR ENABLE_UBSAN OR ENABLE_TSAN)
        target_compile_options(
            test_ecrd_benchmark_workloads
            PRIVATE ${DRAUGR_SANITIZER_COMPILE_FLAGS})
        target_link_options(
            test_ecrd_benchmark_workloads
            PRIVATE ${DRAUGR_SANITIZER_LINK_FLAGS})
    endif()
    if(ENABLE_COVERAGE)
        target_compile_options(
            test_ecrd_benchmark_workloads PRIVATE -O0 -g --coverage)
        target_link_options(test_ecrd_benchmark_workloads PRIVATE --coverage)
    endif()
    target_link_libraries(test_ecrd_benchmark_workloads draugr)
    target_link_options(
        test_ecrd_benchmark_workloads
        PRIVATE -Wl,--wrap,malloc,--wrap,calloc,--wrap,realloc,--wrap,free)
    set(ECRD_BENCH_VERIFY_OPERATIONS 5000)
    if(ENABLE_ASAN)
        # ASan needs path diversity here, not performance-length repetition.
        # 256 operations crosses every workload's phase/churn threshold; the
        # dedicated fuzz and metamorphic tests provide deep sequence stress.
        set(ECRD_BENCH_VERIFY_OPERATIONS 256)
    endif()
    add_test(
        NAME ecrd_benchmark_workloads
        COMMAND test_ecrd_benchmark_workloads
                --verify --matrix
                --operations ${ECRD_BENCH_VERIFY_OPERATIONS} --capacity 64)
    add_test(
        NAME ecrd_benchmark_latency
        COMMAND test_ecrd_benchmark_workloads
                --verify --mode latency --operations 1000 --capacity 64)
    add_test(
        NAME ecrd_benchmark_memory
        COMMAND test_ecrd_benchmark_workloads
                --verify --mode memory --operations 1000 --capacity 64)
    set_tests_properties(
        ecrd_benchmark_workloads
        ecrd_benchmark_latency
        ecrd_benchmark_memory
        PROPERTIES LABELS "ecrd;unit-fast;benchmark-verification"
                   FIXTURES_REQUIRED ecrd_unit_gate)
endif()

add_subdirectory(bcf)

# ── Register run target ──
run_all_benchmarks()
