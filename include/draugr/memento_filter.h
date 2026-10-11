/**
 * memento_filter.h - Memento Filter: A Fast, Dynamic, and Robust Range Filter
 *
 * Implements the Memento Filter from:
 *   Eslami and Dayan.
 *   "Memento Filter: A Fast, Dynamic, and Robust Range Filter."
 *   Proc. ACM Manag. Data 2, 6 (SIGMOD), Article 244, December 2024.
 *
 * The Memento Filter is a range filter built on Rank-and-Select Quotient Filter
 * principles.  It partitions the key universe into equi-width partitions of
 * size 2^M (M = memento_bits).  For each partition, it stores a fingerprint
 * and a list of mementos (lower M bits of keys in that partition) contiguously.
 * The group of a fingerprint + its memento list is called a "keepsake box."
 *
 * Since any range query of length <= 2^M intersects at most 2 partitions,
 * range queries are answered by checking the keepsake boxes of those partitions.
 *
 * Slot format (F = fingerprint bits, M = memento bits):
 *   [fingerprint (F bits)] [memento (M bits)] — total F+M bits per slot.
 *
 * Keepsake box encoding (3 cases, non-decreasing fingerprint order within a run):
 *   Case 1 (n=1):  slot[i]   = [fp | m1]
 *   Case 2 (n=2):  slot[i]   = [fp | m1],  slot[i+1] = [fp | m2]
 *   Case 3 (n>2):  slot[i]   = [fp | m_min]
 *                  slot[i+1] = [0  | m_max]   (vacant fp = escape)
 *                  slot[i+2] = [length | m3...] (variable-length encoded length
 *                              followed by remaining mementos, packed disregarding
 *                              alignment)
 *
 * Range query procedure (max length R = 2^M):
 *   - Single partition (p(lower) == p(upper)): find keepsake box, binary search for
 *     lower bound of m(lower) in the memento list, check inclusion in [m(lower), m(upper)].
 *   - Two partitions (p(lower)+1 == p(upper)): check largest memento in left partition's
 *     keepsake box against [m(lower), 2^M-1], and/or smallest memento in right
 *     partition's keepsake box against [0, m(upper)].
 *
 * Memory layout (single allocation):
 *   memento_filter_t            — header
 *   occupieds[nb]               — uint64_t[nb]
 *   runends[nb]                 — uint64_t[nb]
 *   phys_occ[nb]                — uint64_t[nb]
 *   occ_index[nb+1]             — uint64_t[nb+1] (Fenwick counts)
 *   run_index[nb+1]             — uint64_t[nb+1] (Fenwick counts)
 *   offsets[nb]                 — uint8_t[nb]  (padded to 8B)
 *   table[slot_words]           — uint64_t[m]  (bit-packed, (F+M) bits/slot)
 */

#ifndef DRAUGR_MEMENTO_FILTER_H
#define DRAUGR_MEMENTO_FILTER_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * Configuration constants
 * ============================================================================ */

#define MEMENTO_FILTER_DEFAULT_FINGERPRINT_BITS 8
#define MEMENTO_FILTER_DEFAULT_MEMENTO_BITS     8
#define MEMENTO_FILTER_MIN_FINGERPRINT_BITS     2
#define MEMENTO_FILTER_MAX_FINGERPRINT_BITS    30
#define MEMENTO_FILTER_MIN_MEMENTO_BITS         1
#define MEMENTO_FILTER_MAX_MEMENTO_BITS        30
#define MEMENTO_FILTER_SLOTS_PER_BLOCK         64

/* ============================================================================
 * Error codes
 * ============================================================================ */

typedef enum {
    MEMENTO_FILTER_OK = 0,
    MEMENTO_FILTER_ERR_INVALID_PARAM,
    MEMENTO_FILTER_ERR_FULL,
    MEMENTO_FILTER_ERR_NOT_FOUND,
    MEMENTO_FILTER_ERR_ALLOC,
} memento_filter_err_t;

/* ============================================================================
 * Memento filter structure
 *
 * Memory layout (single allocation):
 *   memento_filter_t              — header
 *   occupieds[nb]                 — uint64_t[nb]
 *   runends[nb]                   — uint64_t[nb]
 *   phys_occ[nb]                  — uint64_t[nb]
 *   occ_index[nb+1]               — uint64_t[nb+1] (Fenwick counts)
 *   run_index[nb+1]               — uint64_t[nb+1] (Fenwick counts)
 *   offsets[nb]                   — uint8_t[nb] (padded to 8B)
 *   table[slot_words]             — uint64_t[m]
 *
 * slot_words = (num_slots * (F + M) + 63) / 64
 * ============================================================================ */

typedef struct memento_filter {
    uint64_t  num_slots;
    uint64_t  num_blocks;
    uint64_t  count;
    uint8_t   fp_bits;
    uint8_t   memento_bits;
    uint8_t   quotient_bits;
    uint64_t  slot_mask;
} memento_filter_t;

/* ============================================================================
 * Lifecycle
 * ============================================================================ */

memento_filter_t *memento_filter_create(size_t capacity,
                                        uint8_t fp_bits,
                                        uint8_t memento_bits);
void memento_filter_destroy(memento_filter_t *filt);
memento_filter_err_t memento_filter_reset(memento_filter_t *filt);

/* ============================================================================
 * Core operations
 *
 * All operations take the raw uint64_t key (not a hash).  The filter splits
 * the key internally into prefix p = key >> memento_bits and memento
 * m = key & ((1 << memento_bits) - 1), then hashes the prefix.
 * ============================================================================ */

memento_filter_err_t memento_filter_insert(memento_filter_t *filt,
                                           uint64_t key);
bool memento_filter_point_query(const memento_filter_t *filt,
                                uint64_t key);
bool memento_filter_range_query(const memento_filter_t *filt,
                                uint64_t lower, uint64_t upper);
memento_filter_err_t memento_filter_delete(memento_filter_t *filt,
                                           uint64_t key);

/* ============================================================================
 * Statistics
 * ============================================================================ */

static inline size_t memento_filter_count(const memento_filter_t *filt)
{
    return (size_t)filt->count;
}

static inline size_t memento_filter_capacity(const memento_filter_t *filt)
{
    return (size_t)filt->num_slots;
}

static inline double memento_filter_load_factor(const memento_filter_t *filt)
{
    return (double)filt->count / (double)filt->num_slots;
}

size_t memento_filter_memory_bytes(const memento_filter_t *filt);

bool memento_filter_validate(const memento_filter_t *filt);

double memento_filter_estimated_fpr(const memento_filter_t *filt);

static inline double memento_filter_bits_per_item(const memento_filter_t *filt)
{
    if (filt->count == 0) return 0.0;
    return (double)memento_filter_memory_bytes(filt) * 8.0 / (double)filt->count;
}

#ifdef __cplusplus
}
#endif

#endif /* DRAUGR_MEMENTO_FILTER_H */
