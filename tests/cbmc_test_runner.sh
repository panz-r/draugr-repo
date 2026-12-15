#!/bin/bash
# cbmc_test_runner.sh — Run a CBMC harness and check results
#
# Usage: cbmc_test_runner.sh [--expect-failure [--expect-property property]] cbmc_args...
#
# Exit codes:
#   0  = CBMC returned "VERIFICATION SUCCESSFUL"
#   1  = CBMC returned "VERIFICATION FAILED" (counterexample found)
#   2  = Tool/declaration error, abnormal exit, or incomplete mutation proof
#
# --expect-failure: invert the result (0→1, 1→0). Used for mutation tests
#                  that deliberately break invariants and should produce
#                  counterexamples.
# --expect-property: with --expect-failure, require the named CBMC assertion
#                    among the failing properties. An unrelated failure alone
#                    cannot kill a mutation. Other failures are retained, not
#                    forbidden; assertion-exclusive claims need a log audit.
# CBMC_LOG_FILE optionally retains raw output as it is produced, including
# partial diagnostics on timeout. Use a unique path per process.

set -euo pipefail

EXPECT_FAILURE=0
EXPECT_PROPERTY=""
while [[ "${1:-}" == --* ]]; do
    case "$1" in
        --expect-failure)
            EXPECT_FAILURE=1
            shift
            ;;
        --expect-property)
            if [[ $# -lt 2 || -z "$2" ]]; then
                echo "FAIL: --expect-property requires an assertion identifier"
                exit 2
            fi
            EXPECT_PROPERTY="$2"
            shift 2
            ;;
        *)
            echo "FAIL: unknown runner option: $1"
            exit 2
            ;;
    esac
done

if [[ -n "$EXPECT_PROPERTY" && $EXPECT_FAILURE -ne 1 ]]; then
    echo "FAIL: --expect-property requires --expect-failure"
    exit 2
fi

CBMC_CMD="${1:-cbmc}"
shift

# Keep model checking from exhausting the host. Values are in KiB, matching
# POSIX ulimit -v. Individual CTest entries may lower this further.
CBMC_MEMORY_KB="${CBMC_MEMORY_KB:-4194304}"
if [[ "$CBMC_MEMORY_KB" =~ ^[0-9]+$ ]] && [[ "$CBMC_MEMORY_KB" -gt 0 ]]; then
    ulimit -v "$CBMC_MEMORY_KB"
fi

# Run CBMC. Write requested diagnostics directly so an external timeout does
# not discard them with the shell's command-substitution buffer.
CBMC_STATUS=0
if [[ -n "${CBMC_LOG_FILE:-}" ]]; then
    "${CBMC_CMD}" "$@" > "$CBMC_LOG_FILE" 2>&1 || CBMC_STATUS=$?
    OUTPUT=$(< "$CBMC_LOG_FILE")
else
    OUTPUT=$("${CBMC_CMD}" "$@" 2>&1) || CBMC_STATUS=$?
fi

# Optional raw diagnostics for serial follow-up runs. Never turn missing or
# conflicting declarations into a nominal proof pass. DFCC can also leave a
# stale call signature: CBMC supplies a nondeterministic missing argument and
# continues. Such a transformed program is not acceptable proof evidence.
INVALID_HARNESS_DIAGNOSTIC='implicit function declaration|function .* is not declared|no body for (function|callee)|\.no-body\.|PARSING ERROR|CONVERSION ERROR|not enough arguments|too many arguments|inserting non-deterministic value'
if grep -Eq "$INVALID_HARNESS_DIAGNOSTIC" <<<"$OUTPUT"; then
    echo "FAIL: invalid CBMC harness declarations or conversion"
    grep -E "$INVALID_HARNESS_DIAGNOSTIC" <<<"$OUTPUT"
    exit 2
fi

# Check for verification result
# Here-strings avoid a producer SIGPIPE under pipefail when grep exits early
# on a large solver log.
if grep -q "VERIFICATION SUCCESSFUL" <<<"$OUTPUT"; then
    if [[ $CBMC_STATUS -ne 0 ]]; then
        echo "FAIL: CBMC did not exit successfully (status $CBMC_STATUS)"
        exit 2
    fi
    if [[ $EXPECT_FAILURE -eq 1 ]]; then
        echo "FAIL: mutation test expected a counterexample but verification succeeded"
        exit 1
    fi
    echo "PASS: verification successful"
    exit 0
elif grep -q "VERIFICATION FAILED" <<<"$OUTPUT"; then
    if [[ $CBMC_STATUS -ne 10 ]]; then
        echo "FAIL: unexpected CBMC counterexample exit status $CBMC_STATUS"
        exit 2
    fi
    grep -E '^\[[^]]+\].*: FAILURE$' <<<"$OUTPUT" || true
    if [[ $EXPECT_FAILURE -eq 1 ]]; then
        if grep -Eq '^\[[^]]*\.unwind\.[^]]*\].*: FAILURE$' <<<"$OUTPUT"; then
            echo "FAIL: insufficient unwinding is not a mutation counterexample"
            exit 2
        fi
        if [[ -n "$EXPECT_PROPERTY" ]]; then
            # Match the entire assertion description following CBMC's location.
            # A different assertion may end in the same identifier.
            failure='^\[[^]]+\] line [0-9]+ (.*): FAILURE$'
            matched=0
            while IFS= read -r line; do
                if [[ $line =~ $failure && ${BASH_REMATCH[1]} == "$EXPECT_PROPERTY" ]]; then
                    matched=1
                    break
                fi
            done <<<"$OUTPUT"
            if (( !matched )); then
                echo "FAIL: mutation did not violate expected property: $EXPECT_PROPERTY"
                exit 2
            fi
        fi
        echo "PASS: mutation test found counterexample as expected"
        exit 0
    fi
    echo "FAIL: verification failed (counterexample found)"
    exit 1
else
    echo "FAIL: could not determine CBMC result"
    echo "$OUTPUT" | tail -20
    exit 2
fi
