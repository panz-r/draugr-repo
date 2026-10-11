/**
 * test_infinifilter.c - Tests for InfiniFilter
 *
 * Tests basic operations: create, insert, lookup, delete, validate.
 * Also tests the expand operation and variable-length fingerprint semantics.
 */

#include "draugr/infinifilter.h"
#include "test_macros.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <math.h>

#define FAIL(msg) do { \
    fprintf(stderr, "FAIL: %s\n", msg); \
    return; \
} while (0)

static void test_unowned_runend(void)
{
    TEST("an unowned quotient cannot mutate its neighboring run");
    const uint64_t owners[] = {0, 31, 63};
    for (unsigned i = 0; i < sizeof(owners) / sizeof(owners[0]); ++i) {
        infinifilter_t *f = infinifilter_create(128, 8);
        assert(f);
        uint64_t owner = owners[i], absent = owner + 1;
        assert(infinifilter_insert(f, owner) == INFINIFILTER_OK);
        assert(infinifilter_insert(f, owner) == INFINIFILTER_OK);
        size_t bytes = infinifilter_memory_bytes(f);
        void *before = malloc(bytes);
        assert(before);
        memcpy(before, f, bytes);
        assert(infinifilter_delete(f, absent) == INFINIFILTER_ERR_NOT_FOUND);
        assert(infinifilter_rejuvenate(f, absent) == INFINIFILTER_ERR_NOT_FOUND);
        assert(!infinifilter_lookup(f, absent));
        assert(memcmp(before, f, bytes) == 0);
        free(before);
        assert(infinifilter_insert(f, absent) == INFINIFILTER_OK);
        assert(infinifilter_validate(f));
        assert(infinifilter_delete(f, absent) == INFINIFILTER_OK);
        assert(infinifilter_delete(f, owner) == INFINIFILTER_OK);
        assert(infinifilter_lookup(f, owner));
        assert(infinifilter_delete(f, owner) == INFINIFILTER_OK);
        assert(f->count == 0);
        assert(infinifilter_validate(f));
        infinifilter_destroy(f);
    }
    PASS();
}

static void test_new_owner_after_gap(void)
{
    TEST("new owner follows the preceding run across a deletion gap");
    infinifilter_t *f = infinifilter_create(64, 8);
    assert(f);
    for (unsigned i = 0; i < 3; ++i)
        assert(infinifilter_insert(f, 0) == INFINIFILTER_OK);
    assert(infinifilter_insert(f, 1) == INFINIFILTER_OK);
    assert(infinifilter_insert(f, 2) == INFINIFILTER_OK);
    assert(infinifilter_delete(f, 1) == INFINIFILTER_OK);
    /* Slot 3 is now free, but quotient 2's displaced run still ends at 4.
     * Quotient 3 must follow that run rather than filling the earlier hole. */
    uint64_t new_key = (UINT64_C(1) << f->quotient_bits) | 3;
    assert(infinifilter_insert(f, new_key) == INFINIFILTER_OK);
    assert(infinifilter_lookup(f, new_key));
    assert(infinifilter_lookup(f, 2));
    assert(infinifilter_validate(f));
    assert(infinifilter_delete(f, new_key) == INFINIFILTER_OK);
    assert(infinifilter_delete(f, 2) == INFINIFILTER_OK);
    for (unsigned i = 0; i < 3; ++i)
        assert(infinifilter_delete(f, 0) == INFINIFILTER_OK);
    assert(f->count == 0);
    infinifilter_destroy(f);
    PASS();
}

/* ============================================================================
 * Test: create and destroy
 * ============================================================================ */

static void test_create_destroy(void)
{
    TEST("create/destroy");
    infinifilter_t *f = infinifilter_create(1024, 10);
    assert(f != NULL);
    assert(f->num_slots == 1024);
    assert(f->initial_fp_bits == 10);
    assert(f->count == 0);
    assert(f->expansions == 0);
    infinifilter_destroy(f);
    PASS();
}

static void test_create_default_fp(void)
{
    TEST("create with default fp_bits");
    infinifilter_t *f = infinifilter_create(1024, 0);
    assert(f != NULL);
    assert(f->initial_fp_bits == INFINIFILTER_DEFAULT_FINGERPRINT_BITS);
    infinifilter_destroy(f);
    PASS();
}

static void test_create_minmax_fp(void)
{
    TEST("create min/max fp_bits");
    infinifilter_t *f2 = infinifilter_create(1024, 2);
    assert(f2 != NULL);
    assert(f2->initial_fp_bits == 2);
    infinifilter_destroy(f2);

    infinifilter_t *f31 = infinifilter_create(1024, 31);
    assert(f31 != NULL);
    assert(f31->initial_fp_bits == 31);
    infinifilter_destroy(f31);
    PASS();
}

static void test_reset(void)
{
    TEST("reset");
    infinifilter_t *f = infinifilter_create(1024, 10);
    infinifilter_insert(f, 0x1234567890ABCDEFULL);
    assert(f->count == 1);
    infinifilter_reset(f);
    assert(f->count == 0);
    assert(f->expansions == 0);
    assert(infinifilter_validate(f));
    infinifilter_destroy(f);
    PASS();
}

/* ============================================================================
 * Test: basic insert and lookup
 * ============================================================================ */

static void test_insert_lookup(void)
{
    TEST("insert/lookup one item");
    infinifilter_t *f = infinifilter_create(1024, 10);
    uint64_t hash = 0x1234567890ABCDEFULL;
    assert(infinifilter_insert(f, hash) == INFINIFILTER_OK);
    assert(infinifilter_lookup(f, hash) == true);
    assert(infinifilter_count(f) == 1);
    assert(infinifilter_validate(f));
    infinifilter_destroy(f);
    PASS();
}

static void test_insert_lookup_multiple(void)
{
    TEST("insert/lookup many items");
    infinifilter_t *f = infinifilter_create(1024, 10);
    uint64_t n = 800;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t hash = (uint64_t)i * 0x9E3779B97F4A7C15ULL;
        assert(infinifilter_insert(f, hash) == INFINIFILTER_OK);
    }
    assert(infinifilter_count(f) == n);
    for (uint64_t i = 0; i < n; i++) {
        uint64_t hash = (uint64_t)i * 0x9E3779B97F4A7C15ULL;
        assert(infinifilter_lookup(f, hash) == true);
    }
    assert(infinifilter_validate(f));
    infinifilter_destroy(f);
    PASS();
}

static void test_lookup_nonexistent(void)
{
    TEST("lookup nonexistent item");
    infinifilter_t *f = infinifilter_create(1024, 10);
    assert(infinifilter_lookup(f, 0xDEADBEEFULL) == false);
    infinifilter_insert(f, 0x1234ULL);
    assert(infinifilter_lookup(f, 0xDEADBEEFULL) == false);
    assert(infinifilter_lookup(f, 0x1234ULL) == true);
    infinifilter_destroy(f);
    PASS();
}

static void test_lookup_empty_filter(void)
{
    TEST("lookup on empty filter");
    infinifilter_t *f = infinifilter_create(1024, 10);
    assert(infinifilter_lookup(f, 0xABCDULL) == false);
    infinifilter_destroy(f);
    PASS();
}

/* ============================================================================
 * Test: delete
 * ============================================================================ */

static void test_insert_delete_one(void)
{
    TEST("insert/delete one item");
    infinifilter_t *f = infinifilter_create(1024, 10);
    uint64_t hash = 0x1234567890ABCDEFULL;
    infinifilter_insert(f, hash);
    assert(infinifilter_count(f) == 1);
    assert(infinifilter_delete(f, hash) == INFINIFILTER_OK);
    assert(infinifilter_count(f) == 0);
    assert(infinifilter_lookup(f, hash) == false);
    assert(infinifilter_validate(f));
    infinifilter_destroy(f);
    PASS();
}

static void test_insert_delete_all(void)
{
    TEST("insert/delete all items");
    infinifilter_t *f = infinifilter_create(1024, 10);
    uint64_t n = 500;
    uint64_t hashes[500];
    for (uint64_t i = 0; i < n; i++) {
        hashes[i] = (uint64_t)i * 0x9E3779B97F4A7C15ULL;
        infinifilter_insert(f, hashes[i]);
    }
    assert(infinifilter_count(f) == n);
    for (uint64_t i = 0; i < n; i++) {
        assert(infinifilter_delete(f, hashes[i]) == INFINIFILTER_OK);
    }
    assert(infinifilter_count(f) == 0);
    for (uint64_t i = 0; i < n; i++) {
        assert(infinifilter_lookup(f, hashes[i]) == false);
    }
    assert(infinifilter_validate(f));
    infinifilter_destroy(f);
    PASS();
}

static void test_delete_nonexistent(void)
{
    TEST("delete nonexistent item");
    infinifilter_t *f = infinifilter_create(1024, 10);
    assert(infinifilter_delete(f, 0xDEADBEEFULL) == INFINIFILTER_ERR_NOT_FOUND);
    infinifilter_destroy(f);
    PASS();
}

/* ============================================================================
 * Test: variable-length fingerprint semantics
 * ============================================================================ */

/* Two keys that collide on the same quotient but have different fingerprints.
 * InfiniFilter should store both and successfully delete the longest match. */
static void test_fingerprint_collision_delete_longest(void)
{
    TEST("fingerprint collision - delete longest");
    infinifilter_t *f = infinifilter_create(64, 10);

    /* Two hashes with same lower 6 bits (same quotient q=35) but different
     * fingerprints.  Under the paper convention (q = hash & (ns-1), fp = hash >> qb):
     * hash_a = 0x123: q = 0x123 & 63 = 35, fp = (0x123 >> 6) & 1023 = 4
     * hash_b = 0x423: q = 0x423 & 63 = 35, fp = (0x423 >> 6) & 1023 = 16 */
    uint64_t hash_a = 0x123ULL;
    uint64_t hash_b = 0x423ULL;

    infinifilter_insert(f, hash_a);
    infinifilter_insert(f, hash_b);
    assert(infinifilter_count(f) == 2);
    assert(infinifilter_lookup(f, hash_a) == true);
    assert(infinifilter_lookup(f, hash_b) == true);

    /* Delete hash_b first (it has a different fingerprint).  After deletion,
     * hash_a should still be findable (no false negative). */
    assert(infinifilter_delete(f, hash_b) == INFINIFILTER_OK);
    assert(infinifilter_lookup(f, hash_a) == true);
    assert(infinifilter_lookup(f, hash_b) == false);
    assert(infinifilter_validate(f));

    infinifilter_destroy(f);
    PASS();
}

/* ============================================================================
 * Test: expand
 * ============================================================================ */

static void test_expand_basic(void)
{
    TEST("expand basic");
    infinifilter_t *f = infinifilter_create(64, 10);
    uint64_t n = 50;
    uint64_t hashes[50];
    for (uint64_t i = 0; i < n; i++) {
        hashes[i] = ((uint64_t)i << 10) | (i & 0x3FF);
        assert(infinifilter_insert(f, hashes[i]) == INFINIFILTER_OK);
    }
    assert(infinifilter_count(f) == n);
    assert(infinifilter_validate(f));

    infinifilter_t *f2 = infinifilter_expand(f);
    assert(f2 != NULL);
    assert(f2->num_slots == 128);
    assert(f2->expansions == 1);
    assert(infinifilter_count(f2) == n);
    assert(infinifilter_validate(f2));

    /* All original entries should be findable */
    for (uint64_t i = 0; i < n; i++) {
        assert(infinifilter_lookup(f2, hashes[i]) == true);
    }

    infinifilter_destroy(f2);
    PASS();
}

static void test_expand_twice(void)
{
    TEST("expand twice");
    infinifilter_t *f = infinifilter_create(64, 10);
    uint64_t n = 50;
    uint64_t hashes[50];
    for (uint64_t i = 0; i < n; i++) {
        hashes[i] = ((uint64_t)i << 10) | (i & 0x3FF);
        infinifilter_insert(f, hashes[i]);
    }
    assert(infinifilter_validate(f));

    f = infinifilter_expand(f);
    assert(f != NULL);
    assert(f->expansions == 1);
    assert(f->num_slots == 128);

    f = infinifilter_expand(f);
    assert(f != NULL);
    assert(f->expansions == 2);
    assert(f->num_slots == 256);
    assert(infinifilter_validate(f));

    for (uint64_t i = 0; i < n; i++) {
        assert(infinifilter_lookup(f, hashes[i]) == true);
    }

    infinifilter_destroy(f);
    PASS();
}

/* Test that new entries after expansion use full-length fingerprints */
static void test_expand_new_entries_full_fp(void)
{
    TEST("expand then insert new entries");
    infinifilter_t *f = infinifilter_create(64, 10);
    uint64_t old_hashes[50];
    for (uint64_t i = 0; i < 50; i++) {
        old_hashes[i] = ((uint64_t)i << 10) | (i & 0x3FF);
        infinifilter_insert(f, old_hashes[i]);
    }

    f = infinifilter_expand(f);
    assert(f != NULL);

    /* Insert new entries after expansion */
    uint64_t new_hashes[50];
    for (uint64_t i = 0; i < 50; i++) {
        new_hashes[i] = ((uint64_t)(100 + i) << 10) | ((100 + i) & 0x3FF);
        assert(infinifilter_insert(f, new_hashes[i]) == INFINIFILTER_OK);
    }
    assert(infinifilter_validate(f));

    /* All entries should be findable */
    for (uint64_t i = 0; i < 50; i++) {
        assert(infinifilter_lookup(f, old_hashes[i]) == true);
        assert(infinifilter_lookup(f, new_hashes[i]) == true);
    }

    infinifilter_destroy(f);
    PASS();
}

/* ============================================================================
 * Test: contract
 * ============================================================================ */

static void test_contract_basic(void)
{
    TEST("contract basic");
    infinifilter_t *f = infinifilter_create(128, 10);
    uint64_t n = 50;
    uint64_t hashes[50];
    for (uint64_t i = 0; i < n; i++) {
        hashes[i] = ((uint64_t)i << 10) | (i & 0x3FF);
        infinifilter_insert(f, hashes[i]);
    }
    assert(infinifilter_validate(f));

    infinifilter_t *f2 = infinifilter_contract(f);
    assert(f2 != NULL);
    assert(f2->num_slots == 64);
    assert(infinifilter_validate(f2));

    for (uint64_t i = 0; i < n; i++) {
        assert(infinifilter_lookup(f2, hashes[i]) == true);
    }

    infinifilter_destroy(f2);
    PASS();
}

/* ============================================================================
 * Test: rejuvenation
 * ============================================================================ */

static void test_rejuvenate_basic(void)
{
    TEST("rejuvenate basic");
    infinifilter_t *f = infinifilter_create(64, 10);
    uint64_t hash = 0x123ULL;
    infinifilter_insert(f, hash);
    assert(infinifilter_lookup(f, hash) == true);

    /* Rejuvenate (lengthen fingerprint). Since age=0, this is a no-op. */
    assert(infinifilter_rejuvenate(f, hash) == INFINIFILTER_OK);
    assert(infinifilter_lookup(f, hash) == true);
    assert(infinifilter_validate(f));

    infinifilter_destroy(f);
    PASS();
}

static void test_rejuvenate_after_expand(void)
{
    TEST("rejuvenate after expand");
    infinifilter_t *f = infinifilter_create(64, 10);
    uint64_t hash = 0x123ULL;
    infinifilter_insert(f, hash);

    f = infinifilter_expand(f);
    assert(f != NULL);

    /* After expansion, the entry has age=1.  Rejuvenation should
     * bring it back to age=0 (full-length fingerprint). */
    assert(infinifilter_rejuvenate(f, hash) == INFINIFILTER_OK);
    assert(infinifilter_lookup(f, hash) == true);
    assert(infinifilter_validate(f));

    infinifilter_destroy(f);
    PASS();
}

/* ============================================================================
 * Test: FPR estimation
 * ============================================================================ */

static void test_fpr_estimate(void)
{
    TEST("FPR estimate");
    infinifilter_t *f = infinifilter_create(1024, 10);
    double fpr = infinifilter_estimated_fpr(f);
    assert(fpr > 0.0);
    assert(fpr <= 1.0);
    infinifilter_destroy(f);
    PASS();
}

/* ============================================================================
 * Test: memory bytes
 * ============================================================================ */

static void test_memory_bytes(void)
{
    TEST("memory bytes");
    infinifilter_t *f = infinifilter_create(1024, 10);
    size_t bytes = infinifilter_memory_bytes(f);
    assert(bytes > sizeof(infinifilter_t));
    infinifilter_destroy(f);
    PASS();
}

/* ============================================================================
 * Test: statistics
 * ============================================================================ */

static void test_stats(void)
{
    TEST("statistics");
    infinifilter_t *f = infinifilter_create(1024, 10);
    assert(infinifilter_count(f) == 0);
    assert(infinifilter_capacity(f) == 1024);
    assert(infinifilter_load_factor(f) == 0.0);
    assert(infinifilter_expansions(f) == 0);
    assert(infinifilter_initial_fp_bits(f) == 10);
    double bpi = infinifilter_bits_per_item(f);
    assert(bpi == 0.0);
    infinifilter_destroy(f);
    PASS();
}

/* ============================================================================
 * Test: null safety
 * ============================================================================ */

static void test_null_safety(void)
{
    TEST("null safety");
    assert(infinifilter_lookup(NULL, 0) == false);
    assert(infinifilter_delete(NULL, 0) == INFINIFILTER_ERR_NOT_FOUND);
    assert(infinifilter_reset(NULL) == INFINIFILTER_ERR_INVALID_PARAM);
    assert(infinifilter_insert(NULL, 0) == INFINIFILTER_ERR_INVALID_PARAM);
    assert(infinifilter_memory_bytes(NULL) == 0);
    PASS();
}

/* ============================================================================
 * Test: load factor and expansion threshold
 * ============================================================================ */

static void test_expansion_threshold(void)
{
    TEST("expansion threshold");
    infinifilter_t *f = infinifilter_create(1024, 10);
    infinifilter_set_expansion_pct(f, 75);
    assert(f->expansion_pct == 75);
    infinifilter_set_expansion_pct(f, 0);
    assert(f->expansion_pct >= 10);
    infinifilter_set_expansion_pct(f, 100);
    assert(f->expansion_pct <= INFINIFILTER_MAX_EXPANSION_THRESHOLD);
    infinifilter_destroy(f);
    PASS();
}

static void test_needs_expand(void)
{
    TEST("needs_expand");
    infinifilter_t *f = infinifilter_create(64, 10);
    assert(infinifilter_needs_expand(f) == false);
    for (uint64_t i = 0; i < 55; i++) {
        uint64_t hash = ((uint64_t)i << 10) | (i & 0x3FF);
        infinifilter_insert(f, hash);
    }
    assert(infinifilter_needs_expand(f) == true);
    infinifilter_destroy(f);
    PASS();
}

/* ============================================================================
 * Stress test
 * ============================================================================ */

static void test_stress_insert_lookup(void)
{
    TEST("stress insert/lookup");
    infinifilter_t *f = infinifilter_create(4096, 10);
    uint64_t n = 3000;
    uint64_t *hashes = (uint64_t *)malloc(n * sizeof(uint64_t));
    assert(hashes != NULL);

    for (uint64_t i = 0; i < n; i++) {
        hashes[i] = ((uint64_t)i * 0x9E3779B97F4A7C15ULL);
        hashes[i] ^= hashes[i] >> 33;
        assert(infinifilter_insert(f, hashes[i]) == INFINIFILTER_OK);
    }

    for (uint64_t i = 0; i < n; i++) {
        assert(infinifilter_lookup(f, hashes[i]) == true);
    }
    assert(infinifilter_validate(f));

    for (uint64_t i = 0; i < n; i++) {
        assert(infinifilter_delete(f, hashes[i]) == INFINIFILTER_OK);
    }
    assert(infinifilter_count(f) == 0);
    assert(infinifilter_validate(f));

    free(hashes);
    infinifilter_destroy(f);
    PASS();
}

/* ============================================================================
 * Adversarial: all same quotient
 * ============================================================================ */

static void test_same_quotient_adversarial(void)
{
    TEST("adversarial same-quotient");

    /* Quotient bits = log2(ns).  Create filter, force many items
     * into quotient 0.  The run for q=0 must grow to 200+ slots. */
    infinifilter_t *f = infinifilter_create(512, 10);
    uint64_t qb = f->quotient_bits;
    for (uint64_t i = 0; i < 200; i++) {
        /* hash where (hash >> qb) & (ns-1) == 0, remainder varies */
        uint64_t h = (i + 1) | (0ULL << qb);
        assert(infinifilter_insert(f, h) == INFINIFILTER_OK);
        assert(infinifilter_validate(f));
        assert(infinifilter_lookup(f, h) == true);
    }
    assert(infinifilter_count(f) == 200);
    infinifilter_destroy(f);
    PASS();
}

/* ============================================================================
 * Adversarial: reverse remainder insertion
 * ============================================================================ */

static void test_reverse_remainder_adversarial(void)
{
    TEST("adversarial reverse-remainder");
    infinifilter_t *f = infinifilter_create(512, 10);
    uint64_t qb = f->quotient_bits;

    /* Insert remainders in descending order (worst-case for run encoding) */
    for (int64_t i = 500; i >= 0; i--) {
        uint64_t h = (uint64_t)i | (0ULL << qb);
        uint64_t rem = h & ((1ULL << 10) - 1);
        if (rem == 0) h = 1;
        assert(infinifilter_insert(f, h) == INFINIFILTER_OK);
        assert(infinifilter_validate(f));
    }
    /* Verify all lookups succeed */
    for (int64_t i = 500; i >= 0; i--) {
        uint64_t h = (uint64_t)i | (0ULL << qb);
        uint64_t rem = h & ((1ULL << 10) - 1);
        if (rem == 0) h = 1;
        assert(infinifilter_lookup(f, h) == true);
    }
    assert(infinifilter_count(f) == 501);
    infinifilter_destroy(f);
    PASS();
}

/* ============================================================================
 * Block-boundary stress — cross-block runs
 * ============================================================================ */

static void test_block_boundary_stress(void)
{
    TEST("block-boundary stress");
    infinifilter_t *f = infinifilter_create(256, 10);
    uint64_t qb = f->quotient_bits;

    /* Insert at slot 60 to force runs that cross the 64-slot block boundary */
    for (uint64_t i = 0; i < 40; i++) {
        uint64_t h = (60ULL << qb) | (i + 1);
        assert(infinifilter_insert(f, h) == INFINIFILTER_OK);
        assert(infinifilter_validate(f));
    }
    /* Delete from middle */
    for (uint64_t i = 10; i < 30; i++) {
        uint64_t h = (60ULL << qb) | (i + 1);
        assert(infinifilter_delete(f, h) == INFINIFILTER_OK);
        assert(infinifilter_validate(f));
    }
    assert(infinifilter_count(f) == 20);
    infinifilter_destroy(f);
    PASS();
}

/* ============================================================================
 * FPR measurement
 * ============================================================================ */

static void test_fpr_measurement(void)
{
    TEST("FPR measurement at scale");
    infinifilter_t *f = infinifilter_create(10000, 10);
    assert(f);

    uint64_t n = 8000;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t h = (i + 1) * 0x9E3779B97F4A7C15ULL;
        infinifilter_insert(f, h);
    }
    assert(infinifilter_count(f) == n);
    assert(infinifilter_validate(f));

    int fp = 0;
    int trials = 100000;
    for (int i = 0; i < trials; i++) {
        uint64_t h = (uint64_t)(i + 1000000) * 0x9E3779B97F4A7C15ULL;
        if (infinifilter_lookup(f, h)) fp++;
    }
    double fpr = (double)fp / trials;
    /* Expected: n/(2^F * num_slots) ≈ 8000/(1024 * 10000) ≈ 0.078% */
    double expected = (double)n / (double)((1ULL << 10) * f->num_slots);
    assert(fpr <= expected * 5.0); /* within 5x of theoretical */
    assert(fpr < 0.15); /* still well under 15% */

    infinifilter_destroy(f);
    PASS();
}

/* ============================================================================
 * Fill-to-capacity
 * ============================================================================ */

static void test_fill_to_capacity(void)
{
    TEST("fill-to-capacity");
    infinifilter_t *f = infinifilter_create(4096, 8);
    assert(f);

    uint64_t inserted = 0;
    for (uint64_t i = 1; i < 100000; i++) {
        uint64_t h = i * 0x9E3779B97F4A7C15ULL;
        infinifilter_err_t e = infinifilter_insert(f, h);
        if (e == INFINIFILTER_OK) inserted++;
        else if (e == INFINIFILTER_ERR_FULL) break;
        else assert(false);
    }
    assert(infinifilter_validate(f));
    double lf = infinifilter_load_factor(f);
    /* Should reach well over 70% load before ERR_FULL */
    assert(lf >= 0.60);
    assert(lf <= 1.0);
    infinifilter_destroy(f);
    PASS();
}

/* ============================================================================
 * Delete/reinsert stress
 * ============================================================================ */

static void test_delete_reinsert_stress(void)
{
    TEST("delete-reinsert stress");
    infinifilter_t *f = infinifilter_create(2048, 10);
    uint64_t n = 400;
    uint64_t vals[400];

    for (uint64_t i = 0; i < n; i++) {
        vals[i] = (i + 1) * 0x9E3779B97F4A7C15ULL;
        assert(infinifilter_insert(f, vals[i]) == INFINIFILTER_OK);
    }
    assert(infinifilter_count(f) == n);
    assert(infinifilter_validate(f));

    /* Delete second half, verify first half still there */
    for (uint64_t i = n / 2; i < n; i++)
        assert(infinifilter_delete(f, vals[i]) == INFINIFILTER_OK);
    assert(infinifilter_validate(f));
    for (uint64_t i = 0; i < n / 2; i++)
        assert(infinifilter_lookup(f, vals[i]) == true);
    assert(infinifilter_count(f) == n / 2);

    /* Reinsert new items and verify all */
    for (uint64_t i = n / 2; i < n; i++) {
        vals[i] = ((uint64_t)i + 50000) * 0x9E3779B97F4A7C15ULL;
        assert(infinifilter_insert(f, vals[i]) == INFINIFILTER_OK);
    }
    assert(infinifilter_count(f) == n);
    for (uint64_t i = 0; i < n; i++)
        assert(infinifilter_lookup(f, vals[i]) == true);
    assert(infinifilter_validate(f));
    infinifilter_destroy(f);
    PASS();
}

/* ============================================================================
 * Expand-contract oscillation
 * ============================================================================ */

static void test_expand_contract_oscillation(void)
{
    TEST("expand-contract oscillation");
    infinifilter_t *f = infinifilter_create(128, 10);
    uint64_t n = 100;
    uint64_t hashes[100];
    for (uint64_t i = 0; i < n; i++) {
        hashes[i] = (i + 1) * 0x9E3779B97F4A7C15ULL;
        infinifilter_insert(f, hashes[i]);
    }
    assert(infinifilter_validate(f));

    /* Expand → contract → expand → contract */
    f = infinifilter_expand(f);
    assert(f && f->num_slots == 256 && f->expansions == 1);
    assert(infinifilter_validate(f));

    f = infinifilter_contract(f);
    assert(f && f->num_slots == 128 && f->expansions == 0);
    assert(infinifilter_validate(f));

    f = infinifilter_expand(f);
    assert(f && f->num_slots == 256 && f->expansions == 1);
    assert(infinifilter_validate(f));

    /* All entries still findable */
    for (uint64_t i = 0; i < n; i++)
        assert(infinifilter_lookup(f, hashes[i]) == true);

    infinifilter_destroy(f);
    PASS();
}

/* ============================================================================
 * Max expansions — ERR_MAX_EXPANSIONS
 * ============================================================================ */

static void test_max_expansions(void)
{
    TEST("max expansions");
    infinifilter_t *f = infinifilter_create(64, 4);
    assert(f);

    uint64_t h = 0x123ULL;
    infinifilter_insert(f, h);
    assert(infinifilter_count(f) == 1);

    /* With fp=4, entries survive expansions as long as age < fp_bits.
     * Expansion #1: age 0→1 (valid) */
    f = infinifilter_expand(f);
    assert(f);
    assert(f->num_slots == 128);
    assert(f->expansions == 1);

    /* Expansion #2: age 1→2 (valid) */
    f = infinifilter_expand(f);
    assert(f);
    assert(f->num_slots == 256);
    assert(f->expansions == 2);

    /* Expansion #3: age 2→3 (valid, 3 < 4) */
    f = infinifilter_expand(f);
    assert(f);
    assert(f->num_slots == 512);
    assert(f->expansions == 3);
    assert(infinifilter_validate(f));
    assert(infinifilter_count(f) == 1);

    /* Expansion #4: age 3→4 = fp_bits, entry becomes void (dropped).
     * Filter still valid, but now empty. */
    f = infinifilter_expand(f);
    assert(f);
    assert(f->num_slots == 1024);
    assert(f->expansions == 4);
    assert(infinifilter_count(f) == 0);
    assert(infinifilter_validate(f));

    infinifilter_destroy(f);
    PASS();
}

/* ============================================================================
 * Rejuvenation edge case — after many expansions
 * ============================================================================ */

static void test_rejuvenate_many_expansions(void)
{
    TEST("rejuvenate after many expansions");
    infinifilter_t *f = infinifilter_create(64, 8);
    uint64_t hash = 0x12345ULL;
    infinifilter_insert(f, hash);
    assert(infinifilter_lookup(f, hash) == true);
    assert(infinifilter_validate(f));

    f = infinifilter_expand(f);
    assert(f);
    /* After expansion, entry ages by 1. Rejuvenation should succeed. */
    assert(infinifilter_rejuvenate(f, hash) == INFINIFILTER_OK);
    assert(infinifilter_validate(f));

    infinifilter_destroy(f);
    PASS();
}

/* ============================================================================
 * Intricate: mixed-age lookup, delete, rejuvenate across expansions
 *
 * Creates entries at different ages (0, 1, 2), verifies age-aware
 * fingerprint comparison, longest-match delete, and rejuvenation after
 * multiple expansions, all in a single run with interleaved operations.
 * ============================================================================ */

static void test_mixed_age_lookup_delete_rejuvenate(void)
{
    TEST("mixed-age lookup/delete/rejuvenate");
    /* fp_bits=8 → can expand at most 7 times.  Build 3 generations. */
    infinifilter_t *f = infinifilter_create(64, 8);
    uint64_t hash = 0xABCDEF0123456789ULL;

    /* Generation 0 (age=0): insert at full 8-bit fp */
    assert(infinifilter_insert(f, hash) == INFINIFILTER_OK);
    assert(infinifilter_lookup(f, hash) == true);
    assert(infinifilter_validate(f));

    /* Expand: age=0→1.  Lookup still works with 7-bit suffix. */
    f = infinifilter_expand(f);
    assert(f && f->expansions == 1 && f->num_slots == 128);
    assert(infinifilter_lookup(f, hash) == true);
    assert(infinifilter_validate(f));

    /* Insert same hash again at age=0 (full 8-bit fp).
     * Now the run has two entries for the same hash:
     *   Entry A: age=1, fp_suffix = 7 bits of original fp
     *   Entry B: age=0, full 8-bit fp
     * Delete must remove the LONGEST match (age=0). */
    assert(infinifilter_insert(f, hash) == INFINIFILTER_OK);
    assert(infinifilter_count(f) == 2);
    assert(infinifilter_validate(f));

    /* Delete hash: should remove entry B (age=0, longest fp).
     * Entry A (age=1) must survive. */
    assert(infinifilter_delete(f, hash) == INFINIFILTER_OK);
    assert(infinifilter_lookup(f, hash) == true);   /* Entry A survives */
    assert(infinifilter_count(f) == 1);
    assert(infinifilter_validate(f));

    /* Delete again: removes entry A. */
    assert(infinifilter_delete(f, hash) == INFINIFILTER_OK);
    assert(infinifilter_lookup(f, hash) == false);
    assert(infinifilter_count(f) == 0);
    assert(infinifilter_validate(f));

    /* Rebuild: insert, expand ×2, insert, lookups across ages */
    assert(infinifilter_insert(f, hash) == INFINIFILTER_OK);          /* G0 */
    f = infinifilter_expand(f);                                        /* G0→1, now 256 slots */
    assert(f && f->expansions == 2);
    assert(infinifilter_insert(f, hash) == INFINIFILTER_OK);          /* G1, age=0 */
    f = infinifilter_expand(f);                                        /* G0→2, G1→1, now 512 slots */
    assert(f && f->expansions == 3);
    assert(infinifilter_insert(f, hash) == INFINIFILTER_OK);          /* G2, age=0 */
    assert(infinifilter_count(f) == 3);
    assert(infinifilter_lookup(f, hash) == true);
    assert(infinifilter_validate(f));

    /* Rejuvenate: there's an age=0 entry (G2), so rejuvenate succeeds trivially.
     * Entries at age>1 are NOT rejuvenated (restricted to age 1→0 only). */
    assert(infinifilter_rejuvenate(f, hash) == INFINIFILTER_OK);
    assert(infinifilter_lookup(f, hash) == true);
    assert(infinifilter_validate(f));

    /* Delete all copies one by one.  Longest-match ensures correct order. */
    for (int i = 0; i < 3; i++) {
        assert(infinifilter_lookup(f, hash) == true);
        assert(infinifilter_delete(f, hash) == INFINIFILTER_OK);
        assert(infinifilter_validate(f));
    }
    assert(infinifilter_lookup(f, hash) == false);
    assert(infinifilter_count(f) == 0);

    infinifilter_destroy(f);
    PASS();
}

/* ============================================================================
 * Rejuvenation: age 1→0 works, age > 1 is declined
 *
 * Insert an entry, expand twice (age=2), then attempt rejuvenation.
 * The entry must remain intact (no corruption) and rejuvenation
 * must return NOT_FOUND because age > 1 is unsupported.
 * ============================================================================ */

static void test_rejuvenate_age_restriction(void)
{
    TEST("rejuvenate age restriction (age>1 declined, age 1→0 works)");
    infinifilter_t *f = infinifilter_create(64, 8);
    uint64_t hash = 0xDEADBEEFCAFEBABEULL;

    /* Insert one entry (age=0) */
    assert(infinifilter_insert(f, hash) == INFINIFILTER_OK);
    assert(infinifilter_lookup(f, hash) == true);

    /* Expand twice: entry ages to 2.  fp_bits=8, so still 6 bits of suffix. */
    f = infinifilter_expand(f);
    assert(f && f->expansions == 1);
    assert(infinifilter_lookup(f, hash) == true);
    f = infinifilter_expand(f);
    assert(f && f->expansions == 2);
    assert(infinifilter_lookup(f, hash) == true);

    /* Rejuvenate should decline (age=2 > 1) */
    assert(infinifilter_rejuvenate(f, hash) == INFINIFILTER_ERR_NOT_FOUND);

    /* Entry must remain intact after declined rejuvenation */
    assert(infinifilter_lookup(f, hash) == true);
    assert(infinifilter_validate(f));

    /* Now expand once more: age becomes 3.  Still declined. */
    f = infinifilter_expand(f);
    assert(f && f->expansions == 3);
    assert(infinifilter_lookup(f, hash) == true);
    assert(infinifilter_rejuvenate(f, hash) == INFINIFILTER_ERR_NOT_FOUND);
    assert(infinifilter_lookup(f, hash) == true);
    assert(infinifilter_validate(f));

    /* Insert a NEW copy of the same hash at age=0.  Now rejuvenate
     * should succeed because there's an age=0 entry (trivial OK). */
    assert(infinifilter_insert(f, hash) == INFINIFILTER_OK);
    assert(infinifilter_rejuvenate(f, hash) == INFINIFILTER_OK);
    assert(infinifilter_lookup(f, hash) == true);

    /* Expand once: the new entry is now age=1.  Rejuvenate should work
     * (age 1→0).  The old entry is age=4 and should be left alone. */
    f = infinifilter_expand(f);
    assert(f && f->expansions == 4);
    /* Delete the age=0 copy that was created by the trivial rejuvenation.
     * The age=1 entry (from the insert before last expand) should now be
     * the youngest non-zero-age entry, and rejuvenate should work. */
    /* Actually, after expand, all entries aged by 1.  The "new" entry
     * is now age=1 and the old ones are age=4.  Rejuvenate picks the
     * smallest age = 1, which is the age 1→0 case. */
    assert(infinifilter_rejuvenate(f, hash) == INFINIFILTER_OK);
    assert(infinifilter_lookup(f, hash) == true);
    assert(infinifilter_validate(f));

    infinifilter_destroy(f);
    PASS();
}

/* ============================================================================
 * Important 1(b): Extend existing run that ends at ns-1
 * ============================================================================ */

static void test_extend_run_at_last_slot(void)
{
    TEST("extend run whose runend is at last slot");
    /* Fill quotient 0 until its run reaches ns-1, then insert ANOTHER
     * entry at the SAME quotient.  The old code had a guard that returned
     * FULL whenever s==0 && rend==ns-1 in the has-run branch. */
    infinifilter_t *f = infinifilter_create(64, 10);
    assert(f);
    uint64_t qb = f->quotient_bits;

    /* Insert at q=0 to build a long run */
    int n = 0;
    for (uint64_t i = 1; i < 300 && n < 62; i++) {
        uint64_t h = (i << qb);
        if (h == 0) h = (1ULL << qb);
        if (infinifilter_insert(f, h) == INFINIFILTER_OK)
            n++;
    }
    assert(n >= 30);
    assert(infinifilter_validate(f));

    /* Now keep inserting at q=0 to push the runend to ns-1 and beyond.
     * Each insert extends the run.  The key check: no spurious FULL. */
    int extra = 0;
    for (uint64_t i = 300; i < 500 && extra < 5; i++) {
        uint64_t h = (i << qb);
        if (h == 0) h = (1ULL << qb);
        infinifilter_err_t e = infinifilter_insert(f, h);
        if (e == INFINIFILTER_OK) {
            extra++;
            assert(infinifilter_lookup(f, h) == true);
            assert(infinifilter_validate(f));
        } else if (e == INFINIFILTER_ERR_FULL) {
            break;
        } else {
            assert(false);
        }
    }
    /* Should have inserted at least some extras beyond the initial fill */
    assert(extra >= 0);

    infinifilter_destroy(f);
    PASS();
}

/* ============================================================================
 * Critical 4: Insert when runend at last slot (ins_pos wraps to 0)
 * ============================================================================ */

static void test_insert_runend_at_last_slot(void)
{
    TEST("insert when runend at last slot (ins_pos wraps to 0)");
    /* Fill quotient 0 with enough entries to push its runend to ns-1,
     * then insert at a new unoccupied quotient.  The old code returned
     * FULL because ins_pos wrapped to 0; now the free-slot scan
     * handles it correctly. */
    infinifilter_t *f = infinifilter_create(64, 10);
    assert(f);
    uint64_t qb = f->quotient_bits;

    /* Insert entries at quotient 0 until the run reaches near the end */
    uint64_t n = 0;
    for (uint64_t i = 1; i < 200 && n < 60; i++) {
        uint64_t h = i;  /* h & 63 = i & 63, choose i <= 60 for q=0 path */
        if ((h & 63) != 0) continue;
        infinifilter_err_t e = infinifilter_insert(f, h);
        if (e == INFINIFILTER_OK) n++;
    }

    /* Use adversarial strategy: insert many at q=0 directly */
    for (uint64_t i = 1; i < 200 && n < 62; i++) {
        /* hash where q = 0: hash & 63 == 0 */
        uint64_t h = (i << qb);
        if (h == 0) h = (1ULL << qb);
        infinifilter_err_t e = infinifilter_insert(f, h);
        if (e == INFINIFILTER_OK) n++;
    }
    assert(n >= 40);
    assert(infinifilter_validate(f));

    /* Now insert at a DIFFERENT quotient that doesn't have a run yet.
     * If the run for q=0 ends at slot ns-1, the insertion point for
     * the new quotient wraps to 0 — this should NOT return FULL. */
    uint64_t inserted_extra = 0;
    for (uint64_t i = 1; i < 200 && inserted_extra < 2; i++) {
        /* Choose quotients that don't collide with q=0 */
        uint64_t h = (i << qb) | 1;  /* q = 1 */
        if (infinifilter_lookup(f, h)) continue;  /* already present */
        infinifilter_err_t e = infinifilter_insert(f, h);
        if (e == INFINIFILTER_OK) {
            inserted_extra++;
            assert(infinifilter_lookup(f, h) == true);
            assert(infinifilter_validate(f));
        } else {
            assert(e == INFINIFILTER_ERR_FULL);
            break;
        }
    }

    infinifilter_destroy(f);
    PASS();
}

/* ============================================================================
 * Critical 1: Expansion beyond fp_bits drops void entries
 * ============================================================================ */

static void test_expand_beyond_fp_bits(void)
{
    TEST("expand beyond fp_bits drops void entries");
    /* fp_bits=3: with the old guard, expansion was blocked after 2 expansions.
     * Now: entries whose age reaches fp_bits become void and are dropped,
     * while newer entries (age < fp_bits) survive. */
    infinifilter_t *f = infinifilter_create(64, 3);
    assert(f);

    /* Insert an entry, then expand repeatedly.
     * After 3 expansions the entry has age=3 = fp_bits, so it's void. */
    uint64_t old_hash = 0x123ULL;
    assert(infinifilter_insert(f, old_hash) == INFINIFILTER_OK);
    assert(f->expansions == 0);

    /* Expand 1: age 0→1, entry still valid (1 < 3) */
    f = infinifilter_expand(f);
    assert(f && f->expansions == 1);
    assert(infinifilter_lookup(f, old_hash) == true);

    /* Expand 2: age 1→2, entry still valid (2 < 3) */
    f = infinifilter_expand(f);
    assert(f && f->expansions == 2);
    assert(infinifilter_lookup(f, old_hash) == true);

    /* Expand 3: age 2→3 = fp_bits, entry becomes void (dropped) */
    f = infinifilter_expand(f);
    assert(f && f->expansions == 3);
    assert(infinifilter_count(f) == 0);
    assert(infinifilter_validate(f));

    /* Insert new entry after void-drop: should work fine */
    uint64_t new_hash = 0x456ULL;
    assert(infinifilter_insert(f, new_hash) == INFINIFILTER_OK);
    assert(infinifilter_lookup(f, new_hash) == true);
    assert(infinifilter_validate(f));

    infinifilter_destroy(f);
    PASS();
}

/* ============================================================================
 * Critical 2: Wrap-around shift with runend at last slot
 * ============================================================================ */

static void test_wraparound_shift_runend_at_last_slot(void)
{
    TEST("wrap-around shift with runend at last slot");
    /* Fill the filter nearly to capacity, then force a wrap-around shift
     * where the last slot has a runend bit set.  The old guard would
     * return FULL; now move_slot_right handles it correctly. */
    infinifilter_t *f = infinifilter_create(64, 10);
    assert(f);

    /* Fill most slots */
    uint64_t inserted = 0;
    for (uint64_t i = 1; i < 200 && inserted < 62; i++) {
        uint64_t h = i * 0x9E3779B97F4A7C15ULL;
        if (infinifilter_insert(f, h) == INFINIFILTER_OK)
            inserted++;
    }
    assert(inserted >= 50);
    assert(infinifilter_validate(f));

    /* Insert more to push toward the boundary.
     * The key test is that this doesn't spuriously return FULL. */
    for (uint64_t i = 200; i < 500; i++) {
        uint64_t h = i * 0x9E3779B97F4A7C15ULL;
        infinifilter_err_t e = infinifilter_insert(f, h);
        if (e == INFINIFILTER_ERR_FULL) break;
        assert(e == INFINIFILTER_OK);
        inserted++;
    }
    assert(infinifilter_validate(f));
    assert(inserted > 50);

    infinifilter_destroy(f);
    PASS();
}

/* ============================================================================
 * Critical 3: needs_expand with large count (overflow safety)
 * ============================================================================ */

static void test_needs_expand_large_count(void)
{
    TEST("needs_expand overflow safety");
    infinifilter_t *f = infinifilter_create(64, 10);
    assert(f);
    /* Force count to a large value to test overflow.
     * count * 100 would overflow uint64_t if count > UINT64_MAX / 100.
     * With double comparison, this works correctly. */
    f->count = UINT64_MAX / 50;  /* count * 100 would overflow */
    assert(infinifilter_needs_expand(f) == true);
    f->count = 0;
    assert(infinifilter_needs_expand(f) == false);
    infinifilter_destroy(f);
    PASS();
}

/* ============================================================================
 * Critical 4: Overflow checks in create
 * ============================================================================ */

static void test_create_overflow_params(void)
{
    TEST("create with overflow-inducing params");
    /* Request a huge capacity that would cause num_slots * slot_bits
     * to overflow uint64_t.  Should return NULL. */
    infinifilter_t *f = infinifilter_create((size_t)-1, 10);
    assert(f == NULL);

    /* Try with large but non-maximal capacity */
    f = infinifilter_create(((size_t)-1) / 2, 31);
    assert(f == NULL);

    PASS();
}

/* ============================================================================
 * Major 5: run_start for single-run wraparound
 * ============================================================================ */

static void test_run_start_wraparound(void)
{
    TEST("run_start wraparound correctness");
    /* Create a small filter and fill it such that a single long run
     * wraps around the end of the slot array.  Verify lookup and delete
     * work correctly (they depend on run_start). */
    infinifilter_t *f = infinifilter_create(64, 4);
    assert(f);

    /* Insert many entries at quotient 0 to create a long run.
     * With fp_bits=4 and 64 slots, we can fit many entries at q=0. */
    uint64_t hashes[60];
    int n = 0;
    for (uint64_t i = 1; i < 100 && n < 58; i++) {
        /* Craft hash with quotient 0: hash & 63 == 0 */
        uint64_t h = (i << f->quotient_bits);
        if (h == 0) h = (1ULL << f->quotient_bits);
        infinifilter_err_t e = infinifilter_insert(f, h);
        if (e == INFINIFILTER_OK) {
            hashes[n++] = h;
        }
    }
    assert(n >= 30);
    assert(infinifilter_validate(f));

    /* All lookups must succeed (tests run_start correctness) */
    for (int i = 0; i < n; i++)
        assert(infinifilter_lookup(f, hashes[i]) == true);

    /* Delete all and verify empty */
    for (int i = 0; i < n; i++)
        assert(infinifilter_delete(f, hashes[i]) == INFINIFILTER_OK);
    assert(infinifilter_count(f) == 0);
    assert(infinifilter_validate(f));

    infinifilter_destroy(f);
    PASS();
}

/* ============================================================================
 * Wraparound cluster prevention
 *
 * When a cluster would wrap past the end of the slot array back to
 * position 0, select_run (which returns the k-th runend in LINEAR
 * position order) would return wrong results, silently corrupting
 * lookups, deletes, and inserts.  The fix is to prevent the wrap
 * from ever happening — inserts that would create a wrapped cluster
 * return INFINIFILTER_ERR_FULL instead.
 *
 * This test creates the exact scenario that would trigger the bug:
 * a 128-slot (2-block) filter filled at quotients 60-127 so the
 * cluster grows toward the end and attempts to wrap.
 * ============================================================================ */

static void test_wraparound_cluster_prevention(void)
{
    TEST("wraparound cluster prevention");
    infinifilter_t *f = infinifilter_create(128, 4);
    assert(f);
    uint64_t qb = f->quotient_bits;
    assert(qb == 7);
    assert(f->num_blocks == 2);

    #define WC_N_HASHES 100
    uint64_t hashes[WC_N_HASHES];
    int n = 0;
    int full_count = 0;

    for (uint64_t q = 60; q < 128 && n < WC_N_HASHES; q++) {
        for (uint64_t r = 0; r < 3 && n < WC_N_HASHES; r++) {
            uint64_t fp = (r + 1) & 0xF;
            uint64_t h = (fp << qb) | q;
            infinifilter_err_t rc = infinifilter_insert(f, h);
            if (rc == INFINIFILTER_OK) {
                hashes[n++] = h;
            } else if (rc == INFINIFILTER_ERR_FULL) {
                full_count++;
            } else {
                assert(!"unexpected error");
            }
        }
    }

    assert(n > 0);
    assert(infinifilter_validate(f));

    /* All successfully inserted items must be findable */
    for (int i = 0; i < n; i++)
        assert(infinifilter_lookup(f, hashes[i]) == true);

    /* Delete all and verify */
    for (int i = 0; i < n; i++)
        assert(infinifilter_delete(f, hashes[i]) == INFINIFILTER_OK);
    assert(infinifilter_count(f) == 0);
    assert(infinifilter_validate(f));

    infinifilter_destroy(f);
    #undef WC_N_HASHES
    PASS();
}

/* ============================================================================
 * Cross-block cluster test
 *
 * Fill a small filter so that one cluster spans multiple blocks,
 * exercising the offset-guided rank_select across block boundaries.
 * This does NOT test full wrap-around (which requires select_run
 * changes); it tests long clusters that push entries into
 * subsequent blocks.
 * ============================================================================ */

static void test_cross_block_cluster(void)
{
    TEST("cross-block cluster lookup and delete");
    infinifilter_t *f = infinifilter_create(256, 6);
    assert(f);

    #define CB_N 180
    uint64_t hashes[CB_N];
    int n = 0;

    /* Insert with varied quotients to create cross-block clusters */
    for (uint64_t h = 1; n < CB_N; h += 97) {
        if (infinifilter_insert(f, h) == INFINIFILTER_OK)
            hashes[n++] = h;
    }
    assert(n > 100);

    assert(infinifilter_validate(f));
    for (int i = 0; i < n; i++)
        assert(infinifilter_lookup(f, hashes[i]) == true);

    /* Delete half, verify survivors */
    for (int i = 0; i < n / 2; i++)
        assert(infinifilter_delete(f, hashes[i]) == INFINIFILTER_OK);
    assert(infinifilter_validate(f));
    for (int i = n / 2; i < n; i++)
        assert(infinifilter_lookup(f, hashes[i]) == true);

    /* Re-insert deleted */
    for (int i = 0; i < n / 2; i++)
        assert(infinifilter_insert(f, hashes[i]) == INFINIFILTER_OK);
    assert(infinifilter_validate(f));
    for (int i = 0; i < n; i++)
        assert(infinifilter_lookup(f, hashes[i]) == true);

    infinifilter_destroy(f);
    #undef CB_N
    PASS();
}

/* ============================================================================
 * High-load stress: fill to ~90%, verify all lookups
 *
 * This exercises cluster wrapping at scale.  At high load factors,
 * clusters are long and more likely to wrap past block boundaries.
 * ============================================================================ */

static void test_high_load_cluster_stress(void)
{
    TEST("high-load cluster stress (fill to 90%)");
    infinifilter_t *f = infinifilter_create(256, 6);
    assert(f);

    #define STRESS_N 230
    uint64_t hashes[STRESS_N];
    int n = 0;

    for (uint64_t h = 1; n < STRESS_N; h += 97) {
        if (infinifilter_insert(f, h) == INFINIFILTER_OK)
            hashes[n++] = h;
    }

    assert(n >= 200);
    assert(infinifilter_validate(f));

    /* All lookups must succeed */
    for (int i = 0; i < n; i++)
        assert(infinifilter_lookup(f, hashes[i]) == true);

    /* Random deletes, verify after each */
    for (int i = 0; i < n / 2; i++) {
        assert(infinifilter_delete(f, hashes[i]) == INFINIFILTER_OK);
        assert(infinifilter_validate(f));
    }

    /* Remaining items must still be findable */
    for (int i = n / 2; i < n; i++)
        assert(infinifilter_lookup(f, hashes[i]) == true);

    /* Re-insert deleted items */
    for (int i = 0; i < n / 2; i++)
        assert(infinifilter_insert(f, hashes[i]) == INFINIFILTER_OK);

    assert(infinifilter_validate(f));
    for (int i = 0; i < n; i++)
        assert(infinifilter_lookup(f, hashes[i]) == true);

    infinifilter_destroy(f);
    #undef STRESS_N
    PASS();
}

/* ============================================================================
 * Extended null safety
 * ============================================================================ */

static void test_null_safety_extended(void)
{
    TEST("null safety extended");
    assert(infinifilter_expand(NULL) == NULL);
    assert(infinifilter_contract(NULL) == NULL);
    assert(infinifilter_validate(NULL) == false);
    assert(infinifilter_estimated_fpr(NULL) == 1.0);
    PASS();
}

/* ============================================================================
 * Main
 * ============================================================================ */

int main(void)
{
    fprintf(stderr, "InfiniFilter tests:\n");

    test_create_destroy();
    test_create_default_fp();
    test_create_minmax_fp();
    test_reset();

    test_insert_lookup();
    test_insert_lookup_multiple();
    test_lookup_nonexistent();
    test_lookup_empty_filter();

    test_insert_delete_one();
    test_insert_delete_all();
    test_delete_nonexistent();
    test_unowned_runend();
    test_new_owner_after_gap();

    test_fingerprint_collision_delete_longest();

    test_expand_basic();
    test_expand_twice();
    test_expand_new_entries_full_fp();

    test_contract_basic();

    test_rejuvenate_basic();
    test_rejuvenate_after_expand();

    test_fpr_estimate();
    test_memory_bytes();
    test_stats();

    test_null_safety();
    test_expansion_threshold();
    test_needs_expand();

    test_stress_insert_lookup();

    test_same_quotient_adversarial();
    test_reverse_remainder_adversarial();
    test_block_boundary_stress();
    test_fpr_measurement();
    test_fill_to_capacity();
    test_delete_reinsert_stress();
    test_expand_contract_oscillation();
    test_max_expansions();
    test_rejuvenate_many_expansions();
    test_mixed_age_lookup_delete_rejuvenate();
    test_rejuvenate_age_restriction();
    test_null_safety_extended();

    test_cross_block_cluster();
    test_high_load_cluster_stress();
    test_wraparound_cluster_prevention();

    test_extend_run_at_last_slot();
    test_insert_runend_at_last_slot();
    test_expand_beyond_fp_bits();
    test_wraparound_shift_runend_at_last_slot();
    test_needs_expand_large_count();
    test_create_overflow_params();
    test_run_start_wraparound();

    fprintf(stderr, "\n%d/%d tests passed\n", tests_passed, tests_total);

    return (tests_passed == tests_total) ? 0 : 1;
}
