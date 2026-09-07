# ─── Test Pipeline Module ───────────────────────────────────────────
include("${CMAKE_SOURCE_DIR}/cmake/TestPipeline.cmake")
find_program(CBMC_EXECUTABLE cbmc NO_CACHE)

# ─── Helper ─────────────────────────────────────────────────────────
# dr_add_test(NAME <test_name> SRCS ...)
#   Creates an executable (test_<name>), applies -UNDEBUG, and registers
#   with CTest (name without test_ prefix).
function(dr_add_test NAME)
    cmake_parse_arguments(TEST "" "" "SRCS;COMPILE_OPTS;LINK_OPTS" ${ARGN})
    add_executable(test_${NAME} ${TEST_SRCS})
    target_compile_options(test_${NAME} PRIVATE -UNDEBUG)
    if(DRAUGR_USE_MALLOC)
        target_compile_definitions(test_${NAME} PRIVATE DRAUGR_USE_MALLOC)
    endif()
    if(ENABLE_ASAN)
        target_compile_options(test_${NAME} PRIVATE -fsanitize=address -fno-omit-frame-pointer)
        target_link_options(test_${NAME} PRIVATE -fsanitize=address)
    endif()
    if(ENABLE_COVERAGE)
        target_compile_options(test_${NAME} PRIVATE -O0 -g --coverage)
        target_link_options(test_${NAME} PRIVATE --coverage)
    endif()
    if(TEST_COMPILE_OPTS)
        target_compile_options(test_${NAME} PRIVATE ${TEST_COMPILE_OPTS})
    endif()
    if(TEST_LINK_OPTS)
        target_link_options(test_${NAME} PRIVATE ${TEST_LINK_OPTS})
    endif()
    target_link_libraries(test_${NAME} draugr)
    add_test(NAME ${NAME} COMMAND test_${NAME})
endfunction()

# ─── HT Pipeline ────────────────────────────────────────────────────
set(HT_COMBINED_SRCS
    test_ht_combined.c
    test_ht.c
    test_ht_public_api.c
    test_ht_migration.c
    test_ht_grow_shrink.c
    test_ht_cache.c
    test_ht_internal.c
    test_ht_edge_cases_a.c
    test_ht_edge_cases_b.c
    test_ht_arena.c
)
dr_add_test(ht_combined SRCS ${HT_COMBINED_SRCS})
dr_add_test(ht_distance SRCS test_ht_distance.c)
dr_add_test(ht_churn SRCS test_ht_churn.c)
dr_add_test(ht_zombie SRCS test_ht_zombie.c)
set_tests_properties(ht_zombie PROPERTIES LABELS "ht;property-fast")
set_tests_properties(ht_churn PROPERTIES LABELS "ht;unit-fast")
set_tests_properties(ht_distance PROPERTIES LABELS "ht;unit-fast")
if(CBMC_EXECUTABLE)
    add_test(NAME cbmc_ht_zombie
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/cbmc_test_runner.sh
            "${CBMC_EXECUTABLE}" ${CMAKE_CURRENT_SOURCE_DIR}/cbmc_ht_zombie.c
            ${PROJECT_SOURCE_DIR}/src/ht.c -I ${PROJECT_SOURCE_DIR}/include
            --unwind 34 --bounds-check --pointer-check --unwinding-assertions)
    set_tests_properties(cbmc_ht_zombie PROPERTIES
        TIMEOUT 20 LABELS "ht;verification")
    add_test(NAME cbmc_ht_churn
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/cbmc_test_runner.sh
            "${CBMC_EXECUTABLE}" ${CMAKE_CURRENT_SOURCE_DIR}/cbmc_ht_churn.c
            ${PROJECT_SOURCE_DIR}/src/ht.c -I ${PROJECT_SOURCE_DIR}/include
            --unwind 34 --bounds-check --pointer-check --unwinding-assertions)
    set_tests_properties(cbmc_ht_churn PROPERTIES
        TIMEOUT 20 LABELS "ht;verification")
    foreach(HT_DISTANCE_MODE proof mutation)
        set(HT_DISTANCE_OPTIONS)
        set(HT_DISTANCE_EXPECT)
        if(HT_DISTANCE_MODE STREQUAL "mutation")
            list(APPEND HT_DISTANCE_OPTIONS -DHT_DISTANCE_MUTATION)
            set(HT_DISTANCE_EXPECT --expect-failure)
        endif()
        add_test(NAME cbmc_ht_distance_${HT_DISTANCE_MODE}
            COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/cbmc_test_runner.sh
                ${HT_DISTANCE_EXPECT} "${CBMC_EXECUTABLE}"
                ${CMAKE_CURRENT_SOURCE_DIR}/cbmc_ht_distance.c
                -I ${PROJECT_SOURCE_DIR}/include ${HT_DISTANCE_OPTIONS}
                --bounds-check --pointer-check --unwinding-assertions)
        set_tests_properties(cbmc_ht_distance_${HT_DISTANCE_MODE}
            PROPERTIES TIMEOUT 20 LABELS "ht;verification")
    endforeach()
endif()
dr_add_test(ht_stress SRCS test_ht_stress.c)

register_test_pipeline(ht
    UNIT_FAST    ht_combined
    UNIT_LARGE   ht_stress
)

# ─── HT Concurrency Tests ───────────────────────────────────────────
add_executable(test_htc_kv_stress test_htc_kv_stress.c)
target_compile_options(test_htc_kv_stress PRIVATE -UNDEBUG)
if(DRAUGR_USE_MALLOC)
    target_compile_definitions(test_htc_kv_stress PRIVATE DRAUGR_USE_MALLOC)
endif()
if(ENABLE_ASAN)
    target_compile_options(test_htc_kv_stress PRIVATE -fsanitize=address -fno-omit-frame-pointer)
    target_link_options(test_htc_kv_stress PRIVATE -fsanitize=address)
endif()
target_link_libraries(test_htc_kv_stress draugr m pthread)
add_test(NAME htc_kv_stress COMMAND test_htc_kv_stress)
set_tests_properties(htc_kv_stress PROPERTIES LABELS "htc")

add_executable(test_htc_concurrency test_htc_concurrency.c)
target_compile_options(test_htc_concurrency PRIVATE -UNDEBUG)
if(DRAUGR_USE_MALLOC)
    target_compile_definitions(test_htc_concurrency PRIVATE DRAUGR_USE_MALLOC)
endif()
if(ENABLE_ASAN)
    target_compile_options(test_htc_concurrency PRIVATE -fsanitize=address -fno-omit-frame-pointer)
    target_link_options(test_htc_concurrency PRIVATE -fsanitize=address)
endif()
target_link_libraries(test_htc_concurrency draugr m pthread)
add_test(NAME htc_concurrency COMMAND test_htc_concurrency)
set_tests_properties(htc_concurrency PROPERTIES LABELS "htc")

# ─── HTc Pipeline ───────────────────────────────────────────────────
dr_add_test(htc_combined
    SRCS test_htc_combined.c test_htc.c test_htc_reference_model.c test_htc_kv_property.c
    COMPILE_OPTS -Wno-missing-field-initializers
)

register_test_pipeline(htc
    UNIT_FAST    htc_combined
)

# ─── Arena Pipeline ─────────────────────────────────────────────────
draugr_configure_arena_source()
add_executable(test_arena test_arena.c)
target_sources(test_arena PRIVATE ${CMAKE_SOURCE_DIR}/src/arena.c)
target_include_directories(test_arena PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_compile_options(test_arena PRIVATE -UNDEBUG)
if(DRAUGR_USE_MALLOC)
    target_compile_definitions(test_arena PRIVATE DRAUGR_USE_MALLOC)
endif()
if(ENABLE_ASAN)
    target_compile_options(test_arena PRIVATE -fsanitize=address -fno-omit-frame-pointer)
    target_link_options(test_arena PRIVATE -fsanitize=address)
endif()
target_link_libraries(test_arena m)
add_test(NAME arena COMMAND test_arena)

add_executable(test_arena_concurrent test_arena_concurrent.c)
target_sources(test_arena_concurrent PRIVATE ${CMAKE_SOURCE_DIR}/src/arena.c)
target_include_directories(test_arena_concurrent PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_compile_options(test_arena_concurrent PRIVATE -UNDEBUG)
if(DRAUGR_USE_MALLOC)
    target_compile_definitions(test_arena_concurrent PRIVATE DRAUGR_USE_MALLOC)
endif()
if(ENABLE_ASAN)
    target_compile_options(test_arena_concurrent PRIVATE -fsanitize=address -fno-omit-frame-pointer)
    target_link_options(test_arena_concurrent PRIVATE -fsanitize=address)
endif()
target_link_libraries(test_arena_concurrent m pthread)
add_test(NAME arena_concurrent COMMAND test_arena_concurrent)
set_tests_properties(arena_concurrent PROPERTIES LABELS "arena")

register_test_pipeline(arena
    UNIT_FAST    arena
    UNIT_LARGE   arena_concurrent
)

# ─── Filter Pipeline ────────────────────────────────────────────────
dr_add_test(filter_combined
    SRCS test_filter_combined.c test_filters.c test_cqf.c test_amq.c
)
dr_add_test(infinifilter SRCS test_infinifilter.c)
set_tests_properties(infinifilter PROPERTIES LABELS "filters;unit-fast")
dr_add_test(memento_filter SRCS test_memento_filter.c)
set_tests_properties(memento_filter PROPERTIES LABELS "filters;unit-fast")
dr_add_test(rsqf_cqf_compare SRCS test_rsqf_cqf_compare.c)
set_tests_properties(rsqf_cqf_compare PROPERTIES LABELS "filters;unit-large")

# rsqf: standalone with timeout
add_executable(test_rsqf test_rsqf.c)
target_link_libraries(test_rsqf draugr)
target_compile_options(test_rsqf PRIVATE -UNDEBUG)
if(ENABLE_ASAN)
    target_compile_options(test_rsqf PRIVATE -fsanitize=address -fno-omit-frame-pointer)
    target_link_options(test_rsqf PRIVATE -fsanitize=address)
endif()
add_test(NAME rsqf_filter COMMAND test_rsqf)
set_tests_properties(rsqf_filter PROPERTIES TIMEOUT 300 LABELS "filters")

# Fuzz test with CLI args (seed, num_ops, capacity, fp_bits, bucket_size)
dr_add_test(vacuum_fuzz SRCS test_vacuum_fuzz.c)
set_tests_properties(vacuum_fuzz PROPERTIES LABELS "filters;fuzz-large")
dr_add_test(qf_fuzz_combined
    SRCS test_qf_fuzz_combined.c test_cqf_fuzz.c test_rsqf_fuzz.c
)
set_tests_properties(qf_fuzz_combined PROPERTIES LABELS "filters;fuzz-large")

# Property test with CLI args (n_runs, base_seed)
dr_add_test(amq_property SRCS test_amq_property.c)
set_tests_properties(amq_property PROPERTIES LABELS "filters;property-fast")

# HTc filter interface test — not a filter unit test, belongs with htc
dr_add_test(htc_filter SRCS test_htc_filter.c)
set_tests_properties(htc_filter PROPERTIES LABELS "htc")

# ─── Fast/Large variants for fuzz and property ──────────────────────
# Fuzz fast: frozen seed (42), short run (10000 ops)
add_test(NAME fuzz_fast_vacuum  COMMAND test_vacuum_fuzz  42 10000)
set_tests_properties(fuzz_fast_vacuum  PROPERTIES LABELS "filters;fuzz-fast")

add_test(NAME fuzz_fast_qf  COMMAND test_qf_fuzz_combined  42 1000)
set_tests_properties(fuzz_fast_qf  PROPERTIES LABELS "filters;fuzz-fast")

# Fuzz large: fixed seed (0), long run (100000 ops)
add_test(NAME fuzz_large_vacuum  COMMAND test_vacuum_fuzz  0 100000)
set_tests_properties(fuzz_large_vacuum  PROPERTIES LABELS "filters;fuzz-large")

add_test(NAME fuzz_large_qf  COMMAND test_qf_fuzz_combined  0 10000)
set_tests_properties(fuzz_large_qf  PROPERTIES LABELS "filters;fuzz-large")

# Property fast: frozen seed (42), short run (50 runs)
add_test(NAME property_fast_amq  COMMAND test_amq_property 50 42)
set_tests_properties(property_fast_amq  PROPERTIES LABELS "filters;property-fast")

# Property large: fixed seed (0), long run (5000 runs)
add_test(NAME property_large_amq  COMMAND test_amq_property 5000 0)
set_tests_properties(property_large_amq  PROPERTIES LABELS "filters;property-large")

# ─── Utility test ───────────────────────────────────────────────────
add_executable(test_util test_util.c ../src/util.c)
target_include_directories(test_util PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_compile_options(test_util PRIVATE -UNDEBUG)
if(ENABLE_ASAN)
    target_compile_options(test_util PRIVATE -fsanitize=address -fno-omit-frame-pointer)
    target_link_options(test_util PRIVATE -fsanitize=address)
endif()
target_link_libraries(test_util m)
add_test(NAME util COMMAND test_util)
set_tests_properties(util PROPERTIES LABELS "util;unit-fast")

# ─── --wrap ht tests ────────────────────────────────────────────────
set(WRAP_TEST_COMMON ../src/ht.c ../src/ht_cache.c ../src/util.c)
set(HT_WRAP_SRCS
    test_ht_wrap_combined.c
    test_ht_oom.c
    test_ht_property.c
    test_ht_property_b.c
    test_ht_property_c.c
    test_htc_fault_injection.c
    property_utils.c
    ${WRAP_TEST_COMMON}
    ../src/htc.c
    ../src/htc_kv.c
)
add_executable(test_ht_wrap_combined ${HT_WRAP_SRCS})
target_include_directories(test_ht_wrap_combined PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_compile_definitions(test_ht_wrap_combined PRIVATE DRAUGR_USE_MALLOC)
target_compile_options(test_ht_wrap_combined PRIVATE -UNDEBUG)
if(ENABLE_ASAN)
    target_compile_options(test_ht_wrap_combined PRIVATE -fsanitize=address -fno-omit-frame-pointer)
    target_link_options(test_ht_wrap_combined PRIVATE -fsanitize=address)
endif()
if(ENABLE_COVERAGE)
    target_compile_options(test_ht_wrap_combined PRIVATE -O0 -g --coverage)
    target_link_options(test_ht_wrap_combined PRIVATE --coverage)
endif()
target_link_options(test_ht_wrap_combined PRIVATE
    -Wl,--wrap,malloc,--wrap,calloc,--wrap,realloc,--wrap,free)
target_link_libraries(test_ht_wrap_combined m pthread)
add_test(NAME ht_wrap_combined COMMAND test_ht_wrap_combined)
set_tests_properties(ht_wrap_combined PROPERTIES LABELS "ht")

# ─── CBMC Formal Verification ───────────────────────────────────────
# Convert add_custom_target → add_test using the wrapper script.
# The wrapper checks for "VERIFICATION SUCCESSFUL" / "VERIFICATION FAILED"
# in CBMC output and returns 0/1 accordingly.
#
# Mutation tests use --expect-failure (they deliberately break invariants
# and should produce counterexamples).
#
# CBMC tests are skipped if cbmc is not found.

set(CBMC_RUNNER ${CMAKE_SOURCE_DIR}/tests/cbmc_test_runner.sh)

set(CBMC_TESTS_DISABLED OFF)
if(NOT CBMC_EXECUTABLE OR "${CBMC_EXECUTABLE}" MATCHES "NOTFOUND")
    set(CBMC_TESTS_DISABLED ON)
    message(WARNING "CBMC not found — skipping CBMC tests")
endif()

if(NOT CBMC_TESTS_DISABLED)

# ── HTc CBMC models ──
add_test(NAME cbmc_htc_core
    COMMAND ${CBMC_RUNNER} "${CBMC_EXECUTABLE}"
            -D__CBMC__ --unwind 4 --bounds-check --pointer-check
            ${CMAKE_SOURCE_DIR}/tests/cbmc_cuckoo_model.c --function main
)
set_tests_properties(cbmc_htc_core PROPERTIES LABELS "htc;verification")

add_test(NAME cbmc_htc_extended
    COMMAND ${CBMC_RUNNER} "${CBMC_EXECUTABLE}"
            -D__CBMC__ --unwind 10 --bounds-check --pointer-check
            ${CMAKE_SOURCE_DIR}/tests/cbmc_htc_extended.c --function main
)
set_tests_properties(cbmc_htc_extended PROPERTIES LABELS "htc;verification")

add_test(NAME cbmc_htc_concurrent
    COMMAND ${CBMC_RUNNER} "${CBMC_EXECUTABLE}"
            -D__CBMC__ --unwind 14 --bounds-check
            ${CMAKE_SOURCE_DIR}/tests/cbmc_htc_concurrent.c --function main
)
set_tests_properties(cbmc_htc_concurrent PROPERTIES LABELS "htc;verification")

# Mutation tests — expect counterexamples
add_test(NAME cbmc_htc_mutation_skip_stash
    COMMAND ${CBMC_RUNNER} --expect-failure "${CBMC_EXECUTABLE}"
            -D__CBMC__ -DMUTATION_SKIP_STASH --unwind 6 --bounds-check
            ${CMAKE_SOURCE_DIR}/tests/cbmc_htc_extended.c --function main
)
set_tests_properties(cbmc_htc_mutation_skip_stash PROPERTIES LABELS "htc;verification")

add_test(NAME cbmc_htc_mutation_allow_dup
    COMMAND ${CBMC_RUNNER} --expect-failure "${CBMC_EXECUTABLE}"
            -D__CBMC__ -DMUTATION_ALLOW_DUPLICATE --unwind 6 --bounds-check
            ${CMAKE_SOURCE_DIR}/tests/cbmc_htc_extended.c --function main
)
set_tests_properties(cbmc_htc_mutation_allow_dup PROPERTIES LABELS "htc;verification")

add_test(NAME cbmc_htc_mutation_remap
    COMMAND ${CBMC_RUNNER} --expect-failure "${CBMC_EXECUTABLE}"
            -D__CBMC__ -DMUTATION_FORGET_REMAP_INC --unwind 6 --bounds-check
            ${CMAKE_SOURCE_DIR}/tests/cbmc_htc_extended.c --function main
)
set_tests_properties(cbmc_htc_mutation_remap PROPERTIES LABELS "htc;verification")

# ── RSQF CBMC models ──
add_test(NAME cbmc_rsqf_layout
    COMMAND ${CBMC_RUNNER} "${CBMC_EXECUTABLE}"
            -D__CBMC__ --unwind 10 --bounds-check --pointer-check
            -I${CMAKE_SOURCE_DIR}/include
            ${CMAKE_SOURCE_DIR}/tests/cbmc_rsqf_layout.c
            --unwinding-assertions
            --function main
)
set_tests_properties(cbmc_rsqf_layout PROPERTIES LABELS "filters;verification")

# ── CQF CBMC models ──
add_test(NAME cbmc_cqf_encode_decode
    COMMAND ${CBMC_RUNNER} "${CBMC_EXECUTABLE}"
            -D__CBMC__ --unwind 6 --bounds-check --pointer-check
            -I${CMAKE_SOURCE_DIR}/include
            ${CMAKE_SOURCE_DIR}/tests/cbmc_cqf_encode_decode.c --function main
)
set_tests_properties(cbmc_cqf_encode_decode PROPERTIES LABELS "filters;verification")

add_test(NAME cbmc_cqf_rem_zero
    COMMAND ${CBMC_RUNNER} "${CBMC_EXECUTABLE}"
            -D__CBMC__ --unwind 8 --bounds-check --pointer-check
            -I${CMAKE_SOURCE_DIR}/include
            ${CMAKE_SOURCE_DIR}/tests/cbmc_cqf_rem_zero.c --function main
)
set_tests_properties(cbmc_cqf_rem_zero PROPERTIES LABELS "filters;verification")

endif()  # NOT CBMC_TESTS_DISABLED

# ─── Pipeline Wiring ────────────────────────────────────────────────
# HT pipeline: fast → large
register_test_pipeline(ht
    UNIT_FAST    ht_combined
    UNIT_LARGE   ht_stress
)

# HTc pipeline: fast
register_test_pipeline(htc
    UNIT_FAST    htc_combined
)

# Arena pipeline: fast → large
register_test_pipeline(arena
    UNIT_FAST    arena
    UNIT_LARGE   arena_concurrent
)

# Filters pipeline: fast → large → verification → property → fuzz
# Order verification before the large fuzz and property tests when selected.
set(_filter_verification_tier)
if(TEST cbmc_rsqf_layout)
    set(_filter_verification_tier VERIFICATION cbmc_rsqf_layout)
endif()
register_test_pipeline(filters
    UNIT_FAST       filter_combined
    UNIT_LARGE      rsqf_filter
    ${_filter_verification_tier}
    PROPERTY_FAST   property_fast_amq
    PROPERTY_LARGE  property_large_amq
    FUZZ_FAST       fuzz_fast_vacuum
    FUZZ_LARGE      fuzz_large_vacuum
)

