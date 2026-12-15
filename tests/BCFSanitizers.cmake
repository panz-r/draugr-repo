if(DRAUGR_BCF_SANITIZER_PROFILE)
    set(_bcf_sanitizer_tests)

    function(add_bcf_sanitizer_invocation name target)
        add_test(NAME ${name} COMMAND ${target} ${ARGN})
        set(_tests ${_bcf_sanitizer_tests})
        list(APPEND _tests ${name})
        set(_bcf_sanitizer_tests "${_tests}" PARENT_SCOPE)
    endfunction()

    add_bcf_sanitizer_invocation(bcf_sanitizer_fixed_core test_bcf_all
        --sanitizer-core fixed)
    add_bcf_sanitizer_invocation(bcf_sanitizer_x_core test_bcf_all
        --sanitizer-core x)
    add_bcf_sanitizer_invocation(bcf_sanitizer_api_core test_bcf_all
        --sanitizer-core api)
    add_bcf_sanitizer_invocation(bcf_sanitizer_x_transforms test_bcf_all
        --sanitizer-transforms x)
    add_bcf_sanitizer_invocation(bcf_sanitizer_fixed_transforms test_bcf_all
        --sanitizer-transforms fixed)
    add_bcf_sanitizer_invocation(bcf_sanitizer_differential_zero test_bcf_all
        --sanitizer-differential 8192 0)
    add_bcf_sanitizer_invocation(bcf_sanitizer_differential_golden
        test_bcf_all --sanitizer-differential 8192 11400714819323198485)
    add_bcf_sanitizer_invocation(bcf_sanitizer_portable_layout
        test_bcf_all_portable --sanitizer-layout)
    add_bcf_sanitizer_invocation(bcf_sanitizer_concurrency test_bcf52t
        --sanitizer-concurrency)
    add_bcf_sanitizer_invocation(bcf_sanitizer_lock_retry_counter
        test_bcf_native lock_retry_counter)
    add_bcf_sanitizer_invocation(bcf_sanitizer_public_concurrency
        test_bcf_public_production --sanitizer-concurrency)
    add_bcf_sanitizer_invocation(bcf_sanitizer_public_optimized_differential
        test_bcf_public_production_optimized --differential 8192 42)
    add_bcf_sanitizer_invocation(bcf_sanitizer_public_optimized_transforms
        test_bcf_public_production_optimized --transforms 42)
    add_bcf_sanitizer_invocation(bcf_sanitizer_generation_bindings
        test_bcf_generation_bindings)
    add_bcf_sanitizer_invocation(bcf_sanitizer_generation_bindings_portable
        test_bcf_generation_bindings_portable)
    add_bcf_sanitizer_invocation(bcf_sanitizer_persistence test_bcf_management persistence)
    add_bcf_sanitizer_invocation(bcf_sanitizer_managed_history
        test_bcf_native extended_history)
    add_bcf_sanitizer_invocation(bcf_sanitizer_direct_growth
        test_bcf_native direct_growth)
    add_bcf_sanitizer_invocation(bcf_sanitizer_merge_algebra
        test_bcf_native merge_algebra)
    add_bcf_sanitizer_invocation(bcf_sanitizer_merge_chain
        test_bcf_native merge_chain)
    if(TARGET test_bcf_managed_lifetime_alloc)
        add_bcf_sanitizer_invocation(bcf_sanitizer_managed_lifetime
            test_bcf_managed_lifetime_alloc --lifetime-history)
    endif()
    add_bcf_sanitizer_invocation(bcf_sanitizer_x_threshold test_bcf_x_threshold)
    if(TARGET test_bcf_all_fault_alloc)
        add_bcf_sanitizer_invocation(bcf_sanitizer_fault_alloc
            test_bcf_all_fault_alloc --fault-alloc)
    endif()
    if(TARGET test_bcf_public_fault_alloc)
        add_bcf_sanitizer_invocation(bcf_sanitizer_public_fault_alloc
            test_bcf_public_fault_alloc --fault-alloc)
    endif()

    set(_bcf_sanitizer_environment)
    if(ENABLE_ASAN)
        if(DRAUGR_BCF_SANITIZER_DISABLE_LEAKS OR
           CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm|aarch64)")
            list(APPEND _bcf_sanitizer_environment
                ASAN_OPTIONS=halt_on_error=1:detect_leaks=0)
        else()
            list(APPEND _bcf_sanitizer_environment
                ASAN_OPTIONS=halt_on_error=1)
        endif()
    endif()
    if(ENABLE_UBSAN)
        list(APPEND _bcf_sanitizer_environment
            UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1)
    endif()
    set_tests_properties(${_bcf_sanitizer_tests} PROPERTIES
        LABELS "bcf;sanitizer"
        RUN_SERIAL TRUE
        TIMEOUT 180
        ENVIRONMENT "${_bcf_sanitizer_environment}"
        FAIL_REGULAR_EXPRESSION
            "AddressSanitizer|LeakSanitizer|runtime error:")
endif()

# TSan targets the BCF52T/BCF52TX bucket-lock contract specifically. Keeping
# this separate from the ASan/UBSan profile avoids multiplying the full BCF
# sanitizer matrix under TSan while still exercising the shared-byte path.
if(ENABLE_TSAN)
    add_test(NAME bcf_tsan_lock_retry_counter COMMAND test_bcf_native lock_retry_counter)
    set_tests_properties(bcf_tsan_lock_retry_counter PROPERTIES
        LABELS "bcf;sanitizer;tsan" RUN_SERIAL TRUE TIMEOUT 30
        ENVIRONMENT "TSAN_OPTIONS=halt_on_error=1"
        FAIL_REGULAR_EXPRESSION "ThreadSanitizer")
    add_test(NAME bcf_tsan_concurrency
        COMMAND test_bcf52t --sanitizer-concurrency)
    set_tests_properties(bcf_tsan_concurrency PROPERTIES
        LABELS "bcf;sanitizer;tsan"
        RUN_SERIAL TRUE
        TIMEOUT 180
        ENVIRONMENT "TSAN_OPTIONS=halt_on_error=1"
        FAIL_REGULAR_EXPRESSION "ThreadSanitizer")
    add_test(NAME bcf_tsan_merge_algebra COMMAND test_bcf_native merge_algebra)
    add_test(NAME bcf_tsan_merge_chain COMMAND test_bcf_native merge_chain)
    add_test(NAME bcf_tsan_direct_growth COMMAND test_bcf_native direct_growth)
    add_test(NAME bcf_tsan_managed_schedule COMMAND test_bcf_native managed_schedule)
    set_tests_properties(bcf_tsan_merge_algebra bcf_tsan_merge_chain PROPERTIES
        LABELS "bcf;sanitizer;tsan;merge"
        RUN_SERIAL TRUE
        TIMEOUT 180
        ENVIRONMENT "TSAN_OPTIONS=halt_on_error=1"
        FAIL_REGULAR_EXPRESSION "ThreadSanitizer")
    set_tests_properties(bcf_tsan_direct_growth bcf_tsan_managed_schedule PROPERTIES
        LABELS "bcf;sanitizer;tsan"
        RUN_SERIAL TRUE
        TIMEOUT 180
        ENVIRONMENT "TSAN_OPTIONS=halt_on_error=1"
        FAIL_REGULAR_EXPRESSION "ThreadSanitizer")
    if(TARGET test_bcf_managed_lifetime_alloc)
        add_test(NAME bcf_tsan_managed_lifetime
            COMMAND test_bcf_managed_lifetime_alloc --lifetime-history)
        set_tests_properties(bcf_tsan_managed_lifetime PROPERTIES
            LABELS "bcf;sanitizer;tsan"
            RUN_SERIAL TRUE
            TIMEOUT 180
            ENVIRONMENT "TSAN_OPTIONS=halt_on_error=1"
            FAIL_REGULAR_EXPRESSION "ThreadSanitizer")
    endif()
endif()

# The focused invocations above replace every ordinary BCF runtime/property
# registration in sanitizer configurations.  The same binaries are retained,
# so developers can still invoke an individual exhaustive mode manually.
if(DRAUGR_BCF_SANITIZER_PROFILE)
    get_property(_all_registered_tests DIRECTORY PROPERTY TESTS)
    foreach(_test IN LISTS _all_registered_tests)
        get_property(_labels TEST ${_test} PROPERTY LABELS)
        if("bcf" IN_LIST _labels AND NOT "sanitizer" IN_LIST _labels)
            set_tests_properties(${_test} PROPERTIES DISABLED TRUE)
        endif()
    endforeach()
endif()
