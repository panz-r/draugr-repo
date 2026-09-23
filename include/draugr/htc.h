#ifndef DRAUGR_HTC_H
#define DRAUGR_HTC_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

struct arena;

typedef struct htc_table htc_table_t;

/* ─── Generic AMQ filter interface (spec §25) ────────────────
 * Allows attaching any hash-based AMQ filter (cuckoo, vacuum, etc.)
 * to an htc table for negative lookup acceleration.
 *
 * All function pointers take the opaque filter pointer and a uint64_t
 * hash. The filter is NOT owned by the table — caller must destroy it.
 * ─────────────────────────────────────────────────────────────── */
typedef struct {
    void   *filter;        /* opaque filter handle */
    bool  (*insert)(void *filter, uint64_t hash);
    bool  (*lookup)(void *filter, uint64_t hash);
    bool  (*delete)(void *filter, uint64_t hash);
} htc_amq_filter_t;

typedef struct {
    uint32_t initial_buckets;
    double   max_load_factor;
    uint32_t shard_count;       /* default 128, 0 = use default */
    uint32_t flags;             /* bitfield: 1 = disable front cache */
} htc_config_t;

#define HTC_CFG_DISABLE_FRONT_CACHE 1u

/* ─── Error codes (Battery 9 Q10/Q27) ───────────────────── */
typedef enum {
    HTC_OK               = 0,
    HTC_ERR_DUPLICATE    = 1,  /* key already exists */
    HTC_ERR_NOT_FOUND    = 2,  /* key not present */
    HTC_ERR_OOM          = 3,  /* allocation failure */
    HTC_ERR_PATHOLOGICAL = 4,  /* retry limit or three live generations block growth */
    HTC_ERR_THREAD_LIMIT = 5,  /* max threads exceeded (epoch slot exhaustion) */
    HTC_ERR_BAD_CONFIG   = 6,  /* invalid configuration parameter */
    HTC_ERR_SYNC         = 7,  /* KV synchronization primitive failed */
} htc_error_t;

/*
 * ─── Public API contract (Battery 13 Q1) ────────────────────────
 *
 * htc_table_t is keyed by uint64_t identity_hash.
 *   Different user keys with the same 64-bit hash ALIAS at this layer.
 *
 * Operations guarantee:
 *   insert(H,V):  returns HTC_OK or HTC_ERR_DUPLICATE / HTC_ERR_OOM /
 *                 HTC_ERR_PATHOLOGICAL / HTC_ERR_THREAD_LIMIT.
 *                 Never replaces existing H.
 *   upsert(H,V):  returns HTC_OK or HTC_ERR_OOM / HTC_ERR_PATHOLOGICAL /
 *                 HTC_ERR_THREAD_LIMIT.
 *                 Leaves exactly one logical entry for H.
 *   update(H,V):  returns HTC_OK or HTC_ERR_NOT_FOUND / HTC_ERR_OOM /
 *                 HTC_ERR_THREAD_LIMIT.
 *                 Atomically updates value at declared linearization point
 *                 (RELEASE store to user_value).
 *   find(H):      returns HTC_OK with value, or HTC_ERR_NOT_FOUND /
 *                 HTC_ERR_OOM / HTC_ERR_THREAD_LIMIT.
 *   remove(H):    returns HTC_OK or HTC_ERR_NOT_FOUND / HTC_ERR_OOM /
 *                 HTC_ERR_THREAD_LIMIT.
 *                 Delete linearizes at flags=DELETED (RELEASE store).
 *                 All find paths check flags before returning.
 *
 * Thread safety: fully concurrent readers + writers.
 *   Lookups read committed bucket images without taking shard locks.
 *   Concurrent changes can force retries.
 *   Writers serialize via per-shard spinlocks (ascending shard ID order).
 *
 * Memory model:
 *   user_value is stored with memory_order_release and loaded with
 *   memory_order_acquire.
 *   If storing a pointer, the pointed-to object must be initialized and
 *   globally visible before being stored as the value.
 *
 * Epoch-based reclamation (EBR):
 *   Every reader pins an epoch before accessing records and unpins after.
 *   An outer pin leases one of HTC_EPOCH_MAX_THREADS (64) slots; nested
 *   operations on the same table share that lease.  Slot exhaustion is
 *   reported as HTC_ERR_THREAD_LIMIT.  htc_thread_detach() clears the
 *   calling thread's front cache after all operations are unpinned.
 *
 * Destroy:
 *   htc_destroy is QUIESCENT-ONLY: no concurrent operations may be in
 *   flight during destroy.  Debug builds may assert pinned epochs.
 *
 * Not supported:
 *   Async cancellation or signal handling inside table operations.
 *   Crash consistency (in-memory only; process abort may corrupt).
 *
 * Front cache (optional):
 *   Per-thread, validated by table pointer + table_id + generation +
 *   identity_hash + flags (all checked before returning user_value).
 *   Disable with HTC_CFG_DISABLE_FRONT_CACHE.
 *
 * Stats counters (optional):
 *   Enabled by #define HTC_STATS at compile time.
 *   See htc_stats_print() — zero overhead when disabled.
 * ──────────────────────────────────────────────────────────────────
 *
 * ─── Spec deviation waiver (Battery 19 Q29) ─────────────────────
 * Known deviations from ideal behavior, accepted for v1:
 *
 * 1. Destroy is quiescent-only, not synchronized.
 *    Caller guarantees no concurrent operations during htc_destroy().
 *    Debug builds may assert pinned epochs.
 *
 * 2. Record generation is 32-bit.
 *    Front-cache ABA after 2^32 reuses of the same arena index is
 *    theoretically possible.  Not expected in practice (2^32 reuses
 *    requires billions of insert/remove cycles on a single index).
 *
 * 3. Epoch retirement allocates retire nodes dynamically.
 *    If allocation fails, an unreachable record remains quarantined until
 *    table destruction rather than being reused while readers may retain
 *    its arena index.
 *
 * 4. htc_epoch_retire_gen may fail (OOM).
 *    On failure, the old generation remains reachable via the gen
 *    chain and is freed during htc_destroy().  No leak, but memory
 *    pressure may accumulate until destroy.
 *
 * 5. PATHOLOGICAL vs OOM:
 *    htc_insert returns HTC_ERR_PATHOLOGICAL when it exhausts its
 *    four attempts or three live generations prevent further growth.
 *    A generation change can consume an attempt before placement.
 *    Allocation failure returns HTC_ERR_OOM.
 *
 * 6. Reseed changes placement for all entries.
 *    This is intentional: reseed redistributes across the key space.
 *    Front cache entries remain valid because they are keyed by
 *    identity_hash, not placement.
 * ──────────────────────────────────────────────────────────────────
 *
 * ─── CBMC formal verification scope (Battery 26-27) ────────────
 * CBMC 6.9 bounded model checking at unwind 6-14 covers:
 *
 *   Verified in model:
 *     M1: sequential cuckoo core (2 buckets × 2 slots)
 *     M2: + stash (max 1)
 *     M3: + in_secondary / location awareness
 *     M4: + remap_count skip (fast_find == full_scan_find)
 *     M5: + delete flags (flags=DELETED as linearization point)
 *     M6: + grow/reseed as abstract-map-preserving transformation
 *     M7: + failure atomicity (failed ops leave abstract state unchanged)
 *     M8: + boundedness (find scans ≤ 2 buckets + 1 stash)
 *     C1: two-thread concurrency (insert||find, remove||find, insert||insert)
 *     C2: remove/find race: find never returns DELETED
 *
 *   Production-linked bounded refinements additionally execute the actual
 *   htc.c stash/bucket scans and public insert/find/duplicate paths. The public
 *   slice uses smaller CBMC-only container bounds while retaining the
 *   production algorithms and entry points.
 *
 *   NOT verified in CBMC (covered by other methods):
 *     Epochs/reclamation        → ASan + stress + deterministic tests
 *     Front cache               → non-authoritative per spec §12
 *     Grow/reseed failure paths → failure-atomicity tests + --wrap
 *     Complex concurrency       → stress tests + TSAN
 *     BFS displacement          → bounded per config, tested via stress
 *     Ctrl tags                 → seq protocol (see htc_internal.h)
 *
 *   Full model fidelity matrix in tests/cbmc_htc_extended.c.
 *   Model mutation tests confirm designated properties catch known-bad
 *   variants; tests/cbmc_htc_production.c and cbmc_htc_public.c connect the
 *   corresponding bounded claims to production code.
 *
 * ─── Progress guarantees (Battery 21 Q26) ────────────────────────
 *
 *   find:         takes no shard locks and allocates no memory. It may
 *                 retry when a committed image changes. There is no
 *                 formal lock-free progress guarantee.
 *
 *   insert:       blocking. Ordinary placement locks up to two shards.
 *                 BFS relocation can lock additional shards along the
 *                 path, and growth can lock all shards.
 *                 BFS, stash, and grow paths bounded by config
 *                 (HTC_BFS_BUCKET_BUDGET, HTC_STASH_MAX, 4 max grows).
 *
 *   remove:       blocking. Checks for older generations under grow_lock.
 *                 Locks up to two shards for a single generation or all
 *                 shards under grow_lock during migration. Never grows.
 *
 *   update:       takes no shard lock or allocation and does not mutate
 *                 structure. Its record claim is nonblocking; bucket-seq
 *                 scans can wait for a paused structural writer.
 *
 *   upsert:       blocking if insertion is required; its update path may
 *                 wait for a paused structural writer during bucket scans.
 *
 *   grow:         blocking (acquires grow_lock, then all shard locks).
 *                 Waits for in-flight writers to drain after freeze.
 *
 * NOT async-signal-safe.  NOT cancellation-safe inside any operation.
 * Threads must not be asynchronously cancelled or killed while holding
 * shard locks or inside seq_begin/seq_end regions.
 * ──────────────────────────────────────────────────────────────────
 */

htc_table_t *htc_create(const htc_config_t *cfg);
htc_table_t *htc_create_with_arena(const htc_config_t *cfg, struct arena *arena);
void         htc_destroy(htc_table_t *t);
/* Quiescent-only, like destroy: no active, queued, or concurrent calls.
 * Retains current capacity; invalidates cached records. */
void         htc_clear(htc_table_t *t);

htc_error_t htc_insert(htc_table_t *t, uint64_t hash, uint64_t value);
htc_error_t htc_upsert(htc_table_t *t, uint64_t hash, uint64_t value);
htc_error_t htc_update(htc_table_t *t, uint64_t hash, uint64_t value);

htc_error_t htc_find(const htc_table_t *t, uint64_t hash, uint64_t *out_value);

htc_error_t htc_remove(htc_table_t *t, uint64_t hash);

size_t htc_size(const htc_table_t *t);

/* Optional AMQ filter (spec §25). Attach/detach only while quiescent.
 * Negatives can prune only when attached to an empty table and every later
 * insertion succeeds in the AMQ. A failed callback disables pruning;
 * normal table lookup remains authoritative. Deletions leave harmless stale
 * positives in the AMQ. Concurrent callbacks must be thread-safe (use
 * htc_filter_t for a nonconcurrent filter). The filter is caller-owned;
 * destroy it after htc_destroy. Pass NULL to detach. */
void        htc_set_filter(htc_table_t *t, const htc_amq_filter_t *amq);
const htc_amq_filter_t *htc_get_filter(const htc_table_t *t);

/* Convenience wrappers for built-in filter types */
#include "draugr/cuckoo_filter.h"
#include "draugr/vacuum_filter.h"
#include "draugr/rsqf_filter.h"
#include "draugr/cqf_filter.h"

static inline bool htc_amq_cuckoo_insert(void *cf, uint64_t h) {
    return cuckoo_filter_insert((cuckoo_filter_t *)cf, h) == CUCKOO_OK;
}
static inline bool htc_amq_cuckoo_lookup(void *filter, uint64_t h) {
    return cuckoo_filter_lookup((const cuckoo_filter_t *)filter, h);
}
static inline bool htc_amq_cuckoo_delete(void *cf, uint64_t h) {
    return cuckoo_filter_delete((cuckoo_filter_t *)cf, h) == CUCKOO_OK;
}
static inline htc_amq_filter_t htc_amq_cuckoo(cuckoo_filter_t *cf) {
    htc_amq_filter_t f = { .filter = cf,
        .insert = htc_amq_cuckoo_insert,
        .lookup = htc_amq_cuckoo_lookup,
        .delete = htc_amq_cuckoo_delete };
    return f;
}

static inline bool htc_amq_vacuum_insert(void *vf, uint64_t h) {
    return vacuum_filter_insert((vacuum_filter_t *)vf, h) == VACUUM_OK;
}
static inline bool htc_amq_vacuum_lookup(void *filter, uint64_t h) {
    return vacuum_filter_lookup((const vacuum_filter_t *)filter, h);
}
static inline bool htc_amq_vacuum_delete(void *vf, uint64_t h) {
    return vacuum_filter_delete((vacuum_filter_t *)vf, h) == VACUUM_OK;
}
static inline htc_amq_filter_t htc_amq_vacuum(vacuum_filter_t *vf) {
    htc_amq_filter_t f = { .filter = vf,
        .insert = htc_amq_vacuum_insert,
        .lookup = htc_amq_vacuum_lookup,
        .delete = htc_amq_vacuum_delete };
    return f;
}

static inline bool htc_amq_rsqf_insert(void *rf, uint64_t h) {
    return rsqf_filter_insert((rsqf_filter_t *)rf, h) == RSQF_OK;
}
static inline bool htc_amq_rsqf_lookup(void *filter, uint64_t h) {
    return rsqf_filter_lookup((const rsqf_filter_t *)filter, h);
}
static inline bool htc_amq_rsqf_delete(void *rf, uint64_t h) {
    return rsqf_filter_delete((rsqf_filter_t *)rf, h) == RSQF_OK;
}
static inline htc_amq_filter_t htc_amq_rsqf(rsqf_filter_t *rf) {
    htc_amq_filter_t f = { .filter = rf,
        .insert = htc_amq_rsqf_insert,
        .lookup = htc_amq_rsqf_lookup,
        .delete = htc_amq_rsqf_delete };
    return f;
}

static inline bool htc_amq_cqf_insert(void *cf, uint64_t h) {
    return cqf_filter_insert((cqf_filter_t *)cf, h) == CQF_OK;
}
static inline bool htc_amq_cqf_lookup(void *filter, uint64_t h) {
    return cqf_filter_lookup((const cqf_filter_t *)filter, h);
}
static inline bool htc_amq_cqf_delete(void *cf, uint64_t h) {
    return cqf_filter_delete((cqf_filter_t *)cf, h) == CQF_OK;
}
static inline htc_amq_filter_t htc_amq_cqf(cqf_filter_t *cf) {
    htc_amq_filter_t f = { .filter = cf,
        .insert = htc_amq_cqf_insert,
        .lookup = htc_amq_cqf_lookup,
        .delete = htc_amq_cqf_delete };
    return f;
}

#ifdef __cplusplus
}
#endif

#endif
