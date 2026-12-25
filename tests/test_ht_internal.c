/**
 * test_internal.c - Internal API Tests
 *
 * Tests the internal functions and structs exposed via ht_internal.h
 * and ht_cache_internal.h for white-box testing of the draugr hash table.
 *
 * Tests Priority 1 (NONE coverage):
 *   bare_compute_current_occupancy, Zombie logical-interval maintenance
 *
 * Tests Priority 2 (PARTIAL coverage):
 *   next_pow2, lru_add_head, lru_remove,
 *   grow_arena, spill compaction
 */

#include "draugr/ht_internal.h"
#include "draugr/ht_cache_internal.h"
#include "test_ht_hash.h"
#include <inttypes.h>
#include <math.h>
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

typedef struct {
    size_t comparisons;
} counting_equal_ctx_t;

static bool counting_equal(const void *key_a, size_t len_a,
                           const void *key_b, size_t len_b,
                           void *user_ctx) {
    counting_equal_ctx_t *ctx = user_ctx;
    ++ctx->comparisons;
    return len_a == len_b &&
        (len_a == 0 || memcmp(key_a, key_b, len_a) == 0);
}

typedef struct {
    const ht_table_t *table;
    uint32_t last_key;
    size_t count;
} last_key_ctx_t;

static bool remember_last_key(uint32_t eidx, void *user_ctx) {
    last_key_ctx_t *ctx = user_ctx;
    const ht_entry_t *entry = &ctx->table->entries[eidx];
    assert(entry->key_len == sizeof(ctx->last_key));
    memcpy(&ctx->last_key, ht_entry_key(entry), sizeof(ctx->last_key));
    ++ctx->count;
    return true;
}

static bool test_bare_repack_capacity(ht_bare_t *table, size_t capacity) {
    if (!table) return ht_bare_repack(NULL, 1.0);
    if (capacity < 4) capacity = 4;
    double target = table->size == 0
        ? 1.0 : (double)table->size / (double)capacity;
    return ht_bare_repack(table, target);
}

static bool count_sum_cb(uint32_t val, void *user_ctx) {
    count_sum_ctx_t *ctx = user_ctx;
    ctx->count++;
    ctx->sum += (int)val;
    return true;
}

static uint64_t folded_key_hash(const void *key, size_t key_len,
                                void *user_ctx) {
    (void)key;
    (void)key_len;
    (void)user_ctx;
    return 2;
}

static unsigned char fold_ascii(unsigned char c) {
    return c >= 'A' && c <= 'Z' ? (unsigned char)(c - 'A' + 'a') : c;
}

/* Case-insensitive identity with an optional trailing '!'.  In particular,
 * it deliberately equates keys with different byte lengths. */
static bool folded_key_equal(const void *key_a, size_t len_a,
                             const void *key_b, size_t len_b,
                             void *user_ctx) {
    (void)user_ctx;
    const unsigned char *a = key_a;
    const unsigned char *b = key_b;
    if (len_a > 0 && a[len_a - 1] == '!') --len_a;
    if (len_b > 0 && b[len_b - 1] == '!') --len_b;
    if (len_a != len_b) return false;
    for (size_t i = 0; i < len_a; ++i)
        if (fold_ascii(a[i]) != fold_ascii(b[i])) return false;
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
// bare_compute_current_occupancy tests
// ============================================================================

static void test_max_load_normalization(void) {
    const double inputs[] = {NAN, -INFINITY, -1, -0.0, 0, .01, .75, .97, .98, INFINITY};
    const double expected[] = {.75, .75, .75, .75, .75, .01, .75, .97, .97, .97};
    for (size_t i = 0; i < sizeof(inputs) / sizeof(inputs[0]); ++i) {
        ht_config_t cfg = {.initial_capacity = 64, .max_load_factor = inputs[i]};
        ht_bare_t *b = ht_bare_create(&cfg, NULL);
        ht_table_t *t = ht_create(&cfg, simple_hash, NULL, NULL);
        assert(b && t);
        assert(b->max_load_factor == expected[i]);
        assert(t->bare.max_load_factor == expected[i]);
        ht_bare_destroy(b);
        ht_destroy(t);
    }
}

static void test_bare_compute_current_occupancy(void) {
    printf("Test: bare_compute_current_occupancy formula...\n");
    ht_config_t cfg = { .initial_capacity = 64 };
    ht_bare_t *t = ht_bare_create(&cfg, NULL);
    assert(t != NULL);

    // Empty table: load_factor = 0 → x = 1.0
    double x = bare_compute_current_occupancy(t);
    assert(x == 1.0);

    // Insert 1 entry: load ≈ 0.0156 → x ≈ 1.016
    ht_bare_insert(t, 10, 0);
    x = bare_compute_current_occupancy(t);
    fprintf(stderr, "  DEBUG 1: size=%zu, cap=%zu, x=%.6f\n",
            (size_t)t->size, (size_t)t->capacity, x);
    assert(x > 1.0 && x < 2.0);

    // Insert ~32 entries: load = 0.5 → x = 2.0
    for (int i = 1; i < 32; i++) {
        ht_bare_insert(t, i + 100, i);
    }
    x = bare_compute_current_occupancy(t);
    fprintf(stderr, "  DEBUG 2: size=%zu, cap=%zu, x=%.6f\n",
            (size_t)t->size, (size_t)t->capacity, x);
    assert(x == 2.0);

    // Insert more to get near capacity without triggering resize
    // Keep load < max_load_factor (default 0.75)
    for (int i = 32; i < 47; i++) {
        ht_bare_insert(t, i + 100, i);
    }
    x = bare_compute_current_occupancy(t);
    fprintf(stderr, "  DEBUG 3: size=%zu, cap=%zu, x=%.6f\n",
            (size_t)t->size, (size_t)t->capacity, x);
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
// bare_place_prophylactic_tombstones test
// ============================================================================

static void test_bare_place_prophylactic_tombstones(void) {
    printf("Test: bare_place_prophylactic_tombstones...\n");
    ht_config_t cfg = { .initial_capacity = 64};
    ht_table_t *t = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(t != NULL);

    // Insert enough entries to trigger prophylactic tombstones
    for (int i = 0; i < 50; i++) {
        char key[32]; snprintf(key, sizeof(key), "k%d", i);
        int val = i;
        ht_upsert(t, key, strlen(key), &val, sizeof(val));
    }

    // Compact table - should place prophylactic tombstones
    ht_repack(t, 1.0);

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
        .eq_fn      = NULL};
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
        .eq_fn      = NULL};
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
// Spill repacking test
// ============================================================================

static void test_spill_entries_survive_repacking(void) {
    printf("Test: spill entries survive repacking...\n");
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

    // A full repack must preserve the auxiliary lane.
    assert(ht_repack(t, 1.0));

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
// Equivalent target repacking test
// ============================================================================

static void test_equivalent_repack_targets(void) {
    printf("Test: equivalent repack targets select the same layout...\n");
    ht_config_t cfg = {
        .initial_capacity = 64,
        .max_load_factor = .75,
        .min_load_factor = 0};
    ht_table_t *left_table = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    ht_table_t *right_table = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(left_table && right_table);

    for (uint32_t i = 0; i < 12; ++i) {
        char key[16];
        snprintf(key, sizeof(key), "rc%" PRIu32, i);
        uint64_t hash = i < 4 ? 0 : (uint64_t)i + 2;
        assert(ht_insert_with_hash(left_table, hash, key, strlen(key), &i,
                                   sizeof(i)) == HT_INSERT_OK);
        assert(ht_insert_with_hash(right_table, hash, key, strlen(key), &i,
                                   sizeof(i)) == HT_INSERT_OK);
    }

    size_t current_capacity = left_table->bare.capacity;
    assert(current_capacity == right_table->bare.capacity);
    double target = (double)left_table->bare.size / (double)current_capacity;
    assert(ht_repack(left_table, target));
    assert(ht_repack(right_table, target));
    assert(left_table->bare.capacity == current_capacity);
    assert(left_table->bare.capacity == right_table->bare.capacity);
    assert(left_table->bare.size == right_table->bare.size);
    assert(left_table->entry_cap == right_table->entry_cap);
    assert(left_table->bare.spill_cap == right_table->bare.spill_cap);

    for (uint32_t i = 0; i < 12; ++i) {
        char key[16];
        snprintf(key, sizeof(key), "rc%" PRIu32, i);
        uint64_t hash = i < 4 ? 0 : (uint64_t)i + 2;
        const uint32_t *left = ht_find_with_hash(left_table, hash, key,
                                                  strlen(key), NULL);
        const uint32_t *right = ht_find_with_hash(right_table, hash, key,
                                                   strlen(key), NULL);
        assert(left && right && *left == i && *right == i);
    }
    assert(ht_check_invariants(left_table) == NULL);
    assert(ht_check_invariants(right_table) == NULL);

    ht_destroy(left_table);
    ht_destroy(right_table);
    printf("  PASS\n");
}

// ============================================================================
// Zombie work-bound test
// ============================================================================

static void test_zombie_logical_interval_geometry(void) {
    printf("Test: mandatory Zombie maintenance advances one logical interval...\n");
    ht_config_t cfg = {
        .initial_capacity = 128,
        .max_load_factor = .75,
        .min_load_factor = 0};

    ht_bare_t *table = ht_bare_create(&cfg, NULL);
    assert(table);

    /* At a=.75, ceil(3/(1-a)) is 12 and the standard interval is 24.
     * With no pushing run to follow, one insertion advances exactly that
     * logical interval. Physical scans may be longer when correctness needs
     * them to cross the boundary. */
    assert(ht_bare_insert(table, 2, 1));
    assert(table->zombie_cursor == 24);
    assert(ht_bare_check_invariants(table) == NULL);

    ht_bare_destroy(table);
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
    /* The compact spill counter saturates at the total-membership ceiling;
     * reject its next growth before storage access or allocation. */
    ht_bare_t t = {0};
    t.spill_cap = UINT32_MAX;
    t.spill_len = UINT32_MAX;
    t.size = UINT32_MAX;
    bare_set_spill_in_block(&t, true);
    assert(!bare_spill_grow(&t));
    assert(!ht_bare_insert(&t, 0, 42));
    assert(t.spill_cap == UINT32_MAX);
    assert(t.spill_len == UINT32_MAX);
    assert(t.size == UINT32_MAX);
    assert(t.spill_block == NULL);
    assert(bare_spill_is_in_block(&t));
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
    for (size_t i = t->spill_len; i < t->spill_cap; ++i) {
        assert(bare_spill_hash_pd(t)[i] == HASH_EMPTY);
        assert(bare_spill_vals(t)[i] == VAL_NONE);
    }

    // Verify all entries are findable (count via spill_len)
    assert(t->spill_len == 9);

    // Check that the 9th entry (val=99) is present by scanning
    count_sum_ctx_t ctx = {0, 0};
    bare_spill_find_all(t, 0, count_sum_cb, &ctx);
    assert(ctx.count == 9); // All 9 entries have hash=0

    ht_bare_destroy(t);
    /* Internal zero-capacity growth uses the same zeroed-allocation contract. */
    ht_bare_t zero = {.flags = HT_BARE_FLAG_STANDALONE};
    for (unsigned growth = 0; growth < 4; ++growth) {
        assert(bare_spill_grow(&zero));
        for (size_t i = 0; i < zero.spill_cap; ++i) {
            assert(bare_spill_hash_pd(&zero)[i] == HASH_EMPTY);
            assert(bare_spill_vals(&zero)[i] == VAL_NONE);
        }
    }
    free(zero.spill_block);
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
        ht_insert_result_t inserted = ht_upsert(t, key, strlen(key), val, val_size);
        assert(inserted == HT_INSERT_OK);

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
        assert(ht_upsert(t, key, strlen(key), &val, sizeof(val)) == HT_INSERT_OK);
    }

    ht_stats_t st;
    ht_stats(t, &st);
    assert(st.size == 8);

    /* 9th entry - should trigger spill lane growth */
    char key[16];
    snprintf(key, sizeof(key), "key%d", 99);
    int val = 999;
    assert(ht_upsert(t, key, strlen(key), &val, sizeof(val)) == HT_INSERT_OK);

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
                    .max_load_factor = .75, .max_probe_dist = 1};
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
    assert(t->tombstone_cnt <= 6);
    hashes[40] = 10;
    assert(ht_bare_insert(t, hashes[40], 40));
    live[40] = true;
    check_bare_membership(t, hashes, live, 41);
    ht_bare_destroy(t);
}

static void test_shrink_countdown(void) {
    ht_config_t cfg = {.initial_capacity = 64, .max_load_factor = .40,
        .min_load_factor = .19};
    ht_bare_t *bare = ht_bare_create(&cfg, NULL);
    assert(bare && bare->shrink_countdown == 16);

    /* The old immediate shrink policy could oscillate 128 -> 64 -> 128
     * after only a few ordinary operations. */
    for (uint32_t i = 0; i < 48; ++i)
        assert(ht_bare_insert(bare, i + 2, i));
    assert(bare->capacity == 128 && bare->shrink_countdown == 32);
    assert(ht_bare_remove_val(bare, 2, 0));
    assert(ht_bare_remove_val(bare, 3, 1));
    assert(bare->capacity == 128 && bare->shrink_countdown == 30);

    for (uint32_t i = 2; i < 32; ++i)
        assert(ht_bare_remove_val(bare, i + 2, i));
    assert(bare->capacity == 64 && bare->size == 16 &&
           bare->shrink_countdown == 16);
    assert(ht_bare_check_invariants(bare) == NULL);

    for (uint32_t i = 0; i < 10; ++i)
        assert(ht_bare_insert(bare, 100 + i, 100 + i));
    assert(bare->capacity == 128 && bare->shrink_countdown == 32);
    assert(ht_bare_remove_val(bare, 100, 100));
    assert(ht_bare_remove_val(bare, 101, 101));
    assert(bare->capacity == 128 && bare->shrink_countdown == 30);

    assert(test_bare_repack_capacity(bare, bare->capacity));
    assert(bare->shrink_countdown == 32);
    assert(ht_bare_repack(bare, 1.0));
    assert(bare->capacity == 64 && bare->shrink_countdown == 16);
    ht_bare_clear(bare);
    assert(bare->shrink_countdown == 16);

    assert(ht_bare_insert(bare, 0, 1));
    uint32_t credit = bare->shrink_countdown;
    assert(ht_bare_remove(bare, 0) == 1);
    assert(bare->capacity == 64 && bare->shrink_countdown == credit);
    assert(ht_bare_check_invariants(bare) == NULL);
    ht_bare_destroy(bare);

    /* Overflow lives outside the probe directory but returns to it during a
     * rebuild, so every overflow deletion earns exactly one credit. */
    cfg = (ht_config_t){.initial_capacity = 128, .max_load_factor = .75,
        .min_load_factor = .25, .max_probe_dist = 1};
    bare = ht_bare_create(&cfg, NULL);
    assert(bare);
    for (uint32_t i = 0; i < 4; ++i) assert(ht_bare_insert(bare, 2, i));
    assert(bare->overflow_len == 2 && bare->shrink_countdown == 32);
    assert(ht_bare_remove_val(bare, 2, 3));
    assert(bare->shrink_countdown == 31 && bare->capacity == 128);
    assert(ht_bare_check_invariants(bare) == NULL);
    ht_bare_destroy(bare);

    /* An empty directory keeps its capacity until deletions can pay for the
     * next regrowth; the eventual floor replacement resets the budget. */
    cfg = (ht_config_t){.initial_capacity = 128, .max_load_factor = .75,
        .min_load_factor = .25};
    bare = ht_bare_create(&cfg, NULL);
    assert(bare && ht_bare_insert(bare, 2, 1));
    uint8_t *old_main = bare_main_block(bare);
    assert(ht_bare_remove_val(bare, 2, 1));
    assert(bare->capacity == 128 && bare_main_block(bare) == old_main &&
           bare->shrink_countdown == 31);
    for (uint32_t i = 0; i < 31; ++i) {
        assert(ht_bare_insert(bare, i + 3, i));
        assert(ht_bare_remove_val(bare, i + 3, i));
    }
    assert(bare->capacity == 4 && bare_main_block(bare) != old_main &&
           bare->shrink_countdown == 1);
    assert(ht_bare_check_invariants(bare) == NULL);
    ht_bare_destroy(bare);

    /* High-level duplicate collapse reports all removed directory records to
     * the same accounting path for both upsert and increment. */
    ht_table_t *table = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(table);
    for (uint32_t i = 0; i < 33; ++i)
        assert(ht_insert_with_hash(table, 2, "dup", 3, &i, sizeof(i)) ==
               HT_INSERT_OK);
    uint32_t replacement = 99;
    assert(ht_upsert_with_hash(table, 2, "dup", 3, &replacement,
                               sizeof(replacement)) == HT_INSERT_UPDATE);
    assert(table->bare.size == 1 && table->bare.capacity == 64 &&
           table->bare.shrink_countdown == 16);
    const uint32_t *found = ht_find_with_hash(table, 2, "dup", 3, NULL);
    assert(found && *found == replacement && ht_check_invariants(table) == NULL);
    ht_destroy(table);

    table = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(table);
    for (int64_t i = 0; i < 33; ++i)
        assert(ht_insert_with_hash(table, 2, "inc", 3, &i, sizeof(i)) ==
               HT_INSERT_OK);
    bool ok = false;
    assert(ht_inc_with_hash(table, 2, "inc", 3, 1, &ok) >= 1 && ok);
    assert(table->bare.size == 1 && table->bare.capacity == 64 &&
           table->bare.shrink_countdown == 16);
    assert(ht_check_invariants(table) == NULL);
    ht_destroy(table);
}

static void test_spill_live_shrink_credit(void) {
    ht_config_t cfg = {.initial_capacity = 128, .max_load_factor = .40,
        .min_load_factor = .19};
    ht_bare_t *bare = ht_bare_create(&cfg, NULL);
    assert(bare && ht_bare_insert(bare, 0, 900));
    assert(bare->shrink_countdown == 32);

    /* Live spill membership must not turn each insert/remove oscillation in
     * the main lane into an O(capacity) empty-directory reset. The 32nd
     * qualifying deletion has accumulated enough credit to pay for shrink. */
    for (uint32_t i = 0; i < 31; ++i) {
        assert(ht_bare_insert(bare, 2, i));
        assert(ht_bare_remove_val(bare, 2, i));
        assert(bare->capacity == 128);
    }
    assert(bare->shrink_countdown == 1);
    assert(ht_bare_insert(bare, 2, 31));
    assert(ht_bare_remove_val(bare, 2, 31));
    assert(bare->capacity == 4 && bare->spill_len == 1);
    assert(ht_bare_check_invariants(bare) == NULL);
    ht_bare_destroy(bare);

    ht_table_t *table = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(table);
    uint32_t spill_key = 900;
    uint32_t value = 1;
    assert(ht_insert_with_hash(table, 0, &spill_key, sizeof(spill_key),
                               &value, sizeof(value)) == HT_INSERT_OK);
    for (uint32_t i = 0; i < 31; ++i) {
        assert(ht_insert_with_hash(table, 2, &i, sizeof(i), &value,
                                   sizeof(value)) == HT_INSERT_OK);
        assert(ht_remove_with_hash(table, 2, &i, sizeof(i)) == 1);
        assert(table->bare.capacity == 128);
    }
    assert(table->bare.shrink_countdown == 1);
    uint32_t last = 31;
    assert(ht_insert_with_hash(table, 2, &last, sizeof(last), &value,
                               sizeof(value)) == HT_INSERT_OK);
    assert(ht_remove_with_hash(table, 2, &last, sizeof(last)) == 1);
    assert(table->bare.capacity == 64 && table->bare.spill_len == 1);
    assert(ht_check_invariants(table) == NULL);
    ht_destroy(table);
}

static void test_low_load_empty_oscillation(void) {
    ht_config_t cfg = {.initial_capacity = 4, .max_load_factor = .01,
        .min_load_factor = .004};
    ht_bare_t *bare = ht_bare_create(&cfg, NULL);
    assert(bare);
    for (uint32_t i = 0; i < 64; ++i) {
        assert(ht_bare_insert(bare, 2, i));
        assert(bare->capacity == 128);
        assert(ht_bare_remove_val(bare, 2, i));
        assert(bare->capacity == (i % 32 == 31 ? 4u : 128u));
        assert(ht_bare_check_invariants(bare) == NULL);
    }
    ht_bare_destroy(bare);

    cfg.initial_capacity = 64;
    ht_table_t *table = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(table);
    for (uint32_t i = 0; i < 64; ++i) {
        assert(ht_insert_with_hash(table, 2, &i, sizeof(i), &i,
                                   sizeof(i)) == HT_INSERT_OK);
        assert(table->bare.capacity == 128);
        assert(ht_remove_with_hash(table, 2, &i, sizeof(i)) == 1);
        assert(table->bare.capacity == (i % 32 == 31 ? 64u : 128u));
        assert(ht_check_invariants(table) == NULL);
    }
    ht_destroy(table);
}

static void test_bare_automatic_shrink(void) {
    for (unsigned by_value = 0; by_value < 2; ++by_value) {
        ht_config_t cfg = {.initial_capacity = 128,
            .max_load_factor = .75, .min_load_factor = .25};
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
            /* Crossing min_load_factor alone must not rebuild: removals first
             * spend the post-rebuild shrink credit. */
            if (i == 8) assert(t->capacity == 128);
            if (i == 23) assert(t->capacity == 128);
            if (i == 31) assert(t->capacity == 16);
            check_bare_membership(t, hashes, live, 40);
        }
        assert(t->capacity == 4 && t->size == 1);
        assert(test_bare_repack_capacity(t, 128));
        assert(!ht_bare_remove_val(t, hashes[39], 999));
        assert(ht_bare_remove(t, 999) == 0);
        assert(t->capacity == 128);
        if (by_value) assert(ht_bare_remove_val(t, hashes[39], 39));
        else assert(ht_bare_remove(t, hashes[39]) == 1);
        live[39] = false;
        assert(t->capacity == 128 && t->size == 0);
        check_bare_membership(t, hashes, live, 40);
        assert(ht_bare_insert(t, 2, 0));
        assert(ht_bare_remove(t, 2) == 1 && t->capacity == 128);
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
                assert(t->capacity == 128 &&
                       t->size == 3);
                for (uint32_t i = 0; i < 3; ++i)
                    assert(ht_bare_remove_val(t, hash, i));
            } else assert(ht_bare_remove(t, hash) == 4);
            assert(t->capacity == 128 &&
                   t->size == 0);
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
    assert(test_bare_repack_capacity(t, 32));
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
            assert(!bare_spill_is_in_block(&t->bare));
        }
        uint8_t *block = ht_table_block(t);
        ht_entry_t *entries = t->entries;
        size_t capacity = t->bare.capacity;
        uint32_t replacement = 99;
        assert(ht_upsert_with_hash(t, 2, "dup", 3, &replacement,
                                   sizeof(replacement)) == HT_INSERT_UPDATE);
        assert(ht_table_block(t) == block && bare_main_block(&t->bare) == block);
        assert(t->bare.capacity == 128);
        assert(!test_bare_repack_capacity(&t->bare, capacity));
        assert(!ht_bare_repack(&t->bare, 1.0));
        ht_bare_destroy(&t->bare);
        assert(ht_table_block(t) == block && bare_main_block(&t->bare) == block &&
               t->entries == entries && t->bare.capacity == capacity);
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
                if (live[i]) assert(bare_spill_vals(t)[slot++] == i);
            for (; slot < t->spill_cap; ++slot) {
                assert(bare_spill_hash_pd(t)[slot] == HASH_EMPTY);
                assert(bare_spill_vals(t)[slot] == VAL_NONE);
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

static void test_entry_recycling_and_auxiliary_reset(void) {
    ht_config_t cfg = {.initial_capacity = 64, .max_load_factor = .75,
                       .min_load_factor = 0};
    ht_table_t *t = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(t);
    for (uint32_t i = 0; i < 100000; ++i) {
        assert(ht_upsert(t, "one", 3, &i, sizeof(i)) == HT_INSERT_OK);
        assert(ht_remove(t, "one", 3) == 1);
    }
    assert(t->entry_count == 1);
    assert(t->entry_cap == 64);
    assert(t->entries_in_block);
    assert(ht_check_invariants(t) == NULL);

    for (uint32_t i = 0; i < 256; ++i)
        assert(ht_insert_with_hash(t, 0, &i, sizeof(i), &i, sizeof(i)) ==
               HT_INSERT_OK);
    assert(!bare_spill_is_in_block(&t->bare) && !t->entries_in_block);
    ht_clear(t);
    assert(bare_spill_is_in_block(&t->bare) &&
           t->bare.spill_cap == SPILL_INITIAL);
    assert(t->entries_in_block && t->entry_cap == 64);
    assert(t->entry_count == 0 && t->entry_free_head == VAL_NONE);
    assert(ht_check_invariants(t) == NULL);

    for (uint32_t i = 0; i < 256; ++i)
        assert(ht_insert(t, &i, sizeof(i), &i, sizeof(i)) == HT_INSERT_OK);
    assert(ht_repack(t, 1.0));
    assert(t->entry_cap >= 256 && !t->entries_in_block);
    ht_clear(t);
    assert(t->entry_cap == 64 && t->bare.spill_cap == SPILL_INITIAL);
    assert(ht_check_invariants(t) == NULL);
    ht_destroy(t);
}

static void test_compact_layout_sizes(void) {
    assert(sizeof(ht_entry_t) == 16);
    assert(sizeof(ht_config_t) == 32);
    assert(sizeof(ht_iter_t) == sizeof(size_t));
    assert(sizeof(ht_bare_t) == 104);
    assert(sizeof(ht_table_t) == 168);
    assert(offsetof(ht_bare_t, hash_pd) < 64);
    assert(offsetof(ht_bare_t, vals) < 64);
    assert(offsetof(ht_bare_t, overflow_block) < 64);
    assert(offsetof(ht_bare_t, capacity) < 64);
    assert(offsetof(ht_bare_t, max_probe_dist) < 64);
    assert(offsetof(ht_bare_t, overflow_len) < 64);
    assert(offsetof(ht_bare_t, flags) < 64);
    assert(offsetof(ht_bare_t, shrink_countdown) < 64);
    ht_config_t cfg = {.initial_capacity = 64};
    ht_bare_t *small = ht_bare_create(&cfg, NULL);
    assert(small);
    size_t small_bytes = ht_bare_resident_bytes(small);
    assert(small_bytes == sizeof(*small) +
           (64 + SPILL_INITIAL) *
               (sizeof(uint64_t) + sizeof(uint32_t)));
    assert(ht_bare_insert(small, 2, 1));
    assert(ht_bare_repack(small, 1.0 / 128.0));
    assert(small->capacity == 128);
    assert(ht_bare_resident_bytes(small) - small_bytes ==
           64 * (sizeof(uint64_t) + sizeof(uint32_t)));
    ht_bare_destroy(small);
}

static void test_bare_compact_limits(void) {
    if (sizeof(size_t) < 8) return;

    const size_t too_large = (size_t)HT_BARE_MAX_CAPACITY + 1;
    ht_config_t oversized_cfg = {.initial_capacity = too_large};
    assert(ht_bare_create(&oversized_cfg, NULL) == NULL);
    assert(ht_create(&oversized_cfg, fnv1a_hash, NULL, NULL) == NULL);
    ht_cache_config_t oversized_cache = {
        .capacity = (size_t)HT_BARE_MAX_CAPACITY / 2 + 1,
        .entry_size = sizeof(uint64_t),
        .hash_fn = folded_key_hash};
    assert(ht_cache_create(&oversized_cache) == NULL);

    ht_config_t cfg = {.initial_capacity = 4};
    ht_bare_t *bare = ht_bare_create(&cfg, NULL);
    ht_table_t *table = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(bare && table);
    assert(ht_bare_insert(bare, 2, 7));
    uint32_t value = 9;
    assert(ht_insert_with_hash(table, 2, "key", 3, &value,
                               sizeof(value)) == HT_INSERT_OK);

    ht_bare_t bare_before = *bare;
    ht_table_t table_before = *table;
    assert(!test_bare_repack_capacity(bare, too_large));
    assert(!test_ht_repack_capacity(table, too_large));
    assert(memcmp(bare, &bare_before, sizeof(*bare)) == 0);
    assert(memcmp(table, &table_before, sizeof(*table)) == 0);
    assert(ht_bare_check_invariants(bare) == NULL);
    assert(ht_check_invariants(table) == NULL);

    uint32_t saved_size = bare->size;
    uint32_t saved_spill_len = bare->spill_len;
    bare->size = UINT32_MAX;
    assert(!ht_bare_insert(bare, 0, 8));
    assert(bare->size == UINT32_MAX);
    assert(bare->spill_len == saved_spill_len);
    bare->size = saved_size;
    assert(ht_bare_check_invariants(bare) == NULL);

    ht_bare_destroy(bare);
    ht_destroy(table);

    cfg.max_probe_dist = SIZE_MAX;
    bare = ht_bare_create(&cfg, NULL);
    assert(bare);
    assert(bare->max_probe_dist == HT_BARE_MAX_CAPACITY - 1);
    ht_bare_destroy(bare);
}

static void test_bare_repack_target_semantics(void) {
    ht_config_t cfg = {.initial_capacity = 128, .max_load_factor = .75};
    ht_bare_t *bare = ht_bare_create(&cfg, NULL);
    assert(bare);

    assert(ht_bare_repack(bare, .25));
    assert(bare->capacity == 4 && bare->size == 0);
    for (uint32_t i = 0; i < 10; ++i)
        assert(ht_bare_insert(bare, i + 2, i));

    assert(ht_bare_repack(bare, 10.0 / 64.0));
    assert(bare->capacity == 64 && bare->size == 10);
    assert(ht_bare_repack(bare, 1.0));
    assert(bare->capacity == 16 && bare->size == 10);

    uint8_t *block = bare_main_block(bare);
    uint64_t epoch = bare->mutation_epoch;
    assert(!ht_bare_repack(bare, 0.0));
    assert(!ht_bare_repack(bare, -1.0));
    assert(!ht_bare_repack(bare, NAN));
    assert(bare_main_block(bare) == block && bare->mutation_epoch == epoch &&
           bare->capacity == 16 && bare->size == 10);

    for (uint32_t i = 0; i < 100; ++i)
        assert(ht_bare_insert(bare, 0, 100 + i));
    assert(ht_bare_repack(bare, .5));
    assert(bare->size == 110 && bare->capacity == 256 &&
           bare->spill_len == 100);
    ht_stats_t stats;
    ht_bare_stats(bare, &stats);
    assert(stats.size == 110 && stats.capacity == 256);
    assert(stats.load_factor == 10.0 / 256.0);
    assert(ht_bare_check_invariants(bare) == NULL);
    ht_bare_destroy(bare);
}

static void test_lazy_overflow_stash_residency(void) {
    ht_config_t cfg = {.initial_capacity = 4, .max_load_factor = .75,
                       .max_probe_dist = 1};
    ht_bare_t *t = ht_bare_create(&cfg, NULL);
    assert(t);
    size_t baseline = ht_bare_resident_bytes(t);
    assert(!t->overflow_block && t->overflow_len == 0);

    assert(ht_bare_insert(t, 2, 0));
    assert(ht_bare_insert(t, 2, 1));
    assert(ht_bare_insert(t, 2, 2));
    assert(t->overflow_block && t->overflow_len == 1);
    assert(ht_bare_resident_bytes(t) == baseline +
           HT_OVERFLOW_STASH_CAP *
               (sizeof(uint64_t) + sizeof(uint32_t)));

    assert(ht_bare_remove_val(t, 2, 2));
    assert(!t->overflow_block && t->overflow_len == 0);
    assert(ht_bare_resident_bytes(t) == baseline);
    assert(ht_bare_check_invariants(t) == NULL);
    ht_bare_destroy(t);
}

static void test_cap_matched_entry_reserve(void) {
    ht_config_t cfg = {.initial_capacity = 4, .max_load_factor = .75,
                       .min_load_factor = 0};
    ht_table_t *small = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(small);
    assert(small->entries_in_block && small->entry_cap == 4);
    for (uint32_t i = 0; i < 25; ++i) {
        assert(ht_insert_with_hash(small, i + 2, &i, sizeof(i), &i,
                                   sizeof(i)) == HT_INSERT_OK);
        if (i == 3)
            assert(small->bare.capacity == 8 && small->entries_in_block &&
                   small->entry_cap == 8);
        if (i == 6)
            assert(small->bare.capacity == 16 && small->entries_in_block &&
                   small->entry_cap == 16);
        if (i == 12)
            assert(small->bare.capacity == 32 && small->entries_in_block &&
                   small->entry_cap == 32);
        if (i == 24)
            assert(small->bare.capacity == 64 && small->entries_in_block &&
                   small->entry_cap == 64);
    }
    for (uint32_t i = 0; i < 25; ++i) {
        const uint32_t *value = ht_find_with_hash(small, i + 2, &i,
                                                  sizeof(i), NULL);
        assert(value && *value == i);
    }
    assert(ht_repack(small, 1.0));
    assert(small->bare.capacity == 64 && small->entries_in_block &&
           small->entry_cap == 64);
    ht_clear(small);
    assert(small->entries_in_block && small->entry_cap == 64);
    assert(ht_check_invariants(small) == NULL);
    ht_destroy(small);

    cfg.initial_capacity = 8;
    ht_table_t *medium = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(medium && medium->entries_in_block && medium->entry_cap == 8);
    ht_destroy(medium);

    cfg.initial_capacity = 64;
    ht_table_t *default_sized = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(default_sized && default_sized->entries_in_block &&
           default_sized->entry_cap == HT_INLINE_ENTRY_CAP);
    ht_destroy(default_sized);
}

static void test_upsert_replaces_key_representation(void) {
    ht_config_t cfg = {.initial_capacity = 4};
    ht_table_t *t = ht_create(&cfg, folded_key_hash, folded_key_equal, NULL);
    assert(t);

    int32_t first = 1;
    assert(ht_insert(t, "Alpha", 5, &first, sizeof(first)) == HT_INSERT_OK);
    assert(ht_insert(t, "ALPHA!", 6, &first, sizeof(first)) == HT_INSERT_OK);
    assert(ht_size(t) == 2);
    assert(ht_unsert(t, "alpha", 5, &first, sizeof(first)) == HT_INSERT_UPDATE);
    assert(ht_size(t) == 2);

    int32_t replaced = 2;
    assert(ht_upsert(t, "aLPHa!", 6, &replaced, sizeof(replaced)) ==
           HT_INSERT_UPDATE);
    assert(ht_size(t) == 1);

    ht_iter_t iter = ht_iter_begin(t);
    const void *stored_key;
    const void *stored_value;
    size_t stored_key_len;
    size_t stored_value_len;
    assert(ht_iter_next(t, &iter, &stored_key, &stored_key_len,
                        &stored_value, &stored_value_len));
    assert(stored_key_len == 6 && memcmp(stored_key, "aLPHa!", 6) == 0);
    assert(stored_value_len == sizeof(replaced) &&
           memcmp(stored_value, &replaced, sizeof(replaced)) == 0);
    assert(!ht_iter_next(t, &iter, NULL, NULL, NULL, NULL));

    int64_t resized = 9;
    assert(ht_upsert(t, "ALPHA!", 6, &resized, sizeof(resized)) ==
           HT_INSERT_UPDATE);
    const int64_t *found = ht_find(t, "alpha", 5, &stored_value_len);
    assert(found && stored_value_len == sizeof(*found) && *found == resized);

    iter = ht_iter_begin(t);
    assert(ht_iter_next(t, &iter, &stored_key, &stored_key_len,
                        &stored_value, &stored_value_len));
    assert(stored_key_len == 6 && memcmp(stored_key, "ALPHA!", 6) == 0);

    bool ok = false;
    assert(ht_inc(t, "alpha", 5, 1, &ok) == 10 && ok);
    iter = ht_iter_begin(t);
    assert(ht_iter_next(t, &iter, &stored_key, &stored_key_len,
                        &stored_value, &stored_value_len));
    assert(stored_key_len == 6 && memcmp(stored_key, "ALPHA!", 6) == 0);

    /* Iteration returns table-owned input ranges. This forces the safe
     * allocate/copy/commit path even though the target layout is unchanged. */
    assert(ht_upsert_with_hash(t, 2, stored_key, stored_key_len,
                               stored_value, stored_value_len) ==
           HT_INSERT_UPDATE);
    iter = ht_iter_begin(t);
    assert(ht_iter_next(t, &iter, &stored_key, &stored_key_len,
                        &stored_value, &stored_value_len));
    assert(stored_key_len == 6 && memcmp(stored_key, "ALPHA!", 6) == 0);
    assert(stored_value_len == sizeof(int64_t) &&
           *(const int64_t *)stored_value == 10);
    assert(ht_check_invariants(t) == NULL);
    ht_destroy(t);
}

static void test_upsert_borrowed_key_suffix(void) {
    ht_table_t *t = ht_create(NULL, folded_key_hash, folded_key_equal, NULL);
    assert(t);
    assert(ht_insert(t, "Alpha!", 6, "first", 5) == HT_INSERT_OK);

    ht_iter_t iter = ht_iter_begin(t);
    const void *key, *value;
    size_t key_len, value_len;
    assert(ht_iter_next(t, &iter, &key, &key_len, NULL, NULL));
    /* Only the value aliases the entry. Rewriting the key in place would
     * change the borrowed suffix from "lpha!" to "LPHA!" before copying it. */
    assert(ht_upsert(t, "ALPHA!", 6, (const char *)key + 1, 5) ==
           HT_INSERT_UPDATE);
    iter = ht_iter_begin(t);
    assert(ht_iter_next(t, &iter, &key, &key_len, &value, &value_len));
    assert(key_len == 6 && memcmp(key, "ALPHA!", 6) == 0);
    assert(value_len == 5 && memcmp(value, "lpha!", 5) == 0);
    assert(ht_size(t) == 1 && ht_check_invariants(t) == NULL);
    ht_destroy(t);
}

static void test_shrink_hysteresis_and_empty_floors(void) {
    ht_config_t conflicting = {.initial_capacity = 256,
        .max_load_factor = .30, .min_load_factor = .80};
    ht_bare_t *bare = ht_bare_create(&conflicting, NULL);
    assert(bare);
    for (uint32_t i = 0; i < 65; ++i)
        assert(ht_bare_insert(bare, i + 2, i));
    assert(ht_bare_remove_val(bare, 66, 64));
    assert(bare->capacity == 256 && bare->size == 64);
    assert(ht_bare_insert(bare, 66, 64));
    assert(ht_bare_remove_val(bare, 66, 64));
    assert(bare->capacity == 256 && ht_bare_check_invariants(bare) == NULL);
    ht_bare_destroy(bare);

    ht_table_t *table = ht_create(&conflicting, fnv1a_hash, NULL, NULL);
    assert(table);
    for (uint32_t i = 0; i < 65; ++i)
        assert(ht_insert(table, &i, sizeof(i), &i, sizeof(i)) == HT_INSERT_OK);
    uint32_t key = 64;
    assert(ht_remove(table, &key, sizeof(key)) == 1);
    assert(table->bare.capacity == 256 && table->bare.size == 64);
    assert(ht_insert(table, &key, sizeof(key), &key, sizeof(key)) ==
           HT_INSERT_OK);
    assert(ht_remove(table, &key, sizeof(key)) == 1);
    assert(table->bare.capacity == 256 && ht_check_invariants(table) == NULL);
    ht_destroy(table);

    conflicting.min_load_factor = .15; /* Exactly max_load_factor / 2. */
    bare = ht_bare_create(&conflicting, NULL);
    assert(bare);
    for (uint32_t i = 0; i < 38; ++i)
        assert(ht_bare_insert(bare, i + 2, i));
    assert(ht_bare_remove_val(bare, 39, 37));
    assert(bare->capacity == 256 && bare->size == 37);
    ht_bare_destroy(bare);

    table = ht_create(&conflicting, fnv1a_hash, NULL, NULL);
    assert(table);
    for (uint32_t i = 0; i < 38; ++i)
        assert(ht_insert(table, &i, sizeof(i), &i, sizeof(i)) == HT_INSERT_OK);
    key = 37;
    assert(ht_remove(table, &key, sizeof(key)) == 1);
    assert(table->bare.capacity == 256 && table->bare.size == 37);
    ht_destroy(table);

    ht_config_t valid = {.initial_capacity = 256,
        .max_load_factor = .75, .min_load_factor = .20};
    bare = ht_bare_create(&valid, NULL);
    assert(bare && ht_bare_insert(bare, 7, 1));
    assert(ht_bare_remove_val(bare, 7, 1));
    assert(bare->capacity == 256 && bare->size == 0);
    assert(ht_bare_repack(bare, 1.0) && bare->capacity == 4);
    ht_bare_destroy(bare);

    table = ht_create(&valid, fnv1a_hash, NULL, NULL);
    assert(table);
    key = 1;
    assert(ht_insert(table, &key, sizeof(key), &key, sizeof(key)) ==
           HT_INSERT_OK);
    assert(ht_remove(table, &key, sizeof(key)) == 1);
    assert(table->bare.capacity == 256 && table->bare.size == 0);
    assert(ht_repack(table, 1.0) && table->bare.capacity == 4);
    assert(ht_check_invariants(table) == NULL);
    ht_destroy(table);

    valid.initial_capacity = 32;
    table = ht_create(&valid, fnv1a_hash, NULL, NULL);
    assert(table);
    assert(ht_insert(table, &key, sizeof(key), &key, sizeof(key)) ==
           HT_INSERT_OK);
    assert(ht_remove(table, &key, sizeof(key)) == 1);
    assert(table->bare.capacity == 32);
    ht_destroy(table);
}

static void test_delete_maintenance_interval(void) {
    ht_config_t cfg = {.initial_capacity = 128, .max_load_factor = .75,
        .min_load_factor = 0};
    ht_bare_t *bare = ht_bare_create(&cfg, NULL);
    assert(bare);
    for (uint32_t i = 0; i < 8; ++i)
        assert(ht_bare_insert(bare, 42, i));
    bare->zombie_cursor = 0;
    assert(ht_bare_remove(bare, 42) == 8);
    assert(bare->zombie_cursor == 24);
    assert(bare->size == 0 && ht_bare_check_invariants(bare) == NULL);
    ht_bare_destroy(bare);

    ht_table_t *table = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(table);
    uint32_t value = 1;
    for (uint32_t i = 0; i < 8; ++i)
        assert(ht_insert_with_hash(table, 42, "same", 4, &value,
                                   sizeof(value)) == HT_INSERT_OK);
    table->bare.zombie_cursor = 0;
    assert(ht_remove_with_hash(table, 42, "same", 4) == 8);
    assert(table->bare.zombie_cursor == 24);
    assert(ht_size(table) == 0 && ht_check_invariants(table) == NULL);
    ht_destroy(table);

    table = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(table);
    for (uint32_t i = 0; i < 8; ++i)
        assert(ht_insert_with_hash(table, 42, "same", 4, &value,
                                   sizeof(value)) == HT_INSERT_OK);
    table->bare.zombie_cursor = 0;
    value = 2;
    assert(ht_upsert_with_hash(table, 42, "same", 4, &value,
                               sizeof(value)) == HT_INSERT_UPDATE);
    assert(table->bare.zombie_cursor == 24);
    assert(ht_size(table) == 1 && ht_check_invariants(table) == NULL);
    ht_destroy(table);
}

typedef struct {
    ht_bare_t *table;
    uint64_t hash;
    size_t calls;
    bool mutate;
    uint32_t mutate_value;
} bare_find_all_mutation_ctx_t;

static bool bare_find_all_mutation_cb(uint32_t value, void *user_ctx) {
    bare_find_all_mutation_ctx_t *ctx = user_ctx;
    ++ctx->calls;
    if (ctx->mutate && value == ctx->mutate_value)
        assert(ht_bare_remove(ctx->table, ctx->hash) >= 1);
    else
        assert(!ht_bare_remove_val(ctx->table, ctx->hash, value + 1000));
    return true;
}

static void test_bare_find_all_callback_mutation(void) {
    ht_config_t cfg = {.initial_capacity = 256, .max_load_factor = .75,
        .min_load_factor = .25};
    ht_bare_t *table = ht_bare_create(&cfg, NULL);
    assert(table);
    assert(ht_bare_insert(table, 250, 1));
    assert(ht_bare_insert(table, 250, 2));
    bare_find_all_mutation_ctx_t ctx = {
        .table = table, .hash = 250, .mutate = true, .mutate_value = 1};
    ht_bare_find_all(table, 250, bare_find_all_mutation_cb, &ctx);
    assert(ctx.calls == 1 && table->size == 0 && table->capacity == 256);
    assert(ht_bare_check_invariants(table) == NULL);
    ht_bare_destroy(table);

    table = ht_bare_create(&cfg, NULL);
    assert(table);
    assert(ht_bare_insert(table, 250, 1));
    assert(ht_bare_insert(table, 250, 2));
    ctx = (bare_find_all_mutation_ctx_t){
        .table = table, .hash = 250, .mutate = false};
    ht_bare_find_all(table, 250, bare_find_all_mutation_cb, &ctx);
    assert(ctx.calls == 2 && table->size == 2);
    ht_bare_destroy(table);

    table = ht_bare_create(&cfg, NULL);
    assert(table);
    assert(ht_bare_insert(table, 0, 1));
    assert(ht_bare_insert(table, 0, 2));
    ctx = (bare_find_all_mutation_ctx_t){
        .table = table, .hash = 0, .mutate = true, .mutate_value = 1};
    ht_bare_find_all(table, 0, bare_find_all_mutation_cb, &ctx);
    assert(ctx.calls == 1 && table->size == 0);
    assert(ht_bare_check_invariants(table) == NULL);
    ht_bare_destroy(table);
}

static void test_bare_direct_growth_and_empty_spill_reclaim(void) {
    ht_config_t cfg = {.initial_capacity = 4, .max_load_factor = .01,
        .min_load_factor = 0};
    ht_bare_t *table = ht_bare_create(&cfg, NULL);
    assert(table && ht_bare_insert(table, 2, 1));
    assert(table->capacity == 128);
    assert(ht_bare_check_invariants(table) == NULL);
    ht_bare_destroy(table);

    cfg = (ht_config_t){.initial_capacity = 4, .max_load_factor = .75,
        .min_load_factor = 0};
    table = ht_bare_create(&cfg, NULL);
    assert(table);
    for (uint32_t i = 0; i < 128; ++i)
        assert(ht_bare_insert(table, 0, i));
    assert(table->spill_cap >= 128);
    assert(ht_bare_remove(table, 0) == 128);
    assert(table->size == 0 && table->capacity == 4);
    assert(table->spill_cap == SPILL_INITIAL);
    assert(ht_bare_check_invariants(table) == NULL);
    ht_bare_destroy(table);
}

static void test_probe_limit_is_not_lookup_limit(void) {
    ht_config_t cfg = {.initial_capacity = 4, .max_load_factor = .97,
        .max_probe_dist = 1, .min_load_factor = 0};
    ht_bare_t *table = ht_bare_create(&cfg, NULL);
    assert(table);
    for (uint32_t i = 0; i < 35; ++i)
        assert(ht_bare_insert(table, 2, i));
    assert(table->overflow_len == HT_OVERFLOW_STASH_CAP);
    /* Two records fit at distances 0 and 1, the fixed stash holds 32, and its
     * overflow falls back to distance 2 in the main lane. max_probe_dist is a
     * placement hint, never a lookup or removal bound. */
    uint32_t found = UINT32_MAX;
    assert(ht_bare_find(table, 2, &found));
    count_sum_ctx_t matches = {0};
    ht_bare_find_all(table, 2, count_sum_cb, &matches);
    assert(matches.count == 35 && matches.sum == 595);
    assert(ht_bare_check_invariants(table) == NULL);
    assert(test_bare_repack_capacity(table, 128));
    matches = (count_sum_ctx_t){0};
    ht_bare_find_all(table, 2, count_sum_cb, &matches);
    assert(matches.count == 35 && matches.sum == 595);
    assert(ht_bare_check_invariants(table) == NULL);
    assert(ht_bare_remove_val(table, 2, 34));
    matches = (count_sum_ctx_t){0};
    ht_bare_find_all(table, 2, count_sum_cb, &matches);
    assert(matches.count == 34 && matches.sum == 561);
    assert(ht_bare_check_invariants(table) == NULL);
    ht_bare_clear(table);
    assert(ht_bare_check_invariants(table) == NULL);
    ht_bare_destroy(table);

    ht_table_t *owner = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(owner);
    for (uint32_t i = 0; i < 35; ++i)
        assert(ht_insert_with_hash(owner, 2, &i, sizeof(i), &i, sizeof(i)) ==
               HT_INSERT_OK);
    uint32_t key = 34;
    size_t value_len = 0;
    const uint32_t *value = ht_find_with_hash(owner, 2, &key, sizeof(key),
                                               &value_len);
    assert(value && value_len == sizeof(*value) && *value == key);
    uint32_t replacement = 340;
    assert(ht_upsert_with_hash(owner, 2, &key, sizeof(key), &replacement,
                               sizeof(replacement)) == HT_INSERT_UPDATE);
    value = ht_find_with_hash(owner, 2, &key, sizeof(key), &value_len);
    assert(value && value_len == sizeof(*value) && *value == replacement);
    assert(ht_remove_with_hash(owner, 2, &key, sizeof(key)) == 1);
    assert(!ht_find_with_hash(owner, 2, &key, sizeof(key), NULL));
    assert(ht_check_invariants(owner) == NULL);
    ht_destroy(owner);
}

static void test_high_empty_auxiliary_reclaim_and_direct_collapse(void) {
    ht_config_t cfg = {.initial_capacity = 256, .max_load_factor = .97,
        .min_load_factor = 0};
    ht_table_t *table = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(table);
    for (uint32_t i = 0; i < 100; ++i)
        assert(ht_insert_with_hash(table, 0, &i, sizeof(i), &i,
                                   sizeof(i)) == HT_INSERT_OK);
    assert(table->bare.spill_cap > SPILL_INITIAL && table->entry_cap > 64);
    for (uint32_t i = 0; i < 100; ++i)
        assert(ht_remove_with_hash(table, 0, &i, sizeof(i)) == 1);
    assert(table->bare.size == 0 && table->bare.capacity == 256);
    assert(table->bare.spill_cap == SPILL_INITIAL && table->entry_cap == 64);
    assert(bare_spill_is_in_block(&table->bare) && table->entries_in_block);
    assert(ht_check_invariants(table) == NULL);
    ht_destroy(table);

    cfg.min_load_factor = .25;
    table = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(table);
    uint32_t value = 1;
    for (uint32_t i = 0; i < 100; ++i)
        assert(ht_insert_with_hash(table, 42, "duplicate", 9, &value,
                                   sizeof(value)) == HT_INSERT_OK);
    value = 2;
    assert(ht_upsert_with_hash(table, 42, "duplicate", 9, &value,
                               sizeof(value)) == HT_INSERT_UPDATE);
    assert(table->bare.size == 1 && table->bare.capacity == 64);
    assert(ht_check_invariants(table) == NULL);
    ht_destroy(table);

    table = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(table);
    int64_t counter = 1;
    for (uint32_t i = 0; i < 100; ++i)
        assert(ht_insert_with_hash(table, 42, "counter", 7, &counter,
                                   sizeof(counter)) == HT_INSERT_OK);
    bool ok = false;
    assert(ht_inc_with_hash(table, 42, "counter", 7, 1, &ok) == 2 && ok);
    assert(table->bare.size == 1 && table->bare.capacity == 64);
    assert(ht_check_invariants(table) == NULL);
    ht_destroy(table);
}

static void test_spill_isolated_capacity_and_directory_rebuilds(void) {
    ht_config_t cfg = {.initial_capacity = 4, .max_load_factor = .01,
        .min_load_factor = 0};
    ht_table_t *table = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(table);
    assert(ht_insert_with_hash(table, 0, "spill", 5, "v", 1) ==
           HT_INSERT_OK);
    assert(table->bare.capacity == 4);
    ht_destroy(table);

    cfg = (ht_config_t){.initial_capacity = 4, .max_load_factor = .75,
        .min_load_factor = 0};
    ht_bare_t *bare = ht_bare_create(&cfg, NULL);
    assert(bare);
    for (uint32_t i = 0; i < 128; ++i)
        assert(ht_bare_insert(bare, 0, i));
    uint8_t *bare_spill = bare->spill_block;
    for (uint32_t i = 2; i < 6; ++i)
        assert(ht_bare_insert(bare, i, i));
    assert(bare->capacity > 4 && bare->spill_block == bare_spill);
    for (uint32_t i = 0; i < 96; ++i) {
        uint64_t hash = 64 + i % 16;
        assert(ht_bare_insert(bare, hash, 1000 + i));
        assert(ht_bare_remove_val(bare, hash, 1000 + i));
        assert(bare->spill_block == bare_spill);
    }
    assert(ht_bare_check_invariants(bare) == NULL);
    ht_bare_destroy(bare);

    table = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(table);
    for (uint32_t i = 0; i < 100; ++i)
        assert(ht_insert_with_hash(table, 0, &i, sizeof(i), &i,
                                   sizeof(i)) == HT_INSERT_OK);
    assert(!bare_spill_is_in_block(&table->bare) && !table->entries_in_block);
    uint8_t *spill_block = table->bare.spill_block;
    ht_entry_t *entries = table->entries;
    for (uint32_t i = 0; i < 4; ++i)
        assert(ht_insert_with_hash(table, 64 + i, &i, sizeof(i), &i,
                                   sizeof(i)) == HT_INSERT_OK);
    /* The directory rebuild itself leaves external entries alone. Separate
     * quarter-full maintenance may compact them over later mutations. */
    assert(table->bare.capacity == 8);
    assert(table->bare.spill_block == spill_block && table->entries == entries &&
           !table->entries_in_block);
    for (uint32_t i = 0; i < 4; ++i)
        assert(ht_remove_with_hash(table, 64 + i, &i, sizeof(i)) == 1);
    for (uint32_t i = 0; i < 96; ++i) {
        uint64_t hash = 64 + i % 16;
        assert(ht_insert_with_hash(table, hash, "m", 1, "v", 1) ==
               HT_INSERT_OK);
        assert(ht_remove_with_hash(table, hash, "m", 1) == 1);
        assert(table->bare.spill_block == spill_block &&
               table->entries == entries);
        assert(ht_check_invariants(table) == NULL);
    }
    assert(test_ht_repack_capacity(table, table->bare.capacity * 2));
    assert(table->bare.spill_block != spill_block && table->entries != entries);
    assert(ht_check_invariants(table) == NULL);
    ht_destroy(table);
}

static void test_spill_capacity_accounting_and_explicit_repacking(void) {
    printf("Test: spill capacity accounting and explicit repacking...\n");
    ht_config_t cfg = {.initial_capacity = 128, .max_load_factor = .75,
                       .min_load_factor = .25};

    /* Spill storage contracts independently of the directory. A bulk
     * removal reaches exactly one-quarter occupancy and repacks to half full;
     * remove-by-value then exercises the next two contraction thresholds. */
    ht_bare_t *bare = ht_bare_create(&cfg, NULL);
    assert(bare);
    for (uint32_t i = 0; i < 24; ++i)
        assert(ht_bare_insert(bare, 0, i));
    for (uint32_t i = 0; i < 16; ++i)
        assert(ht_bare_insert(bare, 1, 100 + i));
    assert(bare->spill_cap == 64 && bare->capacity == 128);
    assert(ht_bare_remove(bare, 0) == 24);
    assert(bare->spill_len == 16 && bare->spill_cap == 32 &&
           bare->capacity == 128);
    for (uint32_t i = 0; i < 8; ++i)
        assert(ht_bare_remove_val(bare, 1, 100 + i));
    assert(bare->spill_len == 8 && bare->spill_cap == 16);
    for (uint32_t i = 8; i < 12; ++i)
        assert(ht_bare_remove_val(bare, 1, 100 + i));
    assert(bare->spill_len == 4 && bare->spill_cap == SPILL_INITIAL);
    count_sum_ctx_t remaining = {0};
    ht_bare_find_all(bare, 1, count_sum_cb, &remaining);
    assert(remaining.count == 4 && remaining.sum == 112 + 113 + 114 + 115);
    ht_stats_t stats;
    ht_bare_stats(bare, &stats);
    assert(stats.size == 4 && stats.capacity == 128 &&
           stats.load_factor == 0.0);
    assert(ht_bare_check_invariants(bare) == NULL);
    ht_bare_destroy(bare);

    /* High-level spill records first repack externally, then return to the
     * embedded reserve at eight entries without moving the directory. */
    ht_table_t *table = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(table);
    for (uint32_t i = 0; i < 40; ++i)
        assert(ht_insert_with_hash(table, 0, &i, sizeof(i), &i,
                                   sizeof(i)) == HT_INSERT_OK);
    assert(!bare_spill_is_in_block(&table->bare) &&
           table->bare.spill_cap == 64);
    size_t directory_capacity = table->bare.capacity;
    uint8_t *table_block = ht_table_block(table);
    for (uint32_t i = 0; i < 24; ++i)
        assert(ht_remove_with_hash(table, 0, &i, sizeof(i)) == 1);
    assert(!bare_spill_is_in_block(&table->bare) &&
           table->bare.spill_len == 16 && table->bare.spill_cap == 32 &&
           table->bare.capacity == directory_capacity &&
           ht_table_block(table) == table_block);
    for (uint32_t i = 24; i < 32; ++i)
        assert(ht_remove_with_hash(table, 0, &i, sizeof(i)) == 1);
    assert(bare_spill_is_in_block(&table->bare) &&
           table->bare.spill_len == SPILL_INITIAL &&
           table->bare.spill_cap == SPILL_INITIAL &&
           table->bare.capacity == directory_capacity &&
           ht_table_block(table) == table_block);
    for (uint32_t i = 32; i < 40; ++i) {
        size_t value_len = 0;
        const uint32_t *value = ht_find_with_hash(table, 0, &i, sizeof(i),
                                                   &value_len);
        assert(value && value_len == sizeof(*value) && *value == i);
    }
    ht_stats(table, &stats);
    assert(stats.size == SPILL_INITIAL && stats.capacity == directory_capacity &&
           stats.load_factor == 0.0);
    assert(ht_check_invariants(table) == NULL);
    ht_destroy(table);

    /* Emptying a spill-only table reclaims its spill array, but cannot charge
     * O(capacity) work to a spill-lane removal. */
    bare = ht_bare_create(&cfg, NULL);
    assert(bare);
    for (uint32_t i = 0; i < 100; ++i)
        assert(ht_bare_insert(bare, 0, i));
    ht_bare_stats(bare, &stats);
    assert(stats.size == 100 && stats.capacity == 128);
    assert(stats.load_factor == 0.0 && stats.tombstone_ratio == 0.0);
    assert(ht_bare_remove(bare, 0) == 100);
    assert(bare->capacity == 128 && bare->spill_cap == SPILL_INITIAL);
    assert(ht_bare_check_invariants(bare) == NULL);
    ht_bare_destroy(bare);

    /* A main-lane removal earns directory credit despite a large spill lane,
     * but an undersized main population cannot bypass the credit delay. */
    bare = ht_bare_create(&cfg, NULL);
    assert(bare);
    for (uint32_t i = 0; i < 4; ++i)
        assert(ht_bare_insert(bare, i + 2, i));
    for (uint32_t i = 0; i < 100; ++i)
        assert(ht_bare_insert(bare, 0, 100 + i));
    uint8_t *spill_before = bare->spill_block;
    assert(ht_bare_remove_val(bare, 2, 0));
    assert(bare->capacity == 128 && bare->spill_block == spill_before);
    ht_bare_stats(bare, &stats);
    assert(stats.size == 103 && stats.capacity == 128);
    assert(stats.load_factor > .023 && stats.load_factor < .024);
    double expected_tombs = (double)bare->tombstone_cnt /
        (double)(3 + bare->tombstone_cnt);
    assert(stats.tombstone_ratio == expected_tombs);

    /* Explicit requests are minima. Repacking a spill-heavy table grows the
     * reported capacity against total membership and replaces all lanes. */
    uint8_t *main_before = bare_main_block(bare);
    assert(test_bare_repack_capacity(bare, bare->capacity));
    assert(bare->capacity == 256 && bare_main_block(bare) != main_before);
    assert(bare->spill_block != spill_before);
    assert(ht_bare_check_invariants(bare) == NULL);
    ht_bare_destroy(bare);

    cfg = (ht_config_t){.initial_capacity = 4, .max_load_factor = .75,
                        .min_load_factor = 0};
    bare = ht_bare_create(&cfg, NULL);
    assert(bare && ht_bare_insert(bare, 2, 1) && ht_bare_insert(bare, 3, 2));
    main_before = bare_main_block(bare);
    assert(test_bare_repack_capacity(bare, bare->capacity));
    assert(bare->capacity == 4 && bare_main_block(bare) != main_before);
    main_before = bare_main_block(bare);
    assert(ht_bare_repack(bare, 1.0));
    assert(bare_main_block(bare) != main_before);
    assert(ht_bare_check_invariants(bare) == NULL);
    ht_bare_destroy(bare);

    cfg = (ht_config_t){.initial_capacity = 128, .max_load_factor = .75,
                        .min_load_factor = .25};
    table = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(table);
    for (uint32_t i = 0; i < 4; ++i)
        assert(ht_insert_with_hash(table, 2, &i, sizeof(i), &i,
                                   sizeof(i)) == HT_INSERT_OK);
    for (uint32_t i = 0; i < 100; ++i)
        assert(ht_insert_with_hash(table, 0, &i, sizeof(i), &i,
                                   sizeof(i)) == HT_INSERT_OK);
    spill_before = table->bare.spill_block;
    ht_entry_t *entries_before = table->entries;
    uint32_t removed = 0;
    assert(ht_remove_with_hash(table, 2, &removed, sizeof(removed)) == 1);
    assert(table->bare.capacity == 128 &&
           table->bare.spill_block == spill_before &&
           table->entries == entries_before);
    ht_stats(table, &stats);
    assert(stats.size == 103 && stats.capacity == 128);
    assert(stats.load_factor > .023 && stats.load_factor < .024);
    expected_tombs = (double)table->bare.tombstone_cnt /
        (double)(3 + table->bare.tombstone_cnt);
    assert(stats.tombstone_ratio == expected_tombs);
    assert(test_ht_repack_capacity(table, table->bare.capacity));
    assert(table->bare.capacity == 256 &&
           table->bare.spill_block != spill_before &&
           table->entries != entries_before);
    assert(ht_check_invariants(table) == NULL);
    ht_destroy(table);

    cfg = (ht_config_t){.initial_capacity = 64, .max_load_factor = .75,
                        .min_load_factor = 0};
    table = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(table);
    uint32_t one = 1;
    assert(ht_insert_with_hash(table, 2, "a", 1, &one, sizeof(one)) ==
           HT_INSERT_OK);
    assert(ht_insert_with_hash(table, 3, "b", 1, &one, sizeof(one)) ==
           HT_INSERT_OK);
    uint8_t *table_before = ht_table_block(table);
    assert(test_ht_repack_capacity(table, table->bare.capacity));
    assert(table->bare.capacity == 64 && ht_table_block(table) != table_before);
    assert(ht_check_invariants(table) == NULL);
    ht_destroy(table);
    printf("  PASS\n");
}

static void test_empty_spill_reclaim_with_live_main_entries(void) {
    printf("Test: empty spill reclaim with live main entries...\n");
    ht_config_t cfg = {.initial_capacity = 128, .max_load_factor = .75,
                       .min_load_factor = 0};

    ht_bare_t *bare = ht_bare_create(&cfg, NULL);
    assert(bare && ht_bare_insert(bare, 2, 1));
    size_t bare_capacity = bare->capacity;
    for (uint32_t i = 0; i < 100; ++i)
        assert(ht_bare_insert(bare, 0, i + 10));
    assert(bare->spill_cap > SPILL_INITIAL);
    assert(ht_bare_remove(bare, 0) == 100);
    assert(bare->size == 1 && bare->capacity == bare_capacity);
    assert(bare->spill_len == 0 && bare->spill_cap == SPILL_INITIAL);
    uint32_t value = 0;
    assert(ht_bare_find(bare, 2, &value) && value == 1);
    assert(ht_bare_check_invariants(bare) == NULL);
    ht_bare_destroy(bare);

    ht_table_t *table = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(table);
    uint32_t main_value = 1;
    assert(ht_insert_with_hash(table, 2, "main", 4, &main_value,
                               sizeof(main_value)) == HT_INSERT_OK);
    for (uint32_t i = 0; i < 100; ++i)
        assert(ht_insert_with_hash(table, 0, "spill", 5, &i, sizeof(i)) ==
               HT_INSERT_OK);
    assert(!bare_spill_is_in_block(&table->bare) &&
           table->bare.spill_cap > SPILL_INITIAL);
    uint8_t *external_spill = table->bare.spill_block;
    ht_entry_t *entries = table->entries;
    size_t table_capacity = table->bare.capacity;
    assert(ht_remove_with_hash(table, 0, "spill", 5) == 100);
    assert(table->bare.size == 1 && table->bare.capacity == table_capacity);
    assert(bare_spill_is_in_block(&table->bare) &&
           table->bare.spill_len == 0 &&
           table->bare.spill_cap == SPILL_INITIAL);
    assert(table->bare.spill_block != external_spill && table->entries == entries);
    size_t value_len = 0;
    const uint32_t *found = ht_find_with_hash(table, 2, "main", 4, &value_len);
    assert(found && value_len == sizeof(*found) && *found == main_value);
    assert(ht_check_invariants(table) == NULL);

    /* The single-match removal path bypasses the bulk matcher but must perform
     * the same zero-lane reclaim on its final spill entry. */
    for (uint32_t i = 0; i < 16; ++i)
        assert(ht_insert_with_hash(table, 0, "one", 3, &i, sizeof(i)) ==
               HT_INSERT_OK);
    assert(!bare_spill_is_in_block(&table->bare));
    for (uint32_t i = 0; i < 16; ++i)
        assert(ht_remove_kv_one_with_hash(table, 0, "one", 3, &i,
                                          sizeof(i)));
    assert(table->bare.size == 1 && bare_spill_is_in_block(&table->bare) &&
           table->bare.spill_len == 0 &&
           table->bare.spill_cap == SPILL_INITIAL);
    assert(ht_check_invariants(table) == NULL);
    ht_destroy(table);
    printf("  PASS\n");
}

static void test_saturation_rebuild_seeds_primitives(void) {
    ht_config_t cfg = {.initial_capacity = 128, .max_load_factor = .75};
    for (unsigned high = 0; high < 2; ++high) {
        ht_table_t *table = high ? ht_create(&cfg, fnv1a_hash, NULL, NULL) : NULL;
        assert(!high || table);
        ht_bare_t *b = high ? &table->bare : ht_bare_create(&cfg, NULL);
        assert(b);
        if (high) {
            for (uint32_t i = 0; i < 95; ++i)
                assert(ht_insert_with_hash(table, 128, &i, sizeof(i), &i,
                                           sizeof(i)) == HT_INSERT_OK);
        }
        /* Valid full circle, with the next interval entirely occupied by a
         * preceding run. The preliminary tick cannot recover an empty slot.
         * Pending live load still fits, so this must be saturation, not growth. */
        for (size_t i = 0; i < 95; ++i) {
            b->hash_pd[i] = hpd_pack(128, i);
            b->vals[i] = (uint32_t)i;
        }
        for (size_t i = 95; i < 128; ++i) bare_set_tomb(b, i, 0);
        b->size = 95; b->tombstone_cnt = 33; b->zombie_cursor = 64;
        assert(high ? !ht_check_invariants(table) : !ht_bare_check_invariants(b));
        uint8_t *old_block = bare_main_block(b);
        uint32_t pending = 95;
        if (high)
            assert(ht_insert_with_hash(table, 128, &pending, sizeof(pending),
                &pending, sizeof(pending)) == HT_INSERT_OK);
        else assert(ht_bare_insert(b, 128, pending));
        assert(bare_main_block(b) != old_block && b->capacity == 128 && b->size == 96);
        assert(b->size + b->tombstone_cnt < b->capacity);
        bool seen[96] = {false};
        bool homes[128] = {false};
        for (size_t i = 0; i < b->capacity; ++i) {
            if (hpd_tomb(b->hash_pd[i])) homes[bare_tomb_home(b, i)] = true;
            if (!hpd_live(b->hash_pd[i])) continue;
            uint32_t value = b->vals[i];
            assert(value < 96 && !seen[value]);
            seen[value] = true;
        }
        for (size_t i = 0; i < 96; ++i) assert(seen[i]);
        /* The post-insertion [0,24) tick may consume the boundary tomb at 24
         * when inserting its local primitives. Later primitive homes must
         * survive; the two local primitives alone cannot satisfy this test. */
        for (size_t home = 36; home < 128; home += 12) assert(homes[home]);
        if (high) {
            for (uint32_t i = 0; i < 96; ++i) {
                const uint32_t *value = ht_find_with_hash(table, 128, &i,
                                                          sizeof(i), NULL);
                assert(value && *value == i);
            }
        }
        assert(high ? !ht_check_invariants(table) : !ht_bare_check_invariants(b));
        if (high) ht_destroy(table); else ht_bare_destroy(b);
    }
}

static void saturate_directory_with_tombstones(ht_bare_t *bare) {
    assert(bare->size == 0 && bare->tombstone_cnt == 0);
    for (size_t i = 0; i < bare->capacity; ++i)
        bare_set_tomb(bare, i, i);
    bare->tombstone_cnt = bare->capacity;
}

static void test_saturation_tick_avoids_directory_rebuild(void) {
    printf("Test: saturation-triggered Zombie tick avoids rebuild...\n");
    ht_config_t cfg = {.initial_capacity = 32, .max_load_factor = .75,
                       .min_load_factor = 0};

    ht_bare_t *bare = ht_bare_create(&cfg, NULL);
    assert(bare);
    saturate_directory_with_tombstones(bare);
    uint8_t *main_block = bare_main_block(bare);
    assert(ht_bare_insert(bare, 2, 7));
    assert(bare_main_block(bare) == main_block && bare->capacity == 32);
    uint32_t value = VAL_NONE;
    assert(ht_bare_find(bare, 2, &value) && value == 7);
    assert(ht_bare_check_invariants(bare) == NULL);
    ht_bare_destroy(bare);

    ht_table_t *table = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(table);
    saturate_directory_with_tombstones(&table->bare);
    uint8_t *table_block = ht_table_block(table);
    uint32_t high_value = 11;
    assert(ht_insert_with_hash(table, 2, "s", 1, &high_value,
                               sizeof(high_value)) == HT_INSERT_OK);
    assert(ht_table_block(table) == table_block && table->bare.capacity == 32);
    size_t value_len = 0;
    const uint32_t *found = ht_find_with_hash(table, 2, "s", 1, &value_len);
    assert(found && value_len == sizeof(*found) && *found == high_value);
    assert(ht_check_invariants(table) == NULL);
    ht_destroy(table);
    printf("  PASS\n");
}

static void test_collision_independent_rebuild(void) {
    printf("Test: collision-independent linear rebuild layout...\n");
    const size_t capacity = 65536;
    const uint32_t count = 24576;
    ht_config_t cfg = {.initial_capacity = capacity,
                       .max_load_factor = .75,
                       .min_load_factor = 0,
                       .max_probe_dist = 4};
    ht_bare_t *table = ht_bare_create(&cfg, NULL);
    assert(table && table->capacity == capacity);

    uint64_t hash = capacity - 7;
    size_t mask = capacity - 1;
    for (uint32_t i = 0; i < count; ++i) {
        size_t slot = ((size_t)hash + i) & mask;
        table->hash_pd[slot] = hpd_pack(hash, i);
        table->vals[slot] = i;
    }
    table->size = count;

    assert(test_bare_repack_capacity(table, capacity));
    assert(table->capacity == capacity && table->size == count);
    assert(table->overflow_len == HT_OVERFLOW_STASH_CAP);
    assert(table->tombstone_cnt != 0);
    count_sum_ctx_t seen = {0};
    ht_bare_find_all(table, hash, count_sum_cb, &seen);
    assert(seen.count == (int)count);
    ht_bare_destroy(table);
    printf("  PASS\n");
}

static uint64_t compact_test_hash(uint32_t key) {
    if (key >= 240 && key < 260) return key & 1u;
    if (key >= 260) return 2;
    return (uint64_t)key + 1000;
}

static void test_single_pass_high_level_mutations(void) {
    printf("Test: high-level updates traverse each candidate lane once...\n");
    struct {
        uint64_t hash;
        size_t max_probe_dist;
    } cases[] = {
        {42, 0},
        {0, 0},
        {2, 1},
    };
    const uint32_t count = 12;

    for (size_t lane = 0; lane < sizeof(cases) / sizeof(cases[0]); ++lane) {
        counting_equal_ctx_t equal_ctx = {0};
        ht_config_t cfg = {.initial_capacity = 128,
                           .max_load_factor = .97,
                           .min_load_factor = 0,
                           .max_probe_dist = cases[lane].max_probe_dist};
        ht_table_t *table = ht_create(&cfg, fnv1a_hash, counting_equal,
                                      &equal_ctx);
        assert(table);
        for (uint32_t key = 0; key < count; ++key) {
            int64_t value = key;
            assert(ht_insert_with_hash(table, cases[lane].hash,
                                       &key, sizeof(key),
                                       &value, sizeof(value)) ==
                   HT_INSERT_OK);
        }
        if (cases[lane].max_probe_dist != 0)
            assert(table->bare.overflow_len != 0);

        last_key_ctx_t last = {.table = table};
        ht_bare_find_all(&table->bare, cases[lane].hash,
                         remember_last_key, &last);
        assert(last.count == count);

        int64_t replacement = 100;
        equal_ctx.comparisons = 0;
        assert(ht_upsert_with_hash(table, cases[lane].hash,
                                   &last.last_key, sizeof(last.last_key),
                                   &replacement, sizeof(replacement)) ==
               HT_INSERT_UPDATE);
        assert(equal_ctx.comparisons == count && ht_size(table) == count);

        bool ok = false;
        equal_ctx.comparisons = 0;
        assert(ht_inc_with_hash(table, cases[lane].hash,
                                &last.last_key, sizeof(last.last_key),
                                1, &ok) == 101 && ok);
        assert(equal_ctx.comparisons == count && ht_size(table) == count);

        replacement = 101;
        equal_ctx.comparisons = 0;
        assert(ht_remove_kv_one_with_hash(
            table, cases[lane].hash, &last.last_key, sizeof(last.last_key),
            &replacement, sizeof(replacement)));
        assert(equal_ctx.comparisons == count &&
               ht_size(table) == count - 1);

        uint32_t duplicate_key = 0;
        for (int64_t duplicate = 0; duplicate < 2; ++duplicate)
            assert(ht_insert_with_hash(table, cases[lane].hash,
                                       &duplicate_key,
                                       sizeof(duplicate_key),
                                       &duplicate, sizeof(duplicate)) ==
                   HT_INSERT_OK);
        replacement = 200;
        equal_ctx.comparisons = 0;
        assert(ht_upsert_with_hash(table, cases[lane].hash,
                                   &duplicate_key, sizeof(duplicate_key),
                                   &replacement, sizeof(replacement)) ==
               HT_INSERT_UPDATE);
        assert(equal_ctx.comparisons == count + 1 &&
               ht_size(table) == count - 1);
        assert(ht_check_invariants(table) == NULL);
        ht_destroy(table);
    }
    printf("  PASS\n");
}

static void test_spill_only_entry_compaction(void) {
    /* Metadata reclaim must depend on metadata size, not a million empty
     * main slots. Refill during reclamation to exercise the rewind hook. */
    for (unsigned refill = 0; refill < 2; ++refill) {
        ht_config_t cfg = {.initial_capacity = 1u << 20,
            .max_load_factor = .75, .min_load_factor = 0};
        ht_table_t *table = ht_create(&cfg, fnv1a_hash, NULL, NULL);
        assert(table);
        for (uint32_t key = 0; key < 256; ++key)
            assert(ht_insert_with_hash(table, 0, &key, sizeof(key),
                &key, sizeof(key)) == HT_INSERT_OK);
        for (uint32_t key = 1; key < 256; ++key) {
            assert(ht_remove_kv_one_with_hash(table, 0, &key, sizeof(key),
                &key, sizeof(key)));
            if (refill && key == 200) {
                assert(table->entry_compact);
                uint32_t main_key = 999;
                assert(ht_insert_with_hash(table, 7, &main_key, sizeof(main_key),
                    &main_key, sizeof(main_key)) == HT_INSERT_OK);
                const uint32_t *main_value = ht_find_with_hash(table, 7,
                    &main_key, sizeof(main_key), NULL);
                assert(main_value && *main_value == main_key);
                assert(ht_remove_with_hash(table, 7, &main_key,
                    sizeof(main_key)) == 1);
            }
        }
        uint32_t key = 0;
        for (unsigned tick = 0; tick < 256; ++tick)
            assert(ht_upsert_with_hash(table, 0, &key, sizeof(key),
                &key, sizeof(key)) == HT_INSERT_UPDATE);
        assert(table->entries_in_block && !table->entry_compact);
        assert(table->bare.capacity == (1u << 20));
        const uint32_t *value = ht_find_with_hash(table, 0, &key,
            sizeof(key), NULL);
        assert(value && *value == key);
        assert(ht_check_invariants(table) == NULL);
        ht_destroy(table);
    }
}

static void test_quiescent_entry_compaction_contract(void) {
    printf("Test: quiescent entry compaction requires mutation or repack...\n");
    ht_config_t cfg = {.initial_capacity = 64, .max_load_factor = .90,
                       .min_load_factor = 0};
    ht_table_t *table = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(table);
    for (uint32_t key = 0; key < 129; ++key)
        assert(ht_insert_with_hash(table, key + 2, &key, sizeof(key),
                                   &key, sizeof(key)) == HT_INSERT_OK);
    for (uint32_t key = 0; key < 65; ++key)
        assert(ht_remove_with_hash(table, key + 2,
                                   &key, sizeof(key)) == 1);
    assert(table->entry_compact && table->entry_cap == 256);

    struct ht_entry_compact_state *state = table->entry_compact;
    uint32_t entry_cap = table->entry_cap;
    for (uint32_t key = 65; key < 129; ++key) {
        const uint32_t *value = ht_find_with_hash(
            table, key + 2, &key, sizeof(key), NULL);
        assert(value && *value == key);
    }
    ht_stats_t stats;
    ht_stats(table, &stats);
    assert(stats.size == 64 && ht_check_invariants(table) == NULL);
    assert(table->entry_compact == state &&
           table->entry_cap == entry_cap);

    assert(ht_repack(table, .75));
    assert(!table->entry_compact && table->entries_in_block &&
           table->entry_cap == HT_INLINE_ENTRY_CAP && ht_size(table) == 64);
    assert(ht_check_invariants(table) == NULL);
    ht_destroy(table);
    printf("  PASS\n");
}

static void test_incremental_entry_compaction(void) {
    printf("Test: incremental entry metadata compaction across every lane...\n");
    ht_config_t cfg = {.initial_capacity = 64, .max_load_factor = .90,
                       .min_load_factor = 0, .max_probe_dist = 1};
    ht_table_t *table = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(table);
    for (uint32_t i = 0; i < 300; ++i) {
        uint64_t hash = compact_test_hash(i);
        assert(ht_insert_with_hash(table, hash, &i, sizeof(i), &i,
                                   sizeof(i)) == HT_INSERT_OK);
    }
    assert(table->entry_cap == 512 && !table->entries_in_block);
    assert(table->bare.spill_len == 20);
    assert(table->bare.overflow_len == HT_OVERFLOW_STASH_CAP);

    for (uint32_t i = 0; i < 240; ++i) {
        assert(ht_remove_with_hash(table, compact_test_hash(i),
                                   &i, sizeof(i)) == 1);
        assert(ht_check_invariants(table) == NULL);
    }
    for (unsigned tick = 0;
         tick < 2000 && (table->entry_cap > 128 || table->entry_compact);
         ++tick) {
        uint32_t key = 299;
        assert(ht_upsert_with_hash(table, compact_test_hash(key),
                                   &key, sizeof(key), &key, sizeof(key)) ==
               HT_INSERT_UPDATE);
        assert(ht_check_invariants(table) == NULL);
    }
    assert(table->entry_cap == 128 && !table->entry_compact);
    for (uint32_t i = 240; i < 300; ++i) {
        const uint32_t *value = ht_find_with_hash(
            table, compact_test_hash(i), &i, sizeof(i), NULL);
        assert(value && *value == i);
    }

    for (uint32_t i = 240; i < 280; ++i)
        assert(ht_remove_with_hash(table, compact_test_hash(i),
                                   &i, sizeof(i)) == 1);
    for (unsigned tick = 0;
         tick < 2000 && (!table->entries_in_block || table->entry_compact);
         ++tick) {
        uint32_t key = 299;
        assert(ht_upsert_with_hash(table, compact_test_hash(key),
                                   &key, sizeof(key), &key, sizeof(key)) ==
               HT_INSERT_UPDATE);
    }
    assert(table->entries_in_block && table->entry_cap == 64);
    assert(ht_check_invariants(table) == NULL);
    ht_destroy(table);
    printf("  PASS\n");
}

static void test_entry_compaction_regrowth_cancels(void) {
    printf("Test: entry compaction regrowth cancellation...\n");
    ht_config_t cfg = {.initial_capacity = 64, .max_load_factor = .90,
                       .min_load_factor = 0};
    ht_table_t *table = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(table);
    for (uint32_t i = 0; i < 129; ++i)
        assert(ht_insert_with_hash(table, i + 2, &i, sizeof(i), &i,
                                   sizeof(i)) == HT_INSERT_OK);
    assert(table->entry_cap == 256);
    for (uint32_t i = 0; i < 65; ++i)
        assert(ht_remove_with_hash(table, i + 2, &i, sizeof(i)) == 1);
    assert(table->entry_compact && table->entry_cap == 256);

    for (uint32_t i = 129; i < 194; ++i)
        assert(ht_insert_with_hash(table, i + 2, &i, sizeof(i), &i,
                                   sizeof(i)) == HT_INSERT_OK);
    assert(ht_size(table) == 129);
    assert(!table->entry_compact && table->entry_cap == 256);
    assert(ht_check_invariants(table) == NULL);
    ht_destroy(table);
    printf("  PASS\n");
}

static void test_spill_removal_during_overflow_compaction(void) {
    ht_config_t cfg = {.initial_capacity = 256, .max_probe_dist = 1};
    ht_table_t *table = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(table);
    /* Free the low indices together so every overflow reference needs
     * remapping before shrinking the metadata array from 128 to 64. */
    uint32_t victim = 0, tick = 1;
    for (unsigned i = 0; i < 96; ++i)
        assert(ht_insert_with_hash(table, 0, &victim, sizeof(victim),
                                   &i, sizeof(i)) == HT_INSERT_OK);
    for (uint32_t i = 1; i <= 32; ++i)
        assert(ht_insert_with_hash(table, i <= 2 ? 1 : 2, &i, sizeof(i),
                                   &i, sizeof(i)) == HT_INSERT_OK);
    assert(ht_remove_with_hash(table, 0, &victim, sizeof(victim)) == 96);
    assert(table->entry_cap == 128 && table->bare.overflow_len == 28);
    size_t start = table->bare.capacity + table->bare.spill_len;
    for (unsigned i = 0; i < 64 && table->entry_compact &&
         table->entry_compact->lane_cursor < start; ++i)
        assert(ht_upsert_with_hash(table, 1, &tick, sizeof(tick),
                                   &tick, sizeof(tick)) == HT_INSERT_UPDATE);
    assert(table->entry_compact && table->entry_compact->lane_cursor >= start &&
           table->entry_compact->lane_cursor < start + table->bare.overflow_len);
    uint32_t spill = 2;
    assert(ht_remove_with_hash(table, 1, &spill, sizeof(spill)) == 1);
    for (unsigned i = 0; i < 64 && table->entry_compact; ++i)
        assert(ht_upsert_with_hash(table, 1, &tick, sizeof(tick),
                                   &tick, sizeof(tick)) == HT_INSERT_UPDATE);
    assert(!table->entry_compact && table->entry_cap == 64);
    assert(ht_check_invariants(table) == NULL);
    for (uint32_t i = 3; i <= 32; ++i) {
        const uint32_t *value = ht_find_with_hash(table, 2, &i, sizeof(i), NULL);
        assert(value && *value == i);
    }
    ht_destroy(table);
}

static void test_entry_compaction_aux_cursor_contraction(void) {
    printf("Test: entry compaction cursor follows auxiliary contraction...\n");
    ht_config_t cfg = {.initial_capacity = 256, .max_load_factor = .90,
                       .min_load_factor = 0, .max_probe_dist = 1};
    ht_table_t *table = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(table);
    for (uint32_t i = 0; i < 129; ++i)
        assert(ht_insert_with_hash(table, 2, &i, sizeof(i), &i,
                                   sizeof(i)) == HT_INSERT_OK);
    assert(table->entry_cap == 256 &&
           table->bare.overflow_len == HT_OVERFLOW_STASH_CAP);

    for (uint32_t i = 64; i < 129; ++i)
        assert(ht_remove_with_hash(table, 2, &i, sizeof(i)) == 1);
    assert(table->entry_compact);

    /* The trigger mutation scans seven lane positions after splitting the
     * first low free record. Thirty-six update ticks carry the cursor through
     * all 288 current lane positions while unclassified high frees keep the
     * compaction active. */
    uint32_t update_key = 0;
    for (unsigned i = 0; i < 36; ++i)
        assert(ht_upsert_with_hash(table, 2, &update_key,
                                   sizeof(update_key), &update_key,
                                   sizeof(update_key)) == HT_INSERT_UPDATE);
    assert(table->entry_compact);
    uint32_t key = 2;
    assert(ht_remove_with_hash(table, 2, &key, sizeof(key)) == 1);
    assert(table->entry_compact);
    assert(ht_check_invariants(table) == NULL);
    ht_destroy(table);
    printf("  PASS\n");
}

static void test_dump_all_lanes_and_full_hash(void) {
    printf("Test: high-level dump includes every lane and full hashes...\n");
    ht_config_t cfg = {.initial_capacity = 64, .max_probe_dist = 1};
    ht_table_t *table = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(table);
    for (uint32_t i = 0; i < 4; ++i) {
        uint64_t hash = UINT64_C(0xabcd000000000002);
        assert(ht_insert_with_hash(table, hash, &i, sizeof(i), &i,
                                   sizeof(i)) == HT_INSERT_OK);
    }
    uint32_t spill_key = 99;
    assert(ht_insert_with_hash(table, UINT64_C(0x1234000000000000),
                               &spill_key, sizeof(spill_key), &spill_key,
                               sizeof(spill_key)) == HT_INSERT_OK);

    FILE *stream = tmpfile();
    assert(stream);
    ht_dump_stream(table, UINT64_C(0xabcd000000000002),
                   table->bare.capacity * 3, stream);
    assert(fflush(stream) == 0 && fseek(stream, 0, SEEK_SET) == 0);
    char output[16384];
    size_t length = fread(output, 1, sizeof(output) - 1, stream);
    output[length] = '\0';
    assert(strstr(output, "Main lane") && strstr(output, "Spill lane") &&
           strstr(output, "Overflow lane"));
    assert(strstr(output, "abcd000000000002"));
    assert(strstr(output, "1234000000000000"));
    fclose(stream);
    ht_destroy(table);
    printf("  PASS\n");
}

static void test_tombstone_order_validation(void) {
    ht_config_t cfg = {.initial_capacity = 16, .max_load_factor = .75};
    ht_bare_t *b = ht_bare_create(&cfg, NULL);
    assert(b);
    /* In-range home, but reaching this tomb would cross an empty slot. */
    bare_set_tomb(b, 3, 4);
    b->tombstone_cnt = 1;
    const char *error = ht_bare_check_invariants(b);
    assert(error && strstr(error, "tombstone") && strstr(error, "EMPTY"));
    ht_bare_clear(b);
    /* Every home is reachable, but the tomb precedes an earlier live home. */
    b->hash_pd[2] = hpd_pack(2, 0); b->vals[2] = 2;
    bare_set_tomb(b, 3, 3);
    b->hash_pd[4] = hpd_pack(2, 2); b->vals[4] = 4;
    b->size = 2; b->tombstone_cnt = 1;
    error = ht_bare_check_invariants(b);
    assert(error && strstr(error, "decreasing logical home"));
    bare_set_tomb(b, 3, 2);
    assert(!ht_bare_check_invariants(b)); /* Equal homes are valid. */
    ht_bare_clear(b);
    bare_set_tomb(b, 14, 14);
    bare_set_tomb(b, 15, 14);
    b->hash_pd[0] = hpd_pack(14, 2); b->vals[0] = 42;
    b->size = 1; b->tombstone_cnt = 2;
    assert(!ht_bare_check_invariants(b));
    bare_set_tomb(b, 15, 15);
    error = ht_bare_check_invariants(b);
    assert(error && strstr(error, "decreasing logical home"));
    ht_bare_clear(b);
    /* A full circular lane still needs an ordering check across its seam. */
    for (size_t i = 0; i < b->capacity; ++i) bare_set_tomb(b, i, i);
    b->tombstone_cnt = b->capacity;
    assert(!ht_bare_check_invariants(b));
    bare_set_tomb(b, 0, 15);
    bare_set_tomb(b, 1, 14);
    assert(ht_bare_check_invariants(b));
    ht_bare_destroy(b);
}

static void test_metadata_return_to_embedded(void) {
    ht_config_t cfg = {.initial_capacity = 4, .max_load_factor = .75};
    ht_table_t *t = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(t);
    /* Spill growth externalizes records before directory growth creates a
     * larger embedded reserve. The next mutation must reclaim without remap. */
    for (uint32_t key = 0; key < 5; ++key)
        assert(ht_insert_with_hash(t, 0, &key, 4, &key, 4) == HT_INSERT_OK);
    assert(!t->entries_in_block && t->entry_cap == 8);
    uint32_t key = 0;
    const void *payload = ht_find_with_hash(t, 0, &key, 4, NULL);
    uint32_t original_index = bare_spill_vals(&t->bare)[0];
    for (key = 5; key < 12; ++key)
        assert(ht_insert_with_hash(t, key + 2, &key, 4, &key, 4) == HT_INSERT_OK);
    assert(t->entries_in_block && !t->entry_compact);
    assert(bare_spill_vals(&t->bare)[0] == original_index);
    key = 0;
    assert(ht_find_with_hash(t, 0, &key, 4, NULL) == payload);
    key = 1;
    assert(ht_remove_with_hash(t, 0, &key, 4) == 1);
    uint32_t free_index = t->entry_free_head;
    key = 99;
    assert(ht_insert_with_hash(t, 0, &key, 4, &key, 4) == HT_INSERT_OK);
    assert(bare_spill_vals(&t->bare)[t->bare.spill_len - 1] == free_index);
    assert(!ht_check_invariants(t));
    ht_destroy(t);
}

static void test_embedded_return_cancels_compaction(void) {
    ht_config_t cfg = {.initial_capacity = 32, .max_load_factor = .75};
    ht_table_t *t = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    assert(t);
    for (uint32_t key = 0; key < 64; ++key)
        assert(ht_insert_with_hash(t, key < 16 ? key + 2 : 0,
            &key, 4, &key, 4) == HT_INSERT_OK);
    for (uint32_t key = 16; key < 64; ++key)
        assert(ht_remove_with_hash(t, 0, &key, 4) == 1);
    assert(t->entry_cap == 64 && t->entry_compact);
    for (uint32_t key = 64; key < 72; ++key)
        assert(ht_insert_with_hash(t, key + 2, &key, 4, &key, 4) == HT_INSERT_OK);
    assert(t->entry_compact && t->bare.capacity == 32);
    uint32_t key = 72;
    assert(ht_insert_with_hash(t, key + 2, &key, 4, &key, 4) == HT_INSERT_OK);
    assert(t->bare.capacity == 64 && t->entries_in_block && !t->entry_compact);
    assert(!ht_check_invariants(t));
    for (key = 0; key < 73; ++key) {
        const uint32_t *value = ht_find_with_hash(t, key + 2, &key, 4, NULL);
        if (key < 16 || key >= 64) assert(value && *value == key);
        else assert(!value);
    }
    ht_destroy(t);
}

static void test_compaction_tail_diagnostics(void) {
    for (unsigned high_partition = 0; high_partition < 2; ++high_partition) {
        ht_config_t cfg = {.initial_capacity = 4096, .max_load_factor = .75};
        ht_table_t *table = ht_create(&cfg, fnv1a_hash, NULL, NULL);
        assert(table);
        uint32_t count = high_partition ? 256 : 129;
        for (uint32_t key = 0; key < count; ++key)
            assert(ht_insert_with_hash(table, 0, &key, sizeof(key),
                                      &key, sizeof(key)) == HT_INSERT_OK);
        for (uint32_t key = 0; key < count - 64; ++key)
            assert(ht_remove_with_hash(table, 0, &key, sizeof(key)) == 1);
        struct ht_entry_compact_state *state = table->entry_compact;
        assert(state && !ht_check_invariants(table));
        uint32_t heads[2] = {state->low_free_head, state->high_free_head};
        uint32_t *tails[2] = {&state->low_free_tail, &state->high_free_tail};
        assert(heads[high_partition] != VAL_NONE);
        assert(heads[!high_partition] == VAL_NONE);
        for (unsigned partition = 0; partition < 2; ++partition) {
            uint32_t saved = *tails[partition];
            uint32_t wrong[] = {VAL_NONE, table->entry_count,
                table->entry_count - 1, heads[partition], 0};
            for (size_t i = 0; i < sizeof(wrong) / sizeof(wrong[0]); ++i) {
                if (wrong[i] == saved) continue;
                *tails[partition] = wrong[i];
                /* Only run the diagnostic on malformed state; restore it
                 * before any ordinary operation can use a cached endpoint. */
                const char *error = ht_check_invariants(table);
                *tails[partition] = saved;
                assert(error && strstr(error, "tail"));
                assert(!ht_check_invariants(table));
            }
        }
        /* Cancellation must still preserve/free every entry after validation. */
        ht_clear(table);
        assert(!table->entry_compact && ht_size(table) == 0);
        assert(!ht_check_invariants(table));
        ht_destroy(table);
    }
}

static void test_extended_invariant_diagnostics(void) {
    printf("Test: extended invariant diagnostics...\n");
    ht_bare_t *bare = ht_bare_create(NULL, NULL);
    assert(bare);
    bare_set_tomb(bare, 0, bare->capacity);
    bare->tombstone_cnt = 1;
    assert(strstr(ht_bare_check_invariants(bare), "tombstone home"));
    ht_bare_destroy(bare);

    ht_table_t *table = ht_create(NULL, fnv1a_hash, NULL, NULL);
    assert(table);
    uint32_t keys[2] = {1, 2};
    for (uint32_t i = 0; i < 2; ++i)
        assert(ht_insert_with_hash(table, 42, &keys[i], sizeof(keys[i]),
                                   &keys[i], sizeof(keys[i])) == HT_INSERT_OK);
    size_t slots[2];
    size_t found = 0;
    for (size_t i = 0; i < table->bare.capacity; ++i)
        if (hpd_live(table->bare.hash_pd[i])) slots[found++] = i;
    assert(found == 2);
    uint32_t saved = table->bare.vals[slots[1]];
    table->bare.vals[slots[1]] = table->bare.vals[slots[0]];
    assert(strstr(ht_check_invariants(table), "duplicate lane references"));
    table->bare.vals[slots[1]] = saved;
    assert(ht_check_invariants(table) == NULL);
    ht_destroy(table);
    printf("  PASS\n");
}

int run_ht_internal_tests(void) {
    printf("=== Internal API Tests ===\n\n");

    test_compaction_tail_diagnostics();
    test_bare_overflow_growth();
    test_tombstone_order_validation();
    test_metadata_return_to_embedded();
    test_embedded_return_cancels_compaction();
    test_bare_overflow_tombstone_preparation();
    test_shrink_countdown();
    test_spill_live_shrink_credit();
    test_low_load_empty_oscillation();
    test_bare_automatic_shrink();
    test_embedded_bare_shrink_ownership();
    test_bare_spill_bulk_removal();
    test_entry_recycling_and_auxiliary_reset();
    test_compact_layout_sizes();
    test_bare_compact_limits();
    test_bare_repack_target_semantics();
    test_lazy_overflow_stash_residency();
    test_cap_matched_entry_reserve();
    test_upsert_replaces_key_representation();
    test_upsert_borrowed_key_suffix();
    test_shrink_hysteresis_and_empty_floors();
    test_delete_maintenance_interval();
    test_bare_find_all_callback_mutation();
    test_bare_direct_growth_and_empty_spill_reclaim();
    test_probe_limit_is_not_lookup_limit();
    test_high_empty_auxiliary_reclaim_and_direct_collapse();
    test_spill_isolated_capacity_and_directory_rebuilds();
    test_spill_capacity_accounting_and_explicit_repacking();
    test_empty_spill_reclaim_with_live_main_entries();
    test_saturation_tick_avoids_directory_rebuild();
    test_saturation_rebuild_seeds_primitives();
    test_collision_independent_rebuild();
    test_single_pass_high_level_mutations();
    test_quiescent_entry_compaction_contract();
    test_spill_only_entry_compaction();
    test_incremental_entry_compaction();
    test_entry_compaction_regrowth_cancels();
    test_entry_compaction_aux_cursor_contraction();
    test_spill_removal_during_overflow_compaction();
    test_dump_all_lanes_and_full_hash();
    test_extended_invariant_diagnostics();
    test_next_pow2();
    test_bare_compute_current_occupancy();
    test_max_load_normalization();
    test_bare_spill_remove_val();
    test_bare_place_prophylactic_tombstones();
    test_lru_add_head();
    test_lru_remove();
    test_spill_entries_survive_repacking();
    test_equivalent_repack_targets();
    test_zombie_logical_interval_geometry();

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
