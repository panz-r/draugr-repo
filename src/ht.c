/**
 * Draugr Hash Table — Layered Implementation
 *
 * Two layers:
 *   1. Bare table (ht_bare_t): uint64_t hash → uint32_t val
 *      Robin-Hood linear probing + Graveyard tombstones + Zombie rebuild.
 *      No key/value storage, no hash function. Caller provides hash.
 *
 *   2. High-level table (ht_table_t): key → value
 *      Wraps ht_bare_t, adds hash function, key comparison, arena storage.
 *      Public ht_* operations manage the embedded bare directory.
 *
 * SoA probe layout (both layers):
 *   hash_pd[i] — uint64_t: lower 48 bits = hash, upper 16 bits = encoded distance
 *      UINT16_MAX escapes to the exact distance derived from hash and slot;
 *      it is not a displacement limit.
 *   vals[i]    — uint32_t: live value, or low 32 bits of a tombstone's home
 *
 * Sentinels:
 *   hash_pd lower 48 bits == 0  →  unoccupied
 *   hash_pd lower 48 bits == 1  →  tombstone
 *   hash_pd lower 48 bits >= 2  →  live entry
 *
 * Hash values 0 and 1 (lower 48 bits) are reserved.  Entries whose hash
 * falls in this range go to a dynamically sized "spill lane" instead of the
 * main table. Unlike the overflow stash, this lane has no fixed small cap.
 */

#include "draugr/ht_internal.h"
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#ifdef DRAUGR_HT_WORK_COUNTERS
static ht_work_counters_t ht_work;
void ht_work_reset(void) { memset(&ht_work, 0, sizeof(ht_work)); }
ht_work_counters_t ht_work_read(void) { return ht_work; }
#define HT_WORK(field, amount) (ht_work.field += (amount))
#else
#define HT_WORK(field, amount) ((void)0)
#endif

// ============================================================================
// Constants
// ============================================================================

static const ht_config_t default_cfg = {
    .initial_capacity = 64,
    .max_load_factor = 0.75,
    .min_load_factor = 0.20,
    .max_probe_dist = 255,
};

static bool ht_rebuild(ht_table_t *t, size_t new_capacity);
static bool ht_rebuild_directory(ht_table_t *t, size_t new_capacity,
                                 bool seed_tombs);
static bool ht_maybe_shrink(ht_table_t *t, bool directory_mutated);
static bool ht_finish_delete(ht_table_t *t, size_t removed,
                             bool directory_lane, size_t main_tomb);
static bool ht_maybe_shrink_spill(ht_table_t *t);
static bool ht_reset_empty_directory(ht_table_t *t);
static bool bare_maybe_shrink_spill(ht_bare_t *t);
static bool bare_reset_empty_directory(ht_bare_t *t);

enum { HT_ENTRY_COMPACT_WORK = 8 };

#define INS_UPSERT 0
#define INS_ALWAYS 1
#define INS_UNIQUE 2

static bool checked_add_size(size_t a, size_t b, size_t *out) {
    if (a > SIZE_MAX - b) return false;
    *out = a + b;
    return true;
}

static bool checked_mul_size(size_t a, size_t b, size_t *out) {
    if (a != 0 && b > SIZE_MAX / a) return false;
    *out = a * b;
    return true;
}

static bool checked_align_size(size_t value, size_t alignment, size_t *out) {
    if (alignment == 0 || (alignment & (alignment - 1)) != 0 ||
        value > SIZE_MAX - (alignment - 1))
        return false;
    *out = (value + alignment - 1) & ~(alignment - 1);
    return true;
}

/* Arena allocations have no implicit alignment contract. Every allocation
 * used for typed hash-table storage requests its alignment explicitly. */
static void *ht_owned_calloc(void *allocator, size_t count, size_t size,
                             size_t alignment) {
    size_t total;
    if (!checked_mul_size(count, size, &total) || total == 0) return NULL;
#ifndef DRAUGR_USE_MALLOC
    if (allocator) {
        void *ptr = arena_alloc_aligned(allocator, total, alignment);
        if (ptr) memset(ptr, 0, total);
        return ptr;
    }
#else
    (void)allocator;
    (void)alignment;
#endif
    return calloc(count, size);
}

/* Preflight scratch without linear clearing before other required allocations
 * succeed. Arena storage still needs explicitly requested typed alignment. */
static uint32_t *bare_alloc_build_plan(void *allocator, size_t capacity) {
    size_t bytes;
    if (!checked_mul_size(capacity, sizeof(uint32_t), &bytes) || !bytes)
        return NULL;
#ifndef DRAUGR_USE_MALLOC
    if (allocator)
        return arena_alloc_aligned(allocator, bytes, _Alignof(uint32_t));
#else
    (void)allocator;
#endif
    return malloc(bytes);
}

static void ht_owned_free(void *allocator, void *ptr) {
    if (!ptr) return;
#ifndef DRAUGR_USE_MALLOC
    if (allocator) {
        arena_free_aligned(allocator, ptr);
        return;
    }
#else
    (void)allocator;
#endif
    free(ptr);
}

/* Hash/equality callbacks borrow table-owned key storage while scans retain
 * entry indices.  Re-entering their own table can invalidate that storage or
 * those indices through a rebuild, so diagnose the documented contract in
 * debug builds.  The flag is one table-level byte and is absent from release
 * execution paths. */
#ifndef NDEBUG
static inline void ht_assert_not_callback_reentry(const ht_table_t *t) {
    assert(!t || !t->callback_active);
}

static uint64_t ht_call_hash(ht_table_t *t, const void *key, size_t key_len) {
    assert(t && t->hash_fn && !t->callback_active);
    t->callback_active = true;
    uint64_t hash = t->hash_fn(key, key_len, t->user_ctx);
    t->callback_active = false;
    return hash;
}

static bool ht_call_eq(const ht_table_t *table,
                       const void *key_a, size_t len_a,
                       const void *key_b, size_t len_b) {
    ht_table_t *t = (ht_table_t *)table;
    assert(t && t->eq_fn && !t->callback_active);
    t->callback_active = true;
    bool equal = t->eq_fn(key_a, len_a, key_b, len_b, t->user_ctx);
    t->callback_active = false;
    return equal;
}
#else
#define ht_assert_not_callback_reentry(t) ((void)(t))

static inline uint64_t ht_call_hash(ht_table_t *t,
                                    const void *key, size_t key_len) {
    return t->hash_fn(key, key_len, t->user_ctx);
}

static inline bool ht_call_eq(const ht_table_t *t,
                              const void *key_a, size_t len_a,
                              const void *key_b, size_t len_b) {
    return t->eq_fn(key_a, len_a, key_b, len_b, t->user_ctx);
}
#endif

static bool bare_capacity_supported(size_t capacity) {
    return capacity >= 4 && capacity <= (size_t)HT_BARE_MAX_CAPACITY &&
        (capacity & (capacity - 1)) == 0;
}

static uint32_t bare_normalize_max_probe_dist(size_t max_probe_dist) {
    size_t maximum_useful = (size_t)HT_BARE_MAX_CAPACITY - 1;
    return (uint32_t)(max_probe_dist > maximum_useful
        ? maximum_useful : max_probe_dist);
}

static size_t bare_main_block_size(size_t capacity) {
    size_t elem = sizeof(uint64_t) + sizeof(uint32_t);
    if (!bare_capacity_supported(capacity) || capacity > SIZE_MAX / elem)
        return 0;
    return capacity * elem;
}

static void bare_main_block_init(ht_bare_t *b, uint8_t *block, size_t capacity) {
    assert(bare_capacity_supported(capacity));
    b->hash_pd = (uint64_t *)block;
    b->vals = (uint32_t *)(block + capacity * sizeof(uint64_t));
    b->capacity = (uint32_t)capacity;
}

static uint8_t *bare_alloc_main_block(void *allocator, size_t capacity) {
    size_t sz = bare_main_block_size(capacity);
    if (sz == 0) return NULL;
    uint8_t *block = ht_owned_calloc(allocator, 1, sz, _Alignof(uint64_t));
    if (!block) return NULL;
    /* Charge initialization even if a later builder allocation fails. */
    HT_WORK(rebuild_visits, capacity);
    memset(block + capacity * sizeof(uint64_t), 0xFF, capacity * sizeof(uint32_t));
    return block;
}

/* Reserve both allocations before initializing either. Scratch-first regressed
 * bare growth 13-28% at capacity 16384; retaining directory-first order avoided
 * it. Neither required allocation failure may pay linear initialization.
 * Keep this allocation-only path cold: inlining also regressed LTO churn. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline, cold))
#endif
static uint8_t *bare_preflight_main_block(void *allocator, size_t capacity,
                                         uint32_t **plan) {
    size_t bytes = bare_main_block_size(capacity);
    if (!bytes) return NULL;
    uint8_t *block;
#ifndef DRAUGR_USE_MALLOC
    if (allocator)
        block = arena_alloc_aligned(allocator, bytes, _Alignof(uint64_t));
    else
#endif
        block = malloc(bytes);
    if (!block) return NULL;
    *plan = bare_alloc_build_plan(allocator, capacity);
    if (!*plan) {
        ht_owned_free(allocator, block);
        return NULL;
    }
    memset(block, 0, capacity * sizeof(uint64_t));
    memset(block + capacity * sizeof(uint64_t), 0xff,
           capacity * sizeof(uint32_t));
    HT_WORK(rebuild_visits, capacity);
    return block;
}

static void entry_free_list_push(ht_table_t *t, uint32_t *head,
                                 uint32_t *tail, uint32_t eidx) {
    t->entries[eidx].val_len = *head;
    *head = eidx;
    if (*tail == VAL_NONE) *tail = eidx;
}

static uint32_t entry_free_list_pop(ht_table_t *t, uint32_t *head,
                                    uint32_t *tail) {
    uint32_t eidx = *head;
    if (eidx == VAL_NONE) return VAL_NONE;
    *head = t->entries[eidx].val_len;
    if (*head == VAL_NONE) *tail = VAL_NONE;
    return eidx;
}

static void ht_entry_compact_push_free(ht_table_t *t, uint32_t eidx) {
    struct ht_entry_compact_state *state = t->entry_compact;
    if (!state) {
        t->entries[eidx].val_len = t->entry_free_head;
        t->entry_free_head = eidx;
        return;
    }
    if (eidx < state->target_cap)
        entry_free_list_push(t, &state->low_free_head,
                             &state->low_free_tail, eidx);
    else
        entry_free_list_push(t, &state->high_free_head,
                             &state->high_free_tail, eidx);
}

static bool ht_entry_compact_partition_one(ht_table_t *t) {
    struct ht_entry_compact_state *state = t->entry_compact;
    if (!state || t->entry_free_head == VAL_NONE) return false;
    uint32_t eidx = t->entry_free_head;
    t->entry_free_head = t->entries[eidx].val_len;
    ht_entry_compact_push_free(t, eidx);
    return true;
}

static void ht_entry_compact_cancel(ht_table_t *t) {
    struct ht_entry_compact_state *state = t->entry_compact;
    if (!state) return;
    uint32_t head = t->entry_free_head;
    if (state->high_free_head != VAL_NONE) {
        t->entries[state->high_free_tail].val_len = head;
        head = state->high_free_head;
    }
    if (state->low_free_head != VAL_NONE) {
        t->entries[state->low_free_tail].val_len = head;
        head = state->low_free_head;
    }
    t->entry_free_head = head;
    free(state);
    t->entry_compact = NULL;
}

/* Bare storage is the first ht_table_t member. Resizing temporaries are copies,
 * not owners, so only ordinary embedded-table operations may use this hook. */
static void ht_entry_compact_normalize(ht_bare_t *bare, uint32_t *value) {
    if (bare_is_standalone(bare) || bare_is_resizing(bare) ||
        *value == VAL_NONE)
        return;
    ht_table_t *t = (ht_table_t *)bare;
    struct ht_entry_compact_state *state = t->entry_compact;
    if (!state || *value < state->target_cap) return;

    uint32_t low = entry_free_list_pop(t, &state->low_free_head,
                                       &state->low_free_tail);
    if (low == VAL_NONE) {
        state->rewind = true;
        return;
    }
    uint32_t high = *value;
    if (high >= t->entry_count || !t->entries[high].kv_ptr) {
        entry_free_list_push(t, &state->low_free_head,
                             &state->low_free_tail, low);
        state->rewind = true;
        return;
    }
    t->entries[low] = t->entries[high];
    HT_WORK(metadata_moves, 1);
    memset(&t->entries[high], 0, sizeof(t->entries[high]));
    HT_WORK(metadata_initializations, 1);
    entry_free_list_push(t, &state->high_free_head,
                         &state->high_free_tail, high);
    *value = low;
}

// ============================================================================
// Bare Internal: Compute X
// ============================================================================

static size_t bare_main_live_count(const ht_bare_t *t) {
    return (size_t)t->size - t->spill_len - t->overflow_len;
}

static size_t bare_nonspill_count(const ht_bare_t *t) {
    return (size_t)t->size - t->spill_len;
}

double bare_compute_current_occupancy(const ht_bare_t *t) {
    double lf = (double)bare_main_live_count(t) / (double)t->capacity;
    if (lf >= 1.0) return (double)t->capacity;
    if (lf < 0.01) return 1.0;
    return 1.0 / (1.0 - lf);
}

// ============================================================================
// Bare Internal: Spill Lane
// ============================================================================

bool bare_spill_grow(ht_bare_t *t) {
    uint32_t old_cap = t->spill_cap;
    if (old_cap == UINT32_MAX) return false;
    uint32_t new_cap = old_cap > UINT32_MAX / 2
        ? UINT32_MAX : old_cap ? old_cap * 2 : SPILL_INITIAL;

    const size_t entry_bytes = sizeof(uint64_t) + sizeof(uint32_t);
    if (new_cap > SIZE_MAX / entry_bytes)
        return false;
    size_t new_size = new_cap * entry_bytes;
    uint8_t *new_block = ht_owned_calloc(t->allocator, 1, new_size,
                                         _Alignof(uint64_t));
    if (!new_block) return false;

  /* ht_owned_calloc already zeroes hashes. Removing the explicit hash clears
   * sped spill growth 7-9%, but regressed sparse-collision churn 2-3% with LTO;
   * retain them until that code-generation trade-off can be avoided. */
  if (old_cap > 0) {
    HT_WORK(spill_copies, old_cap);
    uint64_t *old_hash_pd = (uint64_t*)t->spill_block;
    uint32_t *old_vals = (uint32_t*)(t->spill_block + old_cap * sizeof(uint64_t));

    memcpy(new_block, old_hash_pd, old_cap * sizeof(uint64_t));
    memset(new_block + old_cap * sizeof(uint64_t), 0, (new_cap - old_cap) * sizeof(uint64_t));

    uint32_t *new_vals = (uint32_t*)(new_block + new_cap * sizeof(uint64_t));
    memcpy(new_vals, old_vals, old_cap * sizeof(uint32_t));
    memset(new_vals + old_cap, 0xFF, (new_cap - old_cap) * sizeof(uint32_t));

    if (!bare_spill_is_in_block(t))
      ht_owned_free(t->allocator, t->spill_block);
  } else {
        memset(new_block, 0, new_cap * sizeof(uint64_t));
        memset(new_block + new_cap * sizeof(uint64_t), 0xFF, new_cap * sizeof(uint32_t));
    }

    t->spill_block = new_block;
    t->spill_cap = new_cap;
    bare_set_spill_in_block(t, false);
    return true;
}

bool bare_spill_insert(ht_bare_t *t, uint64_t h48, uint32_t val) {
    if (t->size == UINT32_MAX) return false;
    if (t->spill_len >= t->spill_cap) {
        if (!bare_spill_grow(t)) return false;
    }
    ht_entry_compact_normalize(t, &val);
    bare_spill_hash_pd(t)[t->spill_len] = hpd_pack(h48, 0);
    bare_spill_vals(t)[t->spill_len] = val;
    t->spill_len++;
    t->size++;
    return true;
}

bool bare_spill_find(const ht_bare_t *t, uint64_t h48, uint32_t *out_val) {
    for (size_t i = 0; i < t->spill_len; i++) {
        HT_WORK(probes, 1);
        if (hpd_hash(bare_spill_hash_pd_const(t)[i]) == h48) {
            if (out_val) *out_val = bare_spill_vals_const(t)[i];
            return true;
        }
    }
    return false;
}

void bare_spill_find_all(const ht_bare_t *t, uint64_t h48,
                         ht_bare_callback cb, void *user_ctx) {
    uint64_t epoch = t->mutation_epoch;
    for (size_t i = 0; i < t->spill_len; i++) {
        HT_WORK(probes, 1);
        if (hpd_hash(bare_spill_hash_pd_const(t)[i]) == h48) {
            if (!cb(bare_spill_vals_const(t)[i], user_ctx) ||
                t->mutation_epoch != epoch)
                return;
        }
    }
}

size_t bare_spill_remove(ht_bare_t *t, uint64_t h48) {
    size_t write = 0;
    size_t old_len = t->spill_len;
    for (size_t read = 0; read < old_len; ++read) {
        HT_WORK(probes, 1);
        if (hpd_hash(bare_spill_hash_pd(t)[read]) == h48) continue;
        if (write != read) {
            HT_WORK(spill_moves, 1);
            bare_spill_hash_pd(t)[write] = bare_spill_hash_pd(t)[read];
            uint32_t value = bare_spill_vals(t)[read];
            ht_entry_compact_normalize(t, &value);
            bare_spill_vals(t)[write] = value;
        }
        ++write;
    }
    size_t removed = old_len - write;
    t->spill_len = write;
    t->size -= removed;
    for (; write < old_len; ++write) {
        bare_spill_hash_pd(t)[write] = HASH_EMPTY;
        bare_spill_vals(t)[write] = VAL_NONE;
    }
    return removed;
}

/* Packed lanes have no stable order. Moving only the tail keeps removal
 * relocation O(1); shifting a suffix makes draining equal hashes quadratic.
 * Normalize before the caller recycles the victim's metadata index. */
static void bare_spill_erase_at(ht_bare_t *t, size_t index) {
    size_t last = --t->spill_len;
    if (index != last) {
        HT_WORK(spill_moves, 1);
        bare_spill_hash_pd(t)[index] = bare_spill_hash_pd(t)[last];
        uint32_t value = bare_spill_vals(t)[last];
        ht_entry_compact_normalize(t, &value);
        bare_spill_vals(t)[index] = value;
    }
    bare_spill_hash_pd(t)[last] = HASH_EMPTY;
    bare_spill_vals(t)[last] = VAL_NONE;
    --t->size;
}

bool bare_spill_remove_val(ht_bare_t *t, uint64_t h48, uint32_t val) {
    for (size_t i = 0; i < t->spill_len; i++) {
        HT_WORK(probes, 1);
        if (hpd_hash(bare_spill_hash_pd(t)[i]) == h48 &&
            bare_spill_vals(t)[i] == val) {
            bare_spill_erase_at(t, i);
            return true;
        }
    }
    return false;
}

/* Spill growth doubles capacity. Contract only after the live entries fall
 * to one quarter, then target at least twice the live length (with an
 * eight-entry floor). Above the floor, the gap to the next grow supplies the
 * amortized credit for copying the dynamically sized spill lane. */
static uint32_t bare_spill_shrink_target(const ht_bare_t *t) {
    if (t->spill_cap <= SPILL_INITIAL ||
        t->spill_len > t->spill_cap / 4)
        return t->spill_cap;

    size_t needed = (size_t)t->spill_len * 2;
    if (needed < SPILL_INITIAL) needed = SPILL_INITIAL;
    size_t target = next_pow2(needed);
    if (target < needed || target > UINT32_MAX || target >= t->spill_cap)
        return t->spill_cap;
    return (uint32_t)target;
}

/* Build the replacement first so a failed allocation leaves the logical
 * removal and old storage fully usable. */
static bool bare_repack_spill_external(ht_bare_t *t, uint32_t target) {
    assert(!bare_spill_is_in_block(t));
    assert(target >= t->spill_len);
    uint8_t *block = ht_owned_calloc(t->allocator, target,
                                     sizeof(uint64_t) + sizeof(uint32_t),
                                     _Alignof(uint64_t));
    if (!block) return false;

    uint32_t *values = (uint32_t *)(block +
        (size_t)target * sizeof(uint64_t));
    memset(values, 0xff, (size_t)target * sizeof(*values));
    memcpy(block, bare_spill_hash_pd(t),
           (size_t)t->spill_len * sizeof(uint64_t));
    HT_WORK(spill_copies, t->spill_len);
    memcpy(values, bare_spill_vals(t),
           (size_t)t->spill_len * sizeof(*values));

    ht_owned_free(t->allocator, t->spill_block);
    t->spill_block = block;
    t->spill_cap = target;
    return true;
}

static bool bare_maybe_shrink_spill(ht_bare_t *t) {
    if (!bare_is_standalone(t) || bare_spill_is_in_block(t)) return false;
    uint32_t target = bare_spill_shrink_target(t);
    return target == t->spill_cap ? false :
        bare_repack_spill_external(t, target);
}

// ============================================================================
// Bare Internal: Robin-Hood Insert (always-add)
// ============================================================================

static inline uint64_t *overflow_hash_pd(ht_bare_t *t) {
    return (uint64_t *)t->overflow_block;
}

static inline uint32_t *overflow_vals(ht_bare_t *t) {
    return (uint32_t *)(t->overflow_block +
        HT_OVERFLOW_STASH_CAP * sizeof(uint64_t));
}

static inline const uint64_t *overflow_hash_pd_const(const ht_bare_t *t) {
    return (const uint64_t *)t->overflow_block;
}

static inline const uint32_t *overflow_vals_const(const ht_bare_t *t) {
    return (const uint32_t *)(t->overflow_block +
        HT_OVERFLOW_STASH_CAP * sizeof(uint64_t));
}

static void overflow_stash_release(ht_bare_t *t) {
    ht_owned_free(t->allocator, t->overflow_block);
    t->overflow_block = NULL;
    t->overflow_len = 0;
}

static bool overflow_stash_reserve(ht_bare_t *t) {
    if (t->overflow_block) return true;
    uint8_t *block = ht_owned_calloc(t->allocator, HT_OVERFLOW_STASH_CAP,
                                     sizeof(uint64_t) + sizeof(uint32_t),
                                     _Alignof(uint64_t));
    if (!block) return false;
    t->overflow_block = block;
    memset(overflow_vals(t), 0xff,
           HT_OVERFLOW_STASH_CAP * sizeof(uint32_t));
    return true;
}

static bool overflow_stash_insert(ht_bare_t *t, uint64_t h48, uint32_t val) {
    if (t->size == UINT32_MAX ||
        t->overflow_len >= HT_OVERFLOW_STASH_CAP ||
        !overflow_stash_reserve(t))
        return false;
    ht_entry_compact_normalize(t, &val);
    overflow_hash_pd(t)[t->overflow_len] = hpd_pack(h48, 0);
    overflow_vals(t)[t->overflow_len] = val;
    t->overflow_len++;
    t->size++;
    return true;
}

static bool overflow_stash_remove_val(ht_bare_t *t, uint64_t h48,
                                      uint32_t val) {
    for (size_t i = 0; i < t->overflow_len; i++) {
        HT_WORK(probes, 1);
        if (hpd_hash(overflow_hash_pd(t)[i]) != h48 ||
            overflow_vals(t)[i] != val)
            continue;
        t->overflow_len--;
        if (i != t->overflow_len) {
            overflow_hash_pd(t)[i] = overflow_hash_pd(t)[t->overflow_len];
            uint32_t value = overflow_vals(t)[t->overflow_len];
            ht_entry_compact_normalize(t, &value);
            overflow_vals(t)[i] = value;
        }
        t->size--;
        if (t->overflow_len == 0) overflow_stash_release(t);
        return true;
    }
    return false;
}

static size_t overflow_stash_remove(ht_bare_t *t, uint64_t h48) {
    size_t w = 0;
    for (size_t i = 0; i < t->overflow_len; i++) {
        HT_WORK(probes, 1);
        if (hpd_hash(overflow_hash_pd(t)[i]) == h48) {
            t->size--;
            continue;
        }
        if (i != w) {
            overflow_hash_pd(t)[w] = overflow_hash_pd(t)[i];
            uint32_t value = overflow_vals(t)[i];
            ht_entry_compact_normalize(t, &value);
            overflow_vals(t)[w] = value;
        }
        w++;
    }
    size_t removed = t->overflow_len - w;
    t->overflow_len = w;
    if (t->overflow_len == 0) overflow_stash_release(t);
    return removed;
}

static bool bare_rebuild(ht_bare_t *t, double target_occupancy,
                         bool seed_tombs);
static bool bare_rebuild_directory(ht_bare_t *t, size_t capacity,
                                   bool seed_tombs);

/* Only call after an existing growth/saturation trigger. Overflow does not
 * trigger growth, but a rebuild may repatriate every overflow entry if its
 * optional stash allocation fails. Reserve for those entries and the pending
 * insertion at the configured load, not just below physical saturation. */
static bool bare_insert_rebuild_capacity(const ht_bare_t *t,
                                         size_t *capacity) {
    size_t entries = bare_nonspill_count(t);
    if (entries > SIZE_MAX - 2) return false;
    size_t required = entries + 2;
    if (required < t->capacity) required = t->capacity;
    size_t rounded = next_pow2(required);
    if (rounded < required || (rounded & (rounded - 1)) != 0 ||
        !bare_capacity_supported(rounded) || bare_main_block_size(rounded) == 0)
        return false;
    /* Choose one final target before allocating; intermediate rebuilds would
     * waste linear work at low loads. Existing shrink credits are unchanged. */
    while ((double)(entries + 1) / (double)rounded > t->max_load_factor) {
        if (rounded > (size_t)HT_BARE_MAX_CAPACITY / 2) return false;
        rounded *= 2;
    }
    if (bare_main_block_size(rounded) == 0) return false;
    *capacity = rounded;
    return true;
}

/* Explicit repacking reports main-directory capacity but sizes it against
 * total membership. Spill-heavy tables can therefore request more reported
 * capacity even though their spill records remain outside the directory. */
static bool bare_repack_capacity(const ht_bare_t *t, double requested_target,
                                 size_t *out_capacity) {
    if (!(requested_target > 0.0) || !(t->max_load_factor > 0.0)) return false;
    double target = requested_target > t->max_load_factor
        ? t->max_load_factor : requested_target;
    size_t capacity = 4;
    while ((double)t->size / (double)capacity > target) {
        if (capacity > (size_t)HT_BARE_MAX_CAPACITY / 2) return false;
        capacity *= 2;
    }
    if (!bare_capacity_supported(capacity) ||
        bare_main_block_size(capacity) == 0)
        return false;
    *out_capacity = capacity;
    return true;
}

/* A capacity-proportional number of directory deletions pays for a rebuild
 * and one possible regrowth, even when max_load_factor is very small.  A
 * load-scaled budget could be just one deletion at capacity 1 / max_load. */
static uint32_t bare_shrink_budget(size_t capacity) {
    return (uint32_t)(capacity / 4);
}

static void bare_reset_shrink_countdown(ht_bare_t *t) {
    /* An automatic rebuild scans O(capacity) slots.  Requiring Omega(capacity)
     * qualifying deletions after every rebuild supplies its amortized credit;
     * resetting this counter is therefore part of the complexity invariant. */
    t->shrink_countdown = bare_shrink_budget(t->capacity);
}

static void bare_debit_shrink_countdown(ht_bare_t *t, size_t removed) {
    if (removed >= t->shrink_countdown) t->shrink_countdown = 0;
    else t->shrink_countdown -= (uint32_t)removed;
}

/* Reserve an actual empty slot before swapping any live entries. A tombstone
 * is not necessarily usable by this key: its logical home may precede ours. */
static bool bare_prepare_insert(ht_bare_t *t) {
    size_t main_live = bare_main_live_count(t);
    if (main_live + t->tombstone_cnt < t->capacity) return true;

    /* A full physical directory can contain mostly retired primitives.  Give
     * one ordinary logical maintenance interval a chance to recover an empty
     * slot before paying for a directory rebuild.  This neither allocates nor
     * recurses into rebuilding. */
    if (!bare_is_resizing(t)) {
        bare_zombie_step(t);
        ++t->mutation_epoch;
        main_live = bare_main_live_count(t);
        if (main_live + t->tombstone_cnt < t->capacity) return true;
    }

    if (bare_is_resizing(t) || !bare_is_standalone(t)) return false;
    /* Seed primitives to restore the Graveyard/Zombie distribution, while
     * leaving Omega(C/x) empty slots. Only O(1) new
     * occupied slots arise per mutation, paying O(x) amortized for this O(C)
     * saturation fallback; it is not charged to shrink_countdown. */
    size_t capacity;
    if (!bare_insert_rebuild_capacity(t, &capacity)) return false;
    return bare_rebuild_directory(t, capacity, true);
}

static bool bare_rh_insert_core(ht_bare_t *t, uint64_t hash, uint32_t value,
                                bool use_stash) {
    if (t->size == UINT32_MAX) return false;
    if (!bare_prepare_insert(t)) return false;
    size_t mask = t->capacity - 1;
    size_t slot = hash & mask;
    size_t distance = 0;
    for (size_t steps = 0; steps < t->capacity; ++steps) {
        HT_WORK(probes, 1);
        /* max_probe_dist is only a soft placement hint for the fixed stash.
         * Stash exhaustion falls back to the main lane, and lookup correctness
         * must never assume that all main entries obey this threshold. */
        if (use_stash && t->max_probe_dist &&
            distance > t->max_probe_dist) {
            if (overflow_stash_insert(t, hash, value)) return true;
            /* Continue from this position with the displaced entry. Neither
             * stash exhaustion nor a long run requires another allocation. */
            use_stash = false;
        }
        uint64_t word = t->hash_pd[slot];
        if (hpd_empty(word) ||
            (hpd_tomb(word) &&
             distance >= ((slot - bare_tomb_home(t, slot)) & mask))) {
            if (hpd_tomb(word)) --t->tombstone_cnt;
            ht_entry_compact_normalize(t, &value);
            bare_replace_slot(t, slot, hpd_pack(hash, distance), value);
            ++t->size;
            return true;
        }
        if (hpd_live(word) &&
            hpd_distance(word, slot, t->capacity) < distance) {
            uint32_t displaced = t->vals[slot];
            ht_entry_compact_normalize(t, &value);
            bare_replace_slot(t, slot, hpd_pack(hash, distance), value);
            hash = hpd_hash(word);
            distance = hpd_distance(word, slot, t->capacity);
            value = displaced;
        }
        slot = (slot + 1) & mask;
        ++distance;
    }
    /* Unreachable for a valid table after bare_prepare_insert. */
    return false;
}

bool bare_rh_insert_bounded(ht_bare_t *t, uint64_t hash, uint32_t value) {
    return bare_rh_insert_core(t, hash, value, true);
}

// ============================================================================
// Bare Internal: Zombie Step
// ============================================================================

static size_t bare_primitive_spacing(const ht_bare_t *t) {
    /* Freeze x at the configured maximum load between rebuilds. Rebuild
     * sizing includes overflow even if its optional stash allocation fails,
     * preserving this load ceiling and the c_p*x (c_p=3) primitive spacing
     * used by the Graveyard/Zombie expected O(x) analysis. */
    double load = t->max_load_factor;
    if (!(load > 0.0 && load < 1.0)) load = 0.75;
    double spacing = ceil(C_P_DEFAULT / (1.0 - load));
    if (!(spacing >= 1.0)) return 1;
    if (spacing >= (double)t->capacity) return t->capacity;
    size_t result = (size_t)spacing;
    return result == 0 ? 1 : result;
}

static void bare_empty_slot(ht_bare_t *t, size_t slot) {
    HT_WORK(zombie_writes, 1);
    bare_replace_slot(t, slot, HASH_EMPTY, VAL_NONE);
}

/* Insert a logical primitive, not a tombstone at an arbitrary physical slot.
 * A displaced live entry stays in the main table; this maintenance operation
 * never changes size, payload ownership, or the overflow lane. */
static void bare_insert_primitive(ht_bare_t *t, size_t home) {
#if defined(DRAUGR_HT_WORK_COUNTERS) && !defined(NDEBUG)
    uint64_t probes_before = ht_work.primitive_probes;
#endif
    size_t used = t->size - t->spill_len - t->overflow_len + t->tombstone_cnt;
    if (used >= t->capacity - 1) return; /* Keep insertion's empty-slot reserve. */
    size_t mask = t->capacity - 1;
    size_t slot = home;
    size_t distance = 0;
    uint64_t hash = home;
    uint32_t value = 0;
    bool primitive = true;
    for (size_t steps = 0; steps < t->capacity; ++steps) {
        HT_WORK(primitive_probes, 1);
#if defined(DRAUGR_HT_WORK_COUNTERS) && !defined(NDEBUG)
        assert(ht_work.primitive_probes - probes_before <= t->capacity);
#endif
        uint64_t word = t->hash_pd[slot];
        if (hpd_empty(word) ||
            (hpd_tomb(word) &&
             distance >= ((slot - bare_tomb_home(t, slot)) & mask))) {
            if (hpd_tomb(word)) --t->tombstone_cnt;
            if (primitive) {
                bare_set_tomb(t, slot, home);
                ++t->tombstone_cnt;
            } else {
                ht_entry_compact_normalize(t, &value);
                bare_replace_slot(t, slot, hpd_pack(hash, distance), value);
            }
            return;
        }
        if (hpd_live(word) && hpd_distance(word, slot, t->capacity) < distance) {
            uint32_t old_value = t->vals[slot];
            if (primitive) {
                bare_set_tomb(t, slot, home);
                ++t->tombstone_cnt;
                primitive = false;
            } else {
                ht_entry_compact_normalize(t, &value);
                bare_replace_slot(t, slot, hpd_pack(hash, distance), value);
            }
            hash = hpd_hash(word);
            value = old_value;
            distance = hpd_distance(word, slot, t->capacity);
        }
        slot = (slot + 1) & mask;
        ++distance;
    }
}

typedef struct {
    size_t read;
    size_t write;
} bare_zombie_scan_result_t;

/* This loop has the scalar scan's state transition. Only a clean run with no
 * pending writes may advance four empties together; the next logical-boundary
 * record is still examined. Keep it out of the dense scan's hot loop. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((always_inline))
#endif
static inline bare_zombie_scan_result_t bare_zombie_scan_sparse(
        ht_bare_t *t, size_t start, size_t span, size_t read, size_t limit) {
    size_t mask = t->capacity - 1;
    size_t write = read;
    for (; read < limit; ++read) {
        HT_WORK(zombie_process, 1);
        size_t slot = (start + read) & mask;
        uint64_t word = t->hash_pd[slot];
        if (hpd_empty(word)) {
            if (write == read && read + 4 <= span &&
                (HT_WORK(zombie_lookahead, 3),
                 ((t->hash_pd[slot + 1] | t->hash_pd[slot + 2] |
                   t->hash_pd[slot + 3]) & HASH_MASK) == 0)) {
                HT_WORK(zombie_process, 3);
                read += 3;
                write = read + 1;
                continue;
            }
            while (write < read) bare_empty_slot(t, (start + write++) & mask);
            write = read + 1;
            if (read >= span) break;
            continue;
        }
        size_t distance = hpd_tomb(word)
            ? (slot - bare_tomb_home(t, slot)) & mask
            : hpd_distance(word, slot, t->capacity);
        size_t relative_home = read - distance;
        if (relative_home >= span) break;
        if (hpd_tomb(word)) {
            --t->tombstone_cnt;
            continue;
        }
        while (write < relative_home)
            bare_empty_slot(t, (start + write++) & mask);
        size_t target = (start + write) & mask;
        uint32_t value = t->vals[slot];
        ht_entry_compact_normalize(t, &value);
        bare_replace_slot(t, target,
                          hpd_pack(hpd_hash(word), write - relative_home),
                          value);
        HT_WORK(zombie_writes, 1);
        ++write;
    }
    return (bare_zombie_scan_result_t){read, write};
}

void bare_zombie_step(ht_bare_t *t) {
    if (bare_is_resizing(t) || !t->capacity) return;
#if defined(DRAUGR_HT_WORK_COUNTERS) && !defined(NDEBUG)
    ht_work_counters_t before = ht_work;
#endif
    HT_WORK(zombie_steps, 1);
    size_t spacing = bare_primitive_spacing(t);
    /* Rebuild one logical c_b*x interval, with c_b/c_p=2.  Physical work may
     * cross that boundary to find an ordered run or its pushing tombstones;
     * imposing a slot-scan cap there could make live records unreachable.  The
     * paper bounds interval work plus pushing tombstones in expectation. */
    const size_t span_factor = C_B_DEFAULT / C_P_DEFAULT;
    size_t span = spacing > t->capacity / span_factor
        ? t->capacity : spacing * span_factor;
    size_t start = t->zombie_cursor;
    if (span > t->capacity - start) span = t->capacity - start;
    size_t mask = t->capacity - 1;
    size_t read = 0;

    /* Find the first record with logical home at or after start, preserving
     * preceding runs that happen to occupy this interval's physical slots. */
    while (read < t->capacity) {
        HT_WORK(zombie_prefix, 1);
        size_t slot = (start + read) & mask;
        uint64_t word = t->hash_pd[slot];
        if (hpd_empty(word)) break;
        size_t distance = hpd_tomb(word)
            ? (slot - bare_tomb_home(t, slot)) & mask
            : hpd_distance(word, slot, t->capacity);
        if (distance <= read) break;
        ++read;
    }
    size_t write = read;
    /* A run whose home is near the end of the circle may occupy the prefix
     * skipped above. Visit that prefix at its unwrapped end, not twice. */
    size_t limit = t->capacity + read;
    size_t main_live = bare_main_live_count(t);
    /* Empirical dispatch only: no metadata or new rebuild work. Tombstone
     * pressure keeps a sparse-live but physically dense run on the scalar
     * path. Both paths may scan one full physical lap per phase. */
    bool sparse_scan = t->capacity >= 1024 &&
        main_live <= t->capacity / 16 &&
        main_live + t->tombstone_cnt <= t->capacity / 8;
    if (sparse_scan) {
        bare_zombie_scan_result_t result = bare_zombie_scan_sparse(
            t, start, span, read, limit);
        read = result.read;
        write = result.write;
    } else {
        for (; read < limit; ++read) {
            HT_WORK(zombie_process, 1);
            size_t slot = (start + read) & mask;
            uint64_t word = t->hash_pd[slot];
            if (hpd_empty(word)) {
                while (write < read) bare_empty_slot(t, (start + write++) & mask);
                write = read + 1;
                if (read >= span) break;
                continue;
            }
            size_t distance = hpd_tomb(word)
                ? (slot - bare_tomb_home(t, slot)) & mask
                : hpd_distance(word, slot, t->capacity);
            size_t relative_home = read - distance;
            if (relative_home >= span) break;
            if (hpd_tomb(word)) {
                --t->tombstone_cnt;
                continue;
            }
            while (write < relative_home)
                bare_empty_slot(t, (start + write++) & mask);
            size_t target = (start + write) & mask;
            uint32_t value = t->vals[slot];
            ht_entry_compact_normalize(t, &value);
            bare_replace_slot(t, target,
                              hpd_pack(hpd_hash(word), write - relative_home),
                              value);
            HT_WORK(zombie_writes, 1);
            ++write;
        }
    }
    /* Stop at the logical interval boundary.  Excess tombstones must remain as
     * pushing tombstones at the next boundary: dropping them or chasing them to
     * the cluster end breaks the deamortized Zombie state transition. */
    while (write < read) {
        size_t slot = (start + write) & mask;
        if (write < span) bare_empty_slot(t, slot);
        else {
            bare_set_tomb(t, slot, (start + span) & mask);
            HT_WORK(zombie_writes, 1);
            ++t->tombstone_cnt;
        }
        ++write;
    }
    size_t first = start % spacing ? spacing - start % spacing : 0;
    for (size_t offset = first; offset < span; offset += spacing)
        bare_insert_primitive(t, start + offset);
    t->zombie_cursor = (start + span) & mask;
#if defined(DRAUGR_HT_WORK_COUNTERS) && !defined(NDEBUG)
    /* Logical phase progress is bounded by one lap. Failed sparse lookahead
     * may reread three words; never confuse speculative loads with progress. */
    assert(ht_work.zombie_prefix - before.zombie_prefix <= t->capacity);
    assert(ht_work.zombie_process - before.zombie_process <= t->capacity);
    assert(ht_work.zombie_lookahead - before.zombie_lookahead <= UINT64_C(3) * t->capacity);
    assert(ht_work.zombie_writes - before.zombie_writes <= t->capacity);
    assert(ht_work.primitive_probes - before.primitive_probes <= UINT64_C(2) * t->capacity);
#endif
}

// ============================================================================
// Bare Internal: Prophylactic Tombstones
// ============================================================================

void bare_place_prophylactic_tombstones(ht_bare_t *t) {
    size_t spacing = bare_primitive_spacing(t);
    for (size_t home = 0; home < t->capacity; home += spacing)
        bare_insert_primitive(t, home);
    t->zombie_cursor = 0;
}

// ============================================================================
// Bare Public API: Lifecycle
// ============================================================================

ht_bare_t *ht_bare_create(const ht_config_t *cfg, struct arena *arena) {
    void *allocator = NULL;
#ifndef DRAUGR_USE_MALLOC
    allocator = arena;
#else
    (void)arena;
#endif
    ht_config_t c = default_cfg;
    if (cfg) c = *cfg;
    if (c.initial_capacity < 4) c.initial_capacity = 4;

    size_t cap = next_pow2(c.initial_capacity);
    if (cap < c.initial_capacity || !bare_capacity_supported(cap)) return NULL;

    ht_bare_t *t = ht_owned_calloc(allocator, 1, sizeof(ht_bare_t),
                                   _Alignof(ht_bare_t));
    if (!t) return NULL;
    t->allocator = allocator;
    bare_set_standalone(t, true);

    uint8_t *main_block = bare_alloc_main_block(allocator, cap);
    if (!main_block) { ht_owned_free(allocator, t); return NULL; }
    bare_main_block_init(t, main_block, cap);

    /* Keep the initial spill reserve eager. A lazy-allocation trial saved its
     * idle bytes but made the first reserved-hash insertion several times
     * slower and added an allocation-failure point to that transition. */
    t->spill_cap = SPILL_INITIAL;
    size_t spill_size = t->spill_cap * (sizeof(uint64_t) + sizeof(uint32_t));
    t->spill_block = ht_owned_calloc(allocator, 1, spill_size,
                                     _Alignof(uint64_t));
    if (!t->spill_block) {
        ht_owned_free(allocator, bare_main_block(t));
        ht_owned_free(allocator, t);
        return NULL;
    }
    memset(t->spill_block, 0, t->spill_cap * sizeof(uint64_t));
    memset(t->spill_block + t->spill_cap * sizeof(uint64_t), 0xFF,
           t->spill_cap * sizeof(uint32_t));
    bare_set_spill_in_block(t, false);

    t->max_load_factor = (!(c.max_load_factor > 0)) ? 0.75 :
        (c.max_load_factor > 0.97) ? 0.97 : c.max_load_factor;
    t->min_load_factor = (c.min_load_factor >= 0) ? c.min_load_factor : 0.20;
    t->max_probe_dist = bare_normalize_max_probe_dist(c.max_probe_dist);
    bare_reset_shrink_countdown(t);

    return t;
}

void ht_bare_destroy(ht_bare_t *t) {
    if (!t || !bare_is_standalone(t)) return;
    void *allocator = t->allocator;
    overflow_stash_release(t);
    if (!bare_spill_is_in_block(t))
        ht_owned_free(allocator, t->spill_block);
    ht_owned_free(allocator, bare_main_block(t));
    ht_owned_free(allocator, t);
}

size_t ht_bare_resident_bytes(const ht_bare_t *t) {
  if (!t) return 0;
  size_t main_bytes, spill_bytes;
  if (!checked_mul_size(t->capacity, 12, &main_bytes) ||
      !checked_mul_size(t->spill_cap, 12, &spill_bytes) ||
      sizeof(*t) > SIZE_MAX - main_bytes)
    return SIZE_MAX;
  size_t bytes = sizeof(*t) + main_bytes;
  if (!bare_spill_is_in_block(t)) {
    if (bytes > SIZE_MAX - spill_bytes) return SIZE_MAX;
    bytes += spill_bytes;
  }
  if (t->overflow_block) {
    size_t overflow_bytes = HT_OVERFLOW_STASH_CAP *
        (sizeof(uint64_t) + sizeof(uint32_t));
    if (bytes > SIZE_MAX - overflow_bytes) return SIZE_MAX;
    bytes += overflow_bytes;
  }
  return bytes;
}

void ht_bare_clear(ht_bare_t *t) {
    if (!t) return;
    /* Empty-slot values are unobservable; an already empty directory needs
     * no writes. Retained tombstones still require clearing, even at size 0. */
    if (bare_main_live_count(t) != 0 || t->tombstone_cnt != 0) {
        memset(t->hash_pd, 0, t->capacity * sizeof(uint64_t));
        memset(t->vals, 0xFF, t->capacity * sizeof(uint32_t));
        HT_WORK(clear_directory_slots, t->capacity);
    }
    /* Spill slots at and beyond spill_len are never observable. Clearing the
     * logical length makes old contents unreachable, and later inserts
     * overwrite a slot before it can be read. Avoid writing a large external
     * spill allocation just before its best-effort replacement or reuse. */
    t->size = 0;
    t->tombstone_cnt = 0;
    t->spill_len = 0;
    overflow_stash_release(t);
    t->zombie_cursor = 0;
    (void)bare_maybe_shrink_spill(t);
    bare_reset_shrink_countdown(t);
    ++t->mutation_epoch;
}

// ============================================================================
// Bare Public API: Insert
// ============================================================================

bool ht_bare_insert(ht_bare_t *t, uint64_t hash, uint32_t val) {
    if (!t || val == VAL_NONE) return false;
    if (t->size == UINT32_MAX) return false;

    uint64_t h48 = hash & HASH_MASK;

    if (h48 < 2) {
        bool inserted = bare_spill_insert(t, h48, val);
        if (inserted) ++t->mutation_epoch;
        return inserted;
    }

    size_t main_live = bare_main_live_count(t);

    // Main-table load-factor resize uses main-table occupancy only
    if (!bare_is_resizing(t) && (double)(main_live + 1) / (double)t->capacity >
        t->max_load_factor) {
        size_t capacity;
        if (!bare_insert_rebuild_capacity(t, &capacity) ||
            !bare_rebuild_directory(t, capacity, true))
            return false;
    }

    // Don't preemptively resize for stash-full here — let bare_rh_insert_bounded
    // continue past the soft stash threshold, still scanning at most one
    // physical lap. A proactive resize
    // would loop infinitely: reinserted overflow entries fill the stash again
    // under tight D_MAX with colliding hashes.

    bool inserted = bare_rh_insert_bounded(t, h48, val);
    if (inserted) {
        bare_zombie_step(t);
        ++t->mutation_epoch;
    }
    return inserted;
}

// ============================================================================
// Bare Public API: Find
// ============================================================================

/* An empty-main precheck avoided retained-tombstone scans, but scan-limit,
 * branch-around, and hinted 32-bit variants regressed normal churn 5-12% with
 * LTO. Retain the scans pending a cheaper dispatch. Eager reclamation is not
 * a substitute: it would bypass the credits paying for resize oscillation. */
bool ht_bare_find(const ht_bare_t *t, uint64_t hash, uint32_t *out_val) {
    if (!t) return false;

    uint64_t h48 = hash & HASH_MASK;

    if (h48 < 2)
        return bare_spill_find(t, h48, out_val);

    size_t cap_mask = t->capacity - 1;
    size_t idx = h48 & cap_mask;
    size_t dist = 0;

    for (size_t steps = 0; steps < t->capacity; steps++) {
        HT_WORK(probes, 1);
        uint64_t slot_hpd = t->hash_pd[idx];

        if (hpd_empty(slot_hpd)) break;

        if (hpd_tomb(slot_hpd)) {
            idx = (idx + 1) & cap_mask;
            dist++;
            continue;
        }

        if (hpd_distance(slot_hpd, idx, t->capacity) < dist) break;

        if (hpd_hash(slot_hpd) == h48) {
            if (out_val) *out_val = t->vals[idx];
            return true;
        }

        idx = (idx + 1) & cap_mask;
        dist++;
    }

    for (size_t i = 0; i < t->overflow_len; i++) {
        HT_WORK(probes, 1);
        if (hpd_hash(overflow_hash_pd_const(t)[i]) == h48) {
            if (out_val) *out_val = overflow_vals_const(t)[i];
            return true;
        }
    }

    return false;
}

void ht_bare_find_all(const ht_bare_t *t, uint64_t hash,
                      ht_bare_callback cb, void *user_ctx) {
    if (!t || !cb) return;

    uint64_t h48 = hash & HASH_MASK;

    if (h48 < 2) {
        bare_spill_find_all(t, h48, cb, user_ctx);
        return;
    }

    uint64_t epoch = t->mutation_epoch;
    size_t cap_mask = t->capacity - 1;
    size_t idx = h48 & cap_mask;
    size_t dist = 0;

    for (size_t steps = 0; steps < t->capacity; steps++) {
        HT_WORK(probes, 1);
        uint64_t slot_hpd = t->hash_pd[idx];

        if (hpd_empty(slot_hpd)) break;

        if (hpd_tomb(slot_hpd)) {
            idx = (idx + 1) & cap_mask;
            dist++;
            continue;
        }

        if (hpd_distance(slot_hpd, idx, t->capacity) < dist) break;

        if (hpd_hash(slot_hpd) == h48) {
            if (!cb(t->vals[idx], user_ctx) || t->mutation_epoch != epoch)
                return;
        }

        idx = (idx + 1) & cap_mask;
        dist++;
    }

    for (size_t i = 0; i < t->overflow_len; i++) {
        HT_WORK(probes, 1);
        if (hpd_hash(overflow_hash_pd_const(t)[i]) == h48) {
            if (!cb(overflow_vals_const(t)[i], user_ctx) ||
                t->mutation_epoch != epoch)
                return;
        }
    }
}

// ============================================================================
// Bare Public API: Remove
// ============================================================================

/* Every directory rebuild at capacity C arms C/4 qualifying removals.
 * A later O(C) shrink, and one possible immediate regrowth, are charged to
 * those deletions; regrowth resets the credit before another shrink.
 * Ordinary doubling supplies the complementary insertion-side amortization. */
static bool bare_shrink_enabled(const ht_bare_t *t) {
    /* Keep a load-factor gap for ordinary hysteresis. The deletion credit,
     * not this gap alone, pays for shrink/regrowth under oscillating loads. */
    return t->min_load_factor > 0 &&
        t->min_load_factor < t->max_load_factor / 2.0;
}

static bool bare_maybe_shrink(ht_bare_t *t, bool directory_mutated) {
    /* Embedded directories share storage with their owner's entry array. */
    if (!bare_is_standalone(t) || bare_is_resizing(t))
        return false;

    /* Even total emptiness must not bypass credit: with a tiny max load, one
     * insert after an eager floor reset could rebuild O(old capacity) slots.
     * Spill membership neither earns credit nor bypasses this gate. */
    if (t->size == 0) {
        if (directory_mutated && bare_shrink_enabled(t) && t->capacity > 4 &&
            t->shrink_countdown == 0)
            return bare_reset_empty_directory(t);
        return false;
    }

    size_t main_live = bare_main_live_count(t);
    if (!directory_mutated || !bare_shrink_enabled(t) || t->capacity <= 4 ||
        t->shrink_countdown != 0 ||
        !((double)main_live / (double)t->capacity < t->min_load_factor))
        return false;

    size_t nonspill = bare_nonspill_count(t);
    size_t capacity = t->capacity / 2;
    if (capacity < 4 || nonspill >= capacity ||
        (double)nonspill / (double)capacity > t->max_load_factor)
        return false;
    while (capacity > 4) {
        size_t smaller = capacity / 2;
        if (nonspill >= smaller ||
            (double)nonspill / (double)smaller > t->max_load_factor)
            break;
        capacity = smaller;
    }

    /* Deletion is already committed; a failed shrink only retains storage. */
    return bare_rebuild_directory(t, capacity, true);
}

static void bare_finish_delete(ht_bare_t *t, size_t directory_removed,
                               bool main_deleted,
                               bool spill_removed) {
    if (directory_removed) bare_debit_shrink_countdown(t, directory_removed);
    bool rebuilt = bare_maybe_shrink(t, directory_removed != 0);
    /* A failed spill contraction can leave an empty external block. Retrying
     * that zero-copy contraction is constant-size; never copy a nonempty spill
     * lane on an unrelated directory deletion. */
    if (spill_removed || (directory_removed && t->spill_len == 0))
        (void)bare_maybe_shrink_spill(t);
    if (rebuilt || !main_deleted) return;
    /* Keep redistribution moving during deletion-only runs. Advance the
     * shared cursor once per operation, even for a bulk removal. */
    bare_zombie_step(t);
}

size_t ht_bare_remove(ht_bare_t *t, uint64_t hash) {
    if (!t) return 0;

    uint64_t h48 = hash & HASH_MASK;

    if (h48 < 2) {
        size_t removed = bare_spill_remove(t, h48);
        if (removed) {
            bare_finish_delete(t, 0, false, true);
            ++t->mutation_epoch;
        }
        return removed;
    }

    size_t cap_mask = t->capacity - 1;
    size_t idx = h48 & cap_mask;
    size_t dist = 0;
    size_t removed = 0;
    size_t main_removed = 0;
    bool main_deleted = false;

    while (dist < t->capacity) {
        HT_WORK(probes, 1);
        uint64_t slot_hpd = t->hash_pd[idx];

        if (hpd_empty(slot_hpd)) break;

        if (hpd_tomb(slot_hpd)) {
            idx = (idx + 1) & cap_mask;
            dist++;
            continue;
        }

        if (hpd_distance(slot_hpd, idx, t->capacity) < dist) break;

        if (hpd_hash(slot_hpd) == h48) {
            t->size--;
            bare_set_tomb(t, idx, h48 & cap_mask);
            t->tombstone_cnt++;
            removed++;
            main_removed++;
            main_deleted = true;
        }

        idx = (idx + 1) & cap_mask;
        dist++;
    }

    size_t overflow_removed = overflow_stash_remove(t, h48);
    removed += overflow_removed;
    if (removed) {
        bare_finish_delete(t, main_removed + overflow_removed, main_deleted,
                           false);
        ++t->mutation_epoch;
    }

    return removed;
}

static bool bare_remove_val_raw(ht_bare_t *t, uint64_t hash, uint32_t val,
                                size_t *out_main_tomb) {
    uint64_t h48 = hash & HASH_MASK;
    if (out_main_tomb) *out_main_tomb = SIZE_MAX;

    if (h48 < 2) return bare_spill_remove_val(t, h48, val);

    size_t cap_mask = t->capacity - 1;
    size_t idx = h48 & cap_mask;
    size_t dist = 0;

    for (size_t steps = 0; steps < t->capacity; steps++) {
        HT_WORK(probes, 1);
        uint64_t slot_hpd = t->hash_pd[idx];

        if (hpd_empty(slot_hpd)) break;

        if (hpd_tomb(slot_hpd)) {
            idx = (idx + 1) & cap_mask;
            dist++;
            continue;
        }

        if (hpd_distance(slot_hpd, idx, t->capacity) < dist) break;

        if (hpd_hash(slot_hpd) == h48 && t->vals[idx] == val) {
            t->size--;
            bare_set_tomb(t, idx, h48 & cap_mask);
            t->tombstone_cnt++;
            if (out_main_tomb) *out_main_tomb = idx;
            return true;
        }

        idx = (idx + 1) & cap_mask;
        dist++;
    }

    return overflow_stash_remove_val(t, h48, val);
}

bool ht_bare_remove_val(ht_bare_t *t, uint64_t hash, uint32_t val) {
    if (!t) return false;
    size_t main_tomb;
    bool removed = bare_remove_val_raw(t, hash, val, &main_tomb);
    if (removed) {
        bare_finish_delete(t, (hash & HASH_MASK) >= 2 ? 1 : 0,
                           main_tomb != SIZE_MAX, (hash & HASH_MASK) < 2);
        ++t->mutation_epoch;
    }
    return removed;
}

// ============================================================================
// Bare Public API: Repacking and Directory Rebuilding
// ============================================================================

typedef bool (*bare_build_value_fn)(void *ctx, uint64_t h48,
                                    uint32_t old_value,
                                    uint32_t *new_value);

typedef struct {
    uint32_t home;
    uint8_t count;
} bare_stash_plan_t;

static bool bare_identity_build_value(void *ctx, uint64_t h48,
                                      uint32_t old_value,
                                      uint32_t *new_value) {
    (void)ctx;
    (void)h48;
    *new_value = old_value;
    return true;
}

static size_t bare_planned_primitive_count(const ht_bare_t *dst,
                                           size_t live_count,
                                           bool seed_tombs) {
    if (!seed_tombs || live_count >= dst->capacity - 1) return 0;
    size_t spacing = bare_primitive_spacing(dst);
    assert(spacing != 0);
    if (spacing == 0) return 0;
    size_t candidates = 1 + (dst->capacity - 1) / spacing;
    size_t available = dst->capacity - 1 - live_count;
    return candidates < available ? candidates : available;
}

static bool bare_plan_has_primitive(size_t home, size_t spacing,
                                    size_t primitive_count) {
    return primitive_count != 0 && home % spacing == 0 &&
        home / spacing < primitive_count;
}

/* Find a circular cut after which the counted records can be written without
 * carrying a backlog across the end.  Since total occupancy is below capacity,
 * the queue recurrence must drain within the second lap. */
static bool bare_build_cut(const uint32_t *counts, size_t capacity,
                           size_t spacing, size_t primitive_count,
                           size_t *out_cut) {
    size_t backlog = 0;
    for (unsigned lap = 0; lap < 2; ++lap) {
        for (size_t home = 0; home < capacity; ++home) {
            HT_WORK(rebuild_visits, 1);
            size_t add = counts[home] +
                (bare_plan_has_primitive(home, spacing, primitive_count)
                     ? 1u : 0u);
            if (add > SIZE_MAX - backlog) return false;
            backlog += add;
            if (backlog != 0) --backlog;
            if ((lap != 0 || home == capacity - 1) && backlog == 0) {
                *out_cut = (home + 1) & (capacity - 1);
                return true;
            }
        }
    }
    return false;
}

static void bare_stash_plan_add(bare_stash_plan_t *stash_plan,
                                size_t *stash_groups, size_t home) {
    if (*stash_groups != 0 &&
        stash_plan[*stash_groups - 1].home == home) {
        ++stash_plan[*stash_groups - 1].count;
        return;
    }
    assert(*stash_groups < HT_OVERFLOW_STASH_CAP);
    stash_plan[*stash_groups].home = (uint32_t)home;
    stash_plan[*stash_groups].count = 1;
    ++*stash_groups;
}

static bool bare_stash_plan_take(bare_stash_plan_t *stash_plan,
                                 size_t stash_groups, size_t home) {
    for (size_t i = 0; i < stash_groups; ++i) {
        HT_WORK(rebuild_stash_probes, 1);
        if (stash_plan[i].home != home || stash_plan[i].count == 0) continue;
        --stash_plan[i].count;
        return true;
    }
    return false;
}

/* Plan the canonical circular layout by logical home.  This is a counting
 * construction, not repeated insertion: collisions affect final distances,
 * but not the linear work bound.  Prophylactic tombstones are part of
 * the same schedule so their creation cannot reintroduce quadratic probing. */
static bool bare_build_plan(const ht_bare_t *src, ht_bare_t *dst,
                            bool seed_tombs, bool allow_stash,
                            uint32_t *plan,
                            bare_stash_plan_t *stash_plan,
                            size_t *out_stash_groups,
                            size_t *out_stash_count,
                            size_t *out_primitive_count) {
    size_t capacity = dst->capacity;
    size_t mask = capacity - 1;
    size_t live_count = 0;

    memset(plan, 0, capacity * sizeof(*plan));
    HT_WORK(rebuild_visits, capacity);
    /* An empty source main lane needs no traversal, even if it retains
     * tombstones. This shortcut does not bypass any resize-credit gate. */
    size_t main_limit = bare_main_live_count(src) ? src->capacity : 0;
    for (size_t i = 0; i < main_limit; ++i) {
        HT_WORK(rebuild_visits, 1);
        if (!hpd_live(src->hash_pd[i])) continue;
        size_t home = hpd_hash(src->hash_pd[i]) & mask;
        if (plan[home] == UINT32_MAX) return false;
        ++plan[home];
        ++live_count;
    }
    for (size_t i = 0; i < src->overflow_len; ++i) {
        HT_WORK(rebuild_visits, 1);
        uint64_t h48 = hpd_hash(overflow_hash_pd_const(src)[i]);
        size_t home = h48 & mask;
        if (h48 < 2 || plan[home] == UINT32_MAX) return false;
        ++plan[home];
        ++live_count;
    }
    if (live_count >= capacity) return false;

    size_t spacing = bare_primitive_spacing(dst);
    assert(spacing != 0);
    if (spacing == 0) return false;
    size_t primitive_count = bare_planned_primitive_count(
        dst, live_count, seed_tombs);
    size_t cut;
    if (!bare_build_cut(plan, capacity, spacing, primitive_count, &cut))
        return false;

    size_t stash_count = 0;
    size_t stash_groups = 0;
    size_t write = cut;
    for (size_t offset = 0; offset < capacity; ++offset) {
        HT_WORK(rebuild_visits, 1);
        size_t home = (cut + offset) & mask;
        size_t logical_home = cut + offset;
        if (write < logical_home) write = logical_home;
        uint32_t count = plan[home];
        plan[home] = (uint32_t)(write & mask);

        for (uint32_t i = 0; i < count; ++i) {
            HT_WORK(rebuild_visits, 1);
            size_t distance = write - logical_home;
            if (allow_stash && dst->max_probe_dist != 0 &&
                distance > dst->max_probe_dist &&
                stash_count < HT_OVERFLOW_STASH_CAP) {
                bare_stash_plan_add(stash_plan, &stash_groups, home);
                ++stash_count;
            } else {
                ++write;
            }
        }
        if (bare_plan_has_primitive(home, spacing, primitive_count)) ++write;
    }
    /* Equality means the final record occupied the final slot before the cut;
     * an earlier gap still supplies the required physical empty slot. */
    if (write > cut + capacity) return false;

    *out_stash_groups = stash_groups;
    *out_stash_count = stash_count;
    *out_primitive_count = primitive_count;
    return true;
}

static bool bare_build_place_one(ht_bare_t *dst, uint32_t *plan,
                                 bare_stash_plan_t *stash_plan,
                                 size_t stash_groups,
                                 bare_build_value_fn transform,
                                 void *transform_ctx, uint64_t h48,
                                 uint32_t old_value) {
    uint32_t value;
    if (!transform(transform_ctx, h48, old_value, &value) ||
        value == VAL_NONE)
        return false;

    size_t home = h48 & (dst->capacity - 1);
    /* An exhausted-quota guard sped up early exhaustion but regressed late
     * exhaustion/repeated repacks (~20%); retain the fixed-cap linear scan. */
    if (bare_stash_plan_take(stash_plan, stash_groups, home)) {
        size_t i = dst->overflow_len++;
        overflow_hash_pd(dst)[i] = hpd_pack(h48, 0);
        overflow_vals(dst)[i] = value;
    } else {
        size_t slot = plan[home];
        plan[home] = (uint32_t)((slot + 1) & (dst->capacity - 1));
        bare_replace_slot(dst, slot,
                          hpd_pack(h48, (slot - home) &
                                             (dst->capacity - 1)),
                          value);
    }
    ++dst->size;
    return true;
}

/* Callers supply an empty destination. With no main/overflow records,
 * primitive homes are already their final slots: no counting scratch
 * or capacity-sized planning passes are needed. Keep seeding intact;
 * this shortcut changes neither rebuild triggers nor resize credits.
 * Keep this cold: inlining the branch body regressed ordinary LTO repacks.
 * Use only for explicit repacks; automatic-path dispatch regressed LTO churn. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline, cold))
#endif
static void bare_build_empty_directory(ht_bare_t *dst, bool seed_tombs) {
    size_t primitives = bare_planned_primitive_count(dst, 0, seed_tombs);
    size_t spacing = bare_primitive_spacing(dst);
    for (size_t i = 0; i < primitives; ++i) {
        size_t home = i * spacing;
        bare_set_tomb(dst, home, home);
        HT_WORK(rebuild_visits, 1);
    }
    dst->tombstone_cnt = (uint32_t)primitives;
}

static bool bare_build_directory(const ht_bare_t *src, ht_bare_t *dst,
                                 bool seed_tombs,
                                 bare_build_value_fn transform,
                                 void *transform_ctx, uint32_t *provided_plan) {
    size_t plan_bytes;
    if (!checked_mul_size(dst->capacity, sizeof(uint32_t), &plan_bytes))
        return false;
    /* The caller owns supplied scratch; bare_build_plan clears it before use.
     * Keep calloc for other rebuilds: an uninitialized-plan trial regressed
     * explicit repack timing. Automatic non-shrinking rebuilds supply scratch
     * acquired before any directory initialization. */
    uint32_t *plan = provided_plan ? provided_plan :
        ht_owned_calloc(src->allocator, 1, plan_bytes, _Alignof(uint32_t));
    if (!plan) return false;

    bare_stash_plan_t stash_plan[HT_OVERFLOW_STASH_CAP] = {{0}};
    size_t stash_groups = 0;
    size_t stash_count = 0;
    size_t primitive_count = 0;
    bool ok = bare_build_plan(src, dst, seed_tombs, true, plan,
                              stash_plan, &stash_groups, &stash_count,
                              &primitive_count);
    if (ok && stash_count != 0 && !overflow_stash_reserve(dst)) {
        memset(stash_plan, 0, sizeof(stash_plan));
        stash_groups = 0;
        stash_count = 0;
        ok = bare_build_plan(src, dst, seed_tombs, false, plan,
                             stash_plan, &stash_groups, &stash_count,
                             &primitive_count);
    }
    if (!ok) {
        if (!provided_plan) ht_owned_free(src->allocator, plan);
        return false;
    }

    size_t main_limit = bare_main_live_count(src) ? src->capacity : 0;
    for (size_t i = 0; i < main_limit && ok; ++i) {
        HT_WORK(rebuild_visits, 1);
        if (!hpd_live(src->hash_pd[i])) continue;
        ok = bare_build_place_one(dst, plan, stash_plan, stash_groups,
                                  transform, transform_ctx,
                                  hpd_hash(src->hash_pd[i]), src->vals[i]);
    }
    for (size_t i = 0; i < src->overflow_len && ok; ++i) {
        HT_WORK(rebuild_visits, 1);
        ok = bare_build_place_one(dst, plan, stash_plan, stash_groups,
                                  transform, transform_ctx,
                                  hpd_hash(overflow_hash_pd_const(src)[i]),
                                  overflow_vals_const(src)[i]);
    }
    for (size_t i = 0; i < stash_groups; ++i)
        if (stash_plan[i].count != 0) ok = false;

    if (ok && primitive_count != 0) {
        size_t spacing = bare_primitive_spacing(dst);
        for (size_t i = 0; i < primitive_count; ++i) {
            HT_WORK(rebuild_visits, 1);
            size_t home = i * spacing;
            size_t slot = plan[home];
            plan[home] = (uint32_t)((slot + 1) & (dst->capacity - 1));
            bare_set_tomb(dst, slot, home);
            ++dst->tombstone_cnt;
        }
    }
    if (!provided_plan) ht_owned_free(src->allocator, plan);
    return ok;
}

/* Rebuild only the main directory for automatic maintenance.  The standalone
 * spill lane is independent storage, so copying it here would make a main-lane
 * operation cost proportional to unrelated reserved-hash entries. */
static bool bare_rebuild_directory(ht_bare_t *t, size_t requested,
                                   bool seed_tombs) {
    if (bare_is_resizing(t) || !bare_is_standalone(t) || requested < 4) return false;
    size_t capacity = next_pow2(requested);
    if (capacity < requested || (capacity & (capacity - 1)) != 0 ||
        !bare_capacity_supported(capacity) || bare_main_block_size(capacity) == 0)
        return false;
    size_t main_entries = t->size - t->spill_len;
    if (main_entries >= capacity) return false;

    /* Growth/saturation retries have no deletion credits. Acquire both raw
     * blocks before doing any O(C) initialization. */
    uint32_t *plan = NULL;
    uint8_t *block = capacity >= t->capacity ?
        bare_preflight_main_block(t->allocator, capacity, &plan) :
        bare_alloc_main_block(t->allocator, capacity);
    if (!block) return false;

    ht_bare_t next = *t;
    bare_set_resizing(&next, true);
    next.size = next.spill_len;
    next.tombstone_cnt = 0;
    next.overflow_block = NULL;
    next.overflow_len = 0;
    next.zombie_cursor = 0;
    bare_main_block_init(&next, block, capacity);

    bool built = bare_build_directory(t, &next, seed_tombs,
                                      bare_identity_build_value, NULL, plan);
    ht_owned_free(t->allocator, plan);
    if (!built ||
        next.size != t->size) {
        /* Initialization spent the old credits even on late OOM. Require
         * another C/4 removals before retrying this linear shrink work.
         * Keep this cold: eager rearming regressed LTO normal churn 3-4%. */
        if (capacity < t->capacity) bare_reset_shrink_countdown(t);
        overflow_stash_release(&next);
        ht_owned_free(t->allocator, block);
        return false;
    }
    bare_set_resizing(&next, false);
    bare_reset_shrink_countdown(&next);

    ht_owned_free(t->allocator, bare_main_block(t));
    uint64_t mutation_epoch = t->mutation_epoch;
    overflow_stash_release(t);
    next.mutation_epoch = mutation_epoch + 1;
    *t = next;
    return true;
}

/* The source directory has no live records. Replacing it avoids scanning the
 * old slots, but still requires deletion credit: repeated floor resets can
 * force large regrowth on alternating inserts and removals. */
static bool bare_reset_empty_directory(ht_bare_t *t) {
    if (!t || !bare_is_standalone(t) || bare_is_resizing(t) ||
        t->size != 0 || t->capacity <= 4)
        return false;

    uint8_t *block = bare_alloc_main_block(t->allocator, 4);
    if (!block) return false;

    ht_bare_t next = *t;
    bare_main_block_init(&next, block, 4);
    next.tombstone_cnt = 0;
    next.overflow_block = NULL;
    next.overflow_len = 0;
    next.zombie_cursor = 0;
    bare_place_prophylactic_tombstones(&next);
    bare_reset_shrink_countdown(&next);

    ht_owned_free(t->allocator, bare_main_block(t));
    uint64_t mutation_epoch = t->mutation_epoch;
    overflow_stash_release(t);
    next.mutation_epoch = mutation_epoch + 1;
    *t = next;
    return true;
}

/* Construct a full replacement table without touching the source. */
static bool bare_rebuild(ht_bare_t *t, double target_occupancy,
                         bool seed_tombs) {
    if (!t || bare_is_resizing(t) || !bare_is_standalone(t)) return false;
    size_t capacity;
    if (!bare_repack_capacity(t, target_occupancy, &capacity)) return false;
    size_t entries = bare_nonspill_count(t);
    if (entries >= capacity) return false;
    ht_bare_t next = *t;
    bare_set_resizing(&next, true);
    next.size = 0;
    next.tombstone_cnt = 0;
    next.overflow_len = 0;
    next.spill_len = 0;
    next.overflow_block = NULL;
    next.zombie_cursor = 0;
    bare_set_spill_in_block(&next, false);
    uint8_t *block = bare_alloc_main_block(t->allocator, capacity);
    if (!block) return false;
    bare_main_block_init(&next, block, capacity);
    next.spill_cap = t->spill_len > SPILL_INITIAL ? t->spill_len : SPILL_INITIAL;
    size_t spill_bytes;
    if (!checked_mul_size(next.spill_cap,
                          sizeof(uint64_t) + sizeof(uint32_t),
                          &spill_bytes)) {
        ht_owned_free(t->allocator, block);
        return false;
    }
    next.spill_block = ht_owned_calloc(t->allocator, 1, spill_bytes,
                             _Alignof(uint64_t));
    if (!next.spill_block) {
        ht_owned_free(t->allocator, block);
        return false;
    }
    memset(bare_spill_hash_pd(&next), 0,
           next.spill_cap * sizeof(uint64_t));
    memset(bare_spill_vals(&next), 0xff,
           next.spill_cap * sizeof(uint32_t));
    if (entries == 0)
        bare_build_empty_directory(&next, seed_tombs);
    else if (!bare_build_directory(t, &next, seed_tombs,
                              bare_identity_build_value, NULL, NULL))
        goto fail;
    for (size_t i = 0; i < t->spill_len; ++i)
        if (!bare_spill_insert(&next, hpd_hash(bare_spill_hash_pd(t)[i]),
                              bare_spill_vals(t)[i]))
            goto fail;
    bare_set_resizing(&next, false);
    bare_reset_shrink_countdown(&next);
    ht_owned_free(t->allocator, bare_main_block(t));
    if (!bare_spill_is_in_block(t)) ht_owned_free(t->allocator, t->spill_block);
    uint64_t mutation_epoch = t->mutation_epoch;
    overflow_stash_release(t);
    next.mutation_epoch = mutation_epoch + 1;
    *t = next;
    return true;
fail:
    overflow_stash_release(&next);
    ht_owned_free(t->allocator, bare_main_block(&next));
    ht_owned_free(t->allocator, next.spill_block);
    return false;
}

bool ht_bare_repack(ht_bare_t *t, double target_occupancy) {
    return bare_rebuild(t, target_occupancy, true);
}

// ============================================================================
// Bare Public API: Iterator
// ============================================================================

ht_iter_t ht_bare_iter_begin(const ht_bare_t *t) {
    /* Pay this check once per traversal, not once per returned main entry. */
    ht_iter_t iter = {.idx = t && bare_main_live_count(t) == 0 ? t->capacity : 0};
    return iter;
}

bool ht_bare_iter_next(ht_bare_t *t, ht_iter_t *iter,
                       uint64_t *out_hash, uint32_t *out_val) {
    if (!t || !iter) return false;

    while (iter->idx < t->capacity) {
        HT_WORK(iterator_main_visits, 1);
        uint64_t hpd = t->hash_pd[iter->idx];
        uint32_t val = t->vals[iter->idx];
        iter->idx++;
        if (hpd_live(hpd) && val != VAL_NONE) {
            if (out_hash) *out_hash = hpd_hash(hpd);
            if (out_val) *out_val = val;
            return true;
        }
    }

    size_t spill_off = t->capacity;
    size_t overflow_off = spill_off + t->spill_len;

    if (iter->idx < overflow_off) {
        size_t spill_idx = iter->idx - spill_off;
        while (spill_idx < t->spill_len) {
            uint32_t sval = bare_spill_vals(t)[spill_idx];
            uint64_t shpd = bare_spill_hash_pd(t)[spill_idx];
            spill_idx++;
            iter->idx = spill_off + spill_idx;
            if (sval != VAL_NONE) {
                if (out_hash) *out_hash = hpd_hash(shpd);
                if (out_val) *out_val = sval;
                return true;
            }
        }
    }

    size_t overflow_idx = iter->idx - overflow_off;
    while (overflow_idx < t->overflow_len) {
        uint64_t ohpd = overflow_hash_pd(t)[overflow_idx];
        uint32_t oval = overflow_vals(t)[overflow_idx];
        overflow_idx++;
        iter->idx = overflow_off + overflow_idx;
        if (oval != VAL_NONE) {
            if (out_hash) *out_hash = hpd_hash(ohpd);
            if (out_val) *out_val = oval;
            return true;
        }
    }

    return false;
}

// ============================================================================
// Bare Public API: Statistics
// ============================================================================

void ht_bare_stats(const ht_bare_t *t, ht_stats_t *out_stats) {
    if (!t || !out_stats) return;
    size_t main_live = bare_main_live_count(t);
    out_stats->size = t->size;
    out_stats->capacity = t->capacity;
    out_stats->tombstone_cnt = t->tombstone_cnt;
    out_stats->load_factor = (double)main_live / (double)t->capacity;
    out_stats->tombstone_ratio = (main_live + t->tombstone_cnt > 0)
        ? (double)t->tombstone_cnt /
            (double)(main_live + t->tombstone_cnt)
        : 0.0;
}

const char *ht_bare_check_invariants(const ht_bare_t *t) {
    if (!t) return "table is NULL";
    if (t->capacity < 4 || t->capacity > HT_BARE_MAX_CAPACITY ||
        (t->capacity & (t->capacity - 1)) != 0)
        return "capacity is not a power of two of at least four";
    if (!t->hash_pd || !t->vals || !t->spill_block)
        return "table storage pointer is NULL";
    if (t->spill_len > t->spill_cap)
        return "spill length exceeds spill capacity";
    if (t->overflow_len > HT_OVERFLOW_STASH_CAP)
        return "overflow length exceeds overflow capacity";
    if ((t->overflow_len != 0) != (t->overflow_block != NULL))
        return "overflow storage is inconsistent";
    if (t->zombie_cursor >= t->capacity)
        return "Zombie cursor is outside the directory";
    size_t cap_mask = t->capacity - 1;

    size_t live_count = 0;
    size_t tomb_count = 0;
    size_t spill_live = 0;
    size_t overflow_live = 0;
    size_t empty_slot = SIZE_MAX;

    for (size_t i = 0; i < t->capacity; i++) {
        uint64_t hpd = t->hash_pd[i];
        if (hpd_empty(hpd)) {
            if (empty_slot == SIZE_MAX) empty_slot = i;
            continue;
        }
        if (hpd_tomb(hpd)) {
            if (bare_tomb_home(t, i) >= t->capacity)
                return "tombstone home is outside the directory";
            tomb_count++;
            continue;
        }
        if (t->vals[i] == VAL_NONE)
            return "live main slot has the reserved value";
        live_count++;

        uint64_t h48 = hpd_hash(hpd);
        size_t pd = hpd_distance(hpd, i, t->capacity);
        size_t ideal = h48 & cap_mask;
        size_t expected_dist = (i >= ideal) ? (i - ideal) : (t->capacity - ideal + i);
        if (pd != expected_dist) {
            static char buf[256];
            snprintf(buf, sizeof(buf),
                     "slot[%zu]: probe_dist=%zu but expected %zu (hash=0x%" PRIx64 " ideal=%zu)",
                     i, pd, expected_dist, h48, ideal);
            return buf;
        }
    }

    for (size_t i = 0; i < t->spill_len; i++) {
        if (hpd_hash(bare_spill_hash_pd_const(t)[i]) >= 2)
            return "spill slot contains a non-reserved hash";
        if (bare_spill_vals_const(t)[i] == VAL_NONE)
            return "live spill slot has the reserved value";
        spill_live++;
    }

    for (size_t i = 0; i < t->overflow_len; ++i) {
        if (hpd_hash(overflow_hash_pd_const(t)[i]) < 2)
            return "overflow slot contains a reserved hash";
        if (overflow_vals_const(t)[i] == VAL_NONE)
            return "live overflow slot has the reserved value";
        ++overflow_live;
    }

    if (t->size != live_count + spill_live + overflow_live) {
        static char buf[256];
        snprintf(buf, sizeof(buf),
                 "size=%zu but found %zu live (%zu main + %zu spill + %zu overflow)",
                 (size_t)t->size, live_count + spill_live + overflow_live,
                 live_count, spill_live, overflow_live);
        return buf;
    }

    if (t->tombstone_cnt != tomb_count) {
        static char buf[256];
        snprintf(buf, sizeof(buf),
                 "tombstone_cnt=%zu but found %zu tombs",
                 (size_t)t->tombstone_cnt, tomb_count);
        return buf;
    }

    /* Live and tombstone homes must be reachable and ordered: Zombie steps
     * rely on both, even when current lookups could skip an invalid tomb.
     * Unwrapped homes before the last EMPTY are unreachable. One lap suffices
     * after an EMPTY; a full directory needs two for the circular boundary.
     * Keep this O(capacity), even for long collision runs. */
    uint64_t start = empty_slot == SIZE_MAX ? 0 : (uint64_t)empty_slot + 1;
    uint64_t length = empty_slot == SIZE_MAX
        ? 2 * (uint64_t)t->capacity : (uint64_t)t->capacity;
    uint64_t run_start = start;
    uint64_t prev_pos = 0;
    int64_t prev_home = INT64_MIN;
    for (uint64_t pos = start; pos < start + length; ++pos) {
        size_t i = (size_t)(pos & cap_mask);
        uint64_t hpd = t->hash_pd[i];
        if (hpd_empty(hpd)) {
            run_start = pos + 1;
            prev_home = INT64_MIN;
            continue;
        }
        uint64_t h48 = hpd_hash(hpd);
        bool tomb = hpd_tomb(hpd);
        size_t ideal = tomb ? bare_tomb_home(t, i) : h48 & cap_mask;
        size_t pd = tomb ? (i - ideal) & cap_mask
                         : hpd_distance(hpd, i, t->capacity);
        int64_t home = (int64_t)pos - (int64_t)pd;
        if (empty_slot != SIZE_MAX && home < (int64_t)run_start) {
            static char buf[256];
            snprintf(buf, sizeof(buf),
                     "%s slot[%zu] (hash=0x%" PRIx64 " ideal=%zu dist=%zu) unreachable: "
                     "hit EMPTY at [%zu] while probing from ideal",
                     tomb ? "tombstone" : "live", i, h48, ideal, pd,
                     (size_t)((run_start - 1) & cap_mask));
            return buf;
        }
        if (home < prev_home) {
            static char buf[256];
            size_t prev_slot = (size_t)(prev_pos & cap_mask);
            snprintf(buf, sizeof(buf),
                     "%s slot[%zu] (home=%" PRId64 ") has decreasing logical home "
                     "after %s slot[%zu] (home=%" PRId64 ")",
                     tomb ? "tombstone" : "live", i, home,
                     hpd_tomb(t->hash_pd[prev_slot]) ? "tombstone" : "live",
                     prev_slot, prev_home);
            return buf;
        }
        prev_home = home;
        prev_pos = pos;
    }

    return NULL;
}

void ht_bare_dump_stream(const ht_bare_t *t, uint64_t hash, size_t count,
                         FILE *stream) {
    if (!t || !stream) return;
    uint64_t h48 = hash & HASH_MASK;
    size_t start_idx = h48 & (t->capacity - 1);
    if (count > t->capacity) count = t->capacity;
    fprintf(stream, "Dump for h48=0x%" PRIx64 ", ideal_idx=%zu:\n",
            h48, start_idx);
    for (size_t i = 0; i < count; i++) {
        size_t idx = (start_idx + i) & (t->capacity - 1);
        uint64_t hpd = t->hash_pd[idx];
        if (hpd_live(hpd)) {
            fprintf(stream, "  [%4zu]: hash=0x%08" PRIx64
                    " dist=%zu [LIVE] val=%" PRIu32 "\n",
                    idx, hpd_hash(hpd),
                    hpd_distance(hpd, idx, t->capacity), t->vals[idx]);
        } else if (hpd_tomb(hpd)) {
            fprintf(stream, "  [%4zu]: TOMB home=%zu\n",
                    idx, bare_tomb_home(t, idx));
        } else {
            fprintf(stream, "  [%4zu]: EMPTY\n", idx);
        }
    }
    if (t->spill_len > 0) {
        fprintf(stream, "  Spill lane (%zu entries):\n", (size_t)t->spill_len);
        for (size_t i = 0; i < t->spill_len; i++) {
            uint64_t shpd = bare_spill_hash_pd_const(t)[i];
            fprintf(stream, "  spill[%zu]: hash=0x%08" PRIx64 " val=%" PRIu32 "\n",
                    i, hpd_hash(shpd), bare_spill_vals_const(t)[i]);
        }
    }
    if (t->overflow_len > 0) {
        fprintf(stream, "  Overflow stash (%zu entries):\n", (size_t)t->overflow_len);
        for (size_t i = 0; i < t->overflow_len; i++) {
            fprintf(stream, "  overflow[%zu]: hash=0x%08" PRIx64
                    " val=%" PRIu32 "\n",
                    i, hpd_hash(overflow_hash_pd_const(t)[i]),
                    overflow_vals_const(t)[i]);
        }
    }
}

void ht_bare_dump(const ht_bare_t *t, uint64_t hash, size_t count) {
    ht_bare_dump_stream(t, hash, count, stdout);
}

// ============================================================================
// High-Level Internal: Arena / KV Allocation
// ============================================================================

static void *kv_alloc(ht_table_t *t, size_t n) {
#ifndef DRAUGR_USE_MALLOC
    if (t->allocator) {
        return arena_alloc_aligned(t->allocator, n, _Alignof(max_align_t));
    }
#endif
    (void)t;
    return malloc(n);
}

static void kv_free(ht_table_t *t, ht_entry_t *e) {
    if (!e->kv_ptr) return;
    (void)t;
#ifndef DRAUGR_USE_MALLOC
    if (t->allocator) {
        arena_free_aligned(t->allocator, e->kv_ptr);
        e->kv_ptr = NULL;
        return;
    }
#endif
    (void)t;
    free(e->kv_ptr);
    e->kv_ptr = NULL;
}

// ============================================================================
// High-Level Internal: Entry Management
// ============================================================================

static bool valid_kv_input(const void *key, size_t key_len,
                           const void *value, size_t value_len) {
    return key && key_len <= UINT16_MAX && value_len <= UINT32_MAX &&
           (value || value_len == 0);
}

static bool valid_key_input(const void *key, size_t key_len) {
    return key && key_len <= UINT16_MAX;
}

static bool kv_allocation_size(size_t key_len, size_t value_len,
                               size_t *out) {
    size_t key_storage = ht_entry_key_storage(key_len);
    if (!checked_add_size(key_storage, value_len, out)) return false;
    if (*out == 0) *out = 1;
    return true;
}

static void recycle_entry(ht_table_t *t, uint32_t eidx) {
    ht_entry_t *e = &t->entries[eidx];
    kv_free(t, e);
    e->key_len = 0;
    e->hash_hi = 0;
    ht_entry_compact_push_free(t, eidx);
}

static uint32_t alloc_entry(ht_table_t *t, uint16_t hash_hi,
    const void *key, size_t key_len,
    const void *value, size_t value_len) {
    size_t allocation_size;
    if (!valid_kv_input(key, key_len, value, value_len) ||
        !kv_allocation_size(key_len, value_len, &allocation_size))
        return VAL_NONE;

    void *data = kv_alloc(t, allocation_size);
    if (!data) return VAL_NONE;

    if (t->entry_compact &&
        t->bare.size >= t->entry_compact->target_cap)
        ht_entry_compact_cancel(t);
    struct ht_entry_compact_state *compact = t->entry_compact;
    bool reuse = t->entry_free_head != VAL_NONE ||
        (compact && (compact->low_free_head != VAL_NONE ||
                     compact->high_free_head != VAL_NONE));
    if (!reuse && t->entry_count >= t->entry_cap) {
        if (compact) {
            ht_entry_compact_cancel(t);
            compact = NULL;
        }
        uint32_t new_cap;
        if (t->entry_cap == 0) new_cap = 64;
        else if (t->entry_cap > UINT32_MAX / 2) new_cap = UINT32_MAX;
        else new_cap = t->entry_cap * UINT32_C(2);

        size_t bytes;
        if (new_cap <= t->entry_cap ||
            !checked_mul_size(new_cap, sizeof(ht_entry_t), &bytes)) {
            ht_entry_t temporary = {.kv_ptr = data};
            kv_free(t, &temporary);
            return VAL_NONE;
        }

        ht_entry_t *ne;
        if (t->entries_in_block) {
            ne = calloc(1, bytes);
            if (!ne) {
                ht_entry_t temporary = {.kv_ptr = data};
                kv_free(t, &temporary);
                return VAL_NONE;
            }
            memcpy(ne, t->entries, t->entry_count * sizeof(ht_entry_t));
            HT_WORK(metadata_initializations, new_cap);
            HT_WORK(metadata_moves, t->entry_count);
            t->entries_in_block = false;
        } else {
            ne = realloc(t->entries, bytes);
            if (!ne) {
                ht_entry_t temporary = {.kv_ptr = data};
                kv_free(t, &temporary);
                return VAL_NONE;
            }
            memset(ne + t->entry_cap, 0, (new_cap - t->entry_cap) * sizeof(ht_entry_t));
            HT_WORK(metadata_initializations, new_cap - t->entry_cap);
            HT_WORK(metadata_moves, t->entry_cap);
        }
        t->entries = ne;
        t->entry_cap = new_cap;
    }

    if (!reuse && t->entry_count >= UINT32_MAX) {
        ht_entry_t temporary = {.kv_ptr = data};
        kv_free(t, &temporary);
        return VAL_NONE;
    }

    size_t klen_stor = ht_entry_key_storage(key_len);
    memcpy(data, key, key_len);
    if (value_len > 0) {
        memcpy((uint8_t *)data + klen_stor, value, value_len);
    }

    uint32_t eidx;
    if (reuse) {
        if (compact && compact->low_free_head != VAL_NONE) {
            eidx = entry_free_list_pop(t, &compact->low_free_head,
                                       &compact->low_free_tail);
        } else if (t->entry_free_head != VAL_NONE) {
            eidx = t->entry_free_head;
            t->entry_free_head = t->entries[eidx].val_len;
        } else {
            eidx = entry_free_list_pop(t, &compact->high_free_head,
                                       &compact->high_free_tail);
        }
    } else {
        eidx = (uint32_t)t->entry_count++;
    }
    t->entries[eidx].key_len = (uint16_t)key_len;
    t->entries[eidx].hash_hi = hash_hi;
    t->entries[eidx].val_len = (uint32_t)value_len;
    t->entries[eidx].kv_ptr = (uint8_t *)data;
    if (compact && eidx >= compact->target_cap) compact->rewind = true;
    return eidx;
}

static bool ranges_overlap(const void *a, size_t a_len,
                           const void *b, size_t b_len) {
    if (a_len == 0 || b_len == 0) return false;
    uintptr_t a_begin = (uintptr_t)a;
    uintptr_t b_begin = (uintptr_t)b;
    /* Nonempty ranges overlap if the later start falls inside the earlier
     * range. Subtract the smaller address to avoid forming either end. */
    return a_begin <= b_begin ? b_begin - a_begin < a_len
                              : a_begin - b_begin < b_len;
}

static bool entry_input_aliases(const ht_entry_t *e,
                                const void *key, size_t key_len,
                                const void *value, size_t value_len) {
    size_t old_size;
    return !kv_allocation_size(e->key_len, e->val_len, &old_size) ||
        ranges_overlap(e->kv_ptr, old_size, key, key_len) ||
        ranges_overlap(e->kv_ptr, old_size, value, value_len);
}

/* Upsert owns the entry representation: a match replaces both its key and
 * value.  An in-place rewrite is safe only when neither source aliases the
 * old allocation, otherwise copy first and commit after allocation succeeds. */
static bool replace_entry_kv(ht_table_t *t, uint32_t eidx,
                             const void *key, size_t key_len,
                             const void *value, size_t value_len) {
    if (eidx == VAL_NONE || eidx >= t->entry_count ||
        !t->entries[eidx].kv_ptr)
        return false;
    ht_entry_t *e = &t->entries[eidx];
    size_t allocation_size;
    if (!valid_kv_input(key, key_len, value, value_len) ||
        !kv_allocation_size(key_len, value_len, &allocation_size))
        return false;
    size_t new_key_storage = ht_entry_key_storage(key_len);
    if (new_key_storage == ht_entry_key_storage(e->key_len) &&
        value_len == e->val_len &&
        !entry_input_aliases(e, key, key_len, value, value_len)) {
        memcpy(e->kv_ptr, key, key_len);
        if (value_len > 0)
            memcpy(e->kv_ptr + new_key_storage, value, value_len);
        e->key_len = (uint16_t)key_len;
        return true;
    }

    void *data = kv_alloc(t, allocation_size);
    if (!data) return false;
    memcpy(data, key, key_len);
    if (value_len > 0)
        memcpy((uint8_t *)data + new_key_storage, value, value_len);
    kv_free(t, e);
    e->key_len = (uint16_t)key_len;
    e->val_len = (uint32_t)value_len;
    e->kv_ptr = (uint8_t *)data;
    return true;
}

/* Increment deliberately preserves the stored key representation. */
static bool update_entry_value(ht_table_t *t, uint32_t eidx,
                               const void *value, size_t value_len) {
    if (eidx == VAL_NONE || eidx >= t->entry_count ||
        !t->entries[eidx].kv_ptr)
        return false;
    ht_entry_t *e = &t->entries[eidx];
    size_t allocation_size;
    if ((value_len != 0 && !value) || value_len > UINT32_MAX ||
        !kv_allocation_size(e->key_len, value_len, &allocation_size))
        return false;
    size_t key_storage = ht_entry_key_storage(e->key_len);
    if (value_len == e->val_len) {
        if (value_len > 0)
            memmove(e->kv_ptr + key_storage, value, value_len);
        return true;
    }
    void *data = kv_alloc(t, allocation_size);
    if (!data) return false;
    memcpy(data, e->kv_ptr, e->key_len);
    if (value_len > 0)
        memcpy((uint8_t *)data + key_storage, value, value_len);
    kv_free(t, e);
    e->val_len = (uint32_t)value_len;
    e->kv_ptr = (uint8_t *)data;
    return true;
}

// ============================================================================
// High-Level Internal: Key / Value Matching
// ============================================================================

static inline bool keys_match(const ht_table_t *t, uint32_t eidx,
		uint16_t hash_hi,
		const void *key, size_t key_len) {
	const ht_entry_t *e = &t->entries[eidx];
	if (e->hash_hi != hash_hi) return false;
	const void *entry_key = ht_entry_key(e);
	if (t->eq_fn)
		return ht_call_eq(t, entry_key, e->key_len, key, key_len);
	if (e->key_len != key_len) return false;
	return key_len == 0 || memcmp(entry_key, key, key_len) == 0;
}

static inline bool vals_match(const ht_table_t *t, uint32_t eidx,
		const void *val, size_t val_len) {
	(void)t;
	const ht_entry_t *e = &t->entries[eidx];
	if (e->val_len != val_len) return false;
	const void *entry_val = ht_entry_val(e);
	return val_len == 0 || memcmp(entry_val, val, val_len) == 0;
}

// ============================================================================
// High-Level Internal: Scan Callbacks
// ============================================================================

struct hl_find_one_ctx {
    const ht_table_t *t;
    uint16_t hash_hi;
    const void *key;
    size_t key_len;
    uint32_t eidx;
    bool found;
};

static bool hl_find_one_cb(uint32_t val, void *user_ctx) {
    struct hl_find_one_ctx *ctx = user_ctx;
    if (keys_match(ctx->t, val, ctx->hash_hi, ctx->key, ctx->key_len)) {
        ctx->eidx = val;
        ctx->found = true;
        return false;
    }
    return true;
}

struct hl_find_all_ctx {
    const ht_table_t *t;
    uint16_t hash_hi;
    ht_dup_callback user_cb;
    void *user_ctx;
};

static bool hl_find_all_cb(uint32_t val, void *user_ctx) {
	struct hl_find_all_ctx *ctx = user_ctx;
	const ht_entry_t *e = &ctx->t->entries[val];
	if (e->hash_hi != ctx->hash_hi) return true;
	return ctx->user_cb(ht_entry_key(e), e->key_len,
		ht_entry_val(e), e->val_len,
		ctx->user_ctx);
}

struct hl_key_find_ctx {
    const ht_table_t *t;
    uint16_t hash_hi;
    const void *key;
    size_t key_len;
    ht_dup_callback user_cb;
    void *user_ctx;
};

static bool hl_key_find_cb(uint32_t val, void *user_ctx) {
	struct hl_key_find_ctx *ctx = user_ctx;
	if (keys_match(ctx->t, val, ctx->hash_hi, ctx->key, ctx->key_len)) {
		const ht_entry_t *e = &ctx->t->entries[val];
		return ctx->user_cb(ht_entry_key(e), e->key_len,
			ht_entry_val(e), e->val_len,
			ctx->user_ctx);
	}
	return true;
}

struct hl_kv_find_ctx {
    const ht_table_t *t;
    uint16_t hash_hi;
    const void *key;
    size_t key_len;
    const void *value;
    size_t value_len;
    uint32_t eidx;
    bool found;
};

static bool hl_kv_find_cb(uint32_t val, void *user_ctx) {
    struct hl_kv_find_ctx *ctx = user_ctx;
    if (keys_match(ctx->t, val, ctx->hash_hi, ctx->key, ctx->key_len) &&
        vals_match(ctx->t, val, ctx->value, ctx->value_len)) {
        ctx->eidx = val;
        ctx->found = true;
        return false;
    }
    return true;
}

struct hl_kv_scan_ctx {
    const ht_table_t *t;
    uint16_t hash_hi;
    const void *key;
    size_t key_len;
    const void *value;
    size_t value_len;
    bool kv_found;
};

static bool hl_kv_scan_cb(uint32_t val, void *user_ctx) {
    struct hl_kv_scan_ctx *ctx = user_ctx;
    if (keys_match(ctx->t, val, ctx->hash_hi, ctx->key, ctx->key_len) &&
        vals_match(ctx->t, val, ctx->value, ctx->value_len)) {
        ctx->kv_found = true;
        return false;
    }
    return true;
}

static bool entry_matches_input(const ht_table_t *t, uint32_t eidx,
                                uint16_t hash_hi,
                                const void *key, size_t key_len,
                                const void *value, size_t value_len,
                                bool match_value) {
    return keys_match(t, eidx, hash_hi, key, key_len) &&
        (!match_value || vals_match(t, eidx, value, value_len));
}

static void defer_recycle_entry(ht_table_t *t, uint32_t eidx,
                                uint32_t *pending_head) {
    ht_entry_t *entry = &t->entries[eidx];
    entry->val_len = *pending_head;
    *pending_head = eidx;
}

static void finish_deferred_recycle(ht_table_t *t, uint32_t pending_head) {
    while (pending_head != VAL_NONE) {
        ht_entry_t *entry = &t->entries[pending_head];
        uint32_t next = entry->val_len;
        kv_free(t, entry);
        entry->key_len = 0;
        entry->hash_hi = 0;
        ht_entry_compact_push_free(t, pending_head);
        pending_head = next;
    }
}

typedef enum {
    HT_MATCH_REMOVE_ALL,
    HT_MATCH_KEEP_FIRST,
    HT_MATCH_REMOVE_FIRST,
} ht_match_mutation_t;

typedef bool (*ht_match_prepare_fn)(ht_table_t *t, uint32_t eidx,
                                    void *context);

typedef struct {
    size_t removed;
    size_t main_tomb;
    bool found;
    bool failed;
} ht_match_result_t;

/* Walk the only candidate lane once. KEEP_FIRST prepares its first match
 * before changing membership, so allocation failure is atomic; later matches
 * are removed. Removed allocations stay alive until all comparisons finish,
 * preserving table-owned input aliases. REMOVE_FIRST stops at its exact lane
 * position instead of probing again by value. */
static ht_match_result_t mutate_matching_entries(
        ht_table_t *t, uint64_t hash,
        const void *key, size_t key_len,
        const void *value, size_t value_len, bool match_value,
        ht_match_mutation_t mutation, ht_match_prepare_fn prepare,
        void *prepare_context) {
    ht_bare_t *b = &t->bare;
    uint64_t h48 = hash & HASH_MASK;
    uint16_t hash_hi = (uint16_t)(hash >> 48);
    ht_match_result_t result = {
        .main_tomb = SIZE_MAX,
    };
    uint32_t pending_head = VAL_NONE;
    if (h48 < 2) {
        size_t write = 0;
        size_t old_len = b->spill_len;
        for (size_t read = 0; read < old_len; ++read) {
            HT_WORK(probes, 1);
            uint32_t eidx = bare_spill_vals(b)[read];
            bool matches = hpd_hash(bare_spill_hash_pd(b)[read]) == h48 &&
                entry_matches_input(t, eidx, hash_hi, key, key_len,
                                    value, value_len, match_value);
            bool remove = matches;
            if (matches && mutation == HT_MATCH_KEEP_FIRST && !result.found) {
                if (prepare && !prepare(t, eidx, prepare_context)) {
                    result.failed = true;
                    return result;
                }
                result.found = true;
                key = ht_entry_key(&t->entries[eidx]);
                key_len = t->entries[eidx].key_len;
                remove = false;
            } else if (matches) {
                result.found = true;
            }
            if (remove) {
                if (mutation == HT_MATCH_REMOVE_FIRST) {
                    bare_spill_erase_at(b, read);
                    recycle_entry(t, eidx);
                    result.removed = 1;
                    return result;
                }
                defer_recycle_entry(t, eidx, &pending_head);
                ++result.removed;
                continue;
            }
            if (write != read) {
                HT_WORK(spill_moves, 1);
                bare_spill_hash_pd(b)[write] = bare_spill_hash_pd(b)[read];
                ht_entry_compact_normalize(b, &eidx);
                bare_spill_vals(b)[write] = eidx;
            }
            ++write;
        }
        b->spill_len = write;
        b->size -= result.removed;
        while (write < old_len) {
            bare_spill_hash_pd(b)[write] = HASH_EMPTY;
            bare_spill_vals(b)[write] = VAL_NONE;
            ++write;
        }
    } else {
        size_t mask = b->capacity - 1;
        size_t idx = h48 & mask;
        size_t distance = 0;
        size_t main_removed = 0;
        size_t first_removed_slot = SIZE_MAX;
        for (size_t steps = 0; steps < b->capacity; ++steps) {
            HT_WORK(probes, 1);
            uint64_t word = b->hash_pd[idx];
            if (hpd_empty(word)) break;
            if (!hpd_tomb(word)) {
                if (hpd_distance(word, idx, b->capacity) < distance) break;
                uint32_t eidx = b->vals[idx];
                if (hpd_hash(word) == h48 &&
                    entry_matches_input(t, eidx, hash_hi, key, key_len,
                                        value, value_len, match_value)) {
                    bool remove = true;
                    if (mutation == HT_MATCH_KEEP_FIRST && !result.found) {
                        if (prepare &&
                            !prepare(t, eidx, prepare_context)) {
                            result.failed = true;
                            return result;
                        }
                        result.found = true;
                        key = ht_entry_key(&t->entries[eidx]);
                        key_len = t->entries[eidx].key_len;
                        remove = false;
                    } else {
                        result.found = true;
                    }
                    if (remove) {
                        bare_set_tomb(b, idx, h48 & mask);
                        ++b->tombstone_cnt;
                        --b->size;
                        ++result.removed;
                        ++main_removed;
                        if (first_removed_slot == SIZE_MAX)
                            first_removed_slot = idx;
                        if (mutation == HT_MATCH_REMOVE_FIRST) {
                            recycle_entry(t, eidx);
                            result.main_tomb = first_removed_slot;
                            return result;
                        }
                        defer_recycle_entry(t, eidx, &pending_head);
                    }
                }
            }
            idx = (idx + 1) & mask;
            ++distance;
        }

        size_t write = 0;
        size_t old_len = b->overflow_len;
        for (size_t read = 0; read < old_len; ++read) {
            HT_WORK(probes, 1);
            uint32_t eidx = overflow_vals(b)[read];
            bool matches = hpd_hash(overflow_hash_pd(b)[read]) == h48 &&
                entry_matches_input(t, eidx, hash_hi, key, key_len,
                                    value, value_len, match_value);
            bool remove = matches;
            if (matches && mutation == HT_MATCH_KEEP_FIRST && !result.found) {
                if (prepare && !prepare(t, eidx, prepare_context)) {
                    result.failed = true;
                    return result;
                }
                result.found = true;
                key = ht_entry_key(&t->entries[eidx]);
                key_len = t->entries[eidx].key_len;
                remove = false;
            } else if (matches) {
                result.found = true;
            }
            if (remove) {
                if (mutation == HT_MATCH_REMOVE_FIRST) {
                    size_t last = old_len - 1;
                    if (read != last) {
                        overflow_hash_pd(b)[read] =
                            overflow_hash_pd(b)[last];
                        uint32_t moved = overflow_vals(b)[last];
                        ht_entry_compact_normalize(b, &moved);
                        overflow_vals(b)[read] = moved;
                    }
                    b->overflow_len = old_len - 1;
                    --b->size;
                    if (b->overflow_len == 0) overflow_stash_release(b);
                    recycle_entry(t, eidx);
                    result.removed = 1;
                    return result;
                }
                defer_recycle_entry(t, eidx, &pending_head);
                --b->size;
                ++result.removed;
                continue;
            }
            if (write != read) {
                overflow_hash_pd(b)[write] = overflow_hash_pd(b)[read];
                ht_entry_compact_normalize(b, &eidx);
                overflow_vals(b)[write] = eidx;
            }
            ++write;
        }
        b->overflow_len = write;
        if (b->overflow_len == 0) overflow_stash_release(b);
        if (main_removed) result.main_tomb = first_removed_slot;
    }
    finish_deferred_recycle(t, pending_head);
    return result;
}

static size_t remove_matching_entries(ht_table_t *t, uint64_t hash,
                                      const void *key, size_t key_len,
                                      const void *value, size_t value_len,
                                      bool match_value,
                                      size_t *out_main_tomb) {
    ht_match_result_t result = mutate_matching_entries(
        t, hash, key, key_len, value, value_len, match_value,
        HT_MATCH_REMOVE_ALL, NULL, NULL);
    if (out_main_tomb) *out_main_tomb = result.main_tomb;
    return result.removed;
}

// ============================================================================
// High-Level Public API: Lifecycle
// ============================================================================

typedef struct {
    size_t main_size;
    size_t spill_size;
    size_t entries_offset;
    size_t total_size;
} ht_block_layout_t;

static bool ht_block_layout(size_t capacity, size_t spill_cap,
                            size_t entry_cap, ht_block_layout_t *layout) {
    if (capacity < 4 || (capacity & (capacity - 1)) != 0 ||
        spill_cap == 0 || entry_cap == 0)
        return false;
    size_t main_size = bare_main_block_size(capacity);
    size_t spill_size;
    size_t offset;
    size_t entry_bytes;
    if (main_size == 0 ||
        !checked_mul_size(spill_cap,
                          sizeof(uint64_t) + sizeof(uint32_t), &spill_size) ||
        !checked_add_size(main_size, spill_size, &offset) ||
        !checked_align_size(offset, _Alignof(ht_entry_t), &offset) ||
        !checked_mul_size(entry_cap, sizeof(ht_entry_t), &entry_bytes) ||
        !checked_add_size(offset, entry_bytes, &layout->total_size))
        return false;
    layout->main_size = main_size;
    layout->spill_size = spill_size;
    layout->entries_offset = offset;
    return true;
}

static uint32_t ht_inline_entry_capacity(size_t directory_capacity) {
    return directory_capacity < HT_INLINE_ENTRY_CAP
        ? (uint32_t)directory_capacity : HT_INLINE_ENTRY_CAP;
}

static bool ht_entry_return_to_block(ht_table_t *t) {
    uint32_t inline_cap = ht_inline_entry_capacity(t->bare.capacity);
    if (t->entries_in_block || t->entry_cap > inline_cap) return false;
    ht_block_layout_t layout;
    if (!ht_block_layout(t->bare.capacity, SPILL_INITIAL, inline_cap, &layout))
        return false;
    /* Directory growth can make the embedded reserve large enough again.
     * Preserve indices and free-list links; no remapping or allocation is
     * needed. At most 64 records move, so no deletion credit is required. */
    ht_entry_compact_cancel(t);
    ht_entry_t *embedded = (ht_entry_t *)(ht_table_block(t) + layout.entries_offset);
    memset(embedded, 0, (size_t)inline_cap * sizeof(*embedded));
    memcpy(embedded, t->entries, (size_t)t->entry_count * sizeof(*embedded));
    HT_WORK(metadata_initializations, inline_cap);
    HT_WORK(metadata_moves, t->entry_count);
    free(t->entries);
    t->entries = embedded;
    t->entry_cap = inline_cap;
    t->entries_in_block = true;
    return true;
}

static void ht_entry_compact_maybe_start(ht_table_t *t) {
    if (t->entry_compact || t->entries_in_block || t->entry_cap <= 1 ||
        t->bare.size > t->entry_cap / 4)
        return;
    uint32_t inline_cap = ht_inline_entry_capacity(t->bare.capacity);
    uint32_t target = t->entry_cap / 2;
    if (target < inline_cap) target = inline_cap;
    if (target >= t->entry_cap || t->bare.size > target) return;

    struct ht_entry_compact_state *state = calloc(1, sizeof(*state));
    if (!state) return;
    state->target_cap = target;
    state->low_free_head = VAL_NONE;
    state->low_free_tail = VAL_NONE;
    state->high_free_head = VAL_NONE;
    state->high_free_tail = VAL_NONE;
    t->entry_compact = state;
}

static size_t ht_entry_compact_lane_count(const ht_table_t *t) {
    size_t total = t->bare.capacity;
    if (total > SIZE_MAX - t->bare.spill_len) return SIZE_MAX;
    total += t->bare.spill_len;
    if (total > SIZE_MAX - t->bare.overflow_len) return SIZE_MAX;
    return total + t->bare.overflow_len;
}

static uint32_t *ht_entry_compact_lane_value(ht_table_t *t, size_t cursor) {
    ht_bare_t *b = &t->bare;
    if (cursor < b->capacity)
        return hpd_live(b->hash_pd[cursor]) ? &b->vals[cursor] : NULL;
    cursor -= b->capacity;
    if (cursor < b->spill_len) return &bare_spill_vals(b)[cursor];
    cursor -= b->spill_len;
    return cursor < b->overflow_len ? &overflow_vals(b)[cursor] : NULL;
}

static bool ht_entry_compact_finish(ht_table_t *t) {
    struct ht_entry_compact_state *state = t->entry_compact;
    uint32_t target = state->target_cap;
    uint32_t new_count = t->entry_count < target ? t->entry_count : target;
    uint32_t inline_cap = ht_inline_entry_capacity(t->bare.capacity);

    if (target <= inline_cap) {
        ht_block_layout_t layout;
        if (!ht_block_layout(t->bare.capacity, SPILL_INITIAL,
                             inline_cap, &layout))
            return false;
        ht_entry_t *embedded = (ht_entry_t *)(ht_table_block(t) +
                                               layout.entries_offset);
        memset(embedded, 0, (size_t)inline_cap * sizeof(*embedded));
        memcpy(embedded, t->entries, (size_t)new_count * sizeof(*embedded));
        HT_WORK(metadata_initializations, inline_cap);
        HT_WORK(metadata_moves, new_count);
        free(t->entries);
        t->entries = embedded;
        t->entry_cap = inline_cap;
        t->entries_in_block = true;
    } else {
        size_t bytes;
        if (!checked_mul_size(target, sizeof(*t->entries), &bytes))
            return false;
        ht_entry_t *entries = realloc(t->entries, bytes);
        if (!entries) return false;
        HT_WORK(metadata_moves, target);
        t->entries = entries;
        t->entry_cap = target;
    }
    t->entry_count = new_count;
    t->entry_free_head = state->low_free_head;
    free(state);
    t->entry_compact = NULL;
    return true;
}

/* Each successful mutation performs a fixed amount of scan/partition work.
 * Bulk deletion may donate one extra unit per removed entry.  The quarter-full
 * trigger and half-capacity target provide the same hysteresis as a dynamic
 * array: the final realloc/copy is linear but O(1) amortized, while index
 * remapping itself is incremental and never initiates a directory rebuild. */
static void ht_entry_compact_maintain(ht_table_t *t, size_t extra_work) {
    if (ht_entry_return_to_block(t)) return;
    ht_entry_compact_maybe_start(t);
    struct ht_entry_compact_state *state = t->entry_compact;
    if (!state) return;
    if (t->bare.size > state->target_cap) {
        ht_entry_compact_cancel(t);
        return;
    }

    size_t budget = HT_ENTRY_COMPACT_WORK;
    if (extra_work <= SIZE_MAX - budget) budget += extra_work;
    else budget = SIZE_MAX;
    if (state->rewind) {
        state->lane_cursor = 0;
        state->rewind = false;
    }

    while (budget-- != 0 && t->entry_compact) {
        HT_WORK(metadata_visits, 1);
        state = t->entry_compact;
        size_t lane_count = ht_entry_compact_lane_count(t);
        /* Removal may contract a packed auxiliary lane after this cursor has
         * visited it. Moved survivors are normalized by the removal path, so
         * clamping preserves progress without requiring a rescan. */
        if (state->lane_cursor > lane_count)
            state->lane_cursor = lane_count;
        if (state->low_free_head == VAL_NONE &&
            t->entry_free_head != VAL_NONE) {
            (void)ht_entry_compact_partition_one(t);
            continue;
        }
        if (state->lane_cursor < t->bare.capacity &&
            bare_main_live_count(&t->bare) == 0) {
            /* Keep lane coordinates stable, but charge one step for skipping
             * an empty directory. Spill-only reclamation must not cost O(C).
             * New high indices request rewind; rebuilds reset this cursor. */
            state->lane_cursor = t->bare.capacity;
            continue;
        }
        if (state->lane_cursor < lane_count) {
            uint32_t *value = ht_entry_compact_lane_value(
                t, state->lane_cursor++);
            if (value) ht_entry_compact_normalize(&t->bare, value);
            continue;
        }
        if (t->entry_free_head != VAL_NONE) {
            (void)ht_entry_compact_partition_one(t);
            continue;
        }
        if (state->rewind) break;
        if (!ht_entry_compact_finish(t)) break;
        ht_entry_compact_maybe_start(t);
    }
}

ht_table_t *ht_create(const ht_config_t *cfg,
                       ht_hash_fn hash_fn, ht_eq_fn eq_fn,
                       void *user_ctx) {
    return ht_create_with_arena(cfg, hash_fn, eq_fn, user_ctx, NULL);
}

ht_table_t *ht_create_with_arena(const ht_config_t *cfg,
 ht_hash_fn hash_fn, ht_eq_fn eq_fn,
 void *user_ctx, struct arena *arena) {
    if (!hash_fn) return NULL;

    ht_config_t c = default_cfg;
    if (cfg) c = *cfg;
    if (c.initial_capacity < 4) c.initial_capacity = 4;

    size_t cap = next_pow2(c.initial_capacity);
    uint32_t entry_cap = ht_inline_entry_capacity(cap);
    ht_block_layout_t layout;
    if (cap < c.initial_capacity || !bare_capacity_supported(cap) ||
        !ht_block_layout(cap, SPILL_INITIAL, entry_cap, &layout))
        return NULL;

    uint8_t *table_block = calloc(1, layout.total_size);
    if (!table_block) return NULL;
    HT_WORK(rebuild_visits, cap);
    HT_WORK(metadata_initializations, entry_cap);

    ht_table_t *t = calloc(1, sizeof(ht_table_t));
    if (!t) { free(table_block); return NULL; }

    t->entry_free_head = VAL_NONE;

    ht_bare_t *b = &t->bare;
    bare_main_block_init(b, table_block, cap);
    bare_set_standalone(b, false);

    b->spill_block = table_block + layout.main_size;
    b->spill_cap = SPILL_INITIAL;
    bare_set_spill_in_block(b, true);
    memset(bare_spill_vals(b), 0xFF, SPILL_INITIAL * sizeof(uint32_t));

    t->entries = (ht_entry_t *)(table_block + layout.entries_offset);
    t->entry_cap = entry_cap;
    t->entries_in_block = true;

    b->max_load_factor = (!(c.max_load_factor > 0)) ? 0.75 :
        (c.max_load_factor > 0.97) ? 0.97 : c.max_load_factor;
    b->min_load_factor = (c.min_load_factor >= 0) ? c.min_load_factor : 0.20;
    b->max_probe_dist = bare_normalize_max_probe_dist(c.max_probe_dist);
    bare_reset_shrink_countdown(b);

#ifndef DRAUGR_USE_MALLOC
    if (arena) {
        t->allocator = arena;
    }
#endif
#ifdef DRAUGR_USE_MALLOC
    (void)arena;
#endif

    t->hash_fn = hash_fn;
    t->eq_fn = eq_fn;
    t->user_ctx = user_ctx;

    return t;
}

static void ht_free_entries_by_record(ht_table_t *t) {
    size_t remaining = t->bare.size;
    for (uint32_t i = 0; i < t->entry_count && remaining != 0; ++i) {
        if (!t->entries[i].kv_ptr) continue;
        kv_free(t, &t->entries[i]);
        --remaining;
    }
}

static void ht_free_entries_by_lane(ht_table_t *t) {
    size_t main_remaining = bare_main_live_count(&t->bare);
    for (size_t i = 0;
         i < t->bare.capacity && main_remaining != 0; ++i) {
        if (!hpd_live(t->bare.hash_pd[i])) continue;
        uint32_t eidx = t->bare.vals[i];
        if (eidx < t->entry_count) kv_free(t, &t->entries[eidx]);
        --main_remaining;
    }
    for (size_t i = 0; i < t->bare.spill_len; ++i) {
        uint32_t eidx = bare_spill_vals(&t->bare)[i];
        if (eidx < t->entry_count) kv_free(t, &t->entries[eidx]);
    }
    for (size_t i = 0; i < t->bare.overflow_len; ++i) {
        uint32_t eidx = overflow_vals(&t->bare)[i];
        if (eidx < t->entry_count) kv_free(t, &t->entries[eidx]);
    }
}

static void ht_free_referenced_entries(ht_table_t *t) {
    if (t->bare.size == 0) return;
    /* An empty main lane costs no slots to visit: the lane walk skips it.
     * Count only lanes that cleanup would actually traverse. */
    size_t lane_bound = bare_main_live_count(&t->bare) != 0
        ? t->bare.capacity : 0;
    if (t->bare.spill_len > SIZE_MAX - lane_bound)
        lane_bound = SIZE_MAX;
    else
        lane_bound += t->bare.spill_len;
    if (t->bare.overflow_len > SIZE_MAX - lane_bound)
        lane_bound = SIZE_MAX;
    else
        lane_bound += t->bare.overflow_len;

    /* Both representations identify every live allocation. Choose the lower
     * traversal bound, even when the remaining record has a high index. */
    if ((size_t)t->entry_count <= lane_bound)
        ht_free_entries_by_record(t);
    else
        ht_free_entries_by_lane(t);
}

void ht_destroy(ht_table_t *t) {
  ht_assert_not_callback_reentry(t);
  if (!t) return;
  ht_entry_compact_cancel(t);
  ht_free_referenced_entries(t);
  if (!t->entries_in_block)
    free(t->entries);
  overflow_stash_release(&t->bare);
  if (!bare_spill_is_in_block(&t->bare))
    ht_owned_free(t->bare.allocator, t->bare.spill_block);
  free(ht_table_block(t));
  free(t);
}

void ht_clear(ht_table_t *t) {
  ht_assert_not_callback_reentry(t);
  if (!t) return;
  ht_entry_compact_cancel(t);
  ht_free_referenced_entries(t);
  ht_bare_clear(&t->bare);

  uint32_t inline_entry_cap = ht_inline_entry_capacity(t->bare.capacity);
  ht_block_layout_t layout;
  bool valid_layout = ht_block_layout(t->bare.capacity,
      SPILL_INITIAL, inline_entry_cap, &layout);
  if (!valid_layout) return; /* A valid table can never reach this branch. */

  if (!bare_spill_is_in_block(&t->bare)) {
    ht_owned_free(t->bare.allocator, t->bare.spill_block);
    t->bare.spill_block = ht_table_block(t) + layout.main_size;
    t->bare.spill_cap = SPILL_INITIAL;
    bare_set_spill_in_block(&t->bare, true);
  }
  memset(bare_spill_hash_pd(&t->bare), 0,
         t->bare.spill_cap * sizeof(uint64_t));
  memset(bare_spill_vals(&t->bare), 0xFF,
         t->bare.spill_cap * sizeof(uint32_t));

  if (!t->entries_in_block) {
    free(t->entries);
    t->entries = (ht_entry_t *)(ht_table_block(t) + layout.entries_offset);
    t->entry_cap = inline_entry_cap;
    t->entries_in_block = true;
  }
  memset(t->entries, 0, t->entry_cap * sizeof(ht_entry_t));
  HT_WORK(metadata_initializations, t->entry_cap);
  t->entry_count = 0;
  t->entry_free_head = VAL_NONE;
}

// ============================================================================
// High-Level Public API: Insert / Upsert / Unsert
// ============================================================================

struct ht_upsert_prepare_ctx {
    const void *key;
    size_t key_len;
    const void *value;
    size_t value_len;
};

static bool ht_prepare_upsert_match(ht_table_t *t, uint32_t eidx,
                                    void *opaque) {
    const struct ht_upsert_prepare_ctx *ctx = opaque;
    return replace_entry_kv(t, eidx, ctx->key, ctx->key_len,
                            ctx->value, ctx->value_len);
}

static ht_insert_result_t do_insert_with_hash(ht_table_t *t, uint64_t hash,
                                              const void *key, size_t key_len,
                                              const void *value, size_t value_len,
                                              int mode) {
    if (!t || !valid_kv_input(key, key_len, value, value_len))
        return HT_INSERT_FAILED;

    uint64_t h48 = hash & HASH_MASK;
    uint16_t hash_hi = (uint16_t)(hash >> 48);

    // Phase 1: Scan for existing entries (UPSERT/UNIQUE only)
    if (mode == INS_UPSERT) {
        struct ht_upsert_prepare_ctx ctx = {
            .key = key, .key_len = key_len,
            .value = value, .value_len = value_len,
        };
        ht_match_result_t matches = mutate_matching_entries(
            t, hash, key, key_len, NULL, 0, false,
            HT_MATCH_KEEP_FIRST, ht_prepare_upsert_match, &ctx);
        if (matches.failed) return HT_INSERT_FAILED;
        if (matches.found) {
            (void)ht_finish_delete(t, matches.removed, h48 >= 2,
                                   matches.main_tomb);
            ht_entry_compact_maintain(t, matches.removed);
            ++t->bare.mutation_epoch;
            return HT_INSERT_UPDATE;
        }
    } else if (mode == INS_UNIQUE) {
        struct hl_kv_scan_ctx ctx = {
            .t = t, .hash_hi = hash_hi, .key = key, .key_len = key_len,
            .value = value, .value_len = value_len,
        };
        ht_bare_find_all(&t->bare, hash, hl_kv_scan_cb, &ctx);
        if (ctx.kv_found) return HT_INSERT_UPDATE;
    }

    // Phase 2: Insert new entry
    ht_bare_t *b = &t->bare;
    /* Allocate the candidate before any allocating directory operation.  A
     * later failed rebuild can recycle it without changing membership or
     * reported directory capacity.  The saturation path below may still run
     * one in-place Zombie interval before attempting that rebuild. */
    uint32_t eidx = alloc_entry(t, hash_hi, key, key_len, value, value_len);
    if (eidx == VAL_NONE) return HT_INSERT_FAILED;

    size_t main_live = b->size - b->spill_len - b->overflow_len;
    if (h48 >= 2 && !bare_is_resizing(b) &&
        (double)(main_live + 1) / (double)b->capacity > b->max_load_factor) {
        size_t requested;
        if (!bare_insert_rebuild_capacity(b, &requested) ||
            !ht_rebuild_directory(t, requested, true)) {
            recycle_entry(t, eidx);
            return HT_INSERT_FAILED;
        }
    }

    /* Keep an actual empty main slot before placement. The candidate is not
     * yet visible to the directory, so this rebuild remains transactional. */
    main_live = b->size - b->spill_len - b->overflow_len;
    if (h48 >= 2 && main_live + b->tombstone_cnt >= b->capacity) {
        /* Before allocating a replacement directory, run one ordinary Zombie
         * interval. It can recover a slot but never initiates rebuild work
         * itself. */
        bare_zombie_step(b);
        ++b->mutation_epoch;
        main_live = b->size - b->spill_len - b->overflow_len;
        if (main_live + b->tombstone_cnt >= b->capacity) {
            size_t requested;
            bool prepared = bare_insert_rebuild_capacity(b, &requested) &&
                ht_rebuild_directory(t, requested, true);
            if (!prepared) {
                recycle_entry(t, eidx);
                return HT_INSERT_FAILED;
            }
        }
    }

    bool result;
    if (h48 < 2)
        result = bare_spill_insert(b, h48, eidx);
    else
        result = bare_rh_insert_bounded(b, h48, eidx);

    if (!result) recycle_entry(t, eidx);
    if (result) {
        if (h48 >= 2) bare_zombie_step(b);
        ht_entry_compact_maintain(t, 0);
        ++b->mutation_epoch;
    }
    return result ? HT_INSERT_OK : HT_INSERT_FAILED;
}

ht_insert_result_t ht_insert_with_hash(ht_table_t *t, uint64_t hash,
                                       const void *key, size_t key_len,
                                       const void *value, size_t value_len) {
    ht_assert_not_callback_reentry(t);
    return do_insert_with_hash(t, hash, key, key_len, value, value_len, INS_ALWAYS);
}

ht_insert_result_t ht_insert(ht_table_t *t, const void *key, size_t key_len,
                             const void *value, size_t value_len) {
    ht_assert_not_callback_reentry(t);
    if (!t || !valid_kv_input(key, key_len, value, value_len))
        return HT_INSERT_FAILED;
    return ht_insert_with_hash(t, ht_call_hash(t, key, key_len),
                               key, key_len, value, value_len);
}

ht_insert_result_t ht_upsert_with_hash(ht_table_t *t, uint64_t hash,
                                       const void *key, size_t key_len,
                                       const void *value, size_t value_len) {
    ht_assert_not_callback_reentry(t);
    return do_insert_with_hash(t, hash, key, key_len, value, value_len, INS_UPSERT);
}

ht_insert_result_t ht_upsert(ht_table_t *t, const void *key, size_t key_len,
                             const void *value, size_t value_len) {
    ht_assert_not_callback_reentry(t);
    if (!t || !valid_kv_input(key, key_len, value, value_len))
        return HT_INSERT_FAILED;
    return ht_upsert_with_hash(t, ht_call_hash(t, key, key_len),
                               key, key_len, value, value_len);
}

ht_insert_result_t ht_unsert_with_hash(ht_table_t *t, uint64_t hash,
                                        const void *key, size_t key_len,
                                        const void *value, size_t value_len) {
    ht_assert_not_callback_reentry(t);
    return do_insert_with_hash(t, hash, key, key_len, value, value_len, INS_UNIQUE);
}

ht_insert_result_t ht_unsert(ht_table_t *t, const void *key, size_t key_len,
                              const void *value, size_t value_len) {
    ht_assert_not_callback_reentry(t);
    if (!t || !valid_kv_input(key, key_len, value, value_len))
        return HT_INSERT_FAILED;
    return ht_unsert_with_hash(t, ht_call_hash(t, key, key_len),
                               key, key_len, value, value_len);
}

// ============================================================================
// High-Level Public API: Lookup
// ============================================================================

const void *ht_find(const ht_table_t *t, const void *key, size_t key_len,
                    size_t *out_value_len) {
    ht_assert_not_callback_reentry(t);
    if (!t || !valid_key_input(key, key_len)) return NULL;
    uint64_t hash = ht_call_hash((ht_table_t *)t, key, key_len);
    return ht_find_with_hash(t, hash, key, key_len, out_value_len);
}

const void *ht_find_with_hash(const ht_table_t *t, uint64_t hash,
                              const void *key, size_t key_len,
                              size_t *out_value_len) {
    ht_assert_not_callback_reentry(t);
    if (!t || !valid_key_input(key, key_len)) return NULL;

    struct hl_find_one_ctx ctx = {
        .t = t,
        .hash_hi = (uint16_t)(hash >> 48),
        .key = key,
        .key_len = key_len,
    };
    ht_bare_find_all(&t->bare, hash, hl_find_one_cb, &ctx);

	if (!ctx.found) return NULL;
	const ht_entry_t *e = &t->entries[ctx.eidx];
	if (out_value_len) *out_value_len = e->val_len;
	return ht_entry_val(e);
}

void ht_find_all(const ht_table_t *t, uint64_t hash,
                 ht_dup_callback cb, void *user_ctx) {
    ht_assert_not_callback_reentry(t);
    if (!t || !cb) return;
    struct hl_find_all_ctx ctx = {
        .t = t, .hash_hi = (uint16_t)(hash >> 48),
        .user_cb = cb, .user_ctx = user_ctx,
    };
    ht_bare_find_all(&t->bare, hash, hl_find_all_cb, &ctx);
}

void ht_find_key_all_with_hash(const ht_table_t *t, uint64_t hash,
                               const void *key, size_t key_len,
                               ht_dup_callback cb, void *user_ctx) {
    ht_assert_not_callback_reentry(t);
    if (!t || !valid_key_input(key, key_len) || !cb) return;
    struct hl_key_find_ctx ctx = {
        .t = t, .hash_hi = (uint16_t)(hash >> 48),
        .key = key, .key_len = key_len,
        .user_cb = cb, .user_ctx = user_ctx,
    };
    ht_bare_find_all(&t->bare, hash, hl_key_find_cb, &ctx);
}

void ht_find_key_all(const ht_table_t *t, const void *key, size_t key_len,
                     ht_dup_callback cb, void *user_ctx) {
    ht_assert_not_callback_reentry(t);
    if (!t || !valid_key_input(key, key_len) || !cb) return;
    uint64_t hash = ht_call_hash((ht_table_t *)t, key, key_len);
    ht_find_key_all_with_hash(t, hash, key, key_len, cb, user_ctx);
}

const void *ht_find_kv_with_hash(const ht_table_t *t, uint64_t hash,
                                 const void *key, size_t key_len,
                                 const void *value, size_t value_len,
                                 size_t *out_value_len) {
    ht_assert_not_callback_reentry(t);
    if (!t || !valid_kv_input(key, key_len, value, value_len)) return NULL;

    struct hl_kv_find_ctx ctx = {
        .t = t, .hash_hi = (uint16_t)(hash >> 48),
        .key = key, .key_len = key_len,
        .value = value, .value_len = value_len,
    };
    ht_bare_find_all(&t->bare, hash, hl_kv_find_cb, &ctx);

	if (!ctx.found) return NULL;
	const ht_entry_t *e = &t->entries[ctx.eidx];
	if (out_value_len) *out_value_len = e->val_len;
	return ht_entry_val(e);
}

const void *ht_find_kv(const ht_table_t *t, const void *key, size_t key_len,
                       const void *value, size_t value_len,
                       size_t *out_value_len) {
    ht_assert_not_callback_reentry(t);
    if (!t || !valid_kv_input(key, key_len, value, value_len)) return NULL;
    uint64_t hash = ht_call_hash((ht_table_t *)t, key, key_len);
    return ht_find_kv_with_hash(t, hash, key, key_len, value, value_len, out_value_len);
}

// ============================================================================
// High-Level Public API: Increment
// ============================================================================

struct ht_increment_prepare_ctx {
    int64_t delta;
    int64_t new_value;
};

static bool ht_prepare_increment_match(ht_table_t *t, uint32_t eidx,
                                       void *opaque) {
    struct ht_increment_prepare_ctx *ctx = opaque;
    int64_t value = ctx->delta;
    if (t->entries[eidx].val_len == sizeof(value)) {
        memcpy(&value, ht_entry_val(&t->entries[eidx]), sizeof(value));
        if (ctx->delta > 0 && value > INT64_MAX - ctx->delta)
            value = INT64_MAX;
        else if (ctx->delta < 0 && value < INT64_MIN - ctx->delta)
            value = INT64_MIN;
        else
            value += ctx->delta;
    }
    if (!update_entry_value(t, eidx, &value, sizeof(value))) return false;
    ctx->new_value = value;
    return true;
}

static int64_t do_inc_with_hash(ht_table_t *t, uint64_t hash,
                                const void *key, size_t key_len,
                                int64_t delta, bool *ok) {
    struct ht_increment_prepare_ctx ctx = {
        .delta = delta,
        .new_value = delta,
    };
    ht_match_result_t matches = mutate_matching_entries(
        t, hash, key, key_len, NULL, 0, false,
        HT_MATCH_KEEP_FIRST, ht_prepare_increment_match, &ctx);
    ht_insert_result_t result;
    if (matches.failed) {
        result = HT_INSERT_FAILED;
    } else if (matches.found) {
        (void)ht_finish_delete(t, matches.removed,
                               (hash & HASH_MASK) >= 2,
                               matches.main_tomb);
        ht_entry_compact_maintain(t, matches.removed);
        ++t->bare.mutation_epoch;
        result = HT_INSERT_UPDATE;
    } else {
        result = do_insert_with_hash(t, hash, key, key_len, &ctx.new_value,
                                     sizeof(ctx.new_value), INS_ALWAYS);
    }
    if (result == HT_INSERT_FAILED) {
        if (ok) *ok = false;
        return 0;
    }
    if (ok) *ok = true;
    return ctx.new_value;
}

int64_t ht_inc(ht_table_t *t, const void *key, size_t key_len, int64_t delta,
               bool *ok) {
    ht_assert_not_callback_reentry(t);
    if (!t || !valid_key_input(key, key_len)) {
        if (ok) *ok = false;
        return 0;
    }
    uint64_t hash = ht_call_hash(t, key, key_len);
    return do_inc_with_hash(t, hash, key, key_len, delta, ok);
}

int64_t ht_inc_with_hash(ht_table_t *t, uint64_t hash,
                          const void *key, size_t key_len, int64_t delta,
                          bool *ok) {
    ht_assert_not_callback_reentry(t);
    if (!t || !valid_key_input(key, key_len)) {
        if (ok) *ok = false;
        return 0;
    }

    return do_inc_with_hash(t, hash, key, key_len, delta, ok);
}

// ============================================================================
// High-Level Public API: Delete
// ============================================================================

/* A high-level table can return a small external spill lane to its embedded
 * reserve. Larger targets use the common transactional external repack. */
static bool ht_maybe_shrink_spill(ht_table_t *t) {
    ht_bare_t *b = &t->bare;
    if (bare_spill_is_in_block(b)) return false;
    uint32_t target = bare_spill_shrink_target(b);
    if (target == b->spill_cap) return false;

    if (b->spill_len > SPILL_INITIAL)
        return bare_repack_spill_external(b, target);

    size_t main_size = bare_main_block_size(b->capacity);
    if (main_size == 0)
        return false;

    uint8_t *inline_block = ht_table_block(t) + main_size;
    uint32_t *inline_values = (uint32_t *)(inline_block +
        SPILL_INITIAL * sizeof(uint64_t));
    memcpy(inline_block, bare_spill_hash_pd(b),
           (size_t)b->spill_len * sizeof(uint64_t));
    HT_WORK(spill_copies, b->spill_len);
    memset(inline_block + (size_t)b->spill_len * sizeof(uint64_t), 0,
           ((size_t)SPILL_INITIAL - b->spill_len) * sizeof(uint64_t));
    memset(inline_values, 0xff, SPILL_INITIAL * sizeof(*inline_values));
    memcpy(inline_values, bare_spill_vals(b),
           (size_t)b->spill_len * sizeof(*inline_values));

    ht_owned_free(b->allocator, b->spill_block);
    b->spill_block = inline_block;
    b->spill_cap = SPILL_INITIAL;
    bare_set_spill_in_block(b, true);
    return true;
}

/* Release external auxiliary arrays and restore the fixed embedded reserves.
 * The directory block stays in place: even total emptiness must not bypass
 * the shrink credit that pays for a possible subsequent regrowth. */
static void ht_reset_empty_aux(ht_table_t *t) {
    ht_bare_t *b = &t->bare;
    if (b->size != 0) return;
    ht_entry_compact_cancel(t);
    uint32_t inline_entry_cap = ht_inline_entry_capacity(b->capacity);
    if (bare_spill_is_in_block(b) && t->entries_in_block &&
        !b->overflow_block && b->spill_cap == SPILL_INITIAL &&
        t->entry_cap == inline_entry_cap)
        return;

    ht_block_layout_t layout;
    if (!ht_block_layout(b->capacity, SPILL_INITIAL,
                         inline_entry_cap, &layout))
        return;
    if (!t->entries_in_block) free(t->entries);
    if (!bare_spill_is_in_block(b)) ht_owned_free(b->allocator, b->spill_block);
    overflow_stash_release(b);
    b->spill_block = ht_table_block(t) + layout.main_size;
    b->spill_cap = SPILL_INITIAL;
    b->spill_len = 0;
    bare_set_spill_in_block(b, true);
    memset(bare_spill_hash_pd(b), 0, SPILL_INITIAL * sizeof(uint64_t));
    memset(bare_spill_vals(b), 0xff, SPILL_INITIAL * sizeof(uint32_t));
    t->entries = (ht_entry_t *)(ht_table_block(t) + layout.entries_offset);
    t->entry_cap = inline_entry_cap;
    t->entry_count = 0;
    t->entry_free_head = VAL_NONE;
    t->entries_in_block = true;
    memset(t->entries, 0, inline_entry_cap * sizeof(*t->entries));
    HT_WORK(metadata_initializations, inline_entry_cap);
    ++b->mutation_epoch;
}

/* A qualifying main-lane deletion made the whole high-level table empty.
 * Rebuild the fixed floor block directly instead of reinserting from the old
 * directory.  Spill-only deletion never reaches this path. */
static bool ht_reset_empty_directory(ht_table_t *t) {
    ht_bare_t *b = &t->bare;
    if (b->size != 0 || b->capacity <= 64 || bare_is_resizing(b))
        return false;
    ht_entry_compact_cancel(t);

    const size_t capacity = 64;
    const uint32_t inline_entry_cap = ht_inline_entry_capacity(capacity);
    ht_block_layout_t layout;
    if (!ht_block_layout(capacity, SPILL_INITIAL, inline_entry_cap, &layout))
        return false;
    uint8_t *new_block = calloc(1, layout.total_size);
    if (!new_block) return false;
    HT_WORK(rebuild_visits, capacity);
    HT_WORK(metadata_initializations, inline_entry_cap);

    ht_bare_t next = *b;
    bare_main_block_init(&next, new_block, capacity);
    memset(next.vals, 0xff, capacity * sizeof(uint32_t));
    next.tombstone_cnt = 0;
    next.spill_block = new_block + layout.main_size;
    next.spill_cap = SPILL_INITIAL;
    next.spill_len = 0;
    bare_set_spill_in_block(&next, true);
    memset(bare_spill_vals(&next), 0xff,
           SPILL_INITIAL * sizeof(uint32_t));
    next.overflow_block = NULL;
    next.overflow_len = 0;
    next.zombie_cursor = 0;
    bare_set_resizing(&next, false);
    bare_place_prophylactic_tombstones(&next);
    bare_reset_shrink_countdown(&next);

    if (!t->entries_in_block) free(t->entries);
    if (!bare_spill_is_in_block(b)) ht_owned_free(b->allocator, b->spill_block);
    free(ht_table_block(t));
    uint64_t mutation_epoch = b->mutation_epoch;
    overflow_stash_release(b);
    next.mutation_epoch = mutation_epoch + 1;
    *b = next;
    t->entries = (ht_entry_t *)(new_block + layout.entries_offset);
    t->entry_count = 0;
    t->entry_cap = inline_entry_cap;
    t->entry_free_head = VAL_NONE;
    t->entries_in_block = true;
    return true;
}

static bool ht_maybe_shrink(ht_table_t *t, bool directory_mutated) {
    ht_bare_t *b = &t->bare;
    /* Even an empty directory waits for credit: an eager floor reset can make
     * the next insert regrow O(old capacity) slots, once per oscillation.
     * Spill-only changes do not earn directory credit. */
    if (b->size == 0) {
        bool rebuilt = false;
        if (directory_mutated && bare_shrink_enabled(b) &&
            b->capacity > 64 && b->shrink_countdown == 0)
            rebuilt = ht_reset_empty_directory(t);
        /* Auxiliary storage is independent of the directory shrink decision
         * and should always return to its embedded baseline when empty. */
        ht_reset_empty_aux(t);
        /* Auxiliary cleanup neither replaces Zombie maintenance nor resets
         * directory credit. Only an actual rebuild suppresses the tick. */
        return rebuilt;
    }
    size_t main_live = bare_main_live_count(b);
    if (!directory_mutated || !bare_shrink_enabled(b) || b->capacity <= 64 ||
        b->shrink_countdown != 0 ||
        (double)main_live / (double)b->capacity >= b->min_load_factor)
        return false;
    size_t nonspill = bare_nonspill_count(b);
    size_t new_cap = b->capacity / 2;
    if (new_cap < 64 || nonspill >= new_cap ||
        (double)nonspill / (double)new_cap > b->max_load_factor)
        return false;
    while (new_cap > 64) {
        size_t smaller = new_cap / 2;
        if (nonspill >= smaller ||
            (double)nonspill / (double)smaller > b->max_load_factor)
            break;
        new_cap = smaller;
    }
    return ht_rebuild_directory(t, new_cap, true);
}

/* Keep all high-level deletion paths on the same credit and maintenance
 * protocol.  A bulk duplicate collapse earns one credit per removed
 * main/overflow record; spill-only removals only reclaim their own lane. */
static bool ht_finish_delete(ht_table_t *t, size_t removed,
                             bool directory_lane, size_t main_tomb) {
    if (directory_lane) bare_debit_shrink_countdown(&t->bare, removed);
    bool rebuilt = ht_maybe_shrink(t, directory_lane && removed != 0);
    if (removed && !directory_lane) {
        /* Spill removal shifts the logical origin of every overflow slot.
         * Preserve progress within overflow, or stop at its new start if
         * the cursor was still scanning the removed spill suffix. */
        struct ht_entry_compact_state *state = t->entry_compact;
        size_t overflow_start = t->bare.capacity + t->bare.spill_len;
        if (state && state->lane_cursor > overflow_start) {
            size_t past = state->lane_cursor - overflow_start;
            state->lane_cursor -= past < removed ? past : removed;
        }
        (void)ht_maybe_shrink_spill(t);
    }
    /* Match bare_finish_delete: a tombstone schedules the next interval,
     * regardless of which interval contains the deleted slot. */
    if (removed && !rebuilt && main_tomb != SIZE_MAX)
        bare_zombie_step(&t->bare);
    return rebuilt;
}

size_t ht_remove_with_hash(ht_table_t *t, uint64_t hash,
                            const void *key, size_t key_len) {
    ht_assert_not_callback_reentry(t);
    if (!t || !valid_key_input(key, key_len)) return 0;
    size_t main_tomb;
    size_t removed = remove_matching_entries(t, hash, key, key_len,
                                             NULL, 0, false, &main_tomb);
    (void)ht_finish_delete(t, removed, (hash & HASH_MASK) >= 2, main_tomb);
    if (removed) {
        ht_entry_compact_maintain(t, removed);
        ++t->bare.mutation_epoch;
    }
    return removed;
}

size_t ht_remove(ht_table_t *t, const void *key, size_t key_len) {
    ht_assert_not_callback_reentry(t);
    if (!t || !valid_key_input(key, key_len)) return 0;
    uint64_t hash = ht_call_hash(t, key, key_len);
    return ht_remove_with_hash(t, hash, key, key_len);
}

size_t ht_remove_kv_with_hash(ht_table_t *t, uint64_t hash,
                               const void *key, size_t key_len,
                               const void *value, size_t value_len) {
    ht_assert_not_callback_reentry(t);
    if (!t || !valid_kv_input(key, key_len, value, value_len)) return 0;
    size_t main_tomb;
    size_t removed = remove_matching_entries(t, hash, key, key_len,
                                             value, value_len, true,
                                             &main_tomb);
    (void)ht_finish_delete(t, removed, (hash & HASH_MASK) >= 2, main_tomb);
    if (removed) {
        ht_entry_compact_maintain(t, removed);
        ++t->bare.mutation_epoch;
    }
    return removed;
}

size_t ht_remove_kv(ht_table_t *t, const void *key, size_t key_len,
                    const void *value, size_t value_len) {
    ht_assert_not_callback_reentry(t);
    if (!t || !valid_kv_input(key, key_len, value, value_len)) return 0;
    uint64_t hash = ht_call_hash(t, key, key_len);
    return ht_remove_kv_with_hash(t, hash, key, key_len, value, value_len);
}

bool ht_remove_kv_one_with_hash(ht_table_t *t, uint64_t hash,
                                const void *key, size_t key_len,
                                const void *value, size_t value_len) {
    ht_assert_not_callback_reentry(t);
    if (!t || !valid_kv_input(key, key_len, value, value_len)) return false;

    ht_match_result_t match = mutate_matching_entries(
        t, hash, key, key_len, value, value_len, true,
        HT_MATCH_REMOVE_FIRST, NULL, NULL);
    if (!match.found) return false;
    assert(match.removed == 1 && !match.failed);
    (void)ht_finish_delete(t, 1, (hash & HASH_MASK) >= 2,
                           match.main_tomb);
    ht_entry_compact_maintain(t, 1);
    ++t->bare.mutation_epoch;
    return true;
}

bool ht_remove_kv_one(ht_table_t *t, const void *key, size_t key_len,
                      const void *value, size_t value_len) {
    ht_assert_not_callback_reentry(t);
    if (!t || !valid_kv_input(key, key_len, value, value_len)) return false;
    uint64_t hash = ht_call_hash(t, key, key_len);
    return ht_remove_kv_one_with_hash(t, hash, key, key_len, value, value_len);
}

// ============================================================================
// High-Level Public API: Repacking and Directory Rebuilding
// ============================================================================

static uint32_t compact_entry_capacity(size_t live, uint32_t inline_capacity) {
    size_t needed = live > inline_capacity ? live : inline_capacity;
    size_t rounded = next_pow2(needed);
    if (rounded < needed || rounded > UINT32_MAX) return UINT32_MAX;
    return (uint32_t)rounded;
}

typedef struct {
    ht_entry_t *new_entries;
    uint32_t new_entry_cap;
    uint32_t new_entry_count;
    const ht_entry_t *old_entries;
    uint32_t old_entry_count;
} ht_rebuild_entries_t;

static bool ht_rebuild_value(void *opaque, uint64_t h48,
                             uint32_t old_eidx, uint32_t *new_eidx) {
    (void)h48;
    ht_rebuild_entries_t *ctx = opaque;
    if (old_eidx == VAL_NONE || old_eidx >= ctx->old_entry_count ||
        !ctx->old_entries[old_eidx].kv_ptr ||
        ctx->new_entry_count >= ctx->new_entry_cap ||
        ctx->new_entry_count >= UINT32_MAX)
        return false;
    *new_eidx = ctx->new_entry_count++;
    ctx->new_entries[*new_eidx] = ctx->old_entries[old_eidx];
    HT_WORK(metadata_moves, 1);
    return true;
}

/* Automatic maintenance rebuilds only the probe directory.  Once an
 * auxiliary array outgrows its compact in-block reserve, retain it across
 * these rebuilds so main-lane churn cannot repeatedly copy unrelated entries. */
static bool ht_rebuild_directory(ht_table_t *t, size_t new_capacity,
                                 bool seed_tombs) {
    ht_bare_t *b = &t->bare;
    if (bare_is_resizing(b) || !bare_capacity_supported(new_capacity) ||
        (new_capacity & (new_capacity - 1)) != 0)
        return false;
    size_t main_live = b->size - b->spill_len - b->overflow_len;
    if (main_live >= new_capacity) return false;

    uint32_t inline_entry_cap = ht_inline_entry_capacity(new_capacity);
    ht_block_layout_t layout;
    if (!ht_block_layout(new_capacity, SPILL_INITIAL,
                         inline_entry_cap, &layout))
        return false;
    /* Preflight raw scratch before initializing the destination: no required
     * allocation may fail after linear work on an uncredited growth retry. */
    uint32_t *plan = NULL;
    if (new_capacity >= b->capacity) {
        plan = bare_alloc_build_plan(b->allocator, new_capacity);
        if (!plan) return false;
    }
    uint8_t *new_block = calloc(1, layout.total_size);
    if (!new_block) {
        ht_owned_free(b->allocator, plan);
        return false;
    }
    HT_WORK(rebuild_visits, new_capacity);
    HT_WORK(metadata_initializations, inline_entry_cap);

    ht_bare_t next = *b;
    bare_main_block_init(&next, new_block, new_capacity);
    memset(next.vals, 0xff, new_capacity * sizeof(uint32_t));
    next.size = b->spill_len;
    next.tombstone_cnt = 0;
    next.overflow_block = NULL;
    next.overflow_len = 0;
    next.zombie_cursor = 0;
    bare_set_resizing(&next, true);

    if (bare_spill_is_in_block(b)) {
        next.spill_block = new_block + layout.main_size;
        next.spill_cap = SPILL_INITIAL;
        memset(bare_spill_vals(&next), 0xff,
               SPILL_INITIAL * sizeof(uint32_t));
        memcpy(bare_spill_hash_pd(&next), bare_spill_hash_pd(b),
               b->spill_len * sizeof(uint64_t));
        memcpy(bare_spill_vals(&next), bare_spill_vals(b),
               b->spill_len * sizeof(uint32_t));
        bare_set_spill_in_block(&next, true);
    }

    ht_entry_t *new_entries = t->entries;
    if (t->entries_in_block) {
        if (t->entry_count > inline_entry_cap)
            goto fail;
        new_entries = (ht_entry_t *)(new_block + layout.entries_offset);
        memcpy(new_entries, t->entries,
               t->entry_count * sizeof(ht_entry_t));
        HT_WORK(metadata_moves, t->entry_count);
    }

    if (!bare_build_directory(b, &next, seed_tombs,
                              bare_identity_build_value, NULL, plan) ||
        next.size != b->size)
        goto fail;
    ht_owned_free(b->allocator, plan);
    bare_set_resizing(&next, false);
    bare_reset_shrink_countdown(&next);

    free(ht_table_block(t));
    uint64_t mutation_epoch = b->mutation_epoch;
    overflow_stash_release(b);
    next.mutation_epoch = mutation_epoch + 1;
    *b = next;
    t->entries = new_entries;
    if (t->entries_in_block)
        t->entry_cap = inline_entry_cap;
    if (t->entry_compact) {
        t->entry_compact->lane_cursor = 0;
        t->entry_compact->rewind = false;
    }
    return true;

fail:
    /* A late failure spent the deletion credits on O(C) initialization.
     * Growth failure earns no slack; only shrinking rearms the old budget. */
    if (new_capacity < b->capacity) bare_reset_shrink_countdown(b);
    ht_owned_free(b->allocator, plan);
    overflow_stash_release(&next);
    free(new_block);
    return false;
}

static bool ht_rebuild(ht_table_t *t, size_t new_capacity) {
    ht_bare_t *b = &t->bare;
    if (!bare_capacity_supported(new_capacity))
        return false;

    uint32_t inline_entry_cap = ht_inline_entry_capacity(new_capacity);
    uint32_t new_entry_cap = compact_entry_capacity(b->size, inline_entry_cap);
    if (new_entry_cap < b->size) return false;
    uint32_t new_spill_cap = b->spill_len > SPILL_INITIAL
        ? b->spill_len : SPILL_INITIAL;
    ht_block_layout_t layout;
    if (!ht_block_layout(new_capacity, SPILL_INITIAL, inline_entry_cap,
                         &layout))
        return false;

    uint8_t *new_block = calloc(1, layout.total_size);
    if (!new_block) return false;
    HT_WORK(rebuild_visits, new_capacity);
    HT_WORK(metadata_initializations, inline_entry_cap);

    bool new_spill_in_block = new_spill_cap <= SPILL_INITIAL;
    uint8_t *new_spill_block = new_spill_in_block
        ? new_block + layout.main_size : NULL;
    if (!new_spill_in_block) {
        new_spill_block = ht_owned_calloc(b->allocator, new_spill_cap,
                                          sizeof(uint64_t) + sizeof(uint32_t),
                                          _Alignof(uint64_t));
        if (!new_spill_block) {
            free(new_block);
            return false;
        }
    }
    uint32_t *new_spill_vals = (uint32_t *)(new_spill_block +
        new_spill_cap * sizeof(uint64_t));
    memset(new_spill_vals, 0xff, new_spill_cap * sizeof(uint32_t));

    bool new_entries_in_block = new_entry_cap <= inline_entry_cap;
    ht_entry_t *new_entries = new_entries_in_block
        ? (ht_entry_t *)(new_block + layout.entries_offset) : NULL;
    if (!new_entries_in_block) {
        size_t entry_bytes;
        if (!checked_mul_size(new_entry_cap, sizeof(*new_entries),
                              &entry_bytes)) {
            ht_owned_free(b->allocator, new_spill_in_block ? NULL : new_spill_block);
            free(new_block);
            return false;
        }
        new_entries = calloc(1, entry_bytes);
        if (!new_entries) {
            ht_owned_free(b->allocator, new_spill_in_block ? NULL : new_spill_block);
            free(new_block);
            return false;
        }
        HT_WORK(metadata_initializations, new_entry_cap);
    }

    ht_bare_t next = *b;
    bare_main_block_init(&next, new_block, new_capacity);
    memset(next.vals, 0xff, new_capacity * sizeof(uint32_t));
    next.size = 0;
    next.tombstone_cnt = 0;
    next.zombie_cursor = 0;
    next.spill_block = new_spill_block;
    next.spill_cap = new_spill_cap;
    next.spill_len = 0;
    bare_set_spill_in_block(&next, new_spill_in_block);
    next.overflow_block = NULL;
    next.overflow_len = 0;
    bare_set_resizing(&next, true);

    ht_rebuild_entries_t rebuild_entries = {
        .new_entries = new_entries,
        .new_entry_cap = new_entry_cap,
        .old_entries = t->entries,
        .old_entry_count = t->entry_count,
    };
    bool ok = true;
    if (bare_nonspill_count(b) == 0)
        bare_build_empty_directory(&next, true);
    else
        ok = bare_build_directory(b, &next, true, ht_rebuild_value,
                                  &rebuild_entries, NULL);
    for (size_t i = 0; i < b->spill_len && ok; ++i) {
        uint64_t h48 = hpd_hash(bare_spill_hash_pd(b)[i]);
        uint32_t new_eidx;
        ok = ht_rebuild_value(&rebuild_entries, h48,
                              bare_spill_vals(b)[i], &new_eidx) &&
            bare_spill_insert(&next, h48, new_eidx);
    }
    if (!ok || rebuild_entries.new_entry_count != b->size) {
        if (!new_entries_in_block) free(new_entries);
        if (!new_spill_in_block) ht_owned_free(b->allocator, new_spill_block);
        overflow_stash_release(&next);
        free(new_block);
        return false;
    }

    bare_set_resizing(&next, false);
    bare_reset_shrink_countdown(&next);

    ht_entry_compact_cancel(t);
    if (!t->entries_in_block) free(t->entries);
    if (!bare_spill_is_in_block(b))
        ht_owned_free(b->allocator, b->spill_block);
    free(ht_table_block(t));

    uint64_t mutation_epoch = b->mutation_epoch;
    overflow_stash_release(b);
    next.mutation_epoch = mutation_epoch + 1;
    *b = next;
    t->entries = new_entries;
    t->entry_count = rebuild_entries.new_entry_count;
    t->entry_cap = new_entry_cap;
    t->entry_free_head = VAL_NONE;
    t->entries_in_block = new_entries_in_block;
    return true;
}

static bool ht_repack_target(ht_table_t *t, double target_occupancy) {
    if (!t || bare_is_resizing(&t->bare)) return false;
    size_t capacity;
    if (!bare_repack_capacity(&t->bare, target_occupancy, &capacity))
        return false;
    return ht_rebuild(t, capacity);
}

bool ht_repack(ht_table_t *t, double target_occupancy) {
    ht_assert_not_callback_reentry(t);
    return ht_repack_target(t, target_occupancy);
}

// ============================================================================
// High-Level Public API: Iterator
// ============================================================================

ht_iter_t ht_iter_begin(const ht_table_t *t) {
    ht_assert_not_callback_reentry(t);
    return ht_bare_iter_begin(t ? &t->bare : NULL);
}

bool ht_iter_next(ht_table_t *t, ht_iter_t *iter,
                  const void **out_key, size_t *out_key_len,
                  const void **out_value, size_t *out_value_len) {
    ht_assert_not_callback_reentry(t);
    if (!t || !iter) return false;

    uint64_t hash;
    uint32_t val;

	while (ht_bare_iter_next(&t->bare, iter, &hash, &val)) {
		if (val == VAL_NONE) continue;
		const ht_entry_t *e = &t->entries[val];
		if (out_key) *out_key = ht_entry_key(e);
		if (out_key_len) *out_key_len = e->key_len;
		if (out_value) *out_value = ht_entry_val(e);
		if (out_value_len) *out_value_len = e->val_len;
		return true;
	}

    return false;
}

// ============================================================================
// High-Level Public API: Statistics
// ============================================================================

void ht_stats(const ht_table_t *t, ht_stats_t *out_stats) {
    ht_assert_not_callback_reentry(t);
    if (!t || !out_stats) return;
    ht_bare_stats(&t->bare, out_stats);
}


size_t ht_size(const ht_table_t *t) {
    ht_assert_not_callback_reentry(t);
    if (!t) return 0;
    return t->bare.size;
}

size_t ht_table_resident_bytes(const ht_table_t *t) {
    ht_assert_not_callback_reentry(t);
    if (!t) return 0;
    ht_block_layout_t layout;
    if (!ht_block_layout(t->bare.capacity, SPILL_INITIAL,
                         ht_inline_entry_capacity(t->bare.capacity), &layout))
        return SIZE_MAX;
    size_t bytes;
    if (!checked_add_size(sizeof(*t), layout.total_size, &bytes))
        return SIZE_MAX;
    size_t extra;
    if (!bare_spill_is_in_block(&t->bare)) {
        if (!checked_mul_size(t->bare.spill_cap,
                              sizeof(uint64_t) + sizeof(uint32_t), &extra) ||
            !checked_add_size(bytes, extra, &bytes))
            return SIZE_MAX;
    }
    if (t->bare.overflow_block) {
        extra = HT_OVERFLOW_STASH_CAP *
                (sizeof(uint64_t) + sizeof(uint32_t));
        if (!checked_add_size(bytes, extra, &bytes)) return SIZE_MAX;
    }
    if (!t->entries_in_block) {
        if (!checked_mul_size(t->entry_cap, sizeof(ht_entry_t), &extra) ||
            !checked_add_size(bytes, extra, &bytes))
            return SIZE_MAX;
    }
    if (t->entry_compact &&
        !checked_add_size(bytes, sizeof(*t->entry_compact), &bytes))
        return SIZE_MAX;
    for (uint32_t i = 0; i < t->entry_count; ++i) {
        const ht_entry_t *entry = &t->entries[i];
        if (!entry->kv_ptr) continue;
        if (!kv_allocation_size(entry->key_len, entry->val_len, &extra) ||
            !checked_add_size(bytes, extra, &bytes))
            return SIZE_MAX;
    }
    return bytes;
}

static void ht_dump_live_entry(FILE *stream, const ht_table_t *t,
                               const char *lane, size_t index, uint64_t h48,
                               uint32_t eidx, size_t distance,
                               bool show_distance) {
    if (eidx == VAL_NONE || eidx >= t->entry_count ||
        !t->entries[eidx].kv_ptr) {
        fprintf(stream, "  %s[%zu]: hash48=0x%012" PRIx64
                        " eidx=%" PRIu32 " [INVALID]",
                lane, index, h48, eidx);
        if (show_distance) fprintf(stream, " dist=%zu", distance);
        fputc('\n', stream);
        return;
    }
    const ht_entry_t *entry = &t->entries[eidx];
    uint64_t full_hash = ((uint64_t)entry->hash_hi << 48) | h48;
    fprintf(stream, "  %s[%zu]: hash=0x%016" PRIx64
                    " eidx=%" PRIu32,
            lane, index, full_hash, eidx);
    if (show_distance) fprintf(stream, " dist=%zu", distance);
    fprintf(stream, " klen=%" PRIu16 " vlen=%" PRIu32 " kv=%p\n",
            entry->key_len, entry->val_len, (void *)entry->kv_ptr);
}

void ht_dump_stream(const ht_table_t *t, uint64_t hash, size_t count,
                    FILE *stream) {
    ht_assert_not_callback_reentry(t);
    if (!t || !stream) return;
    const ht_bare_t *b = &t->bare;
    uint64_t h48 = hash & HASH_MASK;
    size_t start = h48 & (b->capacity - 1);
    if (count > b->capacity) count = b->capacity;
    fprintf(stream, "Dump for hash=0x%016" PRIx64
                    ", ideal_idx=%zu:\n", hash, start);
    fprintf(stream, "  Main lane (%zu slots):\n", count);
    for (size_t i = 0; i < count; ++i) {
        size_t slot = (start + i) & (b->capacity - 1);
        uint64_t word = b->hash_pd[slot];
        if (hpd_live(word)) {
            ht_dump_live_entry(stream, t, "main", slot, hpd_hash(word),
                               b->vals[slot],
                               hpd_distance(word, slot, b->capacity), true);
        } else if (hpd_tomb(word)) {
            fprintf(stream, "  main[%zu]: TOMB home=%zu\n", slot,
                    bare_tomb_home(b, slot));
        } else {
            fprintf(stream, "  main[%zu]: EMPTY\n", slot);
        }
    }
    fprintf(stream, "  Spill lane (%" PRIu32 " entries):\n", b->spill_len);
    for (size_t i = 0; i < b->spill_len; ++i)
        ht_dump_live_entry(stream, t, "spill", i,
                           hpd_hash(bare_spill_hash_pd_const(b)[i]),
                           bare_spill_vals_const(b)[i], 0, false);
    fprintf(stream, "  Overflow lane (%u entries):\n",
            (unsigned)b->overflow_len);
    for (size_t i = 0; i < b->overflow_len; ++i)
        ht_dump_live_entry(stream, t, "overflow", i,
                           hpd_hash(overflow_hash_pd_const(b)[i]),
                           overflow_vals_const(b)[i], 0, false);
}

void ht_dump(const ht_table_t *t, uint64_t hash, size_t count) {
    ht_dump_stream(t, hash, count, stdout);
}

// ============================================================================
// High-Level Public API: Invariant Checker
// ============================================================================

static const char *ht_mark_free_list(const ht_table_t *t, uint32_t head,
                                     uint8_t *marks, uint32_t lower,
                                     uint32_t upper, const uint32_t *tail) {
    size_t count = 0;
    uint32_t last = VAL_NONE;
    while (head != VAL_NONE) {
        if (head >= t->entry_count) return "entry free list has an invalid index";
        if (head < lower || head >= upper)
            return "entry free list violates its compaction partition";
        if (t->entries[head].kv_ptr)
            return "entry free list contains a live allocation";
        if (marks[head] != 0)
            return "entry record occurs in more than one location";
        marks[head] = 2;
        if (++count > t->entry_count) return "entry free list contains a cycle";
        last = head;
        head = t->entries[head].val_len;
    }
    /* Reuse this traversal: cancellation trusts the cached tail when joining
     * lists. Compare indices, never dereference an unchecked cached endpoint. */
    if (tail && *tail != last) return "entry free list has an inconsistent tail";
    return NULL;
}

const char *ht_check_invariants(const ht_table_t *t) {
    ht_assert_not_callback_reentry(t);
    if (!t) return "table is NULL";
    const char *bare_error = ht_bare_check_invariants(&t->bare);
    if (bare_error) return bare_error;
    if (!t->entries || t->entry_count > t->entry_cap)
        return "entry-array bounds are invalid";
    if (t->entries_in_block && t->entry_compact)
        return "embedded entries have external compaction state";
    if (t->entry_compact) {
        const struct ht_entry_compact_state *state = t->entry_compact;
        if (state->target_cap == 0 || state->target_cap >= t->entry_cap ||
            state->lane_cursor > ht_entry_compact_lane_count(t))
            return "entry compaction state is invalid";
    }

    uint8_t *marks = calloc(t->entry_count ? t->entry_count : 1,
                            sizeof(*marks));
    if (!marks) return "invariant check unavailable: out of memory";

    size_t referenced = 0;
    for (size_t i = 0; i < t->bare.capacity; ++i) {
        if (!hpd_live(t->bare.hash_pd[i])) continue;
        uint32_t eidx = t->bare.vals[i];
        if (eidx >= t->entry_count || !t->entries[eidx].kv_ptr)
            { free(marks); return "main slot references an invalid entry"; }
        if (marks[eidx] != 0)
            { free(marks); return "entry record has duplicate lane references"; }
        marks[eidx] = 1;
        ++referenced;
    }
    for (size_t i = 0; i < t->bare.spill_len; ++i) {
        uint32_t eidx = bare_spill_vals_const(&t->bare)[i];
        if (eidx >= t->entry_count || !t->entries[eidx].kv_ptr)
            { free(marks); return "spill slot references an invalid entry"; }
        if (marks[eidx] != 0)
            { free(marks); return "entry record has duplicate lane references"; }
        marks[eidx] = 1;
        ++referenced;
    }
    for (size_t i = 0; i < t->bare.overflow_len; ++i) {
        uint32_t eidx = overflow_vals_const(&t->bare)[i];
        if (eidx >= t->entry_count || !t->entries[eidx].kv_ptr)
            { free(marks); return "overflow slot references an invalid entry"; }
        if (marks[eidx] != 0)
            { free(marks); return "entry record has duplicate lane references"; }
        marks[eidx] = 1;
        ++referenced;
    }
    if (referenced != t->bare.size) {
        free(marks);
        return "entry reference count does not match table size";
    }

    const char *error = ht_mark_free_list(
        t, t->entry_free_head, marks, 0, t->entry_count, NULL);
    if (!error && t->entry_compact) {
        error = ht_mark_free_list(t, t->entry_compact->low_free_head,
                                  marks, 0, t->entry_compact->target_cap,
                                  &t->entry_compact->low_free_tail);
        if (!error)
            error = ht_mark_free_list(t, t->entry_compact->high_free_head,
                                      marks, t->entry_compact->target_cap,
                                      t->entry_count,
                                      &t->entry_compact->high_free_tail);
    }
    if (error) { free(marks); return error; }
    for (uint32_t i = 0; i < t->entry_count; ++i) {
        if (t->entries[i].kv_ptr && marks[i] != 1) {
            free(marks);
            return "live entry is not referenced exactly once";
        }
        if (!t->entries[i].kv_ptr && marks[i] != 2) {
            free(marks);
            return "free entry is not listed exactly once";
        }
    }

    uintptr_t alignment_mask = _Alignof(max_align_t) - 1;
    for (size_t i = 0; i < t->entry_count; ++i) {
        const ht_entry_t *entry = &t->entries[i];
        if (!entry->kv_ptr) continue;
        if (((uintptr_t)entry->kv_ptr & alignment_mask) != 0 ||
            ((uintptr_t)ht_entry_val(entry) & alignment_mask) != 0)
            { free(marks); return "entry key/value storage is misaligned"; }
    }
    free(marks);
    return NULL;
}
