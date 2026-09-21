# AGENTS.md — Draugr Library

## Project Overview

Draugr is a personal C research library for high-performance hash tables, filters, and compact data structures. It is **not** distributed software — packaging/install targets are irrelevant.

**Repo root:** `/w/draugr-repo`

**Key directories:**
- `src/` — Library source (ht, ht_cache, htc, cuckoo_filter, bloom_filter, vacuum_filter, rsqf_filter, cqf_filter, infinifilter, memento_filter, arena, util)
- `include/draugr/` — Public headers
- `tests/` — Unit tests, fuzz tests, property tests, CBMC verification harnesses
- `tests/cbmc_quarantine/` — CBMC harnesses too heavy for current CBMC (kept for later)
- `benchmarks/` — Performance benchmarks (bench_htc)
- `cmake/` — CMake modules (TestPipeline.cmake, Benchmark.cmake)

## Build System

### CMake Presets

```bash
# Configure + build + test in one go
cmake --preset <name>
cmake --build --preset <name>
ctest --preset <name>

# Available presets:
cmake --preset release       # Optimized, default allocator
cmake --preset debug         # Debug symbols, default allocator
cmake --preset asan          # AddressSanitizer + Debug
cmake --preset malloc        # stdlib malloc path
cmake --preset malloc-asan   # stdlib malloc + ASan
cmake --preset benchmark     # Maximum optimization (O3, LTO, march=native)
```

### Direct Build (single-command workflow)

```bash
# Configure
cmake -B build -DCMAKE_BUILD_TYPE=Release [-DENABLE_ASAN=ON] [-DDRAUGR_USE_MALLOC=ON]

# Build
cmake --build build -j$(nproc)

# Test
ctest --test-dir build -j$(nproc)

# Parallel test execution (no workflow presets — use direct ctest)
ctest --test-dir build --parallel $(nproc)
```

### Key CMake Options

| Option | Description |
|--------|-------------|
| `BUILD_TESTS` | Build tests (default: ON) |
| `BUILD_BENCHMARKS` | Build benchmarks (default: ON) |
| `ENABLE_ASAN` | Enable AddressSanitizer |
| `DRAUGR_USE_MALLOC` | Use stdlib malloc instead of arena allocator |
| `DRAUGR_ARENA_AVX2` | Require AVX2 for the x86-64 arena bitmap scan (default: OFF) |
| `HTC_STATS` | Enable performance counters |

### Target Scoping

All compile/link flags are **target-scoped** via `target_compile_options(PRIVATE ...)`. No global `add_compile_options()` or `add_link_options()` — flags do not leak to subdirectories.

## Test System

### Test Organization

Tests are organized by component (ht, htc, arena, filters) with fast/large variants:

| Tier | Description | Examples |
|------|-------------|----------|
| `unit-fast` | Quick unit tests, no fuzzing | `ht_combined`, `filter_combined` |
| `unit-large` | Longer unit tests | `ht_stress`, `arena_concurrent` |
| `property-fast` | Property tests, short run | `property_fast_amq` (50 runs, seed=42) |
| `property-large` | Property tests, long run | `property_large_amq` (5000 runs, seed=0) |
| `fuzz-fast` | Fuzz tests, short run | `fuzz_fast_vacuum` (10k ops) |
| `fuzz-large` | Fuzz tests, long run | `fuzz_large_vacuum` (100k ops) |
| `verification` | CBMC formal verification | `cbmc_rsqf_layout` |

### Pipeline Wiring

`register_test_pipeline()` orders selected tests by tier. CTest's `DEPENDS`
does not select prerequisites or skip dependents after a failure. Use
`--stop-on-failure` to stop scheduling new tests after the first failure.

```bash
# Run a single component's pipeline
ctest -L filters -j$(nproc)

# Run only fast tests
ctest -L '^(unit|fuzz|property)-fast$'

# Run verification only
ctest -L verification

# Run a specific test
ctest -R '^ht_combined$'
```

### Helper Function

`dr_add_test(NAME ...)` in `tests/CMakeLists.txt` wraps `add_executable` + `target_link_libraries` + `add_test` with auto `-UNDEBUG`, ASan, and `DRAUGR_USE_MALLOC` propagation.

### Running Tests

```bash
# All tests
ctest --test-dir build -j$(nproc)

# Filter component (unit + fuzz + property + verification)
ctest -L filters

# HT component
ctest -L ht

# HTc component
ctest -L htc

# Verification only (CBMC)
ctest -L verification
```

## CBMC Formal Verification

CBMC tests verify invariants via bounded model checking. The verification tier is omitted when CBMC is unavailable.

### Selected CBMC Tests

| Test | What it verifies |
|------|-----------------|
| `cbmc_htc_core` | Two-bucket cuckoo hash table model (unwind=4) |
| `cbmc_htc_extended` | Extended HTC model (unwind=10) |
| `cbmc_htc_concurrent` | HTC concurrency model (unwind=14) |
| `cbmc_htc_production_primitives` | Selected production HTC primitives |
| `cbmc_htc_public` | Public HTC operations on a bounded table |
| `cbmc_htc_mutation_*` | Three controls that must violate their designated properties |
| `cbmc_rsqf_layout` | Production RSQF layout for 64 and 128 slots with 8-bit remainders |
| `cbmc_cqf_encode_decode` | CQF encode/decode correctness |

### Quarantined CBMC Harnesses

These are in `tests/cbmc_quarantine/` — too complex for current CBMC (state explosion, memory exhaustion). Kept for later when CBMC improves or harnesses are refined:

- `cbmc_cqf_rem_zero.c` — CQF zero-remainder handling
- `cbmc_htc_harness.c` — Full htc module (2900+ lines)
- `cbmc_htc_tiny.c` — Full htc module
- `cbmc_rsqf_ops.c` — RSQF operations (866 lines)
- `cbmc_rsqf_rank_select.c` — Rank/select reference model
- `cbmc_rsqf_slot_is_free.c` — Slot-is-free reference model

### Mutation Tests

Mutation tests deliberately break invariants and should produce counterexamples. They use `--expect-failure` mode in the runner script.

```bash
# Run mutation tests
ctest -R cbmc_htc_mutation
```

## Benchmark System

### Running Benchmarks

```bash
# Build + run all benchmarks
cmake --build . --target run_benchmarks

# Run a single benchmark
./build/benchmarks/bench_htc -t 4 -n 1000000

# Build with benchmark preset (maximum optimization)
cmake --preset benchmark
cmake --build --preset benchmark
```

### Benchmark Defaults

Benchmarks are built with aggressive optimization:
- `-O3 -DNDEBUG -flto -march=native -fomit-frame-pointer`
- No sanitizers, no debug symbols, no warnings-as-errors
- Each benchmark can override via `COMPILE_OPTS` / `LINK_OPTS`

### Adding a New Benchmark

```cmake
# benchmarks/CMakeLists.txt
dr_add_benchmark(my_bench
    SRCS my_bench.c
    COMPILE_OPTS -DMY_FLAG      # optional
    LINK_OPTS "-lpthread"       # optional
)
```

The `run_all_benchmarks` target is auto-generated — no manual wiring needed.

## Project Conventions

### Naming

- **Executables:** `test_<name>` prefix (e.g., `test_ht_combined`)
- **CTest names:** No `test_` prefix (e.g., `ht_combined`)
- **Benchmarks:** No prefix (e.g., `bench_htc`)
- **Labels:** lowercase with hyphens (e.g., `filters;fuzz-large`)

### Source Style

- C11 standard (`CMAKE_C_STANDARD 11`)
- Warnings as errors: `-Wall -Wextra -Wunused -Werror -pedantic`
- Arena allocator is always compiled; `DRAUGR_USE_MALLOC` toggles compile definitions only
- ASan flags are explicitly applied to each test target (static libraries don't propagate `target_link_options`)

### CI/CD Workflow

For automated runs, stop scheduling tests after the first failure.

```bash
# Fast path: unit tests only
ctest -L unit-fast

# Full filter pipeline
ctest --stop-on-failure -L filters

# Verification only (excludes unit tests)
ctest -L verification
```

## Quick Reference

```bash
# Build everything
cmake --preset release && cmake --build --preset release

# Run tests
ctest --preset release -j$(nproc)

# Run benchmarks
cmake --preset benchmark && cmake --build --preset benchmark --target run_benchmarks

# Run a single test
ctest -R '^ht_combined$'

# Run a component pipeline
ctest -L filters -j$(nproc)

# List all tests
ctest -N

# List all labels
ctest --print-labels
```

## Common Pitfalls

1. **ASan doesn't propagate from static libs** — Always apply ASan flags directly to test targets via `target_compile_options` / `target_link_options`.
2. **CBMC tests need the wrapper script** — Use `tests/cbmc_test_runner.sh` to parse CBMC output; don't call CBMC directly.
3. **Quarantined harnesses are not registered** — Files in `tests/cbmc_quarantine/` are intentionally not in `tests/CMakeLists.txt`.
4. **No workflow presets** — CMake 4.2.3 rejects `parallelize` in workflow presets. Use `ctest --parallel` directly.
5. **`bench_htc` moved to `benchmarks/`** — The benchmark is no longer in `tests/`. Use `cmake --build --target run_benchmarks` to run it.