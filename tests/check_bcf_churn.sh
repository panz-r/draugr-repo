#!/usr/bin/env bash
# Each process owns its test hooks and reference models. Divide the four
# original seeds evenly, leaving every profile and level in each worker.
set -eu
workers=$1
shift
case "$workers" in
  1|2|4) ;;
  *) echo "Expected 1, 2 or 4 churn workers" >&2; exit 2 ;;
esac
per_worker=$((4 / workers))
pids=()
for ((first=0; first<4; first+=per_worker)); do
  "$@" --churn 10 "$per_worker" 128 "$first" &
  pids+=("$!")
done

status=0
for i in "${!pids[@]}"; do
  if ! wait "${pids[i]}"; then
    echo "BCF churn failed for seeds $((i*per_worker))..$(((i+1)*per_worker-1))" >&2
    status=1
  fi
done
exit "$status"
