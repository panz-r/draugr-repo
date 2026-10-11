#ifndef DRAUGR_ARENA_H
#define DRAUGR_ARENA_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <pthread.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ─── Branch prediction hints ──────────────────────────────────── */
#if defined(__GNUC__) || defined(__clang__)
#define ARENA_LIKELY(x)   __builtin_expect(!!(x), 1)
#define ARENA_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#define ARENA_LIKELY(x)   (x)
#define ARENA_UNLIKELY(x) (x)
#endif

/* ─── Cache line size (build-time platform check) ─────────────── */
#if defined(__x86_64__) || defined(_M_X64)
#define ARENA_CACHE_LINE 64
#elif defined(__aarch64__) || defined(_M_ARM64)
#define ARENA_CACHE_LINE 64
#else
#define ARENA_CACHE_LINE 64
#endif

/* ─── Frequency tiers ──────────────────────────────────────────── */
enum arena_freq {
    ARENA_FREQ_WARM = 0,
    ARENA_FREQ_COLD = 1,
};

#define ARENA_FREQ_COUNT 2

/* ─── Slab allocator — warm tier [2][3] ───────────────────────── */
#define ARENA_SLAB_SIZES  8
#define ARENA_SLAB_SLOTS  256

struct arena_slab {
    uint64_t bitmap[4];
    _Atomic unsigned int used_count;
    _Atomic uint32_t free_top;
    uint32_t free_stack[ARENA_SLAB_SLOTS];
    uint8_t size_class;
    uint8_t freq;
    uint16_t node_id;
    size_t mmap_size;
    uint8_t data[];
};

struct arena_slab_set {
    struct arena_slab *slabs[8];
    pthread_mutex_t lock;
    _Atomic int slab_count;
    _Atomic unsigned int total_slots;
    _Atomic unsigned int free_slots;
};

/* ─── Thread cache ────────────────────────────────────────────── */
#define ARENA_TCACHE_BINS    ARENA_SLAB_SIZES
#define ARENA_TCACHE_DEPTH   32

struct arena_tcache_bin {
	void *entries[ARENA_TCACHE_DEPTH];
	unsigned int count;
} __attribute__((aligned(ARENA_CACHE_LINE)));

struct arena_tcache {
    struct arena_tcache_bin bins[ARENA_TCACHE_BINS];
};

/* ─── Segment — cold tier ─────────────────────────────────────── */
#define ARENA_SEG_SHIFT 16
#define ARENA_SEG_SIZE (1U << ARENA_SEG_SHIFT)
#define ARENA_COLD_SEGS_PER_CLASS 4
#define ARENA_SEG_GRANULARITY 64
#define ARENA_SEG_HDR_SIZE 152
#define ARENA_SEG_DATA_SIZE (ARENA_SEG_SIZE - ARENA_SEG_HDR_SIZE)
#define ARENA_SEG_SLOTS (ARENA_SEG_DATA_SIZE / ARENA_SEG_GRANULARITY)
#define ARENA_SEG_BITMAP_WORDS ((ARENA_SEG_SLOTS + 63) / 64)

struct arena_seg_hdr {
	_Atomic uint64_t control;
	_Atomic unsigned int epoch;
	uint8_t freq;
	uint8_t size_class;
	uint8_t node_id;
	_Atomic uint8_t flags;
	struct arena_seg_hdr *next;
	_Atomic uint64_t free_bitmap[ARENA_SEG_BITMAP_WORDS];
};

struct arena_segment {
	struct arena_seg_hdr hdr;
	uint8_t data[];
};

_Static_assert(sizeof(struct arena_seg_hdr) == ARENA_SEG_HDR_SIZE,
	"ARENA_SEG_HDR_SIZE must match struct arena_seg_hdr layout");

/* ─── Epoch-based GC control [6][7] ───────────────────────────── */
struct arena_epoch_ctl {
    _Atomic unsigned int global_epoch;
    _Atomic unsigned int evacuating;
    _Atomic unsigned int completed;
    uint32_t compact_trigger;
};

/* ─── Hardware prefetch control [4] ────────────────────────────── */
struct arena_prefetch_ctl {
    bool enabled;
    uint8_t prefetch_distance;
};

/* ─── Deferred free list (mimalloc-style batched free) ────────── */
struct arena_deferred_entry {
    void *ptr;
    size_t size;
};

#define ARENA_DEFERRED_BATCH 64

struct arena_deferred {
    struct arena_deferred_entry entries[ARENA_DEFERRED_BATCH];
    unsigned int count;
};

/* ─── Main arena structure ───────────────────────────────────── */
struct arena {
    struct {
        union {
            struct arena_slab_set *slabs;
            struct arena_segment **segs;
        } u;
        size_t count;
    } arenas[ARENA_FREQ_COUNT][ARENA_SLAB_SIZES];

    struct arena_deferred *deferred;

    struct arena_epoch_ctl epoch_ctl;
    struct arena_prefetch_ctl prefetch_ctl;

    struct {
        uint8_t enable_prefetch;
        uint8_t enable_thread_cache;
    } config;

    size_t write_amplification;
    size_t compactions;

    _Atomic size_t alloc_count;
    _Atomic size_t alloc_bytes;
};

/* ─── Public API ──────────────────────────────────────────────── */

/*
 * Thread safety: arena_alloc, arena_alloc_aligned, arena_free, and
 * arena_free_aligned are individually safe while the arena remains live.
 * arena_destroy, arena_clear, arena_compact, deferred-free maintenance, and
 * any observation requiring a consistent snapshot need external
 * synchronization with all operations on the same arena.
 */
struct arena *arena_create(size_t initial_capacity);
void arena_destroy(struct arena *a);

/* No alignment is guaranteed. Request any required alignment explicitly with
 * arena_alloc_aligned, including alignment needed for typed object access. */
void *arena_alloc(struct arena *a, size_t size);
/*
 * Allocate size bytes aligned to alignment, which must be a nonzero power of
 * two. Alignment is opt-in; arena_alloc makes no alignment guarantee.
 * Free a successful allocation with arena_free_aligned.
 */
void *arena_alloc_aligned(struct arena *a, size_t size, size_t alignment);

/*
 * For a non-NULL ptr, lifetime operations require the arena that allocated it.
 * Size-taking operations also require its current allocation size. Each
 * allocation must be released exactly once unless arena_clear or
 * arena_destroy invalidates it. Passing a stale pointer, an incorrect size,
 * a pointer from another arena, or an allocation that was already released is
 * invalid.
 */
void *arena_realloc(struct arena *a, void *ptr, size_t old_size, size_t new_size);
void arena_free(struct arena *a, void *ptr, size_t size);
void arena_free_aligned(struct arena *a, void *ptr);

void arena_free_deferred(struct arena *a, void *ptr, size_t size);
void arena_flush_deferred(struct arena *a);

/* Invalidate all allocations, discard deferred frees, and release mappings. */
void arena_clear(struct arena *a);
/* Quiescent maintenance: drain cached frees from both tiers without moving
 * live allocations. Invalid frequency values are ignored. */
void arena_compact(struct arena *a, int freq);

int arena_get_stats(const struct arena *a, size_t *out);
size_t arena_size(const struct arena *a);
size_t arena_capacity(const struct arena *a);
bool arena_contains(const struct arena *a, const void *ptr);

/* ─── Stats helpers ───────────────────────────────────────────── */
enum {
    ARENA_STAT_TOTAL        = 0,
    ARENA_STAT_USED         = 1,
    ARENA_STAT_WASTE        = 2,
    ARENA_STAT_COMPACTIONS  = 3,
    ARENA_STAT_WRITE_AMP    = 4,
    ARENA_STAT_COUNT        = 5,
};

#ifdef __cplusplus
}
#endif

#endif
