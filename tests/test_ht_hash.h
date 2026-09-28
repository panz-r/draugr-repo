#ifndef TEST_HT_HASH_H
#define TEST_HT_HASH_H

#include <stdint.h>
#include <stddef.h>
#include "draugr/ht.h"
#include <stdio.h>
#include <stdlib.h>

/* Non-NULL includes validation-unavailable: never claim validity on OOM. */
static inline void test_ht_require_valid(const char *error, const char *label) {
    if (error) {
        fprintf(stderr, "INVARIANT CHECK FAILED at %s: %s\n", label, error);
        abort();
    }
}

/* Translate legacy capacity-oriented test setup into the public occupancy
 * API. Production callers should choose an occupancy directly. */
static inline bool test_ht_repack_capacity(ht_table_t *table,
                                           size_t capacity) {
    if (!table) return ht_repack(NULL, 1.0);
    if (capacity < 4) capacity = 4;
    ht_stats_t stats;
    ht_stats(table, &stats);
    double target = stats.size == 0
        ? 1.0 : (double)stats.size / (double)capacity;
    return ht_repack(table, target);
}

static inline uint64_t fnv1a_hash(const void *key, size_t len, void *ctx) {
    (void)ctx;
    const uint8_t *p = key;
    uint64_t h = 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 0x100000001b3ULL;
    }
    return h;
}

#define simple_hash fnv1a_hash

static inline uint64_t fixed_hash(const void *key, size_t len, void *ctx) {
    (void)key; (void)len; (void)ctx;
    return 42;
}

static inline uint64_t hash_one(const void *key, size_t len, void *ctx) {
    (void)key; (void)len; (void)ctx;
    return 1;
}
#define one_hash hash_one

static inline uint64_t hash_zero(const void *key, size_t len, void *ctx) {
    (void)key; (void)len; (void)ctx;
    return 0;
}

static inline uint64_t zero_hash(const void *key, size_t len, void *ctx) {
    (void)key; (void)len; (void)ctx;
    return 0;
}

/* Hash that returns 0 for keys starting with 'z', fnv1a otherwise */
static inline uint64_t selective_zero_hash(const void *key, size_t len, void *ctx) {
    const char *k = (const char *)key;
    if (len > 0 && k[0] == 'z') return 0;
    return fnv1a_hash(key, len, ctx);
}

#endif
