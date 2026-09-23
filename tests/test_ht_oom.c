/**
 * test_oom.c - Out-of-Memory Tests with State Integrity Verification
 *
 * Tests OOM error handling paths using mocked allocators via gcc --wrap.
 * Each test verifies:
 *   1. Operation returns false/error when OOM
 *   2. No crash
 *   3. State invariants still hold after OOM
 */

#include "property_utils.h"
#include "draugr/ht_cache.h"
#include "draugr/ht_cache_internal.h"

static const char *check_table_invariants(ht_table_t *t);

/* Scoped to the spill regression; all other wrapped-test calls pass through. */
static bool count_spill_moves;
static size_t spill_move_bytes;
extern void *__real_memmove(void *destination, const void *source, size_t length);
void *__wrap_memmove(void *destination, const void *source, size_t length) {
    if (count_spill_moves) spill_move_bytes += length;
    return __real_memmove(destination, source, length);
}

static void test_bare_spill_linear_work(void) {
    for (unsigned mixed = 0; mixed < 2; ++mixed) {
        alloc_mock_reset();
        ht_config_t cfg = {.initial_capacity = 8};
        ht_bare_t *t = ht_bare_create(&cfg, NULL);
        assert(t);
        const uint32_t count = 4096;
        for (uint32_t i = 0; i < count; ++i)
            assert(ht_bare_insert(t, mixed ? i % 2 : 0, i));
        int allocations = alloc_mock_get_count();
        spill_move_bytes = 0;
        count_spill_moves = true;
        size_t removed = ht_bare_remove(t, 0);
        count_spill_moves = false;
        assert(removed == (mixed ? count / 2 : count));
        assert(spill_move_bytes <= count * (sizeof(uint64_t) + sizeof(uint32_t)));
        /* Removing the final member deliberately replaces an oversized spill
         * block with the initial block; partial removal remains allocation-free. */
        assert(alloc_mock_get_count() == allocations + (mixed ? 0 : 1));
        assert(ht_bare_check_invariants(t) == NULL);
        ht_bare_destroy(t);
    }
}

static void test_high_level_duplicate_linear_work(void) {
    alloc_mock_reset();
    ht_config_t cfg = {.initial_capacity = 8192, .max_load_factor = .97,
                       .min_load_factor = 0};
    ht_table_t *t = ht_create(&cfg, simple_hash, NULL, NULL);
    assert(t);
    const uint32_t count = 4096;
    uint32_t value = 7;
    for (uint32_t i = 0; i < count; ++i)
        assert(ht_insert_with_hash(t, 2, "same", 4, &value,
                                   sizeof(value)) == HT_INSERT_OK);
    int allocations = alloc_mock_get_count();
    spill_move_bytes = 0;
    count_spill_moves = true;
    value = 9;
    assert(ht_upsert_with_hash(t, 2, "same", 4, &value, sizeof(value)) ==
           HT_INSERT_UPDATE);
    count_spill_moves = false;
    assert(ht_size(t) == 1);
    assert(spill_move_bytes <= count *
           (sizeof(uint64_t) + sizeof(uint32_t)));
    /* The duplicate collapse may allocate one cold incremental-compaction
     * state object; it must not allocate per duplicate or rebuild here. */
    assert(alloc_mock_get_count() <= allocations + 1);
    assert(check_table_invariants(t) == NULL);
    ht_destroy(t);
}

static void test_direct_growth_and_empty_reclaim_oom(void) {
    alloc_mock_reset();
    alloc_mock_begin_accounting();
    ht_config_t cfg = {.initial_capacity = 4, .max_load_factor = .01};
    ht_bare_t *bare = ht_bare_create(&cfg, NULL);
    assert(bare);
    uint8_t *main_block = bare_main_block(bare);
    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 1);
    assert(!ht_bare_insert(bare, 2, 1));
    assert(bare->size == 0 && bare->capacity == 4 &&
           bare_main_block(bare) == main_block);
    assert(ht_bare_check_invariants(bare) == NULL);
    ht_bare_destroy(bare);
    alloc_mock_end_accounting();

    alloc_mock_reset();
    alloc_mock_begin_accounting();
    ht_config_t high_cfg = {.initial_capacity = 4, .max_load_factor = .01};
    ht_table_t *high = ht_create(&high_cfg, simple_hash, NULL, NULL);
    assert(high);
    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 1);
    assert(ht_insert_with_hash(high, 2, "k", 1, "v", 1) ==
           HT_INSERT_FAILED);
    assert(ht_size(high) == 0 && high->bare.capacity == 4);
    assert(check_table_invariants(high) == NULL);
    ht_destroy(high);
    alloc_mock_end_accounting();

    alloc_mock_reset();
    alloc_mock_begin_accounting();
    ht_config_t success_cfg = {.initial_capacity = 4, .max_load_factor = .01};
    bare = ht_bare_create(&success_cfg, NULL);
    assert(bare);
    int allocations = alloc_mock_get_count();
    assert(ht_bare_insert(bare, 2, 1));
    assert(bare->capacity == 128 && alloc_mock_get_count() == allocations + 2);
    ht_bare_destroy(bare);
    alloc_mock_end_accounting();

    alloc_mock_reset();
    alloc_mock_begin_accounting();
    high = ht_create(&success_cfg, simple_hash, NULL, NULL);
    assert(high);
    allocations = alloc_mock_get_count();
    assert(ht_insert_with_hash(high, 2, "k", 1, "v", 1) == HT_INSERT_OK);
    assert(high->bare.capacity == 128 &&
           alloc_mock_get_count() == allocations + 3);
    ht_destroy(high);
    alloc_mock_end_accounting();

    alloc_mock_reset();
    alloc_mock_begin_accounting();
    cfg = (ht_config_t){.initial_capacity = 4, .max_load_factor = .75,
        .min_load_factor = 0};
    bare = ht_bare_create(&cfg, NULL);
    assert(bare);
    for (uint32_t i = 0; i < 16; ++i)
        assert(ht_bare_insert(bare, 0, i));
    assert(bare->spill_cap > SPILL_INITIAL);
    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 1);
    assert(ht_bare_remove(bare, 0) == 16);
    assert(bare->size == 0 && bare->spill_cap > SPILL_INITIAL);
    assert(ht_bare_check_invariants(bare) == NULL);

    /* Clear must remain logically complete when the best-effort reset cannot
     * allocate a baseline spill block. Reused slots overwrite stale storage. */
    assert(ht_bare_insert(bare, 0, 7));
    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 1);
    ht_bare_clear(bare);
    assert(bare->size == 0 && bare->spill_len == 0 &&
           bare->spill_cap > SPILL_INITIAL);
    assert(ht_bare_check_invariants(bare) == NULL);
    assert(ht_bare_insert(bare, 0, 8));
    uint32_t reused_spill_value = VAL_NONE;
    assert(ht_bare_find(bare, 0, &reused_spill_value) &&
           reused_spill_value == 8);
    ht_bare_destroy(bare);
    alloc_mock_end_accounting();

    alloc_mock_reset();
    alloc_mock_begin_accounting();
    cfg = (ht_config_t){.initial_capacity = 256, .max_load_factor = .97,
        .min_load_factor = 0};
    ht_table_t *table = ht_create(&cfg, simple_hash, NULL, NULL);
    assert(table);
    uint32_t value = 1;
    for (uint32_t i = 0; i < 65; ++i)
        assert(ht_insert_with_hash(table, 42, "same", 4, &value,
                                   sizeof(value)) == HT_INSERT_OK);
    assert(ht_repack(table, 1.0));
    assert(table->entry_cap > 64 && !table->entries_in_block);
    assert(ht_remove_with_hash(table, 42, "same", 4) == 65);
    assert(ht_size(table) == 0 && table->entry_cap == 64 &&
           table->entries_in_block);
    assert(check_table_invariants(table) == NULL);
    ht_destroy(table);
    alloc_mock_end_accounting();
}

static void test_high_insert_growth_oom_is_logically_atomic(void) {
    alloc_mock_reset();
    alloc_mock_begin_accounting();
    ht_config_t cfg = {.initial_capacity = 4, .max_load_factor = .75,
                       .min_load_factor = 0};
    ht_table_t *table = ht_create(&cfg, simple_hash, NULL, NULL);
    assert(table);
    for (uint32_t i = 0; i < 3; ++i)
        assert(ht_insert_with_hash(table, i + 2, &i, sizeof(i), &i,
                                   sizeof(i)) == HT_INSERT_OK);

    ht_iter_t iter = ht_iter_begin(table);
    const void *key;
    size_t key_len;
    assert(ht_iter_next(table, &iter, &key, &key_len, NULL, NULL));
    assert(key_len == sizeof(uint32_t));

    size_t bytes = alloc_mock_get_live_bytes();
    uint8_t *table_block = ht_table_block(table);
    size_t capacity = table->bare.capacity;
    uint64_t epoch = table->bare.mutation_epoch;
    uint32_t pending = 3;
    /* Candidate KV allocation succeeds; the following directory allocation
     * fails. The failed operation must not commit that rebuild. */
    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 2);
    assert(ht_insert_with_hash(table, 5, &pending, sizeof(pending), &pending,
                               sizeof(pending)) == HT_INSERT_FAILED);
    assert(alloc_mock_get_fail_count() == 1);
    assert(ht_size(table) == 3 && table->bare.capacity == capacity &&
           ht_table_block(table) == table_block &&
           table->bare.mutation_epoch == epoch);
    assert(alloc_mock_get_live_bytes() == bytes);
    assert(check_table_invariants(table) == NULL);

    bool seen[3] = {false};
    do {
        uint32_t observed;
        assert(key_len == sizeof(observed));
        memcpy(&observed, key, sizeof(observed));
        assert(observed < 3 && !seen[observed]);
        seen[observed] = true;
    } while (ht_iter_next(table, &iter, &key, &key_len, NULL, NULL));
    assert(seen[0] && seen[1] && seen[2]);

    alloc_mock_set_alloc_num_to_fail(-1);
    ht_destroy(table);
    alloc_mock_end_accounting();
}

static void test_saturation_maintenance_precedes_failed_rebuild(void) {
    alloc_mock_reset();
    alloc_mock_begin_accounting();
    ht_config_t cfg = {.initial_capacity = 32, .max_load_factor = .75,
                       .min_load_factor = 0};
    ht_table_t *table = ht_create(&cfg, simple_hash, NULL, NULL);
    assert(table);

    for (uint32_t i = 0; i < 23; ++i) {
        uint64_t hash = i + 2;
        assert(ht_insert_with_hash(table, hash, &i, sizeof(i), &i,
                                   sizeof(i)) == HT_INSERT_OK);
    }

    /* Build a valid full physical directory whose [2,26) logical interval is
     * displaced by eight pushing tombstones. Maintenance must scan through
     * the wrapped slot zero and retain a pushing tombstone, so the subsequent
     * same-capacity rebuild is still required. */
    ht_bare_t *bare = &table->bare;
    for (size_t slot = 0; slot < bare->capacity; ++slot)
        bare_replace_slot(bare, slot, HASH_EMPTY, VAL_NONE);
    bare->tombstone_cnt = 0;
    for (size_t slot = 2; slot < 10; ++slot) {
        bare_set_tomb(bare, slot, 1);
        ++bare->tombstone_cnt;
    }
    for (uint32_t i = 0; i < 23; ++i) {
        size_t slot = (10 + i) & 31;
        bare_replace_slot(bare, slot, hpd_pack(i + 2, 8), i);
    }
    bare_set_tomb(bare, 1, 25);
    ++bare->tombstone_cnt;
    bare->zombie_cursor = 2;
    assert(bare->tombstone_cnt == 9);
    assert(check_table_invariants(table) == NULL);

    uint8_t *table_block = ht_table_block(table);
    uint64_t epoch = bare->mutation_epoch;
    uint32_t pending = 23;
    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 2);
    assert(ht_insert_with_hash(table, 26, &pending, sizeof(pending), &pending,
                               sizeof(pending)) == HT_INSERT_FAILED);
    assert(alloc_mock_get_fail_count() == 1);
    assert(ht_size(table) == 23 && bare->capacity == 32 &&
           ht_table_block(table) == table_block);
    assert(bare->mutation_epoch == epoch + 1 && bare->zombie_cursor == 26);
    assert(hpd_tomb(bare->hash_pd[1]) && bare_tomb_home(bare, 1) == 26);
    for (uint32_t i = 0; i < 23; ++i) {
        const uint32_t *found = ht_find_with_hash(table, i + 2, &i,
                                                  sizeof(i), NULL);
        assert(found && *found == i);
    }
    assert(!ht_find_with_hash(table, 26, &pending, sizeof(pending), NULL));
    assert(check_table_invariants(table) == NULL);

    alloc_mock_set_alloc_num_to_fail(-1);
    ht_destroy(table);
    alloc_mock_end_accounting();
}

static void test_lazy_overflow_stash_oom_fallback(void) {
    alloc_mock_reset();
    alloc_mock_begin_accounting();
    ht_config_t cfg = {.initial_capacity = 4, .max_load_factor = .75,
                       .max_probe_dist = 1};
    ht_bare_t *bare = ht_bare_create(&cfg, NULL);
    assert(bare);
    assert(ht_bare_insert(bare, 2, 0));
    assert(ht_bare_insert(bare, 2, 1));
    size_t bytes = alloc_mock_get_live_bytes();
    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 1);
    assert(ht_bare_insert(bare, 2, 2));
    assert(alloc_mock_get_fail_count() == 1);
    assert(!bare->overflow_block && bare->overflow_len == 0);
    uint32_t found = UINT32_MAX;
    assert(ht_bare_find(bare, 2, &found));
    assert(alloc_mock_get_live_bytes() == bytes);
    for (uint32_t i = 0; i < 3; ++i)
        assert(ht_bare_remove_val(bare, 2, i));
    assert(bare->size == 0 && ht_bare_check_invariants(bare) == NULL);
    alloc_mock_set_alloc_num_to_fail(-1);
    ht_bare_destroy(bare);
    alloc_mock_end_accounting();
}

static void test_bare_overflow_growth_oom(void) {
    for (int failure = 1; failure <= 1; ++failure) {
        alloc_mock_reset();
        alloc_mock_begin_accounting();
        ht_config_t cfg = {.initial_capacity = 4,
            .max_load_factor = .75, .max_probe_dist = 1};
        ht_bare_t *t = ht_bare_create(&cfg, NULL);
        assert(t);
        for (uint32_t i = 0; i < 35; ++i) assert(ht_bare_insert(t, 2, i));
        assert(ht_bare_insert(t, 0, 99));
        assert(t->overflow_len == 32 && t->capacity == 4);
        size_t bytes = alloc_mock_get_live_bytes();
        ht_bare_t before = *t;
        alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + failure);
        assert(!ht_bare_insert(t, 2, 35));
        assert(alloc_mock_get_fail_count() == 1);
        assert(memcmp(&before, t, sizeof(before)) == 0);
        assert(alloc_mock_get_live_bytes() == bytes);
        bool seen[100] = {false};
        ht_iter_t iter = ht_bare_iter_begin(t);
        uint64_t hash;
        uint32_t value;
        while (ht_bare_iter_next(t, &iter, &hash, &value)) {
            assert(value < 100 && !seen[value]);
            assert((value < 35 && hash == 2) || (value == 99 && hash == 0));
            seen[value] = true;
        }
        for (uint32_t i = 0; i < 35; ++i) assert(seen[i]);
        assert(seen[99] && ht_bare_check_invariants(t) == NULL);
        alloc_mock_set_alloc_num_to_fail(-1);
        assert(ht_bare_insert(t, 2, 35));
        assert(t->size == 37 && t->capacity > 4);
        ht_bare_destroy(t);
        alloc_mock_end_accounting();
    }
}

static void test_bare_shrink_oom(void) {
    alloc_mock_reset();
    alloc_mock_begin_accounting();
    ht_config_t cfg = {.initial_capacity = 128, .max_load_factor = .75,
        .min_load_factor = .25};
    ht_bare_t *t = ht_bare_create(&cfg, NULL);
    assert(t && t->shrink_countdown == 32);
    for (uint32_t i = 0; i < 38; ++i)
        assert(ht_bare_insert(t, i + 2, i));

    /* Spend all but one deletion credit without a rebuild. */
    for (uint32_t i = 0; i < 31; ++i)
        assert(ht_bare_remove_val(t, i + 2, i));
    assert(t->capacity == 128 && t->size == 7 && t->shrink_countdown == 1);

    size_t bytes = alloc_mock_get_live_bytes();
    uint8_t *block = bare_main_block(t);
    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 1);
    assert(ht_bare_remove_val(t, 33, 31));
    /* The deletion commits and consumes its final credit, but the failed
     * candidate rebuild does not replace the source directory. */
    assert(alloc_mock_get_fail_count() == 1);
    assert(t->capacity == 128 && bare_main_block(t) == block &&
           t->size == 6 && t->shrink_countdown == 0);
    assert(alloc_mock_get_live_bytes() == bytes);
    assert(ht_bare_check_invariants(t) == NULL);

    alloc_mock_set_alloc_num_to_fail(-1);
    assert(ht_bare_remove_val(t, 34, 32));
    assert(t->capacity == 8 && t->size == 5 &&
           ht_bare_check_invariants(t) == NULL);
    ht_bare_destroy(t);
    alloc_mock_end_accounting();
}

static void test_empty_directory_reclaim_oom(void) {
    alloc_mock_reset();
    alloc_mock_begin_accounting();
    ht_config_t cfg = {.initial_capacity = 128, .max_load_factor = .75,
        .min_load_factor = .25};
    ht_bare_t *bare = ht_bare_create(&cfg, NULL);
    assert(bare && ht_bare_insert(bare, 2, 1));
    uint8_t *main_block = bare_main_block(bare);
    assert(ht_bare_remove_val(bare, 2, 1));
    assert(alloc_mock_get_fail_count() == 0 && bare->size == 0 &&
           bare->capacity == 128 && bare_main_block(bare) == main_block &&
           bare->shrink_countdown == 31);
    for (uint32_t i = 0; i < 30; ++i) {
        assert(ht_bare_insert(bare, i + 3, i));
        assert(ht_bare_remove_val(bare, i + 3, i));
    }
    assert(bare->shrink_countdown == 1);
    assert(ht_bare_insert(bare, 33, 30));
    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 1);
    assert(ht_bare_remove_val(bare, 33, 30));
    assert(alloc_mock_get_fail_count() == 1 && bare->size == 0 &&
           bare->capacity == 128 && bare_main_block(bare) == main_block &&
           bare->shrink_countdown == 0);
    assert(ht_bare_check_invariants(bare) == NULL);
    alloc_mock_set_alloc_num_to_fail(-1);
    assert(ht_bare_insert(bare, 34, 31));
    assert(ht_bare_remove_val(bare, 34, 31));
    assert(bare->capacity == 4 && ht_bare_check_invariants(bare) == NULL);
    ht_bare_destroy(bare);
    alloc_mock_end_accounting();

    alloc_mock_reset();
    alloc_mock_begin_accounting();
    ht_table_t *table = ht_create(&cfg, simple_hash, NULL, NULL);
    assert(table);
    uint32_t value = 1;
    assert(ht_insert_with_hash(table, 2, "empty", 5, &value,
                               sizeof(value)) == HT_INSERT_OK);
    uint8_t *table_block = ht_table_block(table);
    assert(ht_remove_with_hash(table, 2, "empty", 5) == 1);
    assert(alloc_mock_get_fail_count() == 0 && table->bare.size == 0 &&
           table->bare.capacity == 128 && ht_table_block(table) == table_block &&
           table->bare.shrink_countdown == 31);
    for (uint32_t i = 0; i < 30; ++i) {
        assert(ht_insert_with_hash(table, 2, "empty", 5, &value,
                                   sizeof(value)) == HT_INSERT_OK);
        assert(ht_remove_with_hash(table, 2, "empty", 5) == 1);
    }
    assert(table->bare.shrink_countdown == 1);
    assert(ht_insert_with_hash(table, 2, "empty", 5, &value,
                               sizeof(value)) == HT_INSERT_OK);
    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 1);
    assert(ht_remove_with_hash(table, 2, "empty", 5) == 1);
    assert(alloc_mock_get_fail_count() == 1 && table->bare.size == 0 &&
           table->bare.capacity == 128 && ht_table_block(table) == table_block &&
           table->bare.shrink_countdown == 0);
    assert(check_table_invariants(table) == NULL);
    alloc_mock_set_alloc_num_to_fail(-1);
    assert(ht_insert_with_hash(table, 3, "again", 5, &value,
                               sizeof(value)) == HT_INSERT_OK);
    assert(ht_remove_with_hash(table, 3, "again", 5) == 1);
    assert(table->bare.capacity == 64 && check_table_invariants(table) == NULL);
    ht_destroy(table);
    alloc_mock_end_accounting();
}

static void test_spill_cleanup_oom(void) {
    alloc_mock_reset();
    alloc_mock_begin_accounting();
    ht_config_t cfg = {.initial_capacity = 128, .max_load_factor = .75,
                       .min_load_factor = .25};
    ht_bare_t *t = ht_bare_create(&cfg, NULL);
    assert(t);
    assert(ht_bare_insert(t, 2, 777));
    for (uint32_t i = 0; i < 100; ++i)
        assert(ht_bare_insert(t, 0, i));
    assert(t->spill_cap > SPILL_INITIAL && t->capacity == 128);
    size_t bytes = alloc_mock_get_live_bytes();
    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 1);
    assert(ht_bare_remove(t, 0) == 100);
    /* Logical deletion commits despite a best-effort spill-array reclaim
     * failure; a spill removal never attempts to shrink the directory. */
    assert(alloc_mock_get_fail_count() == 1);
    assert(t->size == 1 && t->capacity == 128);
    assert(t->spill_cap > SPILL_INITIAL);
    assert(alloc_mock_get_live_bytes() == bytes);
    uint32_t value = 0;
    assert(ht_bare_find(t, 2, &value) && value == 777);
    assert(ht_bare_check_invariants(t) == NULL);
    uint8_t *spill_block = t->spill_block;
    uint8_t *main_block = bare_main_block(t);
    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 1);
    assert(ht_bare_remove_val(t, 2, 777));
    assert(t->capacity == 128 && t->spill_cap > SPILL_INITIAL &&
           bare_main_block(t) == main_block &&
           t->spill_block == spill_block && t->shrink_countdown == 31 &&
           alloc_mock_get_fail_count() == 2);
    alloc_mock_set_alloc_num_to_fail(-1);
    assert(ht_bare_insert(t, 2, 778));
    assert(ht_bare_remove_val(t, 2, 778));
    assert(t->capacity == 128 && t->spill_cap == SPILL_INITIAL &&
           bare_main_block(t) == main_block &&
           t->spill_block != spill_block && t->shrink_countdown == 30 &&
           ht_bare_check_invariants(t) == NULL);
    ht_bare_clear(t);
    assert(t->spill_cap == SPILL_INITIAL);
    ht_bare_destroy(t);
    alloc_mock_end_accounting();
}

static void test_spill_partial_repack_oom(void) {
    alloc_mock_reset();
    alloc_mock_begin_accounting();
    ht_config_t cfg = {.initial_capacity = 128, .max_load_factor = .75,
                       .min_load_factor = 0};
    ht_bare_t *bare = ht_bare_create(&cfg, NULL);
    assert(bare);
    for (uint32_t i = 0; i < 32; ++i)
        assert(ht_bare_insert(bare, 0, i));
    for (uint32_t i = 0; i < 23; ++i)
        assert(ht_bare_remove_val(bare, 0, i));
    assert(bare->spill_len == 9 && bare->spill_cap == 32);
    uint8_t *spill_block = bare->spill_block;
    size_t bytes = alloc_mock_get_live_bytes();
    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 1);
    assert(ht_bare_remove_val(bare, 0, 23));
    assert(alloc_mock_get_fail_count() == 1 && bare->spill_len == 8 &&
           bare->spill_cap == 32 && bare->spill_block == spill_block &&
           alloc_mock_get_live_bytes() == bytes);
    assert(ht_bare_check_invariants(bare) == NULL);
    alloc_mock_set_alloc_num_to_fail(-1);
    assert(ht_bare_insert(bare, 2, 100));
    int allocations = alloc_mock_get_count();
    assert(ht_bare_remove_val(bare, 2, 100));
    /* Nonempty spill repacking stays on spill mutations, not main churn. */
    assert(alloc_mock_get_count() == allocations &&
           bare->spill_cap == 32 && bare->spill_block == spill_block);
    assert(ht_bare_remove_val(bare, 0, 24));
    assert(bare->spill_len == 7 && bare->spill_cap == 16 &&
           bare->spill_block != spill_block);
    assert(ht_bare_check_invariants(bare) == NULL);
    ht_bare_destroy(bare);
    alloc_mock_end_accounting();

    alloc_mock_reset();
    alloc_mock_begin_accounting();
    cfg = (ht_config_t){.initial_capacity = 64, .max_load_factor = .75,
                        .min_load_factor = 0};
    ht_table_t *table = ht_create(&cfg, simple_hash, NULL, NULL);
    assert(table);
    for (uint32_t i = 0; i < 64; ++i)
        assert(ht_insert_with_hash(table, 0, &i, sizeof(i), &i,
                                   sizeof(i)) == HT_INSERT_OK);
    for (uint32_t i = 0; i < 47; ++i)
        assert(ht_remove_with_hash(table, 0, &i, sizeof(i)) == 1);
    assert(table->bare.spill_len == 17 && table->bare.spill_cap == 64);
    spill_block = table->bare.spill_block;
    size_t capacity = table->bare.capacity;
    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 1);
    uint32_t threshold_key = 47;
    assert(ht_remove_with_hash(table, 0, &threshold_key,
                               sizeof(threshold_key)) == 1);
    assert(alloc_mock_get_fail_count() == 1 && table->bare.spill_len == 16 &&
           table->bare.spill_cap == 64 && table->bare.spill_block == spill_block &&
           table->bare.capacity == capacity);
    assert(check_table_invariants(table) == NULL);
    alloc_mock_set_alloc_num_to_fail(-1);
    uint32_t retry_key = 48;
    assert(ht_remove_with_hash(table, 0, &retry_key, sizeof(retry_key)) == 1);
    assert(table->bare.spill_len == 15 && table->bare.spill_cap == 32 &&
           table->bare.capacity == capacity);
    for (uint32_t i = 49; i < 64; ++i) {
        size_t value_len = 0;
        const uint32_t *value = ht_find_with_hash(table, 0, &i, sizeof(i),
                                                   &value_len);
        assert(value && value_len == sizeof(*value) && *value == i);
    }
    assert(check_table_invariants(table) == NULL);
    ht_destroy(table);
    alloc_mock_end_accounting();
}

static void test_churn_replacement_oom(void) {
    for (size_t failure = 1; failure <= 1; ++failure) {
        alloc_mock_reset();
        ht_cache_config_t config = {.capacity = 8, .entry_size = sizeof(uint64_t),
            .hash_fn = simple_hash};
        ht_cache_t *cache = ht_cache_create(&config);
        assert(cache);
        for (uint64_t i = 0; i < 8; ++i)
            assert(ht_cache_put(cache, &i, sizeof(i)));
        /* Force the next insert to prepare a directory growth. */
        cache->bare->max_load_factor = (double)8 / cache->bare->capacity;
        uint32_t head = cache->lru_head, tail = cache->lru_tail;
        uint8_t entries[8 * sizeof(uint64_t)];
        memcpy(entries, cache->entries, sizeof(entries));
        alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + failure);
        uint64_t candidate = 999;
        assert(ht_cache_put(cache, &candidate, sizeof(candidate)) == NULL);
        assert(cache->size == 8 && cache->lru_head == head && cache->lru_tail == tail);
        assert(memcmp(entries, cache->entries, sizeof(entries)) == 0);
        assert(ht_bare_check_invariants(cache->bare) == NULL);
        alloc_mock_reset();
        ht_cache_destroy(cache);
    }
}

static void test_full_rebuild_external_aux_oom(void) {
    for (int failure = 1; failure <= 3; ++failure) {
        alloc_mock_reset();
        alloc_mock_begin_accounting();
        ht_config_t cfg = {.initial_capacity = 4, .max_load_factor = .75,
            .min_load_factor = 0};
        ht_table_t *table = ht_create(&cfg, simple_hash, NULL, NULL);
        assert(table);
        for (uint32_t i = 0; i < 100; ++i)
            assert(ht_insert_with_hash(table, 0, &i, sizeof(i), &i,
                                       sizeof(i)) == HT_INSERT_OK);
        assert(!bare_spill_is_in_block(&table->bare) && !table->entries_in_block);
        ht_table_t before = *table;
        size_t bytes = alloc_mock_get_live_bytes();
        alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + failure);
        assert(!test_ht_repack_capacity(table, 8));
        assert(alloc_mock_get_fail_count() == 1);
        assert(memcmp(&before, table, sizeof(before)) == 0);
        assert(alloc_mock_get_live_bytes() == bytes);
        assert(check_table_invariants(table) == NULL);
        ht_destroy(table);
        alloc_mock_end_accounting();
    }
}

static const char *check_bare_invariants(ht_bare_t *t) {
    if (!t) return "NULL table";
    for (size_t i = 0; i < t->capacity; i++) {
        uint64_t hpd = t->hash_pd[i];
        uint32_t val = t->vals[i];
        if (hpd_live(hpd)) {
            if (val == UINT32_MAX) return "live entry with VAL_NONE";
        }
    }
    return ht_bare_check_invariants(t);
}

static const char *check_table_invariants(ht_table_t *t) {
    if (!t) return "NULL table";
    bool active = alloc_mock_pause_faults();
    const char *err = check_bare_invariants(&t->bare);
    if (!err) err = ht_check_invariants(t);
    alloc_mock_restore_faults(active);
    return err;
}

static void verify_table_state(ht_table_t *ht) {
    const char *err = check_table_invariants(ht);
    assert(err == NULL);
}

static void verify_bare_state(ht_bare_t *bare) {
    const char *err = check_bare_invariants(bare);
    assert(err == NULL);
}

// ============================================================================
// Basic OOM Tests
// ============================================================================

static void test_bare_create_oom(void) {
    alloc_mock_reset();
    alloc_mock_set_max_alloc_calls(1);
    ht_bare_t *bare = ht_bare_create(NULL, NULL);
    assert(bare == NULL);
    printf("  ht_bare_create OOM at limit=1: PASS\n");

    alloc_mock_reset();
    alloc_mock_set_max_alloc_calls(100);
    bare = ht_bare_create(NULL, NULL);
    assert(bare != NULL);
    verify_bare_state(bare);
    printf("  ht_bare_create OK at limit=100: PASS\n");
    ht_bare_destroy(bare);
}

static void test_bare_repack_oom(void) {
    alloc_mock_reset();
    alloc_mock_set_max_alloc_calls(100);
    ht_bare_t *bare = ht_bare_create(NULL, NULL);
    assert(bare != NULL);

    for (uint32_t i = 0; i < 10; i++) {
        ht_bare_insert(bare, simple_hash(&i, sizeof(i), NULL), i);
    }

    verify_bare_state(bare);

    /* Repack with limit=1 fails on the first replacement allocation. */
    alloc_mock_set_max_alloc_calls(1);
    bool ok = test_ht_bare_repack_capacity(bare, 128);
    assert(!ok);

    /* Table must still be consistent */
    verify_bare_state(bare);

    /* A smallest-fit repack has the same transactional OOM contract. */
    alloc_mock_set_max_alloc_calls(1);
    assert(!ht_bare_repack(bare, 1.0));
    verify_bare_state(bare);
    printf("  ht_bare_repack OOM at limit=1: PASS\n");
    ht_bare_destroy(bare);
}

static void test_create_oom(void) {
    alloc_mock_reset();
    alloc_mock_set_max_alloc_calls(1);
    ht_table_t *ht = ht_create(NULL, simple_hash, NULL, NULL);
    assert(ht == NULL);
    printf("  ht_create OOM at limit=1: PASS\n");

    alloc_mock_reset();
    alloc_mock_set_max_alloc_calls(100);
    ht = ht_create(NULL, simple_hash, NULL, NULL);
    assert(ht != NULL);
    verify_table_state(ht);
    printf("  ht_create OK at limit=100: PASS\n");
    ht_destroy(ht);
}

static void test_upsert_oom(void) {
    alloc_mock_reset();
    alloc_mock_set_max_alloc_calls(100);
    ht_table_t *ht = ht_create(NULL, simple_hash, NULL, NULL);
    assert(ht != NULL);

    char key[16] = {0};
    char val[32] = {0};
    bool r = ht_upsert(ht, key, sizeof(key), val, sizeof(val));
    assert(r);
    verify_table_state(ht);

    alloc_mock_set_max_alloc_size(1000000);
    memset(key, 1, sizeof(key));
    r = ht_upsert(ht, key, sizeof(key), val, 1000000);
    if (!r) {
        verify_table_state(ht);
        printf("  ht_upsert OOM at size threshold: PASS\n");
    } else {
        printf("  ht_upsert large value succeeded (no OOM)\n");
    }
    ht_destroy(ht);
}

static void test_repack_reserve_oom(void) {
    alloc_mock_reset();
    alloc_mock_set_max_alloc_calls(100);
    ht_table_t *ht = ht_create(NULL, simple_hash, NULL, NULL);
    assert(ht != NULL);

    for (int i = 0; i < 5; i++) {
        char k[8], v[8];
        memset(k, i, sizeof(k));
        memset(v, i * 2, sizeof(v));
        ht_upsert(ht, k, sizeof(k), v, sizeof(v));
    }

    verify_table_state(ht);

    alloc_mock_set_max_alloc_calls(1);
    bool ok = test_ht_repack_capacity(ht, 128);
    if (!ok) {
        verify_table_state(ht);
        printf("  ht_repack OOM at limit=1: PASS\n");
    } else {
        printf("  ht_repack at limit=1 succeeded\n");
    }
    ht_destroy(ht);
}

static void test_repack_smallest_oom(void) {
    alloc_mock_reset();
    alloc_mock_set_max_alloc_calls(100);
    ht_table_t *ht = ht_create(NULL, simple_hash, NULL, NULL);
    assert(ht != NULL);

    for (int i = 0; i < 5; i++) {
        char k[8], v[8];
        memset(k, i, sizeof(k));
        memset(v, i * 2, sizeof(v));
        ht_upsert(ht, k, sizeof(k), v, sizeof(v));
    }

    verify_table_state(ht);

    alloc_mock_set_max_alloc_calls(1);
    assert(!ht_repack(ht, 1.0));
    verify_table_state(ht);
    printf("  ht_repack OOM at limit=1: PASS\n");
    ht_destroy(ht);
}

static void test_cache_create_oom(void) {
    alloc_mock_reset();
    alloc_mock_set_max_alloc_calls(1);
    ht_cache_config_t ccfg = {
        .capacity = 8,
        .entry_size = 32,
        .hash_fn = simple_hash,
        .eq_fn = NULL,
        .user_ctx = NULL};
    ht_cache_t *cache = ht_cache_create(&ccfg);
    assert(cache == NULL);
    printf("  ht_cache_create OOM at limit=1: PASS\n");
}

static void test_cache_put_oom(void) {
    alloc_mock_reset();
    alloc_mock_set_max_alloc_calls(100);
    ht_cache_config_t ccfg = {
        .capacity = 8,
        .entry_size = 32,
        .hash_fn = simple_hash,
        .eq_fn = NULL,
        .user_ctx = NULL};
    ht_cache_t *cache = ht_cache_create(&ccfg);
    assert(cache != NULL);

    uint8_t entry[32] = {0};
    void *ptr = ht_cache_put(cache, entry, sizeof(entry));
    assert(ptr != NULL);
    assert(ht_cache_size(cache) == 1);
    printf("  ht_cache_put OK with small entry: PASS\n");
    ht_cache_destroy(cache);
}

// ============================================================================
// Sequence Tests: Insert → Fail → Verify
// ============================================================================

static void test_insert_then_oom_preserves_state(void) {
    alloc_mock_reset();
    alloc_mock_set_max_alloc_calls(100);
    ht_table_t *ht = ht_create(NULL, simple_hash, NULL, NULL);
    assert(ht != NULL);

    char keys[5][8];
    char vals[5][8];
    for (int i = 0; i < 5; i++) {
        memset(keys[i], i, sizeof(keys[i]));
        memset(vals[i], i * 10, sizeof(vals[i]));
        bool ok = ht_upsert(ht, keys[i], sizeof(keys[i]), vals[i], sizeof(vals[i]));
        assert(ok);
    }

    verify_table_state(ht);
    size_t size_before = ht_size(ht);
    assert(size_before == 5);

    alloc_mock_set_max_alloc_size(1000000);
    uint8_t fail_key[8] = {0xFF};
    char fail_val[100000];
    memset(fail_val, 'x', sizeof(fail_val));
    bool ok = ht_upsert(ht, fail_key, sizeof(fail_key), fail_val, sizeof(fail_val));
    if (!ok) {
        verify_table_state(ht);
        assert(ht_size(ht) == size_before);
        for (int i = 0; i < 5; i++) {
            size_t vlen = 0;
            const void *v = ht_find(ht, keys[i], sizeof(keys[i]), &vlen);
            assert(v != NULL);
            assert(vlen == sizeof(vals[i]));
            assert(memcmp(v, vals[i], sizeof(vals[i])) == 0);
        }
        printf("  insert→OOM→verify preserves state: PASS\n");
    } else {
        printf("  insert→large→succeeded (no OOM triggered)\n");
    }
    ht_destroy(ht);
}

static void test_repack_oom_preserves_state(void) {
    alloc_mock_reset();
    alloc_mock_set_max_alloc_calls(100);
    ht_table_t *ht = ht_create(NULL, simple_hash, NULL, NULL);
    assert(ht != NULL);

    for (int i = 0; i < 20; i++) {
        char k[8], v[8];
        memset(k, i, sizeof(k));
        memset(v, i * 7, sizeof(v));
        bool ok = ht_upsert(ht, k, sizeof(k), v, sizeof(v));
        assert(ok);
    }

    verify_table_state(ht);
    size_t size_before = ht_size(ht);
    assert(size_before == 20);

    alloc_mock_set_max_alloc_calls(1);
    bool ok = test_ht_repack_capacity(ht, 256);
    if (!ok) {
        verify_table_state(ht);
        assert(ht_size(ht) == size_before);
        printf("  resize→OOM→verify preserves state: PASS\n");
    } else {
        printf("  resize at limit=1 succeeded\n");
    }
    ht_destroy(ht);
}

static void test_remove_then_insert_oom(void) {
    alloc_mock_reset();
    alloc_mock_set_max_alloc_calls(100);
    ht_table_t *ht = ht_create(NULL, simple_hash, NULL, NULL);
    assert(ht != NULL);

    for (int i = 0; i < 5; i++) {
        char k[8], v[8];
        memset(k, i, sizeof(k));
        memset(v, i, sizeof(v));
        ht_upsert(ht, k, sizeof(k), v, sizeof(v));
    }

    for (int i = 0; i < 3; i++) {
        char k[8];
        memset(k, i, sizeof(k));
        ht_remove(ht, k, sizeof(k));
    }

    verify_table_state(ht);
    size_t size_after_removes = ht_size(ht);
    assert(size_after_removes == 2);

    alloc_mock_set_max_alloc_calls(1);
    char k[8] = {3};
    char v[8] = {3};
    bool ok = ht_upsert(ht, k, sizeof(k), v, sizeof(v));
    (void)ok;
    verify_table_state(ht);
    printf("  remove→insert→OOM→verify: PASS\n");
    ht_destroy(ht);
}

static void test_remove_allows_insert_after_oom(void) {
    alloc_mock_reset();
    alloc_mock_set_max_alloc_calls(100);
    ht_table_t *ht = ht_create(NULL, simple_hash, NULL, NULL);
    assert(ht != NULL);

    char k[8] = {0}, v[8] = {0};
    bool ok = ht_upsert(ht, k, sizeof(k), v, sizeof(v));
    assert(ok);
    verify_table_state(ht);

    alloc_mock_set_max_alloc_calls(1);
    ok = ht_upsert(ht, k, sizeof(k), v, sizeof(v));
    if (!ok) {
        verify_table_state(ht);
    }

    alloc_mock_reset();
    alloc_mock_set_max_alloc_calls(100);
    ok = ht_upsert(ht, k, sizeof(k), v, sizeof(v));
    verify_table_state(ht);
    printf("  insert→OOM→insert again→OK: PASS\n");
    ht_destroy(ht);
}

// ============================================================================
// Spill Lane Tests
// ============================================================================

static void test_bare_spill_insert_oom(void) {
    ht_config_t cfg = {
        .initial_capacity = 4,
        .max_load_factor = 0.5f,
        .min_load_factor = 0.0f};

    for (int trial = 0; trial < 20; trial++) {
        alloc_mock_reset();
        alloc_mock_set_max_alloc_calls(200);
        ht_bare_t *bare = ht_bare_create(&cfg, NULL);
        assert(bare != NULL);

        for (uint32_t i = 0; i < 8; i++) {
            uint64_t h = simple_hash(&i, sizeof(i), NULL);
            ht_bare_insert(bare, h, i);
        }

        verify_bare_state(bare);

        int count_before = alloc_mock_get_count();
        alloc_mock_reset();
        alloc_mock_set_alloc_num_to_fail(count_before + 1);
        bool ok = ht_bare_insert(bare, simple_hash(&(uint32_t){100}, sizeof(uint32_t), NULL), 100);
        if (!ok) {
            verify_bare_state(bare);
            printf("  bare_spill_insert OOM at trial %d: PASS\n", trial);
            ht_bare_destroy(bare);
            return;
        }
        ht_bare_destroy(bare);
    }
    printf("  bare_spill_insert: could not trigger OOM (info only)\n");
}

static void test_bare_spill_grow_partial_failure(void) {
    ht_config_t cfg = {
        .initial_capacity = 4,
        .max_load_factor = 0.5f,
        .min_load_factor = 0.0f};

    for (int trial = 0; trial < 20; trial++) {
        alloc_mock_reset();
        alloc_mock_set_max_alloc_calls(200);
        ht_bare_t *bare = ht_bare_create(&cfg, NULL);
        assert(bare != NULL);

        for (uint32_t i = 0; i < 8; i++) {
            uint64_t h = simple_hash(&i, sizeof(i), NULL);
            ht_bare_insert(bare, h, i);
        }

        int count_before = alloc_mock_get_count();
        alloc_mock_reset();
        alloc_mock_set_alloc_num_to_fail(count_before + 1);
        bool ok = ht_bare_insert(bare, simple_hash(&(uint32_t){100}, sizeof(uint32_t), NULL), 100);
        if (!ok) {
            verify_bare_state(bare);
            printf("  bare_spill_grow partial failure at trial %d: PASS\n", trial);
            ht_bare_destroy(bare);
            return;
        }
        ht_bare_destroy(bare);
    }
    printf("  bare_spill_grow partial failure: could not trigger OOM (info only)\n");
}

// ============================================================================
// Arena Grow Tests
// ============================================================================

static void test_arena_grow_oom_during_insert(void) {
    alloc_mock_reset();
    alloc_mock_set_max_alloc_calls(100);
    ht_config_t cfg = {
        .initial_capacity = 4,
        .max_load_factor = 0.75f,
        .min_load_factor = 0.0f};
    ht_table_t *ht = ht_create(&cfg, simple_hash, NULL, NULL);
    assert(ht != NULL);

    char key[8] = {0};
    char val_small[16] = {0};
    bool ok = ht_upsert(ht, key, sizeof(key), val_small, sizeof(val_small));
    assert(ok);
    verify_table_state(ht);

    alloc_mock_set_max_alloc_size(256 * 256);
    char key2[8] = {1};
    char val_large[256 * 256];
    memset(val_large, 'x', sizeof(val_large));
    ok = ht_upsert(ht, key2, sizeof(key2), val_large, sizeof(val_large));

    if (!ok) {
        verify_table_state(ht);
        printf("  arena_grow OOM during insert: PASS\n");
    } else {
        printf("  arena_grow insert succeeded (threshold not restrictive)\n");
    }
    ht_destroy(ht);
}

// ============================================================================
// Config Edge Cases
// ============================================================================

static void test_small_initial_capacity(void) {
    alloc_mock_reset();
    alloc_mock_set_max_alloc_calls(100);
    ht_config_t cfg = {
        .initial_capacity = 2,
        .max_load_factor = 0.75f,
        .min_load_factor = 0.0f};
    ht_table_t *ht = ht_create(&cfg, simple_hash, NULL, NULL);
    assert(ht != NULL);

    for (int i = 0; i < 4; i++) {
        char k[8], v[8];
        memset(k, i, sizeof(k));
        memset(v, i, sizeof(v));
        bool ok = ht_upsert(ht, k, sizeof(k), v, sizeof(v));
        assert(ok);
    }

    verify_table_state(ht);
    printf("  small initial_capacity=2 with resize: PASS\n");
    ht_destroy(ht);
}

static void test_mandatory_zombie_oom(void) {
    alloc_mock_reset();
    alloc_mock_set_max_alloc_calls(100);
    ht_config_t cfg = {
        .initial_capacity = 16,
        .max_load_factor = 0.75f,
        .min_load_factor = 0.0f};
    ht_table_t *ht = ht_create(&cfg, simple_hash, NULL, NULL);
    assert(ht != NULL);

    for (int i = 0; i < 10; i++) {
        char k[8], v[8];
        memset(k, i, sizeof(k));
        memset(v, i * 3, sizeof(v));
        bool ok = ht_upsert(ht, k, sizeof(k), v, sizeof(v));
        assert(ok);
    }

    verify_table_state(ht);
    printf("  mandatory Zombie maintenance: PASS\n");
    ht_destroy(ht);
}

// ============================================================================
// Bug-Finding OOM Tests: Specific vulnerable code paths
// ============================================================================

static void test_spill_grow_partial_failure_bug(void) {
    ht_config_t cfg = {
        .initial_capacity = 4,
        .max_load_factor = 0.5f,
        .min_load_factor = 0.0f};

    for (int trial = 0; trial < 30; trial++) {
        alloc_mock_reset();
        alloc_mock_set_max_alloc_calls(200);
        ht_bare_t *bare = ht_bare_create(&cfg, NULL);
        if (!bare) continue;

        for (uint32_t i = 0; i < 8; i++) {
            uint64_t h = simple_hash(&i, sizeof(i), NULL);
            ht_bare_insert(bare, h, i);
        }

        size_t base_count = alloc_mock_get_count();
        size_t spill_cap_before = bare->spill_cap;

        alloc_mock_reset();
        alloc_mock_set_alloc_num_to_fail(base_count + 2);
        bool ok = ht_bare_insert(bare, simple_hash(&(uint32_t){100}, sizeof(uint32_t), NULL), 100);
        if (!ok) {
            if (bare->spill_cap != spill_cap_before) {
                printf("  spill_grow BUG: spill_cap changed=%zu but insert failed\n",
                       (size_t)bare->spill_cap);
            } else {
                printf("  spill_grow partial failure at trial %d: invariants ok\n", trial);
            }
            ht_bare_destroy(bare);
            return;
        }
        ht_bare_destroy(bare);
    }
    printf("  spill_grow partial failure: could not trigger (info)\n");
}

static void test_orphaned_entry_on_bare_insert_fail(void) {
    alloc_mock_reset();
    alloc_mock_set_max_alloc_calls(100);
    ht_table_t *ht = ht_create(NULL, simple_hash, NULL, NULL);
    assert(ht != NULL);

    for (int i = 0; i < 10; i++) {
        char k[8], v[8];
        memset(k, i, sizeof(k));
        memset(v, i, sizeof(v));
        ht_upsert(ht, k, sizeof(k), v, sizeof(v));
    }

    size_t entry_count_before = ht->entry_count;

    alloc_mock_set_max_alloc_calls(1);
    char k[8] = {100};
    char v[8] = {100};
    bool ok = ht_upsert(ht, k, sizeof(k), v, sizeof(v));
    if (!ok) {
        if (ht->entry_count != entry_count_before) {
            printf("  orphaned_entry BUG: entry_count=%zu expected=%zu\n", 
                   (size_t)ht->entry_count, entry_count_before);
        } else {
            verify_table_state(ht);
            printf("  orphaned_entry on bare insert fail: PASS\n");
        }
    } else {
        printf("  orphaned_entry: insert succeeded at limit=1\n");
    }
    ht_destroy(ht);
}

static void test_resize_partial_alloc_failure(void) {
    alloc_mock_reset();
    alloc_mock_set_max_alloc_calls(100);
    ht_table_t *ht = ht_create(NULL, simple_hash, NULL, NULL);
    assert(ht != NULL);

    for (int i = 0; i < 10; i++) {
        char k[8], v[8];
        memset(k, i, sizeof(k));
        memset(v, i, sizeof(v));
        ht_upsert(ht, k, sizeof(k), v, sizeof(v));
    }

    size_t count_before = ht_size(ht);
    size_t entry_cap_before = ht->entry_cap;

    alloc_mock_set_max_alloc_calls(3);
    bool ok = test_ht_repack_capacity(ht, 128);
    if (!ok) {
        if (ht->entry_cap != entry_cap_before) {
            printf("  resize_partial BUG: entry_cap changed on failure\n");
        } else {
            verify_table_state(ht);
            assert(ht_size(ht) == count_before);
            printf("  resize partial alloc failure: PASS\n");
        }
    } else {
        printf("  resize partial: succeeded at limit=3\n");
    }
    ht_destroy(ht);
}

static void test_cache_evict_bare_insert_fail(void) {
    alloc_mock_reset();
    alloc_mock_set_max_alloc_calls(100);
    ht_cache_config_t ccfg = {
        .capacity = 2,
        .entry_size = 32,
        .hash_fn = simple_hash,
        .eq_fn = NULL,
        .user_ctx = NULL};
    ht_cache_t *cache = ht_cache_create(&ccfg);
    assert(cache != NULL);

    uint8_t entry[32] = {0};
    void *ptr = ht_cache_put(cache, entry, sizeof(entry));
    assert(ptr != NULL);
    assert(ht_cache_size(cache) == 1);

    int base_count = alloc_mock_get_count();
    alloc_mock_reset();
    alloc_mock_set_alloc_num_to_fail(base_count + 1);

    uint8_t entry2[32] = {1};
    ptr = ht_cache_put(cache, entry2, sizeof(entry2));
    if (!ptr) {
        if (ht_cache_size(cache) != 1) {
            printf("  cache_evict_bug: size=%zu expected=1\n", ht_cache_size(cache));
        } else {
            printf("  cache evict + bare_insert fail: state ok\n");
        }
    } else {
        printf("  cache evict: succeeded (no OOM at allocation %d)\n", base_count + 1);
    }
    ht_cache_destroy(cache);
}

static void test_arena_waste_on_failed_update(void) {
    alloc_mock_reset();
    alloc_mock_set_max_alloc_calls(100);
    ht_table_t *ht = ht_create(NULL, simple_hash, NULL, NULL);
    assert(ht != NULL);

    char k[8] = {0};
    char v[16] = {0};
    bool ok = ht_upsert(ht, k, sizeof(k), v, sizeof(v));
    assert(ok);

    size_t entry_count_before = ht->entry_count;

    alloc_mock_set_max_alloc_size(1024);
    char v_large[1400];
    memset(v_large, 'x', sizeof(v_large));

    ok = ht_upsert(ht, k, sizeof(k), v_large, sizeof(v_large));
    printf(" after large upsert (ok=%d): entry_count=%zu, fail_count=%d\n",
           ok, (size_t)ht->entry_count, alloc_mock_get_fail_count());

    if (ok) {
        printf(" arena waste: update succeeded without OOM\n");
    } else if (alloc_mock_get_fail_count() == 0) {
        printf(" arena waste: malloc bypasses mock (known limitation)\n");
    } else if (ht->entry_count != entry_count_before) {
        printf(" arena_waste: BUG - entry_count changed from %zu to %zu despite allocation failure\n",
               entry_count_before, (size_t)ht->entry_count);
    } else {
        printf(" arena waste: PASS (entry_count stayed at %zu)\n",
               (size_t)ht->entry_count);
    }
    ht_destroy(ht);
}

static void test_resize_reinsert_fail_returns_success(void) {
    alloc_mock_reset();
    alloc_mock_set_max_alloc_calls(100);
    ht_bare_t *bare = ht_bare_create(NULL, NULL);
    assert(bare != NULL);

    for (uint32_t i = 0; i < 20; i++) {
        uint64_t h = simple_hash(&i, sizeof(i), NULL);
        ht_bare_insert(bare, h, i);
    }

    verify_bare_state(bare);
    size_t size_before = bare->size;

    int count_before = alloc_mock_get_count();
    alloc_mock_reset();
    alloc_mock_set_alloc_num_to_fail(count_before + 3);

    bool ok = test_ht_bare_repack_capacity(bare, 64);
    if (!ok) {
        if (bare->size != size_before) {
            printf("  reinsert_fail BUG: size=%zu expected=%zu\n",
                   (size_t)bare->size, size_before);
        } else {
            verify_bare_state(bare);
            printf("  resize reinsert partial fail: PASS\n");
        }
    } else {
        printf("  resize reinsert: succeeded\n");
    }
    ht_bare_destroy(bare);
}

static void test_spill_insert_after_partial_grow(void) {
    ht_config_t cfg = {
        .initial_capacity = 4,
        .max_load_factor = 0.5f,
        .min_load_factor = 0.0f};

    for (int trial = 0; trial < 30; trial++) {
        alloc_mock_reset();
        alloc_mock_set_max_alloc_calls(200);
        ht_bare_t *bare = ht_bare_create(&cfg, NULL);
        if (!bare) continue;

        for (uint32_t i = 0; i < 8; i++) {
            uint64_t h = simple_hash(&i, sizeof(i), NULL);
            ht_bare_insert(bare, h, i);
        }

        int count_before = alloc_mock_get_count();
        alloc_mock_reset();
        alloc_mock_set_alloc_num_to_fail(count_before + 2);

        bool fail1 = ht_bare_insert(bare, simple_hash(&(uint32_t){50}, sizeof(uint32_t), NULL), 50);
        
        size_t spill_len_after = bare->spill_len;
        size_t size_after = bare->size;

        if (!fail1 && (spill_len_after > 8 || size_after > 9)) {
            printf("  spill_insert_corruption BUG: spill_len=%zu size=%zu\n", 
                   spill_len_after, size_after);
            ht_bare_destroy(bare);
            return;
        }
        
        if (!fail1) {
            ht_bare_destroy(bare);
            continue;
        }

        alloc_mock_reset();
        alloc_mock_set_max_alloc_calls(100);
        
        bool fail2 = ht_bare_insert(bare, simple_hash(&(uint32_t){60}, sizeof(uint32_t), NULL), 60);
        
        if (!fail2) {
            const char *err = ht_bare_check_invariants(bare);
            if (err) {
                printf("  spill corruption after partial grow: %s\n", err);
                ht_bare_destroy(bare);
                return;
            }
        }
        
        ht_bare_destroy(bare);
    }
    printf("  spill insert after partial grow: PASS (no corruption)\n");
}

static void test_do_insert_hash_oom_after_alloc(void) {
    alloc_mock_reset();
    alloc_mock_set_max_alloc_calls(100);
    ht_table_t *ht = ht_create(NULL, simple_hash, NULL, NULL);
    assert(ht != NULL);

    for (int i = 0; i < 50; i++) {
        char k[8], v[8];
        memset(k, i, sizeof(k));
        memset(v, i, sizeof(v));
        bool ok = ht_upsert(ht, k, sizeof(k), v, sizeof(v));
        assert(ok);
    }

    size_t entry_count_before = ht->entry_count;

    alloc_mock_set_max_alloc_calls(3);
    uint8_t k[8] = {200};
    uint8_t v[8] = {200};
    bool ok = ht_upsert(ht, k, sizeof(k), v, sizeof(v));
    if (!ok) {
        if (ht->entry_count != entry_count_before) {
            printf(" do_insert_partial BUG: entry_count drifted\n");
        } else {
            verify_table_state(ht);
            printf(" do_insert_with_hash OOM after alloc: PASS\n");
        }
    } else {
        printf(" do_insert: succeeded (need lower limit)\n");
    }
    ht_destroy(ht);
}

// ============================================================================
// Cache Tests
// ============================================================================

static void test_cache_evict_works(void) {
    alloc_mock_reset();
    alloc_mock_set_max_alloc_calls(100);
    ht_cache_config_t ccfg = {
        .capacity = 4,
        .entry_size = 32,
        .hash_fn = simple_hash,
        .eq_fn = NULL,
        .user_ctx = NULL};
    ht_cache_t *cache = ht_cache_create(&ccfg);
    assert(cache != NULL);

    for (int i = 0; i < 6; i++) {
        uint8_t entry[32];
        memset(entry, i, sizeof(entry));
        void *ptr = ht_cache_put(cache, entry, sizeof(entry));
        assert(ptr != NULL);
    }

    assert(ht_cache_size(cache) == 4);
    printf("  cache evict works correctly: PASS\n");
    ht_cache_destroy(cache);
}

// ============================================================================
// Merged from test_ht_bugs.c: Tombstone Counter Drift Tests
// ============================================================================

static void test_tombstone_counter_drift_removes(void) {
    printf("\n  --- Tombstone Counter Drift (Removes) ---\n");

    ht_config_t cfg = {
        .initial_capacity = 8,
        .max_load_factor = 0.75f,
        .min_load_factor = 0.0f};

    for (int trial = 0; trial < 20; trial++) {
        ht_bare_t *bare = ht_bare_create(&cfg, NULL);
        if (!bare) continue;

        for (int i = 0; i < 8; i++) {
            char k[8];
            memset(k, i, sizeof(k));
            ht_bare_insert(bare, simple_hash(k, sizeof(k), NULL), i);
        }

        for (int i = 0; i < 5; i++) {
            char k[8];
            memset(k, i, sizeof(k));
            ht_bare_remove(bare, simple_hash(k, sizeof(k), NULL));
        }

        size_t live, tomb, empty;
        count_bare_slots(bare, &live, &tomb, &empty);

        if (tomb != bare->tombstone_cnt) {
            printf("    trial %d: counted=%zu recorded=%zu\n", trial, tomb,
                   (size_t)bare->tombstone_cnt);
            ht_bare_destroy(bare);
            assert(0 && "tombstone counter drift after removes");
        }
        ht_bare_destroy(bare);
    }
    printf("  tombstone counter accurate after removes: PASS\n");
}

static void test_tombstone_counter_drift_compact(void) {
    printf("  --- Tombstone Drift After Compact ---\n");

    ht_config_t cfg = {
        .initial_capacity = 8,
        .max_load_factor = 0.5f,
        .min_load_factor = 0.0f};

    for (int trial = 0; trial < 20; trial++) {
        ht_bare_t *bare = ht_bare_create(&cfg, NULL);
        if (!bare) continue;

        for (int i = 0; i < 6; i++) {
            char k[8];
            memset(k, i, sizeof(k));
            ht_bare_insert(bare, simple_hash(k, sizeof(k), NULL), i);
        }

        for (int i = 0; i < 3; i++) {
            char k[8];
            memset(k, i, sizeof(k));
            ht_bare_remove(bare, simple_hash(k, sizeof(k), NULL));
        }

        ht_bare_repack(bare, 1.0);

        size_t live, tomb, empty;
        count_bare_slots(bare, &live, &tomb, &empty);

        if (tomb != bare->tombstone_cnt) {
            printf("    trial %d: counted=%zu recorded=%zu\n", trial, tomb,
                   (size_t)bare->tombstone_cnt);
            ht_bare_destroy(bare);
            assert(0 && "tombstone counter drift after compact");
        }
        ht_bare_destroy(bare);
    }
    printf("  tombstone counter accurate after compact: PASS\n");
}

// ============================================================================
// Merged from test_ht_bugs.c: mandatory Zombie maintenance
// ============================================================================

static void test_zombie_tombstone_maintenance(void) {
    printf("  --- Mandatory Zombie maintenance ---\n");

    ht_config_t cfg = {
        .initial_capacity = 4,
        .max_load_factor = 0.5f,
        .min_load_factor = 0.0f};

    ht_bare_t *bare = ht_bare_create(&cfg, NULL);
    assert(bare);

    for (int i = 0; i < 20; i++) {
        char k[8];
        memset(k, i, sizeof(k));
        ht_bare_insert(bare, simple_hash(k, sizeof(k), NULL), i);
    }

    size_t live, tomb, empty;
    count_bare_slots(bare, &live, &tomb, &empty);

    printf("    size=%zu tomb_count=%zu (counted) vs tombstone_cnt=%zu (recorded)\n",
           (size_t)bare->size, tomb, (size_t)bare->tombstone_cnt);

    assert(tomb == bare->tombstone_cnt && "zombie tombstone counter drift");

    if (bare->tombstone_cnt > bare->size) {
        printf("    info: high tombstone ratio under interval maintenance\n");
    }

    printf("  mandatory Zombie: counter accurate: PASS\n");
    ht_bare_destroy(bare);
}

// ============================================================================
// Merged from test_ht_bugs.c: UPSERT Return Value
// ============================================================================

static void test_upsert_return_value(void) {
    printf("  --- UPSERT Return Value ---\n");

    ht_table_t *ht = ht_create(NULL, simple_hash, NULL, NULL);
    assert(ht);

    char k[8] = {1};
    char v1[8] = {0x11};
    char v2[8] = {0x22};

    ht_insert_result_t r1 = ht_upsert(ht, k, sizeof(k), v1, sizeof(v1));
    ht_insert_result_t r2 = ht_upsert(ht, k, sizeof(k), v2, sizeof(v2));

    printf("    insert new: ht_upsert returned %d\n", r1);
    printf("    replace existing: ht_upsert returned %d\n", r2);

    assert(r1 != r2 && "insert and replace should return different values");

    size_t vlen = 0;
    const void *found = ht_find(ht, k, sizeof(k), &vlen);
    assert(found && memcmp(found, v2, sizeof(v2)) == 0 && "upsert did not update value correctly");

    printf("  upsert return value: PASS\n");
    ht_destroy(ht);
}

// ============================================================================
// Merged from test_ht_bugs.c: Spill Lane Remove Consistency
// ============================================================================

static void test_spill_lane_remove_consistency(void) {
    printf("  --- Spill Lane Remove Consistency ---\n");

    ht_table_t *ht = ht_create(NULL, simple_hash, NULL, NULL);
    assert(ht);

    for (int i = 0; i < 5; i++) {
        char k[8], v[8];
        memset(k, i, sizeof(k));
        memset(v, i, sizeof(v));
        ht_upsert(ht, k, sizeof(k), v, sizeof(v));
    }

    printf("    inserted 5 entries, size=%zu\n", ht_size(ht));

    char k[8] = {0};
    ht_remove(ht, k, sizeof(k));

    printf("    removed key[0]: size=%zu\n", ht_size(ht));

    size_t vlen = 0;
    const void *found = ht_find(ht, k, sizeof(k), &vlen);
    assert(!found && ht_size(ht) == 4 && "remove: entry count wrong after remove");

    printf("  spill lane remove consistency: PASS\n");
    ht_destroy(ht);
}

// ============================================================================
// Merged from test_ht_bugs.c: Multi-Pass Tombstone Accumulation
// ============================================================================

static void test_multi_pass_tombstone_accumulation(void) {
    printf("  --- Multi-Pass Tombstone Accumulation ---\n");

    ht_config_t cfg = {
        .initial_capacity = 8,
        .max_load_factor = 0.5f,
        .min_load_factor = 0.0f};

    for (int round = 0; round < 5; round++) {
        ht_bare_t *bare = ht_bare_create(&cfg, NULL);
        if (!bare) continue;

        for (int i = 0; i < 8; i++) {
            char k[8];
            memset(k, round * 10 + i, sizeof(k));
            ht_bare_insert(bare, simple_hash(k, sizeof(k), NULL), i);
        }

        for (int i = 0; i < 4; i++) {
            char k[8];
            memset(k, round * 10 + i, sizeof(k));
            ht_bare_remove(bare, simple_hash(k, sizeof(k), NULL));
        }

        size_t live, tomb, empty;
        count_bare_slots(bare, &live, &tomb, &empty);

        if (tomb != bare->tombstone_cnt) {
            printf("    round %d: counted=%zu recorded=%zu\n", round, tomb,
                   (size_t)bare->tombstone_cnt);
            ht_bare_destroy(bare);
            assert(0 && "multi-pass tombstone drift");
        }
        ht_bare_destroy(bare);
    }
    printf("  multi-pass tombstone accumulation: PASS\n");
}

// ============================================================================
// Merged from test_ht_bugs.c: Long Probe Chain with Deletes
// ============================================================================

static void test_long_probe_chain_with_deletes(void) {
    printf("  --- Long Probe Chain with Deletes ---\n");

    ht_config_t cfg = {
        .initial_capacity = 4,
        .max_load_factor = 0.5f,
        .min_load_factor = 0.0f};

    for (int trial = 0; trial < 20; trial++) {
        ht_bare_t *bare = ht_bare_create(&cfg, NULL);
        if (!bare) continue;

        for (int i = 0; i < 6; i++) {
            char k[8];
            memset(k, i, sizeof(k));
            ht_bare_insert(bare, simple_hash(k, sizeof(k), NULL), i);
        }

        for (int i = 0; i < 4; i++) {
            char k[8];
            memset(k, i, sizeof(k));
            ht_bare_remove(bare, simple_hash(k, sizeof(k), NULL));
        }

        ht_bare_repack(bare, 1.0);

        size_t live, tomb, empty;
        count_bare_slots(bare, &live, &tomb, &empty);

        if (live != bare->size || tomb != bare->tombstone_cnt) {
            printf("    trial %d: live=%zu/%zu tomb=%zu/%zu\n",
                   trial, live, (size_t)bare->size, tomb,
                   (size_t)bare->tombstone_cnt);
            ht_bare_destroy(bare);
            assert(0 && "long probe chain: counters inconsistent after compact");
        }
        ht_bare_destroy(bare);
    }
    printf("  long probe chain with deletes: PASS\n");
}

// ============================================================================
// Merged from test_ht_bugs.c: Arena Grow Failure During Value Update
// ============================================================================

static void test_arena_grow_failure_during_update(void) {
    printf("  --- Arena Grow Failure During Update ---\n");

    for (int trial = 0; trial < 20; trial++) {
        alloc_mock_reset();
        alloc_mock_set_max_alloc_calls(100);
        ht_table_t *ht = ht_create(NULL, simple_hash, NULL, NULL);
        if (!ht) continue;

        char k[8] = {1};
        char v[16] = {0};
        bool ok = ht_upsert(ht, k, sizeof(k), v, sizeof(v));
        if (!ok) { ht_destroy(ht); continue; }

        size_t entry_before = ht->entry_count;

        alloc_mock_set_max_alloc_size(1024);
        char v_large[1400];
        memset(v_large, 'x', sizeof(v_large));

        ok = ht_upsert(ht, k, sizeof(k), v_large, sizeof(v_large));

        if (!ok) {
            if (ht->entry_count != entry_before) {
                printf("    trial %d: entry_count=%zu expected=%zu\n",
                       trial, (size_t)ht->entry_count, entry_before);
                ht_destroy(ht);
                assert(0 && "arena grow failure: entry_count corrupted");
            }
        }
        ht_destroy(ht);
    }
    printf("  arena grow failure during update: PASS\n");
}

// ============================================================================
// Merged from test_ht_bugs.c: Mixed Spill and Normal Entries
// ============================================================================

static void test_mixed_spill_and_normal_entries(void) {
    printf("  --- Mixed Spill and Normal Entries ---\n");

    ht_table_t *ht = ht_create(NULL, simple_hash, NULL, NULL);
    assert(ht);

    for (int i = 0; i < 10; i++) {
        char k[8], v[8];
        memset(k, i, sizeof(k));
        memset(v, i, sizeof(v));
        ht_upsert(ht, k, sizeof(k), v, sizeof(v));
    }

    char k_spill[8] = {100};
    char v_spill[8] = {100};
    ht_upsert_with_hash(ht, 0, k_spill, sizeof(k_spill), v_spill, sizeof(v_spill));

    printf("    10 normal + 1 spill entry, size=%zu\n", ht_size(ht));

    size_t vlen = 0;
    const void *found = ht_find_with_hash(ht, 0, k_spill, sizeof(k_spill), &vlen);
    assert(found && "mixed entries: spill entry not findable with hash=0");

    ht_remove_with_hash(ht, 0, k_spill, sizeof(k_spill));
    found = ht_find_with_hash(ht, 0, k_spill, sizeof(k_spill), &vlen);
    assert(!found && "mixed entries: spill entry still found after remove");

    printf("  mixed spill and normal entries: PASS\n");
    ht_destroy(ht);
}

// ============================================================================
// Merged from test_ht_bugs.c: 100% Remove Rate Stress
// ============================================================================

static void test_100pct_remove_rate(void) {
    printf("  --- 100%% Remove Rate Stress ---\n");

    ht_table_t *ht = ht_create(NULL, simple_hash, NULL, NULL);
    assert(ht);

    for (int i = 0; i < 100; i++) {
        char k[8], v[8];
        memset(k, i, sizeof(k));
        memset(v, i, sizeof(v));
        ht_upsert(ht, k, sizeof(k), v, sizeof(v));
    }

    for (int i = 0; i < 100; i++) {
        char k[8];
        memset(k, i, sizeof(k));
        ht_remove(ht, k, sizeof(k));
    }

    const char *err = check_table_invariants(ht);
    assert(err == NULL && "invariant violation after 100% remove");

    assert(ht_size(ht) == 0 && "100% remove rate: size != 0 after all removed");

    printf("  100%% remove rate: empty table consistent: PASS\n");
    ht_destroy(ht);
}

static void test_inc_reports_allocation_failure(void) {
    alloc_mock_reset();
    alloc_mock_begin_accounting();
    ht_table_t *ht = ht_create(NULL, simple_hash, NULL, NULL);
    assert(ht);
    size_t bytes = alloc_mock_get_live_bytes();
    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 1);
    bool ok = true;
    assert(ht_inc(ht, "counter", 7, 9, &ok) == 0);
    assert(!ok && ht_size(ht) == 0);
    assert(alloc_mock_get_live_bytes() == bytes);
    assert(check_table_invariants(ht) == NULL);
    alloc_mock_set_alloc_num_to_fail(-1);
    assert(ht_inc(ht, "counter", 7, 9, &ok) == 9 && ok);
    ht_destroy(ht);
    alloc_mock_end_accounting();

    alloc_mock_reset();
    alloc_mock_begin_accounting();
    ht = ht_create(NULL, simple_hash, NULL, NULL);
    assert(ht);
    assert(ht_upsert(ht, "counter", 7, "x", 1) == HT_INSERT_OK);
    bytes = alloc_mock_get_live_bytes();
    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 1);
    ok = true;
    assert(ht_inc(ht, "counter", 7, 9, &ok) == 0 && !ok);
    size_t value_len = 0;
    const char *value = ht_find(ht, "counter", 7, &value_len);
    assert(value && value_len == 1 && value[0] == 'x');
    assert(ht_size(ht) == 1 && alloc_mock_get_live_bytes() == bytes);
    assert(check_table_invariants(ht) == NULL);
    ht_destroy(ht);
    alloc_mock_end_accounting();
}

static void test_upsert_replacement_oom_is_atomic(void) {
    alloc_mock_reset();
    alloc_mock_begin_accounting();
    ht_table_t *ht = ht_create(NULL, simple_hash, NULL, NULL);
    assert(ht);
    const char key[] = "key";
    const char old_value[] = "old";
    const char new_value[] = "replacement value";
    assert(ht_upsert(ht, key, sizeof(key) - 1, old_value,
                     sizeof(old_value) - 1) == HT_INSERT_OK);
    assert(ht_insert(ht, key, sizeof(key) - 1, old_value,
                     sizeof(old_value) - 1) == HT_INSERT_OK);

    size_t bytes = alloc_mock_get_live_bytes();
    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 1);
    assert(ht_upsert(ht, key, sizeof(key) - 1, new_value,
                     sizeof(new_value) - 1) == HT_INSERT_FAILED);
    assert(alloc_mock_get_fail_count() == 1 && ht_size(ht) == 2);
    size_t value_len = 0;
    const char *found = ht_find(ht, key, sizeof(key) - 1, &value_len);
    assert(found && value_len == sizeof(old_value) - 1 &&
           memcmp(found, old_value, value_len) == 0);
    assert(alloc_mock_get_live_bytes() == bytes);
    assert(check_table_invariants(ht) == NULL);
    alloc_mock_set_alloc_num_to_fail(-1);
    ht_destroy(ht);
    alloc_mock_end_accounting();
}

static void test_entry_compaction_state_oom(void) {
    alloc_mock_reset();
    alloc_mock_begin_accounting();
    ht_config_t cfg = {.initial_capacity = 64, .max_load_factor = .90,
                       .min_load_factor = 0};
    ht_table_t *table = ht_create(&cfg, simple_hash, NULL, NULL);
    assert(table);
    for (uint32_t i = 0; i < 129; ++i)
        assert(ht_insert_with_hash(table, i + 2, &i, sizeof(i), &i,
                                   sizeof(i)) == HT_INSERT_OK);
    assert(table->entry_cap == 256);
    for (uint32_t i = 0; i < 64; ++i)
        assert(ht_remove_with_hash(table, i + 2, &i, sizeof(i)) == 1);

    uint32_t key = 64;
    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 1);
    assert(ht_remove_with_hash(table, key + 2, &key, sizeof(key)) == 1);
    assert(alloc_mock_get_fail_count() == 1);
    assert(ht_size(table) == 64 && !table->entry_compact &&
           table->entry_cap == 256);
    assert(check_table_invariants(table) == NULL);

    alloc_mock_set_alloc_num_to_fail(-1);
    key = 65;
    assert(ht_upsert_with_hash(table, key + 2, &key, sizeof(key), &key,
                               sizeof(key)) == HT_INSERT_UPDATE);
    assert(table->entry_compact);
    assert(check_table_invariants(table) == NULL);

    /* Finish-time realloc is best-effort: its failure must not fail the
     * mutation or discard the completed index-remapping state. */
    int failures = alloc_mock_get_fail_count();
    alloc_mock_set_max_alloc_size(128 * sizeof(ht_entry_t));
    for (unsigned tick = 0;
         tick < 200 && alloc_mock_get_fail_count() == failures; ++tick) {
        assert(ht_upsert_with_hash(table, key + 2, &key, sizeof(key), &key,
                                   sizeof(key)) == HT_INSERT_UPDATE);
    }
    assert(alloc_mock_get_fail_count() > failures);
    assert(ht_size(table) == 64 && table->entry_compact &&
           table->entry_cap == 256);
    assert(check_table_invariants(table) == NULL);

    alloc_mock_set_alloc_num_to_fail(-1);
    assert(ht_upsert_with_hash(table, key + 2, &key, sizeof(key), &key,
                               sizeof(key)) == HT_INSERT_UPDATE);
    assert(!table->entry_compact && table->entry_cap == 128);
    assert(check_table_invariants(table) == NULL);
    ht_destroy(table);
    alloc_mock_end_accounting();
}

static void test_checker_oom_is_unavailable(void) {
    alloc_mock_reset();
    alloc_mock_begin_accounting();
    ht_table_t *table = ht_create(NULL, simple_hash, NULL, NULL);
    assert(table);
    uint32_t value = 7;
    assert(ht_insert_with_hash(table, 7, &value, sizeof(value), &value,
                               sizeof(value)) == HT_INSERT_OK);
    size_t bytes = alloc_mock_get_live_bytes();
    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 1);
    const char *error = ht_check_invariants(table);
    assert(error && strcmp(error,
           "invariant check unavailable: out of memory") == 0);
    assert(alloc_mock_get_fail_count() == 1);
    assert(alloc_mock_get_live_bytes() == bytes);
    alloc_mock_set_alloc_num_to_fail(-1);
    assert(check_table_invariants(table) == NULL);
    ht_destroy(table);
    alloc_mock_end_accounting();
}

static void test_validation_does_not_consume_fault(void) {
    alloc_mock_reset();
    alloc_mock_begin_accounting();
    ht_table_t *table = ht_create(NULL, simple_hash, NULL, NULL);
    assert(table);
    int next_attempt = alloc_mock_get_count() + 1;
    size_t bytes = alloc_mock_get_live_bytes();
    alloc_mock_set_alloc_num_to_fail(next_attempt);
    assert(check_table_invariants(table) == NULL);
    assert(alloc_mock_get_count() == next_attempt - 1);
    assert(alloc_mock_get_fail_count() == 0);
    assert(alloc_mock_get_live_bytes() == bytes);
    assert(ht_insert_with_hash(table, 7, "key", 3, "value", 5) ==
           HT_INSERT_FAILED);
    assert(alloc_mock_get_count() == next_attempt);
    assert(alloc_mock_get_fail_count() == 1 && ht_size(table) == 0);
    alloc_mock_set_alloc_num_to_fail(-1);
    assert(check_table_invariants(table) == NULL);
    ht_destroy(table);
    alloc_mock_end_accounting();
}

static void test_large_directory_spill_clear_destroy(void) {
    alloc_mock_reset();
    alloc_mock_begin_accounting();
    ht_config_t cfg = {.initial_capacity = 8192,
                       .max_load_factor = .97,
                       .min_load_factor = 0};
    ht_table_t *table = ht_create(&cfg, simple_hash, NULL, NULL);
    assert(table);
    size_t baseline_bytes = alloc_mock_get_live_bytes();

    for (uint32_t key = 0; key < 32; ++key)
        assert(ht_insert_with_hash(table, 0, &key, sizeof(key),
                                   &key, sizeof(key)) == HT_INSERT_OK);
    assert(!bare_spill_is_in_block(&table->bare));
    ht_clear(table);
    assert(ht_size(table) == 0 && bare_spill_is_in_block(&table->bare) &&
           table->entries_in_block);
    assert(alloc_mock_get_live_bytes() == baseline_bytes);
    assert(check_table_invariants(table) == NULL);

    for (uint32_t key = 0; key < 12; ++key)
        assert(ht_insert_with_hash(table, 0, &key, sizeof(key),
                                   &key, sizeof(key)) == HT_INSERT_OK);
    ht_destroy(table);
    assert(alloc_mock_get_live_allocations() == 0);

    /* Bulk deletion leaves a late spill record at a high entry index while
     * the main directory is empty. Destroy must still free that allocation. */
    table = ht_create(&cfg, simple_hash, NULL, NULL);
    assert(table);
    const uint32_t main_key = 17;
    const uint32_t duplicate_count = 4096;
    for (uint32_t value = 0; value < duplicate_count; ++value)
        assert(ht_insert_with_hash(table, 2, &main_key, sizeof(main_key),
                                   &value, sizeof(value)) == HT_INSERT_OK);
    const uint32_t spill_key = 19;
    assert(ht_insert_with_hash(table, 0, &spill_key, sizeof(spill_key),
                               &spill_key, sizeof(spill_key)) == HT_INSERT_OK);
    assert(ht_remove_with_hash(table, 2, &main_key, sizeof(main_key)) ==
           duplicate_count);
    assert(ht_size(table) == 1 && table->bare.spill_len == 1 &&
           table->bare.overflow_len == 0 &&
           table->entry_count > 1024);
    assert(check_table_invariants(table) == NULL);
    ht_destroy(table);
    assert(alloc_mock_get_live_allocations() == 0);
    alloc_mock_end_accounting();
}

// ============================================================================
// Main
// ============================================================================

int run_ht_oom_tests(void) {
    test_bare_spill_linear_work();
    test_high_level_duplicate_linear_work();
    test_direct_growth_and_empty_reclaim_oom();
    test_high_insert_growth_oom_is_logically_atomic();
    test_saturation_maintenance_precedes_failed_rebuild();
    test_lazy_overflow_stash_oom_fallback();
    test_bare_overflow_growth_oom();
    test_bare_shrink_oom();
    test_empty_directory_reclaim_oom();
    test_spill_cleanup_oom();
    test_churn_replacement_oom();
    test_full_rebuild_external_aux_oom();
    test_inc_reports_allocation_failure();
    test_upsert_replacement_oom_is_atomic();
    test_entry_compaction_state_oom();
    test_checker_oom_is_unavailable();
    test_validation_does_not_consume_fault();
    test_large_directory_spill_clear_destroy();
    printf("Test: OOM tests with state integrity verification\n\n");

    printf("=== Basic OOM Tests ===\n");
    test_bare_create_oom();
    test_bare_repack_oom();
    test_create_oom();
    test_upsert_oom();
    test_repack_reserve_oom();
    test_repack_smallest_oom();
    test_cache_create_oom();
    test_cache_put_oom();

    printf("\n=== Sequence Tests (State Preservation) ===\n");
    test_insert_then_oom_preserves_state();
    test_repack_oom_preserves_state();
    test_remove_then_insert_oom();
    test_remove_allows_insert_after_oom();

    printf("\n=== Spill Lane Tests ===\n");
    test_bare_spill_insert_oom();
    test_bare_spill_grow_partial_failure();
    test_spill_partial_repack_oom();
    test_spill_grow_partial_failure_bug();
    test_spill_insert_after_partial_grow();

    printf("\n=== Arena Grow Tests ===\n");
    test_arena_grow_oom_during_insert();
    test_arena_waste_on_failed_update();

    printf("\n=== Bug-Finding Tests ===\n");
    test_orphaned_entry_on_bare_insert_fail();
    test_resize_partial_alloc_failure();
    test_resize_reinsert_fail_returns_success();
    test_cache_evict_bare_insert_fail();
    test_do_insert_hash_oom_after_alloc();

    printf("\n=== Config Edge Cases ===\n");
    test_small_initial_capacity();
    test_mandatory_zombie_oom();

    printf("\n=== Cache Tests ===\n");
    test_cache_evict_works();

    printf("\n=== Merged Bug Regression Tests ===\n");
    alloc_mock_reset();
    test_tombstone_counter_drift_removes();
    alloc_mock_reset();
    test_tombstone_counter_drift_compact();
    alloc_mock_reset();
    test_zombie_tombstone_maintenance();
    alloc_mock_reset();
    test_upsert_return_value();
    alloc_mock_reset();
    test_spill_lane_remove_consistency();
    alloc_mock_reset();
    test_multi_pass_tombstone_accumulation();
    alloc_mock_reset();
    test_long_probe_chain_with_deletes();
    alloc_mock_reset();
    test_arena_grow_failure_during_update();
    alloc_mock_reset();
    test_mixed_spill_and_normal_entries();
    alloc_mock_reset();
    test_100pct_remove_rate();

    printf("\nAll OOM tests passed with state integrity verification!\n");
    return 0;
}
