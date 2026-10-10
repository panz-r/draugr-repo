#include "draugr/bloom_filter.h"
#include <assert.h>
#include <stdint.h>

static void test_storage_bounds(void) {
    for (size_t delta = 0; delta < 63; ++delta)
        assert(bloom_filter_create_raw(SIZE_MAX - delta, 7) == NULL);
    assert(bloom_filter_create_raw(0, 7) == NULL);
    assert(bloom_filter_create_raw(64, 0) == NULL);
    const size_t sizes[] = {1, 63, 64, 65, 127, 128, 129, 64000};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        bloom_filter_t *f = bloom_filter_create_raw(sizes[i], 7);
        assert(f);
        uint64_t key = UINT64_C(0x123456789abcdef);
        bloom_filter_insert(f, &key, sizeof(key));
        assert(bloom_filter_lookup(f, &key, sizeof(key)));
        assert(bloom_filter_memory_bytes(f) == sizeof(*f) + ((sizes[i] + 63) / 64) * 8);
        bloom_filter_reset(f);
        assert(!bloom_filter_lookup(f, &key, sizeof(key)));
        bloom_filter_destroy(f);
    }
}

int main(void) {
    test_storage_bounds();
    return 0;
}
