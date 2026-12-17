# Draugr

![Draugr Logo](draugr-ht-logo.png)
A C11 library for high-performance hash tables, approximate
membership filters, and compact data structures.

## Technical Overview
- **Language/toolchains**: C11 source; developed and validated with GCC and
  Clang on GNU/Linux
- **Build System**: CMake (minimum 3.21)
- **Arena bitmap scan**: scalar by default on x86-64, NEON on AArch64.
  Set `-DDRAUGR_ARENA_AVX2=ON` for an x86-64 deployment that guarantees
  AVX2. The benchmark preset also enables the build host’s native ISA.
- **Hash tables**: single-threaded `ht`, concurrent `htc`, and its
  key-value wrapper `htc_kv`, which compares full keys to resolve hash collisions
- **Caches**: `ht_cache` and `ht_ecrd`, a byte-bounded cache with
  cost-based admission and eviction
- **Filters**: Breadcrumb, cuckoo, Bloom, vacuum, RSQF, CQF, Infinifilter,
  and Memento
- **Testing**: unit, differential, property, fuzz, sanitizer, concurrency,
  and bounded CBMC verification

[Breadcrumb Filter (BCF): Design and Implementation](docs/draugr-breadcrumb-filter-variable-width.pdf)

## Build and Test

The release preset requires Python 3 for the test suite. Install CBMC
before configuring to enable bounded verification.

Configure once:
```bash
cmake --preset release
```

Build and run the native tests:
```bash
cmake --build --preset release &&
ctest --preset release --stop-on-failure -LE '^verification$'
```

Run bounded verification separately:
```bash
ctest --preset release --stop-on-failure -L '^verification$' -j1
```

## Single-threaded HT (ht)
With suitably distributed hashes, `ht` targets O(x) expected time per
operation at load factor 1−1/x. Colliding hashes can require linear work.
The table combines three techniques:

- **Robin-Hood linear probing** — entries with larger probe distance displace entries with smaller probe distance, keeping probe distances balanced.
- **Graveyard hashing** — prophylactic tombstones placed at evenly-spaced "primitive" positions during rebuilds to break primary clustering (Bender, Kuszmaul, Kuszmaul, FOCS 2021).
- **Zombie hashing** — main-lane insertions redistribute tombstones by rebuilding a logical interval of c_b·x slots. Spill-only insertions skip this work. A saturated directory may need an additional interval to recover an empty slot (Chesetti, Shi, Phillips, Pandey, SIGMOD 2025).

The bare table packs the low 48 hash bits and a 16-bit probe distance
into one `uint64_t` per slot and stores values in a parallel array.
When the distance field holds `UINT16_MAX`, the table recovers the exact
distance from the slot and the hash's home position. A spill lane holds
hashes whose low 48 bits are 0 or 1. If a probe exceeds the configured
distance threshold, insertion tries a separate overflow stash.

## Concurrent Cuckoo HT (htc)
`htc` uses the full 64-bit hash as the key and a separate seeded hash
for bucket placement.

- Lookups allocate no memory and take no shard locks. They retry a miss
  if either bucket snapshot or the current generation changes during the scan.
- Writers acquire shard spinlocks in ascending shard order and publish
  all bucket images in a transaction atomically with one commit flag.
- Displacement uses a bounded breadth-first search. Each shard has a
  fixed 32-entry stash per generation.
- Growth migrates records incrementally across generations. Epoch-based
  reclamation provides 64 thread slots per table.
- The optional 128-entry thread-local front cache checks table identity,
  record generation, hash, and visibility before returning a value.
- A negative result from the optional approximate membership filter
  skips the table search only if the filter remains trusted, its version
  is unchanged, and no insertions are active before or after the check.

CBMC checks [bounded models](tests/cbmc_htc_extended.c) and selected
production paths, including [insertion](tests/cbmc_htc_insert.c) and
[bucket publication](tests/cbmc_htc_read_view.c). Mutation controls
require each injected fault to violate its designated assertion.
