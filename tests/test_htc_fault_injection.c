/**
 * test_fault_injection.c — Fault injection tests for htc and ht
 *
 * Battery coverage:
 *   M4: htc_epoch_retire_custom_oom  (retire node malloc fail → caller retains owner)
 *   A1: htc_grow_bitmap_oom          (calloc fail during grow → clean recovery)
 *   A2: ht_bare_repack_oom           (calloc fail during resize → table unchanged)
 *   A3: htc_arena_alloc_block_oom    (calloc fail for arena block → ERR_OOM)
 *   R3: htc_grow_bitmap_null_regression (subsumed by A1 — no crash on grow OOM)
 *
 * Uses --wrap to intercept malloc/calloc/realloc/free via property_utils.
 */

#include "property_utils.h"
#include "draugr/htc.h"
#include "draugr/htc_kv.h"
#include "draugr/htc_internal.h"

/* ─── Helpers ────────────────────────────────────────────────────── */

static uint64_t hash_seq(int i) {
    return (uint64_t)i * 0x9e3779b97f4a7c15ULL;
}

/* ─── M4: retirement metadata OOM ──────────────────────────────────
 * The retired object remains caller-owned when the retire node cannot
 * be allocated. KV no longer uses custom retirement: its stripe lock
 * protects group ownership and removes entries synchronously. */

static void test_retire_callback(void *ctx) { (void)ctx; }

static void test_m4_retire_custom_oom(void) {
    printf("  M4: htc_epoch_retire_custom OOM ownership ... ");
    alloc_mock_reset();
    htc_table_t *table = htc_create(NULL);
    assert(table);
    int *object = malloc(sizeof(*object));
    assert(object);
    *object = 42;
    int next_alloc = alloc_mock_get_count() + 1;
    alloc_mock_set_alloc_num_to_fail(next_alloc);
    assert(!htc_epoch_retire_custom(table->epoch, test_retire_callback,
                                    object));
    alloc_mock_reset();
    assert(*object == 42);
    free(object);
    htc_destroy(table);
    printf("PASS\n");
}

/* ─── A1: htc_grow bitmap OOM ─────────────────────────────────────
 * Force allocation failure during htc_grow by failing the Nth alloc.
 * Verify the table remains usable after the failed grow.
 * Also covers R3 (no segfault on bitmap OOM).                    */

static void test_a1_grow_bitmap_oom(void) {
    printf("  A1: htc_grow bitmap OOM (covers R3) ... ");
    int handled = 0;

    for (int fail_at = 1; fail_at < 500 && handled < 5; fail_at++) {
        alloc_mock_reset();
        htc_config_t cfg = {.initial_buckets = 4, .max_load_factor = 0.5};
        htc_table_t *t = htc_create(&cfg);
        if (!t) continue;

        alloc_mock_set_alloc_num_to_fail(fail_at);

        /* Insert enough to trigger grow */
        htc_error_t last_err = HTC_OK;
        for (int i = 0; i < 20; i++) {
            last_err = htc_insert(t, hash_seq(i), (uint64_t)i);
            if (last_err != HTC_OK) break;
        }

        if (last_err == HTC_OK) {
            /* This fail_at wasn't hit during these inserts */
            alloc_mock_reset();
            htc_destroy(t);
            continue;
        }

        /* An insert failed — verify table still usable */
        alloc_mock_reset();

        htc_error_t r = htc_insert(t, hash_seq(999), 999);
        assert(r == HTC_OK);

        uint64_t val = 0;
        assert(htc_find(t, hash_seq(999), &val) == HTC_OK);
        assert(val == 999);

        htc_destroy(t);
        handled++;
    }

    assert(handled > 0);
    printf("PASS (%d OOM points handled)\n", handled);
}

/* ─── A2: ht_bare_repack OOM ──────────────────────────────────────
 * Force calloc failure during ht_bare_repack.
 * Verify function returns false and table invariants hold.       */

static void test_a2_bare_repack_oom(void) {
    printf("  A2: ht_bare_repack OOM ... ");

    for (int fail_at = 1; fail_at < 200; fail_at++) {
        alloc_mock_reset();
        ht_config_t cfg = {.initial_capacity = 8, .max_load_factor = 0.75};
        ht_bare_t *t = ht_bare_create(&cfg, NULL);
        if (!t) continue;

        /* Insert some entries */
        for (int i = 0; i < 6; i++)
            ht_bare_insert(t, hash_seq(i), (uint32_t)i);

        alloc_mock_set_alloc_num_to_fail(fail_at);

        bool ok = test_ht_bare_repack_capacity(t, 64);
        alloc_mock_reset();

        if (ok) {
            /* Repack succeeded — this fail_at wasn't reached. */
            ht_bare_destroy(t);
            continue;
        }

        /* Repack failed — verify table still works. */
        /* Original entries should still be findable */
        for (int i = 0; i < 6; i++) {
            uint32_t val = 0;
            assert(ht_bare_find(t, hash_seq(i), &val));
            assert(val == (uint32_t)i);
        }

        /* Should still accept inserts */
        assert(ht_bare_insert(t, hash_seq(100), 100));

        ht_bare_destroy(t);
        printf("PASS (fail_at=%d)\n", fail_at);
        return;
    }
    printf("FAIL (could not trigger repack OOM)\n");
    assert(0);
}

/* ─── A3: htc_arena_alloc_block OOM ────────────────────────────────
 * Force calloc failure for a new arena block.
 * Verify htc_insert returns HTC_ERR_OOM and table still works.   */

static void test_a3_arena_block_oom(void) {
    printf("  A3: htc_arena_alloc_block_oom ... ");
    int handled = 0;

    for (int fail_at = 1; fail_at < 500 && handled < 5; fail_at++) {
        alloc_mock_reset();
        htc_config_t cfg = {.initial_buckets = 256, .max_load_factor = 0.75};
        htc_table_t *t = htc_create(&cfg);
        if (!t) continue;

        alloc_mock_set_alloc_num_to_fail(fail_at);

        /* Insert — may fail at any internal allocation */
        htc_error_t r = htc_insert(t, hash_seq(1), 1);

        if (r == HTC_OK) {
            alloc_mock_reset();
            htc_destroy(t);
            continue;
        }

        /* Insert failed — reset and verify recovery */
        alloc_mock_reset();

        /* Table should accept operations after OOM clears */
        r = htc_insert(t, hash_seq(1), 1);
        assert(r == HTC_OK);

        uint64_t val = 0;
        assert(htc_find(t, hash_seq(1), &val) == HTC_OK);
        assert(val == 1);

        htc_destroy(t);
        handled++;
    }

    assert(handled > 0);
    printf("PASS (%d OOM points handled)\n", handled);
}

/* ─── Main ───────────────────────────────────────────────────────── */

static void test_arena_directory_oom(void) {
    alloc_mock_reset();
    alloc_mock_begin_accounting();
    htc_arena_t arena = {0};
    for (uint32_t i = 0; i < HTC_ARENA_BLOCK_SIZE; ++i)
        assert(htc_arena_alloc(&arena, i, i, i) == i);
    htc_record_t *first = htc_arena_ptr(&arena, 0);
    size_t before = alloc_mock_get_live_bytes();

    /* The second block needs a record block, a root and a leaf. */
    for (int step = 1; step <= 3; ++step) {
        alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + step);
        assert(htc_arena_alloc(&arena, 7, 8, 9) == UINT32_MAX);
        assert(atomic_load(&arena.count) == HTC_ARENA_BLOCK_SIZE);
        assert(arena.block_count == 1 && !atomic_load(&arena.root));
        assert(htc_arena_ptr(&arena, 0) == first);
        assert(!htc_arena_ptr(&arena, HTC_ARENA_BLOCK_SIZE));
        assert(alloc_mock_get_live_bytes() == before);
    }
    alloc_mock_set_alloc_num_to_fail(-1);
    assert(htc_arena_alloc(&arena, 7, 8, 9) == HTC_ARENA_BLOCK_SIZE);
    htc_arena_destroy(&arena);
    alloc_mock_end_accounting();
    alloc_mock_reset();
}

int run_htc_fault_injection_tests(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("fault injection tests:\n");

    test_m4_retire_custom_oom();
    test_a1_grow_bitmap_oom();
    test_a2_bare_repack_oom();
    test_a3_arena_block_oom();
    test_arena_directory_oom();

    printf("fault injection PASS\n");
    return 0;
}
