/**
 * cqf_filter.c - Counting Quotient Filter implementation
 *
 * Builds on the RSQF structure (occupieds + runends + offsets metadata)
 * and adds variable-sized counters embedded in runs.
 *
 * Counter encoding (Table 3, Pandey et al. SIGMOD 2017):
 *   C=1:         x                  (just the remainder)
 *   C=2:         x, x               (two copies)
 *   C>2 (x>0):   x, 0, c_a..c_0, x (base 2^r-2 encoding of C-3)
 *   C=3 (x=0):   0, 0, 0
 *   C>3 (x=0):   0, c_a..c_0, 0, 0 (base 2^r-1 encoding of C-4)
 *
 * Within a run, remainders are stored in strictly increasing order.
 * Any value that breaks the increasing pattern is part of a counter.
 */

#include "draugr/cqf_filter.h"

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <assert.h>

/* ============================================================================
 * Rank/select helpers (same as RSQF)
 * ============================================================================ */

static inline uint64_t rank64(uint64_t word, uint64_t pos)
{
    uint64_t mask = (pos < 63) ? ((1ULL << (pos + 1)) - 1) : ~0ULL;
    return __builtin_popcountll(word & mask);
}

static inline uint64_t select64(uint64_t word, uint64_t k)
{
    /* k=0 returns 64 as sentinel (no valid 0th bit). Callers check k>0 first. */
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
 * Memory layout helpers
 * ============================================================================ */

static inline uint64_t *occ_bits(cqf_filter_t *cf)
{
    return (uint64_t *)(cf + 1);
}

static inline const uint64_t *occ_bits_const(const cqf_filter_t *cf)
{
    return (const uint64_t *)(cf + 1);
}

static inline uint64_t *run_bits(cqf_filter_t *cf)
{
    return (uint64_t *)(cf + 1) + cf->num_blocks;
}

static inline const uint64_t *run_bits_const(const cqf_filter_t *cf)
{
    return (const uint64_t *)(cf + 1) + cf->num_blocks;
}

static inline uint64_t *phys_occ_bits(cqf_filter_t *cf)
{
    return (uint64_t *)(cf + 1) + 2 * cf->num_blocks;
}
static inline const uint64_t *phys_occ_bits_const(const cqf_filter_t *cf)
{
    return (const uint64_t *)(cf + 1) + 2 * cf->num_blocks;
}

static inline uint64_t *occ_prefix(cqf_filter_t *cf)
{
    return (uint64_t *)(cf + 1) + 3 * cf->num_blocks;
}
static inline const uint64_t *occ_prefix_const(const cqf_filter_t *cf)
{
    return (const uint64_t *)(cf + 1) + 3 * cf->num_blocks;
}
static inline uint64_t *run_prefix(cqf_filter_t *cf)
{
    return occ_prefix(cf) + (cf->num_blocks + 1);
}
static inline const uint64_t *run_prefix_const(const cqf_filter_t *cf)
{
    return occ_prefix_const(cf) + (cf->num_blocks + 1);
}
/* Per-block offset bytes. Allocated as part of the memory layout but never
 * read by any CQF operation (dead metadata). Kept for layout compatibility
 * with the RSQF structure. */
static inline uint8_t *off_array(cqf_filter_t *cf)
{
    return (uint8_t *)(run_prefix(cf) + (cf->num_blocks + 1));
}

static inline uint64_t meta_padded_size(const cqf_filter_t *cf)
{
    uint64_t total = cf->num_blocks * (5 * sizeof(uint64_t) + sizeof(uint8_t)) + 2 * sizeof(uint64_t);
    return (total + 7) & ~7ULL;
}

static inline uint64_t *rem_table(cqf_filter_t *cf)
{
    return (uint64_t *)((uint8_t *)(cf + 1) + meta_padded_size(cf));
}

static inline const uint64_t *rem_table_const(const cqf_filter_t *cf)
{
    return (const uint64_t *)((const uint8_t *)(cf + 1) + meta_padded_size(cf));
}

/* ============================================================================
 * Remainder table access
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
 * Free-slot detection via physical occupancy bitset.
 * phys_occ[pos] is maintained by track_phys_occ() after every rem_set,
 * and by move_phys_occ() during shift loops.
 * ============================================================================ */

/* O(1): check phys_occ. A slot is free when phys_occ=0.
 * rem=0 is a valid fingerprint so phys_occ is the only reliable empty marker. */
static bool slot_is_free(const cqf_filter_t *cf, uint64_t pos)
{
    return !test_bit(phys_occ_bits_const(cf), pos);
}

/* O(num_blocks): count occupied physical slots. */
static uint64_t phys_occ_count(const cqf_filter_t *cf)
{
    const uint64_t *pocc = phys_occ_bits_const(cf);
    uint64_t nb = cf->num_blocks;
    uint64_t c = 0;
    for (uint64_t b = 0; b < nb; b++)
        c += __builtin_popcountll(pocc[b]);
    return c;
}

/* Track physical occupancy: set phys_occ[pos] whenever data is written. */
static inline void track_phys_occ(cqf_filter_t *cf, uint64_t pos, uint64_t v)
{
    (void)v;
    uint64_t *p = phys_occ_bits(cf);
    p[pos / 64] |= (1ULL << (pos % 64));
}

/* Move phys_occ bit from src to dst during shifts. */
static inline void move_phys_occ(cqf_filter_t *cf, uint64_t src, uint64_t dst)
{
    uint64_t *p = phys_occ_bits(cf);
    if (p[src / 64] & (1ULL << (src % 64))) {
        p[dst / 64] |= (1ULL << (dst % 64));
        p[src / 64] &= ~(1ULL << (src % 64));
    }
}

/* Clear phys_occ bit for a range during deletion. */
static inline void clear_range_phys_occ(cqf_filter_t *cf, uint64_t start, uint64_t end)
{
    uint64_t *p = phys_occ_bits(cf);
    for (uint64_t i = start; i <= end; i++) {
        p[i / 64] &= ~(1ULL << (i % 64));
    }
}

/* ============================================================================
 * Fast rank/select using prefix-sum arrays.
 * rank_occ_fast: O(1) — block prefix + within-word rank64.
 * select_run_fast: O(log nb) — binary search on block prefix, then select64.
 * ============================================================================ */

static uint64_t rank_occ_fast(const cqf_filter_t *cf, uint64_t pos)
{
    uint64_t block = pos / 64;
    uint64_t off = pos % 64;
    const uint64_t *op = occ_prefix_const(cf);
    const uint64_t *occ = occ_bits_const(cf);
    return op[block] + rank64(occ[block], off);
}

static uint64_t select_run_fast(const cqf_filter_t *cf, uint64_t k)
{
    if (k == 0) return 0;
    const uint64_t *rp = run_prefix_const(cf);
    const uint64_t *run = run_bits_const(cf);
    uint64_t nb = cf->num_blocks;
    if (k > rp[nb]) return cf->num_slots - 1;
    uint64_t lo = 0, hi = nb;
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2;
        if (rp[mid] >= k) hi = mid; else lo = mid + 1;
    }
    uint64_t block = lo - 1;
    return block * 64 + select64(run[block], k - rp[block]);
}

/* Find the start of the rk-th run.
 * Runs are packed contiguously from slot 0, so the start of run rk
 * is one slot after the end of run rk-1.  O(log num_blocks). */
static uint64_t run_start_cqf(const cqf_filter_t *cf, uint64_t rk)
{
    if (rk <= 1) return 0;
    return (select_run_fast(cf, rk - 1) + 1) % cf->num_slots;
}

/* ============================================================================
 * Find run for a quotient  (paper Algorithm 1)
 * ============================================================================ */

static bool find_run(const cqf_filter_t *cf, uint64_t q,
                     uint64_t *start, uint64_t *end)
{
    const uint64_t *occ = occ_bits_const(cf);

    if (!test_bit(occ, q))
        return false;

    uint64_t rk = rank_occ_fast(cf, q);
    *end = select_run_fast(cf, rk);
    /* First run (rk=1) always starts at slot 0 — runs are packed from
     * slot 0 in rank order (Pandey et al. §3.1). select_run_fast(0)
     * returns 0 as sentinel, so (0+1)%ns would give 1, which is wrong. */
    *start = (rk <= 1) ? 0 : (select_run_fast(cf, rk - 1) + 1) % cf->num_slots;

    return true;
}

/* ============================================================================
 * Counter encoding/decoding
 *
 * Encoding scheme for remainder x > 0:
 *   C=1:    [x]
 *   C=2:    [x, x]
 *   C>2:    [x, 0, c_a..c_0, x]  — C-3 in base (2^r-2), symbols skip 0 and x
 *
 * For x == 0:
 *   C=1:    [0]
 *   C=2:    [0, 0]
 *   C=3:    [0, 0, 0]
 *   C>3:    [0, c_a..c_0, 0, 0]  — C-4 in base (2^r-1)
 * ============================================================================ */

static int cqf_encode(uint64_t C, uint64_t x, uint8_t rbits, uint64_t *enc_buf, int max_buf);

/* Worst-case encoding buffer: rbits=2, UINT64_MAX needs at most 64 base-2 digits.
 * 256 gives 4x margin for a possible prepended zero digit and future extensions. */
enum { CQF_ENC_BUF = 256 };

/* Number of r-bit slots needed to encode count C for remainder x.
 * Layout per paper Table 3:
 *   C = 1:         [x]              — 1 slot
 *   C = 2:         [x, x]           — 2 slots
 *   x = 0, C = 3:  [0, 0, 0]        — 3 slots
 *   x = 0, C > 3:  [0, enc..., 0, 0] — 3 + n slots
 *   x > 0, C >= 3: [x, 0, enc..., x] — 3 + n slots  (0 marker disambiguates from C=1)
 * n = number of encoding symbols from cqf_encode. */
static uint64_t cqf_enc_slots(uint64_t C, uint64_t x, uint8_t rbits)
{
    if (C == 0) return UINT64_MAX;
    if (C <= 1) return 1;
    if (C == 2) return 2;
    if (x == 0 && C == 3) return 3;
    uint64_t enc_buf[CQF_ENC_BUF];
    int n = cqf_encode(C, x, rbits, enc_buf, CQF_ENC_BUF);
    if (n < 0) return UINT64_MAX;   /* encoding overflow — caller must handle */
    if (x == 0)
        return 3 + (uint64_t)n;   /* [0, enc..., 0, 0] */
    else
        return 3 + (uint64_t)n;   /* [x, 0, enc..., x] */
}

/* Encode count C for remainder x into enc_buf (r-bit values between markers).
 * Returns number of encoding symbols written, or 0 for C<=2 (direct copies).
 * enc_buf must have space for at least CQF_ENC_BUF entries. */
static int cqf_encode(uint64_t C, uint64_t x, uint8_t rbits, uint64_t *enc_buf, int max_buf)
{
    assert(rbits >= 2);
    if (C <= 2) return 0;

    if (x == 0) {
        if (C <= 3) return 0;  /* C=3 uses [0,0,0], no encoding symbols */
        uint64_t base = (1ULL << rbits) - 1;
        uint64_t val = C - 4;
        int n = 0;
        if (val == 0) {
            if (n >= max_buf) return -1;
            enc_buf[n++] = 1;
        }
        while (val > 0 && n < max_buf) {
            uint64_t d = val % base;
            enc_buf[n++] = d + 1;
            val /= base;
        }
        if (val > 0) return -1;  /* encoding truncated — buffer too small */
        /* Reverse to MSB-first order (encoder builds LSB-first) */
        for (int i = 0; i < n / 2; i++) {
            uint64_t t = enc_buf[i]; enc_buf[i] = enc_buf[n - 1 - i]; enc_buf[n - 1 - i] = t;
        }
        return n;
    } else {
        uint64_t base = (1ULL << rbits) - 2;
        uint64_t val = C - 3;
        int n = 0;
        if (val == 0) {
            /* Use correct digit-to-symbol mapping (not hardcoded 1).
             * For x=1, digit 0 maps to symbol 2 (since 0 < x-1 is false). */
            uint64_t sym;
            if ((uint64_t)0 < x - 1) sym = 1; else sym = 2;
            if (n >= max_buf) return -1;
            enc_buf[n++] = sym;
        }
        while (val > 0 && n < max_buf) {
            uint64_t d = val % base;
            uint64_t sym;
            if (d < x - 1)
                sym = d + 1;
            else
                sym = d + 2;
            enc_buf[n++] = sym;
            val /= base;
        }
        if (val > 0) return -1;  /* encoding truncated — buffer too small */
        /* Reverse to MSB-first order (encoder builds LSB-first) */
        for (int i = 0; i < n / 2; i++) {
            uint64_t t = enc_buf[i]; enc_buf[i] = enc_buf[n - 1 - i]; enc_buf[n - 1 - i] = t;
        }
        return n;
    }
}

/* Write the full encoded entry for count C of remainder x at position pos.
 * Uses ns for modular wrapping so entries spanning the array boundary
 * are written correctly.  Returns the number of slots written.
 *   x=0: C=1→[0], C=2→[0,0], C=3→[0,0,0], C>3→[0,enc(C-4),0,0]
 *   x>0: C=1→[x], C=2→[x,x], C>2→[x,0,enc(C-3),x]  (0 marker disambiguates) */
static uint64_t cqf_write_entry(uint64_t *tbl, uint64_t pos, uint64_t x,
                                 uint64_t C, uint8_t rbits, uint64_t mask,
                                 uint64_t ns)
{
    rem_set(tbl, pos % ns, rbits, mask, x);
    if (C <= 1) return 1;
    if (C == 2) { rem_set(tbl, (pos + 1) % ns, rbits, mask, x); return 2; }
    if (x == 0) {
        if (C == 3) {
            rem_set(tbl, (pos + 1) % ns, rbits, mask, (uint64_t)0);
            rem_set(tbl, (pos + 2) % ns, rbits, mask, (uint64_t)0);
            return 3;
        }
        /* C > 3: [0, enc(C-4), 0, 0] */
        uint64_t enc_buf[CQF_ENC_BUF];
        int n = cqf_encode(C, 0, rbits, enc_buf, CQF_ENC_BUF);
        if (n < 0) return 0;
        for (int i = 0; i < n; i++)
            rem_set(tbl, (pos + 1 + (uint64_t)i) % ns, rbits, mask, enc_buf[i]);
        rem_set(tbl, (pos + 1 + (uint64_t)n) % ns, rbits, mask, (uint64_t)0);
        rem_set(tbl, (pos + 2 + (uint64_t)n) % ns, rbits, mask, (uint64_t)0);
        return 3 + (uint64_t)n;
    } else {
        /* C > 2: [x, 0, enc(C-3), x] — 0 marker disambiguates from C=1 */
        uint64_t enc_buf[CQF_ENC_BUF];
        int n = cqf_encode(C, x, rbits, enc_buf, CQF_ENC_BUF);
        if (n < 0) return 0;
        rem_set(tbl, (pos + 1) % ns, rbits, mask, (uint64_t)0);
        for (int i = 0; i < n; i++)
            rem_set(tbl, (pos + 2 + (uint64_t)i) % ns, rbits, mask, enc_buf[i]);
        rem_set(tbl, (pos + 2 + (uint64_t)n) % ns, rbits, mask, x);
        return 3 + (uint64_t)n;
    }
}

/* Decode counter value from encoded slots.
 * enc_buf: pointer to encoding symbols (between remainder markers)
 * n_slots: number of encoding symbols
 * x: the remainder value
 * rbits: number of bits per slot */
static uint64_t decode_count(const uint64_t *enc_buf, int n_slots,
                              uint64_t x, uint8_t rbits)
{
    if (n_slots == 0) {
        /* Either C=2 (if next slot also has x) or C>2 with empty encoding */
        return 3; /* C=3 is minimum for a counter encoding with no digits */
    }

    if (x == 0) {
        /* Encoding is in base (2^r - 1), encodes C-4.
         * Symbols mapped from digit+1 (so always >= 1).
         * The [0,0] terminator never appears among encoding digits
         * because symbols are >= 1, so the decoder's forward scan
         * for the terminator cannot misidentify an encoding boundary.
         * enc_buf[0..n_slots-1] is MOST-to-LEAST significant */
        uint64_t base = (1ULL << rbits) - 1;
        uint64_t val = 0;
        for (int i = 0; i < n_slots; i++) {
            val = val * base + (enc_buf[i] - 1);
        }
        return val + 4; /* C = decoded(C-4) + 4 */
    } else {
        /* Encoding is in base (2^r - 2), symbols mapped via digit table.
         * Encoding digits skip 0 and x (symbols in {1..x-1, x+1..2^r-1}),
         * so x never appears as an encoding digit. The decoder's forward
         * scan for the terminator (x) is therefore unambiguous. */
        uint64_t base = (1ULL << rbits) - 2;
        uint64_t val = 0;
        for (int i = 0; i < n_slots; i++) {
            uint64_t sym = enc_buf[i];
            uint64_t digit;
            if (sym < x) {
                digit = sym - 1;
            } else {
                digit = sym - 2;
            }
            val = val * base + digit;
        }
        return val + 3; /* C = decoded + 3 */
    }
}

/* Recompute prefix sums for occupieds and runends (full scan). */

static inline uint64_t block_of(uint64_t slot)
{
    return slot / 64;
}

static void update_prefix_sums_from(cqf_filter_t *cf, uint64_t first_block)
{
    const uint64_t *occ = occ_bits_const(cf);
    const uint64_t *run = run_bits_const(cf);
    uint64_t *occ_p = occ_prefix(cf);
    uint64_t *run_p = run_prefix(cf);
    uint64_t nb = cf->num_blocks;

    if (first_block == 0) {
        occ_p[0] = 0;
        run_p[0] = 0;
    }
    for (uint64_t b = first_block; b < nb; b++) {
        occ_p[b + 1] = occ_p[b] + __builtin_popcountll(occ[b]);
        run_p[b + 1] = run_p[b] + __builtin_popcountll(run[b]);
    }
}

/* ============================================================================
 * Shift remaining in slot range (supports wrapped clusters).
 *
 * For normal shifts (from < to): data in (from, to] shifts right by 1.
 * For wrapped shifts (from > to): two segments [from, ns-1] and [0, to].
 * Shift_range_right opens a slot at 'from' by moving data right.
 * ============================================================================ */

static void shift_range_right(cqf_filter_t *cf, uint64_t from, uint64_t to)
{
    uint64_t *tbl = rem_table(cf);
    uint64_t *run = run_bits(cf);
    uint64_t mask = cf->remainder_mask;
    uint8_t rbits = cf->remainder_bits;
    uint64_t ns = cf->num_slots;

    if (from < to) {
        for (uint64_t i = to; i > from; i--) {
            uint64_t v = rem_get(tbl, i - 1, rbits, mask);
            rem_set(tbl, i, rbits, mask, v);
            move_phys_occ(cf, i - 1, i);
            if (test_bit(run, i - 1)) {
                set_bit(run, i);
                clear_bit(run, i - 1);
            } else {
                clear_bit(run, i);
            }
            rem_set(tbl, i - 1, rbits, mask, 0);
        }
        /* Explicitly clear the freed slot (last iteration already cleared it,
         * but this makes the intent obvious and robust to loop changes). */
        rem_set(tbl, from, rbits, mask, 0);
        clear_bit(phys_occ_bits(cf), from);
    } else if (from > to) {
        /* Wrapped shift: elements [from+1, ns-1, 0, ..., to] shift right by 1.
         * Walk counterclockwise from 'to' back to 'from+1', copying each
         * slot from its predecessor.  This frees slot 'from'. */
        uint64_t count = (to + ns - from) % ns;
        uint64_t pos = to;
        for (uint64_t k = 0; k < count; k++) {
            uint64_t prev = (pos == 0) ? ns - 1 : pos - 1;
            uint64_t v = rem_get(tbl, prev, rbits, mask);
            rem_set(tbl, pos, rbits, mask, v);
            move_phys_occ(cf, prev, pos);
            if (test_bit(run, prev)) {
                set_bit(run, pos);
                clear_bit(run, prev);
            } else {
                clear_bit(run, pos);
            }
            rem_set(tbl, prev, rbits, mask, 0);
            pos = prev;
        }
        /* Explicitly clear the freed slot (last iteration already cleared it,
         * but this makes the intent obvious and robust to loop changes). */
        rem_set(tbl, from, rbits, mask, 0);
        clear_bit(phys_occ_bits(cf), from);
    }
}

/* ============================================================================
 * Lifecycle
 * ============================================================================ */

cqf_filter_t *cqf_filter_create(size_t capacity, uint8_t fp_bits)
{
    if (capacity == 0) return NULL;
    if (fp_bits == 0) fp_bits = CQF_DEFAULT_FINGERPRINT_BITS;
    if (fp_bits < CQF_MIN_FINGERPRINT_BITS) fp_bits = CQF_MIN_FINGERPRINT_BITS;
    if (fp_bits > CQF_MAX_FINGERPRINT_BITS) fp_bits = CQF_MAX_FINGERPRINT_BITS;
    if (fp_bits < 2) fp_bits = 2;   /* minimum for counter encoding */

    uint64_t num_slots = 1;
    while (num_slots < capacity) {
        if (num_slots > UINT64_MAX / 2) return NULL;
        num_slots *= 2;
    }
    if (num_slots < CQF_SLOTS_PER_BLOCK) num_slots = CQF_SLOTS_PER_BLOCK;
    uint64_t num_blocks = num_slots / CQF_SLOTS_PER_BLOCK;

    uint8_t qb = 0;
    uint64_t tmp = num_slots;
    while (tmp > 1) { tmp >>= 1; qb++; }

    uint8_t rbits = fp_bits;
    /* Fingerprint = (q << rbits) | rem must fit in 64 bits.
     * q has qb bits, rem has rbits bits → need qb + rbits <= 64 */
    if ((uint64_t)qb + rbits > 64) return NULL;
    if (num_slots > (UINT64_MAX - 63) / rbits)
        return NULL;
    uint64_t total_remainder_bits = num_slots * rbits;
    uint64_t remainder_words = (total_remainder_bits + 63) / 64;
    /* Assert invariants: num_slots must be a multiple of 64 (block size) */
    assert(num_slots % CQF_SLOTS_PER_BLOCK == 0);
    assert(num_blocks * CQF_SLOTS_PER_BLOCK == num_slots);

    if (num_blocks > (SIZE_MAX - 23) / 41 ||
        remainder_words > SIZE_MAX / sizeof(uint64_t)) return NULL;
    uint64_t meta_padded = (num_blocks * (5 * sizeof(uint64_t) + sizeof(uint8_t)) + 2 * sizeof(uint64_t) + 7) & ~7ULL;
    if (meta_padded > SIZE_MAX - sizeof(cqf_filter_t) ||
        remainder_words * sizeof(uint64_t) > SIZE_MAX - sizeof(cqf_filter_t) - meta_padded)
        return NULL;
    size_t total_bytes = sizeof(cqf_filter_t) + meta_padded
                       + remainder_words * sizeof(uint64_t);

    cqf_filter_t *cf = (cqf_filter_t *)malloc(total_bytes);
    if (!cf) return NULL;

    cf->num_slots = num_slots;
    cf->num_blocks = num_blocks;
    cf->count = 0;
    cf->distinct_count = 0;
    cf->remainder_bits = rbits;
    cf->quotient_bits = qb;
    cf->entries_per_set = 0;
    cf->num_sets = 0;
    cf->remainder_mask = (1ULL << rbits) - 1;
    cf->compat_version = CQF_COMPAT_VERSION;
    cf->hash_seed = 0;

    memset(cf + 1, 0, meta_padded + remainder_words * sizeof(uint64_t));

    return cf;
}

void cqf_filter_destroy(cqf_filter_t *cf)
{
    free(cf);
}

cqf_err_t cqf_filter_reset(cqf_filter_t *cf)
{
    if (!cf) return CQF_ERR_INVALID_PARAM;
    uint64_t meta_padded = meta_padded_size(cf);
    uint64_t total_remainder_bits = cf->num_slots * cf->remainder_bits;
    uint64_t remainder_words = (total_remainder_bits + 63) / 64;
    memset(cf + 1, 0, meta_padded + remainder_words * sizeof(uint64_t));
    cf->count = 0;
    cf->distinct_count = 0;
    return CQF_OK;
}

/* Forward declaration for unified decoder used by insert, count, delete */
static bool cqf_decode_entry(const cqf_filter_t *cf,
                              uint64_t rend,
                              uint64_t *pos,
                              uint64_t *rem_out, uint64_t *count_out);

/* ============================================================================
 * Core: Insert (with counting)
 *
 * Algorithm:
 *   1. Find run for quotient q
 *   2. If no run: insert with count=1 (simple)
 *   3. Search within run in sorted order:
 *      - If rem found: increment counter, update encoding
 *      - If not found: insert at sorted position with count=1
 * ============================================================================ */

cqf_err_t cqf_filter_insert(cqf_filter_t *cf, uint64_t hash)
{
    if (!cf) return CQF_ERR_INVALID_PARAM;
    if (phys_occ_count(cf) >= cf->num_slots) return CQF_ERR_FULL;

    uint64_t q = (hash >> cf->remainder_bits) & (cf->num_slots - 1);
    uint64_t rem = hash & cf->remainder_mask;
    /* Note: rem may be 0. The filter supports rem=0 as a valid fingerprint
     * value. Emptiness is determined by occ/run metadata, not by data values. */

    uint64_t *occ = occ_bits(cf);
    uint64_t *run = run_bits(cf);
    uint64_t *tbl = rem_table(cf);
    uint8_t rbits = cf->remainder_bits;
    uint64_t mask = cf->remainder_mask;

    uint64_t rend, rstart;

    {
        uint64_t rk = rank_occ_fast(cf, q);
        uint64_t s = select_run_fast(cf, rk);

        /* If occ[q] is not set, create a new run for q.
         * Always insert right after the rk-th runend (s) to maintain
         * the sorted order of runs. Using ins_pos=q when q>s can place
         * the new run after later quotients' runs, breaking rank/select. */
        if (!test_bit(occ, q)) {
            uint64_t ins_pos;
            uint64_t total_occ = rank_occ_fast(cf, cf->num_slots - 1);

            if (total_occ == 0) {
                ins_pos = 0;
            } else if (rk == 0) {
                /* q is smaller than all existing quotients.
                 * Insert at the current start of the first run
                 * (the cluster start) to keep runs in sorted order. */
                ins_pos = run_start_cqf(cf, 1);
            } else {
                ins_pos = (s + 1) % cf->num_slots;
            }

            /* Find first unused slot from ins_pos onward */
            uint64_t free_slot;
            {
                uint64_t n = ins_pos;
                for (uint64_t tries = 0; tries < cf->num_slots; tries++) {
                    if (slot_is_free(cf, n)) break;
                    n = (n + 1) % cf->num_slots;
                }
                if (!slot_is_free(cf, n)) return CQF_ERR_FULL;
                free_slot = n;
            }
            if (ins_pos != free_slot)
                shift_range_right(cf, ins_pos, free_slot);
            rem_set(tbl, ins_pos, rbits, mask, rem);
            track_phys_occ(cf, ins_pos, rem);
            set_bit(run, ins_pos);
            set_bit(occ, q);
            cf->count++;
            if (cf->distinct_count < UINT64_MAX) cf->distinct_count++;
            {
                uint64_t min_b = block_of(q);
                if (block_of(ins_pos) < min_b) min_b = block_of(ins_pos);
                if (block_of(free_slot) < min_b) min_b = block_of(free_slot);
                if (ins_pos > free_slot) min_b = 0;
                update_prefix_sums_from(cf, min_b);
            }
            return CQF_OK;
        }

        /* Existing run: find boundaries */
        rstart = run_start_cqf(cf, rk);
        rend = s;
    }

    /* Scan the run for matching remainder (supports wrapped runs) */
    {
        uint64_t scan_pos = rstart;
        uint64_t dec_rem, dec_cnt;
        uint64_t ins_pos = (rend + 1) % cf->num_slots;
        uint64_t run_len = (rend >= rstart) ? rend - rstart + 1
                                            : cf->num_slots - rstart + rend + 1;
        uint64_t consumed = 0;

        while (consumed < run_len) {
            uint64_t saved_pos = scan_pos;
            if (!cqf_decode_entry(cf, rend, &scan_pos, &dec_rem, &dec_cnt))
                break;
            consumed += (scan_pos - saved_pos + cf->num_slots) % cf->num_slots;
            if (dec_rem == rem) {
                /* Found: increment counter */
                uint64_t new_count = dec_cnt + 1;
                if (new_count == 0) return CQF_ERR_OVERFLOW;
                uint64_t new_slots = cqf_enc_slots(new_count, rem, rbits);
                if (new_slots == UINT64_MAX) return CQF_ERR_OVERFLOW;
                uint64_t old_slots = (scan_pos - saved_pos + cf->num_slots) % cf->num_slots;

                if (new_slots == old_slots) {
                    if (new_count > 2) {
                        uint64_t new_enc[CQF_ENC_BUF];
                        int n = cqf_encode(new_count, rem, rbits, new_enc, CQF_ENC_BUF);
                        if (n < 0) return CQF_ERR_OVERFLOW;
                        if (n > 0) {
                            uint64_t ns_enc = cf->num_slots;
                            if (rem == 0 && dec_cnt > 3) {
                                /* Paper encoding: [0, enc..., 0, 0]. Update at offset 1. */
                                for (int e = 0; e < n; e++)
                                    rem_set(tbl, (saved_pos + 1 + (uint64_t)e) % ns_enc, rbits, mask, new_enc[e]);
                            } else if (rem != 0 && dec_cnt > 2) {
                                /* [x, 0, enc..., x]. Symbols start at offset 2. */
                                for (int e = 0; e < n; e++)
                                    rem_set(tbl, (saved_pos + 2 + (uint64_t)e) % ns_enc, rbits, mask, new_enc[e]);
                            }
                        }
                    }
                    cf->count++;
                    /* No occ/run bit changes — only remainder data updated.
                     * Prefix sums are unaffected. */
                    return CQF_OK;
                }

                /* Resize entry: shift subsequent data. */
                uint64_t ns_local = cf->num_slots;
                uint64_t data_after = saved_pos + old_slots;
                uint64_t new_data_start = saved_pos + new_slots;
                uint64_t total_occ_rk = rank_occ_fast(cf, ns_local - 1);
                uint64_t shift_limit = total_occ_rk > 0
                    ? select_run_fast(cf, total_occ_rk)
                    : rend;

                /* Tail slots: number of used slots from data_after to shift_limit.
                 * When data_after points right past shift_limit (entry ends at
                 * last runend), there is nothing to shift. */
                uint64_t tail_slots;
                uint64_t da_mod = data_after % ns_local;
                uint64_t after_limit = (shift_limit + 1) % ns_local;
                if (da_mod == after_limit) {
                    tail_slots = 0;
                } else if (da_mod <= shift_limit) {
                    tail_slots = shift_limit - da_mod + 1;
                } else {
                    tail_slots = ns_local - da_mod + shift_limit + 1;
                }

                /* Fullness check: expansion must have enough free slots. */
                if (new_slots > old_slots) {
                    uint64_t expansion = new_slots - old_slots;
                    uint64_t scan_from = (shift_limit + 1) % ns_local;
                    uint64_t found = 0;
                    for (uint64_t s = 0; s < ns_local && found < expansion; s++) {
                        if (slot_is_free(cf, (scan_from + s) % ns_local))
                            found++;
                        else
                            found = 0;
                    }
                    if (found < expansion)
                        return CQF_ERR_FULL;
                }

                if (tail_slots > 0) {
                    if (new_data_start < data_after) {
                        /* Contraction: shift left. Iterate FORWARD because
                         * dst = src - gap (dst < src). Forward iteration
                         * reads each source before any destination overwrites
                         * it (standard memmove logic). Safe because data is
                         * packed contiguously from slot 0, so shift ranges
                         * don't wrap around the circular buffer. */
                        for (uint64_t k = 0; k < tail_slots; k++) {
                            uint64_t src = (data_after + k) % ns_local;
                            uint64_t dst = (new_data_start + k) % ns_local;
                            rem_set(tbl, dst, rbits, mask, rem_get(tbl, src, rbits, mask));
                            move_phys_occ(cf, src, dst);
                            if (test_bit(run, src)) {
                                set_bit(run, dst); clear_bit(run, src);
                            } else {
                                clear_bit(run, dst);
                            }
                            rem_set(tbl, src, rbits, mask, 0);
                            clear_bit(phys_occ_bits(cf), src);
                        }
                    } else {
                        /* Expansion: shift right, iterate backward */
                        for (uint64_t k = tail_slots; k > 0; k--) {
                            uint64_t src = (data_after + k - 1) % ns_local;
                            uint64_t dst = (new_data_start + k - 1) % ns_local;
                            rem_set(tbl, dst, rbits, mask, rem_get(tbl, src, rbits, mask));
                            move_phys_occ(cf, src, dst);
                            if (test_bit(run, src)) {
                                set_bit(run, dst); clear_bit(run, src);
                            } else {
                                clear_bit(run, dst);
                            }
                            rem_set(tbl, src, rbits, mask, 0);
                            clear_bit(phys_occ_bits(cf), src);
                        }
                    }
                }

                /* Clear stale gap slots between shifted tail and old entry end.
                 * After contraction, the shift moved tail_slots items to
                 * [new_data_start, new_data_start + tail_slots - 1]. If
                 * tail_slots < old_slots - new_slots, there are gap slots at
                 * [new_data_start + tail_slots, data_after - 1] that were part
                 * of the old entry's footprint but never overwritten. */
                if (new_data_start < data_after &&
                    tail_slots < old_slots - new_slots) {
                    uint64_t gap_count = old_slots - new_slots - tail_slots;
                    for (uint64_t p = 0; p < gap_count; p++) {
                        uint64_t pos = (new_data_start + tail_slots + p) % ns_local;
                        rem_set(tbl, pos, rbits, mask, 0);
                        clear_bit(run, pos);
                        clear_bit(phys_occ_bits(cf), pos);
                    }
                }

                /* Clear old entry area — only the new entry's footprint.
                 * Shifted tail data beyond new_data_start is preserved. */
                for (uint64_t p = 0; p < new_data_start - saved_pos; p++) {
                    uint64_t pos = (saved_pos + p) % ns_local;
                    rem_set(tbl, pos, rbits, mask, 0);
                    clear_bit(run, pos);
                    clear_bit(phys_occ_bits(cf), pos);
                }

                /* Write new entry with updated count */
                uint64_t slots_written = cqf_write_entry(tbl, saved_pos, rem, new_count, rbits, mask, ns_local);
                if (slots_written == 0) return CQF_ERR_OVERFLOW;
                for (uint64_t p = 0; p < slots_written; p++) {
                    uint64_t pos = (saved_pos + p) % ns_local;
                    track_phys_occ(cf, pos, rem_get(tbl, pos, rbits, mask));
                }

                /* Update runend: if rend was NOT overwritten by the shift
                 * destination, update manually. The shift destination is
                 * [new_data_start, new_data_start + tail_slots - 1]. */
                uint64_t rend_in_dst_ins;
                {
                    uint64_t dst_start = new_data_start % ns_local;
                    uint64_t dst_end = (new_data_start + tail_slots - 1) % ns_local;
                    if (tail_slots == 0) {
                        rend_in_dst_ins = false;
                    } else if (dst_start <= dst_end) {
                        rend_in_dst_ins = (rend >= dst_start && rend <= dst_end);
                    } else {
                        rend_in_dst_ins = (rend >= dst_start || rend <= dst_end);
                    }
                }
                if (!rend_in_dst_ins) {
                    clear_bit(run, rend);
                }
                /* Always recompute and set the new runend. */
                uint64_t new_rend;
                {
                    uint64_t old_len = (rend >= rstart) ? rend - rstart + 1
                                                        : ns_local - rstart + rend + 1;
                    uint64_t new_len = old_len + new_slots - old_slots;
                    new_rend = (rstart + new_len - 1) % ns_local;
                    set_bit(run, new_rend);
                }

                cf->count++;
                {
                    uint64_t min_b = block_of(saved_pos);
                    if (block_of(rstart) < min_b) min_b = block_of(rstart);
                    if (block_of(rend) < min_b) min_b = block_of(rend);
                    if (block_of(new_rend) < min_b) min_b = block_of(new_rend);
                    update_prefix_sums_from(cf, min_b);
                }
                return CQF_OK;
            }
            if (dec_rem > rem) {
                ins_pos = saved_pos;
                break;
            }
            ins_pos = scan_pos;
        }

        /* Not found: insert new distinct entry at sorted position.
         * Scan for a free slot (circular) to absorb the shift overflow. */
        {
            uint64_t free_slot;
            {
                uint64_t n = ins_pos;
                for (uint64_t tries = 0; tries < cf->num_slots; tries++) {
                    if (slot_is_free(cf, n)) break;
                    n = (n + 1) % cf->num_slots;
                }
                if (!slot_is_free(cf, n)) return CQF_ERR_FULL;
                free_slot = n;
            }
            if (ins_pos != free_slot)
                shift_range_right(cf, ins_pos, free_slot);
            rem_set(tbl, ins_pos, rbits, mask, rem);
            track_phys_occ(cf, ins_pos, rem);
            /* The shift moved the old runend from rend to (rend+1)%ns.
             * Clear the stale bit and set the new runend. */
            clear_bit(run, rend);
            set_bit(run, (rend + 1) % cf->num_slots);
            cf->count++;
            if (cf->distinct_count < UINT64_MAX) cf->distinct_count++;
            {
                uint64_t min_b = block_of(q);
                if (block_of(ins_pos) < min_b) min_b = block_of(ins_pos);
                if (block_of(rend) < min_b) min_b = block_of(rend);
                if (block_of(free_slot) < min_b) min_b = block_of(free_slot);
                if (ins_pos > free_slot) min_b = 0;
                update_prefix_sums_from(cf, min_b);
            }
            return CQF_OK;
        }
    }
}

/* ============================================================================
 * Core: Delete (decrement counter, remove if count reaches 0)
 * ============================================================================ */

cqf_err_t cqf_filter_delete(cqf_filter_t *cf, uint64_t hash)
{
    if (!cf || cf->count == 0) return CQF_ERR_NOT_FOUND;

    uint64_t q = (hash >> cf->remainder_bits) & (cf->num_slots - 1);
    uint64_t rem = hash & cf->remainder_mask;

    uint64_t rstart, rend;
    if (!find_run(cf, q, &rstart, &rend))
        return CQF_ERR_NOT_FOUND;

    uint64_t *occ = occ_bits(cf);
    uint64_t *run = run_bits(cf);
    uint64_t *tbl = rem_table(cf);
    uint8_t rbits = cf->remainder_bits;
    uint64_t mask = cf->remainder_mask;

    /* Find the entry, determine current count and slot usage */
    uint64_t found_i = rend + 1;
    uint64_t old_count = 0;
    uint64_t old_slots = 0;

    /* Scan run using unified cqf_decode_entry (supports wrapped runs) */
    {
        uint64_t scan_pos = rstart;
        uint64_t ns = cf->num_slots;
        uint64_t dec_rem, dec_cnt;
        uint64_t run_len = (rend >= rstart) ? rend - rstart + 1
                                            : ns - rstart + rend + 1;
        uint64_t consumed = 0;
        while (consumed < run_len) {
            uint64_t saved_pos = scan_pos;
            if (!cqf_decode_entry(cf, rend, &scan_pos, &dec_rem, &dec_cnt))
                break;
            consumed += (scan_pos - saved_pos + ns) % ns;
            if (dec_rem == rem) {
                found_i = saved_pos;
                old_count = dec_cnt;
                old_slots = (scan_pos - saved_pos + cf->num_slots) % cf->num_slots;
                goto delete_found;
            }
            if (dec_rem > rem) break;
        }
    }
    return CQF_ERR_NOT_FOUND;

delete_found:
    ;
    uint64_t new_count = old_count - 1;

    if (new_count == 0) {
        /* Remove the entry entirely: shift ALL subsequent data (including
         * later runs) left by old_slots to keep the array packed. */
        uint64_t ns_local = cf->num_slots;
        uint64_t *pocc = phys_occ_bits(cf);
        uint64_t data_after = found_i + old_slots;

        /* Full shift range */
        uint64_t total_occ_rk = rank_occ_fast(cf, ns_local - 1);
        uint64_t last_rend = total_occ_rk > 0
            ? select_run_fast(cf, total_occ_rk)
            : rend;

        uint64_t tail_slots;
        uint64_t da_mod = data_after % ns_local;
        {
            uint64_t after_limit = (last_rend + 1) % ns_local;
            if (da_mod == after_limit) {
                tail_slots = 0;
            } else if (da_mod <= last_rend) {
                tail_slots = last_rend - da_mod + 1;
            } else {
                tail_slots = ns_local - da_mod + last_rend + 1;
            }
        }

        if (tail_slots > 0) {
            /* Shift left (contraction). Iterate FORWARD because dst < src.
             * so each destination is at a lower index than its source. Processing
             * lower indices first ensures we read each source before overwriting
             * it with a previous destination's data. */
            for (uint64_t k = 0; k < tail_slots; k++) {
                uint64_t src = (data_after + k) % ns_local;
                uint64_t dst = (found_i + k) % ns_local;
                rem_set(tbl, dst, rbits, mask,
                        rem_get(tbl, src, rbits, mask));
                move_phys_occ(cf, src, dst);
                if (test_bit(run, src)) {
                    set_bit(run, dst);
                    clear_bit(run, src);
                } else {
                    clear_bit(run, dst);
                }
                rem_set(tbl, src, rbits, mask, 0);
                clear_bit(pocc, src);
            }
        }

        /* Clear the gap: old entry slots not overwritten by the shift.
         * Shift destination covers [found_i, found_i + tail_slots - 1].
         * Remaining entry slots [found_i + tail_slots, data_after - 1]
         * need clearing when old_slots > tail_slots. */
        {
            uint64_t gap = (old_slots > tail_slots) ? old_slots - tail_slots : 0;
            for (uint64_t p = 0; p < gap; p++) {
                uint64_t pos = (found_i + tail_slots + p) % ns_local;
                rem_set(tbl, pos, rbits, mask, 0);
                clear_bit(run, pos);
                clear_bit(pocc, pos);
            }
        }

        /* Handle run emptiness and runend.
         * The shift moved tail data into [found_i, found_i + tail_slots - 1].
         * If rend falls within that destination range, the shift already
         * placed a new run bit there — do NOT clear it.
         * Otherwise, rend's run bit is stale and must be removed/updated. */
        uint64_t rend_in_dst;
        {
            uint64_t dst_start = found_i % ns_local;
            uint64_t dst_end = (found_i + tail_slots - 1) % ns_local;
            if (tail_slots == 0) {
                rend_in_dst = false;
            } else if (dst_start <= dst_end) {
                rend_in_dst = (rend >= dst_start && rend <= dst_end);
            } else {
                rend_in_dst = (rend >= dst_start || rend <= dst_end);
            }
        }

        uint64_t old_len = (rend >= rstart) ? rend - rstart + 1
                                           : ns_local - rstart + rend + 1;
        uint64_t new_rend = UINT64_MAX;
        if (old_slots >= old_len) {
            /* Run is empty. */
            if (!rend_in_dst)
                clear_bit(run, rend);
            clear_bit(occ, q);
        } else {
            /* Run still has entries. */
            if (!rend_in_dst) {
                clear_bit(run, rend);
            }
            uint64_t new_len = old_len - old_slots;
            new_rend = (rstart + new_len - 1) % ns_local;
            set_bit(run, new_rend);
        }
        if (cf->distinct_count > 0) cf->distinct_count--;
        cf->count--;
        {
            uint64_t min_b = block_of(q);
            if (block_of(rstart) < min_b) min_b = block_of(rstart);
            if (new_rend != UINT64_MAX && block_of(new_rend) < min_b)
                min_b = block_of(new_rend);
            update_prefix_sums_from(cf, min_b);
        }
        return CQF_OK;
    }

    uint64_t new_slots = cqf_enc_slots(new_count, rem, rbits);
    if (new_slots == UINT64_MAX) return CQF_ERR_OVERFLOW;

    if (new_slots == old_slots && old_count > 2) {
        /* Same size — just update encoding */
        uint64_t new_enc[CQF_ENC_BUF];
        int n = cqf_encode(new_count, rem, rbits, new_enc, CQF_ENC_BUF);
        if (n < 0) return CQF_ERR_OVERFLOW;
        if (n > 0) {
            if (rem == 0 && old_count > 3) {
                /* Paper encoding: [0, enc..., 0, 0]. Update at offset 1. */
                for (int e = 0; e < n; e++)
                    rem_set(tbl, (found_i + 1 + (uint64_t)e) % cf->num_slots, rbits, mask, new_enc[e]);
            } else if (rem != 0 && old_count > 2) {
                /* [x, 0, enc..., x]. Symbols start at offset 2. */
                for (int e = 0; e < n; e++)
                    rem_set(tbl, (found_i + 2 + (uint64_t)e) % cf->num_slots, rbits, mask, new_enc[e]);
            }
        }
        cf->count--;
        return CQF_OK;
    }

    /* Determine shift range:
     * Both contraction and expansion shift ALL subsequent data through the
     * end of the last run, keeping the slot layout packed without gaps. */
    uint64_t ns = cf->num_slots;
    uint64_t total_occ_rk = rank_occ_fast(cf, ns - 1);
    uint64_t shift_limit = total_occ_rk > 0
        ? select_run_fast(cf, total_occ_rk)
        : rend;
    uint64_t data_after = found_i + old_slots;
    uint64_t new_data_start = found_i + new_slots;

    /* Tail slots: number of used slots from data_after to shift_limit.
     * When data_after points right past shift_limit, there is nothing to shift. */
    uint64_t tail_slots;
    {
        uint64_t da_mod = data_after % ns;
        uint64_t after_limit = (shift_limit + 1) % ns;
        if (da_mod == after_limit) {
            tail_slots = 0;
        } else if (da_mod <= shift_limit) {
            tail_slots = shift_limit - da_mod + 1;
        } else {
            tail_slots = ns - da_mod + shift_limit + 1;
        }
    }

    /* Shift data after the entry.
     * Contraction iterates FORWARD (dst < src, process low indices first).
     * Expansion iterates backward (dst > src, process high indices first). */
    if (tail_slots > 0) {
        if (new_data_start < data_after) {
            /* Contraction: shift left, iterate forward (dst < src) */
            for (uint64_t k = 0; k < tail_slots; k++) {
                uint64_t src = (data_after + k) % ns;
                uint64_t dst = (new_data_start + k) % ns;
                rem_set(tbl, dst, rbits, mask,
                        rem_get(tbl, src, rbits, mask));
                move_phys_occ(cf, src, dst);
                if (test_bit(run, src)) {
                    set_bit(run, dst);
                    clear_bit(run, src);
                } else {
                    clear_bit(run, dst);
                }
                rem_set(tbl, src, rbits, mask, 0);
                clear_bit(phys_occ_bits(cf), src);
            }
        } else {
            /* Expansion: shift right, iterate backward */
            for (uint64_t k = tail_slots; k > 0; k--) {
                uint64_t src = (data_after + k - 1) % ns;
                uint64_t dst = (new_data_start + k - 1) % ns;
                rem_set(tbl, dst, rbits, mask,
                        rem_get(tbl, src, rbits, mask));
                move_phys_occ(cf, src, dst);
                if (test_bit(run, src)) {
                    set_bit(run, dst);
                    clear_bit(run, src);
                } else {
                    clear_bit(run, dst);
                }
                rem_set(tbl, src, rbits, mask, 0);
                clear_bit(phys_occ_bits(cf), src);
            }
        }
    }

    /* Clear stale gap slots between shifted tail and old entry end. */
    if (new_data_start < data_after &&
        tail_slots < old_slots - new_slots) {
        uint64_t gap_count = old_slots - new_slots - tail_slots;
        for (uint64_t p = 0; p < gap_count; p++) {
            uint64_t pos = (new_data_start + tail_slots + p) % ns;
            rem_set(tbl, pos, rbits, mask, 0);
            clear_bit(run, pos);
            clear_bit(phys_occ_bits(cf), pos);
        }
    }

    /* Clear old entry area — only the new entry's footprint.
     * Shifted tail data beyond new_data_start is preserved. */
    for (uint64_t p = 0; p < new_data_start - found_i; p++) {
        uint64_t pos = (found_i + p) % ns;
        rem_set(tbl, pos, rbits, mask, (uint64_t)0);
        clear_bit(run, pos);
        clear_bit(phys_occ_bits(cf), pos);
    }

    /* Write new entry with updated count */
    uint64_t slots_written = cqf_write_entry(tbl, found_i, rem, new_count, rbits, mask, ns);
    if (slots_written == 0) return CQF_ERR_OVERFLOW;
    for (uint64_t p = 0; p < slots_written; p++) {
        uint64_t pos = (found_i + p) % ns;
        track_phys_occ(cf, pos, rem_get(tbl, pos, rbits, mask));
    }

    /* Update runend: if rend was NOT overwritten by the shift destination,
     * update manually. The shift destination is
     * [new_data_start, new_data_start + tail_slots - 1]. */
    uint64_t new_rend;
    {
        uint64_t rend_in_dst_del;
        {
            uint64_t dst_start = new_data_start % ns;
            uint64_t dst_end = (new_data_start + tail_slots - 1) % ns;
            if (tail_slots == 0) {
                rend_in_dst_del = false;
            } else if (dst_start <= dst_end) {
                rend_in_dst_del = (rend >= dst_start && rend <= dst_end);
            } else {
                rend_in_dst_del = (rend >= dst_start || rend <= dst_end);
            }
        }
        if (!rend_in_dst_del) {
            clear_bit(run, rend);
        }
        /* Always recompute and set the new runend for q's run. */
        {
            uint64_t old_len = (rend >= rstart) ? rend - rstart + 1
                                               : ns - rstart + rend + 1;
            uint64_t new_len = old_len + new_slots - old_slots;
            new_rend = (rstart + new_len - 1) % ns;
            set_bit(run, new_rend);
        }
    }

    cf->count--;
    {
        uint64_t min_b = block_of(q);
        if (block_of(rstart) < min_b) min_b = block_of(rstart);
        if (block_of(found_i) < min_b) min_b = block_of(found_i);
        if (block_of(new_rend) < min_b) min_b = block_of(new_rend);
        update_prefix_sums_from(cf, min_b);
    }
    return CQF_OK;
}

/* ============================================================================
 * Core: Lookup (approximate membership)
 * ============================================================================ */

bool cqf_filter_lookup(const cqf_filter_t *cf, uint64_t hash)
{
    if (!cf || cf->count == 0) return false;

    uint64_t q = (hash >> cf->remainder_bits) & (cf->num_slots - 1);
    uint64_t rem = hash & cf->remainder_mask;

    uint64_t rstart, rend;
    if (!find_run(cf, q, &rstart, &rend))
        return false;

    /* Use unified cqf_decode_entry (supports wrapped runs) */
    uint64_t scan_pos = rstart;
    uint64_t ns = cf->num_slots;
    uint64_t dec_rem, dec_cnt;
    (void)dec_cnt;
    uint64_t run_len = (rend >= rstart) ? rend - rstart + 1
                                        : ns - rstart + rend + 1;
    uint64_t consumed = 0;
    while (consumed < run_len) {
        uint64_t saved_pos = scan_pos;
        if (!cqf_decode_entry(cf, rend, &scan_pos, &dec_rem, &dec_cnt))
            break;
        consumed += (scan_pos - saved_pos + ns) % ns;
        if (dec_rem == rem)
            return true;
        if (dec_rem > rem)
            break;
    }
    return false;
}

/* ============================================================================
 * Get count for an item
 * ============================================================================ */

uint64_t cqf_filter_count_occurrences(const cqf_filter_t *cf, uint64_t hash)
{
    if (!cf || cf->count == 0) return 0;

    uint64_t q = (hash >> cf->remainder_bits) & (cf->num_slots - 1);
    uint64_t rem = hash & cf->remainder_mask;

    uint64_t rstart, rend;
    if (!find_run(cf, q, &rstart, &rend))
        return 0;

    /* Scan run using unified cqf_decode_entry (supports wrapped runs) */
    uint64_t scan_pos = rstart;
    uint64_t ns = cf->num_slots;
    uint64_t dec_rem, dec_cnt;
    uint64_t run_len = (rend >= rstart) ? rend - rstart + 1
                                        : ns - rstart + rend + 1;
    uint64_t consumed = 0;
    while (consumed < run_len) {
        uint64_t saved_pos = scan_pos;
        if (!cqf_decode_entry(cf, rend, &scan_pos, &dec_rem, &dec_cnt))
            break;
        consumed += (scan_pos - saved_pos + ns) % ns;
        if (dec_rem == rem)
            return dec_cnt;
        if (dec_rem > rem)
            break;
    }
    return 0;
}

/* ============================================================================
 * Run-aware enumeration: decode one entry (remainder + count) from a run.
 *
 * Given a run with an entry starting at position *pos (within [q, rend]),
 * reads the remainder and decodes the counter encoding. Advances *pos
 * past the entire entry. Returns true on success.
 *
 * At positions >= q, there are no gaps (shifts preserve contiguity).
 * val=0 is always a valid rem=0 fingerprint entry at positions >= q
 * (encoding prepended zeros are consumed by the decoding logic below).
 * ============================================================================ */
static bool cqf_decode_entry(const cqf_filter_t *cf,
                              uint64_t rend,
                              uint64_t *pos,
                              uint64_t *rem_out, uint64_t *count_out)
{
    const uint64_t *tbl = rem_table_const(cf);
    const uint64_t *pocc = phys_occ_bits_const(cf);
    uint8_t rbits = cf->remainder_bits;
    uint64_t mask = cf->remainder_mask;
    uint64_t ns = cf->num_slots;

    /* In a correctly packed run there should be no phys_occ=0 gaps. */
    if (!test_bit(pocc, *pos))
        return false;

    uint64_t val = rem_get(tbl, *pos, rbits, mask);
    uint64_t i = (*pos + 1) % ns;
    uint64_t cnt = 1;

    /* Helper: circular distance from a to b (number of steps forward). */
    #define CDIST(a, b) (((b) >= (a)) ? (b) - (a) : ns - (a) + (b))

    if (val == 0) {
        /* Paper Table 3 encoding for x=0:
         *   C=1: [0]
         *   C=2: [0, 0]
         *   C=3: [0, 0, 0]
         *   C>3: [0, enc(C-4), 0, 0]  where encoding digits >= 1
         *
         * Count consecutive zeros to determine C for C<=3.
         * For C>3, scan for [0,0] terminator after the first zero. */
        uint64_t max_steps = CDIST(*pos, rend);

        /* Check next slot */
        if (max_steps == 0) {
            /* Only one slot in run → C=1 */
            cnt = 1;
            i = (*pos + 1) % ns;
        } else {
            uint64_t next = rem_get(tbl, i, rbits, mask);
            if (next != 0) {
                /* One zero followed by non-zero.
                 * Either C=1 (just this zero) or C>3 ([0,enc...,0,0]).
                 * Scan for [0,0] terminator to distinguish. */
                int has_term = 0;
                uint64_t si = i;
                uint64_t si_steps = 1;
                while (si_steps <= max_steps) {
                    uint64_t sv = rem_get(tbl, si, rbits, mask);
                    if (sv == 0) {
                        uint64_t si_next = (si + 1) % ns;
                        if (si_steps + 1 <= max_steps &&
                            rem_get(tbl, si_next, rbits, mask) == 0)
                            has_term = 1;
                        break;
                    }
                    si = (si + 1) % ns;
                    si_steps++;
                }
                if (has_term) {
                    /* C>3: [0, enc..., 0, 0]. Collect encoding symbols. */
                    uint64_t enc_buf[CQF_ENC_BUF]; int n_enc = 0;
                    uint64_t enc_steps = 1;
                    while (enc_steps <= max_steps) {
                        uint64_t sym = rem_get(tbl, i, rbits, mask);
                        i = (i + 1) % ns;
                        enc_steps++;
                        if (sym == 0 && enc_steps <= max_steps &&
                            rem_get(tbl, i, rbits, mask) == 0) {
                            i = (i + 1) % ns;
                            break;
                        }
                        if (n_enc >= CQF_ENC_BUF) return false;
                        enc_buf[n_enc++] = sym;
                    }
                    cnt = decode_count(enc_buf, n_enc, 0, rbits);
                } else {
                    /* C=1: just the single zero */
                    cnt = 1;
                    i = (*pos + 1) % ns;
                }
            } else {
                /* Two zeros: C=2 or C=3.
                 * Check slot after the second zero. */
                uint64_t pos2 = (i + 1) % ns;
                if (max_steps >= 2 && rem_get(tbl, pos2, rbits, mask) == 0) {
                    /* Three zeros: C=3 */
                    cnt = 3;
                    i = (pos2 + 1) % ns;
                } else {
                    /* Two zeros: C=2 */
                    cnt = 2;
                    i = pos2;
                }
            }
        }
    } else {
        /* Non-zero remainder x > 0.
         * Encoding: C=1→[x], C=2→[x,x], C>2→[x,0,enc...,x]
         * The 0 marker unambiguously distinguishes C>2 from C=1:
         *   - 0 is never a counter symbol for x>0 (symbols skip 0 and x)
         *   - The next entry must have rem > x > 0, so 0 can't be the
         *     start of the next entry either
         *   - Therefore, 0 after x always means C>2 counter encoding */
        uint64_t max_steps = CDIST(*pos, rend);

        if (max_steps == 0) {
            /* Only one slot in run → C=1 */
            cnt = 1;
            i = (*pos + 1) % ns;
        } else {
            uint64_t next = rem_get(tbl, i, rbits, mask);
            if (next == val) {
                /* C=2: [x, x] */
                cnt = 2;
                i = (i + 1) % ns;
            } else if (next == 0) {
                /* C>2: [x, 0, enc..., x]. Scan for terminator val. */
                uint64_t j = (i + 1) % ns;
                uint64_t j_steps = 2; /* counted from *pos: x, 0 */
                while (j_steps <= max_steps &&
                       rem_get(tbl, j, rbits, mask) != val) {
                    j = (j + 1) % ns;
                    j_steps++;
                }
                if (j_steps > max_steps ||
                    rem_get(tbl, j, rbits, mask) != val)
                    return false;

                /* Collect counter symbols between the 0 marker and terminator */
                uint64_t enc_buf[CQF_ENC_BUF] = {0};
                int n_enc = 0;
                uint64_t k = (i + 1) % ns; /* first slot after 0 marker */
                while (k != j) {
                    if (n_enc >= CQF_ENC_BUF) return false;
                    enc_buf[n_enc++] = rem_get(tbl, k, rbits, mask);
                    k = (k + 1) % ns;
                }
                cnt = decode_count(enc_buf, n_enc, val, rbits);
                i = (j + 1) % ns;
            } else {
                /* next > val or 0 < next < val: C=1.
                 * With the new encoding, values != val and != 0 after x
                 * mean this entry is just [x]. The next slot starts a new
                 * entry with a larger remainder (strictly-increasing). */
                cnt = 1;
                /* i already points to pos+1 */
            }
        }
    }

    uint64_t used_slots = CDIST(*pos, i);
    #undef CDIST

    uint64_t expected = cqf_enc_slots(cnt, val, rbits);
    if (used_slots != expected)
        return false;
    *rem_out = val;
    *count_out = cnt;
    *pos = i;
    return true;
}

/* ============================================================================
 * Enumerate all (fingerprint, count) pairs.
 *
 * Iterates through all occupied quotients, using cqf_decode_entry to
 * decode each entry. The fingerprint is:
 *   fingerprint = (occupied_quotient << rbits) | remainder
 * per paper Algorithm 4.
 *
 * At positions >= the occupied quotient q, there are no data gaps
 * (shifts preserve contiguity). val=0 at positions >= q is always
 * a valid rem=0 fingerprint entry — prepended zeros from counter
 * encodings are consumed by the decoding logic in cqf_decode_entry.
 * @param cf          CQF to enumerate
 * @param fps_out     Output buffer for fingerprints (can be NULL to count)
 * @param counts_out  Output buffer for counts (can be NULL to count)
 * @param max_pairs   Max entries in output buffers
 * @return            Number of (fingerprint, count) pairs found
 * ============================================================================ */

static uint64_t enumerate_pairs(const cqf_filter_t *cf,
                                 uint64_t *fps_out, uint64_t *counts_out,
                                 uint64_t max_pairs)
{
    const uint64_t *occ = occ_bits_const(cf);
    uint8_t rbits = cf->remainder_bits;

    uint64_t total = 0;

    for (uint64_t q = 0; q < cf->num_slots; q++) {
        if (!test_bit(occ, q)) continue;

        uint64_t rk = rank_occ_fast(cf, q);
        uint64_t rend = select_run_fast(cf, rk);
        uint64_t rstart = run_start_cqf(cf, rk);

        /* Start from rstart (the first slot of the run).
         * Use a simple wrapped loop over the run boundaries. */
        uint64_t pos = rstart;
        uint64_t ns = cf->num_slots;
        uint64_t rem, cnt;
        uint64_t run_len = (rend >= rstart) ? rend - rstart + 1
                                            : ns - rstart + rend + 1;
        uint64_t consumed = 0;
        while (consumed < run_len) {
            uint64_t saved_pos = pos;
            if (!cqf_decode_entry(cf, rend, &pos, &rem, &cnt))
                break;
            consumed += (pos - saved_pos + ns) % ns;
            uint64_t fp = (q << rbits) | rem;
            if (fps_out && total < max_pairs) fps_out[total] = fp;
            if (counts_out && total < max_pairs) counts_out[total] = cnt;
            total++;
        }
    }

    return total;
}

/* ============================================================================
 * Merge: combine two CQFs into a new one
 *
 * Algorithm:
 *   1. Count total pairs from both filters
 *   2. Allocate new filter with combined capacity
 *   3. Enumerate all pairs from cf1 and cf2
 *   4. Insert each pair into the new filter
 * ============================================================================ */

cqf_filter_t *cqf_filter_merge(const cqf_filter_t *cf1, const cqf_filter_t *cf2)
{
    if (!cf1 || !cf2) return NULL;
    if (cf1->remainder_bits != cf2->remainder_bits) return NULL;
    if (cf1->compat_version != cf2->compat_version) return NULL;
    /* Merge requires same hash_seed. Zero means "unknown domain"
     * and can only merge with other zero-seed filters (unknown domain
     * cannot be verified to match any specific domain). */
    if (cf1->hash_seed != cf2->hash_seed) return NULL;
    /* Merge requires same capacity to preserve fingerprint decomposition.
     * The enumerated fingerprint (q << rbits | rem) re-splits at the new
     * filter's capacity; different capacities change the quotient mapping. */
    if (cf1->num_slots != cf2->num_slots) return NULL;

    /* Count pairs */
    uint64_t n1 = enumerate_pairs(cf1, NULL, NULL, 0);
    uint64_t n2 = enumerate_pairs(cf2, NULL, NULL, 0);
    if (n1 == 0 && n2 == 0) {
        cqf_filter_t *empty = cqf_filter_create(cf1->num_slots, cf1->remainder_bits);
        if (empty) empty->hash_seed = cf1->hash_seed;
        return empty;
    }
    if (n1 > UINT64_MAX - n2) return NULL;
    uint64_t total_distinct = n1 + n2;

    /* Allocate buffers.
     * Use UINT64_MAX sentinel: if enumeration returns more than expected,
     * the write guards (total < max_pairs) prevent overflow. */
    uint64_t *fps = (uint64_t *)malloc(total_distinct * sizeof(uint64_t));
    uint64_t *cnts = (uint64_t *)malloc(total_distinct * sizeof(uint64_t));
    if (!fps || !cnts) {
        free(fps); free(cnts);
        return NULL;
    }

    /* Enumerate and verify count consistency */
    uint64_t actual_n1 = enumerate_pairs(cf1, fps, cnts, n1);
    uint64_t actual_n2 = enumerate_pairs(cf2, fps + n1, cnts + n1, n2);
    if (actual_n1 != n1 || actual_n2 != n2) {
        free(fps); free(cnts);
        return NULL;
    }
    /* Create output filter with same capacity as inputs to preserve
     * the fingerprint decomposition (quotient bits match the original
     * hash decomposition used during lookup). */
    uint64_t capacity = cf1->num_slots;
    uint64_t rbits = cf1->remainder_bits;
    cqf_filter_t *out = cqf_filter_create(capacity, (uint8_t)rbits);
    if (!out) { free(fps); free(cnts); return NULL; }
    /* Propagate hash_seed: seeds must match (enforced above). */
    out->hash_seed = cf1->hash_seed;

    for (uint64_t i = 0; i < total_distinct; i++) {
        for (uint64_t c = 0; c < cnts[i]; c++) {
            cqf_err_t e = cqf_filter_insert(out, fps[i]);
            if (e != CQF_OK) {
                cqf_filter_t *new_out = cqf_filter_resize(out, out->num_slots * 2);
                if (!new_out) { cqf_filter_destroy(out); free(fps); free(cnts); return NULL; }
                out = new_out;
                e = cqf_filter_insert(out, fps[i]);
                if (e != CQF_OK) { cqf_filter_destroy(out); free(fps); free(cnts); return NULL; }
            }
        }
    }

    free(fps);
    free(cnts);
    return out;
}

/* ============================================================================
 * Resize: create a new CQF with different capacity
 *
 * Algorithm:
 *   1. Enumerate all (fingerprint, count) pairs from input
 *   2. Create new CQF with desired capacity
 *   3. Insert all pairs into new filter
 *   4. Destroy the input filter
 * ============================================================================ */

cqf_filter_t *cqf_filter_resize(cqf_filter_t *cf, size_t new_capacity)
{
    if (!cf) return NULL;
    if (new_capacity > (1ULL << 30)) return NULL;

    /* Enumerate pairs into temporary buffers FIRST.
     * This preserves the data even if subsequent steps fail. */
    uint64_t n = enumerate_pairs(cf, NULL, NULL, 0);
    uint8_t rbits = cf->remainder_bits;

    if (n == 0) {
        cqf_filter_t *new_cf = cqf_filter_create(new_capacity, rbits);
        if (!new_cf) return NULL;
        new_cf->hash_seed = cf->hash_seed;
        cqf_filter_destroy(cf);
        return new_cf;
    }

    uint64_t *fps = (uint64_t *)malloc(n * sizeof(uint64_t));
    uint64_t *cnts = (uint64_t *)malloc(n * sizeof(uint64_t));
    if (!fps || !cnts) {
        free(fps); free(cnts);
        return NULL; /* cf is still intact */
    }

    uint64_t actual_n = enumerate_pairs(cf, fps, cnts, n);
    if (actual_n != n) { free(fps); free(cnts); return NULL; }

    /* Create new filter BEFORE destroying old one */
    uint64_t capacity = new_capacity > 0 ? (uint64_t)new_capacity : n * 2;
    if (capacity < n) {
        free(fps); free(cnts);
        return NULL; /* cf is still intact */
    }
    cqf_filter_t *out = cqf_filter_create(capacity, rbits);
    if (!out) {
        free(fps); free(cnts);
        return NULL; /* cf is still intact */
    }
    /* Enumeration visits quotients in ascending order. The largest must
     * fit the rounded slot count or insertion would mask off its high bits. */
    if ((fps[n - 1] >> rbits) >= out->num_slots) {
        cqf_filter_destroy(out);
        free(fps);
        free(cnts);
        return NULL;
    }
    out->hash_seed = cf->hash_seed;

    /* Insert pairs BEFORE destroying old filter.
     * This ensures the old filter survives if insertion fails. */
    for (uint64_t i = 0; i < n; i++) {
        for (uint64_t c = 0; c < cnts[i]; c++) {
            cqf_err_t e = cqf_filter_insert(out, fps[i]);
            if (e != CQF_OK) {
                /* Recursive resize destroys 'out' per its API contract.
                 * If it fails, return NULL — old 'cf' is still intact. */
                cqf_filter_t *new_out = cqf_filter_resize(out, out->num_slots * 2);
                if (!new_out) { cqf_filter_destroy(out); free(fps); free(cnts); return NULL; }
                out = new_out;
                e = cqf_filter_insert(out, fps[i]);
                if (e != CQF_OK) { cqf_filter_destroy(out); free(fps); free(cnts); return NULL; }
            }
        }
    }

    /* Only destroy old filter after all insertions succeed */
    cqf_filter_destroy(cf);
    free(fps);
    free(cnts);
    return out;
}

size_t cqf_filter_memory_bytes(const cqf_filter_t *cf)
{
    if (!cf) return 0;
    uint64_t meta_padded = meta_padded_size(cf);
    uint64_t total_remainder_bits = cf->num_slots * cf->remainder_bits;
    uint64_t remainder_words = (total_remainder_bits + 63) / 64;
    return sizeof(cqf_filter_t) + meta_padded + remainder_words * sizeof(uint64_t);
}

double cqf_filter_estimated_fpr(const cqf_filter_t *cf)
{
    if (!cf) return 1.0;
    return 1.0 / (double)(1ULL << cf->remainder_bits);
}

/* ============================================================================
 * Validation
 *
 * Checks:
 *   1. Occupieds and runends have equal popcount
 *   2. Every occupied quotient has a valid non-empty run
 *   3. No malformed counter encodings (consecutive 0s only for x=0)
 * ============================================================================ */

bool cqf_filter_validate(const cqf_filter_t *cf)
{
    if (!cf) return false;
    const uint64_t *occ = occ_bits_const(cf);
    const uint64_t *run = run_bits_const(cf);

    uint64_t occ_pop = 0, run_pop = 0;
    for (uint64_t i = 0; i < cf->num_blocks; i++) {
        occ_pop += __builtin_popcountll(occ[i]);
        run_pop += __builtin_popcountll(run[i]);
    }
    if (occ_pop != run_pop) {
        fprintf(stderr, "VALIDATE FAIL: occ_pop=%lu != run_pop=%lu\n",
                (unsigned long)occ_pop, (unsigned long)run_pop);
        for (uint64_t i = 0; i < cf->num_blocks && i < 4; i++) {
            fprintf(stderr, "  block %lu: occ=0x%016lx run=0x%016lx\n",
                    (unsigned long)i, occ[i], run[i]);
        }
        return false;
    }

    /* Decode every entry in every run to verify counter integrity */
    uint64_t total_decoded = 0;
    uint64_t total_distinct = 0;
    for (uint64_t q = 0; q < cf->num_slots; q++) {
        if (!test_bit(occ, q)) continue;

        uint64_t rk = rank_occ_fast(cf, q);
        uint64_t rend = select_run_fast(cf, rk);
        if (rend >= cf->num_slots) {
            fprintf(stderr, "VALIDATE FAIL: q=%lu rk=%lu rend=%lu >= ns=%lu\n",
                    (unsigned long)q, (unsigned long)rk,
                    (unsigned long)rend, (unsigned long)cf->num_slots);
            return false;
        }

        uint64_t rstart = (rk <= 1) ? 0
            : (select_run_fast(cf, rk - 1) + 1) % cf->num_slots;
        uint64_t pos = rstart;
        uint64_t ns = cf->num_slots;
        uint64_t run_len = (rend >= rstart) ? rend - rstart + 1
                                            : ns - rstart + rend + 1;
        uint64_t consumed = 0;
        while (consumed < run_len) {
            uint64_t saved_pos = pos;
            uint64_t rem, cnt;
            if (!cqf_decode_entry(cf, rend, &pos, &rem, &cnt)) {
                fprintf(stderr, "VALIDATE FAIL: decode_entry at q=%lu pos=%lu rend=%lu\n",
                        (unsigned long)q, (unsigned long)saved_pos,
                        (unsigned long)rend);
                return false;
            }
            consumed += (pos - saved_pos + ns) % ns;
            total_decoded += cnt;
            total_distinct++;
        }
    }

    if (cf->count != UINT64_MAX && total_decoded != cf->count) {
        fprintf(stderr, "VALIDATE FAIL: decoded_total=%lu != count=%lu\n",
                (unsigned long)total_decoded, (unsigned long)cf->count);
        return false;
    }

    if (cf->distinct_count != UINT64_MAX && total_distinct != cf->distinct_count) {
        fprintf(stderr, "VALIDATE FAIL: decoded_distinct=%lu != distinct_count=%lu\n",
                (unsigned long)total_distinct, (unsigned long)cf->distinct_count);
        return false;
    }

    return true;
}

/* ============================================================================
 * Hash helpers (exposed for testing)
 *
 * These decompose a hash the same way as the internal insert/lookup/delete:
 *   quotient = hash >> remainder_bits  (mask with num_slots-1 for the slot)
 *   remainder = hash & ((1 << remainder_bits) - 1)
 * ============================================================================ */

uint64_t cqf_quotient(uint64_t hash, uint8_t remainder_bits)
{
    return hash >> remainder_bits;
}

uint64_t cqf_remainder(uint64_t hash, uint8_t remainder_bits)
{
    return hash & ((1ULL << remainder_bits) - 1);
}
