/**
 * test_arena_concurrent.c — Concurrent arena tests
 *
 * Tests:
 *   1. Slab allocator under multi-threaded contention
 */

#include "draugr/arena.h"
#include "draugr/arena_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <stdatomic.h>

static int tests_run = 0;
static int tests_failed = 0;

#define TEST_ASSERT(cond, msg) do { \
    tests_run++; \
    if (!(cond)) { \
        printf("FAIL: %s (line %d)\n", msg, __LINE__); \
        tests_failed++; \
    } \
} while(0)

#define TEST_ASSERT_EQ(a, b, msg) TEST_ASSERT((a) == (b), msg)

/* ══════════════════════════════════════════════════════════════════
   Test 1: Concurrent slab_set_alloc under contention
   Multiple threads allocate from the same arena simultaneously.
   ══════════════════════════════════════════════════════════════════ */

#define SLAB_NTHREADS 8
#define SLAB_ALLOCS_PER_THREAD 200

typedef struct {
    struct arena *arena;
    atomic_int alloc_ok;
    void *ptrs[SLAB_ALLOCS_PER_THREAD];
} slab_thread_ctx_t;

static void *slab_allocator(void *arg) {
    slab_thread_ctx_t *ctx = arg;

    for (int i = 0; i < SLAB_ALLOCS_PER_THREAD; i++) {
        void *p = arena_alloc(ctx->arena, 16);
        if (p) {
            memset(p, (uint8_t)(i & 0xFF), 16);
            ctx->ptrs[i] = p;
            atomic_fetch_add(&ctx->alloc_ok, 1);
        } else {
            ctx->ptrs[i] = NULL;
        }
    }
    return NULL;
}

static void test_concurrent_slab_alloc(void) {
    printf("Running: %s\n", __func__);

    struct arena *a = arena_create(0);
    TEST_ASSERT(a != NULL, "arena_create returned NULL");

    slab_thread_ctx_t tctx[SLAB_NTHREADS];
    pthread_t threads[SLAB_NTHREADS];

    for (int t = 0; t < SLAB_NTHREADS; t++) {
        tctx[t].arena = a;
        atomic_store(&tctx[t].alloc_ok, 0);
        memset(tctx[t].ptrs, 0, sizeof(tctx[t].ptrs));
    }

    for (int t = 0; t < SLAB_NTHREADS; t++) {
        pthread_create(&threads[t], NULL, slab_allocator, &tctx[t]);
    }

    for (int t = 0; t < SLAB_NTHREADS; t++) {
        pthread_join(threads[t], NULL);
    }

    int total_ok = 0;
    for (int t = 0; t < SLAB_NTHREADS; t++) {
        total_ok += atomic_load(&tctx[t].alloc_ok);
    }
    TEST_ASSERT(total_ok > 0, "expected some successful allocations");

    int n_ptrs = 0;
    void **all_ptrs = calloc((size_t)total_ok, sizeof(void *));
    TEST_ASSERT(all_ptrs != NULL, "calloc failed");

    for (int t = 0; t < SLAB_NTHREADS; t++) {
        for (int i = 0; i < SLAB_ALLOCS_PER_THREAD; i++) {
            if (tctx[t].ptrs[i]) {
                all_ptrs[n_ptrs++] = tctx[t].ptrs[i];
            }
        }
    }
    TEST_ASSERT_EQ(n_ptrs, total_ok, "pointer count mismatch");

    for (int i = 1; i < n_ptrs; i++) {
        void *key = all_ptrs[i];
        int j = i - 1;
        while (j >= 0 && all_ptrs[j] > key) {
            all_ptrs[j + 1] = all_ptrs[j];
            j--;
        }
        all_ptrs[j + 1] = key;
    }

    int dupes = 0;
    for (int i = 1; i < n_ptrs; i++) {
        if (all_ptrs[i] == all_ptrs[i - 1]) dupes++;
    }
    TEST_ASSERT_EQ(dupes, 0, "duplicate pointers found — slab corruption");
    free(all_ptrs);

    arena_destroy(a);
}

struct segment_reuse {
    struct arena *arena;
    atomic_bool ready;
    uintptr_t address;
};

static uintptr_t write_segment(struct arena *a) {
    /* Bypass the warm slabs and thread cache. Touch every granule. */
    unsigned char *p = arena_alloc(a, 256);
    if (!p) return 0;
    uintptr_t address = (uintptr_t)p;
    for (size_t i = 0; i < 256; i += ARENA_SEG_GRANULARITY)
        ((volatile unsigned char *)p)[i] = 1;
    arena_free(a, p, 256);
    return address;
}

static void *reuse_segment(void *arg) {
    struct segment_reuse *ctx = arg;
    /* Schedule reuse without supplying the happens-before edge under test. */
    while (!atomic_load_explicit(&ctx->ready, memory_order_relaxed)) {}
    ctx->address = write_segment(ctx->arena);
    return NULL;
}

static void test_segment_reuse(void) {
    struct segment_reuse ctx = {.arena = arena_create(0)};
    TEST_ASSERT(ctx.arena != NULL, "could not create arena for segment reuse");
    if (!ctx.arena) return;
    atomic_init(&ctx.ready, false);
    pthread_t thread;
    int rc = pthread_create(&thread, NULL, reuse_segment, &ctx);
    TEST_ASSERT(rc == 0, "could not start segment reuse worker");
    if (rc == 0) {
        uintptr_t first = write_segment(ctx.arena);
        atomic_store_explicit(&ctx.ready, true, memory_order_relaxed);
        pthread_join(thread, NULL);
        TEST_ASSERT(first && ctx.address == first, "expected first-fit segment reuse");
    }
    arena_destroy(ctx.arena);
}

struct cache_race {
    struct arena *live, *retired, *replacement;
    atomic_int phase;
    atomic_bool destroyed;
    bool ok;
};

static bool cache_round_trip(struct arena *a) {
    void *p = arena_alloc(a, 16);
    if (!p) return false;
    bool owned = arena_contains(a, p);
    arena_free(a, p, 16);
    return owned;
}

static void *cache_worker(void *arg) {
    struct cache_race *ctx = arg;
    /* Put the retiring node ahead of the live one in this thread's list. */
    ctx->ok = cache_round_trip(ctx->live) && cache_round_trip(ctx->retired);
    atomic_store(&ctx->phase, 1);
    while (atomic_load(&ctx->phase) == 1) {}
    for (unsigned i = 0; i < 4096; ++i)
        if (!cache_round_trip(ctx->live)) ctx->ok = false;
    while (!atomic_load(&ctx->destroyed)) {}
    if (!cache_round_trip(ctx->replacement)) ctx->ok = false;
    return NULL;
}

static void test_cross_arena_invalidation(void) {
    struct cache_race ctx = {
        .live = arena_create(0), .retired = arena_create(0),
        .replacement = arena_create(0)
    };
    atomic_init(&ctx.phase, 0);
    atomic_init(&ctx.destroyed, false);
    pthread_t thread;
    bool ready = ctx.live && ctx.retired && ctx.replacement;
    bool started = ready && pthread_create(&thread, NULL, cache_worker, &ctx) == 0;
    TEST_ASSERT(started, "could not start cross-arena test");
    if (started) {
        while (atomic_load(&ctx.phase) != 1) {}
        atomic_store(&ctx.phase, 2);
        arena_destroy(ctx.retired);
        atomic_store(&ctx.destroyed, true);
        pthread_join(thread, NULL);
        TEST_ASSERT(ctx.ok, "cache returned memory from a different arena");
    } else if (ctx.retired) {
        arena_destroy(ctx.retired);
    }
    if (ctx.live) arena_destroy(ctx.live);
    if (ctx.replacement) arena_destroy(ctx.replacement);
}

/* ══════════════════════════════════════════════════════════════════
   Main
   ══════════════════════════════════════════════════════════════════ */

int main(void) {
    printf("=== Arena Concurrent Tests ===\n\n");

    test_concurrent_slab_alloc();
    test_cross_arena_invalidation();
    test_segment_reuse();

    printf("\n=== Results ===\n");
    printf("Tests run: %d\n", tests_run);
    printf("Tests failed: %d\n", tests_failed);

    return tests_failed > 0 ? 1 : 0;
}
