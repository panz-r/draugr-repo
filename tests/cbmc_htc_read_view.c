/* Production read-view interpretation slice. This is deliberately separate
 * from public lookup and allocation/reclamation checks: it verifies that the
 * production snapshot helper uses one transaction-wide commit bit to choose
 * old or new images and detects a change between two snapshot checks.
 */

#include "../src/htc.c"

#include <assert.h>

static htc_table_gen_t generation;
static _Atomic(htc_read_ref_t *) published;
static htc_read_ref_t initial;
static htc_read_ref_t replacement;

int main(void) {
  generation.read_refs = &published;
  generation.initial_read_refs = &initial;
  generation.num_buckets = 1u;
  atomic_init(&published, &initial);

  const uint64_t before = htc_slot_pack(1u, 7u, HTC_STATE_LIVE, false);
  const uint64_t after = htc_slot_pack(2u, 7u, HTC_STATE_LIVE, false);
  initial.data.image.slots[0] = before;
  replacement.data.image.slots[0] = after;
  assert(htc_read_snapshot(&generation, 0u).image->slots[0] == before);

  htc_read_tx_t *tx = malloc(sizeof(*tx) + sizeof(tx->entries[0]));
  /* Allocation success is the explicit precondition of this publication
   * slice; allocation failure is checked in native fault-injection tests. */
  __CPROVER_assume(tx != NULL);
  tx->count = 1u;
  atomic_init(&tx->committed, 0u);
  tx->entries[0].gen = &generation;
  tx->entries[0].bucket = 0u;
  tx->entries[0].old_ref = &initial;
  tx->entries[0].new_ref = &replacement;
  tx->entries[0].tx_ref.transaction = true;
  tx->entries[0].tx_ref.data.tx.owner = tx;
  tx->entries[0].tx_ref.data.tx.index = 0u;
  htc_read_tx_begin(tx);

  htc_read_snapshot_t pending = htc_read_snapshot(&generation, 0u);
  assert(pending.image->slots[0] == before);
  assert(htc_read_snapshot_still_current(&generation, 0u, pending));

  atomic_store_explicit(&tx->committed, 1u, HTC_MO_SEQ_CST);
  htc_read_snapshot_t committed = htc_read_snapshot(&generation, 0u);
  assert(committed.image->slots[0] == after);
  assert(htc_read_snapshot_still_current(&generation, 0u, committed));
  assert(!htc_read_snapshot_still_current(&generation, 0u, pending));
  return 0;
}
