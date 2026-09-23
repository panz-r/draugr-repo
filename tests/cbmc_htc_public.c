/* Bounded public lookup proof linked against src/htc.c.
 *
 * The fixture supplies a legal committed generation with one immutable read
 * image. It proves the production public find path observes that image, not
 * the mutable physical bucket, and rejects a different identity. Transaction
 * interpretation is checked separately; this slice does not prove insertion.
 */

#include "draugr/htc_internal.h"

#include <assert.h>

static htc_table_t table;
static htc_table_gen_t generation;
static htc_bucket_t buckets[4];
static htc_bucket_meta_t metadata[4];
static _Atomic(htc_read_ref_t *) read_refs[4];
static htc_read_ref_t images[4];
static htc_arena_t arena;
static htc_arena_block_t arena_block;
static htc_epoch_ctl_t epoch;

int main(void) {
  const uint64_t key = UINT64_C(42);
  const uint64_t value = UINT64_C(100);
  const uint64_t placement = htc_placement_hash(key, 0u);
  const uint16_t tag = htc_tag16(placement);
  const uint32_t primary = (uint32_t)(placement & 3u);

  atomic_init(&arena_block.next, NULL);
  atomic_init(&arena.head, &arena_block);
  arena.tail = &arena_block;
  atomic_init(&arena.count, 1u);
  atomic_init(&arena_block.recs[0].identity_hash, key);
  arena_block.recs[0].placement_hash = placement;
  atomic_init(&arena_block.recs[0].generation, 1u);
  atomic_init(&arena_block.recs[0].flags, 0u);
  atomic_init(&arena_block.recs[0].user_value, value);

  atomic_init(&epoch.global_epoch, 1u);
  atomic_init(&epoch.retire_head, NULL);
  atomic_init(&epoch.retire_gen_head, NULL);

  for (unsigned i = 0; i < 4u; i++) {
    atomic_init(&read_refs[i], &images[i]);
    atomic_init(&metadata[i].seq, 0u);
  }
  images[primary].data.image.slots[0] =
      htc_slot_pack(0u, tag, HTC_STATE_LIVE, false);
  images[primary].data.image.ctrl_tags = htc_partial8(tag);
  /* A reader must use the published image, even if the writer's physical
   * bucket has not yet caught up to the same state. */

  atomic_init(&generation.state, HTC_GEN_ACTIVE);
  generation.buckets = buckets;
  generation.meta = metadata;
  generation.read_refs = read_refs;
  generation.initial_read_refs = images;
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
  atomic_init(&table.size, 1u);

  uint64_t observed = 0u;
  assert(htc_find(&table, key, &observed) == HTC_OK);
  assert(observed == value);
  assert(htc_find(&table, key + 1u, &observed) == HTC_ERR_NOT_FOUND);
  assert(htc_size(&table) == 1u);
  return 0;
}
