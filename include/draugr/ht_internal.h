#ifndef DRAUGR_HT_INTERNAL_H
#define DRAUGR_HT_INTERNAL_H

/**
 * Draugr Internal API — for testing and low-level implementors
 *
 * Include this header to get full access to internal structs, constants,
 * sentinel values, and helper functions. Most users do NOT need this.
 *
 * Exposes:
 *   - Full ht_bare_t struct definition
 *   - Full ht_table_t struct definition
 *   - ht_entry_t struct
 *   - Sentinel constants (HASH_EMPTY, HASH_TOMB, etc.)
 *   - Pack/unpack inline helpers
 *   - All bare table internal helpers
 *   - Arena helpers
 *
 * Bare repack and destroy ownership operations apply only to a
 * standalone ht_bare_t created by ht_bare_create. The bare member embedded in
 * ht_table_t is owned by that high-level table.
 */

#include "draugr/ht.h"
#include "draugr/alloc.h"
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

// ============================================================================
// Sentinels & Pack/Unpack
// ============================================================================

// Hash values with lower 48 bits 0 or 1 are reserved:
//   0 → unoccupied (HASH_EMPTY)
//   1 → tombstone (HASH_TOMB); distance/value storage records its logical home
//   ≥2 → live entry
#define HASH_EMPTY     0ULL
#define HASH_TOMB      1ULL
#define HASH_MASK      0x0000FFFFFFFFFFFFULL  // Lower 48 bits of 64-bit hash
#define VAL_NONE       UINT32_MAX

static inline uint64_t hpd_hash(uint64_t hpd) {
    return hpd & HASH_MASK;
}

static inline uint16_t hpd_pd(uint64_t hpd) {
    return (uint16_t)(hpd >> 48);
}

static inline bool hpd_empty(uint64_t hpd) {
    return hpd_hash(hpd) == HASH_EMPTY;
}

static inline bool hpd_tomb(uint64_t hpd) {
    return hpd_hash(hpd) == HASH_TOMB;
}

static inline bool hpd_available(uint64_t hpd) {
    return hpd_hash(hpd) <= HASH_TOMB;
}

static inline bool hpd_live(uint64_t hpd) {
    return hpd_hash(hpd) >= 2;
}

static inline uint64_t hpd_pack(uint64_t hash, size_t probe_dist) {
    size_t encoded = probe_dist < UINT16_MAX ? probe_dist : UINT16_MAX;
    return ((uint64_t)encoded << 48) | (hash & HASH_MASK);
}

/* UINT16_MAX is an escape, not a probe-distance limit. Placement hashes
 * recover the exact distance without widening the per-slot representation. */
static inline size_t hpd_distance(uint64_t hpd, size_t slot, size_t capacity) {
    if (hpd_pd(hpd) != UINT16_MAX) return hpd_pd(hpd);
    return (slot - (hpd_hash(hpd) & (capacity - 1))) & (capacity - 1);
}

// ============================================================================
// Constants
// ============================================================================

#define C_P_DEFAULT     3
#define C_B_DEFAULT     6
#define SPILL_INITIAL   8

/* Zombie Hashing's ordered-table bound requires c_p >= 3 and c_b >= 2*c_p.
 * Keep this compile-time guard beside the constants: weakening their relation
 * invalidates the expected O(x) maintenance argument. */
_Static_assert(C_P_DEFAULT >= 3 && C_B_DEFAULT >= 2 * C_P_DEFAULT,
    "Zombie geometry must satisfy c_b >= 2*c_p >= 6");

// Overflow stash capacity (fixed when allocated, absent while idle).
#define HT_OVERFLOW_STASH_CAP 32

// High-level tables embed at most this many entry records in their directory
// block. Smaller directories use a matching smaller reserve.
#define HT_INLINE_ENTRY_CAP 64

// Insert modes (internal)
#define INS_UPSERT  0
#define INS_ALWAYS  1
#define INS_UNIQUE  2

// ============================================================================
// Entry Type (high-level only)
// ============================================================================

typedef struct {
	uint16_t key_len;
	uint16_t hash_hi;
	uint32_t val_len;
	uint8_t *kv_ptr;
} ht_entry_t;

_Static_assert(sizeof(ht_entry_t) == 16,
	"ht_entry_t is part of the compact hash-table layout");
_Static_assert(sizeof(uint64_t) + sizeof(uint32_t) == 12,
	"bare hash-table slots require twelve bytes of SoA storage");

static inline size_t ht_entry_key_storage(size_t key_len) {
	size_t alignment = _Alignof(max_align_t);
	return (key_len + alignment - 1) & ~(alignment - 1);
}

static inline const void *ht_entry_key(const ht_entry_t *e) {
	return e->kv_ptr;
}

static inline const void *ht_entry_val(const ht_entry_t *e) {
	return e->kv_ptr + ht_entry_key_storage(e->key_len);
}

// ============================================================================
// Bare Table Structure
// ============================================================================

struct ht_bare {
    /* Ordinary lookup state stays ahead of cold ownership and maintenance
     * state. The table itself has no cache-line alignment guarantee, but this
     * keeps the normal probe and overflow decision tightly grouped. */
    uint64_t *hash_pd;
    uint32_t *vals;
    /* The bounded-probe stash is allocated only when it first receives an
     * entry. Keeping this out of the permanently resident table header saves
     * space for the overwhelmingly common no-overflow case. */
    uint8_t *overflow_block;

    uint32_t capacity;
    uint32_t max_probe_dist;
    /* The stash holds at most HT_OVERFLOW_STASH_CAP entries. */
    uint8_t overflow_len;
    /* Pack cold state flags so the deletion credit fits without growing the
     * permanently resident table header. */
    uint8_t flags;
    uint16_t flags_padding;
    /* Qualifying main/overflow removals remaining before automatic shrink may
     * rebuild the directory. A late-OOM shrink spends the credit too;
     * spill-only work never changes it. */
    uint32_t shrink_countdown;

    uint32_t size;
    uint8_t *spill_block;
    void *allocator;
    uint32_t tombstone_cnt;
    uint32_t spill_cap;
    uint32_t spill_len;
    uint32_t zombie_cursor;
    double max_load_factor;
    double min_load_factor;
    /* find_all callbacks may mutate their table.  A changed generation ends
     * that enumeration before it can follow stale storage. */
    uint64_t mutation_epoch;
};

enum {
    HT_BARE_FLAG_RESIZING       = UINT8_C(1) << 0,
    HT_BARE_FLAG_STANDALONE     = UINT8_C(1) << 1,
    HT_BARE_FLAG_SPILL_IN_BLOCK = UINT8_C(1) << 2,
};

static inline bool bare_is_resizing(const ht_bare_t *t) {
    return (t->flags & HT_BARE_FLAG_RESIZING) != 0;
}

static inline void bare_set_resizing(ht_bare_t *t, bool resizing) {
    if (resizing) t->flags |= HT_BARE_FLAG_RESIZING;
    else t->flags &= (uint8_t)~HT_BARE_FLAG_RESIZING;
}

static inline bool bare_is_standalone(const ht_bare_t *t) {
    return (t->flags & HT_BARE_FLAG_STANDALONE) != 0;
}

static inline void bare_set_standalone(ht_bare_t *t, bool standalone) {
    if (standalone) t->flags |= HT_BARE_FLAG_STANDALONE;
    else t->flags &= (uint8_t)~HT_BARE_FLAG_STANDALONE;
}

static inline bool bare_spill_is_in_block(const ht_bare_t *t) {
    return (t->flags & HT_BARE_FLAG_SPILL_IN_BLOCK) != 0;
}

static inline void bare_set_spill_in_block(ht_bare_t *t, bool in_block) {
    if (in_block) t->flags |= HT_BARE_FLAG_SPILL_IN_BLOCK;
    else t->flags &= (uint8_t)~HT_BARE_FLAG_SPILL_IN_BLOCK;
}

/* Directory and spill blocks are deliberately single allocations.  Keep the
 * aliasing arithmetic here so their redundant base/SoA pointers need not be
 * stored in every table header. */
static inline uint8_t *bare_main_block(ht_bare_t *t) {
    return (uint8_t *)t->hash_pd;
}

static inline const uint8_t *bare_main_block_const(const ht_bare_t *t) {
    return (const uint8_t *)t->hash_pd;
}

static inline uint64_t *bare_spill_hash_pd(ht_bare_t *t) {
    return (uint64_t *)t->spill_block;
}

static inline const uint64_t *bare_spill_hash_pd_const(const ht_bare_t *t) {
    return (const uint64_t *)t->spill_block;
}

static inline uint32_t *bare_spill_vals(ht_bare_t *t) {
    return (uint32_t *)(t->spill_block +
        t->spill_cap * sizeof(uint64_t));
}

static inline const uint32_t *bare_spill_vals_const(const ht_bare_t *t) {
    return (const uint32_t *)(t->spill_block +
        t->spill_cap * sizeof(uint64_t));
}

/* Tombstones retain their logical home, preserving ordered probing. Their
 * unused 16-bit distance and 32-bit value together hold the full 48-bit home. */
static inline size_t bare_tomb_home(const ht_bare_t *t, size_t slot) {
    return (size_t)(((t->hash_pd[slot] >> 48) << 32) | t->vals[slot]);
}

static inline void bare_replace_slot(ht_bare_t *t, size_t slot,
                                     uint64_t word, uint32_t value) {
    t->hash_pd[slot] = word;
    t->vals[slot] = value;
}

static inline void bare_set_tomb(ht_bare_t *t, size_t slot, size_t home) {
    bare_replace_slot(t, slot, (((uint64_t)home >> 32) << 48) | HASH_TOMB,
                      (uint32_t)home);
}

// ============================================================================
// High-Level Table Structure
// ============================================================================

/* Cold compaction state is exposed only in the internal header so structural
 * diagnostics can test its cached list endpoints without duplicating layout. */
struct ht_entry_compact_state {
    uint32_t target_cap;
    uint32_t low_free_head;
    uint32_t low_free_tail;
    uint32_t high_free_head;
    uint32_t high_free_tail;
    size_t lane_cursor;
    bool rewind;
};

struct ht_table {
    ht_bare_t bare;

    ht_entry_t *entries;
    struct arena *allocator;
    ht_hash_fn hash_fn;
    ht_eq_fn eq_fn;
    void *user_ctx;

    /* Allocated only while a sparse external entry array is being compacted.
     * Keeping this cold state out of every entry preserves the 16-byte record. */
    struct ht_entry_compact_state *entry_compact;

    /* Entry records are addressed by uint32_t bare-table values, so both
     * counts are bounded by UINT32_MAX. Keeping that representation here
     * avoids widening the permanently resident high-level table header. */
    uint32_t entry_count;
    uint32_t entry_cap;
    uint32_t entry_free_head;
    bool entries_in_block;
    /* Debug-only callback diagnostics use this single table-level flag; it
     * does not participate in probing or entry storage. */
    bool callback_active;

};

static inline uint8_t *ht_table_block(ht_table_t *t) {
    return bare_main_block(&t->bare);
}

static inline const uint8_t *ht_table_block_const(const ht_table_t *t) {
    return bare_main_block_const(&t->bare);
}

// ============================================================================
// Bare Table Internal Functions
// ============================================================================

#ifdef DRAUGR_HT_WORK_COUNTERS
/* Single-thread test instrumentation; not part of the library ABI. Counts
 * slot/record work, not payload bytes or allocator internals. Reset after
 * setup and snapshot before validation to exclude diagnostic traversals. */
typedef struct {
    uint64_t probes, zombie_prefix, zombie_process, zombie_lookahead;
    uint64_t zombie_writes, primitive_probes, rebuild_visits;
    uint64_t rebuild_stash_probes; /* Examined planned-stash groups. */
    uint64_t clear_directory_slots; /* Logical slots initialized by clear. */
    uint64_t spill_moves, spill_copies, metadata_visits, metadata_moves;
    /* Logical initialized records; successful realloc charges potential
     * relocation even when the allocator can keep the allocation in place. */
    uint64_t metadata_initializations, iterator_main_visits;
    uint64_t zombie_steps;
} ht_work_counters_t;
void ht_work_reset(void);
ht_work_counters_t ht_work_read(void);
#endif

size_t  next_pow2(size_t n);
/* Diagnostic current main-directory occupancy. This is deliberately distinct
 * from the configured-load x used to schedule Zombie maintenance. */
double  bare_compute_current_occupancy(const ht_bare_t *t);

bool    bare_spill_grow(ht_bare_t *t);
bool    bare_spill_insert(ht_bare_t *t, uint64_t h48, uint32_t val);
bool    bare_spill_find(const ht_bare_t *t, uint64_t h48, uint32_t *out_val);
void    bare_spill_find_all(const ht_bare_t *t, uint64_t h48,
                           ht_bare_callback cb, void *user_ctx);
size_t  bare_spill_remove(ht_bare_t *t, uint64_t h48);
bool    bare_spill_remove_val(ht_bare_t *t, uint64_t h48, uint32_t val);

bool    bare_rh_insert_bounded(ht_bare_t *t, uint64_t h48, uint32_t val);
void    bare_zombie_step(ht_bare_t *t);

void    bare_place_prophylactic_tombstones(ht_bare_t *t);
void    ht_bare_dump_stream(const ht_bare_t *t, uint64_t hash, size_t count,
                             FILE *stream);
void    ht_dump_stream(const ht_table_t *t, uint64_t hash, size_t count,
                       FILE *stream);
// ============================================================================
// Arena Helpers
// ============================================================================

#ifdef __cplusplus
}
#endif

#endif // DRAUGR_HT_INTERNAL_H
