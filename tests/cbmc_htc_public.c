/* Bounded public-operation proof linked against src/htc.c.
 *
 * The fixture constructs a legal, empty, single-generation table with one
 * preallocated arena block. This removes constructor/allocation state while
 * retaining the production insert, duplicate check, epoch admission, bucket
 * publication, lookup, and size accounting paths.
 */

#include "draugr/htc_internal.h"

#include <assert.h>

static htc_table_t table;
static htc_table_gen_t generation;
static htc_bucket_t buckets[4];
static htc_bucket_meta_t metadata[4];
static htc_arena_t arena;
static htc_arena_block_t arena_block;
static htc_epoch_ctl_t epoch;

int main(void) {
  atomic_init(&arena_block.next, NULL);
  atomic_init(&arena.head, &arena_block);
  arena.tail = &arena_block;
  atomic_init(&arena.count, 0u);

  atomic_init(&epoch.global_epoch, 1u);
  atomic_init(&epoch.retire_head, NULL);
  atomic_init(&epoch.retire_gen_head, NULL);

  atomic_init(&generation.state, HTC_GEN_ACTIVE);
  generation.buckets = buckets;
  generation.meta = metadata;
  generation.arena = &arena;
  generation.bucket_mask = 3u;
  generation.num_buckets = 4u;
  generation.shard_count = 1u;
  generation.seed = 0u;
  atomic_init(&generation.old, NULL);

  table.buckets = buckets;
  table.meta = metadata;
  table.arena = &arena;
  table.epoch = &epoch;
  table.shard_count = 1u;
  table.flags = HTC_CFG_DISABLE_FRONT_CACHE;
  table.seed = 0u;
  table.table_id = 1u;
  table.max_load_factor = 1.0;
  table.bucket_mask = 3u;
  atomic_init(&table.current_gen, &generation);
  atomic_init(&table.num_buckets, 4u);
  atomic_init(&table.size, 0u);

  assert(htc_insert(&table, UINT64_C(42), UINT64_C(100)) == HTC_OK);
  assert(htc_size(&table) == 1u);

  uint64_t value = 0u;
  assert(htc_find(&table, UINT64_C(42), &value) == HTC_OK);
  assert(value == UINT64_C(100));

  assert(htc_insert(&table, UINT64_C(42), UINT64_C(200)) ==
         HTC_ERR_DUPLICATE);
  assert(htc_size(&table) == 1u);
  value = 0u;
  assert(htc_find(&table, UINT64_C(42), &value) == HTC_OK);
  assert(value == UINT64_C(100));
  return 0;
}
