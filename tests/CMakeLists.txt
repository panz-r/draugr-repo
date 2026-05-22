# Tests must always have assertions enabled (CMake Release sets -DNDEBUG)
add_compile_options(-UNDEBUG)

add_executable(test_ht test_ht.c)
target_link_libraries(test_ht draugr)
add_test(NAME ht_unit_tests COMMAND test_ht)

add_executable(test_public_api test_public_api.c)
target_link_libraries(test_public_api draugr)
add_test(NAME ht_public_api_tests COMMAND test_public_api)

add_executable(test_stress test_stress.c)
target_link_libraries(test_stress draugr)
add_test(NAME ht_stress_tests COMMAND test_stress)

add_executable(test_grow_shrink test_grow_shrink.c)
target_link_libraries(test_grow_shrink draugr)
add_test(NAME ht_grow_shrink_tests COMMAND test_grow_shrink)

add_executable(test_migration test_migration.c)
target_link_libraries(test_migration draugr)
add_test(NAME ht_migration_tests COMMAND test_migration)

add_executable(test_edge_cases_a test_edge_cases_a.c)
target_link_libraries(test_edge_cases_a draugr)
add_test(NAME ht_edge_case_a_tests COMMAND test_edge_cases_a)

add_executable(test_edge_cases_b test_edge_cases_b.c)
target_link_libraries(test_edge_cases_b draugr)
add_test(NAME ht_edge_case_b_tests COMMAND test_edge_cases_b)

add_executable(test_ht_cache test_ht_cache.c)
target_link_libraries(test_ht_cache draugr)
add_test(NAME ht_cache_tests COMMAND test_ht_cache)

# test_arena: only when arena is included (not DRAUGR_USE_MALLOC)
if(NOT DRAUGR_USE_MALLOC)
add_executable(test_arena test_arena.c)
target_sources(test_arena PRIVATE ${CMAKE_SOURCE_DIR}/src/arena.c)
target_include_directories(test_arena PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(test_arena m)
add_test(NAME arena_tests COMMAND test_arena)

add_executable(test_ht_arena test_ht_arena.c)
target_link_libraries(test_ht_arena draugr)
add_test(NAME ht_arena_tests COMMAND test_ht_arena)

add_executable(test_arena_concurrent test_arena_concurrent.c)
target_sources(test_arena_concurrent PRIVATE ${CMAKE_SOURCE_DIR}/src/arena.c)
target_include_directories(test_arena_concurrent PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(test_arena_concurrent m pthread)
add_test(NAME arena_concurrent_tests COMMAND test_arena_concurrent)
endif()

add_executable(test_internal test_internal.c)
target_link_libraries(test_internal draugr)
add_test(NAME ht_internal_tests COMMAND test_internal)

add_executable(test_htc test_htc.c)
target_compile_options(test_htc PRIVATE -Wno-missing-field-initializers)
target_link_libraries(test_htc draugr)
add_test(NAME htc_phase1_tests COMMAND test_htc)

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

# Filter tests
add_executable(test_bloom test_bloom.c)
target_link_libraries(test_bloom draugr m)
add_test(NAME bloom_filter_tests COMMAND test_bloom)

add_executable(test_vacuum test_vacuum.c)
target_link_libraries(test_vacuum draugr m)
add_test(NAME vacuum_filter_tests COMMAND test_vacuum)

add_executable(test_vacuum_fuzz test_vacuum_fuzz.c)
target_link_libraries(test_vacuum_fuzz draugr m)
add_test(NAME vacuum_fuzz_tests COMMAND test_vacuum_fuzz)

add_executable(test_vacuum_boundary test_vacuum_boundary.c)
target_link_libraries(test_vacuum_boundary draugr m)
add_test(NAME vacuum_boundary_tests COMMAND test_vacuum_boundary)

add_executable(test_rsqf test_rsqf.c)
target_link_libraries(test_rsqf draugr m)
add_test(NAME rsqf_filter_tests COMMAND test_rsqf)
set_tests_properties(rsqf_filter_tests PROPERTIES TIMEOUT 300)

add_executable(test_cqf test_cqf.c)
target_link_libraries(test_cqf draugr m)
add_test(NAME cqf_filter_tests COMMAND test_cqf)

add_executable(test_expand test_expand.c)
target_link_libraries(test_expand draugr m)
add_test(NAME cqf_expand_tests COMMAND test_expand)

add_executable(test_merge_hang test_merge_hang.c)
target_link_libraries(test_merge_hang draugr m)
add_test(NAME cqf_merge_hang COMMAND test_merge_hang)

add_executable(test_collision test_collision.c)
target_link_libraries(test_collision draugr m)
add_test(NAME cqf_collision COMMAND test_collision)

add_executable(test_infinifilter test_infinifilter.c)
target_link_libraries(test_infinifilter draugr m)
add_test(NAME infinifilter_tests COMMAND test_infinifilter)

add_executable(test_memento_filter test_memento_filter.c)
target_link_libraries(test_memento_filter draugr m)
add_test(NAME memento_filter_tests COMMAND test_memento_filter)

add_executable(test_fingerprint_oracle test_fingerprint_oracle.c)
target_link_libraries(test_fingerprint_oracle draugr m)
add_test(NAME fingerprint_oracle_tests COMMAND test_fingerprint_oracle)

add_executable(test_random_diff test_random_diff.c)
target_link_libraries(test_random_diff draugr m)
add_test(NAME random_diff_tests COMMAND test_random_diff 42 10000)

add_executable(test_rank_select test_rank_select.c)
target_link_libraries(test_rank_select m)
add_test(NAME rank_select_tests COMMAND test_rank_select)

add_executable(test_amq test_amq.c)
target_link_libraries(test_amq draugr m)
add_test(NAME amq_filter_tests COMMAND test_amq)

# CQF fuzzer with reference multiset
add_executable(test_cqf_fuzz test_cqf_fuzz.c)
target_link_libraries(test_cqf_fuzz draugr m)
add_test(NAME cqf_fuzz_tests COMMAND test_cqf_fuzz)

# RSQF fuzzer with reference multiset
add_executable(test_rsqf_fuzz test_rsqf_fuzz.c)
target_link_libraries(test_rsqf_fuzz draugr m)
add_test(NAME rsqf_fuzz_tests COMMAND test_rsqf_fuzz)

# Slot free verification (fast vs reference slot_is_free) for RSQF and CQF
add_executable(test_rsqf_cqf_slot_free_verify test_slot_free_verify.c)
target_link_libraries(test_rsqf_cqf_slot_free_verify draugr m)
add_test(NAME rsqf_cqf_slot_free_verify_tests COMMAND test_rsqf_cqf_slot_free_verify)

# CQF mutation testing harness (no mutation flags = baseline pass)
add_executable(test_cqf_mutation test_cqf_mutation.c)
target_link_libraries(test_cqf_mutation draugr m)
add_test(NAME cqf_mutation_tests COMMAND test_cqf_mutation)

# Reference model trace generator (C-side validation only)
add_executable(test_reference_model test_reference_model.c)
target_link_libraries(test_reference_model draugr m)
add_test(NAME reference_model_tests COMMAND test_reference_model)

# Concurrent filter test
add_executable(test_htc_filter test_htc_filter.c)
target_link_libraries(test_htc_filter draugr m)
add_test(NAME htc_filter_tests COMMAND test_htc_filter)

# Property-based AMQ filter tests
add_executable(test_amq_property test_amq_property.c)
target_link_libraries(test_amq_property draugr m)
add_test(NAME amq_property_tests COMMAND test_amq_property)

# htc_kv high-level key-value wrapper
add_executable(test_htc_kv test_htc_kv.c)
target_link_libraries(test_htc_kv draugr m)
add_test(NAME htc_kv_tests COMMAND test_htc_kv)

add_executable(test_htc_kv_property test_htc_kv_property.c)
target_link_libraries(test_htc_kv_property draugr m)
add_test(NAME htc_kv_property_tests COMMAND test_htc_kv_property)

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

add_executable(test_oom test_oom.c)
target_sources(test_oom PRIVATE ${WRAP_TEST_COMMON})
target_include_directories(test_oom PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_compile_definitions(test_oom PRIVATE DRAUGR_USE_MALLOC)
target_link_options(test_oom PRIVATE -Wl,--wrap,malloc,--wrap,calloc,--wrap,realloc,--wrap,free)
target_link_libraries(test_oom m)
add_test(NAME ht_oom_tests COMMAND test_oom)

add_executable(test_bugs test_bugs.c)
target_sources(test_bugs PRIVATE ${WRAP_TEST_COMMON})
target_include_directories(test_bugs PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_compile_definitions(test_bugs PRIVATE DRAUGR_USE_MALLOC)
target_link_options(test_bugs PRIVATE -Wl,--wrap,malloc,--wrap,calloc,--wrap,realloc,--wrap,free)
target_link_libraries(test_bugs m)
add_test(NAME ht_bugs_tests COMMAND test_bugs)

# Property-based hash table testing (uses --wrap allocator interception)
add_executable(test_property test_property.c)
target_sources(test_property PRIVATE ${WRAP_TEST_COMMON})
target_include_directories(test_property PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_compile_definitions(test_property PRIVATE DRAUGR_USE_MALLOC)
target_link_options(test_property PRIVATE -Wl,--wrap,malloc,--wrap,calloc,--wrap,realloc,--wrap,free)
target_link_libraries(test_property m)
add_test(NAME ht_property_tests COMMAND test_property)

set(PROPERTY_UTILS property_utils.c)

add_executable(test_property_a test_property_a.c ${PROPERTY_UTILS})
target_sources(test_property_a PRIVATE ${WRAP_TEST_COMMON})
target_include_directories(test_property_a PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_compile_definitions(test_property_a PRIVATE DRAUGR_USE_MALLOC)
target_link_options(test_property_a PRIVATE -Wl,--wrap,malloc,--wrap,calloc,--wrap,realloc,--wrap,free)
target_link_libraries(test_property_a m)
add_test(NAME ht_property_tests_a COMMAND test_property_a)

add_executable(test_property_c test_property_c.c ${PROPERTY_UTILS})
target_sources(test_property_c PRIVATE ${WRAP_TEST_COMMON})
target_include_directories(test_property_c PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_compile_definitions(test_property_c PRIVATE DRAUGR_USE_MALLOC)
target_link_options(test_property_c PRIVATE -Wl,--wrap,malloc,--wrap,calloc,--wrap,realloc,--wrap,free)
target_link_libraries(test_property_c m)
add_test(NAME ht_property_tests_c COMMAND test_property_c)

add_executable(test_property_b test_property_b.c ${PROPERTY_UTILS})
target_sources(test_property_b PRIVATE ${WRAP_TEST_COMMON})
target_include_directories(test_property_b PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_compile_definitions(test_property_b PRIVATE DRAUGR_USE_MALLOC)
target_link_options(test_property_b PRIVATE -Wl,--wrap,malloc,--wrap,calloc,--wrap,realloc,--wrap,free)
target_link_libraries(test_property_b m)
add_test(NAME ht_property_tests_b COMMAND test_property_b)

# Fault injection tests — M4, A1-A3, R3 (--wrap intercepts allocators)
set(FI_TEST_SOURCES ../src/htc.c ../src/htc_kv.c ${WRAP_TEST_COMMON})
add_executable(test_fault_injection test_fault_injection.c)
target_sources(test_fault_injection PRIVATE ${FI_TEST_SOURCES})
target_include_directories(test_fault_injection PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_compile_definitions(test_fault_injection PRIVATE DRAUGR_USE_MALLOC)
target_link_options(test_fault_injection PRIVATE -Wl,--wrap,malloc,--wrap,calloc,--wrap,realloc,--wrap,free)
target_link_libraries(test_fault_injection m pthread)
add_test(NAME fault_injection_tests COMMAND test_fault_injection)

add_executable(test_next_pow2 test_next_pow2.c ../src/util.c)
target_include_directories(test_next_pow2 PRIVATE ${CMAKE_SOURCE_DIR}/include)
add_test(NAME next_pow2_tests COMMAND test_next_pow2)
