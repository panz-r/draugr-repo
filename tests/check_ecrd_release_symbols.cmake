if(NOT DEFINED NM OR NOT DEFINED ARCHIVE)
    message(FATAL_ERROR "NM and ARCHIVE are required")
endif()

execute_process(
    COMMAND "${NM}" -g --defined-only "${ARCHIVE}"
    RESULT_VARIABLE nm_result
    OUTPUT_VARIABLE symbols
    ERROR_VARIABLE nm_error)
if(NOT nm_result EQUAL 0)
    message(FATAL_ERROR "nm failed: ${nm_error}")
endif()

if(NOT symbols MATCHES "[ \t]ht_ecrd_accounting([\r\n]|$)")
    message(FATAL_ERROR "mandatory E-CRD accounting API missing from release library")
endif()

if(symbols MATCHES
   "ht_ecrd_stats|ht_ecrd_telemetry_|ht_ecrd_bench_|ht_ecrd_debug_")
    message(FATAL_ERROR "diagnostic E-CRD symbol leaked into release library:\n${symbols}")
endif()
