#ifndef DRAUGR_ALLOC_H
#define DRAUGR_ALLOC_H

#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef DRAUGR_USE_MALLOC
struct arena;  /* forward decl — pointer types don't need a full definition */
#endif

#ifdef DRAUGR_USE_MALLOC

#define DRAUGR_ALLOC(ctx, sz) malloc(sz)
#define DRAUGR_FREE(ctx, ptr, sz) free(ptr)
#define DRAUGR_REALLOC(ctx, ptr, os, ns) realloc(ptr, ns)
static inline void *draugr_checked_calloc(size_t n, size_t sz) {
    if (n != 0 && sz > SIZE_MAX / n) return NULL;
    return calloc(n, sz);
}

#define DRAUGR_CALLOC(ctx, n, sz) draugr_checked_calloc((n), (sz))

#else

#include "draugr/arena.h"

static inline void *DRAUGR_ALLOC(void *ctx, size_t size) {
    if (!ctx) return malloc(size);
    if (size == 0) size = 1;
    return arena_alloc(ctx, size);
}

static inline void DRAUGR_FREE(void *ctx, void *ptr, size_t size) {
    if (!ctx) { free(ptr); return; }
    if (size == 0) size = 1;
    arena_free(ctx, ptr, size);
}

static inline void *DRAUGR_REALLOC(void *ctx, void *ptr,
 size_t old_sz, size_t new_sz) {
 (void)old_sz;
    if (!ctx) return realloc(ptr, new_sz);
    if (new_sz == 0) new_sz = 1;
 return arena_realloc(ctx, ptr, old_sz, new_sz);
}

static inline void *DRAUGR_CALLOC(void *ctx, size_t n, size_t sz) {
    if (n != 0 && sz > SIZE_MAX / n) return NULL;
    if (!ctx) return calloc(n, sz);
    size_t total = n * sz;
    if (total == 0) total = 1;
    void *p = arena_alloc(ctx, total);
    if (p) memset(p, 0, total);
    return p;
}

#endif

/*
 * Paired aligned allocation helpers for internal users that require more
 * alignment than an allocator's ordinary small-object path promises. The
 * requested alignment must be a nonzero power of two. Ordinary DRAUGR_ALLOC
 * and DRAUGR_CALLOC retain their existing behavior.
 */
typedef struct {
    void *raw;
} draugr_aligned_allocation_t;

static inline bool draugr_alignment_valid(size_t alignment) {
    return alignment != 0 && (alignment & (alignment - 1)) == 0;
}

/* Exact malloc request made by draugr_malloc_aligned_calloc, not the
 * allocator's internal usable size. */
static inline bool draugr_malloc_aligned_size(size_t count,
                                               size_t element_size,
                                               size_t alignment,
                                               size_t *out) {
    if (!out || count == 0 || element_size == 0 ||
        !draugr_alignment_valid(alignment) ||
        count > SIZE_MAX / element_size)
        return false;
    if (alignment < _Alignof(draugr_aligned_allocation_t))
        alignment = _Alignof(draugr_aligned_allocation_t);
    size_t payload = count * element_size;
    if (payload > SIZE_MAX - sizeof(draugr_aligned_allocation_t) ||
        payload + sizeof(draugr_aligned_allocation_t) >
            SIZE_MAX - (alignment - 1))
        return false;
    *out = payload + sizeof(draugr_aligned_allocation_t) + alignment - 1;
    return true;
}

static inline void *draugr_malloc_aligned_calloc(size_t count,
                                                  size_t element_size,
                                                  size_t alignment) {
    size_t raw_size;
    if (!draugr_malloc_aligned_size(count, element_size, alignment,
                                    &raw_size)) return NULL;

    if (alignment < _Alignof(draugr_aligned_allocation_t))
        alignment = _Alignof(draugr_aligned_allocation_t);

    size_t payload_size = count * element_size;
    void *raw = malloc(raw_size);
    if (!raw) return NULL;

    uintptr_t raw_address = (uintptr_t)raw;
    if (raw_address > UINTPTR_MAX - sizeof(draugr_aligned_allocation_t)) {
        free(raw);
        return NULL;
    }
    uintptr_t start = raw_address + sizeof(draugr_aligned_allocation_t);
    if (start > UINTPTR_MAX - (alignment - 1)) {
        free(raw);
        return NULL;
    }

    uintptr_t aligned = (start + alignment - 1) &
        ~(uintptr_t)(alignment - 1);
    draugr_aligned_allocation_t *header =
        (draugr_aligned_allocation_t *)(aligned -
                                        sizeof(draugr_aligned_allocation_t));
    header->raw = raw;
    memset((void *)aligned, 0, payload_size);
    return (void *)aligned;
}

static inline void draugr_malloc_aligned_free(void *ptr) {
    if (!ptr) return;
    draugr_aligned_allocation_t *header =
        (draugr_aligned_allocation_t *)((uintptr_t)ptr -
                                        sizeof(draugr_aligned_allocation_t));
    free(header->raw);
}

#ifdef DRAUGR_USE_MALLOC

#define DRAUGR_ALIGNED_CALLOC(ctx, n, sz, alignment) \
    draugr_malloc_aligned_calloc((n), (sz), (alignment))
#define DRAUGR_ALIGNED_FREE(ctx, ptr) draugr_malloc_aligned_free((ptr))

#else

static inline void *DRAUGR_ALIGNED_CALLOC(void *ctx, size_t count,
                                           size_t element_size,
                                           size_t alignment) {
    if (!ctx)
        return draugr_malloc_aligned_calloc(count, element_size, alignment);
    if (count == 0 || element_size == 0 ||
        count > SIZE_MAX / element_size)
        return NULL;

    size_t payload_size = count * element_size;
    void *ptr = arena_alloc_aligned(ctx, payload_size, alignment);
    if (ptr) memset(ptr, 0, payload_size);
    return ptr;
}

static inline void DRAUGR_ALIGNED_FREE(void *ctx, void *ptr) {
    if (!ctx) {
        draugr_malloc_aligned_free(ptr);
        return;
    }
    arena_free_aligned(ctx, ptr);
}

#endif

#ifdef __cplusplus
}
#endif

#endif
