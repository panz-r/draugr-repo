/**
 * test_vacuum_fuzz.c - Fuzz test with runtime invariant checking
 *
 * Performs 1M random operations (insert/delete/lookup) against a vacuum
 * filter. Periodically runs a full table scan counting non-zero fingerprints
 * and cross-checking against vf->count.
 *
 * Hard invariants verified during fuzz (every operation):
 *   1. Bookkeeping: vf->count == expected_count (+1 per insert, -1 per delete)
 *   2. Rollback: after VACUUM_ERR_FULL, vf->count unchanged
 *   3. No unexpected return codes
 *
 * Periodic invariant (every 200K ops):
 *   4. Full table scan: non-zero entries == vf->count (bit-packing correctness)
 *
 * Clean phase (after fuzz):
 *   5. Reset filter, insert 5000 items, verify ALL lookups succeed (no false
 *      negatives for items with no intervening deletes)
 *
 * Note: AMQ filters can have false-positive deletes — deleting key A may
 * remove key B's matching fingerprint. This is inherent to the structure,
 * so individual lookup results are only verified in the clean phase where
 * no deletes occur.
 */

#include "draugr/vacuum_filter.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

#define NUM_OPS      1000000
#define CAPACITY     8000
#define FP_BITS      10
#define BUCKET_SIZE  4
#define TABLE_SEED   0x9e3779b97f4a7c15ULL
#define SCAN_EVERY   200000
#define CLEAN_PHASE_ITEMS 5000

static uint64_t oracle_hash(uint64_t x) {
    return x * TABLE_SEED;
}

/* Count non-zero entries by walking all sets and bit-unpacking each entry. */
static size_t count_nonzero_entries(const vacuum_filter_t *vf) {
    const uint64_t *table = (const uint64_t *)(vf + 1);
    size_t count = 0;
    size_t entries_per_set = vf->entries_per_set;
    uint8_t fp_bits = vf->fingerprint_bits;

    for (size_t si = 0; si < vf->num_sets; si++) {
        const uint64_t *set = table + si * VACUUM_SET_WORDS;
        size_t entries_remaining = vf->num_entries - si * entries_per_set;
        size_t entries_in_set = entries_remaining < entries_per_set
                                ? entries_remaining : entries_per_set;

        for (size_t off = 0; off < entries_in_set; off++) {
            size_t bp = off * fp_bits;
            size_t wi = bp / 64;
            size_t bo = bp % 64;
            uint64_t val = set[wi] >> bo;
            if (wi + 1 < VACUUM_SET_WORDS && bo + fp_bits > 64)
                val |= set[wi + 1] << (64 - bo);
            uint32_t v = (uint32_t)(val & ((1ULL << fp_bits) - 1));
            if (v != 0) count++;
        }
    }
    return count;
}

static void dump_snapshot(const vacuum_filter_t *vf, const char *label) {
    fprintf(stderr, "\n=== TABLE SNAPSHOT: %s ===\n", label);
    fprintf(stderr, "num_entries=%u count=%u num_buckets=%u num_sets=%u\n",
            vf->num_entries, vf->count, vf->num_buckets, vf->num_sets);
    fprintf(stderr, "fp_bits=%d bucket_size=%d entries_per_set=%u\n",
            vf->fingerprint_bits, vf->bucket_size, vf->entries_per_set);
    for (int i = 0; i < VACUUM_NUM_AR; i++)
        fprintf(stderr, "  ar[%d]=%zu\n", i, vf->ar[i]);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    fprintf(stderr, "vacuum fuzz: %d ops, capacity=%d, fp_bits=%d\n",
            NUM_OPS, CAPACITY, FP_BITS);

    vacuum_filter_t *vf = vacuum_filter_create(CAPACITY, BUCKET_SIZE, FP_BITS, 200);
    assert(vf);

    size_t expected_count = 0;

    /* LCG PRNG (deterministic) */
    uint64_t rng = 0xDEADBEEFCAFE1234ULL;

    int inserts = 0, deletes = 0, lookups = 0;
    int insert_ok = 0, insert_full = 0;
    int delete_ok = 0, delete_notfound = 0;
    int scans_done = 0;

    for (int op = 0; op < NUM_OPS; op++) {
        rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
        int action = (int)(rng % 100);
        rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
        size_t key = (size_t)(rng % ((size_t)CAPACITY * 3));
        uint64_t hash = oracle_hash(key);

        if (action < 50) {
            /* Insert */
            inserts++;
            vacuum_err_t rc = vacuum_filter_insert(vf, hash);
            if (rc == VACUUM_OK) {
                insert_ok++;
                expected_count++;
            } else if (rc == VACUUM_ERR_FULL) {
                insert_full++;
                /* Rollback invariant: count must not change */
                assert(vf->count == expected_count);
            } else {
                fprintf(stderr, "FAIL: insert returned %d at op %d\n", rc, op);
                dump_snapshot(vf, "insert-error");
                return 1;
            }
        } else if (action < 75) {
            /* Delete */
            deletes++;
            vacuum_err_t rc = vacuum_filter_delete(vf, hash);
            if (rc == VACUUM_OK) {
                delete_ok++;
                if (expected_count == 0) {
                    fprintf(stderr, "FAIL: delete OK but expected_count=0 at op %d\n", op);
                    dump_snapshot(vf, "delete-underflow");
                    return 1;
                }
                expected_count--;
            } else if (rc == VACUUM_ERR_NOT_FOUND) {
                delete_notfound++;
            } else {
                fprintf(stderr, "FAIL: delete returned %d at op %d\n", rc, op);
                return 1;
            }
        } else {
            /* Lookup (exercise the path, no assertion on result) */
            lookups++;
            (void)vacuum_filter_lookup(vf, hash);
        }

        /* Bookkeeping invariant: expected_count == vf->count */
        if (expected_count != vf->count) {
            fprintf(stderr, "FAIL: count mismatch at op %d: expected=%zu vf->count=%u\n",
                    op, expected_count, vf->count);
            dump_snapshot(vf, "count-mismatch");
            return 1;
        }

        /* Periodic full table scan */
        if ((op + 1) % SCAN_EVERY == 0) {
            scans_done++;
            size_t nz = count_nonzero_entries(vf);
            if (nz != vf->count) {
                fprintf(stderr, "FAIL: scan #%d at op %d: nz=%zu != count=%u\n",
                        scans_done, op, nz, vf->count);
                dump_snapshot(vf, "scan-mismatch");
                return 1;
            }
            fprintf(stderr, "  scan #%d ok: %zu entries\n", scans_done, nz);
        }
    }

    /* Final scan */
    {
        size_t nz = count_nonzero_entries(vf);
        if (nz != vf->count) {
            fprintf(stderr, "FAIL: final scan: nz=%zu != count=%u\n", nz, vf->count);
            dump_snapshot(vf, "final-scan");
            return 1;
        }
    }

    /* ─── Clean phase: exact lookup verification ──────────────────────
     * Reset the filter and insert a batch of items with NO deletes.
     * In this controlled environment, every inserted item MUST be found
     * (no false negatives possible without deletes). */
    fprintf(stderr, "  clean phase: inserting %d items...\n", CLEAN_PHASE_ITEMS);
    vacuum_filter_reset(vf);
    assert(vf->count == 0);

    uint64_t *clean_hashes = (uint64_t *)malloc(CLEAN_PHASE_ITEMS * sizeof(uint64_t));
    assert(clean_hashes);
    size_t clean_inserted = 0;

    for (size_t i = 0; i < CLEAN_PHASE_ITEMS * 2 && clean_inserted < CLEAN_PHASE_ITEMS; i++) {
        uint64_t h = (uint64_t)i * 0x6C62272E07BB0142ULL + 0x62EA4ABD;
        vacuum_err_t rc = vacuum_filter_insert(vf, h);
        if (rc == VACUUM_OK) {
            clean_hashes[clean_inserted++] = h;
        }
    }
    assert(clean_inserted == CLEAN_PHASE_ITEMS);

    /* Verify ALL items are found */
    for (size_t i = 0; i < clean_inserted; i++) {
        if (!vacuum_filter_lookup(vf, clean_hashes[i])) {
            fprintf(stderr, "FAIL: clean phase false negative at index %zu\n", i);
            dump_snapshot(vf, "clean-false-negative");
            free(clean_hashes);
            return 1;
        }
    }

    /* Count invariant in clean phase */
    {
        size_t nz = count_nonzero_entries(vf);
        if (nz != vf->count) {
            fprintf(stderr, "FAIL: clean scan: nz=%zu != count=%u\n", nz, vf->count);
            dump_snapshot(vf, "clean-scan");
            free(clean_hashes);
            return 1;
        }
    }

    free(clean_hashes);

    fprintf(stderr, "vacuum fuzz PASS: %d ins(%d ok, %d full) %d del(%d ok, %d nf) "
            "%d lk, %d scans, clean %zu items\n",
            inserts, insert_ok, insert_full,
            deletes, delete_ok, delete_notfound,
            lookups, scans_done, clean_inserted);

    vacuum_filter_destroy(vf);
    return 0;
}
