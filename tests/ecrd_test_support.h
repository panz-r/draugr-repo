#ifndef DRAUGR_ECRD_TEST_SUPPORT_H
#define DRAUGR_ECRD_TEST_SUPPORT_H

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* Shared public-API helpers for small E-CRD fixtures.  Tests with collision,
 * allocation, or reference-model requirements keep their local helpers. */
typedef struct {
    uint64_t key;
    uint64_t value;
} ecrd_test_u64_entry_t;

static inline uint64_t ecrd_test_u64_hash(const void *key, size_t key_len,
                                          void *context) {
    (void)key_len;
    (void)context;
    uint64_t value;
    memcpy(&value, key, sizeof(value));
    return value;
}

static inline bool ecrd_test_u64_entry_equal(
    const void *key, size_t key_len, const void *entry, size_t entry_size,
    void *context) {
    (void)context;
    if (key_len != sizeof(uint64_t) ||
        entry_size != sizeof(ecrd_test_u64_entry_t))
        return false;
    uint64_t lookup;
    ecrd_test_u64_entry_t stored;
    memcpy(&lookup, key, sizeof(lookup));
    memcpy(&stored, entry, sizeof(stored));
    return lookup == stored.key;
}

#endif
