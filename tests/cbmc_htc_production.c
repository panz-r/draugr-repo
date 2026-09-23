/* Bounded production-code refinement for HTc's lookup primitives.
 *
 * Unlike cbmc_htc_extended.c, this harness links src/htc.c. It deliberately
 * constructs one legal arena record directly so the proof reaches the real
 * stash and bucket scan implementations without importing constructor,
 * allocator, epoch, resize, and BFS state into the same solver instance.
 * The standalone models remain responsible for whole-operation abstract
 * semantics; this proof anchors their location/visibility assumptions to the
 * production representation.
 */

#include "draugr/htc_internal.h"

#include <assert.h>

static htc_arena_block_t block;
static htc_arena_t arena;
static htc_stash_t stash;
static htc_bucket_t bucket;
static htc_bucket_meta_t meta;

int main(void) {
  const uint64_t identity_hash = UINT64_C(0x123456789abcdef0);
  const uint16_t tag = UINT16_C(0x5a31);
  const uint64_t primary = htc_slot_pack(0u, tag, HTC_STATE_LIVE, false);
  const uint64_t secondary = htc_slot_pack(0u, tag, HTC_STATE_LIVE, true);

  atomic_init(&block.next, NULL);
  atomic_init(&arena.head, &block);
  arena.tail = &block;
  atomic_init(&arena.count, 1u);
  atomic_init(&block.recs[0].identity_hash, identity_hash);
  block.recs[0].placement_hash = identity_hash;
  atomic_init(&block.recs[0].generation, 1u);
  atomic_init(&block.recs[0].flags, 0u);
  atomic_init(&block.recs[0].user_value, UINT64_C(0xc001d00d));

  int stash_slot = htc_stash_insert(&stash, primary);
  assert(stash_slot == 0);
  assert(atomic_load_explicit(&stash.live_count, memory_order_relaxed) == 1u);
  assert(htc_stash_find(&stash, &arena, identity_hash, tag) == stash_slot);
  htc_stash_remove_at(&stash, (unsigned)stash_slot);
  assert(atomic_load_explicit(&stash.live_count, memory_order_relaxed) == 0u);
  assert(htc_stash_find(&stash, &arena, identity_hash, tag) == -1);

  atomic_store_explicit(&meta.ctrl_tags, (uint64_t)htc_partial8(tag),
                        memory_order_relaxed);
  atomic_store_explicit(&bucket.slot[0], primary, memory_order_relaxed);
  assert(htc_bucket_scan(&bucket, &meta, &arena, identity_hash, tag,
                         HTC_SCAN_PRIMARY) == 0);
  assert(htc_bucket_scan(&bucket, &meta, &arena, identity_hash, tag,
                         HTC_SCAN_SECONDARY) == -1);

  atomic_store_explicit(&bucket.slot[0], secondary, memory_order_relaxed);
  assert(htc_bucket_scan(&bucket, &meta, &arena, identity_hash, tag,
                         HTC_SCAN_PRIMARY) == -1);
  assert(htc_bucket_scan(&bucket, &meta, &arena, identity_hash, tag,
                         HTC_SCAN_SECONDARY) == 0);

  atomic_store_explicit(&block.recs[0].flags, HTC_RECORD_DELETED,
                        memory_order_relaxed);
  assert(htc_bucket_scan(&bucket, &meta, &arena, identity_hash, tag,
                         HTC_SCAN_SECONDARY) == -1);
  return 0;
}
