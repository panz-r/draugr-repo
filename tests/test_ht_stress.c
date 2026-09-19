/**
 * test_stress.c - Heavy stress tests for the hash table
 */

#include "draugr/ht.h"
#include "test_ht_hash.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

#define INV_CHECK(t, op) do { \
    const char *_inv_err = ht_check_invariants(t); \
    if (_inv_err) { \
        printf("  INVARIANT BROKEN at op %d: %s\n", (op), _inv_err); \
        return 1; \
    } \
} while (0)

/* ---------- Parameterized stress runner ---------- */

typedef struct {
    ht_hash_fn   hash_fn;
    int          initial_capacity;
    int          N;             /* key range */
    int          total_ops;
    int          seed;
    int          pct_insert;
    int          pct_find;      /* remainder is delete */
    int          inv_interval;  /* INV_CHECK every N ops, 0 = only at end */
    int          compact_interval; /* 0 = no compact, else compact every N ops */
    bool         check_stats;   /* verify ht_stats matches tracked count */
    bool         pre_populate;  /* pre-insert all N keys before stress loop */
} stress_cfg_t;

static int run_stress(const stress_cfg_t *cfg, const char *label) {
    printf("Stress: %s...\n", label);
    ht_config_t htcfg = { .initial_capacity = (size_t)cfg->initial_capacity,
                          .max_load_factor = 0.75 };
    ht_table_t *t = ht_create(&htcfg, cfg->hash_fn, NULL, NULL);
    int *present = calloc(cfg->N, sizeof(int));
    int present_count = 0;
    int *vals = calloc(cfg->N, sizeof(int));
    srand(cfg->seed);

    if (cfg->pre_populate) {
        for (int i = 0; i < cfg->N; i++) {
            vals[i] = i;
            ht_upsert(t, &i, sizeof(int), &vals[i], sizeof(int));
            present[i] = 1;
            present_count++;
        }
    }

    for (int op = 0; op < cfg->total_ops; op++) {
        int k = rand() % cfg->N;
        int action = rand() % 100;
        if (action < cfg->pct_insert) {
            vals[k] = k + op;
            ht_upsert(t, &k, sizeof(int), &vals[k], sizeof(int));
            if (!present[k]) { present[k] = 1; present_count++; }
        } else if (action < cfg->pct_insert + cfg->pct_find) {
            const int *v = ht_find(t, &k, sizeof(int), NULL);
            if (present[k] && (v == NULL || *v != vals[k])) {
                printf("  FAIL op %d: find key %d\n", op, k);
                free(present); free(vals); ht_destroy(t); return 1;
            }
        } else {
            if (present[k]) {
                ht_remove(t, &k, sizeof(int));
                present[k] = 0;
                present_count--;
            }
        }
        if (cfg->inv_interval > 0 && op % cfg->inv_interval == cfg->inv_interval - 1) {
            INV_CHECK(t, op);
        }
        if (cfg->compact_interval > 0 && op % cfg->compact_interval == cfg->compact_interval - 1) {
            ht_repack(t, 1.0);
        }
        if (cfg->check_stats && op % 5000 == 4999) {
            ht_stats_t st;
            ht_stats(t, &st);
            if (st.size != (size_t)present_count) {
                printf("  FAIL op %d: stats.size=%zu != tracked=%d\n",
                       op, st.size, present_count);
                free(present); free(vals); ht_destroy(t); return 1;
            }
        }
    }

    /* Verify all present entries */
    int verify = 0;
    for (int i = 0; i < cfg->N; i++) {
        const int *v = ht_find(t, &i, sizeof(int), NULL);
        if (present[i]) {
            if (v == NULL || *v != vals[i]) {
                printf("  FAIL: key %d missing or wrong value\n", i);
                free(present); free(vals); ht_destroy(t); return 1;
            }
            verify++;
        } else {
            assert(v == NULL);
        }
    }

    ht_stats_t st;
    ht_stats(t, &st);
    printf("  size=%zu cap=%zu tombs=%zu load=%.2f\n",
           st.size, st.capacity, st.tombstone_cnt, st.load_factor);

    free(present);
    free(vals);
    ht_destroy(t);
    printf("  PASS\n");
    return 0;
}

/* ---------- Non-parameterizable: binary keys ---------- */

static int stress_random(void) {
    printf("Stress: 100k random ops with binary keys...\n");
    ht_table_t *t = ht_create(NULL, fnv1a_hash, NULL, NULL);
    const int N = 5000;
    typedef struct {
        uint8_t *data;
        size_t len;
        int val;
    } key_info_t;
    key_info_t *keys = calloc(N, sizeof(key_info_t));
    srand(1337);
    for (int i = 0; i < N; i++) {
        keys[i].len = (rand() % 32) + 4;
        keys[i].data = malloc(keys[i].len);
        for (size_t j = 0; j < keys[i].len; j++) keys[i].data[j] = rand() % 256;
        keys[i].val = i;
    }

    for (int i = 0; i < 100000; i++) {
        int k = rand() % N;
        int op = rand() % 100;
        if (op < 45) {
            ht_upsert(t, keys[k].data, keys[k].len, &keys[k].val, sizeof(int));
            const int *v = ht_find(t, keys[k].data, keys[k].len, NULL);
            if (v == NULL || *v != keys[k].val) {
                printf("  FAIL op %d: insert key %d\n", i, k);
                return 1;
            }
        } else if (op < 85) {
            ht_find(t, keys[k].data, keys[k].len, NULL);
        } else {
            ht_remove(t, keys[k].data, keys[k].len);
        }

        if (i % 5000 == 4999) INV_CHECK(t, i);
    }

    ht_stats_t stats;
    ht_stats(t, &stats);
    printf("  size=%zu cap=%zu tombs=%zu load=%.2f\n",
           stats.size, stats.capacity, stats.tombstone_cnt, stats.load_factor);

    for (int i = 0; i < N; i++) free(keys[i].data);
    free(keys);
    ht_destroy(t);
    printf("  PASS\n");
    return 0;
}

/* ---------- Non-parameterizable: ht_inc API ---------- */

static int stress_inc(void) {
    printf("Stress: 80k ops with ht_inc under heavy load...\n");
    ht_config_t cfg = { .initial_capacity = 64, .max_load_factor = 0.75 };
    ht_table_t *t = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    const int N = 1000;
    int64_t *expected = calloc(N, sizeof(int64_t));
    int *present = calloc(N, sizeof(int));
    srand(4004);

    for (int op = 0; op < 80000; op++) {
        int k = rand() % N;
        int action = rand() % 100;

        if (action < 40) {
            /* ht_inc — creates or increments */
            int64_t delta = (rand() % 201) - 100;  /* -100 to +100 */
            int64_t result = ht_inc(t, &k, sizeof(int), delta, NULL);
            if (!present[k]) {
                expected[k] = delta;
                present[k] = 1;
            } else {
                expected[k] += delta;
            }
            if (result != expected[k]) {
                printf("  FAIL op %d: ht_inc key %d expected %ld got %ld\n",
                       op, k, (long)expected[k], (long)result);
                free(expected); free(present); ht_destroy(t); return 1;
            }
        } else if (action < 75) {
            /* find */
            const int64_t *v = ht_find(t, &k, sizeof(int), NULL);
            if (present[k]) {
                if (v == NULL || *v != expected[k]) {
                    printf("  FAIL op %d: find key %d\n", op, k);
                    free(expected); free(present); ht_destroy(t); return 1;
                }
            }
        } else {
            /* remove */
            if (present[k]) {
                ht_remove(t, &k, sizeof(int));
                present[k] = 0;
                expected[k] = 0;
            }
        }

        if (op % 5000 == 4999) INV_CHECK(t, op);
    }

    /* Verify all present */
    for (int i = 0; i < N; i++) {
        const int64_t *v = ht_find(t, &i, sizeof(int), NULL);
        if (present[i]) {
            if (v == NULL || *v != expected[i]) {
                printf("  FAIL: key %d expected %ld\n", i, (long)expected[i]);
                free(expected); free(present); ht_destroy(t); return 1;
            }
        }
    }

    ht_stats_t st;
    ht_stats(t, &st);
    printf("  size=%zu cap=%zu\n", st.size, st.capacity);

    free(expected);
    free(present);
    ht_destroy(t);
    printf("  PASS\n");
    return 0;
}

/* ---------- Non-parameterizable: _with_hash API ---------- */

static int stress_mixed_api(void) {
    printf("Stress: 30k ops mixing API variants (_with_hash)...\n");
    ht_config_t cfg = { .initial_capacity = 64, .max_load_factor = 0.75 };
    ht_table_t *t = ht_create(&cfg, fnv1a_hash, NULL, NULL);
    const int N = 500;
    int *present = calloc(N, sizeof(int));
    int vals[500];
    int use_spill[500]; /* track which keys are forced to spill */
    memset(use_spill, 0, sizeof(use_spill));
    srand(3333);

    for (int op = 0; op < 30000; op++) {
        int k = rand() % N;
        int action = rand() % 100;

        if (action < 35) {
            /* Insert — half via normal API, half forced to spill via hash=0 */
            vals[k] = k + op;
            if (rand() % 2 == 0) {
                ht_upsert(t, &k, sizeof(int), &vals[k], sizeof(int));
                use_spill[k] = 0;
            } else {
                ht_upsert_with_hash(t, 0, &k, sizeof(int), &vals[k], sizeof(int));
                use_spill[k] = 1;
            }
            present[k] = 1;
        } else if (action < 60) {
            /* Find — use matching API variant */
            const int *v;
            if (use_spill[k]) {
                v = ht_find_with_hash(t, 0, &k, sizeof(int), NULL);
            } else {
                v = ht_find(t, &k, sizeof(int), NULL);
            }
            if (present[k]) {
                if (v == NULL || *v != vals[k]) {
                    printf("  FAIL op %d: find key %d (spill=%d)\n", op, k, use_spill[k]);
                    free(present); ht_destroy(t); return 1;
                }
            }
        } else if (action < 80) {
            /* Find via normal API — only non-spill entries reachable this way */
            if (present[k] && !use_spill[k]) {
                const int *v = ht_find(t, &k, sizeof(int), NULL);
                if (v == NULL || *v != vals[k]) {
                    printf("  FAIL op %d: normal find key %d\n", op, k);
                    free(present); ht_destroy(t); return 1;
                }
            }
        } else {
            /* Remove — use matching API variant */
            if (present[k]) {
                if (use_spill[k]) {
                    ht_remove_with_hash(t, 0, &k, sizeof(int));
                } else {
                    ht_remove(t, &k, sizeof(int));
                }
                present[k] = 0;
            }
        }
    }

    /* Verify all present entries at end */
    for (int i = 0; i < N; i++) {
        const int *v;
        if (use_spill[i]) {
            v = ht_find_with_hash(t, 0, &i, sizeof(int), NULL);
        } else {
            v = ht_find(t, &i, sizeof(int), NULL);
        }
        if (present[i]) {
            if (v == NULL || *v != vals[i]) {
                printf("  FAIL: key %d missing at end (spill=%d)\n", i, use_spill[i]);
                free(present); ht_destroy(t); return 1;
            }
        } else {
            assert(v == NULL);
        }
    }

    ht_stats_t st;
    ht_stats(t, &st);
    printf("  size=%zu cap=%zu\n", st.size, st.capacity);

    free(present);
    ht_destroy(t);
    printf("  PASS\n");
    return 0;
}

/* ---------- Main ---------- */

int main(void) {
    printf("=== Stress Tests ===\n\n");

    /* Parameterized stress tests */
    stress_cfg_t configs[] = {
        /* hash_fn       cap    N    ops    seed   ins find inv   cmpt stats pre  */
        {fnv1a_hash,      64, 2000, 100000, 5555, 45, 40, 5000,    0, false, false},
        {fixed_hash,      64, 2000, 100000, 2001, 50, 30, 5000,    0, false, false},
        {zero_hash,       64,  500,  50000, 3003, 50, 30, 5000,    0, false, false},
        {fnv1a_hash,      64, 2000,  50000, 5555, 45, 35, 5000,    0,  true, false},
        {fixed_hash,      32,  200,  30000, 6666, 40, 20, 5000, 5000, false, false},
        {fixed_hash,      32,  500,  50000, 1111, 30,  0, 5000,    0,  true, false},
        {zero_hash,       64,  500,  20000, 2222, 50, 20, 5000,    0, false, false},
        {fnv1a_hash,      64,  500,  40000, 4444, 60, 20, 5000,    0, false,  true},
        {fnv1a_hash,      32,  300,  20000, 5556, 45, 35, 1000, 1000, false, false},
    };
    const char *labels[] = {
        "100k random ops (fnv1a)",
        "100k ops with all-colliding keys (fixed_hash)",
        "50k ops with all-spill-lane keys (zero_hash)",
        "50k ops with stats verification",
        "30k delete-heavy ops with compact",
        "50k ops with 70% delete rate (fixed_hash)",
        "20k ops targeting spill lane exclusively (zero_hash)",
        "40k ops with 60% updates (reinsert same key)",
        "20k ops with compact every 1000 ops",
    };
    int n = sizeof(configs) / sizeof(configs[0]);
    for (int i = 0; i < n; i++) {
        if (run_stress(&configs[i], labels[i])) return 1;
    }

    /* Non-parameterizable tests (different APIs) */
    if (stress_random()) return 1;     /* binary keys */
    if (stress_inc()) return 1;        /* ht_inc API */
    if (stress_mixed_api()) return 1;  /* _with_hash API */

    printf("\nAll stress tests passed!\n");
    return 0;
}
