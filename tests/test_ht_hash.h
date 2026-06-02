#ifndef TEST_HT_HASH_H
#define TEST_HT_HASH_H

#include <stdint.h>
#include <stddef.h>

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
