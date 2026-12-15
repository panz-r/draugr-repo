# Each registration owns its labels and timeout. Independent BCF tests
# can run concurrently. Keep cold-start races in separate processes.
include(BCFTestTargets.cmake)

dr_add_test(bcf_gate NO_DRAUGR SRCS
    test_bcf_gate.c ${CMAKE_SOURCE_DIR}/src/bcf_gate.c)
target_link_libraries(test_bcf_gate PRIVATE Threads::Threads)
target_compile_definitions(test_bcf_gate PRIVATE DRAUGR_BCF_GATE_TESTING)
set_tests_properties(bcf_gate PROPERTIES LABELS "bcf;unit-fast" TIMEOUT 60)
dr_add_test(bcf_management SRCS test_bcf_management.c test_bcf_policy.c
    test_bcf_managed.c test_bcf_persistence.c)
if(NOT DRAUGR_BCF_PERSISTENCE)
    target_sources(test_bcf_management PRIVATE
        ${CMAKE_SOURCE_DIR}/src/bcf_filter_persistence.c)
endif()
set_tests_properties(bcf_management PROPERTIES LABELS "bcf;unit-fast" TIMEOUT 180)
# Replay order is intentionally varied over dense fixed/X streams. Keep this
# logical reconstruction coverage out of the fast API-format smoke test.
add_test(NAME bcf_persistence_dense_reconstruction
    COMMAND test_bcf_management --dense-reconstruction)
set_tests_properties(bcf_persistence_dense_reconstruction PROPERTIES
    LABELS "bcf;property-large;persistence" TIMEOUT 180)

# Benchmark output has a stable per-trial key/value protocol plus an optional
# human view. Keep its summary and orchestration contracts covered without
# requiring a benchmark target in test-only builds.
find_program(BCF_PYTHON3_EXECUTABLE python3 NO_CACHE)
if(TARGET bcf_benchmark)
    add_test(NAME bcf_benchmark_repeated_summary
        COMMAND ${CMAKE_COMMAND}
            -DBCF_BENCHMARK=$<TARGET_FILE:bcf_benchmark>
            -P ${CMAKE_CURRENT_SOURCE_DIR}/check_bcf_benchmark_output.cmake)
    set_tests_properties(bcf_benchmark_repeated_summary PROPERTIES
        LABELS "bcf;unit-fast;benchmark" TIMEOUT 30)
    dr_add_test(benchmark_bcf_state SRCS test_bcf_benchmark_state.c
        ${CMAKE_SOURCE_DIR}/benchmarks/bcf/bcf_benchmark_pmu.c)
    target_compile_options(test_benchmark_bcf_state PRIVATE
        -Wall -Wextra -Wunused -Werror -pedantic)
    target_link_libraries(test_benchmark_bcf_state Threads::Threads m)
    set_tests_properties(benchmark_bcf_state PROPERTIES
        LABELS "bcf;unit-fast;benchmark" TIMEOUT 30)
    if(BCF_PYTHON3_EXECUTABLE)
        add_test(NAME bcf_report_protocol
            COMMAND ${BCF_PYTHON3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/test_bcf_report_protocol.py)
        set_tests_properties(bcf_report_protocol PROPERTIES
            LABELS "bcf;unit-fast;benchmark" TIMEOUT 30)
    endif()
endif()

# Keep the assignment checker executable as a complete CLI, including valid
# infeasible inputs and long residual paths. It needs only host Python 3.
if(BCF_PYTHON3_EXECUTABLE AND
   EXISTS ${CMAKE_SOURCE_DIR}/scripts/check_bcf_merge_assignment.py)
    add_test(NAME bcf_merge_assignment_checker
        COMMAND ${BCF_PYTHON3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/scripts/check_bcf_merge_assignment.py
            --selftest)
    set_tests_properties(bcf_merge_assignment_checker PROPERTIES
        LABELS "bcf;unit-fast;tooling" TIMEOUT 30)
endif()

# Exercise distinct allocation, packed-layout, transform and ownership
# paths under the runtime sanitizers.
set(DRAUGR_BCF_SANITIZER_PROFILE FALSE)
if(ENABLE_ASAN OR ENABLE_UBSAN)
    set(DRAUGR_BCF_SANITIZER_PROFILE TRUE)
endif()

# One shared suite plus one suite per published variant. The BCF36 source is
# intentionally reused under every scalar/SIMD library build configuration.
add_bcf_runtime_program(bcf_all test_bcf_all.c "${BCF_TEST_OBJECTS}" FALSE)
add_test(NAME bcf_all COMMAND test_bcf_all --shared-oracles)
set_tests_properties(bcf_all PROPERTIES LABELS "bcf;unit-fast;shared")

# One driver, with separate entry points for targeted and sanitizer runs.
add_bcf_runtime_test(bcf_native test_bcf_native.c "${BCF_TEST_OBJECTS}" FALSE)
target_sources(test_bcf_native PRIVATE
    test_bcf_tx_direct_component_movement.c
    test_bcf_tx_direct_empty_boundary.c
    test_bcf_tx_direct_randomized.c
    test_bcf_tx_frontier_growth.c
    test_bcf_tx_pending_randomized.c
    test_bcf_arm_fixed_full_failure_native.c
    test_bcf_lock_retry_counter.c
    test_bcf_managed_schedule.c
    test_bcf_x_direct_merge.c
    test_bcf_direct_growth.c
    test_bcf_merge_algebra.c
    ${CMAKE_SOURCE_DIR}/src/bcf_filter_persistence.c)
set_tests_properties(bcf_native PROPERTIES
    LABELS "bcf;unit-fast;native;merge;x-merge;growth;concurrency" TIMEOUT 390)
add_test(NAME bcf_merge_chain COMMAND test_bcf_native merge_chain)
set_tests_properties(bcf_merge_chain PROPERTIES
    LABELS "bcf;property-large;merge" TIMEOUT 300)

# The threshold executable is used by the sanitizer tier, which registers
# its separately labelled invocation below; it has no ordinary invocation.
if(DRAUGR_BCF_SANITIZER_PROFILE)
    add_bcf_runtime_program(bcf_x_threshold cbmc_bcf_x_threshold.c
        "${BCF_TEST_OBJECTS}" FALSE)
endif()
# This dedicated mutant observes the state that ordinary pending-step
# rollback assertions reject: publication before the triggering insertion
# has committed, rather than merely a final validity difference.
add_bcf_runtime_test(bcf_managed_publication_mutation
    test_bcf_managed_publication_mutation.c
    "${BCF_PUBLISH_OBJECTS}" FALSE)
set_tests_properties(bcf_managed_publication_mutation PROPERTIES
    LABELS "bcf;unit-large;mutation;managed-growth" TIMEOUT 60)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_bcf_runtime_test(bcf_managed_lease_mutation
        test_bcf_managed_lease_mutation.c
        "${BCF_LEASE_OBJECTS}" FALSE)
    set_tests_properties(bcf_managed_lease_mutation PROPERTIES
        LABELS "bcf;unit-large;mutation;managed-growth" TIMEOUT 60)
endif()
add_bcf_runtime_test(bcf_x_normalization_capacity_mutation
    test_bcf_x_normalization_capacity_mutation.c
    "${BCF_CAPACITY_OBJECTS}" FALSE)
set_tests_properties(bcf_x_normalization_capacity_mutation PROPERTIES
    LABELS "bcf;unit-large;mutation;managed-growth" TIMEOUT 60)

# Compile the shared source a second time with libc allocation wrapping.
# The production BCF objects are compiled together with this program, and
# the linker wrappers fail each allocation ordinal in expand/merge to prove
# that both input filters remain byte-for-byte unchanged.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
   CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    add_bcf_runtime_program(bcf_all_fault_alloc test_bcf_all.c
        draugr_bcf_testing_fault FALSE)
    target_compile_definitions(test_bcf_all_fault_alloc PRIVATE
        DRAUGR_BCF_FAULT_ALLOC)
    target_link_options(test_bcf_all_fault_alloc PRIVATE
        -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc
        -Wl,--wrap=aligned_alloc -Wl,--wrap=free)
    add_test(NAME bcf_all_fault_alloc COMMAND test_bcf_all_fault_alloc --fault-alloc)
    set_tests_properties(bcf_all_fault_alloc PROPERTIES
        LABELS "bcf;unit-large;fault-injection" TIMEOUT 180)

    # Managed automatic growth must preserve the committed generation if
    # any candidate shell/bucket allocation fails. This separate sweep
    # exercises the shared fixed/X candidate builders through BCF52T/TX.
    add_bcf_runtime_program(bcf_managed_fault_alloc test_bcf_managed.c
        draugr_bcf_testing_fault FALSE)
    target_compile_definitions(test_bcf_managed_fault_alloc PRIVATE
        DRAUGR_BCF_FAULT_ALLOC)
    target_link_options(test_bcf_managed_fault_alloc PRIVATE
        -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc
        -Wl,--wrap=aligned_alloc -Wl,--wrap=free)
    add_test(NAME bcf_managed_growth_fault_alloc
        COMMAND test_bcf_managed_fault_alloc --fault-alloc)
    set_tests_properties(bcf_managed_growth_fault_alloc PROPERTIES
        LABELS "bcf;unit-large;fault-injection;managed-growth" TIMEOUT 180)

    # A bounded public BCF52TX history: two adopted generations, a real
    # candidate-allocation failure, a reservation arriving after drain,
    # and reuse of the retired table-header address by the next candidate.
    # Its calloc/free wrappers are local to this executable.
    add_bcf_runtime_program(bcf_managed_lifetime_alloc
        test_bcf_managed_schedule.c draugr_bcf_testing_fault FALSE)
    target_compile_definitions(test_bcf_managed_lifetime_alloc PRIVATE
        DRAUGR_BCF_LIFETIME_ALLOC)
    target_link_options(test_bcf_managed_lifetime_alloc PRIVATE
        -Wl,--wrap=calloc -Wl,--wrap=free)
    add_test(NAME bcf_managed_lifetime_history
        COMMAND test_bcf_managed_lifetime_alloc --lifetime-history)
    set_tests_properties(bcf_managed_lifetime_history PROPERTIES
        LABELS "bcf;unit-large;concurrency;fault-injection;managed-growth"
        RUN_SERIAL TRUE TIMEOUT 180)

    # Store performs no allocation; load constructs a private result. Fail
    # every direct Draugr allocation ordinal and reject any return to libc
    # qsort, whose internal allocations cannot be seen by --wrap=malloc.
    if(DRAUGR_BCF_PERSISTENCE)
        dr_add_test(bcf_persistence_fault_alloc SRCS test_bcf_persistence.c)
    else()
        dr_add_test(bcf_persistence_fault_alloc SRCS test_bcf_persistence.c
            ${CMAKE_SOURCE_DIR}/src/bcf_filter_persistence.c)
    endif()
    target_compile_definitions(test_bcf_persistence_fault_alloc PRIVATE
        DRAUGR_BCF_PERSISTENCE_FAULT_ALLOC)
    target_link_options(test_bcf_persistence_fault_alloc PRIVATE
        -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc
        -Wl,--wrap=aligned_alloc -Wl,--wrap=free -Wl,--wrap=qsort)
    set_tests_properties(bcf_persistence_fault_alloc PROPERTIES
        LABELS "bcf;unit-large;fault-injection;persistence" TIMEOUT 180)
endif()

# CTest selects the appropriate oracle even for a single history selected
# with -R. Each seed runs once across all selected tiers.
add_test(NAME bcf_seed_oracles_42 COMMAND test_bcf_all --seed-oracles 42)
add_test(NAME bcf_seed_oracles_golden
    COMMAND test_bcf_all --seed-oracles 11400714819323198485)
set_tests_properties(bcf_seed_oracles_42 PROPERTIES
    LABELS "bcf;unit-fast;property-large;shared" FIXTURES_SETUP bcf_seed_42 TIMEOUT 240)
set_tests_properties(bcf_seed_oracles_golden PROPERTIES
    LABELS "bcf;property-fast;property-large;shared" FIXTURES_SETUP bcf_seed_golden TIMEOUT 240)
set_tests_properties(bcf_all PROPERTIES FIXTURES_REQUIRED bcf_seed_42)
add_test(NAME bcf_differential_fast
    COMMAND test_bcf_all --differential-fast --shared-oracles)
set_tests_properties(bcf_differential_fast PROPERTIES FIXTURES_REQUIRED bcf_seed_golden
    LABELS "bcf;property-fast;shared" TIMEOUT 240)
add_test(NAME bcf_differential_large COMMAND test_bcf_all --differential-large --shared-oracles)
set_tests_properties(bcf_differential_large PROPERTIES
    FIXTURES_REQUIRED "bcf_seed_42;bcf_seed_golden"
    LABELS "bcf;property-large;shared" TIMEOUT 600)
# Long, low-load cross-family churn: found a BMI2 separator-selection
# regression that shorter property streams did not reach.
add_test(NAME bcf_fuzz_seed_104729
    COMMAND test_bcf_all --fuzz-differential 6000000 104729)
add_test(NAME bcf_statistics COMMAND test_bcf_all --statistics-suite)
set_tests_properties(bcf_statistics PROPERTIES
    LABELS "bcf;property-large;statistics;aging;boundary-geometry" TIMEOUT 1500)
add_test(NAME bcf_boundary_churn COMMAND test_bcf_all --boundary-churn)
set_tests_properties(bcf_boundary_churn PROPERTIES
    LABELS "bcf;property-large;aging;boundary-geometry" TIMEOUT 1800)
add_test(NAME bcf_transform_properties COMMAND test_bcf_all --transform-properties)
set_tests_properties(bcf_transform_properties PROPERTIES
    LABELS "bcf;property-large;structured;adversarial;expand;merge;deep-expansion;lookup"
    TIMEOUT 1500)
set(BCF_CHURN_WORKERS 2 CACHE STRING "Processes for the four high-load churn seeds")
set_property(CACHE BCF_CHURN_WORKERS PROPERTY STRINGS 1 2 4)
if(NOT BCF_CHURN_WORKERS MATCHES "^(1|2|4)$")
    message(FATAL_ERROR "BCF_CHURN_WORKERS must be 1, 2 or 4")
endif()
add_test(NAME bcf_high_load_churn
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/check_bcf_churn.sh
        ${BCF_CHURN_WORKERS} ${CMAKE_CROSSCOMPILING_EMULATOR} $<TARGET_FILE:test_bcf_all>)
# These native workloads are the same on every architecture. AArch64's
# lower single-threaded throughput needs more time for the full 6M-op
# fuzz stream and 96-scenario high-load churn matrix.
set(BCF_FUZZ_LARGE_TIMEOUT 180)
set(BCF_HIGH_LOAD_CHURN_TIMEOUT 900)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|ARM64")
    set(BCF_FUZZ_LARGE_TIMEOUT 360)
    set(BCF_HIGH_LOAD_CHURN_TIMEOUT 1500)
endif()
set_tests_properties(bcf_fuzz_seed_104729 PROPERTIES
    LABELS "bcf;fuzz-large;shared" TIMEOUT ${BCF_FUZZ_LARGE_TIMEOUT})
set_tests_properties(bcf_high_load_churn PROPERTIES
    LABELS "bcf;property-large;aging" PROCESSORS ${BCF_CHURN_WORKERS}
    TIMEOUT ${BCF_HIGH_LOAD_CHURN_TIMEOUT})

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
   CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    add_bcf_public_program(bcf_public_fault_alloc test_bcf53.c
        draugr_bcf_production_fault_test)
    target_compile_definitions(test_bcf_public_fault_alloc PRIVATE
        DRAUGR_BCF_FAULT_ALLOC)
    target_link_options(test_bcf_public_fault_alloc PRIVATE
        -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc
        -Wl,--wrap=aligned_alloc -Wl,--wrap=free)
    add_test(NAME bcf_public_production_fault_alloc
        COMMAND test_bcf_public_fault_alloc --fault-alloc)
    set_tests_properties(bcf_public_production_fault_alloc PROPERTIES
        LABELS "bcf;unit-large;production-api;fault-injection"
        TIMEOUT 180)
endif()

# Private representation checks must link real production preprocessing;
# test/proof seams bypass generation-bound mutation dispatch.
dr_add_test(bcf_generation_bindings NO_DRAUGR
    SRCS test_bcf_generation_bindings.c)
target_sources(test_bcf_generation_bindings PRIVATE
    $<TARGET_OBJECTS:draugr_bcf_production_optimized_test>)
target_include_directories(test_bcf_generation_bindings PRIVATE
    ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(test_bcf_generation_bindings m pthread)
if(DRAUGR_BUILD_BCF_AVX2_TU AND
   CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64" AND
   CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_definitions(test_bcf_generation_bindings PRIVATE
        BCF_EXPECT_MUTATION_BINDINGS=1)
else()
    target_compile_definitions(test_bcf_generation_bindings PRIVATE
        BCF_EXPECT_MUTATION_BINDINGS=0)
endif()
set_tests_properties(bcf_generation_bindings PROPERTIES
    LABELS "bcf;unit-fast;production-api" TIMEOUT 60)

dr_add_test(bcf_generation_bindings_portable NO_DRAUGR
    SRCS test_bcf_generation_bindings.c)
target_sources(test_bcf_generation_bindings_portable PRIVATE
    $<TARGET_OBJECTS:draugr_bcf_production_no_bmi2_test>)
target_include_directories(test_bcf_generation_bindings_portable PRIVATE
    ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(test_bcf_generation_bindings_portable m pthread)
target_compile_definitions(test_bcf_generation_bindings_portable PRIVATE
    BCF_EXPECT_MUTATION_BINDINGS=0)
set_tests_properties(bcf_generation_bindings_portable PROPERTIES
    LABELS "bcf;unit-fast;production-api;portable" TIMEOUT 60)

# Keep short differential histories selectable independently of the
# public contracts and populated transformations in each build.
function(add_bcf_public_matrix name variant objects)
    cmake_parse_arguments(MATRIX "CONCURRENT" "" "LABELS" ${ARGN})
    add_bcf_public_program(${name} test_bcf53.c ${objects} ${MATRIX_UNPARSED_ARGUMENTS})
    add_test(NAME ${name} COMMAND test_${name} --production-suite)
    set_tests_properties(${name} PROPERTIES
        LABELS "bcf;unit-large;property-large;production-api;expand;merge" TIMEOUT 660)
    if(MATRIX_CONCURRENT)
        target_sources(test_${name} PRIVATE test_bcf52t.c)
        target_compile_definitions(test_${name} PRIVATE DRAUGR_BCF_PUBLIC_CONCURRENCY)
        set_property(TEST ${name} APPEND PROPERTY LABELS concurrent)
        set_tests_properties(${name} PROPERTIES TIMEOUT 780)
    endif()
    if(MATRIX_LABELS)
        set_property(TEST ${name} APPEND PROPERTY LABELS ${MATRIX_LABELS})
    endif()
    set(diff bcf_public_${variant}_differential)
    add_test(NAME ${diff} COMMAND test_${name} --differential-suite)
    set_tests_properties(${diff} PROPERTIES
        LABELS "bcf;property-fast;production-api;differential" TIMEOUT 540)
endfunction()

add_bcf_public_matrix(bcf_public_production default draugr_bcf_production_test CONCURRENT)
add_bcf_public_matrix(bcf_public_production_optimized optimized
    draugr_bcf_production_optimized_test OPTIMIZED CONCURRENT LABELS optimized)
add_bcf_public_matrix(bcf_public_production_no_bmi2 no_bmi2
    draugr_bcf_production_no_bmi2_test SCALAR_ONLY LABELS scalar no-bmi2)
add_bcf_public_matrix(bcf_public_production_no_uint128 no_uint128
    draugr_bcf_production_no_uint128_test LABELS no-uint128)
add_bcf_public_matrix(bcf_public_production_portable_no_uint128 portable
    draugr_bcf_production_portable_no_uint128_test SCALAR_ONLY CONCURRENT
    LABELS portable no-bmi2 no-uint128)

add_test(NAME bcf_public_constructor_races
    COMMAND ${CMAKE_COMMAND} -DPROGRAM=$<TARGET_FILE:test_bcf_public_production>
        "-DEMULATOR=${CMAKE_CROSSCOMPILING_EMULATOR}"
        -DMODE=constructor -P ${CMAKE_CURRENT_SOURCE_DIR}/check_bcf_races.cmake)
set_tests_properties(bcf_public_constructor_races PROPERTIES
    LABELS "bcf;unit-large;production-api;concurrent" TIMEOUT 730)

function(add_bcf_fixed_driver name objects portable)
    add_bcf_runtime_test(${name} test_bcf_fixed.c "${objects}" ${portable})
    target_sources(test_${name} PRIVATE test_bcf36.c test_bcf53.c)
    target_compile_definitions(test_${name} PRIVATE DRAUGR_BCF_FIXED_DRIVER)
endfunction()

add_bcf_fixed_driver(bcf_fixed "${BCF_TEST_OBJECTS}" FALSE)
if(DRAUGR_BUILD_BCF_AVX2_TU)
    set_property(SOURCE test_bcf36.c APPEND PROPERTY COMPILE_DEFINITIONS
        "$<$<STREQUAL:$<TARGET_PROPERTY:NAME>,test_bcf_fixed>:DRAUGR_BCF_AVX2=ON>")
endif()
set_tests_properties(bcf_fixed PROPERTIES LABELS "bcf;unit-fast;bcf36;bcf53")
# Link the portable implementation without telling the test to expect
# scalar.  This catches a host-ISA expectation masquerading as a linked
# backend expectation on x86 hosts with AVX support.
add_bcf_runtime_test(bcf36_linked_scalar_dispatch test_bcf36.c
    draugr_bcf_testing_portable TRUE NO_TEST_SCALAR_ONLY)
set_tests_properties(bcf36_linked_scalar_dispatch PROPERTIES
    LABELS "bcf;unit-fast;bcf36;dispatch;portable")
add_test(NAME bcf36_long_query_differential
    COMMAND test_bcf_fixed bcf36 --queries-only 1000000)
set_tests_properties(bcf36_long_query_differential PROPERTIES
    LABELS "bcf;property-large;bcf36;simd" TIMEOUT 180)

add_bcf_runtime_test(bcf52t test_bcf52t.c "${BCF_TEST_OBJECTS}" FALSE)
if(DRAUGR_BUILD_BCF_AVX2_TU)
    target_compile_definitions(test_bcf52t PRIVATE
        DRAUGR_BCF_RUNTIME_DISPATCH)
endif()
set_tests_properties(bcf52t PROPERTIES
    LABELS "bcf;unit-fast;bcf52t;concurrent" TIMEOUT 120)
add_test(NAME bcf52t_mixed_stress COMMAND test_bcf52t --mixed-only 32 4)
set_tests_properties(bcf52t_mixed_stress PROPERTIES
    LABELS "bcf;property-large;bcf52t;concurrent" TIMEOUT 180)
if(DRAUGR_BUILD_BCF_AVX2_TU)
    add_test(NAME bcf_dispatch_init_races
        COMMAND ${CMAKE_COMMAND} -DPROGRAM=$<TARGET_FILE:test_bcf52t>
            "-DEMULATOR=${CMAKE_CROSSCOMPILING_EMULATOR}"
            -DMODE=dispatch -P ${CMAKE_CURRENT_SOURCE_DIR}/check_bcf_races.cmake)
    set_tests_properties(bcf_dispatch_init_races PROPERTIES
        LABELS "bcf;unit-large;concurrent;dispatch" TIMEOUT 100)
endif()

add_bcf_runtime_test(bcf_all_no_uint128_native test_bcf_all.c
    draugr_bcf_testing_no_uint128_native FALSE)
set_tests_properties(bcf_all_no_uint128_native PROPERTIES
    LABELS "bcf;unit-large;portable-metadata;native-query" TIMEOUT 180)

add_bcf_runtime_test(bcf_all_no_bmi2_native test_bcf_all.c
    draugr_bcf_testing_no_bmi2_native FALSE)
set_tests_properties(bcf_all_no_bmi2_native PROPERTIES
    LABELS "bcf;unit-large;no-bmi2;native-uint128" TIMEOUT 180)

set(_bcf_kernels)
if(DRAUGR_BUILD_BCF_AVX2_TU)
    list(APPEND _bcf_kernels --kernel=avx2)
endif()
if(HAS_AVX512BW)
    list(APPEND _bcf_kernels --kernel=avx512)
endif()
if(_bcf_kernels AND EXISTS ${CMAKE_SOURCE_DIR}/scripts/check_bcf36_simd_object.sh)
    add_test(NAME bcf_simd_object_code
        COMMAND bash ${CMAKE_SOURCE_DIR}/scripts/check_bcf36_simd_object.sh
                --binary=$<TARGET_FILE:test_bcf_fixed> ${_bcf_kernels})
    set_tests_properties(bcf_simd_object_code PROPERTIES
        LABELS "bcf;unit-fast;simd" TIMEOUT 60 SKIP_RETURN_CODE 2)
endif()

add_bcf_fixed_driver(bcf_fixed_portable draugr_bcf_testing_portable TRUE)
set_tests_properties(bcf_fixed_portable PROPERTIES
    LABELS "bcf;unit-large;portable" TIMEOUT 240)
foreach(_bcf_portable IN ITEMS bcf_all bcf52t)
    add_bcf_runtime_test(${_bcf_portable}_portable
        test_${_bcf_portable}.c draugr_bcf_testing_portable TRUE)
    set_tests_properties(${_bcf_portable}_portable PROPERTIES
        LABELS "bcf;unit-large;portable" TIMEOUT 120)
endforeach()
add_test(NAME bcf_all_portable_extended COMMAND test_bcf_all_portable --portable-extended)
set_tests_properties(bcf_all_portable_extended PROPERTIES
    LABELS "bcf;unit-large;property-large;portable;extended" TIMEOUT 2400)
add_test(NAME bcf_all_no_uint128_native_transforms
    COMMAND test_bcf_all_no_uint128_native --transform-suite)
set_tests_properties(bcf_all_no_uint128_native_transforms PROPERTIES
    LABELS "bcf;unit-large;property-large;portable;extended" TIMEOUT 1200)
add_test(NAME bcf_all_no_bmi2_native_dense_transforms
    COMMAND test_bcf_all_no_bmi2_native --dense-transforms)
add_test(NAME bcf36_portable_long_query_differential
    COMMAND test_bcf_fixed_portable bcf36 --queries-only 250000)
add_test(NAME bcf52t_portable_mixed_stress
    COMMAND test_bcf52t_portable --mixed-only 8 2)
set_tests_properties(
    bcf36_portable_long_query_differential
    bcf52t_portable_mixed_stress
    PROPERTIES LABELS "bcf;unit-large;property-large;portable;extended" TIMEOUT 600)
set_tests_properties(bcf_all_no_bmi2_native_dense_transforms PROPERTIES
    LABELS "bcf;unit-large;property-large;no-bmi2;native-uint128;extended" TIMEOUT 600)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|ARM64")
    # Both suites already execute the dense transformations. The portable
    # one forces scalar dispatch, the other isolates no-uint128 arithmetic.
    set_property(TEST bcf_all_portable_extended bcf_all_no_uint128_native_transforms
        APPEND PROPERTY LABELS architecture scalar-fallback)
endif()
if(EXISTS ${CMAKE_SOURCE_DIR}/tests/check_bcf36_neon_compile.sh)
    # Local probes may skip when their emulator or toolchain is unavailable.
    # Required execution can be invoked directly with
    # tests/check_bcf36_neon_compile.sh --execute --require-execution.
    add_test(NAME bcf36_neon_cross_compile
        COMMAND bash ${CMAKE_SOURCE_DIR}/tests/check_bcf36_neon_compile.sh)
    set_tests_properties(bcf36_neon_cross_compile PROPERTIES
        LABELS "bcf;unit-fast" TIMEOUT 30 SKIP_RETURN_CODE 2)
    foreach(_bcf_arch IN ITEMS aarch64 big-endian)
        string(REPLACE "-" "_" _bcf_arch_name "${_bcf_arch}")
        add_test(NAME bcf_${_bcf_arch_name}_compile
            COMMAND bash
                ${CMAKE_SOURCE_DIR}/tests/check_bcf36_neon_compile.sh
                --compile-${_bcf_arch})
        set_tests_properties(bcf_${_bcf_arch_name}_compile PROPERTIES
            LABELS "bcf;unit-fast;portable;architecture" TIMEOUT 120
            SKIP_RETURN_CODE 2)
    endforeach()
    add_test(NAME bcf36_neon_emulated
        COMMAND bash ${CMAKE_SOURCE_DIR}/tests/check_bcf36_neon_compile.sh
                --execute)
    set_tests_properties(bcf36_neon_emulated PROPERTIES
        LABELS "bcf;unit-large;simd;portable" TIMEOUT 300
        SKIP_RETURN_CODE 2)
    # The s390x check only compiles the scalar decoder.
endif()
if(EXISTS ${CMAKE_SOURCE_DIR}/tests/check_bcf_mutations.sh AND
   CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
   CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    add_test(NAME bcf_mutation_sensitivity
        COMMAND bash ${CMAKE_SOURCE_DIR}/tests/check_bcf_mutations.sh)
    set_tests_properties(bcf_mutation_sensitivity PROPERTIES
        LABELS "bcf;unit-large;mutation" TIMEOUT 600 PROCESSORS 2)
endif()

include(BCFSanitizers.cmake)
