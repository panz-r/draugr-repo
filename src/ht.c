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
 *      Current public API (ht_insert, ht_find, etc.) unchanged.
 *
 * SoA probe layout (both layers):
 *   hash_pd[i] — uint64_t: lower 48 bits = hash, upper 16 bits = probe_dist
 *   vals[i]    — uint32_t: live value, or low 32 bits of a tombstone's home
 *
 * Sentinels:
 *   hash_pd lower 48 bits == 0  →  unoccupied
 *   hash_pd lower 48 bits == 1  →  tombstone
 *   hash_pd lower 48 bits >= 2  →  live entry
 *
 * Hash values 0 and 1 (lower 48 bits) are reserved.  Entries whose hash
 * falls in this range go to a small "spill lane" instead of the main table.
 */

#include "draugr/ht_internal.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

// ============================================================================
// Constants
// ============================================================================

static const ht_config_t default_cfg = {
    .initial_capacity = 64,
    .max_load_factor = 0.75,
    .min_load_factor = 0.20,
    .tomb_threshold = 0.20,
    .zombie_window = 16,
    .max_probe_dist = 255,
};

static bool ht_rebuild(ht_table_t *t, size_t new_capacity);

#define INS_UPSERT 0
#define INS_ALWAYS 1
#define INS_UNIQUE 2

static size_t bare_main_block_size(size_t capacity) {
    size_t elem = sizeof(uint64_t) + sizeof(uint32_t);
    if (capacity > SIZE_MAX / elem) return 0;
    return capacity * elem;
}

static void bare_main_block_init(ht_bare_t *b, uint8_t *block, size_t capacity) {
    b->main_block = block;
    b->hash_pd = (uint64_t *)block;
    b->vals = (uint32_t *)(block + capacity * sizeof(uint64_t));
    b->capacity = capacity;
}

static uint8_t *bare_alloc_main_block(size_t capacity) {
    size_t sz = bare_main_block_size(capacity);
    if (sz == 0) return NULL;
    uint8_t *block = calloc(1, sz);
    if (!block) return NULL;
    memset(block + capacity * sizeof(uint64_t), 0xFF, capacity * sizeof(uint32_t));
    return block;
}

// ============================================================================
// Bare Internal: Compute X
// ============================================================================

double bare_compute_x(const ht_bare_t *t) {
    double lf = (double)t->size / (double)t->capacity;
    if (lf >= 1.0) return (double)t->capacity;
    if (lf < 0.01) return 1.0;
    return 1.0 / (1.0 - lf);
}

// ============================================================================
// Bare Internal: Spill Lane
// ============================================================================

bool bare_spill_grow(ht_bare_t *t) {
    size_t old_cap = t->spill_cap;
    if (old_cap > SIZE_MAX / 2) return false;
    size_t new_cap = old_cap ? old_cap * 2 : SPILL_INITIAL;

    const size_t entry_bytes = sizeof(uint64_t) + sizeof(uint32_t);
    if (new_cap > SIZE_MAX / entry_bytes)
        return false;
    size_t new_size = new_cap * entry_bytes;
    uint8_t *new_block = malloc(new_size);
    if (!new_block) return false;

  if (old_cap > 0) {
    uint64_t *old_hash_pd = (uint64_t*)t->spill_block;
    uint32_t *old_vals = (uint32_t*)(t->spill_block + old_cap * sizeof(uint64_t));

    memcpy(new_block, old_hash_pd, old_cap * sizeof(uint64_t));
    memset(new_block + old_cap * sizeof(uint64_t), 0, (new_cap - old_cap) * sizeof(uint64_t));

    uint32_t *new_vals = (uint32_t*)(new_block + new_cap * sizeof(uint64_t));
    memcpy(new_vals, old_vals, old_cap * sizeof(uint32_t));
    memset(new_vals + old_cap, 0xFF, (new_cap - old_cap) * sizeof(uint32_t));

    if (!t->spill_in_block)
      free(t->spill_block);
  } else {
        memset(new_block, 0, new_cap * sizeof(uint64_t));
        memset(new_block + new_cap * sizeof(uint64_t), 0xFF, new_cap * sizeof(uint32_t));
    }

  t->spill_block = new_block;
  t->spill_hash_pd = (uint64_t*)new_block;
  t->spill_vals = (uint32_t*)(new_block + new_cap * sizeof(uint64_t));
  t->spill_cap = new_cap;
  t->spill_in_block = false;
  return true;
}

bool bare_spill_insert(ht_bare_t *t, uint64_t h48, uint32_t val) {
    if (t->spill_len >= t->spill_cap) {
        if (!bare_spill_grow(t)) return false;
    }
    t->spill_hash_pd[t->spill_len] = hpd_pack(h48, 0);
    t->spill_vals[t->spill_len] = val;
    t->spill_len++;
    t->size++;
    return true;
}

bool bare_spill_find(const ht_bare_t *t, uint64_t h48, uint32_t *out_val) {
    for (size_t i = 0; i < t->spill_len; i++) {
        if (hpd_hash(t->spill_hash_pd[i]) == h48) {
            if (out_val) *out_val = t->spill_vals[i];
            return true;
        }
    }
    return false;
}

void bare_spill_find_all(const ht_bare_t *t, uint64_t h48,
                         ht_bare_callback cb, void *user_ctx) {
    for (size_t i = 0; i < t->spill_len; i++) {
        if (hpd_hash(t->spill_hash_pd[i]) == h48) {
            if (!cb(t->spill_vals[i], user_ctx))
                return;
        }
    }
}

size_t bare_spill_remove(ht_bare_t *t, uint64_t h48) {
    size_t write = 0;
    size_t old_len = t->spill_len;
    for (size_t read = 0; read < old_len; ++read) {
        if (hpd_hash(t->spill_hash_pd[read]) == h48) continue;
        if (write != read) {
            t->spill_hash_pd[write] = t->spill_hash_pd[read];
            t->spill_vals[write] = t->spill_vals[read];
        }
        ++write;
    }
    size_t removed = old_len - write;
    t->spill_len = write;
    t->size -= removed;
    for (; write < old_len; ++write) {
        t->spill_hash_pd[write] = HASH_EMPTY;
        t->spill_vals[write] = VAL_NONE;
    }
    return removed;
}

bool bare_spill_remove_val(ht_bare_t *t, uint64_t h48, uint32_t val) {
    for (size_t i = 0; i < t->spill_len; i++) {
        if (hpd_hash(t->spill_hash_pd[i]) == h48 && t->spill_vals[i] == val) {
            memmove(&t->spill_hash_pd[i], &t->spill_hash_pd[i + 1],
                    (t->spill_len - i - 1) * sizeof(uint64_t));
            memmove(&t->spill_vals[i], &t->spill_vals[i + 1],
                    (t->spill_len - i - 1) * sizeof(uint32_t));
            t->spill_len--;
            t->spill_hash_pd[t->spill_len] = HASH_EMPTY;
            t->spill_vals[t->spill_len] = VAL_NONE;
            t->size--;
            return true;
        }
    }
    return false;
}

// ============================================================================
// Bare Internal: Robin-Hood Insert (always-add)
// ============================================================================


static bool overflow_stash_insert(ht_bare_t *t, uint64_t h48, uint32_t val) {
 if (t->overflow_len >= HT_OVERFLOW_STASH_CAP) return false;
 t->overflow_hash_pd[t->overflow_len] = hpd_pack(h48, 0);
 t->overflow_vals[t->overflow_len] = val;
 t->overflow_len++;
 t->size++;
 return true;
}

static bool overflow_stash_remove_val(ht_bare_t *t, uint64_t h48, uint32_t val) {
 for (size_t i = 0; i < t->overflow_len; i++) {
  if (hpd_hash(t->overflow_hash_pd[i]) == h48 && t->overflow_vals[i] == val) {
   t->overflow_len--;
   t->overflow_hash_pd[i] = t->overflow_hash_pd[t->overflow_len];
   t->overflow_vals[i] = t->overflow_vals[t->overflow_len];
   t->size--;
   return true;
  }
 }
 return false;
}

static size_t overflow_stash_remove(ht_bare_t *t, uint64_t h48) {
 size_t w = 0;
 for (size_t i = 0; i < t->overflow_len; i++) {
  if (hpd_hash(t->overflow_hash_pd[i]) == h48) {
   t->size--;
   continue;
  }
  if (i != w) {
   t->overflow_hash_pd[w] = t->overflow_hash_pd[i];
   t->overflow_vals[w] = t->overflow_vals[i];
  }
  w++;
 }
 size_t removed = t->overflow_len - w;
 t->overflow_len = w;
 return removed;
}

static bool bare_rebuild(ht_bare_t *t, size_t capacity, bool seed_tombs);

/* Automatic rebuilds must allow every overflow entry to return to the main
 * table, as well as the pending insertion and an empty-slot reserve. Explicit
 * resize requests continue to use their caller-selected capacity. */
static bool bare_insert_capacity(const ht_bare_t *t, size_t minimum,
                                  size_t *capacity) {
    size_t entries = t->size - t->spill_len;
    if (entries > SIZE_MAX - 2) return false;
    size_t required = entries + 2;
    if (required < minimum) required = minimum;
    size_t rounded = next_pow2(required);
    if (rounded < required || bare_main_block_size(rounded) == 0) return false;
    *capacity = rounded;
    return true;
}

/* Reserve an actual empty slot before swapping any live entries. A tombstone
 * is not necessarily usable by this key: its logical home may precede ours. */
static bool bare_prepare_insert(ht_bare_t *t) {
    size_t main_live = t->size - t->spill_len - t->overflow_len;
    if (main_live + t->tombstone_cnt < t->capacity) return true;
    if (t->resizing) return false;
    size_t capacity;
    if (!bare_insert_capacity(t, t->capacity, &capacity)) return false;
    return bare_rebuild(t, capacity, false);
}

static bool bare_rh_insert_core(ht_bare_t *t, uint64_t hash, uint32_t value,
                                bool use_stash) {
    if (!bare_prepare_insert(t)) return false;
    size_t mask = t->capacity - 1;
    size_t slot = hash & mask;
    size_t distance = 0;
    for (size_t steps = 0; steps < t->capacity; ++steps) {
        if (use_stash && t->max_probe_dist &&
            distance > t->max_probe_dist) {
            if (overflow_stash_insert(t, hash, value)) return true;
            /* Continue from this position with the displaced entry. Neither
             * stash exhaustion nor a long run requires another allocation. */
            t->overflow_violated = true;
            use_stash = false;
        }
        uint64_t word = t->hash_pd[slot];
        if (hpd_empty(word) ||
            (hpd_tomb(word) &&
             distance >= ((slot - bare_tomb_home(t, slot)) & mask))) {
            if (hpd_tomb(word)) --t->tombstone_cnt;
            t->hash_pd[slot] = hpd_pack(hash, distance);
            t->vals[slot] = value;
            ++t->size;
            return true;
        }
        if (hpd_live(word) &&
            hpd_distance(word, slot, t->capacity) < distance) {
            uint32_t displaced = t->vals[slot];
            t->hash_pd[slot] = hpd_pack(hash, distance);
            t->vals[slot] = value;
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
// Bare Internal: Delete Compact / Backward Shift
// ============================================================================

bool bare_verify_ideal_safe(const ht_bare_t *t, size_t idx, size_t len) {
    size_t cap_mask = t->capacity - 1;
    size_t write_offset = 0;
    for (size_t i = 0; i < len; i++) {
        size_t pos = (idx + 1 + i) & cap_mask;
        uint64_t hpd = t->hash_pd[pos];
        if (!hpd_live(hpd)) continue;

        size_t target = (idx + write_offset) & cap_mask;
        size_t ideal = hpd_hash(hpd) & cap_mask;
        if (ideal > target && (ideal - target) < t->capacity / 2)
            return false;

        size_t shift = (i + 1) - write_offset;
        if (shift > hpd_distance(hpd, pos, t->capacity))
            return false;

        write_offset++;
    }
    return true;
}

void bare_commit_backward_shift(ht_bare_t *t, size_t idx, size_t len) {
    size_t cap_mask = t->capacity - 1;
    size_t write_offset = 0;
    for (size_t i = 0; i < len; i++) {
        size_t read_pos = (idx + 1 + i) & cap_mask;
        uint64_t hpd = t->hash_pd[read_pos];

        if (hpd_live(hpd)) {
            size_t write_pos = (idx + write_offset) & cap_mask;
            size_t shift = (i + 1) - write_offset;
            t->hash_pd[write_pos] = hpd_pack(hpd_hash(hpd), hpd_distance(hpd, read_pos, t->capacity) - shift);
            t->vals[write_pos] = t->vals[read_pos];
            write_offset++;
        } else {
            t->tombstone_cnt--;
        }
        t->hash_pd[read_pos] = HASH_EMPTY;
        t->vals[read_pos] = VAL_NONE;
    }
    t->tombstone_cnt--;
}

void bare_delete_compact(ht_bare_t *t, size_t idx) {
    /* In Zombie mode, redistribution owns tombstone retirement. Immediate
     * backshifting would remove useful primitives before their scheduled age. */
    if (t->zombie_window) return;
    size_t cap_mask = t->capacity - 1;

    size_t chain_len = 0;
    size_t live_count = 0;
    bool ends_at_empty = false;

    size_t scan = (idx + 1) & cap_mask;
    for (size_t steps = 0; steps < BSHIFT_CAP; steps++) {
        uint64_t hpd = t->hash_pd[scan];

        if (hpd_empty(hpd)) { ends_at_empty = true; break; }
        if (hpd_tomb(hpd)) {
            chain_len++;
            scan = (scan + 1) & cap_mask;
            continue;
        }
        if (hpd_pd(hpd) == 0) break;
        live_count++;
        chain_len++;
        scan = (scan + 1) & cap_mask;
    }

    if (ends_at_empty && live_count > 0 &&
        bare_verify_ideal_safe(t, idx, chain_len)) {
        bare_commit_backward_shift(t, idx, chain_len);
    }
}

// ============================================================================
// Bare Internal: Zombie Step
// ============================================================================

static size_t bare_primitive_spacing(const ht_bare_t *t) {
    /* Freeze geometry between resizes; actual occupancy may be lower. */
    double load = t->max_load_factor;
    if (!(load > 0.0 && load < 1.0)) load = 0.75;
    double spacing = ceil(C_P_DEFAULT / (1.0 - load));
    if (spacing >= (double)t->capacity) return t->capacity;
    return (size_t)spacing;
}

static void bare_empty_slot(ht_bare_t *t, size_t slot) {
    t->hash_pd[slot] = HASH_EMPTY;
    t->vals[slot] = VAL_NONE;
}

/* Insert a logical primitive, not a tombstone at an arbitrary physical slot.
 * A displaced live entry stays in the main table; this maintenance operation
 * never changes size, payload ownership, or the overflow lane. */
static void bare_insert_primitive(ht_bare_t *t, size_t home) {
    size_t used = t->size - t->spill_len - t->overflow_len + t->tombstone_cnt;
    if (used >= t->capacity - 1) return; /* Keep insertion's empty-slot reserve. */
    size_t mask = t->capacity - 1;
    size_t slot = home;
    size_t distance = 0;
    uint64_t hash = home;
    uint32_t value = 0;
    bool primitive = true;
    for (size_t steps = 0; steps < t->capacity; ++steps) {
        uint64_t word = t->hash_pd[slot];
        if (hpd_empty(word) ||
            (hpd_tomb(word) &&
             distance >= ((slot - bare_tomb_home(t, slot)) & mask))) {
            if (hpd_tomb(word)) --t->tombstone_cnt;
            if (primitive) {
                bare_set_tomb(t, slot, home);
                ++t->tombstone_cnt;
            } else {
                t->hash_pd[slot] = hpd_pack(hash, distance);
                t->vals[slot] = value;
                if (t->max_probe_dist && distance > t->max_probe_dist)
                    t->overflow_violated = true;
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
                t->hash_pd[slot] = hpd_pack(hash, distance);
                t->vals[slot] = value;
                if (t->max_probe_dist && distance > t->max_probe_dist)
                    t->overflow_violated = true;
            }
            hash = hpd_hash(word);
            value = old_value;
            distance = hpd_distance(word, slot, t->capacity);
        }
        slot = (slot + 1) & mask;
        ++distance;
    }
}

void bare_zombie_step(ht_bare_t *t) {
    if (!t->zombie_window || t->resizing || !t->capacity) return;
    size_t spacing = bare_primitive_spacing(t);
    size_t span = spacing > t->capacity / 2 ? t->capacity : spacing * 2;
    if (span < t->zombie_window) span = t->zombie_window;
    if (span > t->capacity) span = t->capacity;
    size_t start = t->zombie_cursor;
    if (span > t->capacity - start) span = t->capacity - start;
    size_t mask = t->capacity - 1;
    size_t read = 0;

    /* Find the first record with logical home at or after start, preserving
     * preceding runs that happen to occupy this interval's physical slots. */
    while (read < t->capacity) {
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
    for (; read < limit; ++read) {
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
        t->hash_pd[target] = hpd_pack(hpd_hash(word), write - relative_home);
        t->vals[target] = t->vals[slot];
        ++write;
    }
    /* Stop at the logical interval boundary. Do not chase the rest of the
     * cluster: leave its excess tombstones as pending work for the next step. */
    while (write < read) {
        size_t slot = (start + write) & mask;
        if (write < span) bare_empty_slot(t, slot);
        else {
            bare_set_tomb(t, slot, (start + span) & mask);
            ++t->tombstone_cnt;
        }
        ++write;
    }
    size_t first = start % spacing ? spacing - start % spacing : 0;
    for (size_t offset = first; offset < span; offset += spacing)
        bare_insert_primitive(t, start + offset);
    t->zombie_cursor = (start + span) & mask;
}

// ============================================================================
// Bare Internal: Prophylactic Tombstones & Reinsert
// ============================================================================

void bare_place_prophylactic_tombstones(ht_bare_t *t) {
    size_t spacing = bare_primitive_spacing(t);
    for (size_t home = 0; home < t->capacity; home += spacing)
        bare_insert_primitive(t, home);
    t->zombie_cursor = 0;
}

void bare_reinsert_main(ht_bare_t *t,
                               const uint64_t *old_hash_pd,
                               const uint32_t *old_vals,
                               size_t old_cap) {
    for (size_t i = 0; i < old_cap; i++) {
        uint64_t hpd = old_hash_pd[i];
        if (!hpd_live(hpd)) continue;
        bare_rh_insert_bounded(t, hpd_hash(hpd), old_vals[i]);
    }
}

void bare_reinsert_spill(ht_bare_t *t,
                                const uint64_t *old_spill_hash_pd,
                                const uint32_t *old_spill_vals,
                                size_t old_spill_len) {
    for (size_t i = 0; i < old_spill_len; i++) {
        uint32_t val = old_spill_vals[i];
        if (val == VAL_NONE) continue;
        bare_spill_insert(t, hpd_hash(old_spill_hash_pd[i]), val);
    }
}

// ============================================================================
// Bare Public API: Lifecycle
// ============================================================================

ht_bare_t *ht_bare_create(const ht_config_t *cfg, struct arena *arena) {
    (void)arena;
    ht_bare_t *t = calloc(1, sizeof(ht_bare_t));
    if (!t) return NULL;
    t->allocator = NULL;
    t->standalone = true;

    ht_config_t c = default_cfg;
    if (cfg) c = *cfg;
    if (c.initial_capacity < 4) c.initial_capacity = 4;

    size_t cap = next_pow2(c.initial_capacity);
    uint8_t *main_block = bare_alloc_main_block(cap);
    if (!main_block) { free(t); return NULL; }
    bare_main_block_init(t, main_block, cap);

  t->spill_cap = SPILL_INITIAL;
  size_t spill_size = t->spill_cap * (sizeof(uint64_t) + sizeof(uint32_t));
  t->spill_block = malloc(spill_size);
  if (!t->spill_block) { free(t->main_block); free(t); return NULL; }
  memset(t->spill_block, 0, t->spill_cap * sizeof(uint64_t));
  memset(t->spill_block + t->spill_cap * sizeof(uint64_t), 0xFF, t->spill_cap * sizeof(uint32_t));
  t->spill_hash_pd = (uint64_t*)t->spill_block;
  t->spill_vals = (uint32_t*)(t->spill_block + t->spill_cap * sizeof(uint64_t));
  t->spill_in_block = false;

    t->max_load_factor = (c.max_load_factor <= 0) ? 0.75 :
        (c.max_load_factor > 0.97) ? 0.97 : c.max_load_factor;
    t->min_load_factor = (c.min_load_factor >= 0) ? c.min_load_factor : 0.20;
    t->tomb_threshold = (c.tomb_threshold > 0) ? c.tomb_threshold : 0.20;
    t->zombie_window = c.zombie_window;
    t->max_probe_dist = c.max_probe_dist;

    return t;
}

void ht_bare_destroy(ht_bare_t *t) {
    if (!t) return;
    if (!t->spill_in_block)
        free(t->spill_block);
    free(t->main_block);
    free(t);
}

size_t ht_bare_resident_bytes(const ht_bare_t *t) {
  if (!t) return 0;
  size_t main_bytes = t->capacity > SIZE_MAX / 12
      ? SIZE_MAX : t->capacity * 12;
  size_t spill_bytes = t->spill_cap > SIZE_MAX / 12
      ? SIZE_MAX : t->spill_cap * 12;
  if (main_bytes == SIZE_MAX || spill_bytes == SIZE_MAX ||
      sizeof(*t) > SIZE_MAX - main_bytes)
    return SIZE_MAX;
  size_t bytes = sizeof(*t) + main_bytes;
  if (!t->spill_in_block) {
    if (bytes > SIZE_MAX - spill_bytes) return SIZE_MAX;
    bytes += spill_bytes;
  }
  return bytes;
}

void ht_bare_clear(ht_bare_t *t) {
    if (!t) return;
    memset(t->hash_pd, 0, t->capacity * sizeof(uint64_t));
    memset(t->vals, 0xFF, t->capacity * sizeof(uint32_t));
    memset(t->spill_block, 0, t->spill_cap * sizeof(uint64_t));
    memset(t->spill_block + t->spill_cap * sizeof(uint64_t), 0xFF, t->spill_cap * sizeof(uint32_t));
    t->size = 0;
    t->tombstone_cnt = 0;
    t->spill_len = 0;
    t->overflow_len = 0;
    t->overflow_violated = false;
    t->zombie_cursor = 0;
}

// ============================================================================
// Bare Public API: Insert
// ============================================================================

bool ht_bare_insert(ht_bare_t *t, uint64_t hash, uint32_t val) {
    if (!t || val == VAL_NONE) return false;

    uint64_t h48 = hash & HASH_MASK;

    if (h48 < 2)
        return bare_spill_insert(t, h48, val);

    size_t main_live = t->size - t->spill_len - t->overflow_len;

    // Main-table load-factor resize uses main-table occupancy only
    if (!t->resizing && (double)(main_live + 1) / (double)t->capacity > t->max_load_factor) {
        if (t->capacity > SIZE_MAX / 2) return false;
        size_t capacity;
        if (!bare_insert_capacity(t, t->capacity * 2, &capacity) ||
            !ht_bare_resize(t, capacity))
            return false;
    }

    // Don't preemptively resize for stash-full here — let bare_rh_insert_bounded
    // handle it via Policy B fallback (unbounded insert). A proactive resize
    // would loop infinitely: reinserted overflow entries fill the stash again
    // under tight D_MAX with colliding hashes.

    bool inserted = bare_rh_insert_bounded(t, h48, val);
    if (inserted) bare_zombie_step(t);
    return inserted;
}

// ============================================================================
// Bare Public API: Find
// ============================================================================

bool ht_bare_find(const ht_bare_t *t, uint64_t hash, uint32_t *out_val) {
    if (!t) return false;

    uint64_t h48 = hash & HASH_MASK;

    if (h48 < 2)
        return bare_spill_find(t, h48, out_val);

    size_t cap_mask = t->capacity - 1;
    size_t idx = h48 & cap_mask;
    size_t dist = 0;

    for (size_t steps = 0; steps < t->capacity; steps++) {
        uint64_t slot_hpd = t->hash_pd[idx];

        if (hpd_empty(slot_hpd)) break;

        if (hpd_tomb(slot_hpd)) {
            idx = (idx + 1) & cap_mask;
            dist++;
            continue;
        }

        if (hpd_distance(slot_hpd, idx, t->capacity) < dist) break;
        if (!t->overflow_violated && t->max_probe_dist > 0 && dist > t->max_probe_dist) break;

        if (hpd_hash(slot_hpd) == h48) {
            if (out_val) *out_val = t->vals[idx];
            return true;
        }

        idx = (idx + 1) & cap_mask;
        dist++;
    }

    for (size_t i = 0; i < t->overflow_len; i++) {
        if (hpd_hash(t->overflow_hash_pd[i]) == h48) {
            if (out_val) *out_val = t->overflow_vals[i];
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

    size_t cap_mask = t->capacity - 1;
    size_t idx = h48 & cap_mask;
    size_t dist = 0;

    for (size_t steps = 0; steps < t->capacity; steps++) {
        uint64_t slot_hpd = t->hash_pd[idx];

        if (hpd_empty(slot_hpd)) break;

        if (hpd_tomb(slot_hpd)) {
            idx = (idx + 1) & cap_mask;
            dist++;
            continue;
        }

        if (hpd_distance(slot_hpd, idx, t->capacity) < dist) break;
        if (!t->overflow_violated && t->max_probe_dist > 0 && dist > t->max_probe_dist) break;

        if (hpd_hash(slot_hpd) == h48) {
            if (!cb(t->vals[idx], user_ctx))
                return;
        }

        idx = (idx + 1) & cap_mask;
        dist++;
    }

    for (size_t i = 0; i < t->overflow_len; i++) {
        if (hpd_hash(t->overflow_hash_pd[i]) == h48) {
            if (!cb(t->overflow_vals[i], user_ctx))
                return;
        }
    }
}

// ============================================================================
// Bare Public API: Remove
// ============================================================================

static void bare_maybe_shrink(ht_bare_t *t) {
    /* Embedded directories share storage with their owner's entry array. */
    if (!t->standalone || t->resizing || !(t->min_load_factor > 0) ||
        t->capacity <= 4)
        return;
    size_t capacity = 4;
    if (t->size != 0) {
        if (!((double)t->size / (double)t->capacity < t->min_load_factor))
            return;
        capacity = t->capacity / 2;
        if (t->size > capacity / 2 ||
            !((double)t->size / (double)capacity <= t->max_load_factor))
            return;
    }
    /* Deletion is already committed; a failed shrink only retains storage. */
    (void)bare_rebuild(t, capacity, true);
}

size_t ht_bare_remove(ht_bare_t *t, uint64_t hash) {
    if (!t) return 0;

    uint64_t h48 = hash & HASH_MASK;

    if (h48 < 2) {
        size_t removed = bare_spill_remove(t, h48);
        if (removed) bare_maybe_shrink(t);
        return removed;
    }

    size_t cap_mask = t->capacity - 1;
    size_t idx = h48 & cap_mask;
    size_t dist = 0;
    size_t removed = 0;

    while (dist < t->capacity) {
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
            bare_delete_compact(t, idx);
            continue;
        }

        idx = (idx + 1) & cap_mask;
        dist++;
    }

    removed += overflow_stash_remove(t, h48);
    if (removed) bare_maybe_shrink(t);

    return removed;
}

bool ht_bare_remove_val(ht_bare_t *t, uint64_t hash, uint32_t val) {
    if (!t) return false;

    uint64_t h48 = hash & HASH_MASK;

    if (h48 < 2) {
        bool removed = bare_spill_remove_val(t, h48, val);
        if (removed) bare_maybe_shrink(t);
        return removed;
    }

    size_t cap_mask = t->capacity - 1;
    size_t idx = h48 & cap_mask;
    size_t dist = 0;

    for (size_t steps = 0; steps < t->capacity; steps++) {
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
            bare_delete_compact(t, idx);
            bare_maybe_shrink(t);
            return true;
        }

        idx = (idx + 1) & cap_mask;
        dist++;
    }

    bool removed = overflow_stash_remove_val(t, h48, val);
    if (removed) bare_maybe_shrink(t);
    return removed;
}

// ============================================================================
// Bare Public API: Resize / Compact
// ============================================================================

/* Construct a replacement table without touching the source. The scratch
 * table has enough storage for every source lane and cannot recursively grow. */
static bool bare_rebuild(ht_bare_t *t, size_t requested, bool seed_tombs) {
    if (t->resizing || requested < 4) return false;
    size_t capacity = next_pow2(requested);
    if (capacity < requested || bare_main_block_size(capacity) == 0)
        return false;
    size_t entries = t->size - t->spill_len;
    if (entries >= capacity) return false;
    ht_bare_t next = *t;
    next.resizing = true;
    next.size = next.tombstone_cnt = next.overflow_len = next.spill_len = 0;
    next.overflow_violated = false;
    next.zombie_cursor = 0;
    next.spill_in_block = false;
    uint8_t *block = bare_alloc_main_block(capacity);
    if (!block) return false;
    bare_main_block_init(&next, block, capacity);
    next.spill_cap = t->spill_len > SPILL_INITIAL ? t->spill_len : SPILL_INITIAL;
    if (next.spill_cap > SIZE_MAX / (sizeof(uint64_t) + sizeof(uint32_t))) {
        free(block);
        return false;
    }
    next.spill_block = malloc(next.spill_cap *
                             (sizeof(uint64_t) + sizeof(uint32_t)));
    if (!next.spill_block) {
        free(block);
        return false;
    }
    next.spill_hash_pd = (uint64_t *)next.spill_block;
    next.spill_vals = (uint32_t *)(next.spill_block +
                                  next.spill_cap * sizeof(uint64_t));
    memset(next.spill_hash_pd, 0, next.spill_cap * sizeof(uint64_t));
    memset(next.spill_vals, 0xff, next.spill_cap * sizeof(uint32_t));
    for (size_t i = 0; i < t->capacity; ++i)
        if (hpd_live(t->hash_pd[i]) &&
            !bare_rh_insert_bounded(&next, hpd_hash(t->hash_pd[i]), t->vals[i]))
            goto fail;
    for (size_t i = 0; i < t->overflow_len; ++i)
        if (!bare_rh_insert_bounded(&next, hpd_hash(t->overflow_hash_pd[i]),
                                    t->overflow_vals[i]))
            goto fail;
    for (size_t i = 0; i < t->spill_len; ++i)
        if (!bare_spill_insert(&next, hpd_hash(t->spill_hash_pd[i]),
                              t->spill_vals[i]))
            goto fail;
    if (seed_tombs) bare_place_prophylactic_tombstones(&next);
    next.resizing = false;
    free(t->main_block);
    if (!t->spill_in_block) free(t->spill_block);
    *t = next;
    return true;
fail:
    free(next.main_block);
    free(next.spill_block);
    return false;
}

bool bare_resize_table(ht_bare_t *t) {
    if (t->size > SIZE_MAX / 2) return false;
    size_t requested = t->size * 2;
    if (requested < 4) requested = 4;
    return bare_rebuild(t, requested, true);
}

bool ht_bare_resize(ht_bare_t *t, size_t new_capacity) {
    if (!t) return false;
    if (new_capacity < 4) new_capacity = 4;
    return bare_rebuild(t, new_capacity, true);
}

void ht_bare_compact(ht_bare_t *t) {
    if (t) (void)bare_rebuild(t, t->capacity, true);
}

// ============================================================================
// Bare Public API: Iterator
// ============================================================================

ht_iter_t ht_bare_iter_begin(const ht_bare_t *t) {
    ht_iter_t iter = {0, false};
    (void)t;
    return iter;
}

bool ht_bare_iter_next(ht_bare_t *t, ht_iter_t *iter,
                       uint64_t *out_hash, uint32_t *out_val) {
    if (!t || !iter) return false;

    while (iter->idx < t->capacity) {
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
            uint32_t sval = t->spill_vals[spill_idx];
            uint64_t shpd = t->spill_hash_pd[spill_idx];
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
        uint64_t ohpd = t->overflow_hash_pd[overflow_idx];
        uint32_t oval = t->overflow_vals[overflow_idx];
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
    out_stats->size = t->size;
    out_stats->capacity = t->capacity;
    out_stats->tombstone_cnt = t->tombstone_cnt;
    out_stats->load_factor = (double)t->size / (double)t->capacity;
    out_stats->tombstone_ratio = (t->size + t->tombstone_cnt > 0)
        ? (double)t->tombstone_cnt / (double)(t->size + t->tombstone_cnt)
        : 0.0;
}

const char *ht_bare_check_invariants(const ht_bare_t *t) {
    if (!t) return "table is NULL";
    size_t cap_mask = t->capacity - 1;

    size_t live_count = 0;
    size_t tomb_count = 0;
    size_t spill_live = 0;
    size_t overflow_live = 0;

    for (size_t i = 0; i < t->capacity; i++) {
        uint64_t hpd = t->hash_pd[i];
        if (hpd_empty(hpd)) continue;
        if (hpd_tomb(hpd)) {
            tomb_count++;
            continue;
        }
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
        if (t->spill_vals[i] != VAL_NONE)
            spill_live++;
    }

    overflow_live = t->overflow_len;

    if (t->size != live_count + spill_live + overflow_live) {
        static char buf[256];
        snprintf(buf, sizeof(buf),
                 "size=%zu but found %zu live (%zu main + %zu spill + %zu overflow)",
                 t->size, live_count + spill_live + overflow_live,
                 live_count, spill_live, overflow_live);
        return buf;
    }

    if (t->overflow_len > HT_OVERFLOW_STASH_CAP) {
        static char buf[256];
        snprintf(buf, sizeof(buf),
                 "overflow_len=%zu exceeds HT_OVERFLOW_STASH_CAP=%d",
                 t->overflow_len, HT_OVERFLOW_STASH_CAP);
        return buf;
    }

    if (t->tombstone_cnt != tomb_count) {
        static char buf[256];
        snprintf(buf, sizeof(buf),
                 "tombstone_cnt=%zu but found %zu tombs",
                 t->tombstone_cnt, tomb_count);
        return buf;
    }

    for (size_t i = 0; i < t->capacity; i++) {
        uint64_t hpd = t->hash_pd[i];
        if (!hpd_live(hpd)) continue;

        uint64_t h48 = hpd_hash(hpd);
        size_t pd = hpd_distance(hpd, i, t->capacity);
        size_t ideal = h48 & cap_mask;
        size_t dist = 0;
        for (size_t steps = 0; steps < t->capacity; steps++) {
            size_t pos = (ideal + dist) & cap_mask;
            if (pos == i) break;

            uint64_t scan_hpd = t->hash_pd[pos];
            if (hpd_empty(scan_hpd)) {
                static char buf[256];
                snprintf(buf, sizeof(buf),
                         "slot[%zu] (hash=0x%" PRIx64 " ideal=%zu dist=%zu) unreachable: "
                         "hit EMPTY at [%zu] while probing from ideal",
                         i, h48, ideal, pd, pos);
                return buf;
            }
            if (hpd_tomb(scan_hpd)) {
                dist++;
                continue;
            }
            if (hpd_distance(scan_hpd, pos, t->capacity) < dist) {
                static char buf[256];
                snprintf(buf, sizeof(buf),
                         "slot[%zu] (hash=0x%" PRIx64 " ideal=%zu dist=%zu) unreachable: "
                         "early termination at [%zu] (dist=%zu < %zu)",
                         i, h48, ideal, pd,
                         pos, hpd_distance(scan_hpd, pos, t->capacity), dist);
                return buf;
            }
            dist++;
        }
    }

    return NULL;
}

void ht_bare_dump(const ht_bare_t *t, uint64_t hash, size_t count) {
    if (!t) return;
    uint64_t h48 = hash & HASH_MASK;
    size_t start_idx = h48 & (t->capacity - 1);
    printf("Dump for h48=0x%" PRIx64 ", ideal_idx=%zu:\n", h48, start_idx);
    for (size_t i = 0; i < count; i++) {
        size_t idx = (start_idx + i) & (t->capacity - 1);
        uint64_t hpd = t->hash_pd[idx];
        const char *tag = hpd_empty(hpd) ? "EMPTY" : hpd_tomb(hpd) ? "TOMB" : "LIVE";
        if (hpd_live(hpd)) {
            printf("  [%4zu]: hash=0x%08" PRIx64 " dist=%3u [%s] val=%" PRIu32 "\n",
                   idx, hpd_hash(hpd), hpd_pd(hpd), tag, t->vals[idx]);
        } else {
            printf("  [%4zu]: hash=0x%08" PRIx64 " dist=%3u [%s]\n",
                   idx, hpd_hash(hpd), hpd_pd(hpd), tag);
        }
    }
    if (t->spill_len > 0) {
        printf("  Spill lane (%zu entries):\n", t->spill_len);
        for (size_t i = 0; i < t->spill_len; i++) {
            uint64_t shpd = t->spill_hash_pd[i];
            printf("  spill[%zu]: hash=0x%08" PRIx64 " val=%" PRIu32 "\n",
                   i, hpd_hash(shpd), t->spill_vals[i]);
        }
    }
    if (t->overflow_len > 0) {
        printf("  Overflow stash (%zu entries):\n", t->overflow_len);
        for (size_t i = 0; i < t->overflow_len; i++) {
            printf("  overflow[%zu]: hash=0x%08" PRIx64 " val=%" PRIu32 "\n",
                   i, hpd_hash(t->overflow_hash_pd[i]), t->overflow_vals[i]);
        }
    }
}

// ============================================================================
// High-Level Internal: Arena / KV Allocation
// ============================================================================

static void *kv_alloc(ht_table_t *t, size_t n) {
#ifndef DRAUGR_USE_MALLOC
    if (t->allocator) {
        return arena_alloc(t->allocator, n);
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
        size_t total = ht_entry_key_storage(e->key_len) + e->val_len;
        arena_free(t->allocator, e->kv_ptr, total);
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

static uint32_t alloc_entry(ht_table_t *t, uint16_t hash_hi,
    const void *key, size_t key_len,
    const void *value, size_t value_len) {
    if (key_len > UINT16_MAX) return VAL_NONE;

    if (t->entry_count >= t->entry_cap) {
        size_t new_cap;
        if (t->entry_cap == 0) new_cap = 64;
        else if (t->entry_cap > SIZE_MAX / 2) new_cap = SIZE_MAX;
        else new_cap = t->entry_cap * 2;

        ht_entry_t *ne;
        if (t->entries_in_block) {
            ne = calloc(new_cap, sizeof(ht_entry_t));
            if (!ne) return VAL_NONE;
            memcpy(ne, t->entries, t->entry_count * sizeof(ht_entry_t));
            t->entries_in_block = false;
        } else {
            ne = realloc(t->entries, new_cap * sizeof(ht_entry_t));
            if (!ne) return VAL_NONE;
            memset(ne + t->entry_cap, 0, (new_cap - t->entry_cap) * sizeof(ht_entry_t));
        }
        t->entries = ne;
        t->entry_cap = new_cap;
    }

    size_t klen_stor = ht_entry_key_storage(key_len);
    void *data = kv_alloc(t, klen_stor + value_len);
    if (!data) return VAL_NONE;
    memcpy(data, key, key_len);
    if (value_len > 0) {
        memcpy((uint8_t *)data + klen_stor, value, value_len);
    }

    uint32_t eidx = (uint32_t)t->entry_count++;
    t->entries[eidx].key_len = (uint16_t)key_len;
    t->entries[eidx].hash_hi = hash_hi;
    t->entries[eidx].val_len = (uint32_t)value_len;
    t->entries[eidx].kv_ptr = (uint8_t *)data;
    return eidx;
}

static bool update_entry_value(ht_table_t *t, uint32_t eidx,
                               const void *key, size_t key_len,
                               const void *value, size_t value_len) {
    ht_entry_t *e = &t->entries[eidx];
    size_t klen_stor = ht_entry_key_storage(key_len);
    if (value_len == e->val_len) {
        memcpy(e->kv_ptr + klen_stor, value, value_len);
        return true;
    }
    void *data = kv_alloc(t, klen_stor + value_len);
    if (!data) return false;
    memcpy(data, key, key_len);
    memcpy((uint8_t *)data + klen_stor, value, value_len);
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
	if (e->key_len != key_len) return false;
	const void *entry_key = ht_entry_key(e);
	if (t->eq_fn)
		return t->eq_fn(entry_key, e->key_len, key, key_len, t->user_ctx);
	return memcmp(entry_key, key, key_len) == 0;
}

static inline bool vals_match(const ht_table_t *t, uint32_t eidx,
		const void *val, size_t val_len) {
	(void)t;
	const ht_entry_t *e = &t->entries[eidx];
	if (e->val_len != val_len) return false;
	const void *entry_val = ht_entry_val(e);
	return memcmp(entry_val, val, val_len) == 0;
}

// ============================================================================
// High-Level Internal: Scan Callbacks
// ============================================================================

struct hl_key_scan_ctx {
    ht_table_t *t;
    uint16_t hash_hi;
    const void *key;
    size_t key_len;
    uint32_t *matches;
    size_t match_count;
    size_t match_cap;
    uint32_t stack_matches[64];
};

static bool hl_key_scan_cb_grow(struct hl_key_scan_ctx *ctx) {
    if (ctx->match_count < ctx->match_cap)
        return true;
    size_t new_cap = ctx->match_cap * 2;
    uint32_t *new_matches = realloc(
        ctx->matches == ctx->stack_matches ? NULL : ctx->matches,
        new_cap * sizeof(uint32_t));
    if (!new_matches) return false;
    if (ctx->matches == ctx->stack_matches)
        memcpy(new_matches, ctx->stack_matches, ctx->match_count * sizeof(uint32_t));
    ctx->matches = new_matches;
    ctx->match_cap = new_cap;
    return true;
}

static bool hl_key_scan_cb(uint32_t val, void *user_ctx) {
    struct hl_key_scan_ctx *ctx = user_ctx;
    if (keys_match(ctx->t, val, ctx->hash_hi, ctx->key, ctx->key_len)) {
        if (!hl_key_scan_cb_grow(ctx)) return false;
        ctx->matches[ctx->match_count++] = val;
    }
    return true;
}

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
    ht_dup_callback user_cb;
    void *user_ctx;
};

static bool hl_find_all_cb(uint32_t val, void *user_ctx) {
	struct hl_find_all_ctx *ctx = user_ctx;
	const ht_entry_t *e = &ctx->t->entries[val];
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

// ============================================================================
// High-Level Public API: Lifecycle
// ============================================================================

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
    size_t main_sz = bare_main_block_size(cap);
    size_t spill_sz = SPILL_INITIAL * (sizeof(uint64_t) + sizeof(uint32_t));
    size_t entry_cap = 64;
    size_t table_block_sz = main_sz + spill_sz + entry_cap * sizeof(ht_entry_t);

    uint8_t *table_block = calloc(1, table_block_sz);
    if (!table_block) return NULL;

    ht_table_t *t = calloc(1, sizeof(ht_table_t));
    if (!t) { free(table_block); return NULL; }

    t->table_block = table_block;

    ht_bare_t *b = &t->bare;
    bare_main_block_init(b, table_block, cap);
    b->standalone = false;

    b->spill_block = table_block + main_sz;
    b->spill_hash_pd = (uint64_t*)b->spill_block;
    b->spill_vals = (uint32_t*)(b->spill_block + SPILL_INITIAL * sizeof(uint64_t));
    b->spill_cap = SPILL_INITIAL;
    b->spill_in_block = true;
    memset(b->spill_vals, 0xFF, SPILL_INITIAL * sizeof(uint32_t));

    t->entries = (ht_entry_t *)(table_block + main_sz + spill_sz);
    t->entry_cap = entry_cap;
    t->entries_in_block = true;

    b->max_load_factor = (c.max_load_factor <= 0) ? 0.75 :
        (c.max_load_factor > 0.97) ? 0.97 : c.max_load_factor;
    b->min_load_factor = (c.min_load_factor >= 0) ? c.min_load_factor : 0.20;
    b->tomb_threshold = (c.tomb_threshold > 0) ? c.tomb_threshold : 0.20;
    b->zombie_window = c.zombie_window;
    b->max_probe_dist = c.max_probe_dist;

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

void ht_destroy(ht_table_t *t) {
  if (!t) return;
  for (size_t i = 0; i < t->entry_count; i++) {
    kv_free(t, &t->entries[i]);
  }
  if (!t->entries_in_block)
    free(t->entries);
  if (!t->bare.spill_in_block)
    free(t->bare.spill_block);
  free(t->table_block);
  free(t);
}

void ht_clear(ht_table_t *t) {
  if (!t) return;
  ht_bare_clear(&t->bare);
#ifndef DRAUGR_USE_MALLOC
  if (t->allocator) {
    arena_clear(t->allocator);
  } else
#endif
  {
    for (size_t i = 0; i < t->entry_count; i++) {
      free(t->entries[i].kv_ptr);
    }
  }
  if (!t->bare.spill_in_block) {
    free(t->bare.spill_block);
    size_t main_sz = bare_main_block_size(t->bare.capacity);
    t->bare.spill_block = t->table_block + main_sz;
    t->bare.spill_hash_pd = (uint64_t*)t->bare.spill_block;
    t->bare.spill_vals = (uint32_t*)(t->bare.spill_block + t->bare.spill_cap * sizeof(uint64_t));
    t->bare.spill_cap = SPILL_INITIAL;
    t->bare.spill_in_block = true;
    memset(t->bare.spill_hash_pd, 0, t->bare.spill_cap * sizeof(uint64_t));
    memset(t->bare.spill_vals, 0xFF, t->bare.spill_cap * sizeof(uint32_t));
  }
  if (!t->entries_in_block) {
    free(t->entries);
    size_t main_sz = bare_main_block_size(t->bare.capacity);
    size_t spill_sz = t->bare.spill_cap * (sizeof(uint64_t) + sizeof(uint32_t));
    size_t off_entries = (main_sz + spill_sz + 7) & ~(size_t)7;
    t->entries = (ht_entry_t *)(t->table_block + off_entries);
    t->entry_cap = 64;
    t->entries_in_block = true;
  }
  memset(t->entries, 0, t->entry_cap * sizeof(ht_entry_t));
  t->entry_count = 0;
}

// ============================================================================
// High-Level Public API: Insert / Upsert / Unsert
// ============================================================================

static ht_insert_result_t do_insert_with_hash(ht_table_t *t, uint64_t hash,
                                              const void *key, size_t key_len,
                                              const void *value, size_t value_len,
                                              int mode) {
    if (!t || !key) return HT_INSERT_FAILED;
    if (!value && value_len > 0) value_len = 0;

    uint64_t h48 = hash & HASH_MASK;
    uint16_t hash_hi = (uint16_t)(hash >> 48);

    // Phase 1: Scan for existing entries (UPSERT/UNIQUE only)
    if (mode == INS_UPSERT) {
        struct hl_key_scan_ctx ctx = {
            .t = t, .hash_hi = hash_hi, .key = key, .key_len = key_len,
            .matches = ctx.stack_matches, .match_count = 0, .match_cap = 64,
        };
        ht_bare_find_all(&t->bare, hash, hl_key_scan_cb, &ctx);

        if (ctx.match_count > 0) {
            bool ok = update_entry_value(t, ctx.matches[0], key, key_len, value, value_len);
            if (!ok) {
                if (ctx.matches != ctx.stack_matches)
                    free(ctx.matches);
                return HT_INSERT_FAILED;
            }
            for (size_t i = 1; i < ctx.match_count; i++) {
                kv_free(t, &t->entries[ctx.matches[i]]);
                ht_bare_remove_val(&t->bare, hash, ctx.matches[i]);
            }
            if (ctx.matches != ctx.stack_matches)
                free(ctx.matches);
            return HT_INSERT_UPDATE;
        }
        if (ctx.matches != ctx.stack_matches)
            free(ctx.matches);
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
    size_t main_live = b->size - b->spill_len - b->overflow_len;
    if (!b->resizing && (double)(main_live + 1) / (double)b->capacity > b->max_load_factor) {
        if (b->capacity > SIZE_MAX / 2 || !ht_resize(t, b->capacity * 2))
            return HT_INSERT_FAILED;
        if (b->size == 0) {
            b->resizing = false;
            b->size = 0;
            b->tombstone_cnt = 0;
            return HT_INSERT_FAILED;
        }
    }

    /* The embedded directory shares its allocation with the entry array.
     * Its owning layer must compact before allocating the candidate index. */
    main_live = b->size - b->spill_len - b->overflow_len;
    if (h48 >= 2 && main_live + b->tombstone_cnt >= b->capacity) {
        b->resizing = true;
        bool prepared = ht_rebuild(t, b->capacity);
        b->resizing = false;
        if (!prepared) return HT_INSERT_FAILED;
    }
    uint32_t eidx = alloc_entry(t, hash_hi, key, key_len, value, value_len);
    if (eidx == VAL_NONE) return HT_INSERT_FAILED;

    bool result;
    if (h48 < 2)
        result = bare_spill_insert(b, h48, eidx);
    else
        result = bare_rh_insert_bounded(b, h48, eidx);

    if (result && h48 >= 2) bare_zombie_step(b);
    return result ? HT_INSERT_OK : HT_INSERT_FAILED;
}

ht_insert_result_t ht_insert_with_hash(ht_table_t *t, uint64_t hash,
                                       const void *key, size_t key_len,
                                       const void *value, size_t value_len) {
    return do_insert_with_hash(t, hash, key, key_len, value, value_len, INS_ALWAYS);
}

ht_insert_result_t ht_insert(ht_table_t *t, const void *key, size_t key_len,
                             const void *value, size_t value_len) {
    if (!t || !key) return HT_INSERT_FAILED;
    if (!value && value_len > 0) value_len = 0;
    return ht_insert_with_hash(t, t->hash_fn(key, key_len, t->user_ctx),
                               key, key_len, value, value_len);
}

ht_insert_result_t ht_upsert_with_hash(ht_table_t *t, uint64_t hash,
                                       const void *key, size_t key_len,
                                       const void *value, size_t value_len) {
    return do_insert_with_hash(t, hash, key, key_len, value, value_len, INS_UPSERT);
}

ht_insert_result_t ht_upsert(ht_table_t *t, const void *key, size_t key_len,
                             const void *value, size_t value_len) {
    if (!t || !key) return HT_INSERT_FAILED;
    if (!value && value_len > 0) value_len = 0;
    return ht_upsert_with_hash(t, t->hash_fn(key, key_len, t->user_ctx),
                               key, key_len, value, value_len);
}

ht_insert_result_t ht_unsert_with_hash(ht_table_t *t, uint64_t hash,
                                        const void *key, size_t key_len,
                                        const void *value, size_t value_len) {
    return do_insert_with_hash(t, hash, key, key_len, value, value_len, INS_UNIQUE);
}

ht_insert_result_t ht_unsert(ht_table_t *t, const void *key, size_t key_len,
                              const void *value, size_t value_len) {
    if (!t || !key) return HT_INSERT_FAILED;
    if (!value && value_len > 0) value_len = 0;
    return ht_unsert_with_hash(t, t->hash_fn(key, key_len, t->user_ctx),
                               key, key_len, value, value_len);
}

// ============================================================================
// High-Level Public API: Lookup
// ============================================================================

const void *ht_find(const ht_table_t *t, const void *key, size_t key_len,
                    size_t *out_value_len) {
    if (!t || !key) return NULL;
    uint64_t hash = t->hash_fn(key, key_len, t->user_ctx);
    return ht_find_with_hash(t, hash, key, key_len, out_value_len);
}

const void *ht_find_with_hash(const ht_table_t *t, uint64_t hash,
                              const void *key, size_t key_len,
                              size_t *out_value_len) {
    if (!t || !key) return NULL;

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
    if (!t || !cb) return;
    struct hl_find_all_ctx ctx = {
        .t = t, .user_cb = cb, .user_ctx = user_ctx,
    };
    ht_bare_find_all(&t->bare, hash, hl_find_all_cb, &ctx);
}

void ht_find_key_all_with_hash(const ht_table_t *t, uint64_t hash,
                               const void *key, size_t key_len,
                               ht_dup_callback cb, void *user_ctx) {
    if (!t || !key || !cb) return;
    struct hl_key_find_ctx ctx = {
        .t = t, .hash_hi = (uint16_t)(hash >> 48),
        .key = key, .key_len = key_len,
        .user_cb = cb, .user_ctx = user_ctx,
    };
    ht_bare_find_all(&t->bare, hash, hl_key_find_cb, &ctx);
}

void ht_find_key_all(const ht_table_t *t, const void *key, size_t key_len,
                     ht_dup_callback cb, void *user_ctx) {
    if (!t || !key || !cb) return;
    uint64_t hash = t->hash_fn(key, key_len, t->user_ctx);
    ht_find_key_all_with_hash(t, hash, key, key_len, cb, user_ctx);
}

const void *ht_find_kv_with_hash(const ht_table_t *t, uint64_t hash,
                                 const void *key, size_t key_len,
                                 const void *value, size_t value_len,
                                 size_t *out_value_len) {
    if (!t || !key || !value) return NULL;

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
    if (!t || !key || !value) return NULL;
    uint64_t hash = t->hash_fn(key, key_len, t->user_ctx);
    return ht_find_kv_with_hash(t, hash, key, key_len, value, value_len, out_value_len);
}

// ============================================================================
// High-Level Public API: Increment
// ============================================================================

int64_t ht_inc(ht_table_t *t, const void *key, size_t key_len, int64_t delta) {
    if (!t || !key) return 0;

    size_t val_len;
    const void *found = ht_find(t, key, key_len, &val_len);

    int64_t new_val;
    if (found && val_len == sizeof(int64_t)) {
        memcpy(&new_val, found, sizeof(new_val));
        if (delta > 0 && new_val > INT64_MAX - delta)
            new_val = INT64_MAX;
        else if (delta < 0 && new_val < INT64_MIN - delta)
            new_val = INT64_MIN;
        else
            new_val += delta;
    } else {
        new_val = delta;
    }
    ht_upsert(t, key, key_len, &new_val, sizeof(new_val));
    return new_val;
}

int64_t ht_inc_with_hash(ht_table_t *t, uint64_t hash,
                          const void *key, size_t key_len, int64_t delta,
                          bool *ok) {
    if (!t || !key) { if (ok) *ok = false; return 0; }

    size_t val_len;
    const void *found = ht_find_with_hash(t, hash, key, key_len, &val_len);

    int64_t new_val;
    if (found && val_len == sizeof(int64_t)) {
        memcpy(&new_val, found, sizeof(new_val));
        if (delta > 0 && new_val > INT64_MAX - delta)
            new_val = INT64_MAX;
        else if (delta < 0 && new_val < INT64_MIN - delta)
            new_val = INT64_MIN;
        else
            new_val += delta;
    } else {
        new_val = delta;
    }
    ht_insert_result_t result = ht_upsert_with_hash(t, hash, key, key_len, &new_val, sizeof(new_val));
    if (result == HT_INSERT_FAILED) {
        if (ok) *ok = false;
        return 0;
    }
    if (ok) *ok = true;
    return new_val;
}

// ============================================================================
// High-Level Public API: Delete
// ============================================================================

size_t ht_remove_with_hash(ht_table_t *t, uint64_t hash,
                            const void *key, size_t key_len) {
    if (!t || !key) return 0;

    struct hl_key_scan_ctx ctx = {
        .t = t, .hash_hi = (uint16_t)(hash >> 48),
        .key = key, .key_len = key_len,
        .matches = ctx.stack_matches, .match_count = 0, .match_cap = 64,
    };
    ht_bare_find_all(&t->bare, hash, hl_key_scan_cb, &ctx);

    size_t removed = ctx.match_count;
    for (size_t i = 0; i < ctx.match_count; i++) {
        kv_free(t, &t->entries[ctx.matches[i]]);
        ht_bare_remove_val(&t->bare, hash, ctx.matches[i]);
    }

    if (ctx.matches != ctx.stack_matches)
        free(ctx.matches);

    if (removed > 0 && t->bare.min_load_factor > 0 && t->bare.size > 0 &&
        (double)t->bare.size / (double)t->bare.capacity < t->bare.min_load_factor &&
        t->bare.capacity > 64) {
        size_t new_cap = t->bare.capacity / 2;
        if (new_cap >= 64 && new_cap >= t->bare.size * 2)
            ht_resize(t, new_cap);
    }

    return removed;
}

size_t ht_remove(ht_table_t *t, const void *key, size_t key_len) {
    if (!t || !key) return 0;
    uint64_t hash = t->hash_fn(key, key_len, t->user_ctx);
    return ht_remove_with_hash(t, hash, key, key_len);
}

size_t ht_remove_kv_with_hash(ht_table_t *t, uint64_t hash,
                               const void *key, size_t key_len,
                               const void *value, size_t value_len) {
    if (!t || !key || !value) return 0;

    // Collect entries matching key
    struct hl_key_scan_ctx kctx = {
        .t = t, .hash_hi = (uint16_t)(hash >> 48),
        .key = key, .key_len = key_len,
        .matches = kctx.stack_matches, .match_count = 0, .match_cap = 64,
    };
    ht_bare_find_all(&t->bare, hash, hl_key_scan_cb, &kctx);

    // Filter by value match and remove
    size_t removed = 0;
    for (size_t i = 0; i < kctx.match_count; i++) {
        if (vals_match(t, kctx.matches[i], value, value_len)) {
            kv_free(t, &t->entries[kctx.matches[i]]);
            ht_bare_remove_val(&t->bare, hash, kctx.matches[i]);
            removed++;
        }
    }

    if (kctx.matches != kctx.stack_matches)
        free(kctx.matches);

    return removed;
}

size_t ht_remove_kv(ht_table_t *t, const void *key, size_t key_len,
                    const void *value, size_t value_len) {
    if (!t || !key || !value) return 0;
    uint64_t hash = t->hash_fn(key, key_len, t->user_ctx);
    return ht_remove_kv_with_hash(t, hash, key, key_len, value, value_len);
}

bool ht_remove_kv_one_with_hash(ht_table_t *t, uint64_t hash,
                                const void *key, size_t key_len,
                                const void *value, size_t value_len) {
    if (!t || !key || !value) return false;

    struct hl_key_scan_ctx ctx = {
        .t = t, .hash_hi = (uint16_t)(hash >> 48),
        .key = key, .key_len = key_len,
        .matches = ctx.stack_matches, .match_count = 0, .match_cap = 64,
    };
    ht_bare_find_all(&t->bare, hash, hl_key_scan_cb, &ctx);

    for (size_t i = 0; i < ctx.match_count; i++) {
        if (vals_match(t, ctx.matches[i], value, value_len)) {
            kv_free(t, &t->entries[ctx.matches[i]]);
            ht_bare_remove_val(&t->bare, hash, ctx.matches[i]);

            if (t->bare.min_load_factor > 0 && t->bare.size > 0 &&
                (double)t->bare.size / (double)t->bare.capacity < t->bare.min_load_factor &&
                t->bare.capacity > 64) {
                size_t new_cap = t->bare.capacity / 2;
                if (new_cap >= 64 && new_cap >= t->bare.size * 2)
                    ht_resize(t, new_cap);
            }

            if (ctx.matches != ctx.stack_matches)
                free(ctx.matches);
            return true;
        }
    }

    if (ctx.matches != ctx.stack_matches)
        free(ctx.matches);
    return false;
}

bool ht_remove_kv_one(ht_table_t *t, const void *key, size_t key_len,
                      const void *value, size_t value_len) {
    if (!t || !key || !value) return false;
    uint64_t hash = t->hash_fn(key, key_len, t->user_ctx);
    return ht_remove_kv_one_with_hash(t, hash, key, key_len, value, value_len);
}

// ============================================================================
// High-Level Public API: Resize / Compact
// ============================================================================

static bool ht_rebuild(ht_table_t *t, size_t new_capacity) {
  ht_bare_t *b = &t->bare;

  uint8_t *old_main_block = b->main_block;
  uint64_t *old_hash_pd = b->hash_pd;
  uint32_t *old_vals = b->vals;
  ht_entry_t *old_entries = t->entries;
  size_t old_cap = b->capacity;
  size_t old_entry_count = t->entry_count;
  size_t old_entry_cap = t->entry_cap;
  bool old_entries_in_block = t->entries_in_block;
  bool old_spill_in_block = b->spill_in_block;
  uint8_t *old_spill_block = b->spill_block;

  uint64_t *old_spill_hash_pd = b->spill_hash_pd;
  uint32_t *old_spill_vals = b->spill_vals;
  size_t old_spill_len = b->spill_len;

  uint64_t old_overflow_hash[HT_OVERFLOW_STASH_CAP];
  uint32_t old_overflow_vals[HT_OVERFLOW_STASH_CAP];
  size_t old_overflow_len = b->overflow_len;
  memcpy(old_overflow_hash, b->overflow_hash_pd, old_overflow_len * sizeof(uint64_t));
  memcpy(old_overflow_vals, b->overflow_vals, old_overflow_len * sizeof(uint32_t));

    size_t new_entry_cap = old_entry_cap;
    size_t new_main_sz = bare_main_block_size(new_capacity);
    size_t new_spill_cap = old_spill_len > SPILL_INITIAL ? old_spill_len : SPILL_INITIAL;
    size_t new_spill_sz = new_spill_cap * (sizeof(uint64_t) + sizeof(uint32_t));
    size_t off_entries = new_main_sz + new_spill_sz;
    off_entries = (off_entries + 7) & ~(size_t)7;
    size_t new_block_sz = off_entries + new_entry_cap * sizeof(ht_entry_t);

    uint8_t *new_block = calloc(1, new_block_sz);
    if (!new_block) return false;

    memset(new_block + new_capacity * sizeof(uint64_t), 0xFF,
           new_capacity * sizeof(uint32_t));

    uint8_t *new_spill_block = new_block + new_main_sz;
    uint64_t *new_spill_hash_pd = (uint64_t*)new_spill_block;
    uint32_t *new_spill_vals = (uint32_t*)(new_spill_block + new_spill_cap * sizeof(uint64_t));
    memset(new_spill_vals, 0xFF, new_spill_cap * sizeof(uint32_t));

	ht_entry_t *tmp_entries = (ht_entry_t *)(new_block + off_entries);
	size_t tmp_entry_count = 0;
	size_t tmp_entry_cap = new_entry_cap;
	/* Live entries cannot exceed the original entry capacity. The temporary
	 * entries belong to new_block and must never be reallocated separately. */

    ht_bare_t tmp_b = *b;
    bare_main_block_init(&tmp_b, new_block, new_capacity);
    tmp_b.size = 0;
    tmp_b.tombstone_cnt = 0;
    tmp_b.spill_block = new_spill_block;
    tmp_b.spill_hash_pd = new_spill_hash_pd;
    tmp_b.spill_vals = new_spill_vals;
    tmp_b.spill_cap = new_spill_cap;
    tmp_b.spill_len = 0;
    tmp_b.overflow_len = 0;
    tmp_b.overflow_violated = false;

    bool ok = true;
    for (size_t i = 0; i < old_cap && ok; i++) {
        uint64_t hpd = old_hash_pd[i];
        if (!hpd_live(hpd)) continue;
        uint32_t old_eidx = old_vals[i];
        const ht_entry_t *e = &old_entries[old_eidx];
        if (e->key_len == 0) continue;

        if (tmp_entry_count >= tmp_entry_cap) {
            ok = false;
            break;
        }

        size_t klen_stor = ht_entry_key_storage(e->key_len);
        void *data = kv_alloc(t, klen_stor + e->val_len);
        if (!data) { ok = false; break; }
        memcpy(data, ht_entry_key(e), e->key_len);
        if (e->val_len > 0) memcpy((uint8_t *)data + klen_stor, ht_entry_val(e), e->val_len);

        uint32_t new_eidx = (uint32_t)tmp_entry_count++;
        tmp_entries[new_eidx] = *e;
        tmp_entries[new_eidx].kv_ptr = (uint8_t *)data;

        uint64_t h48 = hpd_hash(hpd);
        if (h48 < 2)
            ok = bare_spill_insert(&tmp_b, h48, new_eidx);
        else
            ok = bare_rh_insert_bounded(&tmp_b, h48, new_eidx);
    }

    for (size_t i = 0; i < old_spill_len && ok; i++) {
        uint32_t old_eidx = old_spill_vals[i];
        if (old_eidx == VAL_NONE) continue;
        const ht_entry_t *e = &old_entries[old_eidx];
        if (e->key_len == 0) continue;

        if (tmp_entry_count >= tmp_entry_cap) {
            ok = false;
            break;
        }

        size_t klen_stor = ht_entry_key_storage(e->key_len);
        void *data = kv_alloc(t, klen_stor + e->val_len);
        if (!data) { ok = false; break; }
        memcpy(data, ht_entry_key(e), e->key_len);
        if (e->val_len > 0) memcpy((uint8_t *)data + klen_stor, ht_entry_val(e), e->val_len);

        uint32_t new_eidx = (uint32_t)tmp_entry_count++;
        tmp_entries[new_eidx] = *e;
        tmp_entries[new_eidx].kv_ptr = (uint8_t *)data;

        ok = bare_spill_insert(&tmp_b, hpd_hash(old_spill_hash_pd[i]), new_eidx);
    }

    for (size_t i = 0; i < old_overflow_len && ok; i++) {
        uint32_t old_eidx = old_overflow_vals[i];
        const ht_entry_t *e = &old_entries[old_eidx];
        if (e->key_len == 0) continue;

        if (tmp_entry_count >= tmp_entry_cap) {
            ok = false;
            break;
        }

        uint64_t oh48 = hpd_hash(old_overflow_hash[i]);

        size_t klen_stor = ht_entry_key_storage(e->key_len);
        void *data = kv_alloc(t, klen_stor + e->val_len);
        if (!data) { ok = false; break; }
        memcpy(data, ht_entry_key(e), e->key_len);
        if (e->val_len > 0) memcpy((uint8_t *)data + klen_stor, ht_entry_val(e), e->val_len);

        uint32_t new_eidx = (uint32_t)tmp_entry_count++;
        tmp_entries[new_eidx] = *e;
        tmp_entries[new_eidx].kv_ptr = (uint8_t *)data;

        if (oh48 < 2)
            ok = bare_spill_insert(&tmp_b, oh48, new_eidx);
        else
            ok = bare_rh_insert_bounded(&tmp_b, oh48, new_eidx);
    }

	if (!ok) {
		for (size_t i = 0; i < tmp_entry_count; i++) {
			kv_free(t, &tmp_entries[i]);
		}
		free(new_block);
		return false;
	}

    bare_place_prophylactic_tombstones(&tmp_b);

    for (size_t i = 0; i < old_entry_count; i++) {
        kv_free(t, &old_entries[i]);
    }
  if (!old_entries_in_block)
    free(old_entries);
  if (!old_spill_in_block)
    free(old_spill_block);
  free(old_main_block);

  *b = tmp_b;
  t->table_block = new_block;
  t->entries = tmp_entries;
  t->entry_count = tmp_entry_count;
  t->entry_cap = tmp_entry_cap;
  t->entries_in_block = true;
  b->spill_in_block = true;
  return true;
}

bool ht_resize(ht_table_t *t, size_t new_capacity) {
    if (!t) return false;
    size_t main_live = t->bare.size - t->bare.spill_len - t->bare.overflow_len;
    if (new_capacity < main_live) return false;
    if (t->bare.resizing) return true;

    t->bare.resizing = true;
    new_capacity = next_pow2(new_capacity);

    if (new_capacity == t->bare.capacity) {
        t->bare.resizing = false;
        return true;
    }

    bool result = ht_rebuild(t, new_capacity);
    t->bare.resizing = false;
    return result;
}


bool ht_compact(ht_table_t *t) {
    if (!t) return false;
    return ht_rebuild(t, t->bare.capacity);
}

// ============================================================================
// High-Level Public API: Iterator
// ============================================================================

ht_iter_t ht_iter_begin(const ht_table_t *t) {
    ht_iter_t iter = {0, false};
    (void)t;
    return iter;
}

bool ht_iter_next(ht_table_t *t, ht_iter_t *iter,
                  const void **out_key, size_t *out_key_len,
                  const void **out_value, size_t *out_value_len) {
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
    if (!t || !out_stats) return;
    ht_bare_stats(&t->bare, out_stats);
}


size_t ht_size(const ht_table_t *t) {
    if (!t) return 0;
    return t->bare.size;
}

void ht_dump(const ht_table_t *t, uint32_t h32, size_t count) {
    if (!t) return;
    const ht_bare_t *b = &t->bare;
    size_t start_idx = h32 & (b->capacity - 1);
    printf("Dump for h32=0x%x, ideal_idx=%zu:\n", h32, start_idx);
    for (size_t i = 0; i < count; i++) {
        size_t idx = (start_idx + i) & (b->capacity - 1);
        uint64_t hpd = b->hash_pd[idx];
        const char *tag = hpd_empty(hpd) ? "EMPTY" : hpd_tomb(hpd) ? "TOMB" : "LIVE";
        if (hpd_live(hpd)) {
            uint32_t eidx = b->vals[idx];
            if (eidx == VAL_NONE) {
                printf("  [%4zu]: hash=0x%08" PRIx64 " dist=%3u [%s] eidx=VAL_NONE\n",
                       idx, hpd_hash(hpd), hpd_pd(hpd), tag);
	} else {
		const ht_entry_t *e = &t->entries[eidx];
		printf(" [%4zu]: hash=0x%08" PRIx64 " dist=%3u [%s] klen=%3u vlen=%3u kv=%p\n",
			idx, hpd_hash(hpd), hpd_pd(hpd), tag,
			e->key_len, e->val_len, (void *)e->kv_ptr);
	}
        } else {
            printf("  [%4zu]: hash=0x%08" PRIx64 " dist=%3u [%s]\n",
                   idx, hpd_hash(hpd), hpd_pd(hpd), tag);
        }
    }
    if (b->spill_len > 0) {
        printf("  Spill lane (%zu entries):\n", b->spill_len);
        for (size_t i = 0; i < b->spill_len; i++) {
            uint64_t shpd = b->spill_hash_pd[i];
            uint32_t eidx = b->spill_vals[i];
            if (eidx == VAL_NONE) {
                printf("  spill[%zu]: hash=0x%08" PRIx64 " eidx=VAL_NONE\n",
                       i, hpd_hash(shpd));
	} else {
		const ht_entry_t *e = &t->entries[eidx];
		printf(" spill[%zu]: hash=0x%08" PRIx64 " klen=%3u vlen=%3u kv=%p\n",
			i, hpd_hash(shpd), e->key_len, e->val_len, (void *)e->kv_ptr);
	}
        }
    }
}

// ============================================================================
// High-Level Public API: Invariant Checker
// ============================================================================

const char *ht_check_invariants(const ht_table_t *t) {
    if (!t) return "table is NULL";
    return ht_bare_check_invariants(&t->bare);
}
