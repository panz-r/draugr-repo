#ifndef DRAUGR_HT_H
#define DRAUGR_HT_H

/**
 * Draugr: Hash Table with Robin-Hood, Graveyard & Zombie Hashing
 *
 * Combines three techniques targeting O(x) expected operations at load 1-1/x.
 * Expected-time analysis assumes suitably distributed hashes; colliding
 * hashes remain correct but can require linear work. Resizes allocate.
 *
 * - Robin-Hood linear probing: entries with larger probe distance rob slots
 *   from entries with smaller probe distance, keeping probe distances balanced.
 * - Graveyard hashing: prophylactic tombstones placed at evenly-spaced
 *   positions during rebuilds to break up primary clustering.
 *   (Bender, Kuszmaul, Kuszmaul, FOCS 2021)
 * - Zombie hashing: de-amortized tombstone redistribution via incremental
 *   interval rebuilds. Main-lane inserts rebuild at least one interval of
 *   c_b*x slots; a saturated directory may need an extra interval to recover
 *   an empty slot. Spill-only inserts do not advance maintenance.
 *   (Chesetti, Shi, Phillips, Pandey, SIGMOD 2025)
 *   Draugr also advances one interval per operation that leaves main-lane
 *   deletion tombstones, unless a shrink rebuild replaces that work.
 *
 * Traversal and duplicate-match order are unspecified in both layers and
 * may change after any mutation, including removal from a packed lane.
 */

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

struct arena;

typedef struct ht_bare ht_bare_t;
typedef struct ht_table ht_table_t;

struct ht_iter {
    size_t idx;
};
typedef struct ht_iter ht_iter_t;

/* Hash and equality callbacks must not call any ht_table_t operation on the
 * table that invoked them.  They may operate on a different table.  This is
 * distinct from ht_dup_callback, whose enumeration-specific mutation rule is
 * documented below.  Equal keys must produce the same complete 64-bit hash;
 * a custom equality callback receives both lengths and may equate keys with
 * different byte lengths. */
typedef uint64_t (*ht_hash_fn)(const void *key, size_t key_len, void *user_ctx);
typedef bool (*ht_eq_fn)(const void *key_a, size_t len_a,
                         const void *key_b, size_t len_b, void *user_ctx);

typedef struct {
    size_t initial_capacity;   // Rounded up to a supported power of two (default 64)
    /* Main-directory grow threshold: nonpositive/NaN becomes 0.75; values
     * above 0.97 (including +infinity) become 0.97. Growth, Zombie spacing,
     * and shrink eligibility use this normalized maximum. */
    double max_load_factor;
    double min_load_factor;    // Main-directory shrink threshold; 0 or >= max/2 disables
    size_t max_probe_dist;     // Soft threshold for trying overflow stash (0 disables, default 255)
} ht_config_t;

typedef bool (*ht_dup_callback)(const void *key, size_t key_len,
                                const void *value, size_t value_len,
                                void *user_ctx);

// ============================================================================
// Bare Table: hash → uint32_t
// ============================================================================

// The bare directory stores only the lower 48 bits of each hash. Hashes that
// differ only in their upper 16 bits are indistinguishable at this layer.
// UINT32_MAX (0xFFFFFFFF) is reserved and cannot be stored as a value.
/* Bare directories are power-of-two sized and fit this 32-bit capacity
 * ceiling. Total bare membership is limited to UINT32_MAX entries. */
#define HT_BARE_MAX_CAPACITY (UINT32_C(1) << 31)

/* Callback for ht_bare_find_all. Return false to stop iteration. A successful
 * mutation of the same table from the callback is allowed, but immediately
 * stops that enumeration. Destroying the table from its callback is forbidden. */
typedef bool (*ht_bare_callback)(uint32_t val, void *user_ctx);

ht_bare_t *ht_bare_create(const ht_config_t *cfg, struct arena *arena);
void ht_bare_destroy(ht_bare_t *t);
void ht_bare_clear(ht_bare_t *t);
/* Bytes retained by a standalone bare table, excluding allocator overhead. */
size_t ht_bare_resident_bytes(const ht_bare_t *t);

/* Automatic insertion rebuilds reserve for all non-spill membership plus the
 * pending entry at max_load_factor, including optional overflow repatriation.
 * Overflow/spill occupancy alone does not trigger directory growth. */
bool ht_bare_insert(ht_bare_t *t, uint64_t hash, uint32_t val);
bool ht_bare_find(const ht_bare_t *t, uint64_t hash, uint32_t *out_val);
void ht_bare_find_all(const ht_bare_t *t, uint64_t hash,
                      ht_bare_callback cb, void *user_ctx);
/* Successful removal may allocate to shrink storage. With a valid positive
 * min_load_factor, a standalone bare table below that main-directory load
 * becomes eligible to shrink only after an internal deletion credit, reset at
 * every directory rebuild, is exhausted. This defers O(capacity) maintenance
 * enough to keep automatic resize cost O(1) amortized for a fixed load-factor
 * configuration. Even a final deletion
 * can leave an empty directory at its old capacity until sufficient credit
 * accrues: eagerly returning to the floor could force a large regrowth on
 * every alternating insert/remove pair at a low maximum load factor. Explicit
 * repack can reclaim a quiescent table immediately. A shrink chooses the
 * smallest safe capacity (minimum four) that fits non-spill membership within
 * max_load_factor. Only main or overflow
 * removals earn credit or may rebuild the directory; spill-only removals do no
 * O(capacity) directory work. Once credited, total emptiness permits a direct
 * floor replacement; live spill membership requires the ordinary shrink
 * checks. This prevents
 * auxiliary churn from defeating the automatic O(1)-amortized resize bound
 * for a fixed load-factor configuration.
 * An external spill allocation contracts after a spill removal reaches
 * one-quarter occupancy, to roughly
 * twice its live length (minimum eight), independently of the directory.
 * A failed empty-spill contraction may also be retried after a main removal;
 * nonempty spill contraction is not triggered by unrelated main changes.
 * Shrink allocation failure retains storage and never changes the removal
 * result.
 * Zero or min_load_factor >= max_load_factor / 2 disables automatic
 * main-directory shrinking. Embedded high-level directories leave shrinking
 * to their owner. */
size_t ht_bare_remove(ht_bare_t *t, uint64_t hash);
bool ht_bare_remove_val(ht_bare_t *t, uint64_t hash, uint32_t val);

/* Fully repack every lane into the smallest power-of-two directory whose total
 * live membership, including spill and overflow, does not exceed
 * target_occupancy. Values above the configured max_load_factor are clamped
 * to that maximum; nonpositive values and NaN are rejected. An empty table
 * returns to the four-slot floor. Lower targets reserve proportionally more
 * room when membership is nonzero. This applies only to standalone tables.
 * Rebuilding is worst-case O(old_capacity + size + new_capacity), independent
 * of collision distribution, and uses O(new_capacity) temporary planning
 * storage. Failure leaves the table unchanged. */
bool ht_bare_repack(ht_bare_t *t, double target_occupancy);

/* Any successful insert, remove, clear, or repack invalidates active
 * bare-table iterators. A failed insertion into a physically saturated
 * directory can also invalidate them after one Zombie interval. Begin a fresh
 * iteration after either case. */
ht_iter_t ht_bare_iter_begin(const ht_bare_t *t);
bool ht_bare_iter_next(ht_bare_t *t, ht_iter_t *iter,
                       uint64_t *out_hash, uint32_t *out_val);

// ============================================================================
// High-Level Table: key → value
// ============================================================================

// Ownership: key/value data passed to insert/upsert/unsert is copied into
// internal storage owned by the table.  The caller retains ownership of the
// original buffers.  When an entry is removed (remove, upsert-dedup, destroy,
// clear), the table frees its internal copy.
//
// Iterator invalidation: an active iterator is invalid after any successful
// mutation. Pointers returned by ht_iter_next point into the table's internal
// storage and may be overwritten or become dangling after any successful
// upsert, or become dangling after removal, repack/clear/destroy.
// Allocation failure never adds or removes entries, nor changes live load or
// reported capacity. An insertion into a physically saturated directory may
// first run in-place Zombie maintenance, which can change tombstone statistics,
// layout, cursor, and mutation epoch and therefore invalidate active iterators
// even if a later allocation fails. Private entry metadata may temporarily
// retain reserved capacity. External metadata fitting the fixed embedded
// reserve returns there on the next successful mutation without remapping.
// Larger external metadata begins incremental index
// compaction at quarter occupancy. Successful later mutations perform bounded
// progress until every authoritative lane reference has been visited, then the
// allocation contracts to half capacity. A quiescent nonempty table may retain
// that capacity indefinitely; ht_repack() performs synchronous reclamation.
// Reclamation allocation failure never changes membership and is retried by
// later mutations.
// Stored key and value pointers are aligned to max_align_t.
// They remain valid as operation inputs until that operation returns. Copy
// key data before removing if needed after the call.
//
// Keys are limited to UINT16_MAX bytes and values to UINT32_MAX bytes. A key
// pointer is always required, including for a zero-length key. A value pointer
// may be NULL only when value_len is zero. Invalid inputs fail atomically.

// ============================================================================
// Lifecycle
// ============================================================================

// ht_create: allocate a table backed by malloc.
ht_table_t *ht_create(const ht_config_t *cfg,
                       ht_hash_fn hash_fn, ht_eq_fn eq_fn,
                       void *user_ctx);

// ht_create_with_arena: allocate key/value storage from the given arena.
// Table, directory, and entry metadata use the ordinary allocator. Key/value
// allocations request alignment explicitly and are individually returned on
// removal, destroy, and clear. The caller-owned arena is never cleared by the
// table and may safely be shared.
ht_table_t *ht_create_with_arena(const ht_config_t *cfg,
                                    ht_hash_fn hash_fn, ht_eq_fn eq_fn,
                                    void *user_ctx, struct arena *arena);

// ht_destroy: free all internal storage and the table itself.
// With arena mode, each live entry's kv storage is returned via arena_free_aligned.
void ht_destroy(ht_table_t *t);

// ht_clear: remove all entries, keeping the table usable.
// Malloc mode: frees each entry's kv storage individually.
// Arena mode: individually frees this table's allocations.
void ht_clear(ht_table_t *t);

// ============================================================================
// Insertion & Updates
// ============================================================================

typedef enum {
    HT_INSERT_FAILED = -1,
    HT_INSERT_UPDATE =  0,
    HT_INSERT_OK     =  1,
} ht_insert_result_t;

// ht_insert: always-add (multi-value). Same k,v can exist N times.
// Returns HT_INSERT_FAILED on error, HT_INSERT_OK on success.
ht_insert_result_t ht_insert(ht_table_t *t, const void *key, size_t key_len,
                            const void *value, size_t value_len);
ht_insert_result_t ht_insert_with_hash(ht_table_t *t, uint64_t hash,
                                      const void *key, size_t key_len,
                                      const void *value, size_t value_len);

// ht_upsert: replace all entries for key with one entry using the supplied key
// and value representation. If the key already exists, its stored key bytes,
// key length, and value are replaced; duplicates (from prior ht_insert) are
// removed and freed.
// Returns HT_INSERT_FAILED on error, HT_INSERT_OK if new entry,
// or HT_INSERT_UPDATE if replaced existing.
ht_insert_result_t ht_upsert(ht_table_t *t, const void *key, size_t key_len,
                             const void *value, size_t value_len);
ht_insert_result_t ht_upsert_with_hash(ht_table_t *t, uint64_t hash,
                                       const void *key, size_t key_len,
                                       const void *value, size_t value_len);

// ht_unsert (unique-insert): insert only if exact k,v pair doesn't exist.
// Returns HT_INSERT_FAILED on error, HT_INSERT_OK if new entry,
// or HT_INSERT_UPDATE if the exact key/value pair already exists (no insert).
ht_insert_result_t ht_unsert(ht_table_t *t, const void *key, size_t key_len,
                             const void *value, size_t value_len);
ht_insert_result_t ht_unsert_with_hash(ht_table_t *t, uint64_t hash,
                                       const void *key, size_t key_len,
                                       const void *value, size_t value_len);

// Increment an int64 value with saturation, inserting delta when absent or
// when the old value is not an int64. An update keeps the existing stored key
// representation. *ok reports whether the update committed; a returned zero
// is otherwise ambiguous. The status pointer may be NULL.
int64_t ht_inc(ht_table_t *t, const void *key, size_t key_len, int64_t delta,
               bool *ok);
int64_t ht_inc_with_hash(ht_table_t *t, uint64_t hash,
                          const void *key, size_t key_len, int64_t delta,
                          bool *ok);

// ============================================================================
// Lookup
// ============================================================================

const void *ht_find(const ht_table_t *t, const void *key, size_t key_len,
                    size_t *out_value_len);
const void *ht_find_with_hash(const ht_table_t *t, uint64_t hash,
                              const void *key, size_t key_len,
                              size_t *out_value_len);
/* Iterate entries matching the complete 64-bit hash. A successful mutation
 * of this table from the callback stops the current enumeration immediately;
 * destroying the table from its callback is forbidden. */
void ht_find_all(const ht_table_t *t, uint64_t hash,
                 ht_dup_callback cb, void *user_ctx);

/* Iterate all entries matching an exact key. The callback mutation rule for
 * ht_find_all applies to this and the _with_hash variant. */
void ht_find_key_all(const ht_table_t *t, const void *key, size_t key_len,
                     ht_dup_callback cb, void *user_ctx);
void ht_find_key_all_with_hash(const ht_table_t *t, uint64_t hash,
                               const void *key, size_t key_len,
                               ht_dup_callback cb, void *user_ctx);

// ht_find_kv: find first entry matching exact key AND value.
const void *ht_find_kv(const ht_table_t *t, const void *key, size_t key_len,
                       const void *value, size_t value_len,
                       size_t *out_value_len);
const void *ht_find_kv_with_hash(const ht_table_t *t, uint64_t hash,
                                 const void *key, size_t key_len,
                                 const void *value, size_t value_len,
                                 size_t *out_value_len);

// ============================================================================
// Deletion
// ============================================================================

// All remove functions free the table's internal copy of the removed entry's
// key+value storage.  The caller's key/value buffers (passed by pointer) are
// not freed — only the table's copy.

// ht_remove: remove ALL entries for key, return count removed.
size_t ht_remove(ht_table_t *t, const void *key, size_t key_len);
size_t ht_remove_with_hash(ht_table_t *t, uint64_t hash,
                            const void *key, size_t key_len);

// ht_remove_kv: remove ALL matching k,v pairs, return count removed.
size_t ht_remove_kv(ht_table_t *t, const void *key, size_t key_len,
                    const void *value, size_t value_len);
size_t ht_remove_kv_with_hash(ht_table_t *t, uint64_t hash,
                               const void *key, size_t key_len,
                               const void *value, size_t value_len);

// ht_remove_kv_one: remove one matching k,v pair, return true/false.
bool ht_remove_kv_one(ht_table_t *t, const void *key, size_t key_len,
                      const void *value, size_t value_len);
bool ht_remove_kv_one_with_hash(ht_table_t *t, uint64_t hash,
                                const void *key, size_t key_len,
                                const void *value, size_t value_len);

// ============================================================================
// Explicit Capacity Management
// ============================================================================

/* High-level automatic shrinking follows the configured main-directory load
 * factors and is credit-gated by qualifying main/overflow deletions since the
 * most recent directory rebuild. It never shrinks below 64 slots; a qualifying
 * removal that totally empties the table returns directly to that floor only
 * once deletion credit is exhausted. Until then, an empty table may retain
 * capacity: an eager reset could force large regrowth on every alternating
 * insert/remove pair. If spill records remain, shrinking stays credit-gated
 * as well. Automatic shrinking does not grow a table initially below 64;
 * ordinary insertion can still grow it. Invalid
 * shrink hysteresis and a zero minimum disable automatic shrinking. Hashes
 * whose lower 48 bits are 0 or 1 use independent spill storage and do not earn
 * shrink credit or trigger main-directory growth or shrinking. After a spill
 * removal reaches one-quarter occupancy, its external allocation contracts;
 * eight or fewer records return to the embedded spill reserve without a
 * directory rebuild. Explicit repacking rebuilds all table storage into the
 * smallest power-of-two directory whose total membership does not exceed the
 * requested target occupancy. Targets above max_load_factor are clamped;
 * nonpositive values and NaN fail. Empty tables return to four slots. Lower
 * targets reserve proportionally more room for nonempty tables. Automatic
 * maintenance rebuilds only the directory. Independently, a sparse external
 * entry array is index-compacted incrementally after reaching quarter
 * occupancy, then contracts by half without triggering a directory rebuild.
 * Progress is mutation-driven; callers needing immediate reclamation from a
 * quiescent table can use this explicit repack.
 * Explicit repacking is worst-case
 * O(old_capacity + size + new_capacity), independent of collision
 * distribution; callers choose when to pay that cost, while automatic growth
 * and credit-gated shrinking retain their amortized bounds. Rebuilds use
 * O(new_capacity) temporary planning storage. Failure leaves the table
 * unchanged. */
bool ht_repack(ht_table_t *t, double target_occupancy);

// ============================================================================
// Iteration
// ============================================================================

ht_iter_t ht_iter_begin(const ht_table_t *t);
bool ht_iter_next(ht_table_t *t, ht_iter_t *iter,
                  const void **out_key, size_t *out_key_len,
                  const void **out_value, size_t *out_value_len);

// ============================================================================
// Statistics
// ============================================================================

typedef struct {
    size_t  size;             /* Total live membership, including spill/overflow. */
    size_t  capacity;         /* Main-directory slots only. */
    size_t  tombstone_cnt;    /* Tombstones in the main directory. */
    double  load_factor;      /* Live main-directory slots / capacity. */
    double  tombstone_ratio;  /* Tombstones / (live main slots + tombstones). */
} ht_stats_t;

void ht_stats(const ht_table_t *t, ht_stats_t *out_stats);
/* Current table-owned requested bytes, including the directory, entry
 * records, and live key/value buffers. Excludes allocator metadata and
 * temporary overlap during a mutation. O(entry_count). */
size_t ht_table_resident_bytes(const ht_table_t *t);
/* Dump at most one main-directory lap beginning at hash's 48-bit ideal slot,
 * followed by every spill and overflow entry. */
void ht_dump(const ht_table_t *t, uint64_t hash, size_t count);
size_t ht_size(const ht_table_t *t);

void ht_bare_stats(const ht_bare_t *t, ht_stats_t *out_stats);
const char *ht_bare_check_invariants(const ht_bare_t *t);
void ht_bare_dump(const ht_bare_t *t, uint64_t hash, size_t count);

// Returns NULL only after a complete successful check. Otherwise returns a
// static diagnostic; allocation failure reports that validation was unavailable,
// not that the table is invalid.
// Invariants checked:
//   1. probe_dist == ((pos - ideal + capacity) % capacity) for every live entry
//   2. every live record is reachable under tomb-aware lookup termination
//   3. lane/hash/value constraints and stored counts are consistent
//   4. high-level live and free entry records are referenced exactly once
const char *ht_check_invariants(const ht_table_t *t);

#ifdef __cplusplus
}
#endif

#endif // DRAUGR_HT_H
