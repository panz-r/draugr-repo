# One driver covers the three published variants and their dynamic-X forms.
# Its selectors provide scalar, batch, load, and concurrent workloads.
dr_add_benchmark(bcf_benchmark
    SRCS bcf_benchmark.c bcf_benchmark_pmu.c
    LINK_OPTS "-lpthread;-lm"
)
set(_BENCH_TARGETS "${_BENCH_TARGETS}" PARENT_SCOPE)
if(DRAUGR_BCF_GROWTH_BENCHMARK)
    target_compile_definitions(bcf_benchmark PRIVATE DRAUGR_BCF_GROWTH_BENCHMARK)
endif()
if(DRAUGR_BCF_LOCK_BENCHMARK)
    target_compile_definitions(bcf_benchmark PRIVATE DRAUGR_BCF_LOCK_BENCHMARK)
endif()
if(DRAUGR_BCF_MERGE_BENCHMARK)
    target_compile_definitions(bcf_benchmark PRIVATE DRAUGR_BCF_MERGE_BENCHMARK)
endif()

# Separate opt-in experiment. Keep these trials out of the report suite.
add_executable(bcf_multiway EXCLUDE_FROM_ALL bcf_multiway.c)
target_link_libraries(bcf_multiway PRIVATE draugr pthread m)
target_compile_options(bcf_multiway PRIVATE -O3 -DNDEBUG -fomit-frame-pointer)
if(DRAUGR_BCF_MERGE_BENCHMARK)
    target_compile_definitions(bcf_multiway PRIVATE DRAUGR_BCF_MERGE_BENCHMARK)
endif()

# Deliberately opt-in: report campaigns are hours-to-days experiments and are
# never dependencies of run_all_benchmarks or a CTest tier.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_custom_target(bcf_report_smoke
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/run_report.py
            --benchmark $<TARGET_FILE:bcf_benchmark> --study smoke --smoke
        DEPENDS bcf_benchmark
        USES_TERMINAL)
endif()

# Optional adapter for the authors' pinned BreadcrumbFilter artifact. Network
# access is strictly opt-in: ordinary builds and CI leave this option disabled.
# The generated checkout remains pristine; headers are copied into the build
# tree and the sole deterministic-merge patch is applied only to that copy.
option(DRAUGR_BCF_FETCH_REFERENCE
    "Fetch and build the pinned BreadcrumbFilter report-benchmark adapter" OFF)
set(DRAUGR_BCF_REFERENCE_ROOT "" CACHE PATH
    "Existing pinned BreadcrumbFilter checkout (disables automatic fetch)")
if(DRAUGR_BCF_FETCH_REFERENCE AND DRAUGR_BCF_REFERENCE_ROOT)
    message(FATAL_ERROR
        "Choose DRAUGR_BCF_FETCH_REFERENCE or DRAUGR_BCF_REFERENCE_ROOT, not both")
endif()
if(DRAUGR_BCF_FETCH_REFERENCE)
    if(NOT Python3_Interpreter_FOUND)
        message(FATAL_ERROR
            "DRAUGR_BCF_FETCH_REFERENCE requires a Python 3 interpreter")
    endif()
    set(DRAUGR_BCF_REFERENCE_ROOT
        ${CMAKE_CURRENT_SOURCE_DIR}/reference/fetch/BreadcrumbFilter)
endif()
if(DRAUGR_BCF_FETCH_REFERENCE OR DRAUGR_BCF_REFERENCE_ROOT)
    if(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
        message(FATAL_ERROR "The pinned BCF reference requires x86-64. Use bcf-report for native measurements.")
    endif()
    enable_language(CXX)
    find_program(BCF_PATCH_EXECUTABLE patch REQUIRED)
    set(BCF_REFERENCE_EXPECTED_REVISION
        01e651db5bfd8478c28be62247bb58d7b82386c6)
    if(DRAUGR_BCF_FETCH_REFERENCE)
        execute_process(
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/reference/fetch.py
                --destination ${DRAUGR_BCF_REFERENCE_ROOT}
                --revision ${BCF_REFERENCE_EXPECTED_REVISION}
            COMMAND_ERROR_IS_FATAL ANY)
    else()
        if(NOT Python3_Interpreter_FOUND)
            message(FATAL_ERROR
                "DRAUGR_BCF_REFERENCE_ROOT verification requires Python 3")
        endif()
        execute_process(
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/reference/fetch.py
                --destination ${DRAUGR_BCF_REFERENCE_ROOT}
                --revision ${BCF_REFERENCE_EXPECTED_REVISION}
                --verify-only
            COMMAND_ERROR_IS_FATAL ANY)
    endif()
    set(BCF_REFERENCE_COPY ${CMAKE_CURRENT_BINARY_DIR}/bcf-reference)
    # Put the pin in the output name so changing the qualified upstream
    # revision necessarily restages the headers even in an existing build.
    set(BCF_REFERENCE_STAMP
        ${BCF_REFERENCE_COPY}/patched-${BCF_REFERENCE_EXPECTED_REVISION}.stamp)
    add_custom_command(
        OUTPUT ${BCF_REFERENCE_STAMP}
        COMMAND ${CMAKE_COMMAND} -E rm -rf ${BCF_REFERENCE_COPY}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${BCF_REFERENCE_COPY}
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                ${DRAUGR_BCF_REFERENCE_ROOT}/include
                ${BCF_REFERENCE_COPY}/include
        COMMAND ${BCF_PATCH_EXECUTABLE} -d ${BCF_REFERENCE_COPY} -p1 -i
                ${CMAKE_CURRENT_SOURCE_DIR}/reference/merge-seed.patch
        COMMAND ${CMAKE_COMMAND} -E touch ${BCF_REFERENCE_STAMP}
        WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/reference/merge-seed.patch
        VERBATIM)
    add_custom_target(bcf_reference_headers DEPENDS ${BCF_REFERENCE_STAMP})

    foreach(BCF_REFERENCE_ISA IN ITEMS avx2 avx512)
        set(BCF_REFERENCE_TARGET bcf_reference_${BCF_REFERENCE_ISA})
        add_executable(${BCF_REFERENCE_TARGET}
            reference/bcf_reference_benchmark.cpp bcf_benchmark_pmu.c)
        add_dependencies(${BCF_REFERENCE_TARGET} bcf_reference_headers)
        target_include_directories(${BCF_REFERENCE_TARGET} PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR} ${BCF_REFERENCE_COPY}/include)
        target_compile_features(${BCF_REFERENCE_TARGET} PRIVATE cxx_std_20)
        target_compile_definitions(${BCF_REFERENCE_TARGET} PRIVATE
            BCF_REFERENCE_DETERMINISTIC_MERGE)
        target_compile_options(${BCF_REFERENCE_TARGET} PRIVATE
            -O3 -DNDEBUG -Wall -mlzcnt)
        if(BCF_REFERENCE_ISA STREQUAL avx2)
            target_compile_options(${BCF_REFERENCE_TARGET} PRIVATE
                -mavx2 -mbmi2 -mpopcnt)
        else()
            target_compile_options(${BCF_REFERENCE_TARGET} PRIVATE
                -mavx512f -mavx512bw -mavx512vl -mavx512vbmi
                -mavx512vbmi2 -mavx512bitalg -mbmi2 -mpopcnt)
        endif()
    endforeach()
endif()
