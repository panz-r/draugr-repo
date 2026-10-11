/**
 * rsqf_filter.c - Rank-and-Select Quotient Filter implementation
 *
 * Implements the RSQF from:
 *   Pandey, Bender, Johnson, and Patro.
 *   "A General-Purpose Counting Filter: Making Every Bit Count." SIGMOD 2017.
 *
 * Additional implementation details from:
 *   Bungeroth. "Implementation of a Rank and Select Based Quotient Filter." 2018.
 *
 *   - 64-slot blocks with occupieds + runends + phys_occ + population indexes + offsets
 *   - ~5.125 bits/slot metadata overhead with bitmap indexes
 *   - Runs in quotient order with new remainders appended to each run
 *   - Rank: O(log num_blocks) via the occupied index
 *   - Select: O(log num_blocks) via the run-end index
 */

#include "draugr/rsqf_filter.h"
#include "qf_block_index.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdio.h>
#include <assert.h>


/* ============================================================================
 * Word-level rank and select
 * rank64(word, pos) — number of 1-bits in word[0..pos] inclusive
 * select64(word, k) — position of k-th 1-bit (1-indexed)
 * ============================================================================ */

static inline uint64_t rank64(uint64_t word, uint64_t pos)
{
    uint64_t mask = (pos < 63) ? ((1ULL << (pos + 1)) - 1) : ~0ULL;
    return __builtin_popcountll(word & mask);
}

static inline uint64_t select64(uint64_t word, uint64_t k)
{
    uint64_t pop = __builtin_popcountll(word);
    if (k == 0 || k > pop) return 64;
    uint64_t lo = 0, hi = 63;
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2;
        uint64_t low_bits = (mid == 63) ? word
            : (word & ((1ULL << (mid + 1)) - 1));
        if ((uint64_t)__builtin_popcountll(low_bits) >= k)
            hi = mid;
        else
            lo = mid + 1;
    }
    return lo;
}

/* ============================================================================
 * Memory layout helpers (single allocation):
 *   rsqf_filter_t
 *   occupieds[nb]       — uint64_t[nb]
 *   runends[nb]        — uint64_t[nb]
 *   phys_occ[nb]       — uint64_t[nb]  (physical occupancy for rem=0 support)
 *   occ_index[nb+1]   — uint64_t[nb+1]  (Fenwick counts of occupied quotients)
 *   run_index[nb+1]   — uint64_t[nb+1]  (Fenwick counts of run ends)
 *   offsets[nb]        — uint8_t[nb]   (padded to 8B for rem_table alignment)
 *   rem_table[]        — uint64_t[(rbits*slots+63)/64]
 * Metadata: ~5.125 bits/slot = (64+64+64+64+64+8)/64 + 2*64/(nb*64)
 * ============================================================================ */

static inline uint64_t *occ_bits(rsqf_filter_t *rf)
{
    return (uint64_t *)(rf + 1);
}
static inline const uint64_t *occ_bits_const(const rsqf_filter_t *rf)
{
    return (const uint64_t *)(rf + 1);
}
static inline uint64_t *run_bits(rsqf_filter_t *rf)
{
    return (uint64_t *)(rf + 1) + rf->num_blocks;
}
static inline const uint64_t *run_bits_const(const rsqf_filter_t *rf)
{
    return (const uint64_t *)(rf + 1) + rf->num_blocks;
}
static inline uint64_t *phys_occ_bits(rsqf_filter_t *rf)
{
    return (uint64_t *)(rf + 1) + 2 * rf->num_blocks;
}
static inline const uint64_t *phys_occ_bits_const(const rsqf_filter_t *rf)
{
    return (const uint64_t *)(rf + 1) + 2 * rf->num_blocks;
}
static inline uint64_t *occ_index(rsqf_filter_t *rf)
{
    return (uint64_t *)(rf + 1) + 3 * rf->num_blocks;
}
static inline const uint64_t *occ_index_const(const rsqf_filter_t *rf)
{
    return (const uint64_t *)(rf + 1) + 3 * rf->num_blocks;
}
static inline uint64_t *run_index(rsqf_filter_t *rf)
{
    return occ_index(rf) + (rf->num_blocks + 1);
}
static inline const uint64_t *run_index_const(const rsqf_filter_t *rf)
{
    return occ_index_const(rf) + (rf->num_blocks + 1);
}
static inline uint8_t *off_array(rsqf_filter_t *rf)
{
    return (uint8_t *)(run_index(rf) + (rf->num_blocks + 1));
}
static inline const uint8_t *off_array_const(const rsqf_filter_t *rf)
{
    return (const uint8_t *)(run_index_const(rf) + (rf->num_blocks + 1));
}
static inline uint64_t meta_size(const rsqf_filter_t *rf)
{
    uint64_t total = rf->num_blocks * (5 * sizeof(uint64_t) + sizeof(uint8_t)) + 2 * sizeof(uint64_t);
    return (total + 7) & ~7ULL;
}
static inline uint64_t *rem_table(rsqf_filter_t *rf)
{
    return (uint64_t *)((uint8_t *)(rf + 1) + meta_size(rf));
}
static inline const uint64_t *rem_table_const(const rsqf_filter_t *rf)
{
    return (const uint64_t *)((const uint8_t *)(rf + 1) + meta_size(rf));
}

/* ============================================================================
 * Bit operations
 * ============================================================================ */

static inline bool test_bit(const uint64_t *bv, uint64_t pos)
{
    return (bv[pos / 64] >> (pos % 64)) & 1ULL;
}
static inline void set_bit(uint64_t *bv, uint64_t pos)
{
    bv[pos / 64] |= (1ULL << (pos % 64));
}
static inline void clear_bit(uint64_t *bv, uint64_t pos)
{
    bv[pos / 64] &= ~(1ULL << (pos % 64));
}

/* ============================================================================
 * Remainder table access (bit-packed)
 * ============================================================================ */

static inline uint64_t rem_get(const uint64_t *tbl, uint64_t idx,
                                uint8_t rbits, uint64_t mask)
{
    uint64_t bp = idx * rbits;
    uint64_t wi = bp / 64;
    uint64_t bo = bp % 64;
    uint64_t v = tbl[wi] >> bo;
    if (bo + rbits > 64)
        v |= tbl[wi + 1] << (64 - bo);
    return v & mask;
}

static inline void rem_set(uint64_t *tbl, uint64_t idx, uint8_t rbits,
                            uint64_t mask, uint64_t v)
{
    uint64_t bp = idx * rbits;
    uint64_t wi = bp / 64;
    uint64_t bo = bp % 64;
    uint64_t m = mask << bo;
    tbl[wi] = (tbl[wi] & ~m) | ((v & mask) << bo);
    if (bo + rbits > 64) {
        assert(wi + 1 < ((idx * rbits + rbits) + 63) / 64 && "rem_set: out-of-bounds word access");
        uint64_t m2 = mask >> (64 - bo);
        tbl[wi + 1] = (tbl[wi + 1] & ~m2) | ((v & mask) >> (64 - bo));
    }
}

/* ============================================================================
 * Bitmap rank/select. The two indexes replace flat prefix sums without
 * increasing allocation size; mutations update only changed bitmap words.
 * ============================================================================ */

static uint64_t rank_occ(const rsqf_filter_t *rf, uint64_t pos)
{
    return qf_index_rank(occ_index_const(rf), occ_bits_const(rf), pos);
}

static uint64_t select_run(const rsqf_filter_t *rf, uint64_t k)
{
    /* k=0: no runend to select. Return 0 as sentinel. */
    if (k == 0) return 0;
    const uint64_t *rp = run_index_const(rf);
    const uint64_t *run = run_bits_const(rf);
    uint64_t nb = rf->num_blocks;
    if (k > rp[nb]) { assert(0 && "select_run: k exceeds total runs"); return rf->num_slots - 1; }
    uint64_t block = qf_index_select(rp, nb, &k);
    return block * 64 + select64(run[block], k);
}

/* ============================================================================
 * Offsets locate the first run end for each logical owner block. Selecting
 * later owners scans subsequent run ends; saturated offsets use the index.
 * Precondition: q is an occupied quotient.
 * ============================================================================ */

static uint64_t rank_select(const rsqf_filter_t *rf, uint64_t q, uint64_t rank)
{
    uint64_t b = q / RSQF_SLOTS_PER_BLOCK;
    uint64_t base = b * RSQF_SLOTS_PER_BLOCK;
    uint64_t off_val = off_array_const(rf)[b];

    /* Overflow sentinel: the first run end precedes this block or lies
     * more than 254 slots beyond its start.  Fall back to the
     * O(log nblocks) indexed select. */
    if (off_val == 255)
        return select_run(rf, rank);

    if (q == base)
        return q + off_val;

    uint64_t d = rank64(occ_bits_const(rf)[b], q - base - 1);

    if (d == 0)
        return base + off_val;

    uint64_t pos = base + off_val;
    const uint64_t *run = run_bits_const(rf);
    uint64_t ns = rf->num_slots;
    uint64_t need = d;
    uint64_t max_iter = rf->num_slots;

    while (need > 0 && max_iter-- > 0) {
        pos++;
        if (pos >= ns) pos = 0;

        uint64_t wi = pos / 64;
        assert(wi < rf->num_blocks && "rank_select: pos exceeded slot array");
        uint64_t bi = pos % 64;
        uint64_t word = run[wi] >> bi;

        if (word) {
            uint64_t skip = __builtin_ctzll(word);
            pos += skip;
            need--;
        } else {
            pos = (wi + 1) * 64 - 1;
        }
    }

    if (need > 0)
        return select_run(rf, rank);

    return pos;
}

/* ============================================================================
 * Free-slot detection: O(1) via physical occupancy bitset.
 * phys_occ[pos] is maintained by track_phys_occ() after every rem_set,
 * and by move_phys_occ() during shift loops.
 * ============================================================================ */

/* O(1): check physical occupancy bit.
 * A slot is free when phys_occ=0 (no data written there).
 * rem=0 is a valid fingerprint so phys_occ is the only reliable empty marker. */
static bool slot_is_free(const rsqf_filter_t *rf, uint64_t pos)
{
    return !test_bit(phys_occ_bits_const(rf), pos);
}

/* Track physical occupancy: set phys_occ[pos] whenever data is written.
 * rem=0 is a valid fingerprint, so phys_occ is always set for any write.
 * phys_occ is cleared explicitly during delete/shift (via clear_bit). */
static inline void track_phys_occ(rsqf_filter_t *rf, uint64_t pos, uint64_t v)
{
    (void)v;
    uint64_t *p = phys_occ_bits(rf);
    p[pos / 64] |= (1ULL << (pos % 64));
}

/* Move phys_occ bit from src to dst during shifts (like run bit movement). */
static inline void move_phys_occ(rsqf_filter_t *rf, uint64_t src, uint64_t dst)
{
    uint64_t *p = phys_occ_bits(rf);
    if (p[src / 64] & (1ULL << (src % 64))) {
        p[dst / 64] |= (1ULL << (dst % 64));
        p[src / 64] &= ~(1ULL << (src % 64));
    }
}
/* ============================================================================
 * Atomic slot move: copy remainder AND runend bit from src to dst,
 * then clear src remainder and clear src runend bit.
 * This is the fundamental operation for all shift logic.
 * ============================================================================ */

static void move_slot_right(rsqf_filter_t *rf, uint64_t dst, uint64_t src)
{
    uint64_t *tbl = rem_table(rf);
    uint64_t *run = run_bits(rf);
    uint8_t rbits = rf->remainder_bits;
    uint64_t mask = rf->remainder_mask;
    uint64_t v = rem_get(tbl, src, rbits, mask);
    bool rb = test_bit(run, src);
    rem_set(tbl, dst, rbits, mask, v);
    move_phys_occ(rf, src, dst);
    if (rb) set_bit(run, dst); else clear_bit(run, dst);
    clear_bit(run, src);
    rem_set(tbl, src, rbits, mask, 0);
}

static void move_slot_left(rsqf_filter_t *rf, uint64_t dst, uint64_t src)
{
    uint64_t *tbl = rem_table(rf);
    uint64_t *run = run_bits(rf);
    uint8_t rbits = rf->remainder_bits;
    uint64_t mask = rf->remainder_mask;
    uint64_t v = rem_get(tbl, src, rbits, mask);
    bool rb = test_bit(run, src);
    rem_set(tbl, dst, rbits, mask, v);
    move_phys_occ(rf, src, dst);
    if (rb) set_bit(run, dst); else clear_bit(run, dst);
    clear_bit(run, src);
    rem_set(tbl, src, rbits, mask, 0);
}

/* Circular right-shift: open a gap at 'from' by shifting data in the
 * circular range [from, ..., to] one position right (mod ns).
 * 'from' = insertion point (freed by the shift).
 * 'to' = free slot (receives data from its predecessor).
 * When from < to: contiguous backward iteration.
 * When from > to: wrapped backward iteration. */
static void shift_range_right(rsqf_filter_t *rf, uint64_t from, uint64_t to)
{
    uint64_t ns = rf->num_slots;
    if (from < to) {
        for (uint64_t i = to; i > from; i--)
            move_slot_right(rf, i, i - 1);
    } else if (from > to) {
        uint64_t count = (to + ns - from) % ns;
        uint64_t pos = to;
        for (uint64_t k = 0; k < count; k++) {
            uint64_t prev = (pos == 0) ? ns - 1 : pos - 1;
            move_slot_right(rf, pos, prev);
            pos = prev;
        }
    }
}

/* Mutations refresh the changed bitmap words in both Fenwick indexes,
 * then update offsets for the affected logical owners. A full rebuild
 * recomputes both indexes and every offset during explicit repair.
 * Empty owner blocks use zero. For other blocks the first run end is
 * relative to the block start, with 255 for negative or oversized offsets. */
static void update_block_offset(rsqf_filter_t *rf, uint64_t block)
{
    uint64_t offset = 0;
    if (occ_bits_const(rf)[block]) {
        uint64_t rank = qf_index_prefix(occ_index_const(rf), block) + 1;
        uint64_t end = select_run(rf, rank);
        uint64_t base = block * 64;
        offset = end < base ? 255 : end - base;
    }
    off_array(rf)[block] = (uint8_t)(offset > 254 ? 255 : offset);
}

/* Physical run-end movement invalidates offsets of the corresponding logical
 * owners, which can precede the changed physical words. Skip empty owner words
 * through the occupied index rather than scanning the allocation. */
static void update_owner_offsets(rsqf_filter_t *rf, uint64_t first, uint64_t last)
{
    uint64_t rank = first
        ? qf_index_rank(run_index_const(rf), run_bits_const(rf), first - 1) + 1
        : 1;
    uint64_t end_rank = qf_index_rank(run_index_const(rf), run_bits_const(rf), last);
    while (rank <= end_rank) {
        uint64_t local_rank = rank;
        uint64_t block = qf_index_select(occ_index_const(rf), rf->num_blocks, &local_rank);
        update_block_offset(rf, block);
        rank = qf_index_prefix(occ_index_const(rf), block + 1) + 1;
    }
}

static void update_indexes(rsqf_filter_t *rf, uint64_t quotient,
                           uint64_t first, uint64_t last)
{
    if (rf->num_blocks == 1) {
        uint64_t occupied = occ_bits_const(rf)[0], runs = run_bits_const(rf)[0];
        occ_index(rf)[1] = (uint64_t)__builtin_popcountll(occupied);
        run_index(rf)[1] = (uint64_t)__builtin_popcountll(runs);
        assert(!occupied || runs);
        off_array(rf)[0] = occupied ? (uint8_t)__builtin_ctzll(runs) : 0;
        return;
    }
    qf_index_refresh(occ_index(rf), occ_bits_const(rf), rf->num_blocks,
                     quotient / 64, quotient / 64);
    if (first <= last) {
        qf_index_refresh(run_index(rf), run_bits_const(rf), rf->num_blocks,
                         first / 64, last / 64);
        update_owner_offsets(rf, first, last);
    } else {
        qf_index_refresh(run_index(rf), run_bits_const(rf), rf->num_blocks,
                         first / 64, rf->num_blocks - 1);
        qf_index_refresh(run_index(rf), run_bits_const(rf), rf->num_blocks,
                         0, last / 64);
        update_owner_offsets(rf, first, rf->num_slots - 1);
        update_owner_offsets(rf, 0, last);
    }
    update_block_offset(rf, quotient / 64);
}

static void rebuild_indexes_and_offsets(rsqf_filter_t *rf)
{
    qf_index_build(occ_index(rf), occ_bits_const(rf), rf->num_blocks);
    qf_index_build(run_index(rf), run_bits_const(rf), rf->num_blocks);
    for (uint64_t block = 0; block < rf->num_blocks; ++block)
        update_block_offset(rf, block);
}

static uint64_t run_start_from_end(const rsqf_filter_t *rf,
                                   uint64_t rend, uint64_t rk)
{
    if (rk <= 1) return 0;

    const uint64_t *run = run_bits_const(rf);
    uint64_t ns  = rf->num_slots;
    uint64_t nb  = rf->num_blocks;

    uint64_t p  = (rend == 0) ? ns - 1 : rend - 1;
    uint64_t wi = p / 64;
    uint64_t bi = p % 64;

    /* Mask for bits 0..bi of word wi.  When bi=63 the naïve
     * (1ULL << 64) - 1 is undefined behaviour, so branch. */
    uint64_t lo = (bi == 63) ? run[wi]
                : run[wi] & ((1ULL << (bi + 1)) - 1);
    if (lo) {
        uint64_t bit = 63 - __builtin_clzll(lo);
        return (wi * 64 + bit + 1) % ns;
    }

    uint64_t i = (wi == 0) ? nb - 1 : wi - 1;
    while (i != wi) {
        if (run[i]) {
            uint64_t bit = 63 - __builtin_clzll(run[i]);
            return (i * 64 + bit + 1) % ns;
        }
        i = (i == 0) ? nb - 1 : i - 1;
    }
    return 0;
}

/* ============================================================================
 * Find the run for a given quotient q.
 *
 * Uses rank/select for the runend, then backward-scans from the runend
 * to find the previous runend and derive the run start — avoiding a
 * second indexed selection.
 *
 * Returns true if a run exists for q, false if q has no entries.
 * ============================================================================ */

static bool find_run(const rsqf_filter_t *rf, uint64_t q,
                     uint64_t *start, uint64_t *end)
{
    const uint64_t *occ = occ_bits_const(rf);

    if (!test_bit(occ, q))
        return false;

    uint64_t rk = rank_occ(rf, q);
    *end = rank_select(rf, q, rk);
    *start = run_start_from_end(rf, *end, rk);

    return true;
}

/* ============================================================================
 * Utility
 * ============================================================================ */

static uint64_t next_power_of_2(uint64_t n)
{
    if (n == 0) return 1;
    n--;
    n |= n >> 1; n |= n >> 2; n |= n >> 4;
    n |= n >> 8; n |= n >> 16; n |= n >> 32;
    return n + 1;
}

/* ============================================================================
 * Lifecycle
 * ============================================================================ */

rsqf_filter_t *rsqf_filter_create(size_t capacity, uint8_t fp_bits)
{
    if (capacity == 0) return NULL;
    if (fp_bits == 0) fp_bits = RSQF_DEFAULT_FINGERPRINT_BITS;
    if (fp_bits < RSQF_MIN_FINGERPRINT_BITS) fp_bits = RSQF_MIN_FINGERPRINT_BITS;
    if (fp_bits > RSQF_MAX_FINGERPRINT_BITS) fp_bits = RSQF_MAX_FINGERPRINT_BITS;

    /* Guard: capacity must not cause next_power_of_2 to overflow. */
    if (capacity > (UINT64_MAX / 2))
        return NULL;

    uint64_t num_slots = next_power_of_2(capacity);
    uint64_t num_blocks = (num_slots + RSQF_SLOTS_PER_BLOCK - 1) / RSQF_SLOTS_PER_BLOCK;
    num_slots = num_blocks * RSQF_SLOTS_PER_BLOCK;

    uint8_t qb = 0;
    uint64_t tmp = num_slots;
    while (tmp > 1) { tmp >>= 1; qb++; }

    /* Guard: remainder_bits + quotient_bits must fit in a 64-bit hash. */
    if ((uint64_t)fp_bits + qb > 64)
        return NULL;

    /* Guard: num_slots * fp_bits must not overflow. */
    if (num_slots > 0 && fp_bits > 0 && num_slots > UINT64_MAX / fp_bits)
        return NULL;

    uint64_t total_remainder_bits = num_slots * fp_bits;
    uint64_t remainder_words = (total_remainder_bits + 63) / 64;

    /* Metadata: occupieds + runends + phys_occ + occ_index + run_index + offsets,
     * padded to 8B.  Must match meta_size(). */
    uint64_t raw_meta = num_blocks * (5 * sizeof(uint64_t) + sizeof(uint8_t)) + 2 * sizeof(uint64_t);
    uint64_t meta_sz = (raw_meta + 7) & ~7ULL;
    uint64_t tbl_bytes = remainder_words * sizeof(uint64_t);

    /* Guard: total allocation must not overflow size_t. */
    size_t total_bytes;
    size_t hdr = sizeof(rsqf_filter_t);
    if (meta_sz > SIZE_MAX - hdr || tbl_bytes > SIZE_MAX - hdr - meta_sz)
        return NULL;
    total_bytes = hdr + (size_t)meta_sz + (size_t)tbl_bytes;

    rsqf_filter_t *rf = (rsqf_filter_t *)malloc(total_bytes);
    if (!rf) return NULL;

    rf->num_slots = num_slots;
    rf->num_blocks = num_blocks;
    rf->count = 0;
    rf->remainder_bits = fp_bits;
    rf->quotient_bits = qb;
    rf->entries_per_set = (uint16_t)((RSQF_SET_BYTES * 8) / fp_bits);
    /* Remainders can straddle set boundaries. Round the packed table once. */
    rf->num_sets = tbl_bytes / RSQF_SET_BYTES + (tbl_bytes % RSQF_SET_BYTES != 0);
    rf->remainder_mask = (fp_bits >= 64) ? ~0ULL : (1ULL << fp_bits) - 1;

    memset(rf + 1, 0, meta_sz + tbl_bytes);
    return rf;
}

void rsqf_filter_destroy(rsqf_filter_t *rf) { free(rf); }

rsqf_err_t rsqf_filter_reset(rsqf_filter_t *rf)
{
    if (!rf) return RSQF_ERR_INVALID_PARAM;
    uint64_t meta_sz = meta_size(rf);
    uint64_t total_remainder_bits = rf->num_slots * rf->remainder_bits;
    uint64_t remainder_words = (total_remainder_bits + 63) / 64;
    memset(rf + 1, 0, meta_sz + remainder_words * sizeof(uint64_t));
    rf->count = 0;
    return RSQF_OK;
}

/* ============================================================================
 * Core: Lookup (Algorithm 1 in paper)
 * ============================================================================ */

bool rsqf_filter_lookup(const rsqf_filter_t *rf, uint64_t hash)
{
    if (!rf || rf->count == 0) return false;

    uint64_t q = (hash >> rf->remainder_bits) & (rf->num_slots - 1);
    uint64_t rem = hash & rf->remainder_mask;

    uint64_t rstart, rend;
    if (!find_run(rf, q, &rstart, &rend))
        return false;

    /* Debug: verify run boundaries are valid.
     * For a wrapped run (rstart > rend), verify that both segments
     * [rstart, ns-1] and [0, rend] are within bounds. */
    assert(rend < rf->num_slots && "runend exceeds slot array");
    assert(rstart < rf->num_slots && "runstart exceeds slot array");
    if (rstart > rend) {
        assert((rf->num_slots - rstart) + (rend + 1) <= rf->num_slots
               && "wrapped run exceeds total slots");
    }

    const uint64_t *tbl = rem_table_const(rf);
    uint8_t rbits = rf->remainder_bits;
    uint64_t mask = rf->remainder_mask;

    if (rstart <= rend) {
        for (uint64_t i = rstart; i <= rend; i++) {
            if (!test_bit(phys_occ_bits_const(rf), i))
                continue;
            uint64_t v = rem_get(tbl, i, rbits, mask);
            if (v == rem)
                return true;
        }
    } else {
        for (uint64_t i = rstart; i < rf->num_slots; i++) {
            if (!test_bit(phys_occ_bits_const(rf), i))
                continue;
            uint64_t v = rem_get(tbl, i, rbits, mask);
            if (v == rem)
                return true;
        }
        for (uint64_t i = 0; i <= rend; i++) {
            if (!test_bit(phys_occ_bits_const(rf), i))
                continue;
            uint64_t v = rem_get(tbl, i, rbits, mask);
            if (v == rem)
                return true;
        }
    }
    return false;
}

/* ============================================================================
 * Core: Insert (Algorithm 2 in paper)
 * ============================================================================ */

rsqf_err_t rsqf_filter_insert(rsqf_filter_t *rf, uint64_t hash)
{
    if (!rf) return RSQF_ERR_INVALID_PARAM;
    if (rf->count >= rf->num_slots) return RSQF_ERR_FULL;

    uint64_t q = (hash >> rf->remainder_bits) & (rf->num_slots - 1);
    uint64_t rem = hash & rf->remainder_mask;

    uint64_t *occ = occ_bits(rf);
    uint64_t *run = run_bits(rf);
    uint64_t *tbl = rem_table(rf);
    uint8_t rbits = rf->remainder_bits;
    uint64_t mask = rf->remainder_mask;

    uint64_t rend, rstart;
    bool has_run = find_run(rf, q, &rstart, &rend);

    if (!has_run) {
        /* New quotient: insert after the preceding run's runend to
         * preserve the runend-SELECT = occ-RANK ordering invariant.
         * Placing directly at slot q when free would insert the runend
         * between existing runends, breaking the rank→position mapping
         * for all subsequent quotients. */

        uint64_t ns = rf->num_slots;
        /* Count occs up to q (q itself is not occ, so this is the count
         * of preceding occs). */
        uint64_t rk = rank_occ(rf, q);
        uint64_t s = (rk > 0) ? select_run(rf, rk) : 0;
        uint64_t ins_pos = (rk > 0) ? (s + 1) % ns : 0;

        /* Find the first free slot starting from ins_pos (may wrap). */
        uint64_t n = ins_pos;
        {
            uint64_t scan_start = n;
            while (n < ns && !slot_is_free(rf, n)) n++;
            if (n >= ns) {
                n = 0;
                while (n < scan_start && !slot_is_free(rf, n)) n++;
                if (n >= scan_start) return RSQF_ERR_FULL;
            }
        }

        /* Shift [ins_pos, n) right by 1 to open ins_pos. */
        if (n != ins_pos)
            shift_range_right(rf, ins_pos, n);

        /* Create the new run at ins_pos (preserving runend SELECT order). */
        rem_set(tbl, ins_pos, rbits, mask, rem);
        track_phys_occ(rf, ins_pos, rem);
        set_bit(occ, q);
        set_bit(run, ins_pos);
        rf->count++;
        update_indexes(rf, q, ins_pos, n);
        return RSQF_OK;
    }

    /* has_run is true — extend an existing run for quotient q */
    uint64_t s = rend + 1;
    if (s >= rf->num_slots) s = 0; /* wraparound */

    /* Find the first free slot starting from s (may wrap).
     * Uses metadata-based emptiness instead of data sentinel,
     * allowing remainder value 0 as a valid stored fingerprint.
     *
     * Edge case: if the second loop reaches scan_start, we return FULL.
     * In a single-threaded filter this cannot falsely fire because
     * no concurrent modification can free scan_start during the scan. */
    uint64_t n = s;
    if (n >= rf->num_slots) n = 0; /* wraparound */
    {
        uint64_t scan_start = n;
        while (n < rf->num_slots && !slot_is_free(rf, n))
            n++;
        if (n >= rf->num_slots) {
            n = 0;
            while (n < scan_start && !slot_is_free(rf, n))
                n++;
            if (n >= scan_start) return RSQF_ERR_FULL;
        }
    }

    if (n == s) {
        rem_set(tbl, s, rbits, mask, rem);
        track_phys_occ(rf, s, rem);
        uint64_t prev_slot = (s == 0) ? rf->num_slots - 1 : s - 1;
        clear_bit(run, prev_slot);
        set_bit(run, s);
        rf->count++;
        update_indexes(rf, q, rend, n);
        return RSQF_OK;
    }

    /* Handle shift: move [s, n) circularly right by 1. */
    if (n != s)
        shift_range_right(rf, s, n);

    /* Write the new fingerprint at s, which is now free */
    rem_set(tbl, s, rbits, mask, rem);
    track_phys_occ(rf, s, rem);
    /* Move the runend from s-1 to s (occ[q] is always set when has_run). */
    uint64_t prev_slot = (s == 0) ? rf->num_slots - 1 : s - 1;
    clear_bit(run, prev_slot);
    set_bit(run, s);
    /* occ[q] already set (has_run implies test_bit(occ, q) was true). */
    rf->count++;
    update_indexes(rf, q, rend, n);
    return RSQF_OK;
}

/* ============================================================================
 * Core: Delete (reverse of insert)
 * ============================================================================ */

rsqf_err_t rsqf_filter_delete(rsqf_filter_t *rf, uint64_t hash)
{
    if (!rf || rf->count == 0) return RSQF_ERR_NOT_FOUND;

    uint64_t q = (hash >> rf->remainder_bits) & (rf->num_slots - 1);
    uint64_t rem = hash & rf->remainder_mask;

    uint64_t rstart, rend;
    if (!find_run(rf, q, &rstart, &rend))
        return RSQF_ERR_NOT_FOUND;

    uint64_t *run = run_bits(rf);
    uint64_t *tbl = rem_table(rf);
    uint8_t rbits = rf->remainder_bits;
    uint64_t mask = rf->remainder_mask;
    uint64_t ns = rf->num_slots;

    /* Find the entry to delete within the run */
    bool found = false;
    uint64_t del_pos = 0;
    uint64_t scan_count = (rend >= rstart) ? rend - rstart + 1
                                          : ns - rstart + rend + 1;
    for (uint64_t k = 0; k < scan_count; k++) {
        uint64_t idx = (rstart + k) % ns;
        if (!test_bit(phys_occ_bits_const(rf), idx))
            continue;
        if (rem_get(tbl, idx, rbits, mask) == rem) {
            del_pos = idx;
            found = true;
            break;
        }
    }
    if (!found) return RSQF_ERR_NOT_FOUND;

    /* Find the end of the occupied data (cluster end) by scanning
     * forward from rend until a free slot. This is the last slot
     * that needs to participate in the left-shift. */
    uint64_t cluster_end = rend;
    bool found_free = false;
    {
        uint64_t scan = (rend + 1) % ns;
        for (uint64_t steps = 0; steps < ns; steps++) {
            if (slot_is_free(rf, scan)) { found_free = true; break; }
            cluster_end = scan;
            scan = (scan + 1) % ns;
        }
    }
    if (!found_free) {
        /* All slots occupied — the last slot is ns-1.
         * Do NOT wrap to del_pos-1: a circular shift would break
         * the packed-from-slot-0 invariant by moving the runend
         * at slot 0 past runends at higher slots. */
        cluster_end = ns - 1;
    }

    /* Pre-shift runend update: adjust the runend bit for q's run
     * BEFORE the cluster shift, so the shift simply carries the
     * (already-correct) runend along with the data. */
    uint64_t *occ = occ_bits(rf);

    if (scan_count == 1) {
        /* Run becomes empty – clear occupied bit and the runend */
        clear_bit(occ, q);
        clear_bit(run, del_pos);
    } else if (del_pos == rend) {
        /* Deleting the runend – move runend to the previous occupied slot */
        uint64_t new_rend = rstart;
        uint64_t cur = (del_pos == 0) ? ns - 1 : del_pos - 1;
        while (1) {
            if (test_bit(phys_occ_bits_const(rf), cur)) {
                new_rend = cur;
                break;
            }
            if (cur == rstart) break;
            cur = (cur == 0) ? ns - 1 : cur - 1;
        }
        set_bit(run, new_rend);
        clear_bit(run, del_pos);
    }
    /* else: del_pos != rend – runend stays at rend, no bit change needed.
     * The shift will move the runend bit along with the data. */

    /* Shift the cluster left to close the gap */
    if (del_pos != cluster_end) {
        uint64_t shift_count = (cluster_end >= del_pos) ? cluster_end - del_pos
                             : ns - del_pos + cluster_end;
        for (uint64_t k = 0; k < shift_count; k++) {
            uint64_t src = (del_pos + k + 1) % ns;
            uint64_t dst = (del_pos + k) % ns;
            move_slot_left(rf, dst, src);
        }
    }

    /* Clear the now-vacant slot at cluster_end */
    rem_set(tbl, cluster_end, rbits, mask, 0);
    clear_bit(phys_occ_bits(rf), cluster_end);

    rf->count--;

    update_indexes(rf, q, rstart, cluster_end);

    return RSQF_OK;
}

/* ============================================================================
 * Statistics
 * ============================================================================ */

size_t rsqf_filter_memory_bytes(const rsqf_filter_t *rf)
{
    if (!rf) return 0;
    uint64_t meta_sz = meta_size(rf);
    uint64_t total_remainder_bits = rf->num_slots * rf->remainder_bits;
    uint64_t remainder_words = (total_remainder_bits + 63) / 64;
    return sizeof(rsqf_filter_t) + meta_sz + remainder_words * sizeof(uint64_t);
}

double rsqf_filter_estimated_fpr(const rsqf_filter_t *rf)
{
    if (!rf) return 1.0;
    return 1.0 / (double)(1ULL << rf->remainder_bits);
}

/* Validate the metadata from the raw bitmaps. In particular, find_run()
 * consumes the offsets we are checking and cannot serve as the oracle. */
static bool valid_counts(const uint64_t *bits, const uint64_t *counts, uint64_t blocks)
{
    if (counts[0]) return false;
    /* Each Fenwick node covers its own word and disjoint child ranges.
     * All children have smaller indices and have already been checked. */
    for (uint64_t i = 1; i <= blocks; ++i) {
        uint64_t expected = (uint64_t)__builtin_popcountll(bits[i - 1]);
        uint64_t begin = i & (i - 1);
        for (uint64_t child = i - 1; child > begin; child &= child - 1)
            expected += counts[child];
        if (counts[i] != expected) return false;
    }
    return true;
}

static const char *validation_error(const rsqf_filter_t *rf)
{
    if (!rf) return "null filter";
    if (!rf->num_slots || rf->num_slots % 64 ||
        rf->num_blocks != rf->num_slots / 64 || rf->count > rf->num_slots)
        return "invalid geometry or count";

    const uint64_t *occ = occ_bits_const(rf);
    const uint64_t *run = run_bits_const(rf);
    const uint64_t *physical = phys_occ_bits_const(rf);
    const uint8_t *offsets = off_array_const(rf);
    if (!valid_counts(occ, occ_index_const(rf), rf->num_blocks) ||
        !valid_counts(run, run_index_const(rf), rf->num_blocks))
        return "bitmap counts disagree with the index";

    /* Occupied slots form a prefix. Its last slot must end the last run. */
    uint64_t remaining = rf->count;
    for (uint64_t b = 0; b < rf->num_blocks; ++b) {
        uint64_t used = remaining < 64 ? remaining : 64;
        uint64_t mask = used == 64 ? UINT64_MAX : (UINT64_C(1) << used) - 1;
        if (physical[b] != mask || (run[b] & ~mask))
            return "invalid physical occupancy or run end";
        remaining -= used;
    }
    if (rf->count && !test_bit(run, rf->count - 1))
        return "missing final run end";

    /* Pair owners and run ends in rank order, consuming each end once.
     * Only the first owner in each block determines the block offset. */
    uint64_t word = 0, ends = run[0];
    for (uint64_t b = 0; b < rf->num_blocks; ++b) {
        uint64_t expected = 0;
        for (uint64_t owners = occ[b]; owners; owners &= owners - 1) {
            while (!ends) {
                if (++word == rf->num_blocks) return "missing run end";
                ends = run[word];
            }
            if (owners == occ[b]) {
                uint64_t end = word * 64 + (uint64_t)__builtin_ctzll(ends);
                uint64_t base = b * 64;
                expected = end < base || end - base >= 255 ? 255 : end - base;
            }
            ends &= ends - 1;
        }
        if (offsets[b] != expected) return "incorrect owner offset";
    }
    if (ends) return "unowned run end";
    while (++word < rf->num_blocks)
        if (run[word]) return "unowned run end";
    return NULL;
}

bool rsqf_filter_validate(const rsqf_filter_t *rf)
{
    return validation_error(rf) == NULL;
}

bool rsqf_filter_validate_debug(const rsqf_filter_t *rf)
{
    const char *error = validation_error(rf);
    if (error) fprintf(stderr, "RSQF: %s\n", error);
    return error == NULL;
}

/* ============================================================================
 * Full offset recomputation (global — not incremental).
 * Returns the number of offsets that changed, or UINT64_MAX on error.
 * Always leaves the filter with correct offsets.
 * ============================================================================ */
uint64_t rsqf_filter_repair_offsets(rsqf_filter_t *rf)
{
    if (!rf) return UINT64_MAX;

    uint64_t nb = rf->num_blocks;
    uint8_t *old_off = off_array(rf);
    uint8_t *saved = (uint8_t *)malloc(nb);
    if (!saved) return UINT64_MAX;
    memcpy(saved, old_off, nb);

    rebuild_indexes_and_offsets(rf);

    uint64_t changed = 0;
    for (uint64_t b = 0; b < nb; b++) {
        if (old_off[b] != saved[b]) changed++;
    }
    free(saved);
    return changed;
}

/* ============================================================================
 * Hash helpers
 * ============================================================================ */

uint64_t rsqf_quotient(uint64_t hash, uint8_t remainder_bits)
{
    return hash >> remainder_bits;
}

uint64_t rsqf_remainder(uint64_t hash, uint8_t remainder_bits)
{
    return hash & ((1ULL << remainder_bits) - 1);
}
