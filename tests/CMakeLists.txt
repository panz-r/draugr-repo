# Tests must always have assertions enabled (CMake Release sets -DNDEBUG)
add_compile_options(-UNDEBUG)

# Combined ht tests (unit, public_api, migration, grow_shrink, cache,
# internal, edge_cases_a, edge_cases_b, arena)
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
)
if(NOT DRAUGR_USE_MALLOC)
    list(APPEND HT_COMBINED_SRCS test_ht_arena.c)
endif()
add_executable(test_ht_combined ${HT_COMBINED_SRCS})
target_link_libraries(test_ht_combined draugr)
add_test(NAME ht_combined_tests COMMAND test_ht_combined)

add_executable(test_ht_stress test_ht_stress.c)
target_link_libraries(test_ht_stress draugr)
add_test(NAME ht_stress_tests COMMAND test_ht_stress)

# test_arena: only when arena is included (not DRAUGR_USE_MALLOC)
if(NOT DRAUGR_USE_MALLOC)
draugr_configure_arena_source()
add_executable(test_arena test_arena.c)
target_sources(test_arena PRIVATE ${CMAKE_SOURCE_DIR}/src/arena.c)
target_include_directories(test_arena PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(test_arena m)
add_test(NAME arena_tests COMMAND test_arena)

add_executable(test_arena_concurrent test_arena_concurrent.c)
target_sources(test_arena_concurrent PRIVATE ${CMAKE_SOURCE_DIR}/src/arena.c)
target_include_directories(test_arena_concurrent PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(test_arena_concurrent m pthread)
add_test(NAME arena_concurrent_tests COMMAND test_arena_concurrent)
endif()

# Combined htc tests (phase1, reference_model, kv_property)
add_executable(test_htc_combined test_htc_combined.c test_htc.c test_htc_reference_model.c test_htc_kv_property.c)
target_compile_options(test_htc_combined PRIVATE -Wno-missing-field-initializers)
target_link_libraries(test_htc_combined draugr m)
add_test(NAME htc_combined_tests COMMAND test_htc_combined)

add_executable(bench_htc bench_htc.c)
target_link_libraries(bench_htc draugr m)

# ─── CBMC formal verification (Battery 25-26) ───────────────────
# Requires: cbmc (https://www.cbmc.org/)
#
# Run all CBMC models:
#   cmake --build . --target htc-cbmc
#
# Or invoke CBMC directly:
#   cbmc -D__CBMC__ --unwind 10 --bounds-check --pointer-check \
#         ${CMAKE_SOURCE_DIR}/tests/cbmc_htc_extended.c --function main

add_custom_target(htc-cbmc
    COMMAND cbmc -D__CBMC__ --unwind 10 --bounds-check --pointer-check
            ${CMAKE_SOURCE_DIR}/tests/cbmc_htc_extended.c --function main
    COMMENT "Running CBMC bounded verification on htc extended model"
    USES_TERMINAL
)

add_custom_target(htc-cbmc-concurrent
    COMMAND cbmc -D__CBMC__ --unwind 14 --bounds-check
            ${CMAKE_SOURCE_DIR}/tests/cbmc_htc_concurrent.c --function main
    COMMENT "Running CBMC on two-thread concurrency model"
    USES_TERMINAL
)
add_custom_target(htc-cbmc-core
    COMMAND cbmc -D__CBMC__ --unwind 4 --bounds-check --pointer-check
            ${CMAKE_SOURCE_DIR}/tests/cbmc_cuckoo_model.c --function main
    COMMENT "Running CBMC on core cuckoo model"
    USES_TERMINAL
)

add_custom_target(htc-cbmc-harness
    COMMAND cbmc -D__CBMC__ --unwind 10 --bounds-check --pointer-check --div-by-zero-check
            --unsigned-overflow-check --conversion-check
            -I${CMAKE_SOURCE_DIR}/include
            -DHTC_CFG_DISABLE_FRONT_CACHE
            ${CMAKE_SOURCE_DIR}/tests/cbmc_htc_harness.c --function main
    COMMENT "CBMC: htc bounded verification (2-bucket harness)"
    USES_TERMINAL
)

add_custom_target(htc-cbmc-tiny
    COMMAND cbmc -D__CBMC__ -DDRAUGR_USE_MALLOC --unwind 5 --bounds-check
            -I${CMAKE_SOURCE_DIR}/include
            ${CMAKE_SOURCE_DIR}/tests/cbmc_htc_tiny.c --function main
    COMMENT "CBMC: minimal htc verification (tiny config)"
    USES_TERMINAL
)

add_custom_target(htc-cbmc-mutation-skip-stash
    COMMAND cbmc -D__CBMC__ -DMUTATION_SKIP_STASH --unwind 6 --bounds-check
            ${CMAKE_SOURCE_DIR}/tests/cbmc_htc_extended.c --function main
    COMMENT "CBMC mutation test: skip stash (expect counterexample)"
    USES_TERMINAL
)

add_custom_target(htc-cbmc-mutation-allow-dup
    COMMAND cbmc -D__CBMC__ -DMUTATION_ALLOW_DUPLICATE --unwind 6 --bounds-check
            ${CMAKE_SOURCE_DIR}/tests/cbmc_htc_extended.c --function main
    COMMENT "CBMC mutation test: allow duplicate (expect counterexample)"
    USES_TERMINAL
)

add_custom_target(htc-cbmc-mutation-remap
    COMMAND cbmc -D__CBMC__ -DMUTATION_FORGET_REMAP_INC --unwind 6 --bounds-check
            ${CMAKE_SOURCE_DIR}/tests/cbmc_htc_extended.c --function main
    COMMENT "CBMC mutation test: forget remap_inc (expect counterexample)"
    USES_TERMINAL
)

# ─── RSQF CBMC harnesses ────────────────────────────────────────
add_custom_target(cbmc_rsqf_layout
    COMMAND cbmc -D__CBMC__ --unwind 10 --bounds-check --pointer-check
            ${CMAKE_SOURCE_DIR}/tests/cbmc_rsqf_layout.c --function main
    COMMENT "CBMC: RSQF layout and allocation correctness"
    USES_TERMINAL
)
add_custom_target(cbmc_rsqf_ops
    COMMAND cbmc -D__CBMC__ --unwind 8 --bounds-check --pointer-check
            ${CMAKE_SOURCE_DIR}/tests/cbmc_rsqf_ops.c --function main
    COMMENT "CBMC: RSQF insert/lookup/delete for small capacity"
    USES_TERMINAL
)
add_custom_target(cbmc_rsqf_slot_is_free
    COMMAND cbmc -D__CBMC__ --unwind 10 --bounds-check --pointer-check
            ${CMAKE_SOURCE_DIR}/tests/cbmc_rsqf_slot_is_free.c --function main
    COMMENT "CBMC: RSQF slot_is_free matches reference model"
    USES_TERMINAL
)
add_custom_target(cbmc_rsqf_rank_select
    COMMAND cbmc -D__CBMC__ --unwind 12 --bounds-check --pointer-check
            ${CMAKE_SOURCE_DIR}/tests/cbmc_rsqf_rank_select.c --function main
    COMMENT "CBMC: RSQF rank/select vs slow reference for 2-block bitvectors"
    USES_TERMINAL
)
# ─── CQF CBMC harnesses ────────────────────────────────────────
add_custom_target(cbmc_cqf_encode_decode
    COMMAND cbmc -D__CBMC__ --unwind 6 --bounds-check --pointer-check
            ${CMAKE_SOURCE_DIR}/tests/cbmc_cqf_encode_decode.c --function main
    COMMENT "CBMC: CQF encode/decode roundtrip and slot count consistency"
    USES_TERMINAL
)
add_custom_target(cbmc_cqf_rem_zero
    COMMAND cbmc -D__CBMC__ --unwind 8 --bounds-check --pointer-check
            ${CMAKE_SOURCE_DIR}/tests/cbmc_cqf_rem_zero.c --function main
    COMMENT "CBMC: CQF rem=0 insert/count/delete preserves neighbors"
    USES_TERMINAL
)
add_custom_target(cbmc_cqf_all
    COMMAND ${CMAKE_COMMAND} --build . --target cbmc_cqf_encode_decode
    COMMAND ${CMAKE_COMMAND} --build . --target cbmc_cqf_rem_zero
    COMMENT "Running all CQF CBMC harnesses"
    USES_TERMINAL
)

add_custom_target(cbmc_rsqf_all
    COMMAND ${CMAKE_COMMAND} --build . --target cbmc_rsqf_layout
    COMMAND ${CMAKE_COMMAND} --build . --target cbmc_rsqf_ops
    COMMAND ${CMAKE_COMMAND} --build . --target cbmc_rsqf_rank_select
    COMMENT "Running all RSQF CBMC harnesses"
    USES_TERMINAL
)

# Combined filter tests (bloom, vacuum, vacuum_boundary, CQF, AMQ)
add_executable(test_filter_combined test_filter_combined.c test_filters.c test_cqf.c test_amq.c)
target_link_libraries(test_filter_combined draugr m)
add_test(NAME filter_combined_tests COMMAND test_filter_combined)

add_executable(test_vacuum_fuzz test_vacuum_fuzz.c)
target_link_libraries(test_vacuum_fuzz draugr m)
add_test(NAME vacuum_fuzz_tests COMMAND test_vacuum_fuzz)

add_executable(test_rsqf test_rsqf.c)
target_link_libraries(test_rsqf draugr m)
add_test(NAME rsqf_filter_tests COMMAND test_rsqf)
set_tests_properties(rsqf_filter_tests PROPERTIES TIMEOUT 300)

add_executable(test_infinifilter test_infinifilter.c)
target_link_libraries(test_infinifilter draugr m)
add_test(NAME infinifilter_tests COMMAND test_infinifilter)

add_executable(test_memento_filter test_memento_filter.c)
target_link_libraries(test_memento_filter draugr m)
add_test(NAME memento_filter_tests COMMAND test_memento_filter)

add_executable(test_rsqf_cqf_compare test_rsqf_cqf_compare.c)
target_link_libraries(test_rsqf_cqf_compare draugr m)
add_test(NAME rsqf_cqf_compare_tests COMMAND test_rsqf_cqf_compare)

add_executable(test_util test_util.c ../src/util.c)
target_include_directories(test_util PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(test_util m)
add_test(NAME util_tests COMMAND test_util)

# Combined QF fuzz tests (CQF + RSQF, shared ref_multiset)
add_executable(test_qf_fuzz_combined test_qf_fuzz_combined.c test_cqf_fuzz.c test_rsqf_fuzz.c)
target_link_libraries(test_qf_fuzz_combined draugr m)
add_test(NAME qf_fuzz_combined_tests COMMAND test_qf_fuzz_combined)


# Concurrent filter test
add_executable(test_htc_filter test_htc_filter.c)
target_link_libraries(test_htc_filter draugr m)
add_test(NAME htc_filter_tests COMMAND test_htc_filter)

# Property-based AMQ filter tests
add_executable(test_amq_property test_amq_property.c)
target_link_libraries(test_amq_property draugr m)
add_test(NAME amq_property_tests COMMAND test_amq_property)


# htc_kv concurrency stress tests (ASan/TSan recommended)
add_executable(test_htc_kv_stress test_htc_kv_stress.c)
target_link_libraries(test_htc_kv_stress draugr m pthread)
add_test(NAME htc_kv_stress_tests COMMAND test_htc_kv_stress)

# htc concurrency tests — C1/C2/C3 (TSan recommended)
add_executable(test_htc_concurrency test_htc_concurrency.c)
target_link_libraries(test_htc_concurrency draugr m pthread)
add_test(NAME htc_concurrency_tests COMMAND test_htc_concurrency)

# These tests use --wrap to intercept stdlib allocators.
# DRAUGR_USE_MALLOC is forced on so DRAUGR_* macros expand to raw
# malloc/calloc/free, which --wrap can intercept precisely.
set(WRAP_TEST_COMMON ../src/ht.c ../src/ht_cache.c ../src/util.c)

# Combined --wrap ht tests (oom, property, property_b, property_c)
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
target_link_options(test_ht_wrap_combined PRIVATE -Wl,--wrap,malloc,--wrap,calloc,--wrap,realloc,--wrap,free)
target_link_libraries(test_ht_wrap_combined m pthread)
add_test(NAME ht_wrap_combined_tests COMMAND test_ht_wrap_combined)

