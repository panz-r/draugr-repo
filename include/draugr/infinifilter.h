/**
 * infinifilter.h - InfiniFilter: Expanding Filters to Infinity and Beyond
 *
 * Implements InfiniFilter from:
 *   Dayan, Bercea, Reviriego, and Pagh.
 *   "InfiniFilter: Expanding Filters to Infinity and Beyond."
 *   Proc. ACM Manag. Data 1, 2 (SIGMOD), Article 140, June 2023.
 *
 * InfiniFilter is a tabular filter (built on Quotient Filter/RSQF principles)
 * that supports indefinite expansion while maintaining stable query cost, FPR,
 * and memory footprint.  The key innovation is variable-length fingerprints:
 * each slot stores a unary age counter plus a fingerprint suffix.
 *
 * Slot format (F = initial fingerprint bits, a = age counter value):
 *   [a ones | 0 | fingerprint_suffix (F-a bits)] — total F+1 bits per slot.
 *
 *   - New entries are inserted with age=0 and a full F-bit fingerprint.
 *   - During expansion, the filter doubles in size, each entry's age
 *     counter increments by 1, and the LSB of the current fingerprint
 *     suffix is sacrificed to become the MSB of the new slot address.
 *   - New entries inserted after expansion still get full F-bit fingerprints.
 *   - The age distribution is geometric: ~half the entries are new,
 *     ~1/4 are from one expansion ago, ~1/8 from two, etc.
 *
 * Operations:
 *   - lookup:  parse unary counter, compare fingerprint suffix with
 *              the lower (F-age) bits of the query fingerprint.
 *   - insert:  always age=0, full F-bit fingerprint.
 *   - delete:  remove the longest matching fingerprint in the run
 *              (to avoid false negatives for shorter fingerprints).
 *   - expand:  allocate 2x filter, reinsert all entries with age+1.
 *   - contract: allocate 1/2x filter, reinsert all entries with age-1.
 *   - rejuvenate: opportunistically lengthen fingerprints on positive
 *                 queries (rehashing the original key from storage).
 *
 * Memory layout (single allocation):
 *   infinifilter_t            — header
 *   occupieds[n]              — uint64_t[n]  (n = num_blocks)
 *   runends[n]                — uint64_t[n]
 *   phys_occ[n]               — uint64_t[n]
 *   occ_index[n+1]            — uint64_t[n+1] (Fenwick counts)
 *   run_index[n+1]            — uint64_t[n+1] (Fenwick counts)
 *   offsets[n]                — uint8_t[n]   (padded to 8B)
 *   table[slot_words]         — uint64_t[m]  (bit-packed, F+1 bits/slot)
 *
 * Metadata overhead: ~5.125 bits/slot (same as RSQF).
 */

#ifndef DRAUGR_INFINIFILTER_H
#define DRAUGR_INFINIFILTER_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * Configuration constants
 * ============================================================================ */

#define INFINIFILTER_DEFAULT_FINGERPRINT_BITS 10
#define INFINIFILTER_MIN_FINGERPRINT_BITS     2
#define INFINIFILTER_MAX_FINGERPRINT_BITS     31
#define INFINIFILTER_SLOTS_PER_BLOCK          64
#define INFINIFILTER_MAX_EXPANSION_THRESHOLD  95   /* % utilization before expand */
#define INFINIFILTER_DEFAULT_EXPANSION_THRESHOLD 80 /* % */

/* ============================================================================
 * Error codes
 * ============================================================================ */

typedef enum {
    INFINIFILTER_OK = 0,
    INFINIFILTER_ERR_INVALID_PARAM,
    INFINIFILTER_ERR_FULL,
    INFINIFILTER_ERR_NOT_FOUND,
    INFINIFILTER_ERR_ALLOC,
    INFINIFILTER_ERR_MAX_EXPANSIONS,
} infinifilter_err_t;

/* ============================================================================
 * InfiniFilter structure
 *
 * Memory layout (single allocation):
 *   infinifilter_t              — header
 *   occupieds[nb]               — uint64_t[nb]
 *   runends[nb]                 — uint64_t[nb]
 *   phys_occ[nb]                — uint64_t[nb]
 *   occ_index[nb+1]             — uint64_t[nb+1] (Fenwick counts)
 *   run_index[nb+1]             — uint64_t[nb+1] (Fenwick counts)
 *   offsets[nb]                 — uint8_t[nb] (padded to 8B)
 *   table[slot_words]           — uint64_t[m]
 *
 * slot_words = (num_slots * (F+1) + 63) / 64
 * ============================================================================ */

typedef struct infinifilter {
    uint64_t  num_slots;          /* 2^q total slots */
    uint64_t  num_blocks;         /* num_slots / 64 */
    uint64_t  count;              /* items currently stored */
    uint8_t   initial_fp_bits;    /* F = initial fingerprint length in bits */
    uint8_t   quotient_bits;      /* q = log2(num_slots) */
    uint8_t   expansions;         /* number of expansions performed so far */
    uint8_t   expansion_pct;      /* % utilization threshold to trigger expand */
    uint64_t  slot_mask;          /* mask for the (F+1)-bit slot value */
} infinifilter_t;

/* ============================================================================
 * Lifecycle
 * ============================================================================ */

/**
 * Create a new InfiniFilter.
 * Single allocation: struct + metadata + table in one malloc.
 *
 * @param capacity  Expected maximum number of items (before first expansion)
 * @param fp_bits   Initial fingerprint bits (2-31), 0 for default (10)
 * @return          Pointer to allocated filter, or NULL on failure
 */
infinifilter_t *infinifilter_create(size_t capacity, uint8_t fp_bits);

/**
 * Destroy an InfiniFilter and free all memory.
 * @param filt  Filter to destroy (NULL is safe)
 */
void infinifilter_destroy(infinifilter_t *filt);

/**
 * Reset an InfiniFilter to empty state (keeps allocation).
 */
infinifilter_err_t infinifilter_reset(infinifilter_t *filt);

/* ============================================================================
 * Core operations
 *
 * All operations take a uint64_t hash.  The filter splits the hash into
 * quotient (low bits) and fingerprint (following bits).  The fingerprint width
 * is initial_fp_bits regardless of expansion count; lookup compares only
 * the lower (F - age) bits against the stored suffix.
 * ============================================================================ */

/**
 * Insert an item into the filter.
 * The item receives age=0 and a full F-bit fingerprint.
 */
infinifilter_err_t infinifilter_insert(infinifilter_t *filt, uint64_t hash);

/**
 * Check if an item is possibly in the filter.
 * Compares the fingerprint suffix of each entry in the target run,
 * accounting for the variable-length fingerprints (age counter).
 */
bool infinifilter_lookup(const infinifilter_t *filt, uint64_t hash);

/**
 * Delete an item from the filter.
 * Always removes the LONGEST matching fingerprint in the run
 * to guarantee correctness for variable-length entries.
 */
infinifilter_err_t infinifilter_delete(infinifilter_t *filt, uint64_t hash);

/* ============================================================================
 * Expansion / Contraction
 * ============================================================================ */

/**
 * Expand the filter: double the number of slots, increment age counters
 * on all existing entries.  Returns a new filter; the old filter is
 * destroyed.  Returns NULL on allocation failure (old filter preserved).
 *
 * An entry becomes void (no remaining fingerprint bits) when age reaches
 * initial_fp_bits.  Such entries are dropped.  Use the chained variant
 * (future) to preserve them.
 *
 * @param old       Filter to expand (destroyed on success)
 * @param threshold Expansion threshold (0-95, 0=default 80)
 * @return          New filter, or NULL on failure (old preserved)
 */
infinifilter_t *infinifilter_expand(infinifilter_t *filt);

/**
 * Contract the filter: halve the number of slots, decrement age counters
 * on all existing entries.  Returns a new filter; the old filter is
 * destroyed.  Returns NULL if the filter is too small to contract further.
 */
infinifilter_t *infinifilter_contract(infinifilter_t *filt);

/**
 * Check if expansion is needed (load >= expansion_pct).
 */
static inline bool infinifilter_needs_expand(const infinifilter_t *filt)
{
    return (double)filt->count / (double)filt->num_slots * 100.0
           >= (double)filt->expansion_pct;
}

/**
 * Set expansion threshold percentage.
 */
static inline void infinifilter_set_expansion_pct(infinifilter_t *filt,
                                                   uint8_t pct)
{
    if (pct < 10) pct = 10;
    if (pct > INFINIFILTER_MAX_EXPANSION_THRESHOLD)
        pct = INFINIFILTER_MAX_EXPANSION_THRESHOLD;
    filt->expansion_pct = pct;
}

/* ============================================================================
 * Rejuvenation
 *
 * After a positive lookup, if the original key is available from storage,
 * the user may call rejuvenate to lengthen the fingerprint of a matching
 * entry, reducing future false positive rate.
 * ============================================================================ */

/**
 * Use the original insertion hash to select the longest matching fingerprint.
 * An age-one match is restored to full length. An age-zero match is already
 * at full length and remains unchanged. Both cases return INFINIFILTER_OK.
 *
 * Return INFINIFILTER_ERR_NOT_FOUND without modifying the filter if no
 * fingerprint matches or if the youngest match is older than age one.
 */
infinifilter_err_t infinifilter_rejuvenate(infinifilter_t *filt,
                                            uint64_t hash);

/* ============================================================================
 * Statistics and properties
 * ============================================================================ */

static inline size_t infinifilter_count(const infinifilter_t *filt)
{
    return (size_t)filt->count;
}

static inline size_t infinifilter_capacity(const infinifilter_t *filt)
{
    return (size_t)filt->num_slots;
}

static inline double infinifilter_load_factor(const infinifilter_t *filt)
{
    return (double)filt->count / (double)filt->num_slots;
}

static inline uint8_t infinifilter_expansions(const infinifilter_t *filt)
{
    return filt->expansions;
}

static inline uint8_t infinifilter_initial_fp_bits(const infinifilter_t *filt)
{
    return filt->initial_fp_bits;
}

size_t infinifilter_memory_bytes(const infinifilter_t *filt);

static inline double infinifilter_bits_per_item(const infinifilter_t *filt)
{
    if (filt->count == 0) return 0.0;
    uint64_t F = filt->initial_fp_bits;
    double meta_bits = (double)filt->num_blocks * (5.0 * 64.0 + 8.0) + 2.0 * 64.0;
    double data_bits = (double)filt->num_slots * (F + 1);
    return (meta_bits + data_bits) / (double)filt->count;
}

/**
 * Estimated false positive rate, accounting for age distribution.
 * FPR = sum_{a=0}^{min(expansions, F)} P(age=a) * (load_factor * 2^{-(F-a)})
 */
double infinifilter_estimated_fpr(const infinifilter_t *filt);

/**
 * Validate internal invariants.  Returns true if valid.
 */
bool infinifilter_validate(const infinifilter_t *filt);

#ifdef __cplusplus
}
#endif

#endif /* DRAUGR_INFINIFILTER_H */
