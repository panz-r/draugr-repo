# Check the workload and accounting independently of its measured speed.
function(check_run)
    execute_process(COMMAND "${BENCH}" ${ARGN}
        RESULT_VARIABLE status OUTPUT_VARIABLE output ERROR_VARIABLE manifest)
    if(NOT status EQUAL 0 OR NOT output MATCHES "ops/sec")
        message(FATAL_ERROR "bench_htc ${ARGN} failed: ${manifest}")
    endif()
    set(report "${manifest}" PARENT_SCOPE)
endfunction()

check_run(-m i -t 1 -n 1000 -b 64)
foreach(field "warmup 14" "inserted 1000" "final_size 1014" "growths 0"
              "buckets_initial 2048" "buckets_final 2048" "final_capacity 16384"
              "final_load_factor 0.06188965")
    if(NOT report MATCHES "\n${field}\n")
        message(FATAL_ERROR "Missing ${field} in ${report}")
    endif()
endforeach()
check_run(-m mixednogrow -t 4 -n 1000 -f)
if(NOT report MATCHES "\ngrowths 0\n" OR NOT report MATCHES "\nfilter_synchronized 1\n")
    message(FATAL_ERROR "Invalid filtered workload: ${report}")
endif()
check_run(-m j -t 1 -n 1000 -b 64)
if(NOT report MATCHES "\nwarmup 0\n" OR NOT report MATCHES "\ngrowths [1-9]")
    message(FATAL_ERROR "Missing timed growth: ${report}")
endif()

function(check_misses threads ops fraction count actual)
    check_run(-m n -t ${threads} -n ${ops} -c ${fraction})
    if(NOT report MATCHES "\nnegative_fraction_requested ([^\n]+)\n" OR
       NOT CMAKE_MATCH_1 EQUAL fraction)
        message(FATAL_ERROR "Incorrect requested fraction in ${report}")
    endif()
    if(NOT report MATCHES "\nnegative_fraction_actual ([^\n]+)\n" OR
       NOT CMAKE_MATCH_1 EQUAL actual)
        message(FATAL_ERROR "Incorrect observed fraction in ${report}")
    endif()
    if(NOT report MATCHES "\nnegative_lookups ${count}\n")
        message(FATAL_ERROR "Expected ${count} misses in ${report}")
    endif()
endfunction()

check_misses(1 10 0.1 1 0.1)
check_misses(1 10 0.3 3 0.3)
check_misses(4 1 0.125 1 0.25)
check_misses(2 7 0 0 0)
check_misses(2 7 1 14 1)

foreach(args "-t;65" "-t;0" "-n" "-n;1x" "-m;unknown" "-l;nan" "-c;1.5")
    execute_process(COMMAND "${BENCH}" ${args} RESULT_VARIABLE status
        OUTPUT_VARIABLE output ERROR_VARIABLE error)
    if(NOT status EQUAL 1 OR output OR NOT error MATCHES "Invalid bench_htc arguments")
        message(FATAL_ERROR "Expected clean argument rejection for ${args}")
    endif()
endforeach()
