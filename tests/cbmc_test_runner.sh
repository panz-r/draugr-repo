#!/bin/bash
# cbmc_test_runner.sh — Run a CBMC harness and check results
#
# Usage: cbmc_test_runner.sh [--expect-failure] cbmc_args...
#
# Exit codes:
#   0  = CBMC returned "VERIFICATION SUCCESSFUL"
#   1  = CBMC returned "VERIFICATION FAILED" (counterexample found)
#   2  = CBMC crashed or was not found
#
# --expect-failure: invert the result (0→1, 1→0). Used for mutation tests
#                  that deliberately break invariants and should produce
#                  counterexamples.

set -euo pipefail

EXPECT_FAILURE=0
if [[ "${1:-}" == "--expect-failure" ]]; then
    EXPECT_FAILURE=1
    shift
fi

CBMC_CMD="${1:-cbmc}"
shift

# Run CBMC, capture output
OUTPUT=$("${CBMC_CMD}" "$@" 2>&1) || true

# Check for verification result
if echo "$OUTPUT" | grep -q "VERIFICATION SUCCESSFUL"; then
    if [[ $EXPECT_FAILURE -eq 1 ]]; then
        echo "FAIL: mutation test expected a counterexample but verification succeeded"
        exit 1
    fi
    echo "PASS: verification successful"
    exit 0
elif echo "$OUTPUT" | grep -q "VERIFICATION FAILED"; then
    if [[ $EXPECT_FAILURE -eq 1 ]]; then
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