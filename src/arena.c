/**
 * Draugr Arena v4 — Production-Ready Memory Allocator
 *
 * Implements:
 *   - Two frequency tiers: WARM (slab), COLD (segment)
 *   - Slab allocator for small objects (zero fragmentation) [2][3]
 *   - Hardware-aware prefetching [4]
 *   - Epoch-based generational GC [6][7]
 *   - Thread cache for fast per-thread allocation
 *   - Adaptive size class tuning [9]
 */

#define _GNU_SOURCE

#include "draugr/arena.h"
#include "draugr/arena_internal.h"

#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <unistd.h>
#include <pthread.h>

#if defined(__SANITIZE_ADDRESS__)
#  include <sanitizer/asan_interface.h>
#elif defined(__has_feature)
#  if __has_feature(address_sanitizer)
#    include <sanitizer/asan_interface.h>
#    define __SANITIZE_ADDRESS__ 1
#  endif
#endif

/* ASan's custom poison can outlive an mmap allocation at the same address. */
static void mapping_unpoison(void *base, size_t bytes) {
#if defined(__SANITIZE_ADDRESS__)
    __asan_unpoison_memory_region(base, bytes);
#else
    (void)base;
    (void)bytes;
#endif
}

static void mapping_release(void *base, size_t bytes) {
    mapping_unpoison(base, bytes);
    (void)munmap(base, bytes);
}

#if defined(__x86_64__) && defined(__AVX2__)
#include <immintrin.h>
#elif (defined(__aarch64__) || defined(_M_ARM64)) && !defined(__CBMC__)
#include <arm_neon.h>
#endif

/* ══════════════════════════════════════════════════════════════════
   SIZE CLASS HELPERS
   ══════════════════════════════════════════════════════════════════ */

static const size_t g_slab_sizes[ARENA_SLAB_SIZES] = {
    8, 16, 24, 32, 48, 64, 96, 128
};

static int size_to_slab_class(size_t bytes) {
    for (int i = 0; i < ARENA_SLAB_SIZES; i++) {
        if (ARENA_LIKELY(bytes <= g_slab_sizes[i])) return i;
    }
    return ARENA_SLAB_SIZES - 1;
}

static size_t slab_total_size(int size_class) {
    size_t slot_size = g_slab_sizes[size_class];
    size_t header_sz = sizeof(struct arena_slab);
    size_t data_sz = slot_size * ARENA_SLAB_SLOTS;
    size_t total = header_sz + data_sz;
    total = (total + 4095) & ~(size_t)4095;
    return total;
}

static size_t slab_data_offset(void) {
    return sizeof(struct arena_slab);
}

static int bitmap_find_nonfull_word(const uint64_t *bitmap) {
#if defined(__x86_64__) && defined(__AVX2__)
    __m256i all_ones = _mm256_set1_epi64x((long long)UINT64_MAX);
    __m256i chunk = _mm256_loadu_si256((const __m256i *)bitmap);
    __m256i cmp = _mm256_cmpeq_epi64(chunk, all_ones);
    unsigned mask = (unsigned)_mm256_movemask_epi8(cmp);
    if (mask == 0xFFFFFFFF) return -1;
    return __builtin_ctz(~mask) / 8;
#elif defined(__aarch64__) || defined(_M_ARM64)
    uint64x2_t all_ones = vdupq_n_u64(UINT64_MAX);
    uint64x2_t lo = vld1q_u64(&bitmap[0]);
    uint64x2_t hi = vld1q_u64(&bitmap[2]);
    uint64x2_t cmp_lo = vceqq_u64(lo, all_ones);
    uint64x2_t cmp_hi = vceqq_u64(hi, all_ones);
    if (vgetq_lane_u64(cmp_lo, 0) && vgetq_lane_u64(cmp_lo, 1) &&
        vgetq_lane_u64(cmp_hi, 0) && vgetq_lane_u64(cmp_hi, 1))
        return -1;
    for (int i = 0; i < 4; i++)
        if (bitmap[i] != UINT64_MAX) return i;
    return -1;
#else
    for (int i = 0; i < 4; i++)
        if (bitmap[i] != UINT64_MAX) return i;
    return -1;
#endif
}

/* ══════════════════════════════════════════════════════════════════
   SLAB ALLOCATOR — Warm Tier [2][3]
   ══════════════════════════════════════════════════════════════════ */

static struct arena_slab *slab_create(int size_class, uint8_t freq) {
    size_t total = slab_total_size(size_class);

    void *base = mmap(NULL, total, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) return NULL;

    mapping_unpoison(base, total);
    struct arena_slab *slab = base;
	slab->bitmap[0] = 0;
	slab->bitmap[1] = 0;
	slab->bitmap[2] = 0;
	slab->bitmap[3] = 0;
	atomic_store_explicit(&slab->used_count, 0, memory_order_relaxed);
	atomic_store_explicit(&slab->free_top, 0, memory_order_relaxed);
	slab->size_class = (uint8_t)size_class;
	slab->freq = freq;
	slab->node_id = 0;
	slab->mmap_size = total;

    return slab;
}

/* The owning slab set holds its lock while allocating or freeing a slot. */
static void *slab_alloc_slot(struct arena_slab *slab, int size_class) {
	uint64_t *bitmap = slab->bitmap;
	uint32_t top = atomic_load_explicit(&slab->free_top,
		memory_order_relaxed);
	while (top > 0) {
		top--;
		atomic_store_explicit(&slab->free_top, top, memory_order_relaxed);
		uint32_t slot = slab->free_stack[top];
		int word = (int)(slot / 64);
		int bit = (int)(slot % 64);
		uint64_t mask = 1ULL << bit;
		if (!(bitmap[word] & mask)) {
			bitmap[word] |= mask;
			atomic_fetch_add_explicit(&slab->used_count, 1,
				memory_order_relaxed);
			size_t off = slab_data_offset();
			void *ptr = (uint8_t *)slab + off +
				slot * g_slab_sizes[size_class];
#if defined(__SANITIZE_ADDRESS__)
			__asan_unpoison_memory_region(ptr, g_slab_sizes[size_class]);
#endif
			__builtin_prefetch(ptr, 1, 3);
			return ptr;
		}
	}

	if (bitmap_find_nonfull_word(bitmap) < 0) return NULL;

	for (int i = 0; i < 4; i++) {
		uint64_t bits = bitmap[i];
		if (ARENA_LIKELY(bits != UINT64_MAX)) {
			int bit = __builtin_ctzll(~bits);
			bitmap[i] = bits | (1ULL << bit);
			atomic_fetch_add_explicit(&slab->used_count, 1,
				memory_order_relaxed);
			uint32_t slot = (uint32_t)(i * 64 + bit);
			size_t off = slab_data_offset();
			void *ptr = (uint8_t *)slab + off +
				slot * g_slab_sizes[size_class];
#if defined(__SANITIZE_ADDRESS__)
			__asan_unpoison_memory_region(ptr, g_slab_sizes[size_class]);
#endif
			__builtin_prefetch(ptr, 1, 3);
			return ptr;
		}
	}
	return NULL;
}

static bool slab_free_slot(struct arena_slab *slab, void *ptr) {
	uintptr_t slab_start = (uintptr_t)slab;
	uintptr_t p = (uintptr_t)ptr;
	if (p < slab_start || p >= slab_start + slab->mmap_size) return false;
	size_t data_offset = slab_data_offset();
	size_t slot_size = g_slab_sizes[slab->size_class];
	size_t data_size = slot_size * ARENA_SLAB_SLOTS;
	uintptr_t data_start = slab_start + data_offset;
	if (p < data_start) return false;
	size_t offset = p - data_start;
	if (offset >= data_size) return false;
	if (offset % slot_size != 0) return false;

	int slot = (int)(offset / slot_size);
	if (slot < 0 || slot >= ARENA_SLAB_SLOTS) return false;

	int word = slot / 64;
	int bit = slot % 64;

	uint64_t mask = 1ULL << bit;
	if (!(slab->bitmap[word] & mask)) return false;
	slab->bitmap[word] &= ~mask;
	atomic_fetch_sub_explicit(&slab->used_count, 1, memory_order_relaxed);

#if defined(__SANITIZE_ADDRESS__)
	__asan_poison_memory_region(ptr, g_slab_sizes[slab->size_class]);
#endif

	uint32_t top = atomic_load_explicit(&slab->free_top,
		memory_order_relaxed);
	if (top < ARENA_SLAB_SLOTS) {
		slab->free_stack[top] = (uint32_t)slot;
		atomic_store_explicit(&slab->free_top, top + 1,
			memory_order_relaxed);
	}

	return true;
}

static bool slab_contains(struct arena_slab *slab, void *ptr) {
	uintptr_t slab_start = (uintptr_t)slab;
	uintptr_t slab_end = slab_start + slab->mmap_size;
	uintptr_t p = (uintptr_t)ptr;
	if (p < slab_start || p >= slab_end) return false;
	size_t data_offset = slab_data_offset();
	size_t slot_size = g_slab_sizes[slab->size_class];
	size_t data_size = slot_size * ARENA_SLAB_SLOTS;
	if (data_offset > UINTPTR_MAX - slab_start) return false;
	uintptr_t data_start = slab_start + data_offset;
	return p >= data_start && p - data_start < data_size;
}

void *slab_set_alloc(struct arena_slab_set *set, int sc) {
	if (!set || sc < 0 || sc >= ARENA_SLAB_SIZES) return NULL;

	pthread_mutex_lock(&set->lock);
	int count = atomic_load_explicit(&set->slab_count, memory_order_relaxed);

	for (int i = 0; i < count && i < 8; i++) {
		struct arena_slab *slab = set->slabs[i];
		if (!slab) continue;

		void *ptr = slab_alloc_slot(slab, slab->size_class);
		if (ptr) {
			atomic_fetch_sub_explicit(&set->free_slots, 1,
				memory_order_relaxed);
			pthread_mutex_unlock(&set->lock);
			return ptr;
		}
	}

	if (count >= 8) {
		pthread_mutex_unlock(&set->lock);
		return NULL;
	}

    struct arena_slab *slab = slab_create(sc, ARENA_FREQ_WARM);
    if (!slab) {
		pthread_mutex_unlock(&set->lock);
		return NULL;
	}

    set->slabs[count] = slab;
    atomic_store_explicit(&set->slab_count, count + 1,
                          memory_order_relaxed);

    atomic_fetch_add_explicit(&set->total_slots, ARENA_SLAB_SLOTS,
                              memory_order_relaxed);
    atomic_fetch_add_explicit(&set->free_slots, ARENA_SLAB_SLOTS,
                              memory_order_relaxed);

    void *ptr = slab_alloc_slot(slab, sc);
    if (ptr) {
        atomic_fetch_sub_explicit(&set->free_slots, 1,
                                  memory_order_relaxed);
    }
	pthread_mutex_unlock(&set->lock);
    return ptr;
}

bool slab_set_free(struct arena_slab_set *set, void *ptr) {
    if (!set || !ptr) return false;

	pthread_mutex_lock(&set->lock);
	int count = atomic_load_explicit(&set->slab_count, memory_order_relaxed);
	for (int i = 0; i < count && i < 8; i++) {
		struct arena_slab *slab = set->slabs[i];
		if (!slab) continue;

		if (slab_contains(slab, ptr)) {
            if (slab_free_slot(slab, ptr)) {
                atomic_fetch_add_explicit(&set->free_slots, 1,
                                          memory_order_relaxed);
				pthread_mutex_unlock(&set->lock);
                return true;
            }
			pthread_mutex_unlock(&set->lock);
            return false;
        }
    }
	pthread_mutex_unlock(&set->lock);
    return false;
}

bool slab_set_contains(struct arena_slab_set *set, void *ptr) {
    if (!set || !ptr) return false;

	pthread_mutex_lock(&set->lock);
	int count = atomic_load_explicit(&set->slab_count, memory_order_relaxed);
	for (int i = 0; i < count && i < 8; i++) {
        struct arena_slab *slab = set->slabs[i];
        if (!slab) continue;
		if (slab_contains(slab, ptr)) {
			pthread_mutex_unlock(&set->lock);
			return true;
		}
    }
	pthread_mutex_unlock(&set->lock);
    return false;
}

/* ══════════════════════════════════════════════════════════════════
   THREAD CACHE
   Per-thread free-list sharding. Each thread retains one cache per arena so
   cached pointers never cross allocator ownership boundaries. A thread scanning
   its list for one arena can race with destruction of another. Publish
   vacancy after clearing the bins so only the owning thread can reuse
   the node, and only after it observes the cleared cache.
   ══════════════════════════════════════════════════════════════════ */

struct tcache_node {
    _Atomic(struct arena *) owner;
    struct tcache_node *thread_next;
    struct tcache_node *registry_next;
    struct arena_tcache tc;
};

struct tcache_thread_state {
    struct tcache_node *nodes;
};

static pthread_key_t tcache_key;
static pthread_once_t tcache_key_once = PTHREAD_ONCE_INIT;
static int tcache_key_status;
static pthread_mutex_t tcache_registry_lock = PTHREAD_MUTEX_INITIALIZER;
static struct tcache_node *tcache_registry;

static void arena_free_uncached(struct arena *a, void *ptr, size_t size);

/* Registry lock keeps the owner live through clear/destroy invalidation. */
static void tcache_drain(struct tcache_node *node) {
    if (!node->owner) return;
    for (int sc = 0; sc < ARENA_TCACHE_BINS; ++sc) {
        struct arena_tcache_bin *bin = &node->tc.bins[sc];
        while (bin->count)
            arena_free_uncached(node->owner, bin->entries[--bin->count], g_slab_sizes[sc]);
    }
}

static void tcache_thread_destroy(void *ptr) {
    struct tcache_thread_state *state = ptr;
    if (!state) return;

    pthread_mutex_lock(&tcache_registry_lock);
    struct tcache_node *node = state->nodes;
    while (node) {
        struct tcache_node *next = node->thread_next;
        struct tcache_node **link = &tcache_registry;
        while (*link && *link != node)
            link = &(*link)->registry_next;
        if (*link == node)
            *link = node->registry_next;
        tcache_drain(node);
        free(node);
        node = next;
    }
    pthread_mutex_unlock(&tcache_registry_lock);
    free(state);
}

static void tcache_key_init_once(void) {
    tcache_key_status = pthread_key_create(&tcache_key, tcache_thread_destroy);
}

static struct arena_tcache *tcache_get(struct arena *a) {
    pthread_once(&tcache_key_once, tcache_key_init_once);
    if (tcache_key_status != 0) return NULL;
    struct tcache_thread_state *state = pthread_getspecific(tcache_key);
    if (ARENA_UNLIKELY(!state)) {
        state = calloc(1, sizeof(*state));
        if (!state) return NULL;
        if (pthread_setspecific(tcache_key, state) != 0) {
            free(state);
            return NULL;
        }
    }

    struct tcache_node *available = NULL;
    for (struct tcache_node *node = state->nodes; node;
         node = node->thread_next) {
        struct arena *owner = atomic_load_explicit(&node->owner, memory_order_acquire);
        if (owner == a)
            return &node->tc;
        if (!owner && !available)
            available = node;
    }

    if (available) {
        memset(&available->tc, 0, sizeof(available->tc));
        atomic_store_explicit(&available->owner, a, memory_order_release);
        return &available->tc;
    }

    /* The embedded cache bins over-align the entire node. Request that
     * alignment explicitly; calloc only guarantees fundamental alignment.
     * TLS owns this storage across arena clear/destroy and node reuse. */
    struct tcache_node *node = aligned_alloc(_Alignof(struct tcache_node),
                                             sizeof(struct tcache_node));
    if (!node) return NULL;
    memset(node, 0, sizeof(*node));
    atomic_init(&node->owner, a);
    node->thread_next = state->nodes;
    state->nodes = node;
    pthread_mutex_lock(&tcache_registry_lock);
    node->registry_next = tcache_registry;
    tcache_registry = node;
    pthread_mutex_unlock(&tcache_registry_lock);
    return &node->tc;
}

static void *tcache_try_get(struct arena *a, int sc) {
    struct arena_tcache *tc = tcache_get(a);
    if (ARENA_UNLIKELY(!tc)) return NULL;
    if (ARENA_UNLIKELY(sc < 0 || sc >= ARENA_TCACHE_BINS)) return NULL;

    struct arena_tcache_bin *bin = &tc->bins[sc];
    if (ARENA_UNLIKELY(bin->count == 0)) return NULL;
    bin->count--;
    void *ptr = bin->entries[bin->count];
    bin->entries[bin->count] = NULL;
    return ptr;
}

static bool tcache_put(struct arena *a, void *ptr, int sc) {
    struct arena_tcache *tc = tcache_get(a);
    if (ARENA_UNLIKELY(!tc)) return false;
    if (ARENA_UNLIKELY(sc < 0 || sc >= ARENA_TCACHE_BINS)) return false;

    struct arena_tcache_bin *bin = &tc->bins[sc];
    if (ARENA_UNLIKELY(bin->count >= ARENA_TCACHE_DEPTH)) return false;
    bin->entries[bin->count] = ptr;
    bin->count++;
    return true;
}

static void tcache_clear(struct arena *a, bool invalidate) {
    pthread_mutex_lock(&tcache_registry_lock);
    for (struct tcache_node *node = tcache_registry; node;
         node = node->registry_next) {
        if (node->owner != a) continue;
        memset(&node->tc, 0, sizeof(node->tc));
        if (invalidate)
            atomic_store_explicit(&node->owner, NULL, memory_order_release);
    }
    pthread_mutex_unlock(&tcache_registry_lock);
}

#ifdef DRAUGR_ARENA_TESTING
size_t arena_test_tcache_node_count(void) {
    size_t count = 0;

    pthread_mutex_lock(&tcache_registry_lock);
    for (struct tcache_node *node = tcache_registry; node;
         node = node->registry_next) {
        count++;
    }
    pthread_mutex_unlock(&tcache_registry_lock);

    return count;
}

uintptr_t arena_test_tcache_address(const struct arena *a) {
    uintptr_t address = 0;
    pthread_mutex_lock(&tcache_registry_lock);
    for (struct tcache_node *node = tcache_registry; node;
         node = node->registry_next) {
        if (node->owner == a) {
            address = (uintptr_t)&node->tc;
            break;
        }
    }
    pthread_mutex_unlock(&tcache_registry_lock);
    return address;
}
#endif

/* ══════════════════════════════════════════════════════════════════
   LARGE ALLOCATION TRACKING
   ══════════════════════════════════════════════════════════════════ */

struct sys_alloc_record {
    const struct arena *owner;
    void *ptr;
    size_t size;
};

static struct sys_alloc_record *sys_alloc_records;
static size_t sys_alloc_count;
static size_t sys_alloc_cap;
static pthread_mutex_t sys_alloc_lock = PTHREAD_MUTEX_INITIALIZER;

static bool sys_alloc_track(const struct arena *owner, void *ptr,
                            size_t size) {
    pthread_mutex_lock(&sys_alloc_lock);
    if (sys_alloc_count >= sys_alloc_cap) {
        if (sys_alloc_cap > SIZE_MAX / 2) {
            pthread_mutex_unlock(&sys_alloc_lock);
            return false;
        }
        size_t new_cap = sys_alloc_cap == 0 ? 64 : sys_alloc_cap * 2;
        if (new_cap > SIZE_MAX / sizeof(*sys_alloc_records)) {
            pthread_mutex_unlock(&sys_alloc_lock);
            return false;
        }
        struct sys_alloc_record *new_arr = realloc(sys_alloc_records,
            new_cap * sizeof(struct sys_alloc_record));
        if (!new_arr) {
            pthread_mutex_unlock(&sys_alloc_lock);
            return false;
        }
        sys_alloc_records = new_arr;
        sys_alloc_cap = new_cap;
    }
    sys_alloc_records[sys_alloc_count].owner = owner;
    sys_alloc_records[sys_alloc_count].ptr = ptr;
    sys_alloc_records[sys_alloc_count].size = size;
    sys_alloc_count++;
    pthread_mutex_unlock(&sys_alloc_lock);
    return true;
}

static bool sys_alloc_untrack(const struct arena *owner, const void *ptr,
                              size_t *size) {
    pthread_mutex_lock(&sys_alloc_lock);
    for (size_t i = 0; i < sys_alloc_count; i++) {
        if (sys_alloc_records[i].owner == owner &&
            sys_alloc_records[i].ptr == ptr) {
            *size = sys_alloc_records[i].size;
            sys_alloc_records[i] = sys_alloc_records[sys_alloc_count - 1];
            sys_alloc_count--;
            pthread_mutex_unlock(&sys_alloc_lock);
            return true;
        }
    }
    pthread_mutex_unlock(&sys_alloc_lock);
    return false;
}

static bool sys_alloc_contains(const struct arena *owner, const void *ptr) {
	pthread_mutex_lock(&sys_alloc_lock);
	for (size_t i = 0; i < sys_alloc_count; i++) {
		const struct sys_alloc_record *r = &sys_alloc_records[i];
		if (r->owner != owner) continue;
		uintptr_t start = (uintptr_t)r->ptr;
		uintptr_t p = (uintptr_t)ptr;
		if (r->size <= UINTPTR_MAX - start && p >= start &&
		    p - start < r->size) {
			pthread_mutex_unlock(&sys_alloc_lock);
			return true;
		}
	}
	pthread_mutex_unlock(&sys_alloc_lock);
	return false;
}

static void sys_alloc_release_owner(const struct arena *owner) {
    for (;;) {
        void *ptr = NULL;
        size_t size = 0;

        pthread_mutex_lock(&sys_alloc_lock);
        for (size_t i = 0; i < sys_alloc_count; i++) {
            if (sys_alloc_records[i].owner != owner) continue;
            ptr = sys_alloc_records[i].ptr;
            size = sys_alloc_records[i].size;
            sys_alloc_records[i] = sys_alloc_records[sys_alloc_count - 1];
            sys_alloc_count--;
            break;
        }
        pthread_mutex_unlock(&sys_alloc_lock);

        if (!ptr) return;
        mapping_release(ptr, size);
    }
}

static void *sys_alloc(const struct arena *owner, size_t size) {
    void *ptr = mmap(NULL, size, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ptr != MAP_FAILED) {
        mapping_unpoison(ptr, size);
        if (sys_alloc_track(owner, ptr, size)) return ptr;
        mapping_release(ptr, size);
    }
    return NULL;
}

static void sys_free(const struct arena *owner, void *ptr) {
    if (!ptr) return;

    size_t size;
    if (sys_alloc_untrack(owner, ptr, &size))
        mapping_release(ptr, size);
}

/* ══════════════════════════════════════════════════════════════════
   COLD TIER SEGMENTS [6][7]
   ══════════════════════════════════════════════════════════════════ */

static struct arena_segment *seg_create(uint8_t freq, uint8_t sc) {
    size_t seg_size = ARENA_SEG_SIZE;

    void *base = mmap(NULL, seg_size, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) return NULL;

	mapping_unpoison(base, seg_size);
	struct arena_segment *seg = base;
	atomic_store_explicit(&seg->hdr.control, 0, memory_order_relaxed);
	for (unsigned i = 0; i < ARENA_SEG_BITMAP_WORDS; i++) {
		atomic_store_explicit(&seg->hdr.free_bitmap[i], UINT64_MAX,
			memory_order_relaxed);
	}
	atomic_store_explicit(&seg->hdr.epoch, 0, memory_order_relaxed);
	seg->hdr.freq = freq;
	seg->hdr.size_class = sc;
	seg->hdr.node_id = 0;
	seg->hdr.flags = 0;
	seg->hdr.next = NULL;

	return seg;
}

static void *seg_alloc(struct arena_segment *seg, size_t size) {
	if (!seg) return NULL;

	size_t granularity = ARENA_SEG_GRANULARITY;
	size_t slots_needed = (size + granularity - 1) / granularity;

	/* Each successful claim acquires the previous user's release of
	 * that granule. A range can span multiple words and prior owners. */
	_Atomic uint64_t *bm = seg->hdr.free_bitmap;
	size_t consecutive = 0;
	size_t start_slot = 0;

	for (size_t i = 0; i < ARENA_SEG_SLOTS; i++) {
	unsigned word = (unsigned)(i / 64);
	unsigned bit = (unsigned)(i % 64);
	if (word >= ARENA_SEG_BITMAP_WORDS) break;

		uint64_t bits = atomic_load_explicit(&bm[word], memory_order_relaxed);
		if (bits & (1ULL << bit)) {
			consecutive++;
			if (consecutive == 1) start_slot = i;
			if (consecutive >= slots_needed) {
				size_t j;
				for (j = start_slot; j < start_slot + slots_needed; j++) {
					unsigned w = (unsigned)(j / 64);
					unsigned b = (unsigned)(j % 64);
					uint64_t old_b, new_b;
					do {
						old_b = atomic_load_explicit(&bm[w], memory_order_relaxed);
						if (!(old_b & (1ULL << b))) {
							for (size_t k = start_slot; k < j; k++) {
								unsigned kw = (unsigned)(k / 64);
								unsigned kb = (unsigned)(k % 64);
								atomic_fetch_or_explicit(&bm[kw], 1ULL << kb,
									memory_order_relaxed);
							}
							consecutive = 0;
							goto retry_scan;
						}
						new_b = old_b & ~(1ULL << b);
					} while (!atomic_compare_exchange_strong_explicit(
						&bm[w], &old_b, new_b,
						memory_order_acquire, memory_order_relaxed));
				}

				uint64_t ctrl = atomic_load_explicit(&seg->hdr.control,
					memory_order_relaxed);
				uint64_t used;
				do {
					used = (ctrl >> 48) & 0xFFFF;
					used += slots_needed;
					uint64_t new_ctrl = (ctrl & ~(0xFFFFULL << 48)) | (used << 48);
					if (atomic_compare_exchange_strong_explicit(
						&seg->hdr.control, &ctrl, new_ctrl,
						memory_order_relaxed, memory_order_relaxed))
						break;
				} while (1);

				return seg->data + start_slot * granularity;
			}
		} else {
			consecutive = 0;
		}
		retry_scan:;
	}
	return NULL;
}

static bool seg_free(struct arena_segment *seg, void *ptr, size_t size) {
	if (!seg || !ptr) return false;

	if (atomic_load_explicit(&seg->hdr.flags, memory_order_relaxed) & 0x01)
		return true;

	size_t granularity = ARENA_SEG_GRANULARITY;
	uintptr_t seg_start = (uintptr_t)seg;
	uintptr_t data_start = seg_start + sizeof(struct arena_seg_hdr);
	uintptr_t p = (uintptr_t)ptr;
	if (p < data_start || p - data_start >= ARENA_SEG_DATA_SIZE) return false;
	size_t offset = p - data_start;

    size_t start_slot = offset / granularity;
    size_t slots = (size + granularity - 1) / granularity;

	for (size_t i = start_slot; i < start_slot + slots && i < ARENA_SEG_SLOTS; i++) {
	unsigned w = (unsigned)(i / 64);
	unsigned b = (unsigned)(i % 64);
	if (w >= ARENA_SEG_BITMAP_WORDS) break;
		uint64_t old_b, new_b;
		do {
			old_b = atomic_load_explicit(&seg->hdr.free_bitmap[w],
				memory_order_relaxed);
			new_b = old_b | (1ULL << b);
	} while (!atomic_compare_exchange_strong_explicit(
		&seg->hdr.free_bitmap[w], &old_b, new_b,
		memory_order_release, memory_order_relaxed));
	}

	uint64_t ctrl = atomic_load_explicit(&seg->hdr.control, memory_order_relaxed);
	do {
		uint64_t used = (ctrl >> 48) & 0xFFFF;
		used = (used >= slots) ? used - slots : 0;
		uint64_t new_ctrl = (ctrl & ~(0xFFFFULL << 48)) | (used << 48);
		if (atomic_compare_exchange_strong_explicit(
			&seg->hdr.control, &ctrl, new_ctrl,
			memory_order_relaxed, memory_order_relaxed))
			break;
	} while (1);

	return true;
}

static bool seg_contains(struct arena_segment *seg, void *ptr) {
	if (!seg || !ptr) return false;
	uintptr_t seg_start = (uintptr_t)seg;
	uintptr_t p = (uintptr_t)ptr;
	return p >= seg_start && p - seg_start < ARENA_SEG_SIZE;
}

/* ══════════════════════════════════════════════════════════════════
   EPOCH-BASED GC [6][7]
   ══════════════════════════════════════════════════════════════════ */

static void epoch_gc_start(struct arena *a, int freq) {
	uint32_t epoch = atomic_fetch_add_explicit(&a->epoch_ctl.global_epoch, 1,
		memory_order_relaxed) + 1;
	atomic_fetch_add_explicit(&a->epoch_ctl.evacuating, 1, memory_order_acquire);

	for (int sc = 0; sc < ARENA_SLAB_SIZES; sc++) {
		struct arena_segment **segs = a->arenas[freq][sc].u.segs;
		if (!segs) continue;

		for (size_t i = 0; i < a->arenas[freq][sc].count; i++) {
			struct arena_segment *seg = segs[i];
			if (!seg) continue;

			uint64_t ctrl = atomic_load_explicit(&seg->hdr.control,
				memory_order_relaxed);
			uint64_t used = (ctrl >> 48) & 0xFFFF;
			uint64_t threshold_numer = (freq == ARENA_FREQ_COLD)
				? a->epoch_ctl.compact_trigger
				: 50;

			if (used * 100 > ARENA_SEG_SLOTS * threshold_numer) {
				atomic_fetch_or_explicit(&seg->hdr.flags, 0x01,
					memory_order_release);
				atomic_store_explicit(&seg->hdr.epoch, epoch,
					memory_order_release);
			}
		}
	}

	atomic_fetch_sub_explicit(&a->epoch_ctl.evacuating, 1,
		memory_order_relaxed);
    a->compactions++;
}

/* ══════════════════════════════════════════════════════════════════
   HARDWARE-AWARE PREFETCHING [4]
   ══════════════════════════════════════════════════════════════════ */

static inline void prefetch_range(const void *ptr, size_t len) {
    if (!ptr || len == 0) return;
    const uint8_t *p = (const uint8_t *)ptr;
    for (size_t i = 0; i < len; i += 64) {
        __builtin_prefetch(p + i, 0, 2);
    }
}

/*
 * Opt-in aligned allocations retain the ordinary allocation so arena_free can
 * return it through its existing size-class and segment paths. The header is
 * immediately before the aligned payload and is itself naturally aligned.
 */
typedef struct {
    void *raw;
    size_t raw_size;
} arena_aligned_allocation_t;

static bool arena_alignment_valid(size_t alignment) {
    return alignment != 0 && (alignment & (alignment - 1)) == 0;
}

static bool arena_aligned_raw_size(size_t size, size_t alignment,
                                   size_t *raw_size) {
    if (size == 0 || !arena_alignment_valid(alignment)) return false;

    if (alignment < _Alignof(arena_aligned_allocation_t))
        alignment = _Alignof(arena_aligned_allocation_t);

    if (size > SIZE_MAX - sizeof(arena_aligned_allocation_t)) return false;
    size_t with_header = size + sizeof(arena_aligned_allocation_t);
    if (with_header > SIZE_MAX - (alignment - 1)) return false;

    *raw_size = with_header + alignment - 1;
    return true;
}

/* ══════════════════════════════════════════════════════════════════
   PUBLIC API
   ══════════════════════════════════════════════════════════════════ */

struct arena *arena_create(size_t initial_capacity) {
    (void)initial_capacity;

    struct arena *a = calloc(1, sizeof(struct arena));
    if (!a) return NULL;

    a->config.enable_prefetch = 1;
    a->config.enable_thread_cache = 1;

	for (int sc = 0; sc < ARENA_SLAB_SIZES; sc++) {
		struct arena_slab_set *set = calloc(1, sizeof(*set));
		if (!set) goto fail;
		if (pthread_mutex_init(&set->lock, NULL) != 0) {
			free(set);
			goto fail;
		}
		a->arenas[ARENA_FREQ_WARM][sc].u.slabs = set;
		atomic_store_explicit(&set->slab_count, 0, memory_order_relaxed);
		atomic_store_explicit(&set->total_slots, 0, memory_order_relaxed);
		atomic_store_explicit(&set->free_slots, 0, memory_order_relaxed);
	}

	for (int sc = 0; sc < ARENA_SLAB_SIZES; sc++) {
		a->arenas[ARENA_FREQ_COLD][sc].u.segs = calloc(ARENA_COLD_SEGS_PER_CLASS,
			sizeof(struct arena_segment *));
		if (!a->arenas[ARENA_FREQ_COLD][sc].u.segs) goto fail;
		for (int i = 0; i < ARENA_COLD_SEGS_PER_CLASS; i++) {
			a->arenas[ARENA_FREQ_COLD][sc].u.segs[i] = seg_create(
				ARENA_FREQ_COLD, (uint8_t)sc);
		}
		a->arenas[ARENA_FREQ_COLD][sc].count = ARENA_COLD_SEGS_PER_CLASS;
	}

    a->deferred = calloc(1, sizeof(struct arena_deferred));
    if (!a->deferred) goto fail;

    a->epoch_ctl.global_epoch = 0;
    a->epoch_ctl.evacuating = 0;
    a->epoch_ctl.completed = 0;
	a->epoch_ctl.compact_trigger = 50;

	a->prefetch_ctl.enabled = a->config.enable_prefetch;
    a->prefetch_ctl.prefetch_distance = 2;

    return a;

fail:
	arena_destroy(a);
	return NULL;
}

void arena_destroy(struct arena *a) {
    if (!a) return;

    if (a->deferred) {
        arena_flush_deferred(a);
        free(a->deferred);
    }

    tcache_clear(a, true);
    sys_alloc_release_owner(a);

    for (int sc = 0; sc < ARENA_SLAB_SIZES; sc++) {
        struct arena_slab_set *set = a->arenas[ARENA_FREQ_WARM][sc].u.slabs;
        if (set) {
			pthread_mutex_lock(&set->lock);
            int count = atomic_load_explicit(&set->slab_count, memory_order_relaxed);
            for (int i = 0; i < count && i < 8; i++) {
                if (set->slabs[i]) {
                    mapping_release(set->slabs[i], set->slabs[i]->mmap_size);
                }
            }
			pthread_mutex_unlock(&set->lock);
			pthread_mutex_destroy(&set->lock);
            free(set);
        }
    }

    for (int sc = 0; sc < ARENA_SLAB_SIZES; sc++) {
        if (a->arenas[ARENA_FREQ_COLD][sc].u.segs) {
            for (int i = 0; i < ARENA_COLD_SEGS_PER_CLASS; i++) {
                if (a->arenas[ARENA_FREQ_COLD][sc].u.segs[i]) {
                    mapping_release(a->arenas[ARENA_FREQ_COLD][sc].u.segs[i],
                           ARENA_SEG_SIZE);
                }
            }
            free(a->arenas[ARENA_FREQ_COLD][sc].u.segs);
        }
    }

    free(a);
}

void *arena_alloc(struct arena *a, size_t size) {
    if (ARENA_UNLIKELY(!a || size == 0)) return NULL;

    if (ARENA_LIKELY(size <= 128)) {
        int sc = size_to_slab_class(size);

        if (a->config.enable_thread_cache) {
            void *cached = tcache_try_get(a, sc);
            if (cached) {
                if (a->prefetch_ctl.enabled)
                    prefetch_range(cached, size);
                return cached;
            }
        }

        if (sc >= 0 && sc < ARENA_SLAB_SIZES &&
            a->arenas[ARENA_FREQ_WARM][sc].u.slabs) {
            void *ptr = slab_set_alloc(a->arenas[ARENA_FREQ_WARM][sc].u.slabs, sc);
            if (ptr) {
                atomic_fetch_add_explicit(&a->alloc_count, 1, memory_order_relaxed);
                atomic_fetch_add_explicit(&a->alloc_bytes, size, memory_order_relaxed);
                if (a->prefetch_ctl.enabled)
                    prefetch_range(ptr, size);
                return ptr;
            }
        }

        for (int i = 0; i < ARENA_COLD_SEGS_PER_CLASS; i++) {
            struct arena_segment *seg = a->arenas[ARENA_FREQ_COLD][sc].u.segs
                ? a->arenas[ARENA_FREQ_COLD][sc].u.segs[i] : NULL;
            if (seg) {
                void *ptr = seg_alloc(seg, size);
                if (ptr) {
                    atomic_fetch_add_explicit(&a->alloc_count, 1, memory_order_relaxed);
                    atomic_fetch_add_explicit(&a->alloc_bytes, size, memory_order_relaxed);
                    return ptr;
                }
            }
        }
    }

    if (size <= 4096) {
        int sc = size_to_slab_class(size > 128 ? 128 : size);
        for (int i = 0; i < ARENA_COLD_SEGS_PER_CLASS; i++) {
            struct arena_segment *seg = a->arenas[ARENA_FREQ_COLD][sc].u.segs
                ? a->arenas[ARENA_FREQ_COLD][sc].u.segs[i] : NULL;
            if (seg) {
                void *ptr = seg_alloc(seg, size);
                if (ptr) {
                    atomic_fetch_add_explicit(&a->alloc_count, 1, memory_order_relaxed);
                    atomic_fetch_add_explicit(&a->alloc_bytes, size, memory_order_relaxed);
                    return ptr;
                }
            }
        }
    }

    void *ptr = sys_alloc(a, size);
    if (ptr) {
        atomic_fetch_add_explicit(&a->alloc_count, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&a->alloc_bytes, size, memory_order_relaxed);
    }
    return ptr;
}

void *arena_alloc_aligned(struct arena *a, size_t size, size_t alignment) {
    if (!a) return NULL;

    size_t raw_size;
    if (!arena_aligned_raw_size(size, alignment, &raw_size)) return NULL;

    if (alignment < _Alignof(arena_aligned_allocation_t))
        alignment = _Alignof(arena_aligned_allocation_t);

    void *raw = arena_alloc(a, raw_size);
    if (!raw) return NULL;

    uintptr_t raw_address = (uintptr_t)raw;
    if (raw_address > UINTPTR_MAX - sizeof(arena_aligned_allocation_t)) {
        arena_free(a, raw, raw_size);
        return NULL;
    }

    uintptr_t start = raw_address + sizeof(arena_aligned_allocation_t);
    if (start > UINTPTR_MAX - (alignment - 1)) {
        arena_free(a, raw, raw_size);
        return NULL;
    }

    uintptr_t aligned = (start + alignment - 1) &
        ~(uintptr_t)(alignment - 1);
    arena_aligned_allocation_t *header =
        (arena_aligned_allocation_t *)(aligned -
                                       sizeof(arena_aligned_allocation_t));
    header->raw = raw;
    header->raw_size = raw_size;
    return (void *)aligned;
}

void *arena_realloc(struct arena *a, void *ptr, size_t old_size, size_t new_size) {
    if (!a) return NULL;
    if (new_size == 0) {
        arena_free(a, ptr, old_size);
        return NULL;
    }
    if (!ptr) return arena_alloc(a, new_size);

    if (old_size <= 128 && new_size <= 128 &&
        size_to_slab_class(old_size) == size_to_slab_class(new_size))
        return ptr;

    void *new_ptr = arena_alloc(a, new_size);
    if (!new_ptr) return NULL;

    size_t copy = old_size < new_size ? old_size : new_size;
    memcpy(new_ptr, ptr, copy);

    arena_free(a, ptr, old_size);
    return new_ptr;
}

static void arena_free_uncached(struct arena *a, void *ptr, size_t size) {
    if (ARENA_UNLIKELY(!a || !ptr)) return;

    if (ARENA_LIKELY(size <= 128)) {
        int sc = size_to_slab_class(size);

        if (sc >= 0 && sc < ARENA_SLAB_SIZES &&
            a->arenas[ARENA_FREQ_WARM][sc].u.slabs) {
            if (slab_set_free(a->arenas[ARENA_FREQ_WARM][sc].u.slabs, ptr))
                return;
        }

        for (int s = 0; s < ARENA_SLAB_SIZES; s++) {
            if (s == sc) continue;
            if (a->arenas[ARENA_FREQ_WARM][s].u.slabs &&
                slab_set_free(a->arenas[ARENA_FREQ_WARM][s].u.slabs, ptr))
                return;
        }
    }

    if (size <= 4096) {
        for (int sc = 0; sc < ARENA_SLAB_SIZES; sc++) {
            if (a->arenas[ARENA_FREQ_COLD][sc].u.segs) {
                for (int i = 0; i < ARENA_COLD_SEGS_PER_CLASS; i++) {
                    struct arena_segment *seg =
                        a->arenas[ARENA_FREQ_COLD][sc].u.segs[i];
                    if (seg && seg_free(seg, ptr, size))
                        return;
                }
            }
        }
    }

    sys_free(a, ptr);
}

void arena_free(struct arena *a, void *ptr, size_t size) {
    if (ARENA_UNLIKELY(!a || !ptr)) return;
    if (size <= 128 && a->config.enable_thread_cache &&
        tcache_put(a, ptr, size_to_slab_class(size))) return;
    arena_free_uncached(a, ptr, size);
}

void arena_free_aligned(struct arena *a, void *ptr) {
    if (!a || !ptr) return;

    arena_aligned_allocation_t *header =
        (arena_aligned_allocation_t *)((uintptr_t)ptr -
                                       sizeof(arena_aligned_allocation_t));
    arena_free(a, header->raw, header->raw_size);
}

void arena_free_deferred(struct arena *a, void *ptr, size_t size) {
    if (!a || !ptr) return;

    struct arena_deferred *d = a->deferred;
    if (ARENA_LIKELY(d && d->count < ARENA_DEFERRED_BATCH)) {
        d->entries[d->count].ptr = ptr;
        d->entries[d->count].size = size;
        d->count++;
        return;
    }

    arena_free(a, ptr, size);
}

void arena_flush_deferred(struct arena *a) {
    if (!a || !a->deferred) return;

    struct arena_deferred *d = a->deferred;
    unsigned int count = d->count;
    d->count = 0;

    for (unsigned int i = 0; i < count; i++) {
        arena_free(a, d->entries[i].ptr, d->entries[i].size);
    }
}

void arena_clear(struct arena *a) {
    if (!a) return;

    if (a->deferred) a->deferred->count = 0;
    tcache_clear(a, false);
    sys_alloc_release_owner(a);

    for (int sc = 0; sc < ARENA_SLAB_SIZES; sc++) {
        struct arena_slab_set *set = a->arenas[ARENA_FREQ_WARM][sc].u.slabs;
        if (set) {
			pthread_mutex_lock(&set->lock);
            int count = atomic_load_explicit(&set->slab_count, memory_order_relaxed);
            for (int i = 0; i < count && i < 8; i++) {
                if (set->slabs[i]) {
                    for (int w = 0; w < 4; w++) {
						set->slabs[i]->bitmap[w] = 0;
                    }
					memset(set->slabs[i]->free_stack, 0,
					       sizeof(set->slabs[i]->free_stack));
                    atomic_store_explicit(&set->slabs[i]->used_count, 0, memory_order_relaxed);
                    atomic_store_explicit(&set->slabs[i]->free_top, 0, memory_order_relaxed);
                }
            }
            unsigned int total = atomic_load_explicit(&set->total_slots, memory_order_relaxed);
            atomic_store_explicit(&set->free_slots, total, memory_order_relaxed);
			pthread_mutex_unlock(&set->lock);
        }

	if (a->arenas[ARENA_FREQ_COLD][sc].u.segs) {
		for (int i = 0; i < ARENA_COLD_SEGS_PER_CLASS; i++) {
			struct arena_segment *seg = a->arenas[ARENA_FREQ_COLD][sc].u.segs[i];
			if (seg) {
				for (unsigned j = 0; j < ARENA_SEG_BITMAP_WORDS; j++)
					atomic_store_explicit(&seg->hdr.free_bitmap[j],
						UINT64_MAX, memory_order_relaxed);
				uint64_t ctrl = atomic_load_explicit(&seg->hdr.control,
					memory_order_relaxed);
				ctrl &= ~(0xFFFFULL << 48);
				atomic_store_explicit(&seg->hdr.control, ctrl,
					memory_order_relaxed);
				atomic_store_explicit(&seg->hdr.epoch, 0, memory_order_relaxed);
				seg->hdr.flags = 0;
			}
		}
	}
    }

    atomic_store_explicit(&a->alloc_count, 0, memory_order_relaxed);
    atomic_store_explicit(&a->alloc_bytes, 0, memory_order_relaxed);
}

void arena_compact(struct arena *a, int freq) {
    if (!a) return;
    epoch_gc_start(a, freq);
}

int arena_get_stats(const struct arena *a, size_t *out) {
    if (!a || !out) return -1;

    size_t total = 0, used = 0, waste = 0;

    for (int sc = 0; sc < ARENA_SLAB_SIZES; sc++) {
        const struct arena_slab_set *set = a->arenas[ARENA_FREQ_WARM][sc].u.slabs;
        if (set) {
            unsigned int total_slots = atomic_load_explicit(&set->total_slots, memory_order_relaxed);
            unsigned int free_slots = atomic_load_explicit(&set->free_slots, memory_order_relaxed);
            total += (size_t)total_slots * g_slab_sizes[sc];
            used += (size_t)(total_slots - free_slots) * g_slab_sizes[sc];
            waste += (size_t)free_slots * g_slab_sizes[sc];
        }
    }

    for (int sc = 0; sc < ARENA_SLAB_SIZES; sc++) {
        if (a->arenas[ARENA_FREQ_COLD][sc].u.segs) {
            for (int i = 0; i < ARENA_COLD_SEGS_PER_CLASS; i++) {
                if (a->arenas[ARENA_FREQ_COLD][sc].u.segs[i]) {
                    total += ARENA_SEG_SIZE;
                    uint64_t ctrl = atomic_load_explicit(
                        &a->arenas[ARENA_FREQ_COLD][sc].u.segs[i]->hdr.control,
                        memory_order_relaxed);
                    uint64_t seg_used = ((ctrl >> 48) & 0xFFFF) * 64;
                    used += seg_used;
                    waste += ARENA_SEG_SIZE - seg_used;
                }
            }
        }
    }

    out[ARENA_STAT_TOTAL] = total;
    out[ARENA_STAT_USED] = used;
    out[ARENA_STAT_WASTE] = waste;
    out[ARENA_STAT_COMPACTIONS] = a->compactions;
    out[ARENA_STAT_WRITE_AMP] = a->write_amplification;

    return 0;
}

size_t arena_size(const struct arena *a) {
    if (!a) return 0;
    return atomic_load_explicit(&a->alloc_bytes, memory_order_relaxed);
}

size_t arena_capacity(const struct arena *a) {
    if (!a) return 0;

    size_t total = 0;

    for (int sc = 0; sc < ARENA_SLAB_SIZES; sc++) {
        const struct arena_slab_set *set = a->arenas[ARENA_FREQ_WARM][sc].u.slabs;
        if (set) {
            total += (size_t)atomic_load_explicit(&set->total_slots, memory_order_relaxed) * g_slab_sizes[sc];
        }
    }

    for (int sc = 0; sc < ARENA_SLAB_SIZES; sc++) {
        if (a->arenas[ARENA_FREQ_COLD][sc].u.segs) {
            total += (size_t)a->arenas[ARENA_FREQ_COLD][sc].count * ARENA_SEG_SIZE;
        }
    }

    return total;
}

bool arena_contains(const struct arena *a, const void *ptr) {
    if (!a || !ptr) return false;

    for (int sc = 0; sc < ARENA_SLAB_SIZES; sc++) {
        const struct arena_slab_set *set = a->arenas[ARENA_FREQ_WARM][sc].u.slabs;
        if (set && slab_set_contains((struct arena_slab_set *)set, (void *)ptr))
            return true;
    }

    for (int sc = 0; sc < ARENA_SLAB_SIZES; sc++) {
        if (a->arenas[ARENA_FREQ_COLD][sc].u.segs) {
            for (int i = 0; i < ARENA_COLD_SEGS_PER_CLASS; i++) {
                struct arena_segment *seg = a->arenas[ARENA_FREQ_COLD][sc].u.segs[i];
                if (seg && seg_contains(seg, (void *)ptr))
                    return true;
            }
        }
    }

    if (sys_alloc_contains(a, ptr))
        return true;

    return false;
}
