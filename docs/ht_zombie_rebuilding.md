# Incremental ordered Zombie rebuilding

The implementation follows the ordered, in-place interval design in Section 4
of [Zombie Hashing](https://www2.cs.utah.edu/~jeffp/papers/zombieht.pdf).
Deleted entries retain a tombstone's logical home. A step compacts the runs
whose homes belong to the current interval, leaves excess pushing tombstones
at the next interval's logical boundary, and inserts evenly spaced primitives.
It does not finish cleaning an entire cluster beyond that boundary. Circular
runs are traversed using unwrapped offsets so their displaced prefixes remain
reachable throughout subsequent operations.

For configured maximum load `a`, primitive spacing is `ceil(3/(1-a))`,
capped by table capacity. The interval span is twice that spacing, capped at
the remaining homes before wraparound. These are the paper's `c_p = 3` and
`c_b = 6` geometry, satisfying `c_b >= 2*c_p`. The interval is a range of
logical homes, not a hard limit on physical slots examined: locating an ordered
run boundary or its pushing tombstones can rarely scan much farther, including
the full directory. Capping that scan could make a displaced live record
unreachable. Under the paper's hashing assumptions, interval work plus the
expected pushing-tombstone population is `O(x)`.

## Why deletions advance the cursor

The paper schedules an interval after each insertion. Draugr intentionally
also advances the same cursor when a deletion leaves main-directory
tombstones. This keeps redistribution moving during a run of deletions,
even if no more insertions arrive. The step processes the next scheduled
interval, so a newly deleted slot may still hold a tombstone afterward.

Both `ht_bare` and `ht_table` charge one step per such operation, even when
it removes many duplicates. A successful shrink rebuild replaces that step.
Spill-only and overflow-only removals create no main-directory tombstones
and schedule no step.

The trade-off is extra work on deletion. With no resize or saturation
recovery, a main-directory deletion followed by a main-directory insertion
advances two intervals instead of the paper's one. That shortens the time
between visits measured in insertions. The effect on total probe work and
the expected cost of this schedule require separate analysis.

Each successful main-table insertion advances at least one interval. A
physically saturated directory may first advance an extra interval to recover
an empty slot. Explicit repacking seeds primitive tombstones.
Reinsertion while rebuilding does not recursively schedule maintenance. Clear
and repacking reset the cursor. Immediate backward-shift deletion is absent so
it cannot prematurely destroy primitive tombstones.

No allocation is needed for a maintenance step. Each bare table gains one
cursor; slots remain a 64-bit packed word and a 32-bit value. Tombstones use
the otherwise-unused word/value bits to retain their 48-bit logical home.
An empty-slot reserve takes precedence over inserting another primitive.
The fixed overflow stash remains an optional acceleration path, never an
insertion limit. Its soft probe threshold is never a lookup bound: ordered
Robin Hood termination and the directory's empty/full guard remain the only
main-lane stopping conditions.

The paper's expected bounds depend on its hashing and workload assumptions.
This independent implementation uses the paper's invariants and analysis, not
a reference implementation, and does not claim unconditional constant-time
operations or a mechanically established transfer of the theorem. Identical
placement hashes can still require linear scans, and resizing still requires
allocation. Safety must hold even for these inputs.

## Accounting obligations

For capacity `C`, use the configured `x = 1/(1-max_load_factor)`, not the
instantaneous load. Rounding the spacing up changes it by less than one;
doubling that rounded spacing preserves the interval/primitive ratio. The
clipped interval at wraparound and tables smaller than an interval are boundary
cases, not permission to stop a probe before finding a live entry. The paper's
Section 4 analysis (in particular pushing tombstones and Theorem 6) is the
basis for the expected `O(x)` interval-work target.

The implementation-specific charges are separate from that theorem:

- Once main occupancy or physical saturation triggers an insertion rebuild,
  both layers choose one final power-of-two capacity for all non-spill entries
  plus the pending insertion, below the configured maximum load and with an
  empty-slot reserve. Overflow does not trigger growth, but is conservatively
  included in this target: optional stash allocation can fail and repatriate
  every stash entry. Thus the configured `x` remains valid after rebuilding.
  Reserved-hash spill entries are excluded. No intermediate rebuilds or new
  reclamation credits are introduced.
- A saturation fallback builds the directory in linear time using counting,
  not repeated insertion. Both layers seed primitives: merely clearing all
  tombstones would not restore the distribution used by the expected-time
  argument. After a successful rebuild, primitives consume at
  most about one third of the `C/x` free slots. A mutation adds only a constant
  number of occupied slots, including primitives. Refilling this slack takes
  `Omega(C/x)` mutations, paying `O(x)` amortized for a subsequent saturation
  rebuild; tiny-table rounding contributes constant-sized boundary cases.
  Failed growth/saturation rebuilds do not establish new slack or reset credits.
  They acquire both required blocks before linear HT initialization. Bare
  tables reserve the raw directory first, then raw planning storage; high-level
  tables reserve raw planning storage first, then the zeroed directory block.
  The builder clears the plan only after both allocations succeed; optional
  stash failure falls back to the main directory. Allocator
  internals and payload copying remain separate costs. Shrinking and explicit
  repacking retain their existing allocation paths.
  Scratch-first ordering in the bare path regressed successful growth at
  capacity 16384 by 13-28% in distributed/sequential-home measurements;
  directory-first raw reservation avoided that regression without reinstating
  initialization before the last required allocation.
  Shrink attempts that initialize a destination spend their deletion credits
  even if a later allocation fails: rearming the old directory's `C/4`
  countdown bounds repeated failed initialization by the removals paying for it.
  Failure of the first allocation does no linear library work and permits an
  immediate retry; constant-sized empty-directory replacement does likewise.
- Automatic size changes reset `shrink_countdown` to `C/4`. Qualifying
  directory removals, not spill removals, earn this credit. It pays for the
  shrink and possible immediate regrowth even when minimum/maximum loads are
  close or the table becomes empty. Ordinary geometric growth pays from
  insertions. Thus resize overhead is amortized constant in table size for
  fixed load configuration; eager empty-directory reclamation would break
  this argument on insert/remove oscillation.
- Spill growth doubles; contraction waits for quarter occupancy and retains
  room for at least twice the survivors in external storage. High-level tables
  may instead return up to eight survivors to the eight-entry embedded reserve;
  this fixed-size exception costs O(1), including any immediate regrowth.
  Single removal relocates at most one
  record, while bulk filtering remains linear. Finding a matching record in
  this lane still costs a scan; adversarial reserved hashes are not a
  constant-time dictionary guarantee.
- Metadata compaction budgets eight scan/partition steps per successful
  mutation, plus bulk-removal credit. The quarter-full trigger pays for the
  final half-size copy/reallocation. Skipping an empty main lane consumes one
  step, retains absolute cursor coordinates, and never initiates a rebuild.
  New high indices request rewind; relocation normalizes moved indices;
  directory rebuilds reset the cursor. Quiescent tables may retain capacity.
  An external array whose entire capacity fits the embedded reserve returns
  there on the next successful mutation, preserving indices and free lists.
  This copies at most 64 records, even when cancelling active compaction, so
  it needs neither a quarter-full trigger nor extra resize credits.
- Rebuild source passes and iterator initialization skip a known-empty main
  lane; spill and overflow records are still visited. Destination construction
  retains its normal initialization work. These shortcuts do not authorize
  early shrinking or spend/reset resize credits. Validation deliberately scans
  the directory instead of trusting the live count it is checking.
- If both main and overflow membership are empty, explicit repacking needs no counting
  plan: primitive tombstones are seeded directly at their logical homes in the
  new empty directory. Spill copying and capacity selection are unchanged.
  Automatic rebuilding retains its existing preflight allocation path.
  The shortcut is isolated in a cold helper: placing it in the ordinary builder
  regressed LTO repacks, and extending dispatch to automatic rebuilding
  regressed churn. The retained explicit-only path improved spill-only repacks
  by 32-52% across both layers at capacities 4096/16384/65536 in twenty paired
  measurements after five warmups. Ordinary/mixed repack controls stayed within
  2%; the original churn executable remained byte-identical to its baseline.

Duplicate enumeration/removal, key comparison, payload copying and allocator
costs must be charged separately from the paper's single-key dictionary
operations. These qualifications apply to `ht_table` as well as `ht_bare`.

## Validation

`ht_zombie` checks every mutation and intermediate maintenance state against
an exact multimap, including wraparound, pushing tombstones, duplicate hashes,
overflow fallback, mandatory maintenance, and repacking. Existing HT/HT-cache
tests cover the high-level owner and allocation-failure paths. The focused
CBMC harness covers both wrapped prefixes and pushing-boundary reachability,
with nondeterministic selection of concrete boundary cursors. A fully symbolic
cursor exceeded the runner's memory limit; concrete alternatives preserve the
original fixtures and make simplification tractable. Its twenty-second CTest
limit is a hang guard, not a proof of scan complexity. Unwinding assertions
remain enabled.

The allocation-free bare checker validates logical-home reachability and
ordering for both live entries and tombstones (equal homes are valid). It
walks once from an empty slot, or twice for a full circular directory, keeping
validation linear even for collision runs. Native regressions cover malformed
tombstones, wrapped runs and full-circle layouts.

Compile-time-only `DRAUGR_HT_WORK_COUNTERS` instrumentation checks that each
Zombie prefix, processing phase and cleanup/write sequence advances at most
`C` positions, and each primitive probe visits at most `C` slots. There are at
most two primitives per step. Sparse lookahead can reread three words after a
failed batch, so processing reads have a conservative `4*C` bound (prefix plus
processing `5*C`), not a single combined one-lap bound. No scan truncation was
added. The counters live outside table objects and are absent from normal
library builds; they are single-thread test instrumentation, not a public API.
Rebuild accounting includes each examined planned-stash group, bounded by
`HT_OVERFLOW_STASH_CAP * entries` in the placement pass. Collisions can change
the actual work, but not this linear bound. A per-entry exhausted-quota guard
improved early-exhaustion repacks but regressed repeated bare repacks by about
24% in an isolated paired run, so it was not retained.

Clear accounts for each initialized directory slot separately through
`clear_directory_slots`. When main membership and tombstone count are both
zero, the directory needs no writes: empty-slot values are unobservable.
Retained tombstones still require clearing. This shortcut leaves auxiliary
cleanup, cursor/epoch changes and the shrink-credit reset intact; it neither
reclaims directory capacity nor changes automatic maintenance scheduling.
In five-warmup/twenty-pair pinned-core measurements, empty and spill-only
clears at capacities 65536 and 1048576 improved 93-99.9% across both layers.
Populated and tombstone-only clear controls regressed by less than 1%; none
of the ten standard churn controls exceeded the 2% regression threshold.

`ht_zombie` includes spill-drain relocation/copy bounds, resize-credit
oscillation checks, native sparse scan-bound checks and a short hover matrix.
The full opt-in matrix reuses the same source and executable:

```sh
./build-debug/tests/test_ht_zombie --work-matrix
```

It covers capacities 4096/16384/65536, loads .50/.75/.90/.95/.97, eight seeds,
bare/high-level tables and disabled/enabled stash, with 100,000 replacement
pairs per case. Shrinking is disabled and there are no explicit repacks.
Setup is excluded; final exact membership and invariant validation are outside
the measured window. Each pair includes a lookup, removal and insertion. The
mean accounted work per basic operation must be at most `128*x`; seed-averaged
work at fixed load must vary by at most a factor of two across capacities.
These deliberately broad regression envelopes are not asymptotic proofs.

Counters measure probes, logical Zombie processing, speculative lookahead,
Zombie writes, primitive probes, builder traversal/initialization, spill record
relocation/copying and metadata scan/move/initialization work. Successful
metadata reallocations conservatively charge `min(old_capacity, new_capacity)`
potentially relocated records, even if the allocator grows in place; failed
reallocations charge no relocation. Initialization counts records, not bytes.
The separate `iterator_main_visits` counter is excluded from the dictionary
operation metric. A successful sparse batch is
conservatively charged both logical progress and lookahead; these are work
units, not hardware load-instruction counts. Payload bytes and allocator
internals are excluded. Initialization and validation are kept outside the
measurement window by resetting/snapshotting counters; initialization caused
by measured mutations is included. Cardinality-cycle tests bound cumulative
metadata growth, compaction and directory work, while empty-main tests compare
iteration/repacking at capacities 4096 and 1048576 with identical auxiliary
contents.

The reusable `bench_ht_churn` benchmark runs the reported hot/scan workload:

```sh
./build-benchmark/benchmarks/bench_ht_churn 1000000 64
./build-benchmark/benchmarks/bench_ht_churn 1000000 64 collision
./build-benchmark/benchmarks/bench_ht_churn 200000 1024 sparse
./build-benchmark/benchmarks/bench_ht_churn 200000 1024 sparse-collision
./build-benchmark/benchmarks/bench_ht_churn_work 100000 16384 hover-bare .97 1 0
./build-benchmark/benchmarks/bench_ht_churn_work 100000 16384 hover-table .97 1 8
./build-benchmark/benchmarks/bench_ht_churn_work 4096 4096 spill-drain
./build-benchmark/benchmarks/bench_ht_churn_hover 1048576 64 spill-grow
```

The optional `collision` mode maps every key to one non-reserved hash so the
same deterministic trace also measures the correctness-required linear-scan
path. The default mode retains the distributed-hash workload. Both use
`ht_cache`; `sparse` instead churns 32 live records in a large standalone
`ht_bare` directory to measure empty-interval scanning. `sparse-collision`
uses the same sparse directory with every record mapped to one hash.

Output columns are operations, capacity, CPU nanoseconds, wall nanoseconds,
misses, decision digest, and total retained bare-table bytes (header,
directory, spill, and any overflow). Sparse mode reports zero misses and uses
a different digest trace, so compare results only within a mode. Compare
interleaved runs on one pinned core; misses, digests, and bytes must agree.
Timing is operation cost for these traces, not application benefit.

Extended modes accept optional occupancy, seed and stash threshold. The
hover modes use all 64 seed bits to select the start of a consecutive
key sequence. Seeds below 2^24 retain their original traces.
The spill modes deliberately use reserved hashes. Extended CSV output
starts with mode, operations, capacity, occupancy, seed, stash threshold, CPU
nanoseconds, wall nanoseconds and digest. The work-instrumented sibling appends
named counters. Use `bench_ht_churn_hover` for uninstrumented extended-mode
timing; counter updates intentionally perturb timing. These sibling executables
reuse the existing source. Combining all modes into the original executable
changed LTO reachability and regressed collision timing by about 30%, so the
original driver remains isolated. Original-mode output is unchanged.

`spill-grow` times insertion into an initially empty bare spill lane, including
its geometric allocations and copies. Inputs are prepared before timing;
record-by-record packed-lane validation follows timing and stays linear.
Removing redundant spill hash zeroing improved this workload by 7.1–9.0%
at 65536, 1048576 and 4194304 insertions, but regressed sparse-collision churn
by 2–3% in the LTO build. A three-way comparison against baseline and the
same fixes with zeroing restored isolated that trade-off; the zeroing removal
was not retained. Both allocation modes already guarantee zeroed hash storage.

A general four-empty fast path saved about 70–72% in sparse churn, but slowed
1024-capacity collision churn by 10%; it was not retained. The selected path
dispatches only when the directory has at least 1024 slots, at most 1/16 live
main records, and at most 1/8 physically occupied main slots. Its four-empty
batch uses one combined hash-field check and leaves the dense scalar state
transition unchanged. It performs no extra rebuilding or persistent tracking.
Five warmup and twenty alternating-order, CPU-0-pinned pairs (100,000
operations each) against the scalar build showed 73.3% and 76.1% less CPU time
for sparse churn at capacities 1024 and 4096. Normal and collision churn at
capacities 512, 1024, and 4096 varied between 3.1% faster and 1.1% slower;
sparse-collision churn was 66.3% and 69.7% faster. Misses, digests, and
retained bytes matched in every pair. These timings are workload-specific,
not asymptotic guarantees.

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

The 2026-09-27 audit changes passed the 480-case work matrix (48 million
replacement pairs), including the expanded metadata accounting: maximum
accounted work was `16.37*x` per basic operation,
maximum fixed-load capacity-mean ratio was 1.194, and no hover case rebuilt its
directory. Draining 4096 identical bare spill entries moved 4095 records and
copied 2044 records during contraction, with no directory work. The focused
Debug/CBMC tests, ASan, malloc-ASan, UBSan and allocation-failure tests passed.

Against the pre-change executable, five warmup plus twenty alternating-order
CPU-0-pinned pairs of 100,000 operations covered normal/collision capacities
512/1024/4096 and sparse/sparse-collision capacities 1024/4096. Median CPU-time
ratios for this follow-up ranged from 0.9936 to 1.0082 against the executable
saved before these five fixes; digests, misses and retained bytes matched.

The subsequent saturation/removal follow-up retained primitive seeding and
single-visit bulk removal, but rejected the spill-zeroing optimization above.
The same ten-case paired churn protocol against its own pre-change executable
ranged from 1.28% faster to 1.11% slower, with matching digests, misses and
retained bytes. A 16-match removal fixture used 18 probes instead of 34;
wrapped, mixed-hash and overflow fixtures separately enforce single visits.
This preserves the existing sparse optimization and stays within the 2%
regression tolerance. Instrumented binaries were not used for timing.

The shared-table debug and release suites, UBSan, both allocator ASan paths,
allocation-failure tests, and bounded CBMC regressions passed. Extended Zombie
runs use `test_ht_zombie 100000`: sixteen configurations, totaling 1.6 million
mutations with exact membership checks and intermediate maintenance checks.

E-CRD maintenance fixtures now apply explicit tombstone pressure before
asserting an outer-directory maintenance run. The integration, policy-parity,
closeout, and release-symbol checks passed with that deterministic coverage.
