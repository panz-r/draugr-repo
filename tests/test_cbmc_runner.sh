#!/bin/bash
# Exercise the verdict parser without running a solver.
set -euo pipefail
runner=$1
check() {
    local expected=$1 status=0
    shift
    "$runner" --expect-failure --expect-property wanted bash -c '
        printf "[main.assertion.1] line 11 %s: FAILURE\n" "$@"
        echo "VERIFICATION FAILED"
        exit 10
    ' mock "$@" || status=$?
    if (( status != expected )); then
        echo "Expected status $expected, got $status for $*" >&2
        exit 1
    fi
}
check 0 wanted
check 0 other wanted
check 2 unrelated_wanted
check 2 'unrelated wanted'
check 2 wanted_extra
