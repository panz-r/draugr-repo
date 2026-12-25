#include "draugr/htc_internal.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>

static void *append_records(void *arg) {
    htc_arena_t *arena = arg;
    for (uint32_t i = 1; i <= 3 * HTC_ARENA_BLOCK_SIZE; ++i)
        assert(htc_arena_alloc(arena, i, i, i + 1) == i);
    return NULL;
}

static void test_indexed_arena_growth(void) {
    htc_table_t *table = htc_create(NULL);
    assert(table);
    htc_arena_t *arena = table->arena;
    size_t empty = htc_owned_bytes_quiescent(table);
    assert(htc_arena_alloc(arena, 0, 0, 1) == 0);
    htc_record_t *first = htc_arena_ptr(arena, 0);
    assert(first && !atomic_load(&arena->root));
    assert(htc_owned_bytes_quiescent(table) == empty + sizeof(htc_arena_block_t));

    pthread_t writer;
    assert(pthread_create(&writer, NULL, append_records, arena) == 0);
    for (uint32_t i = 1; i <= 3 * HTC_ARENA_BLOCK_SIZE; ++i) {
        while (atomic_load_explicit(&arena->count, memory_order_acquire) <= i)
            htc_cpu_relax();
        htc_record_t *record = htc_arena_ptr(arena, i);
        assert(record && atomic_load(&record->identity_hash) == i);
        assert(atomic_load(&record->user_value) == i + 1);
        assert(htc_arena_ptr(arena, 0) == first);
    }
    assert(pthread_join(writer, NULL) == 0);
    size_t grown = empty + 4 * sizeof(htc_arena_block_t)
        + sizeof(htc_arena_root_t) + sizeof(htc_arena_leaf_t);
    assert(htc_owned_bytes_quiescent(table) == grown);

    htc_record_t *second = htc_arena_ptr(arena, HTC_ARENA_BLOCK_SIZE);
    htc_arena_free(arena, HTC_ARENA_BLOCK_SIZE);
    assert(htc_arena_alloc(arena, 10, 11, 12) == HTC_ARENA_BLOCK_SIZE);
    assert(htc_arena_ptr(arena, HTC_ARENA_BLOCK_SIZE) == second);
    assert(atomic_load(&second->user_value) == 12);
    size_t retained = htc_owned_bytes_quiescent(table);
    htc_clear(table);
    assert(atomic_load(&arena->count) == 0 && arena->block_count == 4);
    assert(htc_arena_alloc(arena, 0, 0, 1) == 0);
    append_records(arena);
    assert(htc_arena_ptr(arena, HTC_ARENA_BLOCK_SIZE) == second);
    assert(htc_owned_bytes_quiescent(table) == retained);
    htc_destroy(table);
}

static void test_arena_index_and_free_capacity_limits(void) {
    static htc_arena_t arena;
    static htc_arena_block_t block;
    /* Exercise the highest directory and leaf offsets without allocating
     * the intervening record blocks. UINT32_MAX itself is reserved. */
    static htc_arena_root_t root;
    static htc_arena_leaf_t leaf;
    static htc_arena_block_t last;
    atomic_init(&root.leaves[HTC_ARENA_FANOUT - 1], &leaf);
    atomic_init(&leaf.blocks[HTC_ARENA_FANOUT - 1], &last);
    atomic_init(&arena.root, &root);
    assert(htc_arena_ptr(&arena, UINT32_MAX - 1) ==
           &last.recs[HTC_ARENA_BLOCK_SIZE - 2]);
    assert(!htc_arena_ptr(&arena, UINT32_MAX - HTC_ARENA_BLOCK_SIZE));
    atomic_init(&arena.first, &block);
    arena.block_count = HTC_ARENA_FANOUT * HTC_ARENA_FANOUT;
    atomic_init(&arena.count, UINT32_MAX);
    atomic_init(&block.recs[0].generation, 1);
    assert(htc_arena_alloc(&arena, 11, 12, 13) == UINT32_MAX);
    assert(atomic_load(&arena.count) == UINT32_MAX);

    uint32_t available[] = {0};
    arena.free_idx = available;
    arena.free_cap = 1;
    arena.free_count = 1;
    assert(htc_arena_alloc(&arena, 11, 12, 13) == 0);
    assert(atomic_load(&arena.count) == UINT32_MAX);
    assert(atomic_load(&block.recs[0].identity_hash) == 11);

    assert(htc_arena_next_free_capacity(0) == 64);
    assert(htc_arena_next_free_capacity(64) == 128);
    assert(htc_arena_next_free_capacity(UINT32_MAX) == 0);
    size_t limit = SIZE_MAX / sizeof(uint32_t);
    if (limit > UINT32_MAX) limit = UINT32_MAX;
    assert(htc_arena_next_free_capacity((uint32_t)limit) == 0);
    arena.free_count = UINT32_MAX;
    arena.free_cap = UINT32_MAX;
    htc_arena_free(&arena, 0);
    assert(arena.free_count == UINT32_MAX);
    assert(arena.free_cap == UINT32_MAX);
    assert(atomic_load(&block.recs[0].flags) == HTC_RECORD_DELETED);
}

typedef struct {
    htc_table_t *table;
    _Atomic bool stop;
} scan_race_t;

static void *scan_race_mutator(void *arg) {
    scan_race_t *race = arg;
    for (unsigned i = 0; i < 20000; i++) {
        uint64_t hash = 1 + (i & 1u);
        assert(htc_remove(race->table, hash) == HTC_OK);
        assert(htc_insert(race->table, hash, hash) == HTC_OK);
    }
    atomic_store_explicit(&race->stop, true, memory_order_release);
    return NULL;
}

static void *scan_race_reader(void *arg) {
    scan_race_t *race = arg;
    while (!atomic_load_explicit(&race->stop, memory_order_acquire)) {
        for (uint64_t hash = 1; hash <= 2; hash++) {
            uint64_t value = 0;
            htc_error_t found = htc_find(race->table, hash, &value);
            assert(found == HTC_ERR_NOT_FOUND ||
                   (found == HTC_OK && value == hash));
            htc_error_t updated = htc_update(race->table, hash, hash);
            assert(updated == HTC_ERR_NOT_FOUND || updated == HTC_OK);
        }
    }
    return NULL;
}

static void test_scan_token_identity_under_reuse(void) {
    htc_config_t cfg = {4, 1.0, 1, HTC_CFG_DISABLE_FRONT_CACHE};
    htc_table_t *table = htc_create(&cfg);
    assert(table != NULL);
    table->max_load_factor = 1000.0;
    assert(htc_insert(table, 1, 1) == HTC_OK);
    assert(htc_insert(table, 2, 2) == HTC_OK);
    scan_race_t race = {.table = table};
    atomic_init(&race.stop, false);
    pthread_t mutator, reader;
    assert(pthread_create(&mutator, NULL, scan_race_mutator, &race) == 0);
    assert(pthread_create(&reader, NULL, scan_race_reader, &race) == 0);
    assert(pthread_join(mutator, NULL) == 0);
    assert(pthread_join(reader, NULL) == 0);
    assert(htc_find(table, 1, NULL) == HTC_OK);
    assert(htc_find(table, 2, NULL) == HTC_OK);
    htc_destroy(table);
}

static bool reject_insert(void *filter, uint64_t hash) {
    (void)filter;
    (void)hash;
    return false;
}

static bool always_negative(void *filter, uint64_t hash) {
    (void)filter;
    (void)hash;
    return false;
}

static bool unused_delete(void *filter, uint64_t hash) {
    (void)filter;
    (void)hash;
    return true;
}

static void test_clear_retired_index(void) {
    htc_table_t *table = htc_create(NULL);
    assert(table != NULL);
    assert(htc_insert(table, 41, 111) == HTC_OK);
    assert(htc_remove(table, 41) == HTC_OK);
    htc_clear(table);
    assert(htc_insert(table, 42, 222) == HTC_OK);
    for (uint64_t hash = 100; hash < 105; hash++)
        assert(htc_insert(table, hash, hash) == HTC_OK);
    uint64_t value = 0;
    assert(htc_find(table, 42, &value) == HTC_OK && value == 222);
    assert(htc_size(table) == 6);
    htc_destroy(table);
}

static void test_clear_after_lazy_generation(void) {
    htc_table_t *table = htc_create(NULL);
    assert(table != NULL);
    htc_table_gen_t *initial = atomic_load_explicit(
        &table->current_gen, memory_order_acquire);
    assert(htc_resize_start(table, initial->num_buckets * 2));
    assert(htc_insert(table, 0, 123) == HTC_OK);
    htc_clear(table);
    assert(htc_size(table) == 0);
    assert(htc_find(table, 0, NULL) == HTC_ERR_NOT_FOUND);
    assert(htc_insert(table, 9, 456) == HTC_OK);
    uint64_t value = 0;
    assert(htc_find(table, 9, &value) == HTC_OK && value == 456);
    htc_destroy(table);
}

static void test_amq_failure_fails_open(void) {
    htc_table_t *table = htc_create(NULL);
    assert(table != NULL);
    htc_amq_filter_t amq = {
        .filter = NULL,
        .insert = reject_insert,
        .lookup = always_negative,
        .delete = unused_delete,
    };
    htc_set_filter(table, &amq);
    assert(htc_insert(table, 42, 111) == HTC_OK);
    uint64_t value = 0;
    assert(htc_find(table, 42, &value) == HTC_OK && value == 111);
    htc_set_filter(table, NULL);
    htc_destroy(table);
}

static void test_extreme_bucket_count(void) {
    htc_config_t cfg = {UINT32_MAX, 0.75, 1, 0};
    assert(htc_create(&cfg) == NULL);
    htc_table_t *table = htc_create(NULL);
    assert(table != NULL);
    assert(!htc_resize_start(table, UINT32_MAX));
    htc_destroy(table);
}

static void test_retry_releases_epoch_pin(void) {
    htc_config_t cfg = {4, 1.0, 1, HTC_CFG_DISABLE_FRONT_CACHE};
    htc_table_t *table = htc_create(&cfg);
    assert(table != NULL);
    /* Keep the initial geometry long enough to exercise stash-full growth. */
    table->max_load_factor = 1000.0;
    uint64_t state = UINT64_C(0x3141592653589793);
    for (unsigned i = 0; i < 1000; i++) {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        htc_error_t status = htc_insert(table, state, i);
        assert(status == HTC_OK || status == HTC_ERR_PATHOLOGICAL);
        for (unsigned slot = 0; slot < HTC_EPOCH_MAX_THREADS; slot++)
            assert(atomic_load_explicit(&table->epoch->thread_epoch[slot],
                                        memory_order_acquire) == 0);
    }
    htc_destroy(table);
}

static void test_incremental_growth_preserves_records(void) {
    htc_config_t cfg = {512, 1.0, 4, HTC_CFG_DISABLE_FRONT_CACHE};
    htc_table_t *table = htc_create(&cfg);
    assert(table != NULL);
    table->max_load_factor = 1000.0;
    for (uint64_t i = 1; i <= 200; i++)
        assert(htc_insert(table, i, i + 1000) == HTC_OK);
    htc_table_gen_t *source = atomic_load_explicit(&table->current_gen,
                                                    memory_order_acquire);
    assert(htc_grow(table, false) == HTC_OK);
    htc_table_gen_t *destination = atomic_load_explicit(
        &table->current_gen, memory_order_acquire);
    assert(destination != source);
    assert(atomic_load_explicit(&destination->old,
                                memory_order_acquire) == source);
    /* Publication has not replayed the source synchronously. */
    for (uint32_t bucket = 0; bucket < destination->num_buckets; bucket++)
        for (unsigned slot = 0; slot < HTC_BUCKET_SLOTS; slot++)
            assert(!htc_slot_live(atomic_load_explicit(
                &destination->buckets[bucket].slot[slot],
                memory_order_acquire)));
    assert(htc_update(table, 50, 5050) == HTC_OK);
    assert(htc_remove(table, 51) == HTC_OK);
    assert(htc_insert(table, 50, 1) == HTC_ERR_DUPLICATE);
    assert(htc_insert(table, 201, 1201) == HTC_OK);
    uint32_t help_limit = source->num_buckets + source->shard_count + 2;
    for (uint32_t step = 0;
         step < help_limit &&
         atomic_load_explicit(&destination->old, memory_order_acquire);
         step++)
        htc_migrate_help(table, 2, 1);
    if (atomic_load_explicit(&destination->old, memory_order_acquire))
        fprintf(stderr, "migration stalled: bucket=%u/%u stash=%u/%u pending=%d\n",
                source->migration_bucket, source->num_buckets,
                source->migration_stash, source->shard_count,
                atomic_load_explicit(&table->migration_pending,
                                     memory_order_acquire));
    assert(atomic_load_explicit(&destination->old,
                                memory_order_acquire) == NULL);
    for (uint64_t i = 1; i <= 201; i++) {
        uint64_t value = 0;
        if (i == 51) {
            assert(htc_find(table, i, NULL) == HTC_ERR_NOT_FOUND);
            continue;
        }
        assert(htc_find(table, i, &value) == HTC_OK);
        assert(value == (i == 50 ? 5050 : i + 1000));
    }
    assert(htc_size(table) == 200);
    assert(htc_debug_verify_all(table) == 0);
    assert(htc_grow(table, true) == HTC_OK);
    for (uint64_t i = 1; i <= 201; i++)
        if (i != 51) assert(htc_find(table, i, NULL) == HTC_OK);
    htc_destroy(table);
}

typedef struct {
    htc_table_t *table;
    _Atomic bool stop;
} growth_race_t;

static void *growth_race_writer(void *arg) {
    growth_race_t *race = arg;
    for (uint64_t hash = 17; hash <= 4000; hash++)
        assert(htc_insert(race->table, hash, hash + 1000) == HTC_OK);
    atomic_store_explicit(&race->stop, true, memory_order_release);
    return NULL;
}

static void *growth_race_reader(void *arg) {
    growth_race_t *race = arg;
    while (!atomic_load_explicit(&race->stop, memory_order_acquire))
        for (uint64_t hash = 1; hash <= 16; hash++) {
            uint64_t value = 0;
            assert(htc_find(race->table, hash, &value) == HTC_OK);
            assert(value == hash + 1000);
        }
    return NULL;
}

static void test_find_during_incremental_growth(void) {
    htc_config_t cfg = {64, 0.75, 4, HTC_CFG_DISABLE_FRONT_CACHE};
    htc_table_t *table = htc_create(&cfg);
    assert(table != NULL);
    for (uint64_t hash = 1; hash <= 16; hash++)
        assert(htc_insert(table, hash, hash + 1000) == HTC_OK);
    growth_race_t race = {.table = table};
    atomic_init(&race.stop, false);
    pthread_t writer, reader;
    assert(pthread_create(&writer, NULL, growth_race_writer, &race) == 0);
    assert(pthread_create(&reader, NULL, growth_race_reader, &race) == 0);
    assert(pthread_join(writer, NULL) == 0);
    assert(pthread_join(reader, NULL) == 0);
    assert(htc_size(table) == 4000);
    assert(htc_debug_verify_all(table) == 0);
    htc_destroy(table);
}

static void test_generation_chain_bound_and_recovery(void) {
    htc_config_t cfg = {16, 1.0, 1, HTC_CFG_DISABLE_FRONT_CACHE};
    htc_table_t *table = htc_create(&cfg);
    assert(table != NULL);
    assert(htc_insert(table, 7, 70) == HTC_OK);
    assert(htc_grow(table, false) == HTC_OK);
    assert(htc_grow(table, true) == HTC_OK);
    assert(htc_grow(table, false) == HTC_ERR_PATHOLOGICAL);
    uint64_t value = 0;
    assert(htc_find(table, 7, &value) == HTC_OK && value == 70);
    htc_migrate_help(table, UINT32_MAX, UINT32_MAX);
    assert(htc_grow(table, false) == HTC_OK);
    assert(htc_find(table, 7, &value) == HTC_OK && value == 70);
    htc_destroy(table);
}

static void test_zero_hash_is_a_live_record(void) {
    htc_table_t *table = htc_create(NULL);
    assert(table != NULL);
    assert(htc_insert(table, 0, 123) == HTC_OK);
    assert(htc_debug_live_count(table) == 1);
    assert(htc_debug_verify_all(table) == 0);
    uint64_t before = htc_debug_checksum(table);
    assert(htc_grow(table, false) == HTC_OK);
    assert(htc_debug_checksum(table) == before);
    assert(htc_debug_verify_all(table) == 0);
    assert(htc_remove(table, 0) == HTC_OK);
    assert(htc_debug_live_count(table) == 0);
    htc_destroy(table);
}

int main(void) {
    test_arena_index_and_free_capacity_limits();
    test_indexed_arena_growth();
    test_scan_token_identity_under_reuse();
    test_clear_retired_index();
    test_clear_after_lazy_generation();
    test_amq_failure_fails_open();
    test_extreme_bucket_count();
    test_retry_releases_epoch_pin();
    test_incremental_growth_preserves_records();
    test_find_during_incremental_growth();
    test_generation_chain_bound_and_recovery();
    test_zero_hash_is_a_live_record();
    puts("HTc correctness regressions passed");
    return 0;
}
