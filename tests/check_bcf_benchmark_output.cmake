if(NOT DEFINED BCF_BENCHMARK OR NOT EXISTS "${BCF_BENCHMARK}")
    message(FATAL_ERROR "BCF benchmark executable was not supplied")
endif()

execute_process(
    COMMAND "${BCF_BENCHMARK}"
        --workload load --variant bcf53 --interface static
        --buckets 8 --items 1 --operations 1000 --trials 3 --seed 42
    RESULT_VARIABLE result
    OUTPUT_VARIABLE output
    ERROR_VARIABLE errors)
if(NOT result EQUAL 0)
    message(FATAL_ERROR "BCF benchmark failed (${result}): ${errors}")
endif()

string(REGEX MATCHALL
    "statistic=trial trial=[0-9]+ master_seed=[0-9]+ trial_seed=[0-9]+" trial_rows
    "${output}")
list(LENGTH trial_rows trial_count)
if(NOT trial_count EQUAL 3)
    message(FATAL_ERROR "expected three seed-identified trial rows:\n${output}")
endif()
set(trial_seeds)
foreach(trial_row IN LISTS trial_rows)
    string(REGEX REPLACE ".*trial_seed=([0-9]+).*" "\\1" trial_seed "${trial_row}")
    list(APPEND trial_seeds "${trial_seed}")
endforeach()
list(REMOVE_DUPLICATES trial_seeds)
list(LENGTH trial_seeds unique_trial_seed_count)
if(NOT unique_trial_seed_count EQUAL 3)
    message(FATAL_ERROR "expected three independently derived trial seeds:\n${output}")
endif()

# Trial zero has one identity independent of the requested repetition count.
# The state test compares the actual precomputed arrays; this CLI check keeps
# the emitted master/trial seed contract visible to users and scripts.
foreach(trials IN ITEMS 1 2)
    execute_process(
        COMMAND "${BCF_BENCHMARK}"
            --workload throughput --variant bcf53 --operation lookup
            --query-set absent --interface static --buckets 128 --items 5500
            --operations 20000 --max-expansions 0 --seed 42 --trials ${trials}
        RESULT_VARIABLE trial_seed_result_${trials}
        OUTPUT_VARIABLE trial_seed_output_${trials}
        ERROR_VARIABLE trial_seed_errors_${trials})
    if(NOT trial_seed_result_${trials} EQUAL 0)
        message(FATAL_ERROR "trial-seed run (${trials}) failed: ${trial_seed_errors_${trials}}")
    endif()
    string(REGEX MATCH
        "statistic=trial trial=1 master_seed=42 trial_seed=[0-9]+"
        trial_seed_row_${trials} "${trial_seed_output_${trials}}")
    if(NOT trial_seed_row_${trials})
        message(FATAL_ERROR "missing trial-zero seed row (${trials}):\n${trial_seed_output_${trials}}")
    endif()
endforeach()
string(REGEX REPLACE ".*trial_seed=([0-9]+).*" "\\1" single_trial_seed
    "${trial_seed_row_1}")
string(REGEX REPLACE ".*trial_seed=([0-9]+).*" "\\1" repeated_trial_zero_seed
    "${trial_seed_row_2}")
if(NOT single_trial_seed STREQUAL repeated_trial_zero_seed)
    message(FATAL_ERROR "--trials 1 changed trial zero seed: ${single_trial_seed} vs ${repeated_trial_zero_seed}")
endif()

# A scalar and a one-thread concurrent insertion share the populated initial
# state; empty construction remains separately named rather than implicit.
foreach(workload IN ITEMS throughput concurrent)
    execute_process(
        COMMAND "${BCF_BENCHMARK}"
            --workload ${workload} --variant bcf52t --operation insert
            --interface dynamic --buckets 128 --items 3000 --operations 1000
            --threads 1 --max-expansions 0 --trials 1 --seed 42
        RESULT_VARIABLE initial_result_${workload}
        OUTPUT_VARIABLE initial_output_${workload}
        ERROR_VARIABLE initial_errors_${workload})
    if(NOT initial_result_${workload} EQUAL 0)
        message(FATAL_ERROR "${workload} populated insertion failed: ${initial_errors_${workload}}")
    endif()
    foreach(required "initial_state=populated initial_stored=3000" "stored=4000")
        string(FIND "${initial_output_${workload}}" "${required}" initial_found)
        if(initial_found EQUAL -1)
            message(FATAL_ERROR "${workload} populated insertion missing '${required}':\n${initial_output_${workload}}")
        endif()
    endforeach()
endforeach()
execute_process(
    COMMAND "${BCF_BENCHMARK}"
        --workload throughput --variant bcf52t --operation insert
        --initial-state empty --interface dynamic --buckets 128 --items 3000
        --operations 1000 --threads 1 --max-expansions 0 --trials 1 --seed 42
    RESULT_VARIABLE empty_result
    OUTPUT_VARIABLE empty_output
    ERROR_VARIABLE empty_errors)
if(NOT empty_result EQUAL 0)
    message(FATAL_ERROR "empty insertion failed: ${empty_errors}")
endif()
foreach(required "initial_state=empty initial_stored=0" "stored=1000")
    string(FIND "${empty_output}" "${required}" empty_found)
    if(empty_found EQUAL -1)
        message(FATAL_ERROR "empty insertion missing '${required}':\n${empty_output}")
    endif()
endforeach()

foreach(required
        "statistic=median-rate trials=3"
        "trial_state attempted=["
        "attempt_Mops/s"
        "trial_storage logical=[")
    string(FIND "${output}" "${required}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "missing '${required}':\n${output}")
    endif()
endforeach()

# Dynamic FPR trials may finish at different levels.  They must report their
# own states and a pooled result with explicit state ranges, never trial zero's
# footprint as the aggregate footprint.
execute_process(
    COMMAND "${BCF_BENCHMARK}"
        --workload fpr --variant bcf53 --interface dynamic
        --buckets 16 --items 1051 --operations 100 --trials 4
        --max-expansions 1 --seed 42
    RESULT_VARIABLE fpr_result
    OUTPUT_VARIABLE fpr_output
    ERROR_VARIABLE fpr_errors)
if(NOT fpr_result EQUAL 0)
    message(FATAL_ERROR "dynamic FPR benchmark failed (${fpr_result}): ${fpr_errors}")
endif()
string(REGEX MATCHALL
    "statistic=trial trial=[0-9]+ master_seed=[0-9]+ trial_seed=[0-9]+"
    fpr_trial_rows
    "${fpr_output}")
list(LENGTH fpr_trial_rows fpr_trial_count)
if(NOT fpr_trial_count EQUAL 4)
    message(FATAL_ERROR "expected four stateful FPR trial rows:\n${fpr_output}")
endif()
foreach(required "statistic=pooled trial=0" "pooled_fpr_state level=["
                 "pooled_trial_storage logical=[" "query_ci95=["
                 "pooled_query_ci95=[")
    string(FIND "${fpr_output}" "${required}" fpr_found)
    if(fpr_found EQUAL -1)
        message(FATAL_ERROR "missing dynamic FPR '${required}':\n${fpr_output}")
    endif()
endforeach()

# Static X history keeps one independently reported trial per epoch, followed
# by a separate pooled result for each epoch.
execute_process(
    COMMAND "${BCF_BENCHMARK}"
        --workload fpr --variant bcf53x --interface static
        --buckets 64 --items 100 --operations 100 --trials 2
        --expansion-level 1 --seed 42
    RESULT_VARIABLE history_result
    OUTPUT_VARIABLE history_output
    ERROR_VARIABLE history_errors)
if(NOT history_result EQUAL 0)
    message(FATAL_ERROR "static X-history FPR benchmark failed (${history_result}): ${history_errors}")
endif()
foreach(required "statistic=trial trial=1 master_seed=" "trial_seed=" "epoch=0"
                 "epoch=1" "statistic=pooled trial=0 master_seed=42 epoch=0"
                 "statistic=pooled trial=0 master_seed=42 epoch=1")
    string(FIND "${history_output}" "${required}" history_found)
    if(history_found EQUAL -1)
        message(FATAL_ERROR "missing X-history FPR '${required}':\n${history_output}")
    endif()
endforeach()

# Present deletes must draw their keys from the operation partition, not an
# independently partitioned population slice. This deliberately uneven split
# gives one worker two operations but only one population key under the former
# scheduler, which caused a duplicate delete and a false failed operation.
foreach(interface IN ITEMS static dynamic)
    execute_process(
        COMMAND "${BCF_BENCHMARK}"
            --workload concurrent --operation delete --variant bcf52t
            --interface ${interface} --buckets 8 --items 8 --operations 7
            --threads 5 --trials 1 --max-expansions 0 --seed 42
        RESULT_VARIABLE delete_result
        OUTPUT_VARIABLE delete_output
        ERROR_VARIABLE delete_errors)
    if(NOT delete_result EQUAL 0)
        message(FATAL_ERROR "${interface} concurrent present delete failed (${delete_result}): ${delete_errors}")
    endif()
    foreach(required "attempted=7" "success=7")
        string(FIND "${delete_output}" "${required}" delete_found)
        if(delete_found EQUAL -1)
            message(FATAL_ERROR "${interface} concurrent present delete missing '${required}':\n${delete_output}")
        endif()
    endforeach()
    if(interface STREQUAL "dynamic")
        string(FIND "${delete_output}" "stored=1" delete_stored)
        if(delete_stored EQUAL -1)
            message(FATAL_ERROR "managed concurrent present delete did not retain one item:\n${delete_output}")
        endif()
    endif()
endforeach()

# Absent deletion uses a schedule verified negative before timing, so every
# timed deletion must reject and the populated filter must remain unchanged.
foreach(interface IN ITEMS static dynamic)
    execute_process(
        COMMAND "${BCF_BENCHMARK}"
            --workload throughput --operation delete --query-set absent
            --variant bcf53 --interface ${interface} --buckets 8 --items 80
            --operations 100 --trials 1 --max-expansions 0 --seed 42
        RESULT_VARIABLE absent_scalar_result
        OUTPUT_VARIABLE absent_scalar_output
        ERROR_VARIABLE absent_scalar_errors)
    if(NOT absent_scalar_result EQUAL 0)
        message(FATAL_ERROR "${interface} scalar absent delete failed (${absent_scalar_result}): ${absent_scalar_errors}")
    endif()
    foreach(required "attempted=100" "success=0")
        string(FIND "${absent_scalar_output}" "${required}" absent_scalar_found)
        if(absent_scalar_found EQUAL -1)
            message(FATAL_ERROR "${interface} scalar absent delete missing '${required}':\n${absent_scalar_output}")
        endif()
    endforeach()
    if(interface STREQUAL "dynamic")
        string(FIND "${absent_scalar_output}" "stored=80" absent_scalar_stored)
        if(absent_scalar_stored EQUAL -1)
            message(FATAL_ERROR "managed scalar absent delete changed the population:\n${absent_scalar_output}")
        endif()
    endif()

    execute_process(
        COMMAND "${BCF_BENCHMARK}"
            --workload concurrent --operation delete --query-set absent
            --variant bcf52t --interface ${interface} --buckets 8 --items 80
            --operations 100 --threads 2 --trials 1 --max-expansions 0 --seed 42
        RESULT_VARIABLE absent_concurrent_result
        OUTPUT_VARIABLE absent_concurrent_output
        ERROR_VARIABLE absent_concurrent_errors)
    if(NOT absent_concurrent_result EQUAL 0)
        message(FATAL_ERROR "${interface} concurrent absent delete failed (${absent_concurrent_result}): ${absent_concurrent_errors}")
    endif()
    foreach(required "attempted=100" "success=0")
        string(FIND "${absent_concurrent_output}" "${required}" absent_concurrent_found)
        if(absent_concurrent_found EQUAL -1)
            message(FATAL_ERROR "${interface} concurrent absent delete missing '${required}':\n${absent_concurrent_output}")
        endif()
    endforeach()
    if(interface STREQUAL "dynamic")
        string(FIND "${absent_concurrent_output}" "stored=80" absent_concurrent_stored)
        if(absent_concurrent_stored EQUAL -1)
            message(FATAL_ERROR "managed concurrent absent delete changed the population:\n${absent_concurrent_output}")
        endif()
    endif()
endforeach()

# Batch mutation stops at its first unsuccessful input; it cannot characterize
# a batch of stable unsuccessful deletes without changing the public contract.
execute_process(
    COMMAND "${BCF_BENCHMARK}"
        --workload batch --operation delete --query-set absent
        --variant bcf53 --interface static --buckets 8 --items 80
        --operations 100 --batch-size 8 --trials 1 --max-expansions 0 --seed 42
    RESULT_VARIABLE absent_batch_result
    OUTPUT_VARIABLE absent_batch_output
    ERROR_VARIABLE absent_batch_errors)
if(absent_batch_result EQUAL 0)
    message(FATAL_ERROR "batch absent delete unexpectedly succeeded:\n${absent_batch_output}")
endif()
string(FIND "${absent_batch_errors}" "batch delete with query-set absent is unsupported"
    absent_batch_diagnostic)
if(absent_batch_diagnostic EQUAL -1)
    message(FATAL_ERROR "batch absent delete lacked its diagnostic:\n${absent_batch_errors}")
endif()

# A mixed run may stop part way through one worker's ten-operation cycle.
# Its final population follows committed deletes and replacements; it need not
# equal the initial population.  These cases used to fail after healthy
# partial cycles because the benchmark always required the initial count.
foreach(interface IN ITEMS static dynamic)
    execute_process(
        COMMAND "${BCF_BENCHMARK}"
            --workload throughput --operation mixed --variant bcf53
            --interface ${interface} --buckets 64 --items 50 --operations 11
            --trials 1 --max-expansions 0 --seed 42
        RESULT_VARIABLE scalar_partial_result
        OUTPUT_VARIABLE scalar_partial_output
        ERROR_VARIABLE scalar_partial_errors)
    if(NOT scalar_partial_result EQUAL 0)
        message(FATAL_ERROR "${interface} scalar partial mixed run failed (${scalar_partial_result}): ${scalar_partial_errors}")
    endif()
    string(FIND "${scalar_partial_output}" "attempted=11" scalar_partial_done)
    if(scalar_partial_done EQUAL -1)
        message(FATAL_ERROR "${interface} scalar partial mixed run did not complete all operations:\n${scalar_partial_output}")
    endif()
    if(interface STREQUAL "dynamic")
        string(FIND "${scalar_partial_output}" "stored=49" scalar_partial_stored)
        if(scalar_partial_stored EQUAL -1)
            message(FATAL_ERROR "managed scalar partial mixed run did not retain 49 records:\n${scalar_partial_output}")
        endif()
    endif()

    execute_process(
        COMMAND "${BCF_BENCHMARK}"
            --workload concurrent --operation mixed --variant bcf52t
            --interface ${interface} --buckets 64 --items 50 --operations 30
            --threads 2 --trials 1 --max-expansions 0 --seed 42
        RESULT_VARIABLE concurrent_partial_result
        OUTPUT_VARIABLE concurrent_partial_output
        ERROR_VARIABLE concurrent_partial_errors)
    if(NOT concurrent_partial_result EQUAL 0)
        message(FATAL_ERROR "${interface} concurrent partial mixed run failed (${concurrent_partial_result}): ${concurrent_partial_errors}")
    endif()
    string(FIND "${concurrent_partial_output}" "attempted=30" concurrent_partial_done)
    if(concurrent_partial_done EQUAL -1)
        message(FATAL_ERROR "${interface} concurrent partial mixed run did not complete all operations:\n${concurrent_partial_output}")
    endif()
    if(interface STREQUAL "dynamic")
        string(FIND "${concurrent_partial_output}" "stored=44" concurrent_partial_stored)
        if(concurrent_partial_stored EQUAL -1)
            message(FATAL_ERROR "managed concurrent partial mixed run did not retain 44 records:\n${concurrent_partial_output}")
        endif()
    endif()
endforeach()

execute_process(
    COMMAND "${BCF_BENCHMARK}"
        --workload count --variant bcf53 --interface static
        --buckets 8 --items 100 --operations 1 --trials 1 --seed 42
    RESULT_VARIABLE count_result
    OUTPUT_VARIABLE count_output
    ERROR_VARIABLE count_errors)
if(NOT count_result EQUAL 0)
    message(FATAL_ERROR "BCF count benchmark failed (${count_result}): ${count_errors}")
endif()
foreach(required "count      hot" "count      evicted")
    string(FIND "${count_output}" "${required}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "missing count '${required}':\n${count_output}")
    endif()
endforeach()

# A fixed managed warm-up can reach a small target level before its periodic
# metadata refresh; the following FULL must confirm the reached level.
execute_process(
    COMMAND "${BCF_BENCHMARK}"
        --interface dynamic --dynamic-size max --variant bcf53
        --buckets 8 --items 1 --operations 1 --max-expansions 1
        --workload throughput --operation lookup --trials 1 --seed 42
    RESULT_VARIABLE small_max_result
    OUTPUT_VARIABLE small_max_output
    ERROR_VARIABLE small_max_errors)
if(NOT small_max_result EQUAL 0)
    message(FATAL_ERROR "small fixed dynamic-size max benchmark failed (${small_max_result}): ${small_max_errors}")
endif()
string(FIND "${small_max_output}" "final_level=1" small_max_level)
if(small_max_level EQUAL -1)
    message(FATAL_ERROR "small fixed dynamic-size max did not reach level one:\n${small_max_output}")
endif()

string(FIND "${output}" "statistic=median trial=" obsolete)
if(NOT obsolete EQUAL -1)
    message(FATAL_ERROR "found obsolete whole-trial median summary:\n${output}")
endif()

execute_process(
    COMMAND "${BCF_BENCHMARK}"
        --workload merge --variant bcf53 --interface static
        --buckets 8 --items 100 --operations 1 --trials 3 --seed 42
        --merge-mode public
    RESULT_VARIABLE merge_result
    OUTPUT_VARIABLE merge_output
    ERROR_VARIABLE merge_errors)
if(NOT merge_result EQUAL 0)
    message(FATAL_ERROR "BCF merge benchmark failed (${merge_result}): ${merge_errors}")
endif()
foreach(required
        "statistic=median-rate trials=3"
        "merge_trials=3 merge_successes=3")
    string(FIND "${merge_output}" "${required}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "missing merge '${required}':\n${merge_output}")
    endif()
endforeach()
string(FIND "${merge_output}" "statistic=median trial=" merge_obsolete)
if(NOT merge_obsolete EQUAL -1)
    message(FATAL_ERROR "found obsolete merge median summary:\n${merge_output}")
endif()

# Direct merge modes are fixed-profile diagnostics. X profiles implement only
# their public merge, and a mixed selection must fail before emitting any
# partial fixed-profile results or benchmark heading.
foreach(x_variant IN ITEMS bcf53x bcf36x bcf52tx)
    foreach(x_mode IN ITEMS reinsert direct-ordered direct-shuffled)
        execute_process(
            COMMAND "${BCF_BENCHMARK}"
                --workload merge --variant ${x_variant} --interface static
                --buckets 64 --items 10 --operations 1 --trials 1 --seed 42
                --expansion-level 1 --merge-mode ${x_mode}
            RESULT_VARIABLE x_mode_result
            OUTPUT_VARIABLE x_mode_output
            ERROR_VARIABLE x_mode_errors)
        if(x_mode_result EQUAL 0)
            message(FATAL_ERROR "${x_variant} accepted unsupported ${x_mode} merge:\n${x_mode_output}")
        endif()
        string(FIND "${x_mode_output}" "variant workload" x_mode_heading)
        if(NOT x_mode_heading EQUAL -1)
            message(FATAL_ERROR "${x_variant} emitted output before rejecting ${x_mode}:\n${x_mode_output}")
        endif()
        string(FIND "${x_mode_errors}" "${x_variant} supports only --merge-mode public" x_mode_error)
        if(x_mode_error EQUAL -1)
            message(FATAL_ERROR "${x_variant} did not explain unsupported ${x_mode}:\n${x_mode_errors}")
        endif()
    endforeach()
endforeach()

execute_process(
    COMMAND "${BCF_BENCHMARK}"
        --workload merge --variant all --interface static
        --buckets 64 --items 10 --operations 1 --trials 1 --seed 42
        --expansion-level 1 --merge-mode direct-shuffled
    RESULT_VARIABLE all_mode_result
    OUTPUT_VARIABLE all_mode_output
    ERROR_VARIABLE all_mode_errors)
if(all_mode_result EQUAL 0)
    message(FATAL_ERROR "all variants accepted an unsupported mixed merge mode:\n${all_mode_output}")
endif()
string(FIND "${all_mode_output}" "variant workload" all_mode_heading)
if(NOT all_mode_heading EQUAL -1)
    message(FATAL_ERROR "all variants emitted partial benchmark output before rejecting their merge mode:\n${all_mode_output}")
endif()
string(FIND "${all_mode_errors}" "bcf53x supports only --merge-mode public" all_mode_error)
if(all_mode_error EQUAL -1)
    message(FATAL_ERROR "all variants did not identify the unsupported X merge mode:\n${all_mode_errors}")
endif()

execute_process(
    COMMAND "${BCF_BENCHMARK}"
        --workload merge --variant bcf53 --interface static
        --buckets 64 --items 10 --operations 1 --trials 1 --seed 42
        --merge-mode direct-ordered
    RESULT_VARIABLE fixed_direct_result
    OUTPUT_VARIABLE fixed_direct_output
    ERROR_VARIABLE fixed_direct_errors)
if(NOT fixed_direct_result EQUAL 0)
    message(FATAL_ERROR "fixed direct merge benchmark failed (${fixed_direct_result}): ${fixed_direct_errors}")
endif()
string(FIND "${fixed_direct_output}" "merge_mode=direct-ordered" fixed_direct_mode)
if(fixed_direct_mode EQUAL -1)
    message(FATAL_ERROR "fixed direct merge did not report its effective mode:\n${fixed_direct_output}")
endif()

foreach(inputs IN ITEMS self right-max)
    execute_process(
        COMMAND "${BCF_BENCHMARK}" --workload merge --variant bcf53x
            --interface dynamic --buckets 64 --items 10 --operations 1
            --trials 1 --max-expansions 2 --key-schedule permutation
            --merge-inputs ${inputs} --output kv
        RESULT_VARIABLE input_result OUTPUT_VARIABLE input_rows)
    if(NOT input_result EQUAL 0 OR NOT input_rows MATCHES "completed=20 successes=20"
       OR NOT input_rows MATCHES "population_digest=([0-9]+) operation_digest=([0-9]+)")
        message(FATAL_ERROR "invalid ${inputs} merge output:\n${input_rows}")
    endif()
    if(inputs STREQUAL "self")
        if(NOT CMAKE_MATCH_1 STREQUAL CMAKE_MATCH_2 OR
           NOT input_rows MATCHES "inputs=self left_level=0 right_level=0")
            message(FATAL_ERROR "self-merge used different inputs:\n${input_rows}")
        endif()
    elseif(NOT input_rows MATCHES "inputs=right-max left_level=0 right_level=2")
        message(FATAL_ERROR "right input did not reach the requested level:\n${input_rows}")
    endif()
endforeach()

execute_process(
    COMMAND "${BCF_BENCHMARK}"
        --workload merge --variant bcf53x --interface static
        --buckets 64 --items 10 --operations 1 --trials 1 --seed 42
        --expansion-level 1 --merge-mode public
    RESULT_VARIABLE x_public_result
    OUTPUT_VARIABLE x_public_output
    ERROR_VARIABLE x_public_errors)
if(NOT x_public_result EQUAL 0)
    message(FATAL_ERROR "X public merge benchmark failed (${x_public_result}): ${x_public_errors}")
endif()
string(FIND "${x_public_output}" "merge_mode=public" x_public_mode)
if(x_public_mode EQUAL -1)
    message(FATAL_ERROR "X public merge did not report its effective mode:\n${x_public_output}")
endif()

execute_process(
    COMMAND "${BCF_BENCHMARK}"
        --workload merge --variant bcf53x --interface dynamic
        --buckets 64 --items 10 --operations 1 --trials 1 --seed 42
        --max-expansions 1 --merge-mode public
    RESULT_VARIABLE dynamic_public_result
    OUTPUT_VARIABLE dynamic_public_output
    ERROR_VARIABLE dynamic_public_errors)
if(NOT dynamic_public_result EQUAL 0)
    message(FATAL_ERROR "managed X public merge benchmark failed (${dynamic_public_result}): ${dynamic_public_errors}")
endif()
string(FIND "${dynamic_public_output}" "merge_mode=public" dynamic_public_mode)
if(dynamic_public_mode EQUAL -1)
    message(FATAL_ERROR "managed X public merge did not report its effective mode:\n${dynamic_public_output}")
endif()

# Stateful mixed/churn trials should report the requested operation count when
# all deletes and replacements succeed.  A censored stateful trial is excluded
# from the rate summary instead of being reported as a complete run.
foreach(case IN ITEMS scalar_mixed concurrent_churn)
    if(case STREQUAL "scalar_mixed")
        set(command_args
            --workload throughput --operation mixed --variant bcf53 --interface static
            --buckets 64 --items 100 --operations 1000 --trials 2 --seed 42)
    else()
        set(command_args
            --workload concurrent --operation churn --variant bcf52t --interface static
            --buckets 64 --items 100 --operations 1000 --trials 2 --threads 1 --seed 42)
    endif()
    execute_process(
        COMMAND "${BCF_BENCHMARK}" ${command_args}
        RESULT_VARIABLE state_result
        OUTPUT_VARIABLE state_output
        ERROR_VARIABLE state_errors)
    if(NOT state_result EQUAL 0)
        message(FATAL_ERROR "${case} benchmark failed (${state_result}): ${state_errors}")
    endif()
    string(FIND "${state_output}" "trial_state attempted=[1000,1000,1000]" state_completed)
    if(state_completed EQUAL -1)
        message(FATAL_ERROR "${case} did not complete all requested operations:\n${state_output}")
    endif()
    string(FIND "${state_output}" "trial_status=censored" state_censored)
    if(NOT state_censored EQUAL -1)
        message(FATAL_ERROR "${case} unexpectedly censored a successful churn run:\n${state_output}")
    endif()
endforeach()
