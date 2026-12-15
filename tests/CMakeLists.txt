# ─── Test Pipeline Module ───────────────────────────────────────────
include("${CMAKE_SOURCE_DIR}/cmake/TestPipeline.cmake")
find_program(CBMC_EXECUTABLE cbmc NO_CACHE)

# ─── Helper ─────────────────────────────────────────────────────────
# Build a test program without registering a no-argument invocation.
function(dr_add_test_program NAME)
    cmake_parse_arguments(TEST "NO_DRAUGR" "" "SRCS;COMPILE_OPTS;LINK_OPTS" ${ARGN})
    add_executable(test_${NAME} ${TEST_SRCS})
    target_compile_options(test_${NAME} PRIVATE -UNDEBUG)
    if(NAME MATCHES "^bcf")
        target_compile_options(test_${NAME} PRIVATE
            -Wall -Wextra -Wunused -Werror -pedantic)
    endif()
    if(DRAUGR_USE_MALLOC)
        target_compile_definitions(test_${NAME} PRIVATE DRAUGR_USE_MALLOC)
    endif()
    draugr_apply_sanitizer(test_${NAME})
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
    if(NOT TEST_NO_DRAUGR)
        target_link_libraries(test_${NAME} draugr)
    endif()
endfunction()

function(dr_add_test NAME)
    dr_add_test_program(${NAME} ${ARGN})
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
add_test(NAME ht_cache COMMAND test_ht_combined --cache)
set_tests_properties(ht_cache PROPERTIES LABELS "ht;unit-fast")
add_test(NAME ht_arena COMMAND test_ht_combined --arena)
set_tests_properties(ht_arena PROPERTIES LABELS "ht;unit-fast")
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    target_compile_definitions(test_ht_combined
        PRIVATE DRAUGR_HT_CALLBACK_GUARD_TESTS)
endif()
dr_add_test(ht_distance SRCS test_ht_distance.c)
dr_add_test(ht_churn SRCS test_ht_churn.c)
dr_add_test(ht_zombie SRCS test_ht_zombie.c ${PROJECT_SOURCE_DIR}/src/ht.c
    COMPILE_OPTS -DDRAUGR_HT_WORK_COUNTERS)
if(NOT DRAUGR_USE_MALLOC)
    target_compile_definitions(test_ht_zombie PRIVATE DRAUGR_HT_ARENA_FAULT_TESTS)
    target_link_options(test_ht_zombie PRIVATE
        -Wl,--wrap=arena_alloc_aligned,--wrap=arena_free_aligned)
endif()
set_tests_properties(ht_zombie PROPERTIES LABELS "ht;property-fast")
set_tests_properties(ht_churn PROPERTIES LABELS "ht;unit-fast")
set_tests_properties(ht_distance PROPERTIES LABELS "ht;unit-fast" TIMEOUT 30)
if(CBMC_EXECUTABLE)
    add_test(NAME cbmc_ht_zombie
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/cbmc_test_runner.sh
            "${CBMC_EXECUTABLE}" ${CMAKE_CURRENT_SOURCE_DIR}/cbmc_ht_zombie.c
            -DDRAUGR_HT_WORK_COUNTERS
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
dr_add_test(ht_ecrd SRCS test_ht_ecrd_core.c)
dr_add_test(ecrd_regressions SRCS test_ht_ecrd_core.c)
find_program(ECRD_APPLICATION_LOG_PYTHON NAMES python3 REQUIRED)
dr_add_test(ecrd_telemetry_fixture SRCS test_ht_ecrd_modes.c ../src/ht_ecrd.c)
target_compile_definitions(test_ecrd_telemetry_fixture PRIVATE
    ECRD_TEST_TELEMETRY_FIXTURE HT_ECRD_TELEMETRY)
set_tests_properties(ecrd_telemetry_fixture PROPERTIES LABELS "ecrd;unit-fast")
add_test(NAME ecrd_application_log
    COMMAND ${ECRD_APPLICATION_LOG_PYTHON}
            ${CMAKE_CURRENT_SOURCE_DIR}/check_ecrd_application_log.py
            $<TARGET_FILE:test_ecrd_telemetry_fixture>)
set_tests_properties(ecrd_application_log PROPERTIES LABELS "ecrd;unit-fast")
foreach(ECRD_ABI_LIBRARY 0 1)
    add_library(ecrd_request_abi_library_${ECRD_ABI_LIBRARY} OBJECT
        test_ht_ecrd_modes.c)
    target_include_directories(ecrd_request_abi_library_${ECRD_ABI_LIBRARY}
        PRIVATE ${CMAKE_SOURCE_DIR}/include)
    target_compile_options(ecrd_request_abi_library_${ECRD_ABI_LIBRARY}
        PRIVATE -UNDEBUG)
    target_compile_definitions(ecrd_request_abi_library_${ECRD_ABI_LIBRARY}
        PRIVATE ECRD_TEST_REQUEST_ABI_LIBRARY
                ECRD_ABI_LIBRARY_TELEMETRY=${ECRD_ABI_LIBRARY})
    if(DRAUGR_USE_MALLOC)
        target_compile_definitions(ecrd_request_abi_library_${ECRD_ABI_LIBRARY}
            PRIVATE DRAUGR_USE_MALLOC)
    endif()
    draugr_apply_sanitizer_compile(
        ecrd_request_abi_library_${ECRD_ABI_LIBRARY})
    if(ENABLE_COVERAGE)
        target_compile_options(ecrd_request_abi_library_${ECRD_ABI_LIBRARY}
            PRIVATE -O0 -g --coverage)
    endif()

    foreach(ECRD_ABI_CALLER 0 1)
        set(ECRD_ABI_TEST ecrd_request_abi_${ECRD_ABI_LIBRARY}_${ECRD_ABI_CALLER})
        dr_add_test(${ECRD_ABI_TEST}
            SRCS test_ht_ecrd_modes.c
                 $<TARGET_OBJECTS:ecrd_request_abi_library_${ECRD_ABI_LIBRARY}>)
        target_compile_definitions(test_${ECRD_ABI_TEST} PRIVATE
            ECRD_TEST_REQUEST_ABI_CALLER ECRD_ABI_CALLER_TELEMETRY=${ECRD_ABI_CALLER})
        if(ECRD_ABI_CALLER)
            target_compile_definitions(test_${ECRD_ABI_TEST} PRIVATE HT_ECRD_TELEMETRY)
        else()
            target_compile_options(test_${ECRD_ABI_TEST} PRIVATE -UHT_ECRD_TELEMETRY)
        endif()
        set_tests_properties(${ECRD_ABI_TEST} PROPERTIES LABELS "ecrd;unit-fast")
    endforeach()
endforeach()
target_compile_definitions(test_ecrd_regressions PRIVATE
    ECRD_TEST_REGRESSIONS HT_ECRD_BENCH HT_ECRD_TELEMETRY HT_ECRD_DEBUG)
set_tests_properties(ecrd_regressions PROPERTIES LABELS "ecrd;unit-fast"
    FIXTURES_SETUP ecrd_unit_gate)
target_sources(test_ht_ecrd PRIVATE ../src/ht_ecrd.c)
target_compile_definitions(
    test_ht_ecrd
    PRIVATE HT_ECRD_BENCH HT_ECRD_TELEMETRY HT_ECRD_DEBUG)
target_link_libraries(test_ht_ecrd pthread)
target_link_options(test_ht_ecrd PRIVATE -Wl,--wrap,ht_bare_remove_val)
set_tests_properties(
    ht_ecrd
    PROPERTIES LABELS "ecrd;property-fast" FIXTURES_SETUP ecrd_unit_gate)
dr_add_test(ecrd_metamorphic SRCS test_ht_ecrd_properties.c)
target_sources(test_ecrd_metamorphic PRIVATE ../src/ht_ecrd.c)
target_compile_definitions(
    test_ecrd_metamorphic
    PRIVATE ECRD_TEST_METAMORPHIC HT_ECRD_BENCH HT_ECRD_DEBUG HT_ECRD_TELEMETRY)
set_tests_properties(
    ecrd_metamorphic
    PROPERTIES LABELS "ecrd;ht;property-fast" TIMEOUT 120
               FIXTURES_REQUIRED ecrd_unit_gate)
if(ENABLE_ASAN)
    # Preserve all 5,000 deterministic cases while bounding ASan quarantine
    # growth.  Cases are independent and retain no pointers across processes.
    foreach(ECRD_META_SHARD RANGE 0 4)
        math(EXPR ECRD_META_FIRST "${ECRD_META_SHARD} * 1000")
        add_test(
            NAME ecrd_metamorphic_large_${ECRD_META_SHARD}
            COMMAND test_ecrd_metamorphic --seed 0
                    --first-case ${ECRD_META_FIRST} --cases 1000)
        set_tests_properties(
            ecrd_metamorphic_large_${ECRD_META_SHARD}
            PROPERTIES
                DEPENDS ecrd_metamorphic
                LABELS "ecrd;ht;property-large"
                RESOURCE_LOCK ecrd_asan_metamorphic
                TIMEOUT 180)
    endforeach()
else()
    add_test(
        NAME ecrd_metamorphic_large
        COMMAND test_ecrd_metamorphic --seed 0 --cases 5000)
    set_tests_properties(
        ecrd_metamorphic_large
        PROPERTIES
            DEPENDS ecrd_metamorphic
            LABELS "ecrd;ht;property-large"
            TIMEOUT 600)
endif()
dr_add_test(ecrd_fuzz SRCS test_ht_ecrd_properties.c)
target_sources(test_ecrd_fuzz PRIVATE ../src/ht_ecrd.c)
target_compile_definitions(
    test_ecrd_fuzz PRIVATE ECRD_TEST_FUZZ HT_ECRD_BENCH HT_ECRD_DEBUG HT_ECRD_TELEMETRY)
set_tests_properties(
    ecrd_fuzz PROPERTIES LABELS "ecrd;ht;fuzz-fast" TIMEOUT 120
                         FIXTURES_REQUIRED ecrd_unit_gate)
add_test(
    NAME ecrd_fuzz_clustered_hash
    COMMAND test_ecrd_fuzz --seed 43 --operations 10000)
add_test(
    NAME ecrd_fuzz_constant_hash
    COMMAND test_ecrd_fuzz --seed 44 --operations 10000)
set_tests_properties(
    ecrd_fuzz_clustered_hash
    ecrd_fuzz_constant_hash
    PROPERTIES LABELS "ecrd;ht;fuzz-fast" TIMEOUT 120
               FIXTURES_REQUIRED ecrd_unit_gate)
add_test(
    NAME ecrd_fuzz_large
    COMMAND test_ecrd_fuzz --seed 0 --operations 100000)
set_tests_properties(
    ecrd_fuzz_large
    PROPERTIES DEPENDS ecrd_fuzz LABELS "ecrd;ht;fuzz-large" TIMEOUT 600)
foreach(ECRD_PRESSURE_CAPACITY 1 8 16 32 64 512 4096)
    set(ECRD_PRESSURE_OPERATIONS 16384)
    if(ECRD_PRESSURE_CAPACITY GREATER 64)
        # Focused large-cache boundary test: fill once, then pressure it.
        math(EXPR ECRD_PRESSURE_OPERATIONS "${ECRD_PRESSURE_CAPACITY} + 1024")
    endif()
    add_test(NAME ecrd_pressure_${ECRD_PRESSURE_CAPACITY}
        COMMAND test_ecrd_fuzz --seed 42 --operations ${ECRD_PRESSURE_OPERATIONS}
                --capacity ${ECRD_PRESSURE_CAPACITY} --pressure 1)
    set_tests_properties(ecrd_pressure_${ECRD_PRESSURE_CAPACITY} PROPERTIES
        LABELS "ecrd;ht;fuzz-large" TIMEOUT 600
        FIXTURES_REQUIRED ecrd_unit_gate)
endforeach()
dr_add_test(ecrd_planner_oracle SRCS test_ht_ecrd_core.c)
target_sources(test_ecrd_planner_oracle PRIVATE ../src/ht_ecrd.c)
target_compile_definitions(
    test_ecrd_planner_oracle
    PRIVATE
        HT_ECRD_BENCH
        HT_ECRD_TELEMETRY
        HT_ECRD_DEBUG
        HT_ECRD_ORACLE_ONLY)
target_compile_options(
    test_ecrd_planner_oracle PRIVATE -Wno-unused-function)
target_link_libraries(test_ecrd_planner_oracle pthread)
set_tests_properties(
    ecrd_planner_oracle
    PROPERTIES LABELS "ecrd;ht;property-fast" TIMEOUT 120
               FIXTURES_REQUIRED ecrd_unit_gate)
add_test(
    NAME ecrd_planner_oracle_reject_zero_seed
    COMMAND test_ecrd_planner_oracle --seed 0 --cases 1)
add_test(
    NAME ecrd_planner_oracle_reject_zero_replay
    COMMAND test_ecrd_planner_oracle --replay=0:0)
set_tests_properties(
    ecrd_planner_oracle_reject_zero_seed
    ecrd_planner_oracle_reject_zero_replay
    PROPERTIES WILL_FAIL TRUE LABELS "ecrd;ht;unit-fast"
               FIXTURES_REQUIRED ecrd_unit_gate)
add_test(
    NAME ecrd_planner_oracle_large
    COMMAND test_ecrd_planner_oracle
            --seed 0xbb67ae8584caa73b --cases 5000)
set_tests_properties(
    ecrd_planner_oracle_large
    PROPERTIES
        DEPENDS ecrd_planner_oracle
        LABELS "ecrd;ht;property-large"
        TIMEOUT 120)
dr_add_test(ht_ecrd_no_telemetry SRCS test_ht_ecrd_modes.c)
target_sources(test_ht_ecrd_no_telemetry PRIVATE ../src/ht_ecrd.c)
target_compile_options(
    test_ht_ecrd_no_telemetry
    PRIVATE -UHT_ECRD_TELEMETRY -UHT_ECRD_BENCH)
target_compile_definitions(test_ht_ecrd_no_telemetry PRIVATE ECRD_TEST_NO_TELEMETRY)
set_tests_properties(
    ht_ecrd_no_telemetry
    PROPERTIES LABELS "ecrd;ht;unit-fast")
if(NOT HT_ECRD_TELEMETRY)
    add_test(
        NAME ecrd_release_symbols
        COMMAND ${CMAKE_COMMAND}
                -DNM=${CMAKE_NM}
                -DARCHIVE=$<TARGET_FILE:draugr>
                -P ${CMAKE_CURRENT_SOURCE_DIR}/check_ecrd_release_symbols.cmake)
    set_tests_properties(
        ecrd_release_symbols
        PROPERTIES LABELS "ecrd;ht;unit-fast")
endif()
dr_add_test(
    ecrd_policy_digest_release
    SRCS test_ht_ecrd_modes.c)
target_sources(
    test_ecrd_policy_digest_release PRIVATE ../src/ht_ecrd.c)
target_compile_options(
    test_ecrd_policy_digest_release
    PRIVATE -UHT_ECRD_TELEMETRY -UHT_ECRD_BENCH)
target_compile_definitions(
    test_ecrd_policy_digest_release PRIVATE
        ECRD_TEST_POLICY_DIGEST HT_ECRD_DEBUG)
dr_add_test(
    ecrd_policy_digest_telemetry
    SRCS test_ht_ecrd_modes.c)
target_sources(
    test_ecrd_policy_digest_telemetry PRIVATE ../src/ht_ecrd.c)
target_compile_definitions(
    test_ecrd_policy_digest_telemetry
    PRIVATE ECRD_TEST_POLICY_DIGEST HT_ECRD_DEBUG HT_ECRD_TELEMETRY)
set_tests_properties(
    ecrd_policy_digest_release
    ecrd_policy_digest_telemetry
    PROPERTIES LABELS "ecrd;ht;unit-fast")
add_test(
    NAME ecrd_policy_parity
    COMMAND ${CMAKE_COMMAND}
            -DRELEASE_EXE=$<TARGET_FILE:test_ecrd_policy_digest_release>
            -DTELEMETRY_EXE=$<TARGET_FILE:test_ecrd_policy_digest_telemetry>
            -P ${CMAKE_CURRENT_SOURCE_DIR}/check_ecrd_policy_parity.cmake)
set_tests_properties(
    ecrd_policy_parity
    PROPERTIES LABELS "ecrd;ht;unit-fast")
register_test_pipeline(ht
    UNIT_FAST    ht_combined
    UNIT_FAST    ht_ecrd
    UNIT_LARGE   ht_stress
)

# ─── HT Concurrency Tests ───────────────────────────────────────────
add_executable(test_htc_kv_stress test_htc_kv_stress.c)
target_compile_options(test_htc_kv_stress PRIVATE -UNDEBUG)
if(DRAUGR_USE_MALLOC)
    target_compile_definitions(test_htc_kv_stress PRIVATE DRAUGR_USE_MALLOC)
endif()
draugr_apply_sanitizer(test_htc_kv_stress)
target_link_libraries(test_htc_kv_stress draugr m pthread)
add_test(NAME htc_kv_stress COMMAND test_htc_kv_stress)
set_tests_properties(htc_kv_stress PROPERTIES LABELS "htc")

add_executable(test_htc_kv_collision test_htc_kv_collision.c
    ${CMAKE_SOURCE_DIR}/src/htc_kv.c)
target_compile_definitions(test_htc_kv_collision PRIVATE
    DRAUGR_HTC_TEST_FORCE_HASH)
target_compile_options(test_htc_kv_collision PRIVATE -UNDEBUG)
if(DRAUGR_USE_MALLOC)
    target_compile_definitions(test_htc_kv_collision PRIVATE DRAUGR_USE_MALLOC)
endif()
draugr_apply_sanitizer(test_htc_kv_collision)
target_link_libraries(test_htc_kv_collision draugr m pthread)
add_test(NAME htc_kv_collision COMMAND test_htc_kv_collision)
set_tests_properties(htc_kv_collision PROPERTIES LABELS "htc;unit-fast")

add_executable(test_htc_epoch_cutoff test_htc_epoch_cutoff.c
    ${CMAKE_SOURCE_DIR}/src/htc.c)
target_compile_definitions(test_htc_epoch_cutoff PRIVATE
    DRAUGR_HTC_TEST_EPOCH_CUTOFF)
target_compile_options(test_htc_epoch_cutoff PRIVATE -UNDEBUG)
if(DRAUGR_USE_MALLOC)
    target_compile_definitions(test_htc_epoch_cutoff PRIVATE DRAUGR_USE_MALLOC)
endif()
draugr_apply_sanitizer(test_htc_epoch_cutoff)
target_link_libraries(test_htc_epoch_cutoff draugr m pthread)
add_test(NAME htc_epoch_cutoff COMMAND test_htc_epoch_cutoff)
set_tests_properties(htc_epoch_cutoff PROPERTIES LABELS "htc;unit-fast")

add_executable(test_htc_read_view_pause test_htc_read_view_pause.c
    ${CMAKE_SOURCE_DIR}/src/htc.c)
target_compile_definitions(test_htc_read_view_pause PRIVATE
    DRAUGR_HTC_TEST_READ_TX_HOOK)
target_compile_options(test_htc_read_view_pause PRIVATE -UNDEBUG)
if(DRAUGR_USE_MALLOC)
    target_compile_definitions(test_htc_read_view_pause PRIVATE DRAUGR_USE_MALLOC)
endif()
draugr_apply_sanitizer(test_htc_read_view_pause)
target_link_libraries(test_htc_read_view_pause draugr m pthread)
add_test(NAME htc_read_view_pause COMMAND test_htc_read_view_pause)
set_tests_properties(htc_read_view_pause PROPERTIES
    LABELS "htc;unit-fast" TIMEOUT 10)

add_executable(test_htc_concurrency test_htc_concurrency.c)
target_compile_options(test_htc_concurrency PRIVATE -UNDEBUG)
if(DRAUGR_USE_MALLOC)
    target_compile_definitions(test_htc_concurrency PRIVATE DRAUGR_USE_MALLOC)
endif()
draugr_apply_sanitizer(test_htc_concurrency)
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
target_compile_definitions(test_arena PRIVATE DRAUGR_ARENA_TESTING)
if(DRAUGR_USE_MALLOC)
    target_compile_definitions(test_arena PRIVATE DRAUGR_USE_MALLOC)
endif()
draugr_apply_sanitizer(test_arena)
target_link_libraries(test_arena m Threads::Threads)
add_test(NAME arena COMMAND test_arena)

add_executable(test_arena_concurrent test_arena_concurrent.c)
target_sources(test_arena_concurrent PRIVATE ${CMAKE_SOURCE_DIR}/src/arena.c)
target_include_directories(test_arena_concurrent PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_compile_options(test_arena_concurrent PRIVATE -UNDEBUG)
if(DRAUGR_USE_MALLOC)
    target_compile_definitions(test_arena_concurrent PRIVATE DRAUGR_USE_MALLOC)
endif()
draugr_apply_sanitizer(test_arena_concurrent)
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
add_test(NAME vacuum_filter COMMAND test_filter_combined --vacuum)
add_test(NAME amq_filters COMMAND test_filter_combined --amq)
dr_add_test(filter_large_geometry NO_DRAUGR SRCS
    test_filter_large_geometry.c ../src/cuckoo_filter.c ../src/vacuum_filter.c
    # Keep fortified libc wrappers from bypassing the allocation shims.
    COMPILE_OPTS -U_FORTIFY_SOURCE
    -Dcalloc=large_filter_test_calloc -Dmemset=large_filter_test_memset)
target_include_directories(test_filter_large_geometry PRIVATE ../include)
target_link_libraries(test_filter_large_geometry PRIVATE m)
set_tests_properties(filter_large_geometry PROPERTIES LABELS "filters;unit-fast")
add_test(NAME cqf_filter COMMAND test_filter_combined --cqf)
dr_add_test(cqf_occupancy SRCS test_cqf_occupancy.c)
set_tests_properties(cqf_occupancy PROPERTIES LABELS "filters;unit-fast")
dr_add_test(qf_block_index NO_DRAUGR SRCS test_qf_block_index.c)
set_tests_properties(qf_block_index PROPERTIES LABELS "filters;unit-fast")
dr_add_test(qf_mutation_indexes SRCS test_qf_mutation_indexes.c)
set_tests_properties(qf_mutation_indexes PROPERTIES LABELS "filters;property-fast")
dr_add_test(quotient_allocation_bounds NO_DRAUGR SRCS
    test_quotient_allocation_bounds.c ../src/cqf_filter.c ../src/memento_filter.c
    COMPILE_OPTS -Dmalloc=quotient_test_malloc)
target_include_directories(test_quotient_allocation_bounds PRIVATE ../include)
target_link_libraries(test_quotient_allocation_bounds PRIVATE m)
set_tests_properties(quotient_allocation_bounds PROPERTIES
    TIMEOUT 10 LABELS "filters;unit-fast")
dr_add_test(infinifilter SRCS test_infinifilter.c)
set_tests_properties(infinifilter PROPERTIES LABELS "filters;unit-fast")
dr_add_test(memento_filter SRCS test_memento_filter.c)
set_tests_properties(memento_filter PROPERTIES LABELS "filters;unit-fast")
dr_add_test(bloom_filter SRCS test_bloom_filter.c)
set_tests_properties(bloom_filter PROPERTIES LABELS "filters;unit-fast")
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    dr_add_test(bloom_float_bounds NO_DRAUGR SRCS test_bloom_filter.c ../src/bloom_filter.c
        COMPILE_OPTS -fsanitize=float-cast-overflow -fno-sanitize-recover=float-cast-overflow
        LINK_OPTS -fsanitize=float-cast-overflow)
    target_include_directories(test_bloom_float_bounds PRIVATE ../include)
    target_link_libraries(test_bloom_float_bounds PRIVATE m)
    set_tests_properties(bloom_float_bounds PROPERTIES LABELS "filters;unit-fast")
endif()
dr_add_test(alloc SRCS test_alloc.c)
dr_add_test(alloc_malloc SRCS test_alloc.c COMPILE_OPTS -DDRAUGR_USE_MALLOC)
set_tests_properties(alloc alloc_malloc PROPERTIES
    LABELS "alloc;arena;unit-fast"
    ENVIRONMENT "ASAN_OPTIONS=allocator_may_return_null=1")
dr_add_test(rsqf_cqf_compare SRCS test_rsqf_cqf_compare.c)
set_tests_properties(rsqf_cqf_compare PROPERTIES LABELS "filters;unit-large")

# rsqf: standalone with timeout
add_executable(test_rsqf test_rsqf.c)
target_link_libraries(test_rsqf draugr)
target_compile_options(test_rsqf PRIVATE -UNDEBUG)
draugr_apply_sanitizer(test_rsqf)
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
dr_add_test(htc_correctness_regressions SRCS test_htc_correctness_regressions.c)
set_tests_properties(htc_correctness_regressions PROPERTIES LABELS "htc;unit-fast")

# ─── Fast/Large variants for fuzz and property ──────────────────────
# Fuzz fast: fixed seed (42), short run (10000 ops)
add_test(NAME fuzz_fast_vacuum  COMMAND test_vacuum_fuzz  42 10000)
set_tests_properties(fuzz_fast_vacuum  PROPERTIES LABELS "filters;fuzz-fast")

add_test(NAME fuzz_fast_qf  COMMAND test_qf_fuzz_combined  42 1000)
set_tests_properties(fuzz_fast_qf  PROPERTIES LABELS "filters;fuzz-fast")

# Fuzz large: fixed seed (0), long run (100000 ops)
add_test(NAME fuzz_large_vacuum  COMMAND test_vacuum_fuzz  0 100000)
set_tests_properties(fuzz_large_vacuum  PROPERTIES LABELS "filters;fuzz-large")

add_test(NAME fuzz_large_qf  COMMAND test_qf_fuzz_combined  0 10000)
set_tests_properties(fuzz_large_qf  PROPERTIES LABELS "filters;fuzz-large")

# Property fast: fixed seed (42), short run (50 runs)
add_test(NAME property_fast_amq  COMMAND test_amq_property 50 42)
set_tests_properties(property_fast_amq  PROPERTIES LABELS "filters;property-fast")

# Property large: fixed seed (0), long run (5000 runs)
add_test(NAME property_large_amq  COMMAND test_amq_property 5000 0)
set_tests_properties(property_large_amq  PROPERTIES LABELS "filters;property-large")

# ─── Utility test ───────────────────────────────────────────────────
add_executable(test_util test_util.c ../src/util.c)
target_include_directories(test_util PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_compile_options(test_util PRIVATE -UNDEBUG)
draugr_apply_sanitizer(test_util)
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
target_compile_definitions(test_ht_wrap_combined PRIVATE DRAUGR_USE_MALLOC DRAUGR_HT_WORK_COUNTERS)
target_compile_options(test_ht_wrap_combined PRIVATE -UNDEBUG -fno-builtin-memmove)
draugr_apply_sanitizer(test_ht_wrap_combined)
if(ENABLE_COVERAGE)
    target_compile_options(test_ht_wrap_combined PRIVATE -O0 -g --coverage)
    target_link_options(test_ht_wrap_combined PRIVATE --coverage)
endif()
target_link_options(test_ht_wrap_combined PRIVATE
    -Wl,--wrap,malloc,--wrap,calloc,--wrap,realloc,--wrap,free,--wrap,memmove)
target_link_libraries(test_ht_wrap_combined m pthread)
add_test(NAME ht_wrap_combined COMMAND test_ht_wrap_combined)
set_tests_properties(ht_wrap_combined PROPERTIES LABELS "ht")

# Keep the E-CRD sanitizer/fault gate independent from the much larger shared
# HT property binary.  The full HT suite still selects both through label ht.
add_executable(
    test_ecrd_fault_injection
    test_ht_ecrd_faults.c
    property_utils.c
    ../src/ht_ecrd.c
    ${WRAP_TEST_COMMON})
target_include_directories(
    test_ecrd_fault_injection PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_compile_definitions(
    test_ecrd_fault_injection
    PRIVATE DRAUGR_USE_MALLOC HT_ECRD_BENCH HT_ECRD_TELEMETRY HT_ECRD_DEBUG)
target_compile_options(test_ecrd_fault_injection PRIVATE -UNDEBUG)
draugr_apply_sanitizer(test_ecrd_fault_injection)
if(ENABLE_COVERAGE)
    target_compile_options(
        test_ecrd_fault_injection PRIVATE -O0 -g --coverage)
    target_link_options(test_ecrd_fault_injection PRIVATE --coverage)
endif()
target_link_options(
    test_ecrd_fault_injection
    PRIVATE
        -Wl,--wrap,malloc,--wrap,calloc,--wrap,realloc,--wrap,free
        -Wl,--wrap,ht_bare_insert,--wrap,ht_bare_remove_val)
target_link_libraries(test_ecrd_fault_injection m pthread)
add_test(NAME ecrd_fault_injection COMMAND test_ecrd_fault_injection)
set_tests_properties(
    ecrd_fault_injection
    PROPERTIES LABELS "ecrd;ht;unit-fast" FIXTURES_SETUP ecrd_unit_gate)

# Keep calls to wrapped functions unresolved until the linker sees them.
# Disable LTO only when compiling these tests. Clang still needs its LTO
# link flags to read bitcode from the benchmark build of libdraugr.
foreach(wrapper_test IN ITEMS test_ht_zombie test_ht_ecrd
                              test_ht_wrap_combined test_ecrd_fault_injection)
    target_compile_options(${wrapper_test} PRIVATE
        $<$<COMPILE_LANG_AND_ID:C,GNU,Clang,AppleClang>:-fno-lto>)
endforeach()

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

add_test(NAME cbmc_runner_verdicts
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/test_cbmc_runner.sh ${CBMC_RUNNER})
set_tests_properties(cbmc_runner_verdicts PROPERTIES LABELS "unit-fast")

set(CBMC_TESTS_DISABLED OFF)
if(NOT CBMC_EXECUTABLE OR "${CBMC_EXECUTABLE}" MATCHES "NOTFOUND")
    set(CBMC_TESTS_DISABLED ON)
    message(WARNING "CBMC not found — skipping CBMC tests")
endif()

if(NOT CBMC_TESTS_DISABLED)

# ── E-CRD arithmetic ──────────────────────────────────────────────────────
foreach(ECRD_PROOF planning_limits checked_add checked_mul evidence common_decay saturation hysteresis)
    string(TOUPPER "${ECRD_PROOF}" ECRD_PROOF_UPPER)
    set(ECRD_PROOF_UNWIND 4)
    set(ECRD_PROOF_EXTRA_ARGS)
    add_test(NAME cbmc_ecrd_${ECRD_PROOF}
        COMMAND ${CBMC_RUNNER} "${CBMC_EXECUTABLE}"
                -D__CBMC__
                -DHT_ECRD_CBMC_PROVE_${ECRD_PROOF_UPPER}
                --unwind ${ECRD_PROOF_UNWIND} --unwinding-assertions
                --bounds-check --pointer-check --div-by-zero-check
                --float-overflow-check --nan-check
                ${ECRD_PROOF_EXTRA_ARGS}
                -I${CMAKE_SOURCE_DIR}/src
                ${CMAKE_SOURCE_DIR}/tests/cbmc_ecrd.c
                --function main)
    set(ECRD_PROOF_TIER verification-fast)
    if(ECRD_PROOF STREQUAL "checked_mul")
        set(ECRD_PROOF_TIER verification-large)
    endif()
    set_tests_properties(cbmc_ecrd_${ECRD_PROOF}
        PROPERTIES LABELS "ecrd;verification;${ECRD_PROOF_TIER}" TIMEOUT 900)
endforeach()

# Mutation controls demonstrate that each harness detects the corresponding
# arithmetic defect rather than passing vacuously.
add_test(NAME cbmc_ecrd_mutation_planning_limits
    COMMAND ${CBMC_RUNNER} --expect-failure "${CBMC_EXECUTABLE}"
            -D__CBMC__ -DHT_ECRD_CBMC_PROVE_PLANNING_LIMITS
            -DHT_ECRD_CBMC_MUTATE_PLANNING_LIMITS
            --unwind 4 --unwinding-assertions --bounds-check --pointer-check
            ${CMAKE_SOURCE_DIR}/tests/cbmc_ecrd.c --function main)
set_tests_properties(cbmc_ecrd_mutation_planning_limits PROPERTIES
    LABELS "ecrd;verification;verification-fast" TIMEOUT 900)
add_test(NAME cbmc_ecrd_mutation_checked_add
    COMMAND ${CBMC_RUNNER} --expect-failure "${CBMC_EXECUTABLE}"
            -D__CBMC__ -DHT_ECRD_CBMC_PROVE_CHECKED_ADD
            -DHT_ECRD_CBMC_MUTATE_CHECKED_ADD
            --bounds-check --pointer-check --unsigned-overflow-check
            -I${CMAKE_SOURCE_DIR}/src
            ${CMAKE_SOURCE_DIR}/tests/cbmc_ecrd.c --function main)
add_test(NAME cbmc_ecrd_mutation_checked_mul
    COMMAND ${CBMC_RUNNER} --expect-failure "${CBMC_EXECUTABLE}"
            -D__CBMC__ -DHT_ECRD_CBMC_PROVE_CHECKED_MUL
            -DHT_ECRD_CBMC_MUTATE_CHECKED_MUL
            --bounds-check --pointer-check
            -I${CMAKE_SOURCE_DIR}/src
            ${CMAKE_SOURCE_DIR}/tests/cbmc_ecrd.c --function main)
add_test(NAME cbmc_ecrd_mutation_evidence
    COMMAND ${CBMC_RUNNER} --expect-failure "${CBMC_EXECUTABLE}"
            -D__CBMC__ -DHT_ECRD_CBMC_PROVE_EVIDENCE
            -DHT_ECRD_CBMC_MUTATE_EVIDENCE_REBASE
            --bounds-check --pointer-check
            -I${CMAKE_SOURCE_DIR}/src
            ${CMAKE_SOURCE_DIR}/tests/cbmc_ecrd.c --function main)
foreach(ECRD_MUTATION common_decay saturation)
    string(TOUPPER "${ECRD_MUTATION}" ECRD_MUTATION_UPPER)
    add_test(NAME cbmc_ecrd_mutation_${ECRD_MUTATION}
        COMMAND ${CBMC_RUNNER} --expect-failure "${CBMC_EXECUTABLE}"
                -D__CBMC__
                -DHT_ECRD_CBMC_PROVE_${ECRD_MUTATION_UPPER}
                -DHT_ECRD_CBMC_MUTATE_${ECRD_MUTATION_UPPER}
                --unwind 4 --unwinding-assertions
                --bounds-check --pointer-check --div-by-zero-check
                -I${CMAKE_SOURCE_DIR}/src
                ${CMAKE_SOURCE_DIR}/tests/cbmc_ecrd.c --function main)
    set_tests_properties(cbmc_ecrd_mutation_${ECRD_MUTATION}
        PROPERTIES LABELS "ecrd;verification;verification-fast;mutation"
                   TIMEOUT 900)
endforeach()
add_test(NAME cbmc_ecrd_mutation_hysteresis
    COMMAND ${CBMC_RUNNER} --expect-failure "${CBMC_EXECUTABLE}"
            -D__CBMC__ -DHT_ECRD_CBMC_PROVE_HYSTERESIS
            -DHT_ECRD_CBMC_MUTATE_HYSTERESIS
            --bounds-check --pointer-check
            -I${CMAKE_SOURCE_DIR}/src
            ${CMAKE_SOURCE_DIR}/tests/cbmc_ecrd.c --function main)
set_tests_properties(
    cbmc_ecrd_mutation_checked_add
    cbmc_ecrd_mutation_checked_mul
    cbmc_ecrd_mutation_evidence
    cbmc_ecrd_mutation_hysteresis
    PROPERTIES LABELS "ecrd;verification;verification-fast;mutation" TIMEOUT 900)

# Exact two-level objective over one visible MAIN and one visible VICTIM
# residents.  This is intentionally a policy-arithmetic model, not a model of
# ht_bare or the full cache implementation.
add_test(NAME cbmc_ecrd_tiny_admission
    COMMAND ${CBMC_RUNNER} "${CBMC_EXECUTABLE}"
            -D__CBMC__ -DHT_ECRD_CBMC_PROVE_ADMISSION
            --unwind 10 --unwinding-assertions
            --bounds-check --pointer-check --div-by-zero-check
            ${CMAKE_SOURCE_DIR}/tests/cbmc_ecrd.c --function main)
add_test(NAME cbmc_ecrd_mutation_admission_objective
    COMMAND ${CBMC_RUNNER} --expect-failure "${CBMC_EXECUTABLE}"
            -D__CBMC__ -DHT_ECRD_CBMC_PROVE_ADMISSION
            -DHT_ECRD_CBMC_MUTATE_ADMISSION_OBJECTIVE
            --unwind 10 --unwinding-assertions
            --bounds-check --pointer-check --div-by-zero-check
            ${CMAKE_SOURCE_DIR}/tests/cbmc_ecrd.c --function main)
set_tests_properties(
    cbmc_ecrd_tiny_admission
    cbmc_ecrd_mutation_admission_objective
    PROPERTIES LABELS "ecrd;verification;verification-large" TIMEOUT 900)


# ── HTc CBMC models ──
add_test(NAME cbmc_htc_core
    COMMAND ${CBMC_RUNNER} "${CBMC_EXECUTABLE}"
            -D__CBMC__ --unwind 4 --unwinding-assertions
            --bounds-check --pointer-check
            ${CMAKE_SOURCE_DIR}/tests/cbmc_cuckoo_model.c --function main
)
set_tests_properties(cbmc_htc_core PROPERTIES LABELS "htc;verification")

add_test(NAME cbmc_htc_extended
    COMMAND ${CBMC_RUNNER} "${CBMC_EXECUTABLE}"
            -D__CBMC__ --unwind 10 --unwinding-assertions
            --bounds-check --pointer-check
            ${CMAKE_SOURCE_DIR}/tests/cbmc_htc_extended.c --function main
)
set_tests_properties(cbmc_htc_extended PROPERTIES LABELS "htc;verification")

add_test(NAME cbmc_htc_concurrent
    COMMAND ${CBMC_RUNNER} "${CBMC_EXECUTABLE}"
            -D__CBMC__ --unwind 14 --unwinding-assertions --bounds-check
            ${CMAKE_SOURCE_DIR}/tests/cbmc_htc_concurrent.c --function main
)
set_tests_properties(cbmc_htc_concurrent PROPERTIES LABELS "htc;verification")

# Production-linked refinement slices. The primitive proof uses production
# container sizes. The public proof checks lookup through committed immutable
# read images. The insertion slice uses deterministic CBMC heap objects so it
# can execute the production direct-insert, duplicate, and find sequence;
# allocator failure and retirement remain separate native obligations. A
# negative control confirms that the successful sequence is reachable.
add_test(NAME cbmc_htc_production_primitives
    COMMAND ${CBMC_RUNNER} "${CBMC_EXECUTABLE}"
            -D__CBMC__ -DDRAUGR_USE_MALLOC
            --unwind 4 --unwinding-assertions --bounds-check --pointer-check
            -I${CMAKE_SOURCE_DIR}/include
            ${CMAKE_SOURCE_DIR}/tests/cbmc_htc_production.c
            ${CMAKE_SOURCE_DIR}/src/htc.c --function main
)
add_test(NAME cbmc_htc_public
    COMMAND ${CBMC_RUNNER} "${CBMC_EXECUTABLE}"
            -D__CBMC__ -DHTC_CBMC_SMALL_BOUNDS -DDRAUGR_USE_MALLOC
            --unwind 5 --unwinding-assertions --bounds-check --pointer-check
            -I${CMAKE_SOURCE_DIR}/include
            ${CMAKE_SOURCE_DIR}/tests/cbmc_htc_public.c
            ${CMAKE_SOURCE_DIR}/src/htc.c --function main
)
add_test(NAME cbmc_htc_read_view
    COMMAND ${CBMC_RUNNER} "${CBMC_EXECUTABLE}"
            -D__CBMC__ -DHTC_CBMC_SMALL_BOUNDS -DDRAUGR_USE_MALLOC
            --unwind 3 --unwinding-assertions --bounds-check --pointer-check
            -I${CMAKE_SOURCE_DIR}/include
            ${CMAKE_SOURCE_DIR}/tests/cbmc_htc_read_view.c --function main
)
add_test(NAME cbmc_htc_insert
    COMMAND ${CBMC_RUNNER} "${CBMC_EXECUTABLE}"
            -D__CBMC__ -DHTC_CBMC_SMALL_BOUNDS -DDRAUGR_USE_MALLOC
            --unwind 9 --unwinding-assertions --bounds-check --pointer-check
            -I${CMAKE_SOURCE_DIR}/include
            ${CMAKE_SOURCE_DIR}/tests/cbmc_htc_insert.c --function main
)
add_test(NAME cbmc_htc_insert_reachability
    COMMAND ${CBMC_RUNNER} --expect-failure --expect-property
            htc_insert_success_reachable "${CBMC_EXECUTABLE}"
            -D__CBMC__ -DHTC_CBMC_SMALL_BOUNDS
            -DHTC_CBMC_INSERT_REACHABILITY -DDRAUGR_USE_MALLOC
            --unwind 9 --unwinding-assertions --bounds-check --pointer-check
            -I${CMAKE_SOURCE_DIR}/include
            ${CMAKE_SOURCE_DIR}/tests/cbmc_htc_insert.c --function main
)
set_tests_properties(cbmc_htc_production_primitives cbmc_htc_public
    cbmc_htc_read_view cbmc_htc_insert cbmc_htc_insert_reachability PROPERTIES
    LABELS "htc;verification" TIMEOUT 120 RUN_SERIAL TRUE
    ENVIRONMENT "CBMC_MEMORY_KB=3145728")

# Mutation tests — expect counterexamples
add_test(NAME cbmc_htc_mutation_skip_stash
    COMMAND ${CBMC_RUNNER} --expect-failure --expect-property
            htc_mutation_skip_stash_visibility "${CBMC_EXECUTABLE}"
            -D__CBMC__ -DMUTATION_SKIP_STASH --unwind 6
            --unwinding-assertions --bounds-check
            ${CMAKE_SOURCE_DIR}/tests/cbmc_htc_extended.c --function main
)
set_tests_properties(cbmc_htc_mutation_skip_stash PROPERTIES
    LABELS "htc;verification;mutation")

add_test(NAME cbmc_htc_mutation_allow_dup
    COMMAND ${CBMC_RUNNER} --expect-failure --expect-property
            htc_mutation_duplicate_multiplicity "${CBMC_EXECUTABLE}"
            -D__CBMC__ -DMUTATION_ALLOW_DUPLICATE --unwind 6
            --unwinding-assertions --bounds-check
            ${CMAKE_SOURCE_DIR}/tests/cbmc_htc_extended.c --function main
)
set_tests_properties(cbmc_htc_mutation_allow_dup PROPERTIES
    LABELS "htc;verification;mutation")

add_test(NAME cbmc_htc_mutation_remap
    COMMAND ${CBMC_RUNNER} --expect-failure --expect-property
            htc_mutation_remap_visibility "${CBMC_EXECUTABLE}"
            -D__CBMC__ -DMUTATION_FORGET_REMAP_INC --unwind 6
            --unwinding-assertions --bounds-check
            ${CMAKE_SOURCE_DIR}/tests/cbmc_htc_extended.c --function main
)
set_tests_properties(cbmc_htc_mutation_remap PROPERTIES
    LABELS "htc;verification;mutation")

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

# See tests/cbmc_quarantine/cbmc_cqf_rem_zero.c.

endif()  # NOT CBMC_TESTS_DISABLED

include(BCFTests.cmake)

# ─── Pipeline Wiring ────────────────────────────────────────────────
# HT pipeline: fast → large
register_test_pipeline(ht
    UNIT_FAST    ht_combined
    UNIT_FAST    ht_ecrd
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

if(ENABLE_COVERAGE)
    find_program(GCOVR_EXECUTABLE gcovr REQUIRED)
    set(_ecrd_benchmark_targets "")
    set(_ecrd_benchmark_objects "")
    if(TARGET test_ecrd_benchmark_workloads)
        set(_ecrd_benchmark_targets test_ecrd_benchmark_workloads bench_ecrd)
        set(_ecrd_benchmark_objects
            ${CMAKE_BINARY_DIR}/benchmarks/CMakeFiles/test_ecrd_benchmark_workloads.dir)
    endif()
    add_custom_target(ecrd_coverage
        COMMAND ${CMAKE_CTEST_COMMAND}
                --test-dir ${CMAKE_BINARY_DIR}
                --output-on-failure --parallel 4 -L ecrd -E "^cbmc_"
        COMMAND ${GCOVR_EXECUTABLE}
                --root ${CMAKE_SOURCE_DIR}
                --filter "src/ht_ecrd\\.c"
                --fail-under-line 92
                --fail-under-branch 75
                ${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/test_ht_ecrd.dir
                ${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/test_ecrd_regressions.dir
                ${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/test_ecrd_metamorphic.dir
                ${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/test_ecrd_fuzz.dir
                ${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/test_ecrd_planner_oracle.dir
                ${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/test_ht_ecrd_no_telemetry.dir
                ${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/test_ecrd_policy_digest_release.dir
                ${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/test_ecrd_policy_digest_telemetry.dir
                ${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/test_ecrd_fault_injection.dir/__/src
                ${_ecrd_benchmark_objects}
        DEPENDS
            test_ht_ecrd
            test_ecrd_regressions
            test_ecrd_telemetry_fixture
            test_ecrd_request_abi_0_0
            test_ecrd_request_abi_0_1
            test_ecrd_request_abi_1_0
            test_ecrd_request_abi_1_1
            test_ecrd_fault_injection
            test_ecrd_metamorphic
            test_ecrd_fuzz
            test_ecrd_planner_oracle
            test_ht_ecrd_no_telemetry
            test_ecrd_policy_digest_release
            test_ecrd_policy_digest_telemetry
            ${_ecrd_benchmark_targets}
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        USES_TERMINAL
        COMMENT "Run E-CRD tests and enforce 92% line / 75% branch coverage")
endif()
