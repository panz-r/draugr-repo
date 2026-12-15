# BCF report benchmarks

This opt-in suite produces the raw measurements used by the BCF engineering
report. It is not part of `run_all_benchmarks` or any CTest tier. Results are
written to standard output so the complete command stream, machine manifest,
per-trial rows, and summaries can be captured as one evidence log.

## Quick start

Use a native Linux x86-64 or little-endian AArch64 checkout with CMake 3.21+,
Make, a C11 compiler with LTO support, Git and Python 3.10+ (standard library).
Run these commands from the repository root. The first two are optional.

```sh
./benchmarks/bcf/run.sh build
./benchmarks/bcf/run.sh smoke --output smoke.log
./benchmarks/bcf/run.sh report --output report.log
```

The runner configures and builds the required targets with two build jobs
by default (`--jobs N`). It measures one workload at a time. Only threaded
workloads spawn benchmark workers. Build messages go to stderr. Without
`--output`, measurements go to stdout. The runner refuses to overwrite a log.
A completed campaign ends with `report_complete`. Treat a partial log as
incomplete, even if it contains summaries for individual studies.

`smoke` exercises the full selection at reduced sizes and trial counts.
Use it to check the workflow before a longer run. The separate CMake
target `bcf_report_smoke` checks only the BCF53 driver. The bounded report
was sized for roughly one hour on the original ARM machine. Runtime varies
with hardware and the number of cores. The largest default merge point
uses 2^24 nominal slots. RAM-scale reference measurements require explicit
selection and substantially more memory.

Use `--study fixed-x`, `threaded`, `growth`, `merge` or `batch` to run a
single native study. The default `all` runs all five. Reference comparisons
require [explicit selection](#authors-reference-implementation).
The default master seed is 42.

### Merge path coverage

The `merge` and `all` studies also run a separate set of small, deterministic
merge fixtures. To run just these fixtures on either architecture, use

```sh
./benchmarks/bcf/run.sh report --study merge-paths --output merge-paths.log
```

Each fixture runs once in the production build and once in the diagnostic
build. The runner compares the two input digests across builds. The fixture
seeds are fixed independently of `--seed` because changing the population
can change which candidate fits. These single observations do not contribute
to the report's throughput estimates.

All six profiles exercise static public merge and managed same-level,
next-level, unequal-level, self-merge and exhausted-policy cases. The fixed
profiles also exercise explicit reinsertion, ordered and shuffled direct
merge, delta relocation, reassignment, growth and capped construction.
The static rows identify the requested
entry point. Managed diagnostic rows count actual builder attempts,
same-level replay and retries. The ordered builder counts source backyard
copies, destination spills, split runs, aliases, combined pairs, peeled
edges and cyclic components across attempts. Candidate byte counts exclude
temporary scratch space.

The driver accepts `--merge-inputs self` to pass one filter twice and
`--merge-inputs right-max` to grow only the right input to the managed
ceiling before loading it. The default `paired` builds two separate inputs.
Read `bcf_merge_inputs` for the observed source levels and `bcf_merge_path`
for diagnostic counters. A changed route produces a `merge_coverage_warning`
and increments `changed` in `merge_paths_complete`. The timing remains
available. Invalid outputs and inconsistent input schedules fail the run.

### Fixed-profile ordered merge

The ordered builder visits occupied mini-buckets in bitmap order. A marked
unary separator identifies the preceding nonempty run. When the remaining
backyard graph contains a component of degree two throughout, the builder
solves it in two passes without allocating a flow graph. The diagnostic
counter `simple_cycles` reports these components within `cores`.

The ordered builder packs both child fronts directly when both level-zero
source fronts are nonfull and each child fits. This shortcut requires
128-bit integer support and the standard 64-byte layouts. Other parents
use the general run merger. On x86-64 with BMI2 the packer uses a shared
4 KiB table for adjacent runs with up to three copies in total, provided
the block lies entirely within one child. To time a BCF36 fixture,
run

```sh
cmake --preset bcf-report
cmake --build --preset bcf-report --target bcf_benchmark -j2
build-bcf-report/benchmarks/bcf/bcf_benchmark --variant bcf36 \
  --workload merge --interface static --merge-mode direct-ordered \
  --buckets 33289 --items 458619 --operations 1 --key-schedule permutation \
  --canonical-domain 78536507392 --trials 5 --seed 17508623272401722600
```

For each group of 64 source owners, the builder decodes a requested
backyard bucket once per distinct input. Each physical bucket can occur
in at most two groups, once per CRUMB choice. A self-merge shares the
decoded slots and contributes each copy twice. The builder allocates
scratch for up to 16 buckets per input on the first backyard request.

The diagnostic row reports directly packed parent pairs (`packed_parents`),
backyard requests after collapsing aliases within each owner (`back_visits`),
physical scans (`back_scans`), slots decoded across those scans
(`back_decoded`) and owned copies consumed (`source_back`). The last two
can differ because separate groups can scan the same bucket.

### Small deltas

For managed merge, `--merge-inputs delta8`, `delta` and `delta256` set
the right population to the left population divided by 8, 64 and 256,
respectively, rounded down. Supply at least one right record. The timed
operation includes creating the private candidate and copying the larger
input. Throughput counts both inputs, including the copied records.

At unchanged geometry, an uncapped fixed merge can copy the larger input when
the smaller population is at most one eighth as large. It updates only
owners present in the smaller input. A fitting level-zero front can
accept the incoming payloads directly. If a spill is blocked, a bounded
search can move existing copies along a path to a free slot. Exhausting
all reachable buckets proves the current target infeasible if every
bucket is full. Reaching a search limit leaves feasibility open and
triggers full tail reassignment in the same allocation. This can require
scratch proportional to overflow. Byte-capped merges keep their existing
construction policy.

The diagnostic row counts attempts in `delta` and complete rebuilds in
`delta_rebuilds`. Additional fixed-profile counters cover all attempts
in the operation.

* `cloned_bytes` counts both copied arrays. `touched` counts incoming
  owners visited before completion or fallback, and `packed_delta` counts
  those handled by direct packing.
* `delta_examined` and `delta_moves` count records inspected and relocated
  in the private copy. `base_back_decoded` counts backyard records decoded
  from the original base during same-level reconstruction.
* `active_buckets` counts distinct tail endpoints per assignment.
  `max_rank` is the maximum cycle rank among residual components
  (edges minus vertices plus one). `certified` counts complex cores solved
  by assigning whole slots during traversal. `flow_calls` counts calls to
  the exact solver for remaining cores. `infeasible` counts rejected tails
  proved impossible by a closed saturated set or complete assignment.
* `assign_ns` measures grouped tail assignment, including `flow_ns` for
  the flow fallback and its workspace. Both exclude bucket materialization.
  Use the production binary for end-to-end timing.

### X merge

Static X merge tries direct next-level construction first. If placement
returns `BCF_ERR_FULL`, it clears the private candidate and retries by
exact replay. Historical static X results measured replay alone. Managed
merge still tries the current level before growing.

The X builder packs level-zero source fronts directly when all their
records fit the destination fronts. Expanded records retain their tags.
The builder checks each child's bit budget and selects a structural prefix
only on overflow. It replays source backyards in physical order because
retained widths affect placement.

On x86-64 with BMI2 and 128-bit integer support, a bitmap identifies the
occupied level-zero runs. Same-level construction concatenates the two
payload slices for each run. The first split uses the fixed profiles'
4 KiB permutation table for blocks of up to three copies. The destination
payload starts after the unary header and the new zero-length tags.

At unchanged geometry, X can copy the larger input when the smaller
population is at most one eighth as large. The level-zero BMI2 path splices
fitting delta fronts into the packed copy. For larger batches the builder
reselects the prefix of the old front and incoming records. If the old front
could have owned overflow, its greatest structural pair caps the new prefix.
This keeps old spills legal without scanning them to select the front.
Short batches and incoming backyard records use exact insertion.

The builder reserves space for a whole tail before writing it. A fresh
candidate can merge the spills into each destination bucket in one pass.
On a clone the builder inserts them into the existing packed images.
Placement failure can trigger normal direct construction in the same
allocation. The `delta` counter is a subset of `x_current`, and
`delta_rebuilds` counts these retries. X also reports `cloned_bytes`,
`touched` and `packed_delta`.

If a single insertion fails, an expanded table can repack the owner to
evict multiple copies. A relocation search considers up to 16 backyard
buckets and moves records along a path to free space, updating their CRUMBs.
For expanded tables a final search can repartition up to four owners across
five buckets. Other owners retain their placements. The search enumerates
width counts at the crossing tie, computes whole-record subset sums and
discards dominated charge pairs. It peels leaves, iterates cycle transfers
to a fixed point and branches on chords under a work limit. Failure leaves
the normal retry policy in force. It does not establish global infeasibility.

The `tagged`, `tagged-delta` and `tagged-exhausted` fixtures grow both
sources to level three before timing. Diagnostic counters include discarded
candidates. A successful local repair can precede a later failure.

* `x_blocked` counts blocked insertions, `x_moves` individual relocations
  and `x_capped` successful owner repacks, including batches with no spill.
* `x_searches` and `x_reassigned` count local graph attempts and successes.
  `active_buckets` sums neighborhood sizes. `max_rank` measures the largest
  cycle rank after alias reservation, before peeling.
* `x_max_tie` is the largest crossing tie examined and `x_pairs` sums the
  retained charge pairs. `x_compile_ns` measures frontier construction and
  `assign_ns` measures graph assignment. Both exclude witness reconstruction.

In managed X diagnostics, `packed_parents` counts pairs packed directly,
`back_visits` counts physical buckets examined per input, and `back_scans`
counts nonempty buckets decoded. A self-merge contributes two traversals.
`back_decoded` counts decoded slots and `source_back` counts copies submitted
to replay. Counters include failed attempts.

### Saturated merge inputs

Use `--merge-inputs saturated` with 29 items per source owner for BCF36
and BCF36X or 53 for the other four profiles. This fixture forces every
source front to overflow and balances the two children across inputs.
The merge-path study checks the observed levels, fixed-profile scan counts
and X record counts separately from the timed run.
Use separate compiler targets for ISA comparisons. The driver's kernel
selector alone does not change the generic merge code.

## Placement and provenance

The first CPU runs serial measurements. Threaded measurements use prefixes
of the ordered list. The default selects one allowed CPU per physical core.
Use `--cpu-list` to select a NUMA node or cores of the same type on a
heterogeneous host. Check the topology with `lscpu -e` first. For example,
on a host where CPUs 4, 0, 1 and 2 are distinct physical cores, run

```sh
./benchmarks/bcf/run.sh report --study threaded --cpu-list 4,0,1,2
```

The manifest records CPU placement, compiler paths and versions, build
flags, binary digests, the Git revision and a digest of local source inputs.
`source_sha256` hashes sorted repository-relative paths, a NUL separator
after each path and each file’s binary SHA-256 digest. See `source_digest`
in `run_report.py` for the file selection. Results, proof files and fetched
headers are excluded. The reference revision is recorded separately.

`bcf_build` reports the binary's dispatch selection. On ARM,
`sve_front_scan=1` identifies the optional SVE front scan. The numeric
`selected_kernel` field in trial rows describes x86 dispatch only.
Primary and diagnostic binaries must report the expected lock, growth
and merge settings before calibration starts.

The runner uses `bcf-report` for timing and `bcf-report-instrumented` for
diagnostics. For a single workload, build the primary driver directly.

```sh
cmake --preset bcf-report
cmake --build --preset bcf-report --target bcf_benchmark -j2
build-bcf-report/benchmarks/bcf/bcf_benchmark --build-info
```

## Measurement protocol

PMU groups are enabled only around the timed region. Run `--pmu core` and
`--pmu cache` separately to avoid multiplexing; unavailable or multiplexed
counters fail the run instead of silently producing misleading values.
The optional reference adapter accepts the same selectors for direct paired
diagnostics; primary throughput runs leave PMU collection disabled.

Full fixed/X and threaded studies derive profile geometry from a nominal
(2^{20})-slot point; batch comparisons use (2^{16}) nominal slots because
their repeated population setup otherwise dominates the one-hour run. Neither
value is a bucket count. Identical safe-load certifications are reused across studies for the
same binary, variant, geometry, seed, and admission settings. Safe populations
use 24 independent discovery trials, a 2% headroom below their minimum, and
then 300 zero-failure certification trials, whose one-sided 95% failure-probability
bound is below 1%. FPR sampling targets 1,000 observed events and is capped at
10,000,000 queries so very narrow X states remain runnable; capped rows retain
their sample count, event count, and Wilson interval.

Expanded X safe-load calibration starts at the terminal level: an unrelated
failure during an intermediate managed-growth migration must not lower the
steady-state lookup operating point. Timed X fixtures construct real
mixed-width growth histories. Fixed-profile timed fixtures use direct
terminal-level setup, since forcing and undoing temporary growth repeatedly
made their setup dominate the entire campaign without changing retained-width
content. Every trial checks its final level and completion. Growth itself is
measured separately at a 2^18-slot geometry: its driver checks metadata after
each insertion outside the timed interval, so the larger point geometry would
make wall time grow sharply. The stream still crosses all three transitions.
Merge uses 15% of nominal slots per input except for the 2^24-slot BCF36 pair,
which uses 10% after a valid BCF36X seed returned `FULL` at 15%. The chosen
percentage is printed with every merge plan; fixed and X within a pair always
receive the same population and keys.

## Authors' reference implementation

On compatible x86-64 hosts, install a C++20 compiler and `patch`.
The first explicit reference build needs network access unless the pinned
checkout is already present. Native campaigns on either architecture run
offline. To include fresh measurements of both implementations, use

```sh
./benchmarks/bcf/run.sh smoke --with-reference --output comparison-smoke.log
./benchmarks/bcf/run.sh report --with-reference --output comparison.log
```

The x86-64 report used the following CPU order and the default seed of 42.
Adjust the CPU list to the host topology when reproducing the campaign.

```sh
./benchmarks/bcf/run.sh report --with-reference --cpu-list 4,0,1,2,3,5 --output report-full-x64.log
```

For just one comparison, use

```sh
./benchmarks/bcf/run.sh report --with-reference --study reference \
  --reference-isa avx2 --reference-variant bcf36
```

The runner checks CPU features before configuring the reference preset.
It reports unsupported ISAs and rejects an unavailable explicit choice.
The reference has no ARM implementation. See [reference setup](reference/README.md)
for the pin, local patch and offline builds.

The command defaults to the bounded \(2^{20}\)-slot comparison. Add
`--large-reference` (or `--reference-size both`) to include the expensive
RAM-scale \(2^{30}\)-slot validation, outside the one-hour budget.
Use `--reference-isa` / `--reference-variant` to run or resume one ISA/profile
block at a time. Every block retains its own complete manifest.
Untimed reference load calibration generates keys as needed, so it does not
allocate an operation-sized key array; timed point-operation comparisons still
use precomputed schedules.
The pinned upstream BCF52T implementation aborted in a separate AVX2
smoke test that scheduled deletion of all 3,112 records in a filter with
4,096 nominal slots. The reference comparison therefore covers BCF53 and
BCF36. Draugr's
BCF52T and BCF52TX remain in its own threaded, growth, and batch studies.
The authors have no X counterpart.
Use `--merge-size cache` to run only the `2^22` merge point; the default
also includes `2^24`, but no larger merge points.

The comparison uses identical pregenerated canonical hashes. Inserted and
absent application-key streams use independent permutations of the complete
canonical domain. Their fingerprint collisions are counted as false positives;
excluding inserted fingerprints from absent queries would force FPR to zero.
Populations are independently calibrated, own-safe-load and common-load points are both
reported, and AVX2/AVX-512 rows remain separate. The scorecard includes
measured FPR, bytes per live record, and derived space efficiency.

## Interpretation boundaries

- Production and component-instrumented rows are separate measurements.
- Timed fixed/X, threaded T/TX, scalar/batch, growth, merge, and reference
  comparisons use paired seeds with randomized execution order by trial.
- `attempt_mops` includes expected bounded-placement rejections;
  `successful_mops` does not.
- Churn uses complete delete/insert pairs at stable population. Narrow insert
  and delete windows remain local to the named operating point.
- Threaded churn latency uses two-operation microbatches and is labeled with
  `batch=2`; lookup and mixed latency use individual operations.
- Uniform threaded X rows use the calibrated high-load history state; fixed
  rows use the same geometry and population at the terminal level. Hot rows
  are a separate small, terminal-level one-owner-domain contention fixture;
  they are not labeled or interpreted as high whole-filter load.
- FPR confidence intervals describe query sampling. Per-seed rows and state
  ranges expose construction variation separately.
- Managed merge is canonical replay/direct construction under Draugr's public
  policy, not the paper implementation's local merge transformation.

## Single-threaded multiway experiment

Build the optional driver separately from the report suite. The two
arguments set the base front count and the number of paired trials.

```sh
cmake --preset benchmark
cmake --build --preset benchmark --target bcf_multiway -j2
taskset -c 4 build-benchmark/benchmarks/bcf/bcf_multiway 256 9 > multiway.log
```

Choose an available CPU. For placement diagnostics, configure a separate
build with `-DDRAUGR_BCF_MERGE_BENCHMARK=ON`. Use the uninstrumented build
for timing.

Each `merge` pair uses the same quiescent inputs and final geometry.
The tree builds pairs depth first with the fixed run merger or X direct
builder. Fusion routes each owner straight to its final children using
bounded per-parent scratch. Fixed tails still use the shared assignment
solver. X tries to balance each owner's spill charges across its choices
before resorting to repair. Shared source buckets can be read more than
once, and repairs can move previously placed records.

For 4, 8 and 16 level-zero inputs the fixed targets are levels 2, 3 and
4. X stops at level 3, so the 16-input X tree first pairs inputs at
level zero. A separate mixed-width X series stays at level 3 throughout.
Load is the mean number of records per final owner. The timer includes
allocation and intermediate destruction. Input generation, validation,
comparison of sorted logical copies (including X lengths and extensions)
and destruction of the final result are outside it. Trial order alternates
by seed. Report the median of paired tree/fused elapsed-time ratios on
joint successes and report each method's failures separately. Neither
method invokes managed retries. A failed build alone cannot establish
that the union is impossible to pack.

The separate `tile` rows compare two builders on the same pair of
level-one BCF53X inputs. Owners 64–127 at 1,024 fronts form a complete
bipartite graph with 64 edges and 16 vertices, hence cycle rank 49.
Each owner starts with 45 X1 records. The next X1 needs ten bits and
only nine remain, so the entire larger suffix spills. Up to eight spills
per owner can split at most four per endpoint. Nine require at least
64 × 9 × 13 bits, exceeding the 16 × 459 available. The diagnostic
`local_rank` describes the repair search, which can visit only a subset
of this graph. Count blocked placements and searches separately from
the rank of the fixture.
