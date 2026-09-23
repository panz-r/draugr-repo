/* Production public-insert slice for the direct empty-bucket path.
 *
 * A legal empty generation and preallocated arena block exclude constructor,
 * resize, BFS, and reclamation. The production htc_insert entry point still
 * performs epoch admission, duplicate checks, arena allocation, transactional
 * read-view preparation/publication, physical insertion, and size accounting.
 * This is a bounded direct-insert proof, not a proof of every collision path.
 */

#include "draugr/htc_internal.h"

#include <assert.h>

/* The successful direct-placement obligation does not require exploring the
 * allocator's failure choices. CBMC supplies distinct, correctly sized heap
 * objects here; native fault-injection tests cover failed allocations and
 * cleanup. The production insertion code below is otherwise unchanged. */
extern void *__CPROVER_allocate(size_t size, bool zero);
static void *proof_alloc(size_t size) {
  return __CPROVER_allocate(size, false);
}
static void *proof_calloc(size_t count, size_t size) {
  return __CPROVER_allocate(count * size, true);
}
static void proof_free(void *ptr) { (void)ptr; }

#undef DRAUGR_ALLOC
#undef DRAUGR_CALLOC
#undef DRAUGR_FREE
#define DRAUGR_ALLOC(ctx, size) proof_alloc(size)
#define DRAUGR_CALLOC(ctx, count, size) proof_calloc(count, size)
#define DRAUGR_FREE(ctx, ptr, size) proof_free(ptr)
#include "../src/htc.c"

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
  atomic_init(&arena_block.next, NULL);
  atomic_init(&arena.head, &arena_block);
  arena.tail = &arena_block;
  atomic_init(&arena.count, 0u);
  atomic_init(&epoch.global_epoch, 1u);
  atomic_init(&epoch.retire_head, NULL);
  atomic_init(&epoch.retire_gen_head, NULL);
  for (unsigned i = 0; i < 4u; i++)
    atomic_init(&read_refs[i], &images[i]);

  atomic_init(&generation.state, HTC_GEN_ACTIVE);
  generation.buckets = buckets;
  generation.meta = metadata;
  generation.read_refs = read_refs;
  generation.initial_read_refs = images;
  generation.arena = &arena;
  generation.bucket_mask = 3u;
  generation.num_buckets = 4u;
  generation.shard_count = 1u;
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

  const uint64_t key = UINT64_C(42);
  const uint64_t value = UINT64_C(100);
  htc_error_t result = htc_insert(&table, key, value);
  assert(result == HTC_OK);
  assert(htc_size(&table) == 1u);
  assert(atomic_load_explicit(&arena.count, memory_order_relaxed) == 1u);
  assert(atomic_load_explicit(&arena_block.recs[0].identity_hash,
                              memory_order_relaxed) == key);
  assert(atomic_load_explicit(&arena_block.recs[0].user_value,
                              memory_order_relaxed) == value);
  assert(htc_insert(&table, key, value + 1u) == HTC_ERR_DUPLICATE);
  assert(htc_size(&table) == 1u);
  assert(atomic_load_explicit(&arena_block.recs[0].user_value,
                              memory_order_relaxed) == value);
  uint64_t observed = 0u;
  assert(htc_find(&table, key, &observed) == HTC_OK);
  assert(observed == value);
#ifdef HTC_CBMC_INSERT_REACHABILITY
  /* Separate negative control: a counterexample here demonstrates that
   * the successful public-insert/duplicate/find sequence is reachable. */
  __CPROVER_assert(false, "htc_insert_success_reachable");
#endif
  return 0;
}
