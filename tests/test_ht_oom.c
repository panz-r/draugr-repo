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
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

static void test_property_invariant_failure_handler(void) {
    alloc_mock_reset();
    ht_table_t *t = ht_create(NULL, simple_hash, NULL, NULL);
    assert(t);
    property_ht_require_valid(ht_check_invariants(t));
    for (unsigned unavailable = 0; unavailable < 2; ++unavailable) {
        fflush(NULL);
        pid_t child = fork();
        assert(child >= 0);
        if (child == 0) {
            if (unavailable)
                alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 1);
            else t->bare.size = t->bare.capacity + 1;
            const char *err = ht_check_invariants(t);
            /* Returning normally must fail the death test, including if the
             * fixture stops provoking a checker error. */
            if (!err) _Exit(EXIT_SUCCESS);
            property_ht_require_valid(err);
            _Exit(EXIT_SUCCESS);
        }
        int status;
        assert(waitpid(child, &status, 0) == child);
        assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    }
    ht_destroy(t);
}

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

static void test_bare_seeded_saturation_rebuild_oom(void) {
    for (int fail = 1; fail <= 3; ++fail) {
        alloc_mock_reset();
        alloc_mock_begin_accounting();
        ht_config_t cfg = {.initial_capacity = 128, .max_load_factor = .75};
        ht_bare_t *b = ht_bare_create(&cfg, NULL);
        assert(b);
        for (size_t i = 0; i < 95; ++i) {
            b->hash_pd[i] = hpd_pack(128, i);
            b->vals[i] = (uint32_t)i;
        }
        for (size_t i = 95; i < 128; ++i) bare_set_tomb(b, i, 0);
        b->size = 95; b->tombstone_cnt = 33; b->zombie_cursor = 64;
        assert(!ht_bare_check_invariants(b));
        uint8_t *old_block = bare_main_block(b);
        uint64_t epoch = b->mutation_epoch;
        ht_work_reset();
        alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + fail);
        bool inserted = ht_bare_insert(b, 128, 95);
        if (fail <= 2) {
            /* Replacement directory and counting plan are both required.
             * The preliminary tick may change cursor/epoch, not membership. */
            assert(!inserted && alloc_mock_get_fail_count() == 1);
            assert(bare_main_block(b) == old_block && b->capacity == 128);
            assert(b->size == 95 && b->mutation_epoch == epoch + 1);
            assert(ht_work_read().rebuild_visits == 0);
        } else {
            assert(inserted && alloc_mock_get_fail_count() == 0);
        }
        alloc_mock_set_alloc_num_to_fail(-1);
        assert(!ht_bare_check_invariants(b));
        for (size_t i = 0; !inserted && i < 95; ++i) {
            assert(b->hash_pd[i] == hpd_pack(128, i));
            assert(b->vals[i] == i);
        }
        if (!inserted) assert(ht_bare_insert(b, 128, 95));
        assert(b->size == 96 && b->capacity == 128 && b->tombstone_cnt > 2);
        assert(b->size + b->tombstone_cnt < b->capacity);
        assert(!ht_bare_check_invariants(b));
        ht_bare_destroy(b);
        alloc_mock_end_accounting();
    }
}

static void check_saturation_maintenance_before_failure(int failure) {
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
    ht_work_reset();
    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + failure);
    assert(ht_insert_with_hash(table, 26, &pending, sizeof(pending), &pending,
                               sizeof(pending)) == HT_INSERT_FAILED);
    assert(alloc_mock_get_fail_count() == 1);
    assert(ht_work_read().rebuild_visits == 0);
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

static void test_saturation_maintenance_precedes_failed_rebuild(void) {
    for (int failure = 2; failure <= 3; ++failure)
        check_saturation_maintenance_before_failure(failure);
}

/* Rebuild sizing must tolerate repatriating the entire optional stash. Test
 * each required allocation and the optional allocation in both public layers. */
static void test_conservative_rebuild_capacity(void) {
    /* Exercise the capacity ceiling without allocating a huge directory. */
    for (unsigned high = 0; high < 2; ++high) {
        alloc_mock_reset();
        alloc_mock_begin_accounting();
        ht_config_t cfg = {.initial_capacity = 4,
            .max_load_factor = .5 / (double)HT_BARE_MAX_CAPACITY};
        ht_table_t *table = high ? ht_create(&cfg, simple_hash, NULL, NULL) : NULL;
        assert(!high || table);
        ht_bare_t *b = high ? &table->bare : ht_bare_create(&cfg, NULL);
        assert(b);
        int allocations = alloc_mock_get_count();
        if (high)
            assert(ht_insert_with_hash(table, 2, "k", 1, "v", 1) == HT_INSERT_FAILED);
        else assert(!ht_bare_insert(b, 2, 7));
        assert(b->size == 0 && b->capacity == 4);
        assert(alloc_mock_get_count() == allocations + (int)high);
        assert(alloc_mock_get_fail_count() == 0);
        assert(high ? check_table_invariants(table) == NULL :
                      ht_bare_check_invariants(b) == NULL);
        if (high) ht_destroy(table); else ht_bare_destroy(b);
        alloc_mock_end_accounting();
    }
    for (unsigned high = 0; high < 2; ++high) {
        for (unsigned saturated = 0; saturated < 2; ++saturated) {
            for (int failure = 0; failure <= (high ? 4 : 3); ++failure) {
                alloc_mock_reset();
                alloc_mock_begin_accounting();
                ht_config_t cfg = {.initial_capacity = 32,
                    .max_load_factor = .75, .max_probe_dist = 1};
                ht_table_t *table = high ? ht_create(&cfg, simple_hash, NULL, NULL) : NULL;
                assert(!high || table);
                ht_bare_t *b = high ? &table->bare : ht_bare_create(&cfg, NULL);
                assert(b);
                uint32_t count = saturated ? 55 : 56;
                for (uint32_t i = 0; i < count; ++i) {
                    if (high)
                        assert(ht_insert_with_hash(table, 32, &i, sizeof(i),
                                                   &i, sizeof(i)) == HT_INSERT_OK);
                    else assert(ht_bare_insert(b, 32, i));
                }
                assert(b->capacity == 32 && b->overflow_len == 32);
                if (saturated) {
                    /* Valid full physical directory, with a maintenance cursor
                     * that cannot reclaim enough pushing tombstones this tick. */
                    uint32_t values[32];
                    size_t n = 0;
                    for (size_t i = 0; i < 32; ++i)
                        if (hpd_live(b->hash_pd[i])) values[n++] = b->vals[i];
                    assert(n == 23);
                    for (size_t i = 0; i < n; ++i)
                        bare_replace_slot(b, i, hpd_pack(32, i), values[i]);
                    for (size_t i = n; i < 32; ++i) bare_set_tomb(b, i, 0);
                    b->tombstone_cnt = 9;
                    b->zombie_cursor = 16;
                }
                assert(high ? check_table_invariants(table) == NULL :
                              ht_bare_check_invariants(b) == NULL);
                int optional = high ? 4 : 3;
                if (failure)
                    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + failure);
                bool inserted = high ?
                    ht_insert_with_hash(table, 32, &count, sizeof(count),
                                        &count, sizeof(count)) == HT_INSERT_OK :
                    ht_bare_insert(b, 32, count);
                assert(alloc_mock_get_fail_count() == (failure != 0));
                assert(inserted == (failure == 0 || failure == optional));
                assert(b->capacity == (inserted ? 128 : 32));
                assert(b->size == count + inserted);
                assert(high ? check_table_invariants(table) == NULL :
                              ht_bare_check_invariants(b) == NULL);
                alloc_mock_set_alloc_num_to_fail(-1);
                if (!inserted) {
                    if (high)
                        assert(ht_insert_with_hash(table, 32, &count, sizeof(count),
                                                   &count, sizeof(count)) == HT_INSERT_OK);
                    else assert(ht_bare_insert(b, 32, count));
                }
                ++count;
                /* A failed saturation attempt may advance maintenance enough
                 * that the retry no longer needs to rebuild. */
                assert(b->capacity == 128 || (saturated && !inserted));
                assert((double)(b->size - b->overflow_len - b->spill_len) /
                       b->capacity <= b->max_load_factor);
                if (inserted) {
                    assert(b->tombstone_cnt > 0);
                    if (high)
                        assert(ht_insert_with_hash(table, 32, &count, sizeof(count),
                                                   &count, sizeof(count)) == HT_INSERT_OK);
                    else assert(ht_bare_insert(b, 32, count));
                    ++count;
                    assert(b->capacity == 128);
                }
                if (high) {
                    for (uint32_t i = 0; i < count; ++i) {
                        size_t len = 0;
                        const void *value = ht_find_with_hash(table, 32, &i, sizeof(i), &len);
                        assert(value && len == sizeof(i) && !memcmp(value, &i, len));
                    }
                    ht_destroy(table);
                } else {
                    for (uint32_t i = 0; i < count; ++i)
                        assert(ht_bare_remove_val(b, 32, i));
                    assert(b->size == 0);
                    ht_bare_destroy(b);
                }
                alloc_mock_end_accounting();
            }
        }
    }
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

static void test_growth_retry_work(void) {
    for (unsigned high = 0; high < 2; ++high) {
        for (uint32_t cap = 4096; cap <= 16384; cap *= 2) {
            for (int failure = 1; failure <= 2; ++failure) {
                alloc_mock_reset();
                alloc_mock_begin_accounting();
                ht_config_t cfg = {.initial_capacity = cap, .max_load_factor = .75};
                ht_table_t *t = high ? ht_create(&cfg, simple_hash, NULL, NULL) : NULL;
                assert(!high || t);
                ht_bare_t *b = high ? &t->bare : ht_bare_create(&cfg, NULL);
                assert(b);
                uint32_t count = cap * 3 / 4;
                for (uint32_t i = 0; i < count; ++i) {
                    if (high)
                        assert(ht_insert_with_hash(t, i + 2, &i, sizeof(i),
                                                   &i, sizeof(i)) == HT_INSERT_OK);
                    else assert(ht_bare_insert(b, i + 2, i));
                }
                size_t bytes = alloc_mock_get_live_bytes();
                uint32_t credit = b->shrink_countdown;
                uint64_t epoch = b->mutation_epoch;
                uint8_t *block = bare_main_block(b);
                ht_work_reset();
                for (uint32_t attempt = 0; attempt < cap / 16; ++attempt) {
                    /* High-level insertion allocates its payload first. */
                    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() +
                                                      failure + (high ? 1 : 0));
                    if (high)
                        assert(ht_insert_with_hash(t, count + 2, &count, sizeof(count),
                                                   &count, sizeof(count)) == HT_INSERT_FAILED);
                    else assert(!ht_bare_insert(b, count + 2, count));
                    assert(b->size == count && b->capacity == cap);
                    assert(bare_main_block(b) == block && b->mutation_epoch == epoch);
                    assert(b->shrink_countdown == credit);
                    assert(alloc_mock_get_live_bytes() == bytes);
                    assert(ht_work_read().rebuild_visits == 0);
                }
                assert(alloc_mock_get_fail_count() == (int)(cap / 16));
                alloc_mock_set_alloc_num_to_fail(-1);
                if (high) {
                    assert(check_table_invariants(t) == NULL);
                    assert(ht_insert_with_hash(t, count + 2, &count, sizeof(count),
                                               &count, sizeof(count)) == HT_INSERT_OK);
                } else {
                    assert(ht_bare_check_invariants(b) == NULL);
                    assert(ht_bare_insert(b, count + 2, count));
                }
                assert(b->capacity == 2 * cap && b->size == count + 1);
                for (uint32_t i = 0; i <= count; ++i) {
                    if (high) {
                        size_t len;
                        const void *v = ht_find_with_hash(t, i + 2, &i, sizeof(i), &len);
                        assert(v && len == sizeof(i) && memcmp(v, &i, len) == 0);
                    } else {
                        uint32_t v;
                        assert(ht_bare_find(b, i + 2, &v) && v == i);
                    }
                }
                assert(high ? check_table_invariants(t) == NULL :
                              ht_bare_check_invariants(b) == NULL);
                if (high) ht_destroy(t); else ht_bare_destroy(b);
                alloc_mock_end_accounting();
            }
        }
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

/* Keep enough entries alive to avoid the constant-size empty reset. Repeated
 * late failures must be separated by C/4 removals, not merely C/4 attempts. */
static void test_shrink_retry_work(void) {
    for (unsigned high = 0; high < 2; ++high) {
        for (uint32_t cap = 4096; cap <= 16384; cap *= 2) {
            alloc_mock_reset();
            alloc_mock_begin_accounting();
            ht_config_t cfg = {.initial_capacity = cap,
                .max_load_factor = .75, .min_load_factor = .25};
            ht_table_t *table = high ? ht_create(&cfg, simple_hash, NULL, NULL) : NULL;
            assert(!high || table);
            ht_bare_t *b = high ? &table->bare : ht_bare_create(&cfg, NULL);
            assert(b);
            for (uint32_t i = 0; i < cap / 2; ++i) {
                if (high)
                    assert(ht_insert_with_hash(table, i + 2, &i, sizeof(i),
                                               &i, sizeof(i)) == HT_INSERT_OK);
                else assert(ht_bare_insert(b, i + 2, i));
            }
            for (uint32_t i = 0; i < cap / 4; ++i) {
                if (high) assert(ht_remove_with_hash(table, i + 2, &i, sizeof(i)) == 1);
                else assert(ht_bare_remove_val(b, i + 2, i));
            }
            assert(b->capacity == cap && b->shrink_countdown == 0);
            uint32_t key = cap / 4;
            uint64_t total_work = 0;
            uint8_t *block = bare_main_block(b);
            ht_work_reset();
            alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 1);
            if (high) assert(ht_remove_with_hash(table, key + 2, &key, sizeof(key)) == 1);
            else assert(ht_bare_remove_val(b, key + 2, key));
            assert(alloc_mock_get_fail_count() == 1);
            assert(b->capacity == cap && b->shrink_countdown == 0);
            assert(ht_work_read().rebuild_visits == 0);
            alloc_mock_set_alloc_num_to_fail(-1);
            if (high)
                assert(ht_insert_with_hash(table, key + 2, &key, sizeof(key),
                                           &key, sizeof(key)) == HT_INSERT_OK);
            else assert(ht_bare_insert(b, key + 2, key));
            for (unsigned cycle = 0; cycle < 3; ++cycle) {
                uint32_t removed = cycle == 1 ? 32 : 1;
                for (uint32_t i = 1; i < removed; ++i) {
                    if (high)
                        assert(ht_insert_with_hash(table, key + 2, &key, sizeof(key),
                                                   &key, sizeof(key)) == HT_INSERT_OK);
                    else assert(ht_bare_insert(b, key + 2, key));
                }
                ht_work_reset();
                size_t bytes = alloc_mock_get_live_bytes();
                int failures = alloc_mock_get_fail_count();
                alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 2);
                if (high) assert(ht_remove_with_hash(table, key + 2, &key, sizeof(key)) == removed);
                else assert(ht_bare_remove(b, key + 2) == removed);
                assert(alloc_mock_get_fail_count() == failures + 1);
                assert(b->capacity == cap && bare_main_block(b) == block);
                assert(b->shrink_countdown == cap / 4);
                /* The destination alone was initialized; the plan failed. */
                assert(ht_work_read().rebuild_visits == cap / 2);
                total_work += ht_work_read().rebuild_visits;
                assert(alloc_mock_get_live_bytes() == bytes -
                    (high ? removed * (ht_entry_key_storage(sizeof(key)) + sizeof(key)) : 0));
                alloc_mock_set_alloc_num_to_fail(-1);
                if (high) assert(check_table_invariants(table) == NULL);
                else assert(ht_bare_check_invariants(b) == NULL);
                for (uint32_t i = key + 1; i < cap / 2; ++i) {
                    if (high) {
                        size_t len = 0;
                        const void *v = ht_find_with_hash(table, i + 2, &i, sizeof(i), &len);
                        assert(v && len == sizeof(i) && memcmp(v, &i, len) == 0);
                    } else {
                        uint32_t value;
                        assert(ht_bare_find(b, i + 2, &value) && value == i);
                    }
                }
                /* Reinsert/remove the same key: insertion earns no credit.
                 * Keep one credit for the next deliberately failed attempt. */
                ht_work_reset();
                for (uint32_t j = 0; j < cap / 4; ++j) {
                    if (high)
                        assert(ht_insert_with_hash(table, key + 2, &key, sizeof(key),
                                                   &key, sizeof(key)) == HT_INSERT_OK);
                    else assert(ht_bare_insert(b, key + 2, key));
                    if (j + 1 == cap / 4) break;
                    if (high) assert(ht_remove_with_hash(table, key + 2, &key, sizeof(key)) == 1);
                    else assert(ht_bare_remove_val(b, key + 2, key));
                }
                assert(b->shrink_countdown == 1 && b->capacity == cap);
                assert(ht_work_read().rebuild_visits == 0);
            }
            assert(total_work <= 2 * (uint64_t)cap);
            alloc_mock_set_alloc_num_to_fail(-1);
            if (high) assert(ht_remove_with_hash(table, key + 2, &key, sizeof(key)) == 1);
            else assert(ht_bare_remove_val(b, key + 2, key));
            assert(b->capacity == cap / 2);
            if (high) {
                assert(check_table_invariants(table) == NULL);
                ht_destroy(table);
            } else {
                assert(ht_bare_check_invariants(b) == NULL);
                ht_bare_destroy(b);
            }
            alloc_mock_end_accounting();
        }
    }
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

    /* Failed floor replacement still reclaims external metadata, but that
     * auxiliary cleanup must not suppress the ordinary deletion tick. */
    alloc_mock_reset();
    alloc_mock_begin_accounting();
    table = ht_create(&cfg, simple_hash, NULL, NULL);
    assert(table);
    for (unsigned i = 0; i < 65; ++i)
        assert(ht_insert_with_hash(table, 42, "empty", 5, &value,
                                   sizeof(value)) == HT_INSERT_OK);
    assert(!table->entries_in_block);
    table_block = ht_table_block(table);
    ht_work_reset();
    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 1);
    assert(ht_remove_with_hash(table, 42, "empty", 5) == 65);
    assert(alloc_mock_get_fail_count() == 1 && table->bare.size == 0 &&
           table->bare.capacity == 128 && ht_table_block(table) == table_block &&
           table->bare.shrink_countdown == 0 && table->entries_in_block &&
           !table->entry_compact);
    assert(ht_work_read().zombie_steps == 1 &&
           ht_work_read().rebuild_visits == 0);
    alloc_mock_set_alloc_num_to_fail(-1);
    assert(check_table_invariants(table) == NULL);
    assert(ht_insert_with_hash(table, 42, "again", 5, &value,
                               sizeof(value)) == HT_INSERT_OK);
    ht_work_reset();
    assert(ht_remove_with_hash(table, 42, "again", 5) == 1);
    assert(table->bare.capacity == 64 && ht_work_read().zombie_steps == 0);
    assert(check_table_invariants(table) == NULL);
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

static void test_empty_main_repack_oom(void) {
    for (unsigned high = 0; high < 2; ++high) {
        int required = high ? 3 : 2; /* Directory, spill, high-level entry array. */
        for (int fail = 1; fail <= required + 1; ++fail) {
            alloc_mock_reset();
            alloc_mock_begin_accounting();
            ht_config_t cfg = {.initial_capacity = 4, .max_load_factor = .75};
            ht_table_t *t = high ? ht_create(&cfg, simple_hash, NULL, NULL) : NULL;
            assert(!high || t);
            ht_bare_t *b = high ? &t->bare : ht_bare_create(&cfg, NULL);
            assert(b);
            for (uint32_t key = 0; key < 96; ++key) {
                if (high) assert(ht_insert_with_hash(t, 0, &key, 4, &key, 4) == HT_INSERT_OK);
                else assert(ht_bare_insert(b, 0, key));
            }
            int allocations = alloc_mock_get_count();
            size_t bytes = alloc_mock_get_live_bytes();
            uint64_t epoch = b->mutation_epoch;
            uint64_t *directory = b->hash_pd;
            uint32_t credit = b->shrink_countdown;
            alloc_mock_set_alloc_num_to_fail(allocations + fail);
            bool ok = high ? ht_repack(t, .75) : ht_bare_repack(b, .75);
            assert(ok == (fail > required));
            assert(alloc_mock_get_count() == allocations + (ok ? required : fail));
            if (!ok) {
                assert(b->hash_pd == directory && b->capacity == 4 &&
                       b->mutation_epoch == epoch && b->shrink_countdown == credit);
                assert(alloc_mock_get_live_bytes() == bytes);
            } else assert(b->capacity == 128 && b->tombstone_cnt == 11);
            alloc_mock_set_alloc_num_to_fail(-1);
            assert(b->size == 96 && b->spill_len == 96 && !b->overflow_len);
            assert(high ? !check_table_invariants(t) : !ht_bare_check_invariants(b));
            if (high) ht_destroy(t); else ht_bare_destroy(b);
            assert(alloc_mock_get_live_allocations() == 0);
            alloc_mock_end_accounting();
        }
    }
    for (unsigned lanes = 0; lanes < 3; ++lanes) {
        bool completed = false;
        for (int fail = 1; fail <= 8 && !completed; ++fail) {
            alloc_mock_reset();
            alloc_mock_begin_accounting();
            ht_config_t cfg = {.initial_capacity = 4096,
                .max_load_factor = .75, .max_probe_dist = 1};
            ht_bare_t *b = ht_bare_create(&cfg, NULL);
            assert(b);
            if (lanes != 1) assert(ht_bare_insert(b, 0, 100));
            if (lanes != 0) {
                for (uint32_t v = 0; v < 8; ++v)
                    assert(ht_bare_insert(b, 2, v));
                for (;;) {
                    size_t slot = 0;
                    while (slot < b->capacity && !hpd_live(b->hash_pd[slot]))
                        ++slot;
                    if (slot == b->capacity) break;
                    assert(ht_bare_remove_val(b, 2, b->vals[slot]));
                }
                assert(b->overflow_len && b->tombstone_cnt);
            }
            bool before[101] = {false}, after[101] = {false};
            ht_iter_t iter = ht_bare_iter_begin(b);
            uint64_t hash;
            uint32_t value;
            while (ht_bare_iter_next(b, &iter, &hash, &value)) {
                assert(value <= 100);
                before[value] = true;
            }
            uint64_t *directory = b->hash_pd;
            uint64_t epoch = b->mutation_epoch;
            size_t size = b->size, tombs = b->tombstone_cnt;
            alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + fail);
            completed = ht_bare_repack(b, .75);
            if (!completed) {
                assert(alloc_mock_get_fail_count() == 1);
                assert(b->hash_pd == directory && b->capacity == 4096 &&
                       b->mutation_epoch == epoch && b->tombstone_cnt == tombs);
            }
            /* Validation is never part of the injected-allocation window. */
            alloc_mock_set_alloc_num_to_fail(-1);
            assert(b->size == size && ht_bare_check_invariants(b) == NULL);
            iter = ht_bare_iter_begin(b);
            while (ht_bare_iter_next(b, &iter, &hash, &value)) {
                assert(value <= 100 && !after[value]);
                assert(hash == (value == 100 ? 0 : 2));
                after[value] = true;
            }
            assert(memcmp(before, after, sizeof(before)) == 0);
            ht_bare_destroy(b);
            alloc_mock_end_accounting();
        }
        assert(completed);
    }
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
    ht_insert_result_t r = ht_upsert(ht, key, sizeof(key), val, sizeof(val));
    assert(r == HT_INSERT_OK);
    verify_table_state(ht);

    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 1);
    memset(key, 1, sizeof(key));
    r = ht_upsert(ht, key, sizeof(key), val, sizeof(val));
    assert(r == HT_INSERT_FAILED && alloc_mock_get_fail_count() == 1);
    verify_table_state(ht);
    printf("  ht_upsert OOM at next allocation: PASS\n");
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
    assert(!ok && alloc_mock_get_fail_count() == 1);
    verify_table_state(ht);
    printf("  ht_repack OOM at limit=1: PASS\n");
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
        ht_insert_result_t ok = ht_upsert(ht, keys[i], sizeof(keys[i]), vals[i], sizeof(vals[i]));
        assert(ok != HT_INSERT_FAILED);
    }

    verify_table_state(ht);
    size_t size_before = ht_size(ht);
    assert(size_before == 5);

    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 1);
    uint8_t fail_key[8] = {0xFF};
    char fail_val[100000];
    memset(fail_val, 'x', sizeof(fail_val));
    ht_insert_result_t ok = ht_upsert(ht, fail_key, sizeof(fail_key), fail_val, sizeof(fail_val));
    assert(ok == HT_INSERT_FAILED && alloc_mock_get_fail_count() == 1);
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
        ht_insert_result_t ok = ht_upsert(ht, k, sizeof(k), v, sizeof(v));
        assert(ok != HT_INSERT_FAILED);
    }

    verify_table_state(ht);
    size_t size_before = ht_size(ht);
    assert(size_before == 20);

    alloc_mock_set_max_alloc_calls(1);
    bool ok = test_ht_repack_capacity(ht, 256);
    assert(!ok && alloc_mock_get_fail_count() == 1);
    verify_table_state(ht);
    assert(ht_size(ht) == size_before);
    printf("  resize→OOM→verify preserves state: PASS\n");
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
    ht_insert_result_t ok = ht_upsert(ht, k, sizeof(k), v, sizeof(v));
    assert(ok == HT_INSERT_FAILED && alloc_mock_get_fail_count() == 1);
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
    ht_insert_result_t ok = ht_upsert(ht, k, sizeof(k), v, sizeof(v));
    assert(ok != HT_INSERT_FAILED);
    verify_table_state(ht);

    alloc_mock_set_max_alloc_calls(1);
    char replacement[128] = {7};
    ok = ht_upsert(ht, k, sizeof(k), replacement, sizeof(replacement));
    assert(ok == HT_INSERT_FAILED && alloc_mock_get_fail_count() == 1);
    if (ok == HT_INSERT_FAILED) {
        verify_table_state(ht);
    }

    alloc_mock_reset();
    alloc_mock_set_max_alloc_calls(100);
    ok = ht_upsert(ht, k, sizeof(k), replacement, sizeof(replacement));
    assert(ok == HT_INSERT_UPDATE);
    verify_table_state(ht);
    printf("  insert→OOM→insert again→OK: PASS\n");
    ht_destroy(ht);
}

// ============================================================================
// Spill Lane Tests
// ============================================================================


static void test_bare_spill_grow_partial_failure(void) {
    ht_config_t cfg = {
        .initial_capacity = 4,
        .max_load_factor = 0.5f,
        .min_load_factor = 0.0f};

    for (uint32_t count = 8; count <= 64; count *= 2) {
        alloc_mock_reset();
        alloc_mock_begin_accounting();
        ht_bare_t *bare = ht_bare_create(&cfg, NULL);
        assert(bare != NULL);

        for (uint32_t i = 0; i < count; ++i)
            assert(ht_bare_insert(bare, i % 2, i));
        assert(bare->spill_len == count && bare->spill_cap == count);
        uint8_t *block = bare->spill_block;
        uint64_t epoch = bare->mutation_epoch;
        alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 1);
        assert(!ht_bare_insert(bare, 0, count));
        assert(alloc_mock_get_fail_count() == 1);
        assert(bare->spill_block == block && bare->spill_cap == count &&
               bare->spill_len == count && bare->size == count &&
               bare->mutation_epoch == epoch);
        alloc_mock_set_alloc_num_to_fail(-1);
        assert(!ht_bare_check_invariants(bare));
        assert(ht_bare_insert(bare, 0, count));
        assert(bare->spill_cap == 2 * count && bare->size == count + 1);
        for (uint32_t i = 0; i <= count; ++i) {
            assert(hpd_hash(bare_spill_hash_pd(bare)[i]) == i % 2);
            assert(bare_spill_vals(bare)[i] == i);
        }
        for (size_t i = bare->spill_len; i < bare->spill_cap; ++i) {
            assert(bare_spill_hash_pd(bare)[i] == HASH_EMPTY);
            assert(bare_spill_vals(bare)[i] == VAL_NONE);
        }
        assert(!ht_bare_check_invariants(bare));
        ht_bare_destroy(bare);
        alloc_mock_end_accounting();
    }
    printf("  bare_spill_grow transactional OOM and retry: PASS\n");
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
    ht_insert_result_t ok = ht_upsert(ht, key, sizeof(key), val_small, sizeof(val_small));
    assert(ok != HT_INSERT_FAILED);
    verify_table_state(ht);

    alloc_mock_set_max_alloc_size(256 * 256);
    char key2[8] = {1};
    char val_large[256 * 256];
    memset(val_large, 'x', sizeof(val_large));
    ok = ht_upsert(ht, key2, sizeof(key2), val_large, sizeof(val_large));
    assert(ok == HT_INSERT_FAILED && alloc_mock_get_fail_count() == 1);

    verify_table_state(ht);
    printf("  arena_grow OOM during insert: PASS\n");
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
        ht_insert_result_t ok = ht_upsert(ht, k, sizeof(k), v, sizeof(v));
        assert(ok != HT_INSERT_FAILED);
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
        ht_insert_result_t ok = ht_upsert(ht, k, sizeof(k), v, sizeof(v));
        assert(ok != HT_INSERT_FAILED);
    }

    verify_table_state(ht);
    printf("  mandatory Zombie maintenance: PASS\n");
    ht_destroy(ht);
}

// ============================================================================
// Bug-Finding OOM Tests: Specific vulnerable code paths
// ============================================================================



static void test_resize_partial_alloc_failure(void) {
    alloc_mock_reset();
    alloc_mock_begin_accounting();
    ht_table_t *ht = ht_create(NULL, simple_hash, NULL, NULL);
    assert(ht);
    for (uint32_t i = 0; i < 10; ++i)
        assert(ht_upsert(ht, &i, sizeof(i), &i, sizeof(i)) == HT_INSERT_OK);
    size_t capacity = ht->bare.capacity, bytes = alloc_mock_get_live_bytes();
    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 2);
    assert(!test_ht_repack_capacity(ht, 128));
    assert(alloc_mock_get_fail_count() == 1);
    assert(ht_size(ht) == 10 && ht->bare.capacity == capacity);
    assert(alloc_mock_get_live_bytes() == bytes);
    for (uint32_t i = 0; i < 10; ++i) {
        size_t length = 0;
        const void *value = ht_find(ht, &i, sizeof(i), &length);
        assert(value && length == sizeof(i) && !memcmp(value, &i, length));
    }
    verify_table_state(ht);
    ht_destroy(ht);
    alloc_mock_end_accounting();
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
    alloc_mock_set_alloc_num_to_fail(base_count + 1);

    uint8_t entry2[32] = {1};
    ptr = ht_cache_put(cache, entry2, sizeof(entry2));
    if (!ptr) {
        assert(ht_cache_size(cache) == 1);
        assert(alloc_mock_get_fail_count() == 1);
    } else {
        /* The cache may satisfy this insertion from preallocated storage. */
        assert(ht_cache_size(cache) == 2);
        assert(alloc_mock_get_fail_count() == 0);
    }
    ht_cache_destroy(cache);
}

static void test_arena_waste_on_failed_update(void) {
    alloc_mock_reset();
    alloc_mock_begin_accounting();
    ht_table_t *ht = ht_create(NULL, simple_hash, NULL, NULL);
    assert(ht);
    char key[8] = {0}, old[16] = {3}, replacement[1400] = {7};
    assert(ht_upsert(ht, key, sizeof(key), old, sizeof(old)) == HT_INSERT_OK);
    size_t bytes = alloc_mock_get_live_bytes();
    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 1);
    assert(ht_upsert(ht, key, sizeof(key), replacement, sizeof(replacement)) ==
           HT_INSERT_FAILED);
    assert(alloc_mock_get_fail_count() == 1 && ht_size(ht) == 1);
    assert(alloc_mock_get_live_bytes() == bytes);
    size_t length;
    const void *value = ht_find(ht, key, sizeof(key), &length);
    assert(value && length == sizeof(old) && !memcmp(value, old, length));
    verify_table_state(ht);
    ht_destroy(ht);
    alloc_mock_end_accounting();
}

static void test_resize_reinsert_fail_returns_success(void) {
    alloc_mock_reset();
    alloc_mock_begin_accounting();
    ht_bare_t *bare = ht_bare_create(NULL, NULL);
    assert(bare);
    for (uint32_t i = 0; i < 20; ++i)
        assert(ht_bare_insert(bare, i + 2, i));
    size_t capacity = bare->capacity, bytes = alloc_mock_get_live_bytes();
    /* The linear builder allocates a plan, not one allocation per reinsert. */
    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 2);
    assert(!test_ht_bare_repack_capacity(bare, 64));
    assert(alloc_mock_get_fail_count() == 1);
    assert(bare->size == 20 && bare->capacity == capacity);
    assert(alloc_mock_get_live_bytes() == bytes);
    for (uint32_t i = 0; i < 20; ++i) {
        uint32_t value;
        assert(ht_bare_find(bare, i + 2, &value) && value == i);
    }
    verify_bare_state(bare);
    ht_bare_destroy(bare);
    alloc_mock_end_accounting();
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
        ht_insert_result_t ok = ht_upsert(ht, k, sizeof(k), v, sizeof(v));
        assert(ok == HT_INSERT_OK);

        size_t entry_before = ht->entry_count;

        alloc_mock_set_max_alloc_size(1024);
        char v_large[1400];
        memset(v_large, 'x', sizeof(v_large));

        ok = ht_upsert(ht, k, sizeof(k), v_large, sizeof(v_large));
        assert(ok == HT_INSERT_FAILED && alloc_mock_get_fail_count() == 1);

        if (ok == HT_INSERT_FAILED) {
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
    for (unsigned spill = 0; spill < 2; ++spill) {
        alloc_mock_reset();
        alloc_mock_begin_accounting();
        ht_config_t cfg = {.initial_capacity = spill ? 1u << 20 : 64, .max_load_factor = .90,
                           .min_load_factor = 0};
        ht_table_t *table = ht_create(&cfg, simple_hash, NULL, NULL);
        assert(table);
        for (uint32_t i = 0; i < 129; ++i)
            assert(ht_insert_with_hash(table, spill ? 0 : i + 2, &i, sizeof(i), &i,
                                       sizeof(i)) == HT_INSERT_OK);
        assert(table->entry_cap == 256);
        for (uint32_t i = 0; i < 64; ++i)
            assert(ht_remove_with_hash(table, spill ? 0 : i + 2, &i, sizeof(i)) == 1);

        uint32_t key = 64;
        /* Spill contraction is a separate allocation before starting compaction. */
        alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + (spill ? 2 : 1));
        assert(ht_remove_with_hash(table, spill ? 0 : key + 2, &key, sizeof(key)) == 1);
        assert(alloc_mock_get_fail_count() == 1);
        assert(ht_size(table) == 64 && !table->entry_compact &&
               table->entry_cap == 256);
        assert(check_table_invariants(table) == NULL);

        alloc_mock_set_alloc_num_to_fail(-1);
        key = 65;
        assert(ht_upsert_with_hash(table, spill ? 0 : key + 2, &key, sizeof(key), &key,
                                   sizeof(key)) == HT_INSERT_UPDATE);
        assert(table->entry_compact);
        assert(check_table_invariants(table) == NULL);

        /* Finish-time realloc is best-effort: its failure must not fail the
         * mutation or discard the completed index-remapping state. */
        int failures = alloc_mock_get_fail_count();
        alloc_mock_set_max_alloc_size(128 * sizeof(ht_entry_t));
        for (unsigned tick = 0;
             tick < 200 && alloc_mock_get_fail_count() == failures; ++tick) {
            assert(ht_upsert_with_hash(table, spill ? 0 : key + 2, &key, sizeof(key), &key,
                                       sizeof(key)) == HT_INSERT_UPDATE);
        }
        assert(alloc_mock_get_fail_count() > failures);
        assert(ht_size(table) == 64 && table->entry_compact &&
               table->entry_cap == 256);
        assert(check_table_invariants(table) == NULL);

        alloc_mock_set_alloc_num_to_fail(-1);
        assert(ht_upsert_with_hash(table, spill ? 0 : key + 2, &key, sizeof(key), &key,
                                   sizeof(key)) == HT_INSERT_UPDATE);
        assert(!table->entry_compact && table->entry_cap == 128);
        assert(check_table_invariants(table) == NULL);
        ht_destroy(table);
        alloc_mock_end_accounting();
    }
}

static void test_embedded_return_no_allocation(void) {
    for (unsigned fail = 1; fail <= 4; ++fail) {
        alloc_mock_reset();
        alloc_mock_begin_accounting();
        ht_config_t cfg = {.initial_capacity = 4, .max_load_factor = .75};
        ht_table_t *t = ht_create(&cfg, simple_hash, NULL, NULL);
        assert(t);
        for (uint32_t key = 0; key < 11; ++key)
            assert(ht_insert_with_hash(t, key < 5 ? 0 : key + 2,
                &key, 4, &key, 4) == HT_INSERT_OK);
        assert(!t->entries_in_block && t->bare.capacity == 8);
        int allocations = alloc_mock_get_count();
        alloc_mock_set_alloc_num_to_fail(allocations + (int)fail);
        uint32_t key = 11;
        ht_insert_result_t result = ht_insert_with_hash(t, key + 2,
            &key, 4, &key, 4);
        if (fail <= 3) {
            assert(result == HT_INSERT_FAILED && ht_size(t) == 11);
            assert(!t->entries_in_block && t->bare.capacity == 8);
            assert(alloc_mock_get_fail_count() == 1);
        } else {
            /* Candidate, directory and builder plan are the only allocations;
             * returning metadata must not allocate a compaction state. */
            assert(result == HT_INSERT_OK && t->entries_in_block);
            assert(t->bare.capacity == 16 && ht_size(t) == 12);
            assert(alloc_mock_get_count() == allocations + 3);
            assert(alloc_mock_get_fail_count() == 0);
        }
        alloc_mock_set_alloc_num_to_fail(-1);
        assert(!check_table_invariants(t));
        ht_destroy(t);
        alloc_mock_end_accounting();
    }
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
    ht_bare_t *bare = ht_bare_create(&cfg, NULL);
    assert(bare);
    for (uint32_t i = 0; i < 32; ++i) assert(ht_bare_insert(bare, 0, i));
    uint8_t *spill = bare->spill_block;
    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 1);
    ht_work_reset();
    ht_bare_clear(bare);
    assert(alloc_mock_get_fail_count() == 1 && bare->size == 0);
    assert(bare->spill_block == spill && bare->spill_cap > SPILL_INITIAL);
    assert(ht_work_read().clear_directory_slots == 0);
    alloc_mock_set_alloc_num_to_fail(-1);
    assert(!ht_bare_check_invariants(bare));
    ht_bare_clear(bare);
    assert(bare->spill_cap == SPILL_INITIAL && bare->capacity == 8192);
    assert(ht_bare_insert(bare, 0, 99));
    uint32_t found;
    assert(ht_bare_find(bare, 0, &found) && found == 99);
    ht_bare_destroy(bare);
    assert(alloc_mock_get_live_allocations() == 0);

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
    test_property_invariant_failure_handler();
    /* Empty-directory misses must not allocate to reclaim retained tombstones.
     * Keep the next allocation fault armed, and validate outside injection. */
    for (unsigned high = 0; high < 2; ++high) {
        alloc_mock_reset();
        ht_config_t cfg = {.initial_capacity = 4096, .max_load_factor = .97};
        ht_table_t *table = high ? ht_create(&cfg, simple_hash, NULL, NULL) : NULL;
        assert(!high || table);
        ht_bare_t *bare = high ? &table->bare : ht_bare_create(&cfg, NULL);
        assert(bare);
        uint32_t key = 7;
        for (uint32_t i = 0; i < 128; ++i) {
            if (high) assert(ht_insert_with_hash(table, 2, &key, sizeof(key),
                                                 &i, sizeof(i)) == HT_INSERT_OK);
            else assert(ht_bare_insert(bare, 2, i));
        }
        assert((high ? ht_remove_with_hash(table, 2, &key, sizeof(key)) :
                       ht_bare_remove(bare, 2)) == 128);
        assert(bare->size == 0 && bare->tombstone_cnt > 0);
        ht_bare_t before = *bare;
        int allocations = alloc_mock_get_count();
        alloc_mock_set_alloc_num_to_fail(allocations + 1);
        for (unsigned i = 0; i < 16; ++i) {
            if (high) {
                assert(!ht_find_with_hash(table, 2, &key, sizeof(key), NULL));
                assert(!ht_remove_with_hash(table, 2, &key, sizeof(key)));
            } else {
                assert(!ht_bare_find(bare, 2, NULL));
                assert(!ht_bare_remove(bare, 2));
            }
        }
        assert(alloc_mock_get_count() == allocations && alloc_mock_get_fail_count() == 0);
        assert(memcmp(&before, bare, sizeof(before)) == 0);
        if (high) { verify_table_state(table); ht_destroy(table); }
        else { verify_bare_state(bare); ht_bare_destroy(bare); }
    }
    test_conservative_rebuild_capacity();
    test_bare_spill_linear_work();
    test_high_level_duplicate_linear_work();
    test_direct_growth_and_empty_reclaim_oom();
    test_high_insert_growth_oom_is_logically_atomic();
    test_saturation_maintenance_precedes_failed_rebuild();
    test_bare_seeded_saturation_rebuild_oom();
    test_lazy_overflow_stash_oom_fallback();
    test_bare_overflow_growth_oom();
    test_bare_shrink_oom();
    test_growth_retry_work();
    test_shrink_retry_work();
    test_empty_directory_reclaim_oom();
    test_spill_cleanup_oom();
    test_churn_replacement_oom();
    test_full_rebuild_external_aux_oom();
    test_inc_reports_allocation_failure();
    test_upsert_replacement_oom_is_atomic();
    test_entry_compaction_state_oom();
    test_embedded_return_no_allocation();
    test_checker_oom_is_unavailable();
    test_validation_does_not_consume_fault();
    test_large_directory_spill_clear_destroy();
    printf("Test: OOM tests with state integrity verification\n\n");

    printf("=== Basic OOM Tests ===\n");
    test_bare_create_oom();
    test_bare_repack_oom();
    test_empty_main_repack_oom();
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
    /* One deterministic reserved-hash fixture replaces the old random-hash
     * spill tests, which never filled the spill lane or required a fault. */
    test_bare_spill_grow_partial_failure();
    test_spill_partial_repack_oom();

    printf("\n=== Arena Grow Tests ===\n");
    test_arena_grow_oom_during_insert();
    test_arena_waste_on_failed_update();

    printf("\n=== Bug-Finding Tests ===\n");
    test_resize_partial_alloc_failure();
    test_resize_reinsert_fail_returns_success();
    test_cache_evict_bare_insert_fail();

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
