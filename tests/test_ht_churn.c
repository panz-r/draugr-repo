#include "ht_churn_fixture.h"
#include "draugr/ht_cache_internal.h"
#include <stdio.h>

static uint64_t entry_hash(const void *key, size_t length, void *context) {
    (void)length; (void)context;
    return *(const uint64_t *)key;
}
static bool entry_equal(const void *key, size_t length, const void *entry,
                        size_t size, void *context) {
    (void)length; (void)size; (void)context;
    return *(const uint64_t *)key == *(const uint64_t *)entry;
}

static void sustained_churn(void) {
    ht_cache_config_t config = {.capacity = 64, .entry_size = sizeof(uint64_t),
        .hash_fn = entry_hash, .eq_fn = entry_equal};
    ht_cache_t *cache = ht_cache_create(&config);
    assert(cache);
    uint64_t reference[64];
    size_t count = 0;
    for (uint64_t i = 0; i < 100000; ++i) {
        uint64_t key = i % 10 == 0 ? 64 + i / 10 : i % 32;
        size_t position = 0;
        while (position < count && reference[position] != key) ++position;
        uint64_t *entry = ht_cache_get(cache, &key, sizeof(key));
        assert((entry != NULL) == (position < count));
        if (entry) assert(*entry == key);
        else {
            entry = ht_cache_put(cache, &key, sizeof(key));
            assert(entry && *entry == key);
            if (count < 64) ++count;
            position = count - 1;
        }
        for (size_t j = position; j > 0; --j) reference[j] = reference[j - 1];
        reference[0] = key;
        assert(ht_cache_size(cache) == count);
        assert(ht_bare_check_invariants(cache->bare) == NULL);
        uint32_t slot = cache->lru_head;
        for (size_t j = 0; j < count; ++j) {
            assert(slot < 64 && cache->live[slot]);
            assert(*(uint64_t *)(cache->entries + slot * sizeof(uint64_t)) == reference[j]);
            slot = cache->lru_next[slot];
        }
        assert(slot == NONE);
    }
    ht_cache_destroy(cache);
}

int main(void) {
    check_churn_reachability();
    sustained_churn();
    puts("sustained-churn regressions passed");
    return 0;
}
