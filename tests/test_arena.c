/**
 * test_arena.c — Tests for Draugr Arena v4 Allocator
 */

#include "draugr/arena.h"
#include "draugr/arena_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#if defined(__SANITIZE_ADDRESS__)
#include <sanitizer/asan_interface.h>
#define ARENA_TEST_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#include <sanitizer/asan_interface.h>
#define ARENA_TEST_ASAN 1
#endif
#endif

static int tests_run = 0;
static int tests_failed = 0;

#define TEST_ASSERT(cond, msg) do { \
    tests_run++; \
    if (!(cond)) { \
        printf("FAIL: %s (line %d)\n", msg, __LINE__); \
        tests_failed++; \
    } \
} while(0)

#define TEST_ASSERT_PTR(ptr, msg) TEST_ASSERT((ptr) != NULL, msg)
#define TEST_ASSERT_EQ(a, b, msg) TEST_ASSERT((a) == (b), msg)
#define TEST_ASSERT_NEQ(a, b, msg) TEST_ASSERT((a) != (b), msg)

static void test_arena_create_destroy(void) {
    printf("Running: %s\n", __func__);

    struct arena *a = arena_create(0);
    TEST_ASSERT_PTR(a, "arena_create returned NULL");

    for (int i = 0; i < 10; i++) {
        void *p = arena_alloc(a, 32);
        TEST_ASSERT_PTR(p, "arena_alloc(32) returned NULL");
        memset(p, 0xAA, 32);
    }

    arena_destroy(a);
}

static void test_arena_alloc_small(void) {
    printf("Running: %s\n", __func__);

    struct arena *a = arena_create(64 * 1024);
    TEST_ASSERT_PTR(a, "arena_create returned NULL");

    size_t sizes[] = {16, 32, 64, 128};
    for (int s = 0; s < 4; s++) {
        void *ptrs[100];
        for (int i = 0; i < 100; i++) {
            ptrs[i] = arena_alloc(a, sizes[s]);
            TEST_ASSERT_PTR(ptrs[i], "arena_alloc small returned NULL");
            memset(ptrs[i], (uint8_t)(i & 0xFF), sizes[s]);
        }
        for (int i = 0; i < 100; i++) {
            arena_free(a, ptrs[i], sizes[s]);
        }
    }

    arena_destroy(a);
}

static void test_arena_alloc_256(void) {
    printf("Running: %s\n", __func__);

    struct arena *a = arena_create(64 * 1024);
    TEST_ASSERT_PTR(a, "arena_create returned NULL");

    for (int i = 0; i < 50; i++) {
        void *ptr = arena_alloc(a, 256);
        TEST_ASSERT_PTR(ptr, "arena_alloc(256) returned NULL");
        memset(ptr, 0xBB, 256);
        arena_free(a, ptr, 256);
    }

    arena_destroy(a);
}

static void test_arena_alloc_large(void) {
    printf("Running: %s\n", __func__);

    struct arena *a = arena_create(64 * 1024);
    TEST_ASSERT_PTR(a, "arena_create returned NULL");

    for (int i = 0; i < 10; i++) {
        void *ptr = arena_alloc(a, 512);
        TEST_ASSERT_PTR(ptr, "arena_alloc(512) returned NULL");
        memset(ptr, 0xAA, 512);
        arena_free(a, ptr, 512);
    }

    for (int i = 0; i < 10; i++) {
        void *ptr = arena_alloc(a, 4096);
        TEST_ASSERT_PTR(ptr, "arena_alloc(4096) returned NULL");
        memset(ptr, 0xCC, 4096);
        arena_free(a, ptr, 4096);
    }

    arena_destroy(a);
}

static void test_arena_alloc_very_large(void) {
    printf("Running: %s\n", __func__);

    struct arena *a = arena_create(64 * 1024);
    TEST_ASSERT_PTR(a, "arena_create returned NULL");

    void *ptr = arena_alloc(a, 65536);
    TEST_ASSERT_PTR(ptr, "arena_alloc(65536) returned NULL");
    memset(ptr, 0xDD, 65536);
    arena_free(a, ptr, 65536);

    arena_destroy(a);
}

static void test_arena_realloc(void) {
    printf("Running: %s\n", __func__);

    struct arena *a = arena_create(64 * 1024);
    TEST_ASSERT_PTR(a, "arena_create returned NULL");

    void *ptr = arena_alloc(a, 64);
    TEST_ASSERT_PTR(ptr, "arena_alloc(64) returned NULL");
    memset(ptr, 0xAB, 64);

    void *ptr2 = arena_realloc(a, ptr, 64, 128);
    TEST_ASSERT_PTR(ptr2, "arena_realloc(64->128) returned NULL");

    void *ptr3 = arena_realloc(a, ptr2, 128, 256);
    TEST_ASSERT_PTR(ptr3, "arena_realloc(128->256) returned NULL");

    arena_free(a, ptr3, 256);
    arena_destroy(a);
}

static void test_arena_stats(void) {
    printf("Running: %s\n", __func__);

    struct arena *a = arena_create(64 * 1024);
    TEST_ASSERT_PTR(a, "arena_create returned NULL");

    size_t stats[ARENA_STAT_COUNT];
    int ret = arena_get_stats(a, stats);
    TEST_ASSERT_EQ(ret, 0, "arena_get_stats returned error");

    TEST_ASSERT(arena_capacity(a) > 0, "arena_capacity should be > 0");

    void *ptrs[100];
    for (int i = 0; i < 100; i++) {
        ptrs[i] = arena_alloc(a, 64);
        TEST_ASSERT_PTR(ptrs[i], "arena_alloc(64) returned NULL");
    }

    size_t sz_after = arena_size(a);
    TEST_ASSERT(sz_after > 0, "arena_size should be > 0 after allocations");

    for (int i = 0; i < 100; i++) {
        arena_free(a, ptrs[i], 64);
    }

    arena_destroy(a);
}

static void test_arena_clear(void) {
    printf("Running: %s\n", __func__);

    struct arena *a = arena_create(64 * 1024);
    TEST_ASSERT_PTR(a, "arena_create returned NULL");

    for (int i = 0; i < 100; i++) {
        void *ptr = arena_alloc(a, 64);
        TEST_ASSERT_PTR(ptr, "arena_alloc(64) returned NULL");
    }

    arena_clear(a);

    for (int i = 0; i < 100; i++) {
        void *ptr = arena_alloc(a, 64);
        TEST_ASSERT_PTR(ptr, "arena_alloc(64) after clear returned NULL");
        arena_free(a, ptr, 64);
    }

    arena_destroy(a);
}

static void test_arena_clear_reclaims_allocation_classes(void) {
    printf("Running: %s\n", __func__);

    struct arena *a = arena_create(0);
    TEST_ASSERT_PTR(a, "arena_create returned NULL");
    if (!a) return;

    void *large = arena_alloc(a, 8192);
    void *deferred = arena_alloc(a, 16);
    TEST_ASSERT_PTR(large, "large allocation returned NULL");
    TEST_ASSERT_PTR(deferred, "deferred allocation returned NULL");
    if (!large || !deferred) {
        arena_destroy(a);
        return;
    }

    TEST_ASSERT(arena_contains(a, large),
                "arena should contain its large allocation");
    arena_free_deferred(a, deferred, 16);
    arena_clear(a);
    TEST_ASSERT(!arena_contains(a, large),
                "clear should release the large allocation mapping");

    void *live[ARENA_SLAB_SLOTS];
    for (size_t i = 0; i < ARENA_SLAB_SLOTS; i++) {
        live[i] = arena_alloc(a, 16);
        TEST_ASSERT_PTR(live[i], "slab allocation after clear returned NULL");
    }

    arena_flush_deferred(a);
    void *next = arena_alloc(a, 16);
    TEST_ASSERT_PTR(next, "allocation after deferred flush returned NULL");
    if (next) {
        bool duplicate = false;
        for (size_t i = 0; i < ARENA_SLAB_SLOTS; i++) {
            if (next == live[i]) {
                duplicate = true;
                break;
            }
        }
        TEST_ASSERT(!duplicate,
                    "clear left a deferred pointer that duplicated a live slot");
    }

    arena_destroy(a);
}

static void test_arena_stress(void) {
    printf("Running: %s\n", __func__);

    struct arena *a = arena_create(256 * 1024);
    TEST_ASSERT_PTR(a, "arena_create returned NULL");

    srand(42);
    void *ptrs[1000];
    size_t sizes[1000];

    for (int i = 0; i < 1000; i++) {
        sizes[i] = (size_t)(rand() % 1024) + 1;
        ptrs[i] = arena_alloc(a, sizes[i]);
        TEST_ASSERT_PTR(ptrs[i], "stress allocation returned NULL");
    }

    for (int i = 0; i < 1000; i++) {
        arena_free(a, ptrs[i], sizes[i]);
    }

    arena_destroy(a);
}

static void test_arena_zero_size(void) {
    printf("Running: %s\n", __func__);

    struct arena *a = arena_create(64 * 1024);
    TEST_ASSERT_PTR(a, "arena_create returned NULL");

    void *ptr = arena_alloc(a, 0);
    TEST_ASSERT(ptr == NULL, "arena_alloc(0) should return NULL");

    arena_destroy(a);
}

static void test_arena_alloc_aligned(void) {
    printf("Running: %s\n", __func__);

    struct arena *a = arena_create(64 * 1024);
    TEST_ASSERT_PTR(a, "arena_create returned NULL");
    if (!a) return;

    const size_t sizes[] = {1, 7, 64, 129, 4097};
    const size_t alignments[] = {1, 8, 16, 64, 256};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        for (size_t j = 0; j < sizeof(alignments) / sizeof(alignments[0]);
             j++) {
            void *ptr = arena_alloc_aligned(a, sizes[i], alignments[j]);
            TEST_ASSERT_PTR(ptr, "arena_alloc_aligned returned NULL");
            if (!ptr) continue;
            TEST_ASSERT((uintptr_t)ptr % alignments[j] == 0,
                        "arena_alloc_aligned returned a misaligned pointer");
            memset(ptr, 0xA5, sizes[i]);
            arena_free_aligned(a, ptr);
        }
    }

    TEST_ASSERT(arena_alloc_aligned(a, 0, 64) == NULL,
                "arena_alloc_aligned(0) should return NULL");
    TEST_ASSERT(arena_alloc_aligned(a, 16, 0) == NULL,
                "zero alignment should be rejected");
    TEST_ASSERT(arena_alloc_aligned(a, 16, 3) == NULL,
                "non-power-of-two alignment should be rejected");
    arena_free_aligned(a, NULL);
    arena_destroy(a);
}

static void test_arena_compact(void) {
    struct arena *a = arena_create(0);
    TEST_ASSERT_PTR(a, "compaction arena");
    if (!a) return;
    const size_t sizes[] = {8, 16, 24, 32, 48, 64, 96, 128, 4096};
    void *live[9][20];
    for (size_t sc = 0; sc < 9; ++sc) {
        for (size_t i = 0; i < 20; ++i) {
            live[sc][i] = arena_alloc(a, sizes[sc]);
            if (!live[sc][i]) abort();
            memset(live[sc][i], (int)i, sizes[sc]);
        }
    }
    for (int freq = ARENA_FREQ_WARM; freq <= ARENA_FREQ_COLD; ++freq)
        arena_compact(a, freq);
    size_t compactions = a->compactions;
    arena_compact(a, -1);
    arena_compact(a, ARENA_FREQ_COUNT);
    TEST_ASSERT_EQ(a->compactions, compactions, "invalid compaction frequency");
    for (size_t sc = 0; sc < 9; ++sc) {
        for (size_t i = 0; i < 20; ++i) {
            unsigned char *bytes = live[sc][i];
            TEST_ASSERT(arena_contains(a, bytes), "compaction changed ownership");
            for (size_t j = 0; j < sizes[sc]; ++j)
                if (bytes[j] != (unsigned char)i) abort();
            arena_free(a, bytes, sizes[sc]);
        }
    }
    arena_compact(a, ARENA_FREQ_COLD);
    size_t stats[ARENA_STAT_COUNT];
    TEST_ASSERT_EQ(arena_get_stats(a, stats), 0, "compaction stats");
    TEST_ASSERT_EQ(stats[ARENA_STAT_USED], 0, "compaction prevented frees");
    void *reused = arena_alloc(a, 4096);
    TEST_ASSERT(reused == live[8][0], "freed segment storage must remain reusable");
    arena_free(a, reused, 4096);
    arena_destroy(a);
}

static void test_arena_tcache_cycle(void) {
    printf("Running: %s\n", __func__);

    struct arena *a = arena_create(64 * 1024);
    TEST_ASSERT_PTR(a, "arena_create returned NULL");

    void *ptrs[100];
    for (int i = 0; i < 100; i++) {
        ptrs[i] = arena_alloc(a, 32);
        TEST_ASSERT_PTR(ptrs[i], "tcache cycle alloc returned NULL");
    }
    for (int i = 0; i < 100; i++) {
        arena_free(a, ptrs[i], 32);
    }
    for (int i = 0; i < 100; i++) {
        ptrs[i] = arena_alloc(a, 32);
        TEST_ASSERT_PTR(ptrs[i], "tcache cycle re-alloc returned NULL");
    }
    for (int i = 0; i < 100; i++) {
        arena_free(a, ptrs[i], 32);
    }

    arena_destroy(a);
}

static void test_arena_tcache_node_reuse(void) {
    printf("Running: %s\n", __func__);

    size_t before = arena_test_tcache_node_count();
    size_t after_first = before;

    for (int i = 0; i < 8; i++) {
        struct arena *a = arena_create(0);
        TEST_ASSERT_PTR(a, "arena_create returned NULL");
        if (!a) return;

        void *ptr = arena_alloc(a, 16);
        TEST_ASSERT_PTR(ptr, "small allocation returned NULL");
        if (ptr) arena_free(a, ptr, 16);
        arena_destroy(a);

        size_t count = arena_test_tcache_node_count();
        if (i == 0) {
            after_first = count;
            TEST_ASSERT(after_first <= before + 1,
                        "first arena cycle allocated too many cache nodes");
        } else {
            TEST_ASSERT_EQ(count, after_first,
                           "destroyed arena cache node was not reused");
        }
    }
}

typedef struct {
    size_t previous_nodes;
    bool aligned;
    bool reused;
    bool usable;
} tcache_alignment_result_t;

static void *tcache_alignment_worker(void *argument) {
    tcache_alignment_result_t *result = argument;
    const size_t sizes[] = {8, 16, 24, 32, 48, 64, 96, 128};
    enum { ARENAS = 8 };
    /* Simultaneously live arenas require distinct cache nodes. A fresh thread
     * exercises allocation first, then reuse, and finally the TLS destructor. */
    for (unsigned cycle = 0; cycle < 2; ++cycle) {
        struct arena *arenas[ARENAS] = {0};
        for (unsigned i = 0; i < ARENAS; ++i) {
            struct arena *a = arenas[i] = arena_create(0);
            if (!a) { result->usable = false; continue; }
            for (unsigned clear = 0; clear < 2; ++clear) {
                for (size_t sc = 0; sc < sizeof(sizes) / sizeof(sizes[0]); ++sc) {
                    void *ptr = arena_alloc(a, sizes[sc]);
                    if (!ptr) { result->usable = false; continue; }
                    /* Payload is only used as bytes: no implicit alignment
                     * requirement is imposed on ordinary arena_alloc. */
                    memset(ptr, 0xA5, sizes[sc]);
                    arena_free(a, ptr, sizes[sc]);
                    void *cached = arena_alloc(a, sizes[sc]);
                    if (cached != ptr) result->reused = false;
                    if (cached) memset(cached, 0x5A, sizes[sc]);
                    else result->usable = false;
                    arena_free(a, cached, sizes[sc]);
                }
                uintptr_t address = arena_test_tcache_address(a);
                if (!address || address % _Alignof(struct arena_tcache) != 0)
                    result->aligned = false;
                arena_clear(a);
            }
        }
        if (arena_test_tcache_node_count() != result->previous_nodes + ARENAS)
            result->reused = false;
        for (unsigned i = 0; i < ARENAS; ++i) arena_destroy(arenas[i]);
    }
    return NULL;
}

static void test_arena_tcache_alignment(void) {
    printf("Running: %s\n", __func__);
    tcache_alignment_result_t result = {
        .previous_nodes = arena_test_tcache_node_count(),
        .aligned = true, .reused = true, .usable = true
    };
    pthread_t thread;
    int status = pthread_create(&thread, NULL, tcache_alignment_worker, &result);
    TEST_ASSERT_EQ(status, 0, "alignment test thread creation failed");
    if (status != 0) return;
    status = pthread_join(thread, NULL);
    TEST_ASSERT_EQ(status, 0, "alignment test thread join failed");
    if (status != 0) abort(); /* The worker may still reference result. */
    TEST_ASSERT(result.aligned, "thread cache storage is not explicitly aligned");
    TEST_ASSERT(result.reused, "thread cache entries or nodes were not reused");
    TEST_ASSERT(result.usable, "thread cache allocation failed");
    TEST_ASSERT_EQ(arena_test_tcache_node_count(), result.previous_nodes,
                   "thread exit leaked cache nodes");
}

static void test_arena_cache_and_system_ownership(void) {
    printf("Running: %s\n", __func__);

    struct arena *first = arena_create(0);
    struct arena *second = arena_create(0);
    TEST_ASSERT_PTR(first, "first arena_create returned NULL");
    TEST_ASSERT_PTR(second, "second arena_create returned NULL");
    if (!first || !second) {
        arena_destroy(first);
        arena_destroy(second);
        return;
    }

    void *first_small = arena_alloc(first, 16);
    TEST_ASSERT_PTR(first_small, "first small allocation returned NULL");
    arena_free(first, first_small, 16);

    void *second_small = arena_alloc(second, 16);
    TEST_ASSERT_PTR(second_small, "second small allocation returned NULL");
    TEST_ASSERT_NEQ(second_small, first_small,
                    "thread cache returned memory owned by another arena");
    TEST_ASSERT(arena_contains(second, second_small),
                "second arena should contain its small allocation");

    void *first_large = arena_alloc(first, 8192);
    TEST_ASSERT_PTR(first_large, "first large allocation returned NULL");
    TEST_ASSERT(arena_contains(first, first_large),
                "first arena should contain its large allocation");
    TEST_ASSERT(!arena_contains(second, first_large),
                "second arena must not contain another arena's large allocation");
    arena_free(first, first_large, 8192);

    arena_destroy(first);
    memset(second_small, 0x5A, 16);
    arena_free(second, second_small, 16);
    arena_destroy(second);
}

static void test_arena_multiple_destroy(void) {
    printf("Running: %s\n", __func__);

    struct arena *a = arena_create(0);
    TEST_ASSERT_PTR(a, "arena_create returned NULL");
    arena_destroy(a);

    a = arena_create(0);
    TEST_ASSERT_PTR(a, "arena_create 2 returned NULL");
    arena_destroy(a);

    a = arena_create(0);
    TEST_ASSERT_PTR(a, "arena_create 3 returned NULL");
    void *p = arena_alloc(a, 64);
    TEST_ASSERT_PTR(p, "alloc after multiple create returned NULL");
    arena_free(a, p, 64);
    arena_destroy(a);
}

static void test_arena_null_ops(void) {
    printf("Running: %s\n", __func__);

    TEST_ASSERT(arena_alloc(NULL, 64) == NULL, "arena_alloc(NULL) should return NULL");
    TEST_ASSERT(arena_alloc_aligned(NULL, 64, 64) == NULL,
                "arena_alloc_aligned(NULL) should return NULL");
    TEST_ASSERT(arena_realloc(NULL, NULL, 0, 64) == NULL, "arena_realloc(NULL) should return NULL");
    arena_free(NULL, NULL, 0);
    arena_free_aligned(NULL, NULL);
    arena_clear(NULL);
    arena_compact(NULL, ARENA_FREQ_WARM);
    TEST_ASSERT(arena_get_stats(NULL, NULL) == -1, "arena_get_stats(NULL) should return -1");
    TEST_ASSERT(arena_size(NULL) == 0, "arena_size(NULL) should return 0");
    TEST_ASSERT(arena_capacity(NULL) == 0, "arena_capacity(NULL) should return 0");
}

static void test_arena_mapping_shadow(void) {
#ifdef ARENA_TEST_ASAN
    struct arena *a = arena_create(0);
    TEST_ASSERT_PTR(a, "shadow test arena");
    a->config.enable_thread_cache = 0;
    void *p = arena_alloc(a, 24);
    TEST_ASSERT_PTR(p, "shadow test allocation");
    memset(p, 0x5a, 24);
    arena_free(a, p, 24);
    TEST_ASSERT(__asan_address_is_poisoned(p), "freed slab slot stays poisoned");
    arena_destroy(a);
    TEST_ASSERT(!__asan_address_is_poisoned(p), "unmapped storage has no stale poison");
#endif
}

static void *cache_exit_worker(void *context) {
    struct arena *a = context;
    const size_t sizes[] = {8, 16, 24, 32, 48, 64, 96, 128};
    void *pointers[ARENA_TCACHE_DEPTH];
    for (size_t sc = 0; sc < sizeof(sizes) / sizeof(sizes[0]); ++sc) {
        for (size_t i = 0; i < ARENA_TCACHE_DEPTH; ++i) {
            pointers[i] = arena_alloc(a, sizes[sc]);
            if (!pointers[i]) abort();
            memset(pointers[i], 0x5a, sizes[sc]);
        }
        for (size_t i = 0; i < ARENA_TCACHE_DEPTH; ++i)
            arena_free(a, pointers[i], sizes[sc]);
    }
    return NULL;
}

static void test_thread_exit_reclaims_cached_slots(void) {
    struct arena *a = arena_create(0);
    TEST_ASSERT_PTR(a, "thread-exit test arena");
    if (!a) return;
    for (unsigned cycle = 0; cycle < 8; ++cycle) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, cache_exit_worker, a) != 0) abort();
        if (pthread_join(thread, NULL) != 0) abort();
        size_t stats[ARENA_STAT_COUNT];
        TEST_ASSERT_EQ(arena_get_stats(a, stats), 0, "thread-exit stats");
        TEST_ASSERT_EQ(stats[ARENA_STAT_USED], 0, "thread exit must return cached allocations");
    }
    arena_destroy(a);
}

int main(void) {
    printf("=== Arena v4 Tests ===\n\n");

    test_thread_exit_reclaims_cached_slots();
    test_arena_tcache_alignment();
    test_arena_mapping_shadow();
    test_arena_create_destroy();
    test_arena_alloc_small();
    test_arena_alloc_256();
    test_arena_alloc_large();
    test_arena_alloc_very_large();
    test_arena_realloc();
    test_arena_stats();
    test_arena_clear();
    test_arena_clear_reclaims_allocation_classes();
    test_arena_stress();
    test_arena_zero_size();
    test_arena_alloc_aligned();
    test_arena_compact();
    test_arena_tcache_cycle();
    test_arena_tcache_node_reuse();
    test_arena_cache_and_system_ownership();
    test_arena_multiple_destroy();
    test_arena_null_ops();

    printf("\n=== Results ===\n");
    printf("Tests run: %d\n", tests_run);
    printf("Tests failed: %d\n", tests_failed);

    return tests_failed > 0 ? 1 : 0;
}
