/**
 * test_vacuum_boundary.c - Set-boundary bit packing & alternate index bounds
 *
 * Tests for:
 *   1. Entry readback: every inserted entry is findable via lookup
 *      (verifies bit-packing at set boundaries with fp_bits=10)
 *   2. AR/chunk boundaries: vacuum_alt_index always returns a value in
 *      [0, num_buckets) for all 4 AR sizes, with roundtrip symmetry
 *   3. Zero-fingerprint path: hash producing fp=0 (bumped to 1) works
 *      correctly through insert, lookup, delete
 *   4. Eviction rollback under high load: insert until full, verify every
 *      pre-existing item is still findable after a failed insert rolls back
 *   5. Set-boundary readback with multiple fp_bits values (10, 16, 7)
 */

#include "draugr/vacuum_filter.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

/* ─── Test 1: Entry readback with fp_bits=10 ─────────────────────── */

static void test_entry_readback(void) {
    fprintf(stderr, "  test_entry_readback...");
    const size_t capacity = 1300;
    const uint8_t fp_bits = 10;
    const uint8_t bucket_size = 4;

    vacuum_filter_t *vf = vacuum_filter_create(capacity, bucket_size, fp_bits, 200);
    assert(vf);

    /* fp_bits=10 → entries_per_set = 512/10 = 51. 510 bits used, 2 wasted.
     * This is the tricky boundary case for bit-packing. */
    assert(vf->entries_per_set == 51);

    /* Insert items up to ~90% capacity */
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

    /* Verify EVERY inserted hash is findable BEFORE any deletes */
    for (size_t i = 0; i < inserted; i++) {
        assert(vacuum_filter_lookup(vf, hashes[i]));
    }

    /* Delete even-indexed items, tracking successful deletes for count check */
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

/* ─── Test 2: AR/chunk boundary verification ─────────────────────── */

static void test_alt_index_bounds(void) {
    fprintf(stderr, "  test_alt_index_bounds...");
    const size_t capacity = 5000;
    vacuum_filter_t *vf = vacuum_filter_create(capacity, 4, 10, 200);
    assert(vf);

    size_t num_buckets = vf->num_buckets;
    size_t tested = 0;

    /* All buckets, sampled fingerprints */
    for (size_t b = 0; b < num_buckets; b++) {
        for (uint32_t fp = 1; fp < 1024; fp += 37) {
            size_t alt = vacuum_alt_index(vf, b, fp);
            assert(alt < num_buckets);

            /* Roundtrip: alt(alt(b, fp), fp) == b */
            size_t back = vacuum_alt_index(vf, alt, fp);
            assert(back == b);

            /* Both b and alt are in the same chunk for the relevant AR */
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

/* ─── Test 3: Zero-fingerprint path ─────────────────────────────── */

static void test_zero_fingerprint(void) {
    fprintf(stderr, "  test_zero_fingerprint...");
    vacuum_filter_t *vf = vacuum_filter_create(1000, 4, 10, 200);
    assert(vf);

    /* Find hashes whose low 10 bits are all zero — fingerprint bumped to 1.
     * Test each individually (insert→lookup→delete→verify) to avoid
     * false-positive deletes between items sharing fingerprint=1. */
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

/* ─── Test 4: Eviction rollback under high load ─────────────────── */

static void test_eviction_rollback(void) {
    fprintf(stderr, "  test_eviction_rollback...");
    vacuum_filter_t *vf = vacuum_filter_create(500, 4, 10, 200);
    assert(vf);

    /* Fill to ~95% capacity */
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

    /* Before attempting overflow, verify all items are present */
    for (size_t j = 0; j < inserted; j++) {
        assert(vacuum_filter_lookup(vf, hashes[j]));
    }

    /* Try to insert many more — most will fail with rollback.
     * After each failed insert, verify ALL items still present. */
    int rollback_count = 0;
    size_t rollback_verify_limit = inserted;
    for (size_t i = target; i < target + 5000 && inserted < vf->num_entries; i++) {
        uint64_t h = (uint64_t)i * 0x517CC1B727220A95ULL + 0xBEEF;
        vacuum_err_t rc = vacuum_filter_insert(vf, h);
        if (rc == VACUUM_OK) {
            hashes[inserted++] = h;
        } else if (rc == VACUUM_ERR_FULL) {
            rollback_count++;
            /* Integrity check: items from before overflow must still be present */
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

/* ─── Test 5: Set-boundary readback with multiple fp_bits ───────── */

static void test_set_boundary_readback(void) {
    fprintf(stderr, "  test_set_boundary_readback...");

    /* fp_bits=10 → 51 entries/set (510/512 bits, 2 bits wasted at end) */
    {
        vacuum_filter_t *vf = vacuum_filter_create(200, 4, 10, 200);
        assert(vf);
        assert(vf->entries_per_set == 51);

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

    /* fp_bits=16 → 32 entries/set (512/512 bits, exact fit) */
    {
        vacuum_filter_t *vf = vacuum_filter_create(200, 4, 16, 200);
        assert(vf);
        assert(vf->entries_per_set == 32);

        size_t inserted = 0;
        uint64_t hashes[200];
        for (size_t i = 0; i < 2000 && inserted < 180; i++) {
            uint64_t h = (uint64_t)i * 0x6C62272E07BB0142ULL + 0x3B7CEC2D;
            if (vacuum_filter_insert(vf, h) == VACUUM_OK)
                hashes[inserted++] = h;
        }
        assert(inserted == 180);
        for (size_t i = 0; i < inserted; i++)
            assert(vacuum_filter_lookup(vf, hashes[i]));
        vacuum_filter_destroy(vf);
    }

    /* fp_bits=7 → 73 entries/set (511/512 bits, 1 bit wasted) */
    {
        vacuum_filter_t *vf = vacuum_filter_create(200, 4, 7, 200);
        assert(vf);
        assert(vf->entries_per_set == 73);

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

    fprintf(stderr, " PASS (fp_bits 10, 16, 7)\n");
}

/* ─── Main ──────────────────────────────────────────────────────── */

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    fprintf(stderr, "vacuum boundary tests\n");

    test_entry_readback();
    test_alt_index_bounds();
    test_zero_fingerprint();
    test_eviction_rollback();
    test_set_boundary_readback();

    fprintf(stderr, "vacuum boundary PASS\n");
    return 0;
}
