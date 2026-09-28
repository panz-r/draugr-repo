# A one-operation digest is the newly inserted key after 32 warmup keys.
function(check_seed seed expected)
    execute_process(COMMAND "${BENCH}" 1 64 hover-bare .5 "${seed}"
        RESULT_VARIABLE status OUTPUT_VARIABLE row OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(NOT status STREQUAL "0" OR
       NOT row MATCHES "^hover-bare,1,64,0[.]5000,${seed},0,[0-9]+,[0-9]+,${expected}$")
        message(FATAL_ERROR "Unexpected trace for seed ${seed}: ${row} (${status})")
    endif()
endfunction()

check_seed(1 1099511627809)
check_seed(16777217 11400715918834826294)
check_seed(18446744073709551615 12413216100537697292)

foreach(args "100bad;64" "1;64x" "1;64;hover-bare;.8x"
             "1;64;hover-bare;.8;-1" "1;64;hover-bare;.8;18446744073709551616"
             "1;64;hover-bare;.8;1;2x")
    execute_process(COMMAND "${BENCH}" ${args} RESULT_VARIABLE status OUTPUT_VARIABLE row)
    if(NOT status STREQUAL "2" OR row)
        message(FATAL_ERROR "Expected argument rejection for ${args}")
    endif()
endforeach()
