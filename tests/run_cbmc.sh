#!/bin/sh
# run_cbmc.sh — Run all CBMC formal verification models
# Usage: ./tests/run_cbmc.sh
# Requires: cbmc (https://www.cbmc.org/)

set -e
DIR="$(cd "$(dirname "$0")/.." && pwd)"
echo "=== CBMC verification suite ==="

echo ""
echo "--- Core model (2×2 cuckoo, no stash) ---"
"$DIR/tests/cbmc_test_runner.sh" cbmc \
     -D__CBMC__ --unwind 4 --unwinding-assertions \
     --bounds-check --pointer-check \
     "$DIR/tests/cbmc_cuckoo_model.c" --function main
echo "PASS"

echo ""
echo "--- Extended model (stash, location, remap, flags, grow, failure atomicity, boundedness) ---"
"$DIR/tests/cbmc_test_runner.sh" cbmc \
     -D__CBMC__ --unwind 10 --unwinding-assertions \
     --bounds-check --pointer-check \
     "$DIR/tests/cbmc_htc_extended.c" --function main
echo "PASS"

echo ""
echo "--- Concurrent model (two-thread interleaving: insert/find, remove/find, insert/insert) ---"
"$DIR/tests/cbmc_test_runner.sh" cbmc \
     -D__CBMC__ --unwind 14 --unwinding-assertions \
     --bounds-check --pointer-check \
     "$DIR/tests/cbmc_htc_concurrent.c" --function main
echo "PASS"

echo ""
echo "--- Production primitives (real htc.c stash and bucket scans) ---"
"$DIR/tests/cbmc_test_runner.sh" cbmc \
     -D__CBMC__ -DDRAUGR_USE_MALLOC \
     --unwind 4 --unwinding-assertions --bounds-check --pointer-check \
     -I"$DIR/include" "$DIR/tests/cbmc_htc_production.c" \
     "$DIR/src/htc.c" --function main
echo "PASS"

echo ""
echo "--- Production public path (real htc.c, finite CBMC containers) ---"
"$DIR/tests/cbmc_test_runner.sh" cbmc \
     -D__CBMC__ -DHTC_CBMC_SMALL_BOUNDS -DDRAUGR_USE_MALLOC \
     --unwind 5 --unwinding-assertions --bounds-check --pointer-check \
     -I"$DIR/include" "$DIR/tests/cbmc_htc_public.c" \
     "$DIR/src/htc.c" --function main
echo "PASS"

echo ""
echo "--- Mutation test: skip stash (should find counterexample) ---"
"$DIR/tests/cbmc_test_runner.sh" --expect-failure --expect-property \
     htc_mutation_skip_stash_visibility cbmc \
     -D__CBMC__ -DMUTATION_SKIP_STASH --unwind 6 \
     --unwinding-assertions --bounds-check \
     "$DIR/tests/cbmc_htc_extended.c" --function main

echo ""
echo "--- Mutation test: allow duplicate (should find counterexample) ---"
"$DIR/tests/cbmc_test_runner.sh" --expect-failure --expect-property \
     htc_mutation_duplicate_multiplicity cbmc \
     -D__CBMC__ -DMUTATION_ALLOW_DUPLICATE --unwind 6 \
     --unwinding-assertions --bounds-check \
     "$DIR/tests/cbmc_htc_extended.c" --function main

echo ""
echo "--- Mutation test: forget remap_inc (should find counterexample) ---"
"$DIR/tests/cbmc_test_runner.sh" --expect-failure --expect-property \
     htc_mutation_remap_visibility cbmc \
     -D__CBMC__ -DMUTATION_FORGET_REMAP_INC --unwind 6 \
     --unwinding-assertions --bounds-check \
     "$DIR/tests/cbmc_htc_extended.c" --function main

echo ""
echo "=== All HTc CBMC proofs and mutation controls completed successfully ==="
echo ""
echo "Coverage scope — CBMC verified:"
echo "  M1: sequential cuckoo core (2×2 slots, insert/find/remove/duplicate)"
echo "  M2: stash (max 1) verified against duplicate + reachability invariants"
echo "  M3: in_secondary/location awareness (every slot tagged with role)"
echo "  M4: remap_count skip (fast_find == full_scan_find)"
echo "  M5: delete flags (flags=DELETED as linearization point)"
echo "  M6: grow/reseed as abstract-map-preserving transformation"
echo "  M7: failure atomicity (failed ops leave abstract state unchanged)"
echo "  M8: boundedness (find scans ≤ NUM_BUCKETS buckets + ≤ STASH_MAX stash slots)"
echo "  C1: two-thread concurrency (insert||find, remove||find, insert||insert)"
echo "  P1: production stash/bucket visibility and public insert/find/duplicate paths"
echo ""
echo "Not yet CBMC verified:"
echo "  - Epochs/reclamation (dynamic retire list)"
echo "  - Front cache (thread-local ABA-safe cache)"
echo "  - Complex concurrency (>2 threads, grow+find race)"
echo "  - Failure atomicity (OOM in middle of BFS/migration)"
echo "  - Full constructor/grow/remove integration at production container bounds"
