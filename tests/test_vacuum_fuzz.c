/**
 * test_vacuum_fuzz.c - Fuzz test with runtime invariant checking
 *
 * Performs a configurable number of random operations (insert/delete/lookup) against a vacuum
 * filter. Periodically runs a full table scan counting non-zero fingerprints
 * and cross-checking against vf->count.
 *
 * Hard invariants verified during fuzz (every operation):
 *   1. Bookkeeping: vf->count == expected_count (+1 per insert, -1 per delete)
 *   2. Rollback: after VACUUM_ERR_FULL, vf->count unchanged
 *   3. No unexpected return codes
 *
 * Periodic invariant (every 60,000 operations):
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

/* ─── Default configuration (overridden by CLI args) ─────────────── */
#define DEFAULT_NUM_OPS      300000
#define DEFAULT_CAPACITY     8000
#define DEFAULT_FP_BITS      10
#define DEFAULT_BUCKET_SIZE  4
#define DEFAULT_TABLE_SEED   0x9e3779b97f4a7c15ULL
#define DEFAULT_SCAN_EVERY   60000
#define DEFAULT_CLEAN_ITEMS  5000

static int   num_ops     = DEFAULT_NUM_OPS;
static int   capacity    = DEFAULT_CAPACITY;
static int   fp_bits     = DEFAULT_FP_BITS;
static int   bucket_size = DEFAULT_BUCKET_SIZE;
static uint64_t table_seed = DEFAULT_TABLE_SEED;
static int   scan_every  = DEFAULT_SCAN_EVERY;
static int   clean_items = DEFAULT_CLEAN_ITEMS;

static uint64_t oracle_hash(uint64_t x) {
    return x * table_seed;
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

int main(int argc, char **argv) {
    /* ─── CLI: seed, num_ops, capacity, fp_bits, bucket_size ────────
     * Usage: test_vacuum_fuzz [seed] [num_ops] [capacity] [fp_bits] [bucket_size]
     * CTest fast tier:  seed=42  ops=10000   cap=8000
     * CTest large tier: seed=0   ops=100000  cap=8000
     */
    if (argc > 2) num_ops     = atoi(argv[2]);
    if (argc > 3) capacity    = atoi(argv[3]);
    if (argc > 4) fp_bits     = atoi(argv[4]);
    if (argc > 5) bucket_size = atoi(argv[5]);

    /* The LCG accepts zero as a deterministic seed. */
    uint64_t rng = 0xDEADBEEFCAFE1234ULL;
    if (argc > 1) rng = (uint64_t)strtoul(argv[1], NULL, 10);

    setvbuf(stdout, NULL, _IONBF, 0);
    fprintf(stderr, "vacuum fuzz: %d ops, capacity=%d, fp_bits=%d\n",
            num_ops, capacity, fp_bits);

    vacuum_filter_t *vf = vacuum_filter_create(capacity, bucket_size, fp_bits, 200);
    assert(vf);

    size_t expected_count = 0;

    int inserts = 0, deletes = 0, lookups = 0;
    int insert_ok = 0, insert_full = 0;
    int delete_ok = 0, delete_notfound = 0;
    int scans_done = 0;

    for (int op = 0; op < num_ops; op++) {
        rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
        int action = (int)(rng % 100);
        rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
        size_t key = (size_t)(rng % ((size_t)capacity * 3));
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
        if ((op + 1) % scan_every == 0) {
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
    fprintf(stderr, "  clean phase: inserting %d items...\n", clean_items);
    vacuum_filter_reset(vf);
    assert(vf->count == 0);

    uint64_t *clean_hashes = (uint64_t *)malloc(clean_items * sizeof(uint64_t));
    assert(clean_hashes);
    size_t clean_inserted = 0;

    for (size_t i = 0; i < (size_t)clean_items * 2 && clean_inserted < (size_t)clean_items; i++) {
        uint64_t h = (uint64_t)i * 0x6C62272E07BB0142ULL + 0x62EA4ABD;
        vacuum_err_t rc = vacuum_filter_insert(vf, h);
        if (rc == VACUUM_OK) {
            clean_hashes[clean_inserted++] = h;
        }
    }
    assert(clean_inserted == (size_t)clean_items);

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
