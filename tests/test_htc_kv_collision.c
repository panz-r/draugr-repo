#include "draugr/htc_kv.h"
#include "draugr/htc_internal.h"
#include <assert.h>
#include <stdint.h>
#include <string.h>

/* This target compiles the production wrapper with a constant test hash.
 * Full-key behavior must not depend on finding an accidental FNV collision. */
extern htc_table_t *htc_kv_test_core(htc_kv_t *kv);

static void test_memory_accounting(void)
{
    htc_kv_t *kv = htc_kv_create(NULL);
    assert(kv);
    htc_table_t *t = htc_kv_test_core(kv);
    htc_table_gen_t *g = atomic_load(&t->current_gen);
    size_t aligned;
    size_t expected = sizeof(*t) + sizeof(*t->arena) + sizeof(*t->epoch)
        + sizeof(*g) + (size_t)g->shard_count * sizeof(*g->stashes)
        + (size_t)g->num_buckets *
            (sizeof(*g->read_refs) + sizeof(*g->initial_read_refs));
    assert(draugr_malloc_aligned_size(t->shard_count, sizeof(*t->shards),
                                      _Alignof(htc_shard_t), &aligned));
    expected += aligned;
    assert(draugr_malloc_aligned_size(g->num_buckets, sizeof(*g->buckets),
                                      _Alignof(htc_bucket_t), &aligned));
    expected += aligned;
    assert(draugr_malloc_aligned_size(g->num_buckets, sizeof(*g->meta),
                                      _Alignof(htc_bucket_meta_t), &aligned));
    expected += aligned;
    assert(htc_owned_bytes_quiescent(t) == expected);
    size_t empty = htc_kv_memory_bytes(kv);
    assert(empty > expected);

    assert(htc_kv_insert(kv, "first", 6, "value", 6) == HTC_OK);
    assert(htc_owned_bytes_quiescent(t) >= expected +
           sizeof(htc_arena_block_t));
    size_t first = htc_kv_memory_bytes(kv);
    assert(first > empty + sizeof(htc_arena_block_t));
    assert(htc_kv_insert(kv, "second", 7, "value", 6) == HTC_OK);
    size_t borrowed_delta = htc_kv_memory_bytes(kv) - first;
    assert(htc_kv_insert_copy(kv, "third!", 7, "value", 6) == HTC_OK);
    size_t copied_delta = htc_kv_memory_bytes(kv) - first - borrowed_delta;
    assert(copied_delta == borrowed_delta + 7 + 6);
    size_t before_growth = htc_kv_memory_bytes(kv);
    assert(htc_grow(t, false) == HTC_OK);
    assert(htc_kv_memory_bytes(kv) > before_growth);
    htc_kv_destroy(kv);
}

int main(void)
{
    test_memory_accounting();
    htc_kv_t *kv = htc_kv_create(NULL);
    assert(kv);
    char key_a[] = "alpha";
    char value_a[] = "first";
    assert(htc_kv_insert_copy(kv, key_a, sizeof(key_a),
                              value_a, sizeof(value_a)) == HTC_OK);
    assert(htc_kv_insert_copy(kv, "beta", 5, "second", 7) == HTC_OK);
    assert(htc_kv_insert_copy(kv, "gamma", 6, "third", 6) == HTC_OK);
    assert(htc_kv_insert_copy(kv, "beta", 5, "other", 6) ==
           HTC_ERR_DUPLICATE);
    memset(key_a, 0, sizeof(key_a));
    memset(value_a, 0, sizeof(value_a));
    assert(htc_kv_count(kv) == 3);

    char value[16] = {0};
    size_t length = sizeof(value);
    assert(htc_kv_find(kv, "alpha", 6, value, &length) == HTC_OK);
    assert(length == 6 && memcmp(value, "first", 6) == 0);
    length = 2;
    assert(htc_kv_find(kv, "beta", 5, value, &length) == HTC_OK);
    assert(length == 7 && memcmp(value, "se", 2) == 0);
    assert(htc_kv_find(kv, "missing", 8, NULL, NULL) == HTC_ERR_NOT_FOUND);

    htc_kv_iter_t it;
    htc_kv_iter_init(&it, kv);
    size_t visited = 0;
    while (htc_kv_iter_next(&it)) {
        assert(it.key && it.val);
        visited++;
    }
    assert(visited == 3);

    assert(htc_kv_remove(kv, "beta", 5) == HTC_OK);
    assert(htc_kv_find(kv, "alpha", 6, NULL, NULL) == HTC_OK);
    assert(htc_kv_find(kv, "gamma", 6, NULL, NULL) == HTC_OK);
    assert(htc_kv_count(kv) == 2);
    assert(htc_kv_remove(kv, "beta", 5) == HTC_ERR_NOT_FOUND);
    assert(htc_kv_remove(kv, "alpha", 6) == HTC_OK);
    assert(htc_kv_remove(kv, "gamma", 6) == HTC_OK);
    assert(htc_kv_count(kv) == 0);
    assert(htc_kv_insert_copy(kv, "delta", 6, "new", 4) == HTC_OK);
    assert(htc_kv_find(kv, "delta", 6, NULL, NULL) == HTC_OK);

    htc_epoch_ctl_t *epoch = htc_kv_test_core(kv)->epoch;
    for (size_t i = 0; i < HTC_EPOCH_MAX_THREADS; i++)
        atomic_store_explicit(&epoch->thread_epoch[i], 1, memory_order_seq_cst);
    length = 123;
    assert(htc_kv_find(kv, "delta", 6, value, &length) ==
           HTC_ERR_THREAD_LIMIT);
    assert(length == 123);
    assert(htc_kv_remove(kv, "delta", 6) == HTC_ERR_THREAD_LIMIT);
    assert(htc_kv_count(kv) == 1);
    for (size_t i = 0; i < HTC_EPOCH_MAX_THREADS; i++)
        atomic_store_explicit(&epoch->thread_epoch[i], 0, memory_order_seq_cst);
    assert(htc_kv_find(kv, "delta", 6, NULL, NULL) == HTC_OK);
    assert(htc_kv_insert(kv, NULL, 1, "x", 2) == HTC_ERR_BAD_CONFIG);
    htc_kv_destroy(kv);
    return 0;
}
