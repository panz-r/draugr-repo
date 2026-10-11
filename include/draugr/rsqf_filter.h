/**
 * rsqf_filter.h - Rank-and-Select Quotient Filter (RSQF)
 *
 * Implements the RSQF from:
 *   Pandey, Bender, Johnson, and Patro.
 *   "A General-Purpose Counting Filter: Making Every Bit Count."
 *   SIGMOD 2017.
 *
 * Additional implementation details from:
 *   Bungeroth. "Implementation of a Rank and Select Based Quotient Filter."
 *   2018.
 *
 * Performance:
 *   - rank_occ/select_run: O(log num_blocks) via bitmap population indexes.
 *   - rank_select: offset-guided run-end search with an indexed fallback.
 *   - slot_is_free: O(1) via the physical occupancy bitmap.
 *   - Mutations refresh shifted bitmap words and offsets of affected logical
 *     owners. Packed-record movement still scales with the shifted cluster.
 *
 * Physical occupancy:
 *   The phys_occ bitmap tracks each slot independently, so zero is a valid
 *   remainder. Its one bit per slot accounts for about 6.6% of the storage
 *   at 10 remainder bits per slot (1 / 15.125, ignoring fixed overhead
 *   and padding).
 *
 * Structure and invariants:
 *   - 64-slot blocks with occupieds + runends + population indexes + offsets
 *   - quotient = (hash >> remainder_bits) & (num_slots - 1)
 *   - remainder = hash & remainder_mask
 *   - fingerprint = (quotient << remainder_bits) | remainder
 *   - Runs follow quotient order. Insertion appends to an existing run,
 *     so lookup cannot assume that remainders within a run are sorted.
 *
 * Memory layout:
 *   rsqf_filter_t
 *   ├── occupieds[num_blocks]     — 1.000 bits/slot
 *   ├── runends[num_blocks]       — 1.000 bits/slot
 *   ├── phys_occ[num_blocks]      — 1.000 bits/slot (augmentation)
 *   ├── occ_index [num_blocks+1]  — 1.000+ bits/slot
 *   ├── run_index [num_blocks+1]  — 1.000+ bits/slot
 *   ├── offsets[num_blocks]       — 0.125 bits/slot (padded to 8B)
 *   └── table[remainder_words]    — fp_bits bits/slot (bit-packed)
 *   Metadata overhead: ~5.125 bits/slot
 *
 * Collision and delete semantics:
 *   - Two distinct keys with the same (quotient, remainder) fingerprint
 *     are treated as duplicates (inherent AMQ behavior).
 *   - delete(hash) removes one fingerprint copy; may cause false-positive
 *     deletion for colliding fingerprints (identical to cuckoo filter).
 *   - No false negatives: lookup(hash) always returns true after insert.
 */

#ifndef DRAUGR_RSQF_FILTER_H
#define DRAUGR_RSQF_FILTER_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * Configuration constants
 * ============================================================================ */

#define RSQF_DEFAULT_FINGERPRINT_BITS 10
#define RSQF_MIN_FINGERPRINT_BITS  2
#define RSQF_MAX_FINGERPRINT_BITS  32
#define RSQF_SLOTS_PER_BLOCK       64
#define RSQF_BLOCK_WORDS           (RSQF_SLOTS_PER_BLOCK / 64)
#define RSQF_SET_BYTES             64
#define RSQF_SET_WORDS             (RSQF_SET_BYTES / sizeof(uint64_t))

/* ============================================================================
 * Error codes
 * ============================================================================ */

typedef enum {
    RSQF_OK = 0,
    RSQF_ERR_INVALID_PARAM,
    RSQF_ERR_FULL,
    RSQF_ERR_NOT_FOUND,
    RSQF_ERR_ALLOC,
} rsqf_err_t;

/* ============================================================================
 * RSQF filter structure
 *
 * Memory layout (single allocation):
 *   rsqf_filter_t              — header
 *   occupieds[n]               — uint64_t[n]  (n = num_blocks)
 *   runends[n]                 — uint64_t[n]
 *   phys_occ[n]                — uint64_t[n]  (physical occupancy for rem=0)
 *   occ_index [n+1]            — uint64_t[n+1]  (Fenwick counts of occupied words)
 *   run_index [n+1]            — uint64_t[n+1]  (Fenwick counts of run-end words)
 *   offsets[n]                 — uint8_t[n]  (padded to 8B alignment)
 *   table[remainder_words]     — uint64_t[m]  (bit-packed remainders)
 *   Metadata: ~5.125 bits/slot = (64+64+64+64+64+8)/64 + 2*64/(n*64)
 * ============================================================================ */

typedef struct rsqf_filter {
    uint64_t  num_slots;          /* 2^q total slots */
    uint64_t  num_blocks;         /* num_slots / 64 */
    uint64_t  count;              /* items currently stored */
    uint8_t   remainder_bits;     /* r = fingerprint bits per remainder */
    uint8_t   quotient_bits;      /* log2(num_slots) */
    uint16_t  entries_per_set;    /* whole remainders that fit in 64 bytes */
    uint64_t  num_sets;           /* 64-byte units of packed data, rounded up */
    uint64_t  remainder_mask;     /* (1 << remainder_bits) - 1 */
} rsqf_filter_t;

/* ============================================================================
 * Lifecycle
 * ============================================================================ */

/**
 * Create a new RSQF filter.
 * Single allocation: struct + metadata + table in one malloc.
 *
 * @param capacity  Expected maximum number of items
 * @param fp_bits   Fingerprint bits (1-32), 0 for default (10)
 * @return          Pointer to allocated filter, or NULL on failure
 */
rsqf_filter_t *rsqf_filter_create(size_t capacity, uint8_t fp_bits);

/**
 * Destroy an RSQF filter and free all memory.
 * @param rf  Filter to destroy (NULL is safe)
 */
void rsqf_filter_destroy(rsqf_filter_t *rf);

/**
 * Reset an RSQF filter to empty state (keeps allocation).
 * @param rf  Filter to reset (must not be NULL)
 * @return    RSQF_OK on success
 */
rsqf_err_t rsqf_filter_reset(rsqf_filter_t *rf);

/* ============================================================================
 * Core operations
 *
 * All operations take a uint64_t hash, not raw data.
 * The filter splits the hash into quotient (high bits) and remainder (low bits).
 * ============================================================================ */

/**
 * Insert an item into the filter.
 * @param rf    Filter (must not be NULL)
 * @param hash  64-bit hash of the item
 * @return      RSQF_OK on success, RSQF_ERR_FULL if filter is full
 */
rsqf_err_t rsqf_filter_insert(rsqf_filter_t *rf, uint64_t hash);

/**
 * Check if an item is possibly in the filter.
 * @param rf    Filter (must not be NULL)
 * @param hash  64-bit hash of the item
 * @return      true if possibly present, false if definitely not
 */
bool rsqf_filter_lookup(const rsqf_filter_t *rf, uint64_t hash);

/**
 * Validate internal RSQF invariants.
 * Check bitmap counts, packed occupancy, run boundaries and owner offsets
 * without relying on lookup. Both variants require a live filter with its
 * original allocation geometry. The debug variant reports errors to stderr.
 */
bool rsqf_filter_validate(const rsqf_filter_t *rf);
bool rsqf_filter_validate_debug(const rsqf_filter_t *rf);

/**
 * Delete an item from the filter.
 * @param rf    Filter (must not be NULL)
 * @param hash  64-bit hash of the item
 * @return      RSQF_OK on success, RSQF_ERR_NOT_FOUND if not present
 */
rsqf_err_t rsqf_filter_delete(rsqf_filter_t *rf, uint64_t hash);

/**
 * Repair block offsets by recomputing all from scratch.
 * Rebuilds the bitmap indexes as well. Returns the number of offsets changed,
 * or UINT64_MAX on error. Normal mutations maintain both indexes and offsets.
 */
uint64_t rsqf_filter_repair_offsets(rsqf_filter_t *rf);

/* ============================================================================
 * Statistics and properties
 * ============================================================================ */

static inline size_t rsqf_filter_count(const rsqf_filter_t *rf) {
    return (size_t)rf->count;
}

static inline size_t rsqf_filter_capacity(const rsqf_filter_t *rf) {
    return (size_t)rf->num_slots;
}

static inline double rsqf_filter_load_factor(const rsqf_filter_t *rf) {
    return (double)rf->count / (double)rf->num_slots;
}

size_t rsqf_filter_memory_bytes(const rsqf_filter_t *rf);

static inline double rsqf_filter_bits_per_item(const rsqf_filter_t *rf) {
    if (rf->count == 0) return 0.0;
    /* ~5.125 metadata bits/slot: occ(64) + run(64) + phys_occ(64) + occ_index (64) + run_index (64) + offsets(8)
     * per block, plus 2 unused zero entries in the bitmap indexes. */
    double meta_bits = (double)(rf->num_blocks * (5 * 64 + 8) + 2 * 64);
    double data_bits = (double)rf->num_slots * rf->remainder_bits;
    return (meta_bits + data_bits) / (double)rf->count;
}

double rsqf_filter_estimated_fpr(const rsqf_filter_t *rf);

/* ============================================================================
 * Hash helpers (exposed for testing)
 *
 * These decompose a hash the same way as the internal insert/lookup/delete:
 *   quotient = hash >> remainder_bits  (mask with num_slots-1 for the slot)
 *   remainder = hash & ((1 << remainder_bits) - 1)
 * ============================================================================ */

uint64_t rsqf_quotient(uint64_t hash, uint8_t remainder_bits);
uint64_t rsqf_remainder(uint64_t hash, uint8_t remainder_bits);

#ifdef __cplusplus
}
#endif

#endif /* DRAUGR_RSQF_FILTER_H */
