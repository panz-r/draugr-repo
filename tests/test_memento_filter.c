#define _POSIX_C_SOURCE 200809L
#include "draugr/memento_filter.h"
#include "test_macros.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <math.h>

static void test_displaced_owner_growth(void)
{
    TEST("displaced owner offsets after box growth and distinct insertion");
    memento_filter_t *f = memento_filter_create(1024, 8, 8);
    assert(f);
    /* Prefix 0 fills slots 0..200. Prefix 18 owns quotient 113 but its box
     * starts at 201, in a later metadata block than its logical owner. */
    for (uint64_t m = 0; m < 200; ++m)
        assert(memento_filter_insert(f, m) == MEMENTO_FILTER_OK);
    for (uint64_t m = 0; m < 5; ++m)
        assert(memento_filter_insert(f, (UINT64_C(18) << 8) | m) == MEMENTO_FILTER_OK);
    /* Prefix 630 has the same quotient and a different fingerprint. */
    assert(memento_filter_insert(f, UINT64_C(630) << 8) == MEMENTO_FILTER_OK);
    /* Quotient 138 follows the displaced owner. Its insertion must use the
     * updated run end, not an interior slot in prefix 18's grown box. */
    assert(memento_filter_insert(f, UINT64_C(2) << 8) == MEMENTO_FILTER_OK);
    for (uint64_t m = 0; m < 200; ++m)
        assert(memento_filter_point_query(f, m));
    for (uint64_t m = 0; m < 5; ++m)
        assert(memento_filter_point_query(f, (UINT64_C(18) << 8) | m));
    assert(memento_filter_point_query(f, UINT64_C(2) << 8));
    assert(memento_filter_point_query(f, UINT64_C(630) << 8));
    assert(f->count == 207);
    assert(memento_filter_validate(f));
    for (uint64_t m = 0; m < 5; ++m)
        assert(memento_filter_delete(f, (UINT64_C(18) << 8) | m) == MEMENTO_FILTER_OK);
    assert(memento_filter_delete(f, UINT64_C(2) << 8) == MEMENTO_FILTER_OK);
    assert(memento_filter_delete(f, UINT64_C(630) << 8) == MEMENTO_FILTER_OK);
    for (uint64_t m = 0; m < 200; ++m)
        assert(memento_filter_point_query(f, m));
    assert(f->count == 200);
    memento_filter_destroy(f);
    PASS();
}

static void test_create_destroy(void) {
    TEST("create/destroy");
    memento_filter_t *f = memento_filter_create(1024, 8, 8);
    assert(f != NULL);
    assert(f->num_slots == 1024);
    assert(f->fp_bits == 8);
    assert(f->memento_bits == 8);
    assert(f->count == 0);
    memento_filter_destroy(f);
    PASS();
}
static void test_create_default_params(void) {
    TEST("create default params");
    memento_filter_t *f = memento_filter_create(1024, 0, 0);
    assert(f != NULL);
    assert(f->fp_bits == MEMENTO_FILTER_DEFAULT_FINGERPRINT_BITS);
    assert(f->memento_bits == MEMENTO_FILTER_DEFAULT_MEMENTO_BITS);
    memento_filter_destroy(f);
    PASS();
}
static void test_reset(void) {
    TEST("reset");
    memento_filter_t *f = memento_filter_create(1024, 8, 8);
    memento_filter_insert(f, 0x1234567890ABCDEFULL);
    assert(f->count == 1);
    memento_filter_reset(f);
    assert(f->count == 0);
    assert(memento_filter_validate(f));
    memento_filter_destroy(f);
    PASS();
}
static void test_insert_point_one(void) {
    TEST("insert/point query one key");
    memento_filter_t *f = memento_filter_create(1024, 8, 8);
    assert(memento_filter_insert(f, 0x1234) == MEMENTO_FILTER_OK);
    assert(memento_filter_point_query(f, 0x1234) == true);
    assert(memento_filter_count(f) == 1);
    memento_filter_destroy(f);
    PASS();
}
static void test_insert_point_multiple(void) {
    TEST("insert/point query many keys");
    memento_filter_t *f = memento_filter_create(1024, 8, 8);
    uint64_t n = 500;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t key = i * 0x9E3779B97F4A7C15ULL;
        assert(memento_filter_insert(f, key) == MEMENTO_FILTER_OK);
    }
    assert(memento_filter_count(f) == n);
    assert(memento_filter_validate(f));
    for (uint64_t i = 0; i < n; i++) {
        uint64_t key = i * 0x9E3779B97F4A7C15ULL;
        assert(memento_filter_point_query(f, key) == true);
    }
    memento_filter_destroy(f);
    PASS();
}
static void test_point_nonexistent(void) {
    TEST("point query nonexistent key");
    memento_filter_t *f = memento_filter_create(1024, 8, 8);
    assert(memento_filter_point_query(f, 0xDEAD) == false);
    memento_filter_insert(f, 0x1234);
    assert(memento_filter_point_query(f, 0xDEAD) == false);
    assert(memento_filter_point_query(f, 0x1234) == true);
    memento_filter_destroy(f);
    PASS();
}
static void test_unoccupied_run_end(void) {
    TEST("a physical run end does not own the corresponding quotient");
    memento_filter_t *f = memento_filter_create(64, 2, 8);
    assert(f);
    assert(memento_filter_insert(f, 0) == MEMENTO_FILTER_OK);
    assert(memento_filter_insert(f, 1) == MEMENTO_FILTER_OK);

    /* Quotient zero's run ends at slot one. Prefix 261 hashes to the
     * unoccupied quotient one with the same fingerprint as prefix zero. */
    const uint64_t key = UINT64_C(261) << 8;
    assert(!memento_filter_point_query(f, key));
    assert(!memento_filter_range_query(f, key, key));
    assert(!memento_filter_range_query(f, key - 1, key));
    assert(!memento_filter_range_query(f, key, key + 256));
    assert(memento_filter_delete(f, key) == MEMENTO_FILTER_ERR_NOT_FOUND);
    assert(memento_filter_range_query(f, 0, 0));
    assert(memento_filter_range_query(f, 1, 1));
    memento_filter_destroy(f);
    PASS();
}

static void test_range_single_partition(void) {
    TEST("range query single partition");
    memento_filter_t *f = memento_filter_create(1024, 8, 8);
    uint64_t key1 = 0x12345600ULL;
    uint64_t key2 = 0x12345610ULL;
    assert(memento_filter_insert(f, key1) == MEMENTO_FILTER_OK);
    assert(memento_filter_insert(f, key2) == MEMENTO_FILTER_OK);
    assert(memento_filter_range_query(f, key1, key2) == true);
    assert(memento_filter_range_query(f, 0x12345605ULL, 0x12345605ULL) == false);
    memento_filter_destroy(f);
    PASS();
}
static void test_range_two_partitions(void) {
    TEST("range query two partitions");
    memento_filter_t *f = memento_filter_create(1024, 8, 8);
    uint64_t k1 = (0x12345ULL << 8) | 0xF0;
    uint64_t k2 = ((0x12345ULL + 1) << 8) | 0x0F;
    assert(memento_filter_insert(f, k1) == MEMENTO_FILTER_OK);
    assert(memento_filter_insert(f, k2) == MEMENTO_FILTER_OK);
    assert(memento_filter_range_query(f, k1, k2) == true);
    memento_filter_destroy(f);
    PASS();
}
static void test_range_empty_filter(void) {
    TEST("range query empty filter");
    memento_filter_t *f = memento_filter_create(1024, 8, 8);
    assert(memento_filter_range_query(f, 0, 100) == false);
    memento_filter_destroy(f);
    PASS();
}
static void test_keepsake_merging(void) {
    TEST("keepsake box merging (same prefix)");
    memento_filter_t *f = memento_filter_create(1024, 8, 8);
    uint64_t prefix = 0xAABBCCDDULL;
    uint64_t k1 = (prefix << 8) | 100;
    uint64_t k2 = (prefix << 8) | 200;
    assert(memento_filter_insert(f, k1) == MEMENTO_FILTER_OK);
    assert(memento_filter_insert(f, k2) == MEMENTO_FILTER_OK);
    assert(memento_filter_count(f) == 2);
    assert(memento_filter_point_query(f, k1) == true);
    assert(memento_filter_point_query(f, k2) == true);
    memento_filter_destroy(f);
    PASS();
}
static void test_insert_delete_one(void) {
    TEST("insert/delete one key");
    memento_filter_t *f = memento_filter_create(1024, 8, 8);
    memento_filter_insert(f, 0x1234567890ABCDEFULL);
    assert(memento_filter_count(f) == 1);
    assert(memento_filter_delete(f, 0x1234567890ABCDEFULL) == MEMENTO_FILTER_OK);
    assert(memento_filter_count(f) == 0);
    assert(memento_filter_point_query(f, 0x1234567890ABCDEFULL) == false);
    assert(memento_filter_validate(f));
    memento_filter_destroy(f);
    PASS();
}
static void test_insert_delete_all(void) {
    TEST("insert/delete all keys");
    memento_filter_t *f = memento_filter_create(1024, 8, 8);
    uint64_t n = 200;
    uint64_t keys[200];
    for (uint64_t i = 0; i < n; i++) {
        keys[i] = i * 0x9E3779B97F4A7C15ULL;
        memento_filter_insert(f, keys[i]);
    }
    assert(memento_filter_count(f) == n);
    for (uint64_t i = 0; i < n; i++)
        assert(memento_filter_delete(f, keys[i]) == MEMENTO_FILTER_OK);
    assert(memento_filter_count(f) == 0);
    for (uint64_t i = 0; i < n; i++)
        assert(memento_filter_point_query(f, keys[i]) == false);
    assert(memento_filter_validate(f));
    memento_filter_destroy(f);
    PASS();
}
static void test_delete_nonexistent(void) {
    TEST("delete nonexistent key");
    memento_filter_t *f = memento_filter_create(1024, 8, 8);
    assert(memento_filter_delete(f, 0xDEAD) == MEMENTO_FILTER_ERR_NOT_FOUND);
    memento_filter_destroy(f);
    PASS();
}
static void test_memory_bytes(void) {
    TEST("memory bytes");
    memento_filter_t *f = memento_filter_create(1024, 8, 8);
    size_t bytes = memento_filter_memory_bytes(f);
    assert(bytes > sizeof(memento_filter_t));
    memento_filter_destroy(f);
    PASS();
}
static void test_null_safety(void) {
    TEST("null safety");
    assert(memento_filter_insert(NULL, 0) == MEMENTO_FILTER_ERR_INVALID_PARAM);
    assert(memento_filter_point_query(NULL, 0) == false);
    assert(memento_filter_range_query(NULL, 0, 0) == false);
    assert(memento_filter_delete(NULL, 0) == MEMENTO_FILTER_ERR_NOT_FOUND);
    assert(memento_filter_reset(NULL) == MEMENTO_FILTER_ERR_INVALID_PARAM);
    assert(memento_filter_memory_bytes(NULL) == 0);
    PASS();
}
static void test_null_safety_extended(void) {
    TEST("null safety extended");
    assert(memento_filter_validate(NULL) == false);
    PASS();
}
static void test_stress(void) {
    TEST("stress insert/point/range/delete");
    memento_filter_t *f = memento_filter_create(4096, 8, 8);
    uint64_t n = 2000;
    uint64_t *keys = (uint64_t *)malloc(n * sizeof(uint64_t));
    assert(keys != NULL);
    for (uint64_t i = 0; i < n; i++) {
        keys[i] = i * 0x9E3779B97F4A7C15ULL;
        assert(memento_filter_insert(f, keys[i]) == MEMENTO_FILTER_OK);
    }
    for (uint64_t i = 0; i < n; i++)
        assert(memento_filter_point_query(f, keys[i]) == true);
    uint64_t mem_mask = (1ULL << 8) - 1;
    for (uint64_t i = 0; i < n; i += 50) {
        uint64_t k = keys[i];
        uint64_t prefix = k >> 8;
        uint64_t m = k & mem_mask;
        uint64_t lo = (prefix << 8) | (m > 5 ? m - 5 : 0);
        uint64_t hi = (prefix << 8) | (m + 5 <= mem_mask ? m + 5 : mem_mask);
        if (lo <= hi)
            assert(memento_filter_range_query(f, lo, hi) == true);
    }
    assert(memento_filter_validate(f));
    for (uint64_t i = 0; i < n; i++)
        assert(memento_filter_delete(f, keys[i]) == MEMENTO_FILTER_OK);
    assert(memento_filter_count(f) == 0);
    assert(memento_filter_validate(f));
    free(keys);
    memento_filter_destroy(f);
    PASS();
}
static void test_prefix_collision(void) {
    TEST("prefix collision (different prefixes, same q)");
    memento_filter_t *f = memento_filter_create(512, 8, 8);
    uint64_t n = 150;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t key = i * 0x9E3779B97F4A7C15ULL;
        assert(memento_filter_insert(f, key) == MEMENTO_FILTER_OK);
        assert(memento_filter_validate(f));
    }
    for (uint64_t i = 0; i < n; i++) {
        uint64_t key = i * 0x9E3779B97F4A7C15ULL;
        assert(memento_filter_point_query(f, key) == true);
    }
    assert(memento_filter_validate(f));
    memento_filter_destroy(f);
    PASS();
}
static void test_fpr_point_query(void) {
    TEST("FPR point query");
    memento_filter_t *f = memento_filter_create(10000, 8, 8);
    uint64_t n = 8000;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t key = (i + 1) * 0x9E3779B97F4A7C15ULL;
        assert(memento_filter_insert(f, key) == MEMENTO_FILTER_OK);
    }
    assert(memento_filter_validate(f));
    int fp = 0;
    int trials = 50000;
    for (int i = 0; i < trials; i++) {
        uint64_t key = (uint64_t)(i + 1000000) * 0x9E3779B97F4A7C15ULL;
        if (memento_filter_point_query(f, key)) fp++;
    }
    double fpr = (double)fp / trials;
    double expected = (double)n / (double)((1ULL << 8) * f->num_slots);
    assert(fpr <= expected * 5.0);
    assert(fpr < 0.15);
    memento_filter_destroy(f);
    PASS();
}
static void test_fpr_range_query(void) {
    TEST("FPR range query");
    memento_filter_t *f = memento_filter_create(10000, 8, 8);
    uint64_t n = 8000;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t key = (i + 1) * 0x9E3779B97F4A7C15ULL;
        assert(memento_filter_insert(f, key) == MEMENTO_FILTER_OK);
    }
    assert(memento_filter_validate(f));
    int fp = 0;
    int trials = 50000;
    for (int i = 0; i < trials; i++) {
        uint64_t key = (uint64_t)(i + 2000000) * 0x9E3779B97F4A7C15ULL;
        if (memento_filter_range_query(f, key, key + 10)) fp++;
    }
    double fpr = (double)fp / trials;
    assert(fpr < 0.20);
    memento_filter_destroy(f);
    PASS();
}
static void test_fill_to_capacity(void) {
    TEST("fill-to-capacity");
    memento_filter_t *f = memento_filter_create(4096, 8, 8);
    uint64_t inserted = 0;
    for (uint64_t i = 1; i < 100000; i++) {
        uint64_t key = i * 0x9E3779B97F4A7C15ULL;
        memento_filter_err_t e = memento_filter_insert(f, key);
        if (e == MEMENTO_FILTER_OK) inserted++;
        else if (e == MEMENTO_FILTER_ERR_FULL) break;
        else assert(0);
    }
    double lf = memento_filter_load_factor(f);
    assert(lf >= 0.30);
    assert(lf <= 1.0);
    assert(memento_filter_validate(f));
    memento_filter_destroy(f);
    PASS();
}
static void test_delete_reinsert_stress(void) {
    TEST("delete-reinsert stress");
    memento_filter_t *f = memento_filter_create(4096, 8, 8);
    uint64_t n = 500;
    uint64_t keys[500];
    for (uint64_t i = 0; i < n; i++) {
        keys[i] = (i + 1) * 0x9E3779B97F4A7C15ULL;
        assert(memento_filter_insert(f, keys[i]) == MEMENTO_FILTER_OK);
    }
    assert(memento_filter_validate(f));
    for (uint64_t i = n / 2; i < n; i++)
        assert(memento_filter_delete(f, keys[i]) == MEMENTO_FILTER_OK);
    assert(memento_filter_validate(f));
    for (uint64_t i = 0; i < n / 2; i++)
        assert(memento_filter_point_query(f, keys[i]) == true);
    for (uint64_t i = n / 2; i < n; i++) {
        keys[i] = ((uint64_t)i + 50000) * 0x9E3779B97F4A7C15ULL;
        assert(memento_filter_insert(f, keys[i]) == MEMENTO_FILTER_OK);
    }
    assert(memento_filter_validate(f));
    for (uint64_t i = 0; i < n; i++)
        assert(memento_filter_point_query(f, keys[i]) == true);
    memento_filter_destroy(f);
    PASS();
}
static void test_same_quotient_adversarial(void) {
    TEST("adversarial same-quotient");
    memento_filter_t *f = memento_filter_create(512, 8, 8);
    uint64_t prefix = 0x12345678ULL;
    uint64_t n = 200;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t key = (prefix << 8) | (i & 0xFF);
        memento_filter_err_t e = memento_filter_insert(f, key);
        if (e == MEMENTO_FILTER_ERR_FULL) break;
        assert(e == MEMENTO_FILTER_OK);
    }
    assert(memento_filter_validate(f));
    uint64_t inserted = memento_filter_count(f);
    for (uint64_t i = 0; i < inserted; i++) {
        uint64_t key = (prefix << 8) | (i & 0xFF);
        assert(memento_filter_point_query(f, key) == true);
    }
    memento_filter_destroy(f);
    PASS();
}
static void test_multi_memento_box(void) {
    TEST("adversarial multi-memento box");
    memento_filter_t *f = memento_filter_create(1024, 8, 8);
    uint64_t prefix = 0xDEADBEEFULL;
    uint64_t n = 20;
    uint64_t keys[20];
    for (uint64_t i = 0; i < n; i++) {
        keys[i] = (prefix << 8) | ((i * 13 + 7) & 0xFF);
        assert(memento_filter_insert(f, keys[i]) == MEMENTO_FILTER_OK);
    }
    assert(memento_filter_validate(f));
    assert(memento_filter_count(f) == n);
    for (uint64_t i = 0; i < n; i++)
        assert(memento_filter_point_query(f, keys[i]) == true);
    uint64_t lo = (prefix << 8) | 0;
    uint64_t hi = (prefix << 8) | 255;
    assert(memento_filter_range_query(f, lo, hi) == true);
    memento_filter_destroy(f);
    PASS();
}
static void test_block_boundary_stress(void) {
    TEST("block-boundary stress");
    memento_filter_t *f = memento_filter_create(1024, 8, 8);
    uint64_t n = 50;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t key = (uint64_t)i * 0x9E3779B97F4A7C15ULL;
        assert(memento_filter_insert(f, key) == MEMENTO_FILTER_OK);
    }
    assert(memento_filter_validate(f));
    for (uint64_t i = 0; i < n; i++) {
        uint64_t key = (uint64_t)i * 0x9E3779B97F4A7C15ULL;
        assert(memento_filter_point_query(f, key) == true);
    }
    memento_filter_destroy(f);
    PASS();
}
static void test_mixed_operations(void) {
    TEST("mixed operations");
    memento_filter_t *f = memento_filter_create(2048, 8, 8);
    uint64_t n = 300;
    uint64_t keys[300];
    for (uint64_t i = 0; i < n; i++) {
        keys[i] = (i + 1) * 0x9E3779B97F4A7C15ULL;
        assert(memento_filter_insert(f, keys[i]) == MEMENTO_FILTER_OK);
    }
    assert(memento_filter_validate(f));
    for (uint64_t i = 0; i < n; i += 10) {
        assert(memento_filter_point_query(f, keys[i]) == true);
        assert(memento_filter_range_query(f, keys[i], keys[i]) == true);
    }
    for (uint64_t i = 0; i < n; i += 3)
        assert(memento_filter_delete(f, keys[i]) == MEMENTO_FILTER_OK);
    assert(memento_filter_validate(f));
    for (uint64_t i = 0; i < n; i += 3) {
        keys[i] = ((uint64_t)i + 100000) * 0x9E3779B97F4A7C15ULL;
        assert(memento_filter_insert(f, keys[i]) == MEMENTO_FILTER_OK);
    }
    assert(memento_filter_validate(f));
    for (uint64_t i = 0; i < n; i += 5)
        assert(memento_filter_point_query(f, keys[i]) == true);
    memento_filter_destroy(f);
    PASS();
}
static void test_boundary_keys(void) {
    TEST("boundary keys");
    memento_filter_t *f = memento_filter_create(1024, 8, 8);
    assert(memento_filter_insert(f, 0x0ULL) == MEMENTO_FILTER_OK);
    assert(memento_filter_point_query(f, 0x0ULL) == true);
    assert(memento_filter_insert(f, ~0ULL) == MEMENTO_FILTER_OK);
    assert(memento_filter_point_query(f, ~0ULL) == true);
    assert(memento_filter_validate(f));
    assert(memento_filter_range_query(f, 0, 255) == true);
    memento_filter_destroy(f);
    PASS();
}
static void test_range_partition_boundary(void) {
    TEST("range across partition boundary");
    memento_filter_t *f = memento_filter_create(1024, 8, 8);
    uint64_t prefix_a = 0x12345000ULL;
    uint64_t prefix_b = 0x12345001ULL;
    uint64_t k1 = (prefix_a << 8) | 0xF0;
    uint64_t k2 = (prefix_b << 8) | 0x0F;
    assert(memento_filter_insert(f, k1) == MEMENTO_FILTER_OK);
    assert(memento_filter_insert(f, k2) == MEMENTO_FILTER_OK);
    assert(memento_filter_validate(f));
    assert(memento_filter_range_query(f, k1, k1) == true);
    assert(memento_filter_range_query(f, (prefix_a << 8) | 0xE0,
                                        (prefix_b << 8) | 0x1F) == true);
    memento_filter_destroy(f);
    PASS();
}
static void test_varying_parameters(void) {
    TEST("varying fp/memento bits");
    memento_filter_t *f4x4 = memento_filter_create(256, 4, 4);
    for (uint64_t i = 0; i < 50; i++)
        assert(memento_filter_insert(f4x4, i * 0x9E3779B97F4A7C15ULL) == MEMENTO_FILTER_OK);
    for (uint64_t i = 0; i < 50; i++)
        assert(memento_filter_point_query(f4x4, i * 0x9E3779B97F4A7C15ULL) == true);
    assert(memento_filter_validate(f4x4));
    memento_filter_destroy(f4x4);
    memento_filter_t *f12x4 = memento_filter_create(256, 12, 4);
    for (uint64_t i = 0; i < 50; i++)
        assert(memento_filter_insert(f12x4, i * 0x9E3779B97F4A7C15ULL) == MEMENTO_FILTER_OK);
    for (uint64_t i = 0; i < 50; i++)
        assert(memento_filter_point_query(f12x4, i * 0x9E3779B97F4A7C15ULL) == true);
    assert(memento_filter_validate(f12x4));
    memento_filter_destroy(f12x4);
    PASS();
}

static void test_case3_delete(void)
{
    TEST("case-3 keepsake box deletion");
    memento_filter_t *f = memento_filter_create(1024, 8, 8);

    /* Insert 5 keys with same prefix → creates case-3 box */
    uint64_t prefix = 0xBEEFULL;
    uint64_t n = 5;
    uint64_t keys[5];
    for (uint64_t i = 0; i < n; i++) {
        keys[i] = (prefix << 8) | ((i * 37 + 11) & 0xFF);
        assert(memento_filter_insert(f, keys[i]) == MEMENTO_FILTER_OK);
        assert(memento_filter_validate(f));
    }
    assert(memento_filter_count(f) == n);

    /* Verify all found */
    for (uint64_t i = 0; i < n; i++)
        assert(memento_filter_point_query(f, keys[i]) == true);

    /* Delete middle overflow memento (keys[2]), verify survivors */
    assert(memento_filter_delete(f, keys[2]) == MEMENTO_FILTER_OK);
    assert(memento_filter_validate(f));
    assert(memento_filter_count(f) == n - 1);
    assert(memento_filter_point_query(f, keys[2]) == false);
    for (uint64_t i = 0; i < n; i++) {
        if (i != 2)
            assert(memento_filter_point_query(f, keys[i]) == true);
    }

    /* Delete another overflow memento (keys[3]) */
    assert(memento_filter_delete(f, keys[3]) == MEMENTO_FILTER_OK);
    assert(memento_filter_validate(f));
    assert(memento_filter_count(f) == n - 2);
    for (uint64_t i = 0; i < n; i++) {
        if (i != 2 && i != 3)
            assert(memento_filter_point_query(f, keys[i]) == true);
    }

    memento_filter_destroy(f);
    PASS();
}

static void test_statistics(void)
{
    TEST("estimated FPR / bits per item");
    memento_filter_t *f = memento_filter_create(1024, 8, 8);
    double fpr = memento_filter_estimated_fpr(f);
    assert(fpr == 0.0);
    double bpk = memento_filter_bits_per_item(f);
    assert(bpk == 0.0);

    for (uint64_t i = 0; i < 200; i++)
        assert(memento_filter_insert(f, i * 0x9E3779B97F4A7C15ULL) == MEMENTO_FILTER_OK);
    fpr = memento_filter_estimated_fpr(f);
    assert(fpr > 0.0 && fpr <= 1.0);
    bpk = memento_filter_bits_per_item(f);
    assert(bpk > 0.0);
    memento_filter_destroy(f);
    PASS();
}

static void test_delete_every_box_position(void) {
    TEST("delete endpoints, interiors and box headers");
    const uint64_t prefixes[] = {0, 1, 0xBEEF, 0xDEADBEEF};
    for (size_t p = 0; p < sizeof(prefixes) / sizeof(prefixes[0]); ++p) {
        const uint64_t base = prefixes[p] << 8;
        for (unsigned count = 1; count <= 24; ++count) {
            for (unsigned removed = 0; removed < count; ++removed) {
                memento_filter_t *f = memento_filter_create(1024, 8, 8);
                assert(f);
                for (unsigned i = 0; i < count; ++i)
                    assert(memento_filter_insert(f, base + 2 * i) == MEMENTO_FILTER_OK);
                assert(memento_filter_insert(f, UINT64_C(0x1234567801)) == MEMENTO_FILTER_OK);
                assert(memento_filter_delete(f, base + 2 * removed) == MEMENTO_FILTER_OK);
                assert(memento_filter_count(f) == count);
                for (unsigned i = 0; i < count; ++i) {
                    assert(memento_filter_point_query(f, base + 2 * i) == (i != removed));
                    assert(memento_filter_range_query(f, base + 2 * i, base + 2 * i) == (i != removed));
                }
                assert(memento_filter_point_query(f, UINT64_C(0x1234567801)));
                assert(memento_filter_validate(f));
                for (unsigned i = 0; i < count; ++i)
                    if (i != removed) assert(memento_filter_delete(f, base + 2 * i) == MEMENTO_FILTER_OK);
                assert(memento_filter_count(f) == 1);
                assert(memento_filter_point_query(f, UINT64_C(0x1234567801)));
                memento_filter_destroy(f);
            }
        }
    }
    PASS();
}

static void test_full_preserves_encoding(void) {
    TEST("FULL preserves bytes and all prior records");
    const uint64_t prefixes[] = {0, 1, 0xDEADBEEF};
    for (size_t p = 0; p < sizeof(prefixes) / sizeof(prefixes[0]); ++p) {
        memento_filter_t *f = memento_filter_create(64, 8, 8);
        assert(f);
        size_t bytes = memento_filter_memory_bytes(f);
        void *before = malloc(bytes);
        assert(before);
        unsigned inserted = 0;
        for (unsigned i = 0; i < 256; ++i) {
            memcpy(before, f, bytes);
            memento_filter_err_t status = memento_filter_insert(f, (prefixes[p] << 8) | i);
            if (status == MEMENTO_FILTER_ERR_FULL) {
                assert(memcmp(before, f, bytes) == 0);
                break;
            }
            assert(status == MEMENTO_FILTER_OK);
            ++inserted;
            assert(memento_filter_count(f) == inserted);
            for (unsigned j = 0; j <= i; ++j)
                assert(memento_filter_point_query(f, (prefixes[p] << 8) | j));
            assert(memento_filter_validate(f));
        }
        assert(inserted > 0 && inserted < 64);
        free(before);
        memento_filter_destroy(f);
    }
    /* Prefix 16 starts at slot 61: a third record needs two slots, not one. */
    for (unsigned incoming = 0; incoming < 5; incoming += 2) {
        memento_filter_t *tight = memento_filter_create(64, 8, 8);
        assert(tight);
        assert(memento_filter_insert(tight, (16u << 8) | 1u) == MEMENTO_FILTER_OK);
        assert(memento_filter_insert(tight, (16u << 8) | 3u) == MEMENTO_FILTER_OK);
        size_t size = memento_filter_memory_bytes(tight);
        void *image = malloc(size);
        assert(image);
        memcpy(image, tight, size);
        assert(memento_filter_insert(tight, (16u << 8) | incoming) == MEMENTO_FILTER_ERR_FULL);
        assert(memcmp(image, tight, size) == 0);
        free(image);
        memento_filter_destroy(tight);
    }
    /* A full box must not replace its maximum before rejecting an insertion. */
    memento_filter_t *f = memento_filter_create(64, 8, 8);
    assert(f);
    for (unsigned i = 0; i < 63; ++i)
        assert(memento_filter_insert(f, i) == MEMENTO_FILTER_OK);
    size_t bytes = memento_filter_memory_bytes(f);
    void *before = malloc(bytes);
    assert(before);
    memcpy(before, f, bytes);
    assert(memento_filter_insert(f, 63) == MEMENTO_FILTER_ERR_FULL);
    assert(memcmp(before, f, bytes) == 0);
    for (unsigned i = 0; i < 63; ++i) assert(memento_filter_point_query(f, i));
    free(before);
    memento_filter_destroy(f);
    PASS();
}

static void test_large_box_endpoint_updates(void) {
    TEST("large box endpoint updates");
    for (unsigned reverse = 0; reverse < 2; ++reverse) {
        memento_filter_t *f = memento_filter_create(2048, 8, 12);
        assert(f);
        for (unsigned i = 0; i < 1000; ++i) {
            unsigned key = reverse ? 999 - i : i;
            assert(memento_filter_insert(f, key) == MEMENTO_FILTER_OK);
        }
        for (unsigned i = 0; i < 1000; ++i) {
            unsigned key = reverse ? i : 999 - i;
            assert(memento_filter_delete(f, key) == MEMENTO_FILTER_OK);
            assert(!memento_filter_point_query(f, key));
            assert(memento_filter_count(f) == 999 - i);
            if (i < 999) {
                assert(memento_filter_point_query(f, reverse ? i + 1 : 0));
                assert(memento_filter_point_query(f, reverse ? 999 : 998 - i));
            }
        }
        assert(memento_filter_validate(f));
        memento_filter_destroy(f);
    }
    PASS();
}

int main(void) {
    test_displaced_owner_growth();
    test_large_box_endpoint_updates();
    fprintf(stderr, "Memento Filter tests:\n");
    test_full_preserves_encoding();
    test_delete_every_box_position();
    test_create_destroy();
    test_create_default_params();
    test_reset();
    test_insert_point_one();
    test_insert_point_multiple();
    test_point_nonexistent();
    test_unoccupied_run_end();
    test_range_single_partition();
    test_range_two_partitions();
    test_range_empty_filter();
    test_keepsake_merging();
    test_insert_delete_one();
    test_insert_delete_all();
    test_delete_nonexistent();
    test_memory_bytes();
    test_null_safety();
    test_null_safety_extended();
    test_stress();
    test_prefix_collision();
    test_fpr_point_query();
    test_fpr_range_query();
    test_fill_to_capacity();
    test_delete_reinsert_stress();
    test_same_quotient_adversarial();
    test_multi_memento_box();
    test_block_boundary_stress();
    test_mixed_operations();
    test_boundary_keys();
    test_range_partition_boundary();
    test_varying_parameters();
    test_case3_delete();
    test_statistics();
    fprintf(stderr, "\n%d/%d tests passed\n", tests_passed, tests_total);
    return (tests_passed == tests_total) ? 0 : 1;
}
