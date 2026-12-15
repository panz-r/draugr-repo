# ─── BCF Runtime Tests ───
# White-box hooks live in test-only BCF objects. Test programs compile these
# objects together with their source and never link the Draugr archive, so a
# differently configured production object cannot satisfy a test symbol.
function(add_bcf_objects name portable)
    if(ARGN)
        add_library(${name} OBJECT ${ARGN})
    else()
        add_library(${name} OBJECT ${BCF_CORE_SOURCES})
    endif()
    target_include_directories(${name} PRIVATE
        ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src)
    target_compile_options(${name} PRIVATE
        -Wall -Wextra -Wunused -Werror -pedantic
        ${DRAUGR_ALIGNMENT_WARNING_FLAGS})
    if(ENABLE_ASAN OR ENABLE_UBSAN OR ENABLE_TSAN)
        target_compile_options(${name} PRIVATE ${DRAUGR_SANITIZER_COMPILE_FLAGS})
    endif()
    if(portable)
        target_compile_definitions(${name} PRIVATE
            BCF_NO_BMI2)
        if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|i.86")
            target_compile_options(${name} PRIVATE -mno-bmi2)
        endif()
    else()
        if(DRAUGR_BUILD_BCF_AVX2_TU)
            target_compile_definitions(${name} PRIVATE
                DRAUGR_BCF_AVX2=ON DRAUGR_BCF_BCF36_AVX2_IMPLEMENTED=1
                DRAUGR_BCF_RUNTIME_DISPATCH)
        endif()
        if(HAS_AVX512BW)
            target_compile_definitions(${name} PRIVATE DRAUGR_BCF_AVX512=ON)
        endif()
    endif()
endfunction()

function(add_bcf_test_objects name portable)
    add_bcf_objects(${name} ${portable} ${ARGN})
    target_compile_definitions(${name} PRIVATE DRAUGR_BCF_TESTING)
    target_compile_options(${name} PRIVATE -UNDEBUG)
    if(portable)
        target_compile_definitions(${name} PRIVATE DRAUGR_BCF_TEST_FORCE_NO_UINT128)
    endif()
endfunction()

# A mutation changes only the files that read its macro. Share the
# remaining objects with the unmodified white-box tests.
set(_bcf_fixed ${PROJECT_SOURCE_DIR}/src/bcf_filter.c)
set(_bcf_x ${PROJECT_SOURCE_DIR}/src/bcfx_filter.c)
set(_bcf_management ${PROJECT_SOURCE_DIR}/src/bcf_fixed_management.c
                    ${PROJECT_SOURCE_DIR}/src/bcfx_management.c)
set(_bcf_common ${BCF_CORE_SOURCES})
list(REMOVE_ITEM _bcf_common ${_bcf_fixed} ${_bcf_x} ${_bcf_management})
add_bcf_test_objects(bcf_common_objects FALSE ${_bcf_common})
add_bcf_test_objects(bcf_fixed_objects FALSE ${_bcf_fixed})
add_bcf_test_objects(bcf_x_objects FALSE ${_bcf_x})
add_bcf_test_objects(bcf_management_objects FALSE ${_bcf_management})

# Group object libraries without recompiling or archiving them.
set(BCF_TEST_OBJECTS bcf_common_objects
    bcf_fixed_objects bcf_x_objects bcf_management_objects)

add_bcf_test_objects(bcf_publish_mutant FALSE ${_bcf_management})
target_compile_definitions(bcf_publish_mutant PRIVATE BCF_MUTATE_PUBLISH_BEFORE_PENDING)
set(BCF_PUBLISH_OBJECTS bcf_common_objects
    bcf_fixed_objects bcf_x_objects bcf_publish_mutant)

add_bcf_test_objects(bcf_lease_mutant FALSE ${_bcf_fixed} ${_bcf_x})
target_compile_definitions(bcf_lease_mutant PRIVATE BCF_MUTATE_GROW_HOLD_LEASE)
set(BCF_LEASE_OBJECTS bcf_common_objects
    bcf_lease_mutant bcf_management_objects)

add_bcf_test_objects(bcf_capacity_mutant FALSE ${_bcf_x})
target_compile_definitions(bcf_capacity_mutant PRIVATE BCF_MUTATE_NORMALIZATION_CAPACITY_ADMISSION)
set(BCF_CAPACITY_OBJECTS bcf_common_objects
    bcf_fixed_objects bcf_capacity_mutant bcf_management_objects)

add_bcf_test_objects(draugr_bcf_testing_fault FALSE)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(draugr_bcf_testing_fault PRIVATE
        -fno-builtin-malloc -fno-builtin-calloc -fno-builtin-realloc
        -fno-builtin-aligned_alloc -fno-builtin-free)
endif()
add_bcf_test_objects(draugr_bcf_testing_portable TRUE)
add_bcf_test_objects(draugr_bcf_testing_no_bmi2_native FALSE)
target_compile_definitions(draugr_bcf_testing_no_bmi2_native PRIVATE
    BCF_NO_BMI2)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|i.86")
    target_compile_options(draugr_bcf_testing_no_bmi2_native PRIVATE
        -mno-bmi2)
endif()
add_bcf_test_objects(draugr_bcf_testing_no_uint128_native FALSE)
target_compile_definitions(draugr_bcf_testing_no_uint128_native PRIVATE
    DRAUGR_BCF_TEST_FORCE_NO_UINT128)

# Exact production preprocessing: these objects deliberately omit both test
# macros.  The reused public-only source is compiled together with optimized
# and portable objects, never linked against the Draugr archive.
add_bcf_objects(draugr_bcf_production_test FALSE)
add_bcf_objects(draugr_bcf_production_fault_test FALSE)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(draugr_bcf_production_fault_test PRIVATE
        -fno-builtin-malloc -fno-builtin-calloc -fno-builtin-realloc
        -fno-builtin-aligned_alloc -fno-builtin-free)
endif()
add_bcf_objects(draugr_bcf_production_optimized_test FALSE)
target_compile_options(draugr_bcf_production_optimized_test PRIVATE
    -O3 -fomit-frame-pointer)
if(NOT CMAKE_CROSSCOMPILING AND
   CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(draugr_bcf_production_optimized_test PRIVATE
        -march=native)
endif()
include(CheckIPOSupported)
check_ipo_supported(RESULT DRAUGR_BCF_TEST_IPO_SUPPORTED
    OUTPUT DRAUGR_BCF_TEST_IPO_ERROR LANGUAGES C)
if(DRAUGR_BCF_TEST_IPO_SUPPORTED)
    set_property(TARGET draugr_bcf_production_optimized_test
        PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
endif()
add_bcf_objects(draugr_bcf_production_no_bmi2_test TRUE)
add_bcf_objects(draugr_bcf_production_no_uint128_test FALSE)
target_compile_definitions(draugr_bcf_production_no_uint128_test PRIVATE
    DRAUGR_BCF_TEST_FORCE_NO_UINT128)
add_bcf_objects(
    draugr_bcf_production_portable_no_uint128_test TRUE)
target_compile_definitions(
    draugr_bcf_production_portable_no_uint128_test PRIVATE
    DRAUGR_BCF_TEST_FORCE_NO_UINT128)

function(add_bcf_runtime_program name source objects portable)
    cmake_parse_arguments(BCF_RUNTIME_TEST "NO_TEST_SCALAR_ONLY" "" "" ${ARGN})
    dr_add_test_program(${name} NO_DRAUGR SRCS ${source})
    foreach(_part IN LISTS objects)
        target_sources(test_${name} PRIVATE $<TARGET_OBJECTS:${_part}>)
    endforeach()
    list(GET objects 0 _config)
    target_include_directories(test_${name} PRIVATE
        ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(test_${name} m pthread)
    target_compile_definitions(test_${name} PRIVATE DRAUGR_BCF_TESTING)
    # Enable direct-leaf checks only for kernels compiled into these objects,
    # not merely because the execution host supports their instruction set.
    get_target_property(_bcf_object_definitions ${_config} COMPILE_DEFINITIONS)
    if("DRAUGR_BCF_AVX512=ON" IN_LIST _bcf_object_definitions)
        target_compile_definitions(test_${name} PRIVATE DRAUGR_BCF_AVX512=ON)
    endif()
    if("BCF_NO_BMI2" IN_LIST _bcf_object_definitions)
        target_compile_definitions(test_${name} PRIVATE BCF_NO_BMI2)
    endif()
    # Inline private arithmetic must use the same capability policy as the
    # linked objects, including fixtures that construct reciprocal metadata.
    if("DRAUGR_BCF_TEST_FORCE_NO_UINT128" IN_LIST _bcf_object_definitions)
        target_compile_definitions(test_${name} PRIVATE
            DRAUGR_BCF_TEST_FORCE_NO_UINT128)
    endif()
    if(portable AND NOT BCF_RUNTIME_TEST_NO_TEST_SCALAR_ONLY)
        target_compile_definitions(test_${name} PRIVATE
            DRAUGR_BCF_TEST_SCALAR_ONLY)
    elseif(DRAUGR_BUILD_BCF_AVX2_TU)
        target_compile_definitions(test_${name} PRIVATE
            DRAUGR_BCF_RUNTIME_DISPATCH)
    endif()
endfunction()

function(add_bcf_runtime_test name source objects portable)
    add_bcf_runtime_program(${name} ${source} "${objects}" ${portable} ${ARGN})
    add_test(NAME ${name} COMMAND test_${name})
endfunction()

# Link the public drivers against the same production objects. Keep the
# driver's optimization and dispatch settings consistent with each build.
function(add_bcf_public_program name source objects)
    cmake_parse_arguments(PUBLIC_TEST "SCALAR_ONLY;OPTIMIZED" "" "" ${ARGN})
    dr_add_test_program(${name} NO_DRAUGR SRCS ${source})
    target_sources(test_${name} PRIVATE $<TARGET_OBJECTS:${objects}>)
    target_include_directories(test_${name} PRIVATE
        ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(test_${name} m pthread)
    target_compile_definitions(test_${name} PRIVATE DRAUGR_BCF_PUBLIC_ONLY)
    if(PUBLIC_TEST_SCALAR_ONLY)
        target_compile_definitions(test_${name} PRIVATE DRAUGR_BCF_TEST_SCALAR_ONLY)
    endif()
    if(PUBLIC_TEST_OPTIMIZED)
        target_compile_options(test_${name} PRIVATE -O3 -fomit-frame-pointer)
        if(NOT CMAKE_CROSSCOMPILING AND CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(test_${name} PRIVATE -march=native)
        endif()
        if(DRAUGR_BCF_TEST_IPO_SUPPORTED)
            set_property(TARGET test_${name} PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
        endif()
    endif()
endfunction()
