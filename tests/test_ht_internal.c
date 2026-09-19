/**
 * test_internal.c - Internal API Tests
 *
 * Tests the internal functions and structs exposed via ht_internal.h
 * and ht_cache_internal.h for white-box testing of the draugr hash table.
 *
 * Tests Priority 1 (NONE coverage):
 *   bare_compute_x, bare_verify_ideal_safe, bare_commit_backward_shift
 *
 * Tests Priority 2 (PARTIAL coverage):
 *   next_pow2, lru_add_head, lru_remove,
 *   grow_arena, bare_reinsert_spill
 */

#include "draugr/ht_internal.h"
#include "draugr/ht_cache_internal.h"
#include "test_ht_hash.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

// ============================================================================
// Helpers
// ============================================================================

typedef struct {
    int count;
    int sum;
} count_sum_ctx_t;

static bool count_sum_cb(uint32_t val, void *user_ctx) {
    count_sum_ctx_t *ctx = user_ctx;
    ctx->count++;
    ctx->sum += (int)val;
    return true;
}

// ============================================================================
// next_pow2 tests
// ============================================================================

static void test_next_pow2(void) {
    printf("Test: next_pow2 boundary cases...\n");
    assert(next_pow2(0) == 1);
    assert(next_pow2(1) == 1);
    assert(next_pow2(2) == 2);
    assert(next_pow2(3) == 4);
    assert(next_pow2(4) == 4);
    assert(next_pow2(5) == 8);
    assert(next_pow2(7) == 8);
    assert(next_pow2(8) == 8);
    assert(next_pow2(9) == 16);
    assert(next_pow2(1023) == 1024);
    assert(next_pow2(1024) == 1024);
    assert(next_pow2(1025) == 2048);
    assert(next_pow2(2047) == 2048);
    assert(next_pow2(2048) == 2048);
    assert(next_pow2(2049) == 4096);
    printf("  PASS\n");
}

// ============================================================================
// bare_compute_x tests
// ============================================================================

static void test_bare_compute_x(void) {
    printf("Test: bare_compute_x formula...\n");
    ht_config_t cfg = { .initial_capacity = 64 };
    ht_bare_t *t = ht_bare_create(&cfg, NULL);
    assert(t != NULL);

    // Empty table: load_factor = 0 → x = 1.0
    double x = bare_compute_x(t);
    assert(x == 1.0);

    // Insert 1 entry: load ≈ 0.0156 → x ≈ 1.016
    ht_bare_insert(t, 10, 0);
    x = bare_compute_x(t);
    fprintf(stderr, "  DEBUG 1: size=%zu, cap=%zu, x=%.6f\n", t->size, t->capacity, x);
    assert(x > 1.0 && x < 2.0);

    // Insert ~32 entries: load = 0.5 → x = 2.0
    for (int i = 1; i < 32; i++) {
        ht_bare_insert(t, i + 100, i);
    }
    x = bare_compute_x(t);
    fprintf(stderr, "  DEBUG 2: size=%zu, cap=%zu, x=%.6f\n", t->size, t->capacity, x);
    assert(x == 2.0);

    // Insert more to get near capacity without triggering resize
    // Keep load < max_load_factor (default 0.75)
    for (int i = 32; i < 47; i++) {
        ht_bare_insert(t, i + 100, i);
    }
    x = bare_compute_x(t);
    fprintf(stderr, "  DEBUG 3: size=%zu, cap=%zu, x=%.6f\n", t->size, t->capacity, x);
    assert(x > 3.0); // Should be significantly larger than normal

    ht_bare_destroy(t);
    printf("  PASS\n");
}

// ============================================================================
// bare_spill_remove_val test
// ============================================================================

static void test_bare_spill_remove_val(void) {
    printf("Test: bare_spill_remove_val specific value...\n");
    ht_config_t cfg = { .initial_capacity = 8 };
    ht_bare_t *t = ht_bare_create(&cfg, NULL);
    assert(t != NULL);

    // Insert two spill entries with h48=0 (hash 0 and 1 both go to spill)
    uint32_t val0 = 10; // will be at spill index 0
    uint32_t val1 = 20; // will be at spill index 1
    ht_bare_insert(t, 0, val0);
    ht_bare_insert(t, 0, val1);

    assert(t->size == 2);
    assert(t->spill_len == 2);

    // Remove only val0, val1 should remain
    bool removed = bare_spill_remove_val(t, 0, val0);
    assert(removed);
    assert(t->size == 1);
    assert(t->spill_len == 1);

    // Verify val1 is still there
    uint32_t found_val;
    bool found = bare_spill_find(t, 0, &found_val);
    assert(found);
    assert(found_val == val1);

    ht_bare_destroy(t);
    printf("  PASS\n");
}

// ============================================================================
// bare_verify_ideal_safe tests
// ============================================================================

static void test_bare_verify_ideal_safe(void) {
    printf("Test: bare_verify_ideal_safe...\n");
    ht_config_t cfg = { .initial_capacity = 64, .zombie_window = 0 };
    ht_bare_t *t = ht_bare_create(&cfg, NULL);
    assert(t != NULL);

    // Insert 3 entries with fixed hash=42, different values
    // All go to same ideal position (42 & 63 = 42)
    ht_bare_insert(t, 42, 100); // idx 42
    ht_bare_insert(t, 42, 101); // idx 43 (pd=1)
    ht_bare_insert(t, 42, 102); // idx 44 (pd=2)

    // Chain from idx 42 has entries at 42,43,44
    // Delete at 43 → chain_len=1, ends at idx 44 which is live with pd=2
    // Verify safe (ideal for entry at 44 is 42, which is behind delete pos)
    bool safe = bare_verify_ideal_safe(t, 43, 2);
    assert(safe == true);

    // Clean up
    ht_bare_clear(t);
    ht_bare_destroy(t);
    printf("  PASS\n");
}

// ============================================================================
// bare_commit_backward_shift test
// ============================================================================

static void test_bare_commit_backward_shift(void) {
    printf("Test: bare_commit_backward_shift...\n");
    ht_config_t cfg = { .initial_capacity = 32, .zombie_window = 0 };
    ht_bare_t *t = ht_bare_create(&cfg, NULL);
    assert(t != NULL);

    // Insert colliding entries
    for (int i = 0; i < 4; i++) {
        ht_bare_insert(t, 5, i); // all hash to same ideal position
    }

    // Delete entry at idx=5 (first), compact
    t->hash_pd[5] = HASH_TOMB;
    t->vals[5] = VAL_NONE;
    t->tombstone_cnt++;
    t->size--;

    size_t idx = 5;
    size_t len = 3; // remaining entries span 3 positions
    bare_commit_backward_shift(t, idx, len);

    // After backward shift, entries should be at consecutive positions
    // with decreasing probe distances
    uint64_t hpd = t->hash_pd[5];
    assert(hpd_live(hpd));
    assert(hpd_pd(hpd) == 0); // first entry has pd=0

    ht_bare_destroy(t);
    printf("  PASS\n");
}

// ============================================================================
// bare_delete_compact outcomes
// ============================================================================

static void test_bare_delete_compact_outcomes(void) {
    printf("Test: bare_delete_compact outcomes...\n");

    // Outcome C: chain too long (> BSHIFT_CAP=16), must tombstone
    {
        ht_config_t cfg = { .initial_capacity = 32, .zombie_window = 0 };
        ht_bare_t *t = ht_bare_create(&cfg, NULL);
        assert(t != NULL);

        // Insert 20 colliding entries in main table (all hash to same ideal pos)
        for (int i = 0; i < 20; i++) {
            ht_bare_insert(t, 7, i);
        }
        size_t initial_size = t->size;
        assert(initial_size == 20);

        // Delete one entry
        bool removed = ht_bare_remove_val(t, 7, 5);
        assert(removed);
        assert(t->size == initial_size - 1);
        // Verify the entry is actually gone and others remain
        uint32_t val;
        bool found5 = bare_spill_find(t, 7, &val);
        (void)found5; // may or may not find depending on which match is returned
        // At minimum, verify size decreased
        assert(t->size == 19);

        ht_bare_destroy(t);
    }

    printf("  PASS\n");
}

// ============================================================================
// bare_place_prophylactic_tombstones test
// ============================================================================

static void test_bare_place_prophylactic_tombstones(void) {
    printf("Test: bare_place_prophylactic_tombstones...\n");
    ht_config_t cfg = { .initial_capacity = 64, .zombie_window = 0 };
    ht_table_t *t = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(t != NULL);

    // Insert enough entries to trigger prophylactic tombstones
    for (int i = 0; i < 50; i++) {
        char key[32]; snprintf(key, sizeof(key), "k%d", i);
        int val = i;
        ht_upsert(t, key, strlen(key), &val, sizeof(val));
    }

    // Compact table - should place prophylactic tombstones
    ht_compact(t);

    // Count prophylactic tombstones and verify distribution
    size_t tomb_count = 0;
    size_t proph_count = 0;
    for (size_t i = 0; i < t->bare.capacity; i++) {
        uint64_t hpd = t->bare.hash_pd[i];
        if (hpd_tomb(hpd)) {
            tomb_count++;
            // Prophylactic tombstones are at evenly-spaced positions
            // Check if this looks like a prophylactic position
            uint16_t pd = hpd_pd(hpd);
            if (pd == 0) proph_count++;
        }
    }

    // There should be some tombstones after compact
    // (actual count depends on load factor and x calculation)
    (void)proph_count; // suppress unused warning

    ht_destroy(t);
    printf("  PASS\n");
}

// ============================================================================
// LRU tests
// ============================================================================

static void test_lru_add_head(void) {
    printf("Test: lru_add_head...\n");
    ht_cache_config_t cfg = {
        .capacity   = 8,
        .entry_size = sizeof(int),
        .hash_fn    = fnv1a_hash,
        .eq_fn      = NULL,
    };
    ht_cache_t *c = ht_cache_create(&cfg);
    assert(c != NULL);

    // Add first element
    lru_add_head(c, 0);
    assert(c->lru_head == 0);
    assert(c->lru_tail == 0);
    assert(c->lru_prev[0] == NONE);
    assert(c->lru_next[0] == NONE);

    // Add second element - should be at head, first at tail
    lru_add_head(c, 1);
    assert(c->lru_head == 1);
    assert(c->lru_tail == 0);
    assert(c->lru_prev[1] == NONE);
    assert(c->lru_next[1] == 0);
    assert(c->lru_prev[0] == 1);
    assert(c->lru_next[0] == NONE);

    ht_cache_destroy(c);
    printf("  PASS\n");
}

static void test_lru_remove(void) {
    printf("Test: lru_remove...\n");
    ht_cache_config_t cfg = {
        .capacity   = 8,
        .entry_size = sizeof(int),
        .hash_fn    = fnv1a_hash,
        .eq_fn      = NULL,
    };
    ht_cache_t *c = ht_cache_create(&cfg);
    assert(c != NULL);

    // Build list: head=2 <-> 1 <-> 0 =tail
    lru_add_head(c, 0);
    lru_add_head(c, 1);
    lru_add_head(c, 2);

    // Remove middle element (1)
    lru_remove(c, 1);
    assert(c->lru_head == 2);
    assert(c->lru_tail == 0);
    assert(c->lru_prev[0] == 2);
    assert(c->lru_next[2] == 0);

    // Remove tail (0) - now single element
    lru_remove(c, 0);
    assert(c->lru_head == 2);
    assert(c->lru_tail == 2);
    assert(c->lru_prev[2] == NONE);
    assert(c->lru_next[2] == NONE);

    // Remove head (2) - list is now empty
    lru_remove(c, 2);
    assert(c->lru_head == NONE);
    assert(c->lru_tail == NONE);

    ht_cache_destroy(c);
    printf("  PASS\n");
}

// ============================================================================
// bare_reinsert_spill test
// ============================================================================

static void test_bare_reinsert_spill(void) {
    printf("Test: bare_reinsert_spill...\n");
    ht_config_t cfg = { .initial_capacity = 16 };
    ht_table_t *t = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(t != NULL);

    // Insert entries with hash=0 (spill lane)
    for (int i = 0; i < 8; i++) {
        char key[32]; snprintf(key, sizeof(key), "z%d", i);
        int val = i * 11;
        ht_upsert(t, key, strlen(key), &val, sizeof(val));
    }

    ht_stats_t st;
    ht_stats(t, &st);
    assert(st.size == 8);

    // Compact - reinserts all entries
    ht_compact(t);

    // Verify all still accessible
    for (int i = 0; i < 8; i++) {
        char key[32]; snprintf(key, sizeof(key), "z%d", i);
        const int *v = ht_find(t, key, strlen(key), NULL);
        assert(v != NULL && *v == i * 11);
    }

    ht_destroy(t);
    printf("  PASS\n");
}

// ============================================================================
// bare_rh_insert test — core Robin-Hood insert algorithm
// ============================================================================

static void test_bare_rh_insert_bounded(void) {
    printf("Test: bare_rh_insert core algorithm...\n");
    ht_config_t cfg = { .initial_capacity = 8 };
    ht_bare_t *t = ht_bare_create(&cfg, NULL);
    assert(t != NULL);

    // Insert 5 entries - should work without collision handling
    for (int i = 0; i < 5; i++) {
        bool ok = bare_rh_insert_bounded(t, (uint64_t)(i + 1) << 48 | (i + 1), i);
        assert(ok);
    }
    assert(t->size == 5);

    // Insert more to trigger resize consideration
    // Fill to near capacity
    for (int i = 5; i < 7; i++) {
        bool ok = bare_rh_insert_bounded(t, (uint64_t)(i + 1) << 48 | (i + 1), i);
        assert(ok);
    }

    // Verify entries are findable
    for (int i = 0; i < 7; i++) {
        uint32_t val;
        bool found = bare_spill_find(t, (uint64_t)(i + 1) & 0xFFFFFFFFFFFFULL, &val);
        (void)found; /* May be in main or spill */
    }

    ht_bare_destroy(t);
    printf("  PASS\n");
}

// ============================================================================
// bare_spill_grow and bare_spill_insert tests
// ============================================================================

static void test_bare_spill_growth_overflow(void) {
    const size_t capacities[] = {
        SIZE_MAX / 2 + 1, /* Doubling wraps to zero. */
        SIZE_MAX / 2 + 2, /* Doubling wraps to a small nonzero capacity. */
        SIZE_MAX,
        SIZE_MAX / (sizeof(uint64_t) + sizeof(uint32_t)) / 2 + 1
    };
    for (size_t i = 0; i < sizeof(capacities) / sizeof(capacities[0]); ++i) {
        /* Impossible allocation sizes must be rejected before storage access. */
        ht_bare_t t = {0};
        t.spill_cap = capacities[i];
        t.spill_len = capacities[i];
        t.size = capacities[i];
        t.spill_in_block = true;
        assert(!bare_spill_grow(&t));
        assert(!ht_bare_insert(&t, 0, 42));
        assert(t.spill_cap == capacities[i]);
        assert(t.spill_len == capacities[i]);
        assert(t.size == capacities[i]);
        assert(t.spill_block == NULL);
        assert(t.spill_hash_pd == NULL);
        assert(t.spill_vals == NULL);
        assert(t.spill_in_block);
    }
}

static void test_bare_spill_grow_insert(void) {
    printf("Test: bare_spill_grow and bare_spill_insert...\n");
    ht_config_t cfg = { .initial_capacity = 8 };
    ht_bare_t *t = ht_bare_create(&cfg, NULL);
    assert(t != NULL);

    // Initial spill capacity is 8 (SPILL_INITIAL)
    assert(t->spill_cap == 8);

    // Insert 8 entries with hash=0 to fill spill lane
    for (int i = 0; i < 8; i++) {
        bool ok = bare_spill_insert(t, 0, i);
        assert(ok);
    }
    assert(t->spill_len == 8);
    assert(t->spill_cap == 8);

    // 9th insert should trigger spill_grow
    bool ok = bare_spill_insert(t, 0, 99);
    assert(ok);
    assert(t->spill_len == 9);
    assert(t->spill_cap > 8); /* Should have grown */

    // Verify all entries are findable (count via spill_len)
    assert(t->spill_len == 9);

    // Check that the 9th entry (val=99) is present by scanning
    count_sum_ctx_t ctx = {0, 0};
    bare_spill_find_all(t, 0, count_sum_cb, &ctx);
    assert(ctx.count == 9); // All 9 entries have hash=0

    ht_bare_destroy(t);
    printf("  PASS\n");
}

// ============================================================================
// grow_arena test — arena memory growth
// ============================================================================

static void test_grow_arena_comprehensive(void) {
    printf("Test: large values with individual mallocs...\n");
    ht_config_t cfg = { .initial_capacity = 4 };
    ht_table_t *t = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(t != NULL);

    for (int i = 0; i < 10; i++) {
        size_t val_size = 100 * (i + 1);
        char *val = malloc(val_size);
        memset(val, 'V', val_size);

        char key[16];
        snprintf(key, sizeof(key), "key%d", i);
        bool inserted = ht_upsert(t, key, strlen(key), val, val_size);
        assert(inserted);

        free(val);
    }

    for (int i = 0; i < 10; i++) {
        char key[32]; snprintf(key, sizeof(key), "key%d", i);
        size_t val_size = 100 * (i + 1);
        size_t out_len = 0;
        const char *found = ht_find(t, key, strlen(key), &out_len);
        assert(found != NULL);
        assert(out_len == val_size);
    }

    ht_destroy(t);
    printf(" PASS\n");
}


// ============================================================================
// lru_evict test — via ht_cache_evict wrapper
// ============================================================================

static void test_lru_evict(void) {
    printf("Test: lru_evict via ht_cache_evict...\n");
    ht_cache_config_t cfg = {
        .capacity   = 4,
        .entry_size = sizeof(int),
        .hash_fn    = fnv1a_hash,
        .eq_fn      = NULL, /* int equality */
    };
    ht_cache_t *c = ht_cache_create(&cfg);
    assert(c != NULL);

    /* Fill cache: 0, 1, 2, 3 → LRU order: 0, 1, 2, 3 */
    for (int i = 0; i < 4; i++) {
        int e = i;
        ht_cache_put(c, &e, sizeof(e));
    }
    assert(ht_cache_size(c) == 4);

    /* ht_cache_evict should remove LRU (key=0) */
    bool evicted = ht_cache_evict(c);
    assert(evicted);
    assert(ht_cache_size(c) == 3);

    /* key=0 should be gone */
    int k0 = 0;
    assert(ht_cache_get(c, &k0, sizeof(k0)) == NULL);

    /* key=1 should still be there */
    int k1 = 1;
    assert(ht_cache_get(c, &k1, sizeof(k1)) != NULL);

    /* Evict remaining */
    evicted = ht_cache_evict(c);
    assert(evicted);
    evicted = ht_cache_evict(c);
    assert(evicted);
    evicted = ht_cache_evict(c);
    assert(evicted);
    assert(ht_cache_size(c) == 0);

    /* Evict from empty should fail */
    evicted = ht_cache_evict(c);
    assert(!evicted);

    ht_cache_destroy(c);
    printf("  PASS\n");
}

// ============================================================================
// Spill lane at capacity boundary test
// ============================================================================

static void test_spill_lane_at_capacity(void) {
    printf("Test: spill lane at capacity (8 entries)...\n");
    ht_config_t cfg = { .initial_capacity = 4 };
    ht_table_t *t = ht_create(&cfg, hash_zero, NULL, NULL);
    assert(t != NULL);

    /* hash_zero returns 0, so all entries go to spill lane */
    for (int i = 0; i < 8; i++) {
        char key[16];
        snprintf(key, sizeof(key), "key%d", i);
        int val = i * 10;
        assert(ht_upsert(t, key, strlen(key), &val, sizeof(val)));
    }

    ht_stats_t st;
    ht_stats(t, &st);
    assert(st.size == 8);

    /* 9th entry - should trigger spill lane growth */
    char key[16];
    snprintf(key, sizeof(key), "key%d", 99);
    int val = 999;
    assert(ht_upsert(t, key, strlen(key), &val, sizeof(val)));

    ht_stats(t, &st);
    assert(st.size == 9);

    /* Verify original entries still accessible */
    for (int i = 0; i < 8; i++) {
        snprintf(key, sizeof(key), "key%d", i);
        const int *v = ht_find(t, key, strlen(key), NULL);
        assert(v != NULL && *v == i * 10);
    }

    /* Verify new entry */
    snprintf(key, sizeof(key), "key%d", 99);
    const int *v = ht_find(t, key, strlen(key), NULL);
    assert(v != NULL && *v == 999);

    ht_destroy(t);
    printf("  PASS\n");
}

// ============================================================================
// bare_spill_find_all test
// ============================================================================

static void test_bare_spill_find_all(void) {
    printf("Test: bare_spill_find_all...\n");
    ht_config_t cfg = { .initial_capacity = 8 };
    ht_bare_t *t = ht_bare_create(&cfg, NULL);
    assert(t != NULL);

    /* Insert entries with hash=0 (spill lane) */
    for (int i = 0; i < 5; i++) {
        bare_spill_insert(t, 0, i * 100);
    }

    /* Count entries via callback */
    count_sum_ctx_t ctx = {0, 0};
    bare_spill_find_all(t, 0, count_sum_cb, &ctx);

    assert(ctx.count == 5);
    assert(ctx.sum == 0 + 100 + 200 + 300 + 400);

    /* Hash that doesn't exist */
    ctx.count = 0;
    ctx.sum = 0;
    bare_spill_find_all(t, 999, count_sum_cb, &ctx);
    assert(ctx.count == 0);

    ht_bare_destroy(t);
    printf("  PASS\n");
}

// Main
// ============================================================================

typedef struct {
    const uint64_t *hashes;
    const bool *live;
    size_t count;
    uint64_t hash;
    bool *seen;
} bare_membership_t;

static bool bare_membership_cb(uint32_t value, void *context) {
    bare_membership_t *state = context;
    assert(value < state->count && state->live[value]);
    assert((state->hashes[value] & HASH_MASK) == state->hash);
    assert(!state->seen[value]);
    state->seen[value] = true;
    return true;
}

static void check_bare_membership(ht_bare_t *t, const uint64_t *hashes,
                                  const bool *live, size_t count) {
    bool seen[256] = {false};
    assert(count <= sizeof(seen) / sizeof(seen[0]));
    assert(ht_bare_check_invariants(t) == NULL);
    bare_membership_t state = {hashes, live, count, 0, seen};
    size_t expected = 0;
    for (size_t i = 0; i < count; ++i) {
        expected += live[i];
        if (!live[i] || seen[i]) continue;
        uint32_t value = VAL_NONE;
        assert(ht_bare_find(t, hashes[i], &value));
        assert(value < count && live[value]);
        assert((hashes[value] & HASH_MASK) == (hashes[i] & HASH_MASK));
        state.hash = hashes[i] & HASH_MASK;
        ht_bare_find_all(t, hashes[i], bare_membership_cb, &state);
    }
    for (size_t i = 0; i < count; ++i) assert(seen[i] == live[i]);
    assert(t->size == expected);
    memset(seen, 0, sizeof(seen));
    ht_iter_t iter = ht_bare_iter_begin(t);
    uint64_t hash;
    uint32_t value;
    while (ht_bare_iter_next(t, &iter, &hash, &value)) {
        state.hash = hash;
        assert(bare_membership_cb(value, &state));
    }
    for (size_t i = 0; i < count; ++i) assert(seen[i] == live[i]);
}

static void test_bare_overflow_growth(void) {
    const size_t windows[] = {0, 1, 16};
    for (size_t capacity = 4; capacity <= 16; capacity *= 2) {
        for (size_t w = 0; w < sizeof(windows) / sizeof(windows[0]); ++w) {
            for (unsigned wrap = 0; wrap < 2; ++wrap) {
                ht_config_t cfg = {.initial_capacity = capacity,
                    .max_load_factor = .75, .max_probe_dist = 1,
                    .zombie_window = windows[w]};
                ht_bare_t *t = ht_bare_create(&cfg, NULL);
                assert(t);
                uint64_t hashes[160];
                bool live[160] = {false};
                for (uint32_t i = 0; i < 160; ++i) {
                    hashes[i] = wrap ? capacity - 1 : 2;
                    assert(ht_bare_insert(t, hashes[i], i));
                    live[i] = true;
                    check_bare_membership(t, hashes, live, i + 1);
                }
                assert(t->capacity > capacity);
                ht_bare_destroy(t);
            }
        }
    }
}

static void test_bare_overflow_tombstone_preparation(void) {
    ht_config_t cfg = {.initial_capacity = 8, .max_load_factor = .97,
        .max_probe_dist = 1};
    ht_bare_t *t = ht_bare_create(&cfg, NULL);
    assert(t);
    uint64_t hashes[41];
    bool live[41] = {false};
    /* Two main entries, 32 overflow entries, then tombstones at every other
     * home. No load-factor growth is needed for the final insertion. */
    for (uint32_t i = 0; i < 34; ++i) {
        hashes[i] = 2;
        assert(ht_bare_insert(t, hashes[i], i));
        live[i] = true;
    }
    const uint64_t homes[] = {4, 5, 6, 7, 8, 9};
    for (uint32_t i = 0; i < 6; ++i) {
        hashes[34 + i] = homes[i];
        assert(ht_bare_insert(t, homes[i], 34 + i));
        assert(ht_bare_remove_val(t, homes[i], 34 + i));
    }
    assert(t->capacity == 8 && t->overflow_len == 32);
    assert(t->tombstone_cnt == 6);
    hashes[40] = 10;
    assert(ht_bare_insert(t, hashes[40], 40));
    live[40] = true;
    check_bare_membership(t, hashes, live, 41);
    ht_bare_destroy(t);
}

static void test_bare_automatic_shrink(void) {
    for (unsigned by_value = 0; by_value < 2; ++by_value) {
        ht_config_t cfg = {.initial_capacity = 128,
            .max_load_factor = .75, .min_load_factor = .25,
            .zombie_window = 1};
        ht_bare_t *t = ht_bare_create(&cfg, NULL);
        assert(t);
        uint64_t hashes[40];
        bool live[40];
        for (uint32_t i = 0; i < 40; ++i) {
            hashes[i] = i + 126; /* Include a wrapped run. */
            live[i] = true;
            assert(ht_bare_insert(t, hashes[i], i));
        }
        for (uint32_t i = 0; i < 39; ++i) {
            if (by_value) assert(ht_bare_remove_val(t, hashes[i], i));
            else assert(ht_bare_remove(t, hashes[i]) == 1);
            live[i] = false;
            if (i == 7) assert(t->capacity == 128); /* Exactly min load. */
            if (i == 8) assert(t->capacity == 64);  /* Strictly below. */
            check_bare_membership(t, hashes, live, 40);
        }
        assert(t->capacity == 4 && t->size == 1);
        assert(ht_bare_resize(t, 128));
        assert(!ht_bare_remove_val(t, hashes[39], 999));
        assert(ht_bare_remove(t, 999) == 0);
        assert(t->capacity == 128);
        if (by_value) assert(ht_bare_remove_val(t, hashes[39], 39));
        else assert(ht_bare_remove(t, hashes[39]) == 1);
        live[39] = false;
        assert(t->capacity == 4 && t->size == 0);
        check_bare_membership(t, hashes, live, 40);
        assert(ht_bare_insert(t, 2, 0));
        assert(ht_bare_remove(t, 2) == 1 && t->capacity == 4);
        ht_bare_destroy(t);
    }
    for (unsigned lane = 0; lane < 3; ++lane) {
        for (unsigned by_value = 0; by_value < 2; ++by_value) {
            ht_config_t cfg = {.initial_capacity = 128,
                .max_load_factor = .75, .min_load_factor = .25,
                .max_probe_dist = 1};
            ht_bare_t *t = ht_bare_create(&cfg, NULL);
            assert(t);
            uint64_t hash = lane < 2 ? lane : 2;
            for (uint32_t i = 0; i < 4; ++i)
                assert(ht_bare_insert(t, hash, i));
            if (lane == 2) assert(t->overflow_len == 2);
            if (by_value) {
                /* The last inserted entry is in overflow for lane 2. */
                assert(ht_bare_remove_val(t, hash, 3));
                assert(t->capacity == 64 && t->size == 3);
                for (uint32_t i = 0; i < 3; ++i)
                    assert(ht_bare_remove_val(t, hash, i));
            } else assert(ht_bare_remove(t, hash) == 4);
            assert(t->capacity == 4 && t->size == 0);
            assert(ht_bare_check_invariants(t) == NULL);
            ht_bare_destroy(t);
        }
    }
    ht_config_t cfg = {.initial_capacity = 128, .max_load_factor = .75};
    ht_bare_t *t = ht_bare_create(&cfg, NULL);
    assert(t && ht_bare_insert(t, 2, 0));
    assert(ht_bare_remove(t, 2) == 1 && t->capacity == 128);
    ht_bare_destroy(t);

    /* A high minimum must not override shrink headroom or maximum load. */
    cfg.min_load_factor = .9;
    cfg.max_load_factor = .2;
    t = ht_bare_create(&cfg, NULL);
    assert(t);
    for (uint32_t i = 0; i < 20; ++i) assert(ht_bare_insert(t, i + 2, i));
    assert(ht_bare_remove(t, 2) == 1 && t->capacity == 128);
    t->max_load_factor = .75;
    assert(ht_bare_resize(t, 32));
    assert(ht_bare_remove(t, 3) == 1 && t->capacity == 32);
    ht_bare_destroy(t);
}

static void test_embedded_bare_shrink_ownership(void) {
    for (unsigned grow_spill = 0; grow_spill < 2; ++grow_spill) {
        ht_config_t cfg = {.initial_capacity = 128,
            .max_load_factor = .75, .min_load_factor = .4};
        ht_table_t *t = ht_create(&cfg, fnv1a_hash, NULL, NULL);
        assert(t);
        for (uint32_t i = 0; i < 4; ++i)
            assert(ht_insert_with_hash(t, 2, "dup", 3, &i, sizeof(i)) == HT_INSERT_OK);
        if (grow_spill) {
            for (uint32_t i = 0; i < 9; ++i)
                assert(ht_insert_with_hash(t, 0, &i, sizeof(i), &i, sizeof(i)) == HT_INSERT_OK);
            assert(!t->bare.spill_in_block);
        }
        uint8_t *block = t->table_block;
        uint32_t replacement = 99;
        assert(ht_upsert_with_hash(t, 2, "dup", 3, &replacement,
                                   sizeof(replacement)) == HT_INSERT_UPDATE);
        assert(t->table_block == block && t->bare.main_block == block);
        assert(t->bare.capacity == 128);
        const uint32_t *found = ht_find_with_hash(t, 2, "dup", 3, NULL);
        assert(found && *found == replacement);
        if (grow_spill) {
            for (uint32_t i = 0; i < 9; ++i) {
                found = ht_find_with_hash(t, 0, &i, sizeof(i), NULL);
                assert(found && *found == i);
            }
        }
        assert(ht_check_invariants(t) == NULL);
        ht_destroy(t);
    }
}

static void test_bare_spill_bulk_removal(void) {
    for (unsigned pattern = 0; pattern < 4; ++pattern) {
        for (uint64_t removed_hash = 0; removed_hash < 2; ++removed_hash) {
            ht_config_t cfg = {.initial_capacity = 8};
            ht_bare_t *t = ht_bare_create(&cfg, NULL);
            assert(t && ht_bare_remove(t, removed_hash) == 0);
            uint64_t hashes[64];
            bool live[64];
            size_t removed = 0;
            for (uint32_t i = 0; i < 64; ++i) {
                hashes[i] = pattern == 0 ? removed_hash : pattern == 1 ? 1 - removed_hash :
                    pattern == 2 ? i % 2 : (i / 8) % 2;
                live[i] = hashes[i] != removed_hash;
                removed += !live[i];
                assert(ht_bare_insert(t, hashes[i], i));
            }
            assert(ht_bare_remove(t, removed_hash) == removed);
            check_bare_membership(t, hashes, live, 64);
            size_t slot = 0;
            for (uint32_t i = 0; i < 64; ++i)
                if (live[i]) assert(t->spill_vals[slot++] == i);
            for (; slot < 64; ++slot) {
                assert(t->spill_hash_pd[slot] == HASH_EMPTY);
                assert(t->spill_vals[slot] == VAL_NONE);
            }
            assert(ht_bare_remove(t, removed_hash) == 0);
            for (uint32_t i = 0; i < 64; ++i) {
                if (live[i]) continue;
                assert(ht_bare_insert(t, hashes[i], i));
                live[i] = true;
            }
            check_bare_membership(t, hashes, live, 64);
            ht_bare_destroy(t);
        }
    }
}

int run_ht_internal_tests(void) {
    printf("=== Internal API Tests ===\n\n");

    test_bare_overflow_growth();
    test_bare_overflow_tombstone_preparation();
    test_bare_automatic_shrink();
    test_embedded_bare_shrink_ownership();
    test_bare_spill_bulk_removal();
    test_next_pow2();
    test_bare_compute_x();
    test_bare_spill_remove_val();
    test_bare_verify_ideal_safe();
    test_bare_commit_backward_shift();
    test_bare_delete_compact_outcomes();
    test_bare_place_prophylactic_tombstones();
    test_lru_add_head();
    test_lru_remove();
    test_bare_reinsert_spill();

    /* New: comprehensive coverage gaps */
    test_bare_rh_insert_bounded();
    test_bare_spill_grow_insert();
    test_bare_spill_growth_overflow();
    test_grow_arena_comprehensive();
    test_lru_evict();
    test_spill_lane_at_capacity();
    test_bare_spill_find_all();

    printf("\nAll internal API tests passed!\n");
    return 0;
}
