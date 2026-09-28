#define _POSIX_C_SOURCE 200809L
#include "draugr/ht_cache_internal.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    bool collide;
} benchmark_context_t;

static bool parse_unsigned(const char *text, uintmax_t limit, uintmax_t *value) {
    if (*text < '0' || *text > '9') return false;
    char *end;
    errno = 0;
    uintmax_t n = strtoumax(text, &end, 10);
    if (errno || *end || n > limit) return false;
    *value = n;
    return true;
}

static uint64_t now(clockid_t clock) {
    struct timespec value;
    if (clock_gettime(clock, &value) != 0) abort();
    return (uint64_t)value.tv_sec * UINT64_C(1000000000) + (uint64_t)value.tv_nsec;
}
static uint64_t hash_key(const void *key, size_t length, void *context) {
    (void)length;
    if (((const benchmark_context_t *)context)->collide) return 2;
    return *(const uint64_t *)key;
}
static bool equal_key(const void *key, size_t length, const void *entry,
                      size_t size, void *context) {
    (void)length; (void)size; (void)context;
    return *(const uint64_t *)key == *(const uint64_t *)entry;
}

#if defined(DRAUGR_HT_EXTENDED_BENCH) || defined(DRAUGR_HT_WORK_COUNTERS)
static uint64_t hover_hash(const void *key, size_t length, void *context) {
    (void)length; (void)context;
    uint64_t x = *(const uint64_t *)key;
    x = (x ^ (x >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    x = (x ^ (x >> 27)) * UINT64_C(0x94d049bb133111eb);
    return x ^ (x >> 31);
}

/* Separate extended CSV: mode, operations, capacity, load, seed, stash,
 * CPU ns, wall ns, digest; instrumented builds append named work counters.
 * Existing normal/collision/sparse output remains exactly seven columns. */
static int extended_workload(const char *mode, size_t operations,
                             size_t capacity, double load, uint64_t seed,
                             size_t stash) {
    bool high = strcmp(mode, "hover-table") == 0;
    bool drain = strcmp(mode, "spill-drain") == 0;
    bool grow = strcmp(mode, "spill-grow") == 0;
    ht_config_t cfg = {.initial_capacity = capacity, .max_load_factor = load,
        .min_load_factor = 0, .max_probe_dist = stash};
    ht_table_t *table = high ? ht_create(&cfg, hover_hash, NULL, NULL) : NULL;
    if (high && !table) return 1;
    ht_bare_t *bare = high ? &table->bare : ht_bare_create(&cfg, NULL);
    if (!bare) return 1;
    size_t count = drain || grow ? operations : (size_t)(load * capacity);
    if (count > SIZE_MAX / sizeof(uint64_t)) {
        if (high) ht_destroy(table); else ht_bare_destroy(bare);
        return 1;
    }
    uint64_t *keys = malloc(count * sizeof(*keys));
    if (!keys) { if (high) ht_destroy(table); else ht_bare_destroy(bare); return 1; }
    /* Keep the original traces below 2^24. The odd multiplier maps the
     * upper 40 seed bits bijectively into the low 40 bits of the start
     * and separates seeds that would otherwise start one key apart. */
    uint64_t serial = (seed << 40) + (seed >> 24) * UINT64_C(0x9e3779b97f4a7c15);
    int result = 1;
    for (size_t i = 0; i < count; ++i) {
        keys[i] = ++serial;
        if (grow) continue; /* Prepare inputs outside the timed growth. */
        if (high) {
            if (ht_insert(table, &keys[i], sizeof(keys[i]), &keys[i],
                sizeof(keys[i])) != HT_INSERT_OK) goto done;
        } else if (!ht_bare_insert(bare, drain ? 0 : hover_hash(&keys[i], 8, NULL),
                                   drain ? 7 : (uint32_t)i)) goto done;
    }
#ifdef DRAUGR_HT_WORK_COUNTERS
    ht_work_reset();
#endif
    uint64_t digest = 0;
    uint64_t wall = now(CLOCK_MONOTONIC), cpu = now(CLOCK_PROCESS_CPUTIME_ID);
    for (size_t op = 0; op < operations; ++op) {
        if (grow) {
            if (!ht_bare_insert(bare, keys[op] & 1, (uint32_t)op)) goto done;
            digest ^= keys[op];
            continue;
        }
        if (drain) {
            if (!ht_bare_remove_val(bare, 0, 7)) goto done;
            continue;
        }
        size_t i = op % count;
        if (high) {
            const uint64_t *value = ht_find(table, &keys[i], sizeof(keys[i]), NULL);
            if (!value || *value != keys[i] ||
                ht_remove(table, &keys[i], sizeof(keys[i])) != 1) goto done;
            keys[i] = ++serial;
            if (ht_insert(table, &keys[i], sizeof(keys[i]), &keys[i],
                sizeof(keys[i])) != HT_INSERT_OK) goto done;
        } else {
            uint64_t hash = hover_hash(&keys[i], 8, NULL);
            uint32_t value;
            if (!ht_bare_find(bare, hash, &value) || value != i ||
                !ht_bare_remove_val(bare, hash, (uint32_t)i)) goto done;
            keys[i] = ++serial;
            if (!ht_bare_insert(bare, hover_hash(&keys[i], 8, NULL),
                (uint32_t)i)) goto done;
        }
        digest ^= keys[i];
    }
    cpu = now(CLOCK_PROCESS_CPUTIME_ID) - cpu;
    wall = now(CLOCK_MONOTONIC) - wall;
#ifdef DRAUGR_HT_WORK_COUNTERS
    ht_work_counters_t w = ht_work_read();
#endif
    if (bare->size != (drain ? 0 : count) || bare->capacity != capacity) goto done;
    if (grow) {
        /* A packed-lane walk verifies every record in linear time, without
         * timing validation or doing quadratic reserved-hash lookups. */
        for (size_t i = 0; i < count; ++i)
            if (bare_spill_vals(bare)[i] != i ||
                hpd_hash(bare_spill_hash_pd(bare)[i]) != (keys[i] & 1))
                goto done;
        if (ht_bare_check_invariants(bare)) goto done;
    }
    for (size_t i = 0; !drain && !grow && i < count; ++i) {
        if (high) {
            const uint64_t *value = ht_find(table, &keys[i], sizeof(keys[i]), NULL);
            if (!value || *value != keys[i]) goto done;
        } else {
            uint32_t value;
            if (!ht_bare_find(bare, hover_hash(&keys[i], 8, NULL), &value) ||
                value != i) goto done;
        }
    }
    printf("%s,%zu,%zu,%.4f,%" PRIu64 ",%zu,%" PRIu64 ",%" PRIu64 ",%" PRIu64,
        mode, operations, capacity, load, seed, stash, cpu, wall, digest);
#ifdef DRAUGR_HT_WORK_COUNTERS
#define PRINT_WORK(field) printf("," #field "=%" PRIu64, w.field)
    PRINT_WORK(probes); PRINT_WORK(zombie_prefix); PRINT_WORK(zombie_process);
    PRINT_WORK(zombie_lookahead); PRINT_WORK(zombie_writes);
    PRINT_WORK(primitive_probes); PRINT_WORK(rebuild_visits);
    PRINT_WORK(rebuild_stash_probes);
    PRINT_WORK(clear_directory_slots);
    PRINT_WORK(spill_moves); PRINT_WORK(spill_copies);
    PRINT_WORK(metadata_visits); PRINT_WORK(metadata_moves); PRINT_WORK(zombie_steps);
    PRINT_WORK(metadata_initializations); PRINT_WORK(iterator_main_visits);
#undef PRINT_WORK
#endif
    putchar('\n');
    result = 0;
done:
    free(keys);
    if (high) ht_destroy(table); else ht_bare_destroy(bare);
    return result;
}
#endif

/* Measure fixed-capacity churn with mandatory interval maintenance. The
 * sparse modes keep 32 bare entries in a large directory; sparse-collision
 * maps them to one hash. Timing includes lookup and replacement. */
int main(int argc, char **argv) {
    uintmax_t ops = 1000000, cap = 64;
    if ((argc > 1 && !parse_unsigned(argv[1], SIZE_MAX, &ops)) ||
        (argc > 2 && !parse_unsigned(argv[2], SIZE_MAX, &cap))) return 2;
    size_t operations = (size_t)ops, capacity = (size_t)cap;
    const char *mode = argc > 3 ? argv[3] : "normal";
#if defined(DRAUGR_HT_EXTENDED_BENCH) || defined(DRAUGR_HT_WORK_COUNTERS)
    if (strcmp(mode, "hover-bare") == 0 || strcmp(mode, "hover-table") == 0 ||
        strcmp(mode, "spill-drain") == 0 || strcmp(mode, "spill-grow") == 0) {
        double load = .97;
        if (argc > 4) {
            char *end;
            errno = 0;
            load = strtod(argv[4], &end);
            if (errno || end == argv[4] || *end) return 2;
        }
        uintmax_t seed = 1, stash = 0;
        if (argc > 7 ||
            (argc > 5 && !parse_unsigned(argv[5], UINT64_MAX, &seed)) ||
            (argc > 6 && !parse_unsigned(argv[6], SIZE_MAX, &stash)) ||
            !(load >= .50 && load <= .97) ||
            capacity < 4 || capacity > 1048576 || (capacity & (capacity - 1)) ||
            operations == 0 || operations > UINT32_MAX) return 2;
        return extended_workload(mode, operations, capacity, load, seed, stash);
    }
#endif
    bool sparse_collision = strcmp(mode, "sparse-collision") == 0;
    bool sparse = sparse_collision || strcmp(mode, "sparse") == 0;
    if (argc > 4 || (!sparse && strcmp(mode, "normal") != 0 &&
                     strcmp(mode, "collision") != 0) ||
        capacity < 4 || capacity > 1048576 || operations == 0)
        return 2;
    if (sparse) {
        ht_config_t bare_config = {.initial_capacity = capacity,
            .max_load_factor = .97, .min_load_factor = 0};
        ht_bare_t *bare = ht_bare_create(&bare_config, NULL);
        if (!bare) return 1;
        size_t live = capacity < 64 ? capacity / 2 : 32;
        for (size_t i = 0; i < live; ++i)
            if (!ht_bare_insert(bare, sparse_collision ? 2 : 2 + 61 * i,
                                (uint32_t)i)) {
                ht_bare_destroy(bare); return 1;
            }
        uint64_t digest = UINT64_C(1469598103934665603);
        uint64_t wall = now(CLOCK_MONOTONIC), cpu = now(CLOCK_PROCESS_CPUTIME_ID);
        for (size_t i = 0; i < operations; ++i) {
            uint32_t value = (uint32_t)(i % live), found = UINT32_MAX;
            uint64_t hash = sparse_collision ? 2 : 2 + 61 * value;
            if (!ht_bare_find(bare, hash, &found) ||
                (sparse_collision ? found >= live : found != value) ||
                !ht_bare_remove_val(bare, hash, value) ||
                !ht_bare_insert(bare, hash, value)) {
                ht_bare_destroy(bare); return 1;
            }
            digest = (digest ^ hash ^ found ^ value) * UINT64_C(1099511628211);
        }
        cpu = now(CLOCK_PROCESS_CPUTIME_ID) - cpu;
        wall = now(CLOCK_MONOTONIC) - wall;
        printf("%zu,%zu,%" PRIu64 ",%" PRIu64 ",0,%" PRIu64 ",%zu\n",
               operations, capacity, cpu, wall, digest,
               ht_bare_resident_bytes(bare));
        ht_bare_destroy(bare);
        return 0;
    }
    benchmark_context_t context = {
        .collide = strcmp(mode, "collision") == 0};
    ht_cache_config_t config = {.capacity = capacity, .entry_size = sizeof(uint64_t),
        .hash_fn = hash_key, .eq_fn = equal_key, .user_ctx = &context};
    ht_cache_t *cache = ht_cache_create(&config);
    if (!cache) return 1;
    uint64_t digest = UINT64_C(1469598103934665603), misses = 0;
    uint64_t wall = now(CLOCK_MONOTONIC), cpu = now(CLOCK_PROCESS_CPUTIME_ID);
    for (size_t i = 0; i < operations; ++i) {
        uint64_t key = i % 10 == 0 ? capacity + i / 10 : i % (capacity / 2);
        uint64_t *entry = ht_cache_get(cache, &key, sizeof(key));
        bool hit = entry != NULL;
        if (!entry) {
            ++misses;
            entry = ht_cache_put(cache, &key, sizeof(key));
        }
        if (!entry || *entry != key) { ht_cache_destroy(cache); return 1; }
        digest = (digest ^ key ^ (uint64_t)hit) * UINT64_C(1099511628211);
    }
    cpu = now(CLOCK_PROCESS_CPUTIME_ID) - cpu;
    wall = now(CLOCK_MONOTONIC) - wall;
    printf("%zu,%zu,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%zu\n",
           operations, capacity, cpu, wall, misses, digest,
           ht_bare_resident_bytes(cache->bare));
    ht_cache_destroy(cache);
    return 0;
}
