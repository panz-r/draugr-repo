if(NOT DEFINED RELEASE_EXE OR NOT DEFINED TELEMETRY_EXE)
    message(FATAL_ERROR "RELEASE_EXE and TELEMETRY_EXE are required")
endif()

execute_process(
    COMMAND "${RELEASE_EXE}"
    RESULT_VARIABLE release_result
    OUTPUT_VARIABLE release_digest
    ERROR_VARIABLE release_error)
if(NOT release_result EQUAL 0)
    message(FATAL_ERROR "release digest failed: ${release_error}")
endif()

execute_process(
    COMMAND "${TELEMETRY_EXE}"
    RESULT_VARIABLE telemetry_result
    OUTPUT_VARIABLE telemetry_digest
    ERROR_VARIABLE telemetry_error)
if(NOT telemetry_result EQUAL 0)
    message(FATAL_ERROR "telemetry digest failed: ${telemetry_error}")
endif()

if(NOT release_digest STREQUAL telemetry_digest)
    message(FATAL_ERROR
        "telemetry changed E-CRD decisions: release=${release_digest} telemetry=${telemetry_digest}")
endif()
