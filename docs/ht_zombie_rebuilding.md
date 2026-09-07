# Incremental ordered Zombie rebuilding

The two preceding bug fixes stand alone: safe probing and cache replacement
do not rely on incremental maintenance. Set `zombie_window = 0` to disable
incremental rebuilding. Explicit compaction still seeds primitive tombstones.

The implementation follows the ordered, in-place interval design in Section 4
of [Zombie Hashing](https://www2.cs.utah.edu/~jeffp/papers/zombieht.pdf).
Deleted entries retain a tombstone's logical home. A step compacts the runs
whose homes belong to the current interval, leaves excess pushing tombstones
at the next interval's logical boundary, and inserts evenly spaced primitives.
It does not finish cleaning an entire cluster beyond that boundary. Circular
runs are traversed using unwrapped offsets so their displaced prefixes remain
reachable throughout subsequent operations.

For configured maximum load `a`, primitive spacing is `ceil(3/(1-a))`,
capped by table capacity. The normal interval span is twice that spacing,
or `zombie_window` if larger, capped at the remaining homes before wraparound.
Each successful main-table insertion advances one interval. Reinsertion while
rebuilding does not recursively schedule maintenance. Clear and compaction
reset the cursor. Immediate backward-shift deletion is disabled in Zombie
mode so it does not prematurely destroy primitive tombstones.

No allocation is needed for a maintenance step. Each bare table gains one
cursor; slots remain a 64-bit packed word and a 32-bit value. Tombstones use
the otherwise-unused word/value bits to retain their 48-bit logical home.
An empty-slot reserve takes precedence over inserting another primitive.
The fixed overflow stash remains an optional acceleration path, never an
insertion limit. Moving an entry beyond its soft probe threshold disables
threshold-based early termination as needed.

The paper's expected bounds depend on its hashing and workload assumptions.
This implementation does not claim unconditional constant-time operations or
a mechanically established transfer of the paper's performance theorem.
Identical placement hashes can still require linear scans, and resizing still
requires allocation. Safety must hold even for these inputs.

## Validation

`ht_zombie` checks every mutation and intermediate maintenance state against
an exact multimap, including wraparound, pushing tombstones, duplicate hashes,
overflow fallback, disabled maintenance, and compaction. Existing HT/HT-cache
tests cover the high-level owner and allocation-failure paths. The two bug
regression proofs retain their twenty-second CTest limits.

The reusable `bench_ht_churn` benchmark runs the reported hot/scan workload:

```sh
./build-benchmark/benchmarks/bench_ht_churn 1000000 64 0
./build-benchmark/benchmarks/bench_ht_churn 1000000 64 16
```

Output columns are operations, capacity, window, CPU nanoseconds, wall
nanoseconds, misses, decision digest, and retained directory bytes. Compare
interleaved runs on one pinned core; misses and decision digests must agree.
Timing is cache-processing cost for this trace, not application benefit.

### Development-host comparison (2026-09-08)

Compared `590a0ac` with incremental rebuilding using identical GCC C11
`-O3 -DNDEBUG -flto -march=native -DDRAUGR_USE_MALLOC` builds, pinned to
CPU 0. Each capacity used five warmup pairs and twenty alternating-order
measurement pairs, each of one million operations. Median CPU milliseconds:

| Cache capacity | Before | Zombie | Ratio | Extra retained bytes |
| --- | ---: | ---: | ---: | ---: |
| 64 | 26.081 | 30.592 | 1.173 | 8 |
| 256 | 82.639 | 89.214 | 1.080 | 8 |
| 1024 | 230.665 | 198.528 | 0.861 | 8 |

Miss counts and decision digests agreed exactly across every pair. This is
a maintenance trade-off, not a universal speedup. The new wrapped-prefix
CBMC regression finished in approximately 0.6 seconds on this host.

### Qualification status

The shared-table debug and release suites, UBSan, both allocator ASan paths,
allocation-failure tests, and bounded CBMC regressions passed. Extended Zombie
runs use `test_ht_zombie 100000`: sixteen configurations, totaling 1.6 million
mutations with exact membership checks and intermediate maintenance checks.

The unchanged E-CRD integration suite has observed maintenance-fixture failures:
`test_resident_directory_recycling_preserves_live_mappings` and
`test_retained_memory_accounting_under_churn` require the outer E-CRD directory
maintenance counter to become nonzero. Incremental maintenance can prevent
their incidental churn from reaching that threshold. Those assertions need
explicit fixture pressure; they are not counted as passing qualification.
E-CRD policy parity, closeout, and release-symbol checks passed separately.
