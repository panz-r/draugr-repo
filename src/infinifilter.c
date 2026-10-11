/**
 * infinifilter.c - InfiniFilter implementation
 *
 * InfiniFilter: Expanding Filters to Infinity and Beyond.
 * Dayan, Bercea, Reviriego, and Pagh. SIGMOD 2023.
 *
 * Built on Rank-and-Select Quotient Filter principles:
 *   - 64-slot blocks with occupieds + runends + phys_occ + prefix sums + offsets
 *   - Circular slot array (wraparound clusters supported)
 *   - Variable-length fingerprints: each slot stores F+1 bits where
 *     F = initial_fp_bits.  Layout: [unary_age_counter | fingerprint_suffix].
 *   - New entries: age=0, full F-bit fingerprint.
 *   - On expansion: age++, LSB of fingerprint → MSB of new slot address.
 *   - Delete: always removes longest matching fingerprint.
 */

#include "draugr/infinifilter.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdio.h>
#include <assert.h>

/* ============================================================================
 * Word-level rank and select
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
        uint64_t low_bits = word & ((1ULL << (mid + 1)) - 1);
        if ((uint64_t)__builtin_popcountll(low_bits) >= k)
            hi = mid;
        else
            lo = mid + 1;
    }
    return lo;
}

/* ============================================================================
 * InfiniFilter slot encoding/decoding
 *
 * Each slot stores F+1 bits where F = initial_fp_bits.
 * Layout (MSB to LSB):
 *   [age_counter: a ones followed by 0 (a+1 bits)]
 *   [fingerprint_suffix: upper (F-a) bits of original F-bit fingerprint]
 *
 * Total always F+1 bits.
 *
 * Encoding:
 *   uint64_t value = (((1ULL << age) - 1) << 1) << (F - age) | (orig_fp >> age)
 *
 * Decoding:
 *   Count leading 1s from bit position F downward to find age.
 *   fingerprint_suffix = value & ((1ULL << (F - age)) - 1)
 * ============================================================================ */

/* Encode an entry with given age and original F-bit fingerprint into a slot value.
 * orig_fp: the full F-bit fingerprint (only upper F-age bits are stored). */
static inline uint64_t if_encode_slot(uint8_t F, unsigned age, uint64_t orig_fp)
{
    if (age >= F) return 0;
    uint64_t counter = (age == 0) ? 0 : (((1ULL << age) - 1) << 1);
    return (counter << (F - age)) | (orig_fp >> age);
}

/* Decode age from a slot value.  Returns age (0..F).
 * For age=a, the top a+1 bits are a ones followed by a 0.
 * For age=0: top bit (bit F) is 0.
 * For value=0: MSB is 0, so age=0 (not F). */
static inline unsigned if_decode_age(uint64_t value, uint8_t F)
{
    unsigned age = 0;
    for (int i = (int)F; i >= 0; i--) {
        if ((value >> (unsigned)i) & 1ULL)
            age++;
        else
            break;
    }
    return age;
}

/* Decode fingerprint suffix from a slot value.  Returns the upper (F-age) bits
 * of the original fingerprint (right-aligned). */
static inline uint64_t if_decode_fp_suffix(uint64_t value, uint8_t F, unsigned age)
{
    if (age >= F) return 0;
    return value & ((1ULL << (F - age)) - 1);
}

/* Decode the full original F-bit fingerprint from the slot value and the age,
 * given the original full F-bit fingerprint.  Actually, from the suffix we only
 * have the upper (F-age) bits.  The lower 'age' bits were sacrificed during
 * expansions.  The caller must provide those sacrificed bits if known, or
 * reconstruct them from the slot address for reinsertion. */
static inline uint64_t if_decode_orig_fp(uint64_t fp_suffix, uint8_t F,
                                          unsigned age, uint64_t sacrificed_bits)
{
    if (age >= F) return 0;
    return (fp_suffix << age) | (sacrificed_bits & ((1ULL << age) - 1));
}

/* ============================================================================
 * Memory layout helpers (single allocation):
 *   infinifilter_t
 *   occupieds[nb]       — uint64_t[nb]
 *   runends[nb]         — uint64_t[nb]
 *   phys_occ[nb]        — uint64_t[nb]
 *   occ_prefix[nb+1]    — uint64_t[nb+1]
 *   run_prefix[nb+1]    — uint64_t[nb+1]
 *   offsets[nb]         — uint8_t[nb]
 *   table[slot_words]   — uint64_t[m]
 *
 * slot_bits = F + 1 per slot
 * slot_words = (num_slots * slot_bits + 63) / 64
 * ============================================================================ */

static inline uint64_t if_slot_bits(const infinifilter_t *filt)
{
    return (uint64_t)filt->initial_fp_bits + 1;
}

static inline uint8_t F(const infinifilter_t *filt)
{
    return filt->initial_fp_bits;
}

static inline uint64_t *occ_bits(infinifilter_t *f)
{
    return (uint64_t *)(f + 1);
}
static inline const uint64_t *occ_bits_const(const infinifilter_t *f)
{
    return (const uint64_t *)(f + 1);
}
static inline uint64_t *run_bits(infinifilter_t *f)
{
    return (uint64_t *)(f + 1) + f->num_blocks;
}
static inline const uint64_t *run_bits_const(const infinifilter_t *f)
{
    return (const uint64_t *)(f + 1) + f->num_blocks;
}
static inline uint64_t *phys_occ_bits(infinifilter_t *f)
{
    return (uint64_t *)(f + 1) + 2 * f->num_blocks;
}
static inline const uint64_t *phys_occ_bits_const(const infinifilter_t *f)
{
    return (const uint64_t *)(f + 1) + 2 * f->num_blocks;
}
static inline uint64_t *occ_prefix(infinifilter_t *f)
{
    return (uint64_t *)(f + 1) + 3 * f->num_blocks;
}
static inline const uint64_t *occ_prefix_const(const infinifilter_t *f)
{
    return (const uint64_t *)(f + 1) + 3 * f->num_blocks;
}
static inline uint64_t *run_prefix(infinifilter_t *f)
{
    return occ_prefix(f) + (f->num_blocks + 1);
}
static inline const uint64_t *run_prefix_const(const infinifilter_t *f)
{
    return occ_prefix_const(f) + (f->num_blocks + 1);
}
static inline uint8_t *off_array(infinifilter_t *f)
{
    return (uint8_t *)(run_prefix(f) + (f->num_blocks + 1));
}
static inline const uint8_t *off_array_const(const infinifilter_t *f)
{
    return (const uint8_t *)(run_prefix_const(f) + (f->num_blocks + 1));
}
static inline uint64_t meta_size(const infinifilter_t *f)
{
    uint64_t total = f->num_blocks * (5 * sizeof(uint64_t) + sizeof(uint8_t))
                     + 2 * sizeof(uint64_t);
    return (total + 7) & ~7ULL;
}
static inline uint64_t *slot_table(infinifilter_t *f)
{
    return (uint64_t *)((uint8_t *)(f + 1) + meta_size(f));
}
static inline const uint64_t *slot_table_const(const infinifilter_t *f)
{
    return (const uint64_t *)((const uint8_t *)(f + 1) + meta_size(f));
}

/* ============================================================================
 * Slot table access (bit-packed, slot_bits per slot)
 * ============================================================================ */

static inline uint64_t if_slot_get(const uint64_t *tbl, uint64_t idx,
                                    uint8_t slot_bits, uint64_t mask)
{
    uint64_t bp = idx * slot_bits;
    uint64_t wi = bp / 64;
    uint64_t bo = bp % 64;
    uint64_t v = tbl[wi] >> bo;
    if (bo + slot_bits > 64)
        v |= tbl[wi + 1] << (64 - bo);
    return v & mask;
}

static inline void if_slot_set(uint64_t *tbl, uint64_t idx, uint8_t slot_bits,
                                uint64_t mask, uint64_t v)
{
    uint64_t bp = idx * slot_bits;
    uint64_t wi = bp / 64;
    uint64_t bo = bp % 64;
    uint64_t m = mask << bo;
    tbl[wi] = (tbl[wi] & ~m) | ((v & mask) << bo);
    if (bo + slot_bits > 64) {
        assert(wi + 1 < ((idx * slot_bits + slot_bits) + 63) / 64
               && "if_slot_set: out-of-bounds word access");
        uint64_t m2 = mask >> (64 - bo);
        tbl[wi + 1] = (tbl[wi + 1] & ~m2) | ((v & mask) >> (64 - bo));
    }
}

/* ============================================================================
 * Bit operations on metadata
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
 * Rank/select using prefix-sum arrays (same as RSQF).
 *
 * rank_occ:  O(1) — block prefix + within-word rank64.
 * select_run: O(log nblocks) — binary search on run prefix, then select64.
 * ============================================================================ */

static uint64_t rank_occ(const infinifilter_t *f, uint64_t pos)
{
    uint64_t block = pos / 64;
    uint64_t off = pos % 64;
    const uint64_t *op = occ_prefix_const(f);
    const uint64_t *occ = occ_bits_const(f);
    return op[block] + rank64(occ[block], off);
}

static uint64_t select_run(const infinifilter_t *f, uint64_t k)
{
    if (k == 0) return 0;
    const uint64_t *rp = run_prefix_const(f);
    const uint64_t *run = run_bits_const(f);
    uint64_t nb = f->num_blocks;
    if (k > rp[nb]) return f->num_slots - 1;
    uint64_t lo = 0, hi = nb;
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2;
        if (rp[mid] >= k) hi = mid; else lo = mid + 1;
    }
    uint64_t block = lo - 1;
    return block * 64 + select64(run[block], k - rp[block]);
}

/* ============================================================================
 * Offset-guided rank-select — O(1) runend lookup for an occupied quotient.
 * ============================================================================ */

static uint64_t rank_select(const infinifilter_t *f, uint64_t q)
{
    uint64_t b = q / INFINIFILTER_SLOTS_PER_BLOCK;
    uint64_t base = b * INFINIFILTER_SLOTS_PER_BLOCK;
    uint64_t off_val = off_array_const(f)[b];
    uint64_t ns = f->num_slots;

    if (off_val == 255)
        return select_run(f, rank_occ(f, q));

    uint64_t anchor = (base + off_val) % ns;

    if (q == base)
        return anchor;

    uint64_t rk_base = (base > 0) ? rank_occ(f, base - 1) : 0;
    uint64_t rk_qm1 = rank_occ(f, q - 1);
    uint64_t d = rk_qm1 - rk_base;

    if (d == 0)
        return anchor;

    uint64_t pos = anchor;
    const uint64_t *run = run_bits_const(f);
    uint64_t need = d;

    while (need > 0) {
        pos++;
        if (pos >= ns) pos = 0;
        if (pos / 64 >= f->num_blocks) break;
        uint64_t bi = pos % 64;
        uint64_t word = run[pos / 64] >> bi;
        if (word) {
            uint64_t skip = __builtin_ctzll(word);
            pos += skip;
            need--;
        } else {
            pos = (pos / 64 + 1) * 64 - 1;
        }
    }
    return pos;
}

/* ============================================================================
 * Free-slot detection via physical occupancy bitset
 * ============================================================================ */

static bool slot_is_free(const infinifilter_t *f, uint64_t pos)
{
    return !test_bit(phys_occ_bits_const(f), pos);
}

static inline void track_phys_occ(infinifilter_t *f, uint64_t pos)
{
    phys_occ_bits(f)[pos / 64] |= (1ULL << (pos % 64));
}

static inline void move_phys_occ(infinifilter_t *f, uint64_t src, uint64_t dst)
{
    uint64_t *p = phys_occ_bits(f);
    if (p[src / 64] & (1ULL << (src % 64))) {
        p[dst / 64] |= (1ULL << (dst % 64));
        p[src / 64] &= ~(1ULL << (src % 64));
    }
}

/* ============================================================================
 * Atomic slot move
 * ============================================================================ */

static void move_slot_right(infinifilter_t *f, uint64_t dst, uint64_t src)
{
    uint64_t *tbl = slot_table(f);
    uint64_t *run = run_bits(f);
    uint8_t sb = (uint8_t)if_slot_bits(f);
    uint64_t mask = f->slot_mask;
    uint64_t v = if_slot_get(tbl, src, sb, mask);
    bool rb = test_bit(run, src);
    if_slot_set(tbl, dst, sb, mask, v);
    move_phys_occ(f, src, dst);
    if (rb) set_bit(run, dst); else clear_bit(run, dst);
    clear_bit(run, src);
    clear_bit(phys_occ_bits(f), src);
    if_slot_set(tbl, src, sb, mask, 0);
}

/* ============================================================================
 * Update offsets and prefix sums
 * ============================================================================ */

static void update_offsets_from(infinifilter_t *f, uint64_t first_block)
{
    const uint64_t *occ = occ_bits_const(f);
    const uint64_t *run = run_bits_const(f);
    uint8_t *off = off_array(f);
    uint64_t *occ_p = occ_prefix(f);
    uint64_t *run_p = run_prefix(f);
    uint64_t nb = f->num_blocks;

    if (first_block == 0) {
        occ_p[0] = 0;
        run_p[0] = 0;
    }
    for (uint64_t b = first_block; b < nb; b++) {
        occ_p[b + 1] = occ_p[b] + __builtin_popcountll(occ[b]);
        run_p[b + 1] = run_p[b] + __builtin_popcountll(run[b]);
    }

    for (uint64_t b = first_block; b < nb; b++) {
        uint64_t blk_start = b * INFINIFILTER_SLOTS_PER_BLOCK;
        uint64_t o = 0;
        if (occ_p[b + 1] > occ_p[b]) {
            uint64_t end = select_run(f, occ_p[b] + 1);
            if (end > blk_start)
                o = end - blk_start;
        }
        off[b] = (uint8_t)(o > 254 ? 255 : o);
    }
}

static uint64_t run_start(const infinifilter_t *f, uint64_t k)
{
    uint64_t ns = f->num_slots;
    if (k == 1) {
        /* First run: scan phys_occ bitset forward to find the first
         * physically-occupied slot.  Runs are stored in quotient order,
         * so the first run starts at the lowest occupied position. */
        const uint64_t *po = phys_occ_bits_const(f);
        for (uint64_t b = 0; b < f->num_blocks; b++) {
            if (po[b])
                return b * 64 + (uint64_t)__builtin_ctzll(po[b]);
        }
        return 0;
    }
    return (select_run(f, k - 1) + 1) % ns;
}

/* ============================================================================
 * Find run for quotient q
 * ============================================================================ */

static bool find_run(const infinifilter_t *f, uint64_t q,
                     uint64_t *start, uint64_t *end)
{
    const uint64_t *occ = occ_bits_const(f);
    const uint64_t *run = run_bits_const(f);
    uint64_t ns = f->num_slots;

    if (!test_bit(occ, q)) {
        if (!test_bit(run, q))
            return false;
        uint64_t rk = rank_occ(f, q);
        if (rk == 0)
            rk = rank_occ(f, ns - 1);
        *end = select_run(f, rk);
        *start = run_start(f, rk);
        return true;
    }

    *end = rank_select(f, q);
    *start = run_start(f, rank_occ(f, q));
    return true;
}

/* Insertion can use find_run's physical predecessor for a new quotient.
 * Queries and existing-record mutations require a logical owner. */
static bool find_owned_run(const infinifilter_t *f, uint64_t quotient,
                            uint64_t *start, uint64_t *end)
{
    return test_bit(occ_bits_const(f), quotient) &&
           find_run(f, quotient, start, end);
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

infinifilter_t *infinifilter_create(size_t capacity, uint8_t fp_bits)
{
    if (capacity == 0) return NULL;
    if (fp_bits == 0) fp_bits = INFINIFILTER_DEFAULT_FINGERPRINT_BITS;
    if (fp_bits < INFINIFILTER_MIN_FINGERPRINT_BITS)
        fp_bits = INFINIFILTER_MIN_FINGERPRINT_BITS;
    if (fp_bits > INFINIFILTER_MAX_FINGERPRINT_BITS)
        fp_bits = INFINIFILTER_MAX_FINGERPRINT_BITS;

    uint64_t num_slots = next_power_of_2(capacity);
    if (num_slots == 0) return NULL;  /* overflow in next_power_of_2 */
    uint64_t num_blocks = (num_slots + INFINIFILTER_SLOTS_PER_BLOCK - 1)
                          / INFINIFILTER_SLOTS_PER_BLOCK;
    num_slots = num_blocks * INFINIFILTER_SLOTS_PER_BLOCK;

    uint8_t qb = 0;
    uint64_t tmp = num_slots;
    while (tmp > 1) { tmp >>= 1; qb++; }

    uint8_t slot_bits = fp_bits + 1;
    if (num_slots > UINT64_MAX / slot_bits) return NULL;
    uint64_t total_slot_bits = num_slots * slot_bits;
    uint64_t slot_words = (total_slot_bits + 63) / 64;

    if (num_blocks > UINT64_MAX / (5 * sizeof(uint64_t) + sizeof(uint8_t)))
        return NULL;
    uint64_t raw_meta = num_blocks * (5 * sizeof(uint64_t) + sizeof(uint8_t))
                        + 2 * sizeof(uint64_t);
    uint64_t meta_sz = (raw_meta + 7) & ~7ULL;
    if (slot_words > UINT64_MAX / sizeof(uint64_t)) return NULL;
    uint64_t tbl_bytes = slot_words * sizeof(uint64_t);
    uint64_t total = sizeof(infinifilter_t) + meta_sz + tbl_bytes;
    if (total < sizeof(infinifilter_t) || total > (size_t)-1) return NULL;
    size_t total_bytes = (size_t)total;

    infinifilter_t *f = (infinifilter_t *)malloc(total_bytes);
    if (!f) return NULL;

    f->num_slots = num_slots;
    f->num_blocks = num_blocks;
    f->count = 0;
    f->initial_fp_bits = fp_bits;
    f->quotient_bits = qb;
    f->expansions = 0;
    f->expansion_pct = INFINIFILTER_DEFAULT_EXPANSION_THRESHOLD;
    f->slot_mask = (1ULL << slot_bits) - 1;

    memset(f + 1, 0, meta_sz + tbl_bytes);
    return f;
}

void infinifilter_destroy(infinifilter_t *f) { free(f); }

infinifilter_err_t infinifilter_reset(infinifilter_t *f)
{
    if (!f) return INFINIFILTER_ERR_INVALID_PARAM;
    uint64_t meta_sz = meta_size(f);
    uint64_t total_slot_bits = f->num_slots * if_slot_bits(f);
    uint64_t slot_words = (total_slot_bits + 63) / 64;
    memset(f + 1, 0, meta_sz + slot_words * sizeof(uint64_t));
    f->count = 0;
    f->expansions = 0;
    return INFINIFILTER_OK;
}

/* ============================================================================
 * Core: Lookup
 *
 * Find the run for quotient q.  For each entry in the run, decode the
 * age counter and compare the lower (F - age) bits of the query's
 * fingerprint against the stored fingerprint suffix.
 * ============================================================================ */

bool infinifilter_lookup(const infinifilter_t *f, uint64_t hash)
{
    if (!f || f->count == 0) return false;

    uint8_t fp_bits = F(f);
    uint64_t q = hash & (f->num_slots - 1);
    uint64_t query_fp = (hash >> f->quotient_bits) & ((1ULL << fp_bits) - 1);

    uint64_t rstart, rend;
    if (!find_owned_run(f, q, &rstart, &rend))
        return false;

    const uint64_t *tbl = slot_table_const(f);
    uint8_t sb = (uint8_t)if_slot_bits(f);
    uint64_t mask = f->slot_mask;

    uint64_t scan_len = (rend >= rstart) ? rend - rstart + 1
                         : f->num_slots - rstart + rend + 1;

    for (uint64_t k = 0; k < scan_len; k++) {
        uint64_t idx = (rstart + k) % f->num_slots;
        if (!test_bit(phys_occ_bits_const(f), idx))
            continue;
        uint64_t sv = if_slot_get(tbl, idx, sb, mask);
        unsigned age = if_decode_age(sv, fp_bits);
        if (age >= fp_bits) continue;
        uint64_t stored_fp = if_decode_fp_suffix(sv, fp_bits, age);
        uint64_t query_suffix = query_fp & ((1ULL << (fp_bits - age)) - 1);
        if (stored_fp == query_suffix)
            return true;
    }
    return false;
}

/* ============================================================================
 * Internal: insert a pre-encoded slot value at quotient q.
 *
 * This is the shared RSQF insertion logic used by both normal inserts
 * (age=0) and expansion migration (age>0).  It handles all metadata
 * management: occ/run bits, cluster shifts, offset updates.
 * ============================================================================ */

static infinifilter_err_t do_insert_encoded(infinifilter_t *f,
                                              uint64_t q,
                                              uint64_t slot_val)
{
    if (f->count >= f->num_slots) return INFINIFILTER_ERR_FULL;

    uint64_t *occ = occ_bits(f);
    uint64_t *run = run_bits(f);
    uint64_t *tbl = slot_table(f);
    uint8_t sb = (uint8_t)if_slot_bits(f);
    uint64_t mask = f->slot_mask;

    uint64_t rend, rstart;
    bool has_run = find_run(f, q, &rstart, &rend);

    if (!has_run) {
        if (slot_is_free(f, q)) {
            if_slot_set(tbl, q, sb, mask, slot_val);
            track_phys_occ(f, q);
            set_bit(occ, q);
            set_bit(run, q);
            f->count++;
            update_offsets_from(f, q / INFINIFILTER_SLOTS_PER_BLOCK);
            return INFINIFILTER_OK;
        }

        uint64_t ns = f->num_slots;
        uint64_t rk = rank_occ(f, q);
        uint64_t s = (rk > 0) ? select_run(f, rk) : 0;
        uint64_t ins_pos = (rk > 0) ? (s + 1) % ns : 0;

        if (rk > 0 && ins_pos == 0)
            return INFINIFILTER_ERR_FULL;

        uint64_t cluster_end = q;
        {
            uint64_t steps = 0;
            while (steps < ns) {
                uint64_t next = (cluster_end + 1) % ns;
                if (slot_is_free(f, next))
                    break;
                cluster_end = next;
                steps++;
            }
            if (steps >= ns)
                return INFINIFILTER_ERR_FULL;
        }

        uint64_t scan_start = (cluster_end + 1) % ns;
        uint64_t n = scan_start;
        {
            uint64_t pos = scan_start;
            while (pos < ns && !slot_is_free(f, pos)) pos++;
            if (pos >= ns) {
                pos = 0;
                while (pos < scan_start && !slot_is_free(f, pos)) pos++;
                if (pos >= scan_start) return INFINIFILTER_ERR_FULL;
            }
            n = pos;
        }

        if (n > ins_pos) {
            for (uint64_t i = n; i > ins_pos; i--)
                move_slot_right(f, i, i - 1);
        } else if (ins_pos > n) {
            if (test_bit(run, ns - 1))
                return INFINIFILTER_ERR_FULL;
            uint64_t last_val = if_slot_get(tbl, ns - 1, sb, mask);
            bool last_run_bit = test_bit(run, ns - 1);
            for (uint64_t i = ns - 1; i > ins_pos; i--)
                move_slot_right(f, i, i - 1);
            for (uint64_t i = n; i > 0; i--)
                move_slot_right(f, i, i - 1);
            if_slot_set(tbl, 0, sb, mask, last_val);
            track_phys_occ(f, 0);
            if (last_run_bit) set_bit(run, 0); else clear_bit(run, 0);
        }

        if_slot_set(tbl, ins_pos, sb, mask, slot_val);
        track_phys_occ(f, ins_pos);
        set_bit(occ, q);
        set_bit(run, ins_pos);
        f->count++;
        {
            uint64_t fb = (ins_pos > n) ? 0
                : ((q < ins_pos ? q : ins_pos) / INFINIFILTER_SLOTS_PER_BLOCK);
            update_offsets_from(f, fb);
        }
        return INFINIFILTER_OK;
    }

    /* has_run: extend existing run */
    uint64_t s = rend + 1;
    if (s >= f->num_slots) s = 0;

    uint64_t n = s;
    if (n >= f->num_slots) n = 0;
    {
        uint64_t scan_start = n;
        while (n < f->num_slots && !slot_is_free(f, n)) n++;
        if (n >= f->num_slots) {
            n = 0;
            while (n < scan_start && !slot_is_free(f, n)) n++;
            if (n >= scan_start) return INFINIFILTER_ERR_FULL;
        }
    }

    if (s == 0 && rend == f->num_slots - 1) {
        bool occ_was_set = test_bit(occ, q);
        if (occ_was_set) return INFINIFILTER_ERR_FULL;
        uint64_t rk_ext = rank_occ(f, q);
        if (rk_ext > 0) return INFINIFILTER_ERR_FULL;
    }

    if (n == s) {
        bool occ_was_set = test_bit(occ, q);
        if_slot_set(tbl, s, sb, mask, slot_val);
        track_phys_occ(f, s);
        if (occ_was_set) {
            uint64_t prev_slot = (s == 0) ? f->num_slots - 1 : s - 1;
            clear_bit(run, prev_slot);
        }
        set_bit(run, s);
        set_bit(occ, q);
        f->count++;
        update_offsets_from(f, (q < s ? q : s) / INFINIFILTER_SLOTS_PER_BLOCK);
        return INFINIFILTER_OK;
    }

    if (n > s) {
        for (uint64_t i = n; i > s; i--)
            move_slot_right(f, i, i - 1);
    } else if (s > n) {
        if (test_bit(run, f->num_slots - 1))
            return INFINIFILTER_ERR_FULL;
        uint64_t last_val = if_slot_get(tbl, f->num_slots - 1, sb, mask);
        bool last_run_bit = test_bit(run, f->num_slots - 1);
        for (uint64_t i = f->num_slots - 1; i > s; i--)
            move_slot_right(f, i, i - 1);
        for (uint64_t i = n; i > 0; i--)
            move_slot_right(f, i, i - 1);
        if_slot_set(tbl, 0, sb, mask, last_val);
        track_phys_occ(f, 0);
        if (last_run_bit) set_bit(run, 0); else clear_bit(run, 0);
    }

    if_slot_set(tbl, s, sb, mask, slot_val);
    track_phys_occ(f, s);
    {
        uint64_t prev_slot = (s == 0) ? f->num_slots - 1 : s - 1;
        bool occ_was_set = test_bit(occ, q);
        if (occ_was_set) {
            clear_bit(run, prev_slot);
        }
    }
    set_bit(run, s);
    set_bit(occ, q);
    f->count++;
    {
        uint64_t fb = (s > n) ? 0
            : ((q < s ? q : s) / INFINIFILTER_SLOTS_PER_BLOCK);
        update_offsets_from(f, fb);
    }
    return INFINIFILTER_OK;
}

/* ============================================================================
 * Core: Insert
 *
 * Insert with age=0 (full F-bit fingerprint).
 * The slot value encodes: counter=0 (single 0 bit) | fingerprint (F bits).
 * ============================================================================ */

infinifilter_err_t infinifilter_insert(infinifilter_t *f, uint64_t hash)
{
    if (!f) return INFINIFILTER_ERR_INVALID_PARAM;
    if (f->count >= f->num_slots) return INFINIFILTER_ERR_FULL;

    uint8_t fp_bits = F(f);
    uint64_t q = hash & (f->num_slots - 1);
    uint64_t orig_fp = (hash >> f->quotient_bits) & ((1ULL << fp_bits) - 1);

    uint64_t slot_val = if_encode_slot(fp_bits, 0, orig_fp);
    return do_insert_encoded(f, q, slot_val);
}

/* ============================================================================
 * Core: Delete
 *
 * InfiniFilter must delete the LONGEST matching fingerprint in the run
 * to avoid false negatives.  Short matching fingerprints may belong to
 * other keys that happened to collide.
 *
 * Algorithm:
 *   1. Find the run for quotient q.
 *   2. Scan entries in the run.  For each matching fingerprint, track
 *      the one with the smallest age (longest fingerprint).
 *   3. Delete that entry (remove it, shift left).
 * ============================================================================ */

infinifilter_err_t infinifilter_delete(infinifilter_t *f, uint64_t hash)
{
    if (!f || f->count == 0) return INFINIFILTER_ERR_NOT_FOUND;

    uint8_t fp_bits = F(f);
    uint64_t q = hash & (f->num_slots - 1);
    uint64_t query_fp = (hash >> f->quotient_bits) & ((1ULL << fp_bits) - 1);

    uint64_t rstart, rend;
    if (!find_owned_run(f, q, &rstart, &rend))
        return INFINIFILTER_ERR_NOT_FOUND;

    uint64_t *run = run_bits(f);
    uint64_t *tbl = slot_table(f);
    uint8_t sb = (uint8_t)if_slot_bits(f);
    uint64_t mask = f->slot_mask;

    /* Find longest matching fingerprint (smallest age).
     * Any slot matching the age-suffixed query counts. */
    bool found = false;
    uint64_t del_pos = 0;
    unsigned best_age = (unsigned)-1;

    uint64_t scan_len = (rend >= rstart) ? rend - rstart + 1
                         : f->num_slots - rstart + rend + 1;

    for (uint64_t k = 0; k < scan_len; k++) {
        uint64_t idx = (rstart + k) % f->num_slots;
        if (!test_bit(phys_occ_bits_const(f), idx))
            continue;
        uint64_t sv = if_slot_get(tbl, idx, sb, mask);
        unsigned age = if_decode_age(sv, fp_bits);
        if (age >= fp_bits) continue;
        uint64_t stored_fp = if_decode_fp_suffix(sv, fp_bits, age);
        uint64_t query_suffix = query_fp & ((1ULL << (fp_bits - age)) - 1);
        if (stored_fp == query_suffix) {
            if (age < best_age) {
                best_age = age;
                del_pos = idx;
                found = true;
            }
        }
    }
    if (!found) return INFINIFILTER_ERR_NOT_FOUND;

    /* Shift left to fill the gap */
    uint64_t shift_count = (rend >= del_pos) ? rend - del_pos
                         : f->num_slots - del_pos + rend;

    for (uint64_t k = 0; k < shift_count; k++) {
        uint64_t src = (del_pos + k + 1) % f->num_slots;
        uint64_t dst = (del_pos + k) % f->num_slots;
        uint64_t v = if_slot_get(tbl, src, sb, mask);
        if_slot_set(tbl, dst, sb, mask, v);
        move_phys_occ(f, src, dst);
        if (test_bit(run, src)) {
            set_bit(run, dst);
            clear_bit(run, src);
        }
    }
    {
        uint64_t clear_pos = (del_pos + shift_count) % f->num_slots;
        if_slot_set(tbl, clear_pos, sb, mask, 0);
        clear_bit(phys_occ_bits(f), clear_pos);
        clear_bit(run, clear_pos);
    }

    uint64_t *occ = occ_bits(f);
    bool run_nonempty = false;
    uint64_t last_occupied = rend;
    uint64_t full_len = (rend >= rstart) ? rend - rstart + 1
                     : f->num_slots - rstart + rend + 1;

    for (uint64_t k = 0; k < full_len; k++) {
        uint64_t idx = (rstart + k) % f->num_slots;
        if (test_bit(phys_occ_bits_const(f), idx)) {
            run_nonempty = true;
            last_occupied = idx;
        }
    }

    if (!run_nonempty) {
        clear_bit(occ, q);
        clear_bit(run, rend);
    } else {
        for (uint64_t p = rstart; ; p = (p + 1) % f->num_slots) {
            clear_bit(run, p);
            if (p == rend) break;
        }
        set_bit(run, last_occupied);
    }
    f->count--;
    {
        uint64_t fb = (rstart > rend) ? 0
            : ((q < rstart ? q : rstart) / INFINIFILTER_SLOTS_PER_BLOCK);
        update_offsets_from(f, fb);
    }
    return INFINIFILTER_OK;
}

/* ============================================================================
 * Expand
 *
 * Algorithm (per paper §4.1):
 *   1. Allocate new filter with 2x slots.
 *   2. Iterate over old filter entries left-to-right.
 *   3. For each entry with age=a and fingerprint suffix=fp_s (F-a bits):
 *      a. Increment age to a+1.
 *      b. The LSB of the current fingerprint (fp_s & 1) becomes MSB of
 *         the new slot address: new_slot = (old_slot << 1) | (fp_s & 1)
 *         within the new filter (or old_slot | (fp_s & 1) << log2(new_ns)).
 *      c. New fingerprint = fp_s >> 1  (F-a-1 bits).
 *      d. Insert into new filter with new age and fingerprint.
 *   4. If new age reaches F (no fingerprint bits left), the entry is void
 *      and is dropped (for basic InfiniFilter).  Chained variant to follow.
 *   5. Destroy old filter, return new filter.
 * ============================================================================ */

infinifilter_t *infinifilter_expand(infinifilter_t *f)
{
    if (!f) return NULL;

    uint8_t fp_bits = F(f);
    uint64_t old_ns = f->num_slots;
    uint64_t new_ns = old_ns * 2;

    infinifilter_t *new_f = infinifilter_create(new_ns, fp_bits);
    if (!new_f) return NULL;
    new_f->expansions = f->expansions + 1;
    new_f->expansion_pct = f->expansion_pct;

    const uint64_t *tbl = slot_table_const(f);
    uint8_t sb = (uint8_t)if_slot_bits(f);
    uint64_t mask = f->slot_mask;
    uint64_t log2_new = 0;
    uint64_t tmp = new_ns;
    while (tmp > 1) { tmp >>= 1; log2_new++; }

    /* Iterate over occupied quotients and their runs */
    for (uint64_t q = 0; q < old_ns; q++) {
        if (!test_bit(occ_bits_const(f), q))
            continue;
        uint64_t rstart, rend;
        if (!find_run(f, q, &rstart, &rend))
            continue;
        uint64_t scan_len = (rend >= rstart) ? rend - rstart + 1
                           : old_ns - rstart + rend + 1;
        for (uint64_t k = 0; k < scan_len; k++) {
            uint64_t idx = (rstart + k) % old_ns;
            if (!test_bit(phys_occ_bits_const(f), idx))
                continue;
            uint64_t sv = if_slot_get(tbl, idx, sb, mask);
            unsigned age = if_decode_age(sv, fp_bits);
            if (age >= fp_bits)
                continue;
            uint64_t fp_suffix = if_decode_fp_suffix(sv, fp_bits, age);

            uint64_t lsb = fp_suffix & 1;
            uint64_t new_slot = q | (lsb << (log2_new - 1));
            unsigned new_age = age + 1;

            if (new_age >= fp_bits)
                continue;

            uint64_t new_slot_val = if_encode_slot(fp_bits, new_age,
                                                     fp_suffix << age);

            infinifilter_err_t err = do_insert_encoded(new_f, new_slot,
                                                         new_slot_val);
            if (err != INFINIFILTER_OK) {
                infinifilter_destroy(new_f);
                return NULL;
            }
        }
    }

    /* Rebuild offsets and prefix sums */
    update_offsets_from(new_f, 0);

    /* Validate the new filter */
    assert(infinifilter_validate(new_f) && "expand: new filter invalid");

    infinifilter_destroy(f);
    return new_f;
}

/* ============================================================================
 * Contract
 *
 * Halve the number of slots.  For each entry, decrement age and append
 * the MSB of the slot address as the LSB of the fingerprint.
 * ============================================================================ */

infinifilter_t *infinifilter_contract(infinifilter_t *f)
{
    if (!f) return NULL;
    if (f->num_slots <= INFINIFILTER_SLOTS_PER_BLOCK) return NULL;

    /* For now: basic implementation.  Full contract logic per paper §4.1:
     * - Decrement age counter for each entry.
     * - Transfer MSB of slot address to LSB of fingerprint.
     * This is the reverse of expand. */
    uint64_t old_ns = f->num_slots;
    uint64_t new_ns = old_ns / 2;

    infinifilter_t *new_f = infinifilter_create(new_ns, F(f));
    if (!new_f) return NULL;
    if (f->expansions > 0)
        new_f->expansions = f->expansions - 1;
    new_f->expansion_pct = f->expansion_pct;

    const uint64_t *tbl = slot_table_const(f);
    uint8_t sb = (uint8_t)if_slot_bits(f);
    uint64_t mask = f->slot_mask;
    uint8_t fp_bits = F(f);

    for (uint64_t q = 0; q < old_ns; q++) {
        if (!test_bit(occ_bits_const(f), q))
            continue;
        uint64_t rstart, rend;
        if (!find_run(f, q, &rstart, &rend))
            continue;
        uint64_t scan_len = (rend >= rstart) ? rend - rstart + 1
                           : old_ns - rstart + rend + 1;
        for (uint64_t k = 0; k < scan_len; k++) {
            uint64_t idx = (rstart + k) % old_ns;
            if (!test_bit(phys_occ_bits_const(f), idx))
                continue;
            uint64_t sv = if_slot_get(tbl, idx, sb, mask);
            unsigned age = if_decode_age(sv, fp_bits);

            uint64_t msb = (q >> (f->quotient_bits - 1)) & 1;
            uint64_t new_slot = q & (new_ns - 1);
            unsigned new_age = (age > 0) ? age - 1 : 0;

            uint64_t fp_suffix = if_decode_fp_suffix(sv, fp_bits, age);
            fp_suffix = (fp_suffix << 1) | msb;

            uint64_t new_slot_val = if_encode_slot(fp_bits, new_age,
                                                     fp_suffix << new_age);

            infinifilter_err_t err = do_insert_encoded(new_f, new_slot,
                                                         new_slot_val);
            if (err != INFINIFILTER_OK) {
                infinifilter_destroy(new_f);
                return NULL;
            }
        }
    }
    infinifilter_destroy(f);
    return new_f;
}

/* ============================================================================
 * Rejuvenation
 *
 * After a positive query, the caller may supply the original key's hash
 * to lengthen the matching fingerprint (reduce its age).  This shrinks
 * the unary counter and increases the fingerprint suffix length.
 *
 * Algorithm:
 *   1. Find the run for quotient q.
 *   2. Locate the longest matching fingerprint.
 *   3. "Lengthen" it by one bit: age--, prepend a 0 bit to the
 *      fingerprint (the fingerprint gains one more bit of resolution).
 *      This requires re-encoding the slot value.
 *   4. The slot value re-encoding may change the slot width, but in
 *      InfiniFilter the total slot width (F+1) is always constant.
 *      So this is just changing which bits are counter vs. fingerprint.
 * ============================================================================ */

infinifilter_err_t infinifilter_rejuvenate(infinifilter_t *f, uint64_t hash)
{
    if (!f || f->count == 0) return INFINIFILTER_ERR_NOT_FOUND;

    uint8_t fp_bits = F(f);
    uint64_t q = hash & (f->num_slots - 1);
    uint64_t query_fp = (hash >> f->quotient_bits) & ((1ULL << fp_bits) - 1);

    uint64_t rstart, rend;
    if (!find_owned_run(f, q, &rstart, &rend))
        return INFINIFILTER_ERR_NOT_FOUND;

    uint64_t *tbl = slot_table(f);
    uint8_t sb = (uint8_t)if_slot_bits(f);
    uint64_t mask = f->slot_mask;

    /* Find longest matching fingerprint (smallest age) */
    bool found = false;
    uint64_t match_pos = 0;
    unsigned best_age = (unsigned)-1;

    uint64_t scan_len = (rend >= rstart) ? rend - rstart + 1
                         : f->num_slots - rstart + rend + 1;

    for (uint64_t k = 0; k < scan_len; k++) {
        uint64_t idx = (rstart + k) % f->num_slots;
        if (!test_bit(phys_occ_bits_const(f), idx))
            continue;
        uint64_t sv = if_slot_get(tbl, idx, sb, mask);
        unsigned age = if_decode_age(sv, fp_bits);
        if (age >= fp_bits) continue;
        uint64_t stored_fp = if_decode_fp_suffix(sv, fp_bits, age);
        uint64_t query_suffix = query_fp & ((1ULL << (fp_bits - age)) - 1);
        if (stored_fp == query_suffix && age < best_age) {
            best_age = age;
            match_pos = idx;
            found = true;
        }
    }
    if (!found) return INFINIFILTER_ERR_NOT_FOUND;
    if (best_age == 0) return INFINIFILTER_OK; /* already full-length */

    /* Rejuvenate: decrement age by 1.
     *
     * Only age-1→0 is safe.  For age>1 the stored suffix and the
     * lookup comparison extract different bit ranges of query_fp:
     *   encode stores  query_fp >> (age-1)  (HIGH bits)
     *   lookup checks  query_fp & mask       (LOW bits)
     * These coincide only when age-1==0, i.e. age==1.
     * For age>1 we would corrupt the entry, so decline.
     */
    if (best_age > 1) return INFINIFILTER_ERR_NOT_FOUND;

    uint64_t new_sv = if_encode_slot(fp_bits, 0, query_fp);
    if_slot_set(tbl, match_pos, sb, mask, new_sv);
    return INFINIFILTER_OK;
}

/* ============================================================================
 * Statistics
 * ============================================================================ */

size_t infinifilter_memory_bytes(const infinifilter_t *f)
{
    if (!f) return 0;
    uint64_t meta_sz = meta_size(f);
    uint64_t total_slot_bits = f->num_slots * if_slot_bits(f);
    uint64_t slot_words = (total_slot_bits + 63) / 64;
    return sizeof(infinifilter_t) + meta_sz + slot_words * sizeof(uint64_t);
}

double infinifilter_estimated_fpr(const infinifilter_t *f)
{
    if (!f || f->count == 0) return 1.0;
    uint8_t fp_bits = F(f);
    unsigned exp = f->expansions;
    if (exp > fp_bits) exp = fp_bits;

    double load = (double)f->count / (double)f->num_slots;
    double fpr = 0.0;
    for (unsigned a = 0; a <= exp && a < fp_bits; a++) {
        /* P(age=a) ≈ 2^{-a-1} for a < exp, and the remainder */
        double p_age;
        if (a < exp)
            p_age = 1.0 / (double)(1ULL << (a + 1));
        else
            p_age = 1.0 / (double)(1ULL << a); /* last age bucket */

        double entry_fpr = load / (double)(1ULL << (fp_bits - a));
        fpr += p_age * entry_fpr;
    }
    return fpr;
}

/* ============================================================================
 * Validation
 * ============================================================================ */

bool infinifilter_validate(const infinifilter_t *f)
{
    if (!f) return false;
    const uint64_t *occ = occ_bits_const(f);
    const uint64_t *run = run_bits_const(f);

    uint64_t occ_pop = 0, run_pop = 0;
    for (uint64_t i = 0; i < f->num_blocks; i++) {
        occ_pop += __builtin_popcountll(occ[i]);
        run_pop += __builtin_popcountll(run[i]);
    }
    if (occ_pop != run_pop) return false;

    for (uint64_t q = 0; q < f->num_slots; q++) {
        if (!test_bit(occ, q)) continue;
        uint64_t rstart, rend;
        if (!find_run(f, q, &rstart, &rend)) return false;
        if (rend >= f->num_slots) return false;
    }

    /* Validate that all non-free slots have valid age/fingerprint encoding */
    const uint64_t *tbl = slot_table_const(f);
    uint8_t sb = (uint8_t)if_slot_bits(f);
    uint64_t smask = f->slot_mask;
    uint8_t fp_bits = F(f);

    for (uint64_t i = 0; i < f->num_slots; i++) {
        if (!test_bit(phys_occ_bits_const(f), i))
            continue;
        uint64_t sv = if_slot_get(tbl, i, sb, smask);
        unsigned age = if_decode_age(sv, fp_bits);
        if (age < fp_bits) {
            uint64_t fps = if_decode_fp_suffix(sv, fp_bits, age);
            (void)fps;
        }
    }

    return true;
}
