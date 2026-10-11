/**
 * test_filters.c - Combined AMQ filter tests (bloom, vacuum, vacuum_boundary)
 */
#include "draugr/bloom_filter.h"
#include "draugr/vacuum_filter.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

/* ─── Bloom filter test ──────────────────────────────────────── */

static void test_bloom(void) {
    bloom_filter_t *bf = bloom_filter_create(1000, 0.01);
    assert(bf);

    const char *keys[] = {"hello", "world", "bloom", "filter", "test"};
    for (int i = 0; i < 5; i++)
        bloom_filter_insert(bf, keys[i], strlen(keys[i]));

    for (int i = 0; i < 5; i++)
        assert(bloom_filter_lookup(bf, keys[i], strlen(keys[i])));

    /* Test FPR on non-inserted keys */
    const char *nope = "nonexistent";
    int fp = 0;
    for (int i = 0; i < 10000; i++) {
        char tmp[32];
        snprintf(tmp, sizeof(tmp), "%s%d", nope, i);
        if (bloom_filter_lookup(bf, tmp, strlen(tmp)))
            fp++;
        bloom_filter_insert(bf, tmp, strlen(tmp));
    }
    printf("  FPR: %d/10000 = %.2f%%\n", fp, fp / 100.0);

    /* Test reset */
    bloom_filter_reset(bf);
    assert(!bloom_filter_lookup(bf, "hello", 5));

    bloom_filter_destroy(bf);

    /* Test raw creation */
    bf = bloom_filter_create_raw(64000, 7);
    assert(bf);
    bloom_filter_destroy(bf);

    printf("  bloom: PASS\n");
}

/* ─── Vacuum filter test ─────────────────────────────────────── */

static void test_vacuum(void) {
    vacuum_filter_t *vf = vacuum_filter_create(5000, 4, 10, 200);
    assert(vf);
    for (int i = 0; i < 2000; i++)
        assert(vacuum_filter_insert(vf, (uint64_t)i * 0x9e3779b97f4a7c15ULL) == VACUUM_OK);
    for (int i = 0; i < 2000; i++)
        assert(vacuum_filter_lookup(vf, (uint64_t)i * 0x9e3779b97f4a7c15ULL));
    int fp = 0;
    for (int i = 2000; i < 50000; i++)
        if (vacuum_filter_lookup(vf, (uint64_t)i * 0x9e3779b97f4a7c15ULL))
            fp++;
    printf("  FPR: %d/48000 = %.4f%%\n", fp, fp / 480.0);
    for (int i = 0; i < 2000; i += 2)
        vacuum_filter_delete(vf, (uint64_t)i * 0x9e3779b97f4a7c15ULL);
    for (int i = 1; i < 2000; i += 2)
        assert(vacuum_filter_lookup(vf, (uint64_t)i * 0x9e3779b97f4a7c15ULL));
    assert(vacuum_filter_reset(vf) == VACUUM_OK);
    assert(vf->count == 0);
    for (int i = 0; i < 2000; ++i)
        assert(!vacuum_filter_lookup(vf, (uint64_t)i * 0x9e3779b97f4a7c15ULL));
    printf("  vacuum: PASS\n");
    vacuum_filter_destroy(vf);
}

/* ─── Vacuum boundary tests ──────────────────────────────────── */

static void test_entry_readback(void) {
    fprintf(stderr, "  test_entry_readback...");
    const size_t capacity = 1300;
    const uint8_t fp_bits = 10;
    const uint8_t bucket_size = 4;

    vacuum_filter_t *vf = vacuum_filter_create(capacity, bucket_size, fp_bits, 200);
    assert(vf);

    assert(vf->entries_per_set == 51);

    size_t max_insert = (size_t)(vf->num_entries * 0.90);
    uint64_t *hashes = (uint64_t *)malloc(max_insert * sizeof(uint64_t));
    assert(hashes);

    size_t inserted = 0;
    for (size_t i = 0; i < max_insert * 2 && inserted < max_insert; i++) {
        uint64_t h = (uint64_t)i * 0x9e3779b97f4a7c15ULL + 0x12345678ABCDEF00ULL;
        vacuum_err_t rc = vacuum_filter_insert(vf, h);
        if (rc == VACUUM_OK) {
            hashes[inserted++] = h;
        }
    }
    assert(inserted > 0);
    assert(vf->count == inserted);

    for (size_t i = 0; i < inserted; i++) {
        assert(vacuum_filter_lookup(vf, hashes[i]));
    }

    size_t deleted = 0;
    for (size_t i = 0; i < inserted; i += 2) {
        vacuum_err_t rc = vacuum_filter_delete(vf, hashes[i]);
        if (rc == VACUUM_OK) deleted++;
    }
    assert(vf->count == inserted - deleted);

    free(hashes);
    vacuum_filter_destroy(vf);
    fprintf(stderr, " PASS (inserted %zu, deleted %zu)\n", inserted, deleted);
}

static void test_alt_index_bounds(void) {
    fprintf(stderr, "  test_alt_index_bounds...");
    const size_t capacity = 5000;
    vacuum_filter_t *vf = vacuum_filter_create(capacity, 4, 10, 200);
    assert(vf);

    size_t num_buckets = vf->num_buckets;
    size_t tested = 0;

    for (size_t b = 0; b < num_buckets; b++) {
        for (uint32_t fp = 1; fp < 1024; fp += 37) {
            size_t alt = vacuum_alt_index(vf, b, fp);
            assert(alt < num_buckets);

            size_t back = vacuum_alt_index(vf, alt, fp);
            assert(back == b);

            size_t l = vf->ar[fp % VACUUM_NUM_AR];
            assert(l >= 2);
            size_t chunk_b = (b / l) * l;
            size_t chunk_alt = (alt / l) * l;
            assert(chunk_b == chunk_alt);

            tested++;
        }
    }

    fprintf(stderr, " PASS (%zu pairs)\n", tested);
    vacuum_filter_destroy(vf);
}

static void test_zero_fingerprint(void) {
    fprintf(stderr, "  test_zero_fingerprint...");
    vacuum_filter_t *vf = vacuum_filter_create(1000, 4, 10, 200);
    assert(vf);

    #define MAX_ZERO_FP 50
    int zero_fp_count = 0;

    for (uint64_t h = 1; h < 100000 && zero_fp_count < MAX_ZERO_FP; h++) {
        if ((h & 0x3FF) == 0) {
            assert(vacuum_fingerprint(h, 10) == 1);

            vacuum_err_t rc = vacuum_filter_insert(vf, h);
            assert(rc == VACUUM_OK);

            assert(vacuum_filter_lookup(vf, h));

            rc = vacuum_filter_delete(vf, h);
            assert(rc == VACUUM_OK);

            assert(!vacuum_filter_lookup(vf, h));

            zero_fp_count++;
        }
    }
    assert(vf->count == 0);

    vacuum_filter_destroy(vf);
    fprintf(stderr, " PASS (%d zero-fp hashes)\n", zero_fp_count);
    #undef MAX_ZERO_FP
}

static void test_eviction_rollback(void) {
    fprintf(stderr, "  test_eviction_rollback...");
    vacuum_filter_t *vf = vacuum_filter_create(500, 4, 10, 200);
    assert(vf);

    size_t target = (size_t)(vf->num_entries * 0.95);
    uint64_t *hashes = (uint64_t *)malloc(vf->num_entries * sizeof(uint64_t));
    assert(hashes);

    size_t inserted = 0;
    for (size_t i = 0; inserted < target; i++) {
        uint64_t h = (uint64_t)i * 0x517CC1B727220A95ULL + 0xBEEF;
        vacuum_err_t rc = vacuum_filter_insert(vf, h);
        if (rc == VACUUM_OK) {
            hashes[inserted++] = h;
        }
    }

    fprintf(stderr, " (inserted %zu/%u)...", inserted, vf->num_entries);

    for (size_t j = 0; j < inserted; j++) {
        assert(vacuum_filter_lookup(vf, hashes[j]));
    }

    int rollback_count = 0;
    size_t rollback_verify_limit = inserted;
    for (size_t i = target; i < target + 5000 && inserted < vf->num_entries; i++) {
        uint64_t h = (uint64_t)i * 0x517CC1B727220A95ULL + 0xBEEF;
        vacuum_err_t rc = vacuum_filter_insert(vf, h);
        if (rc == VACUUM_OK) {
            hashes[inserted++] = h;
        } else if (rc == VACUUM_ERR_FULL) {
            rollback_count++;
            for (size_t j = 0; j < rollback_verify_limit; j++) {
                if (!vacuum_filter_lookup(vf, hashes[j])) {
                    fprintf(stderr, "\nFAIL: item %zu lost after rollback %d\n",
                            j, rollback_count);
                    assert(0);
                }
            }
        }
    }

    fprintf(stderr, " PASS (%d rollbacks)\n", rollback_count);
    free(hashes);
    vacuum_filter_destroy(vf);
}

static void test_set_boundary_readback_for(uint8_t fp_bits) {
    vacuum_filter_t *vf = vacuum_filter_create(200, 4, fp_bits, 200);
    assert(vf);
    assert(vf->entries_per_set == 512 / fp_bits);

    size_t inserted = 0;
    uint64_t hashes[200];
    for (size_t i = 0; i < 2000 && inserted < 180; i++) {
        uint64_t h = (uint64_t)i * 0x6C62272E07BB0142ULL + 0x3B7CEC2D;
        if (vacuum_filter_insert(vf, h) == VACUUM_OK)
            hashes[inserted++] = h;
    }
    for (size_t i = 0; i < inserted; i++)
        assert(vacuum_filter_lookup(vf, hashes[i]));
    vacuum_filter_destroy(vf);
}

static void test_set_boundary_readback(void) {
    fprintf(stderr, "  test_set_boundary_readback...");
    test_set_boundary_readback_for(10);
    test_set_boundary_readback_for(16);
    test_set_boundary_readback_for(7);
    fprintf(stderr, " PASS (fp_bits 10, 16, 7)\n");
}

/* ─── Main ───────────────────────────────────────────────────── */

int run_vacuum_tests(void) {
    setvbuf(stdout, NULL, _IONBF, 0);

    printf("\n=== Vacuum filter ===\n");
    test_vacuum();

    printf("\n=== Vacuum boundary tests ===\n");
    fprintf(stderr, "vacuum boundary tests\n");
    test_entry_readback();
    test_alt_index_bounds();
    test_zero_fingerprint();
    test_eviction_rollback();
    test_set_boundary_readback();
    fprintf(stderr, "vacuum boundary PASS\n");

    printf("\nfilters PASS\n");
    return 0;
}

int run_filter_tests(void) {
    test_bloom();
    return run_vacuum_tests();
}
