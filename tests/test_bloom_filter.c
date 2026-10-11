#include "draugr/bloom_filter.h"
#include <assert.h>
#include <stdint.h>
#include <float.h>
#include <math.h>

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

static void test_sizing_bounds(void) {
    const double invalid[] = {NAN, INFINITY, -INFINITY, -1.0, 0.0, 1.0, 2.0};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        assert(bloom_filter_optimal_bits(1000, invalid[i]) == 0);
        assert(bloom_filter_create(1000, invalid[i]) == NULL);
    }
    assert(bloom_filter_optimal_bits(0, 0.01) == 0);
    assert(bloom_filter_optimal_bits(SIZE_MAX, DBL_MIN) == 0);
    assert(bloom_filter_optimal_bits(SIZE_MAX, 0.5) == 0);
    assert(bloom_filter_create(SIZE_MAX, 0.5) == NULL);
    assert(bloom_filter_optimal_bits(1000, 0.01) == 9586);
    assert(bloom_filter_optimal_hashes(369, 1) == 32);
    assert(bloom_filter_optimal_hashes(SIZE_MAX, 1) == 32);
    assert(bloom_filter_optimal_hashes(1, SIZE_MAX) == 1);
    assert(bloom_filter_optimal_hashes(0, 1) == 1);
    assert(bloom_filter_optimal_hashes(100, 0) == 1);
    assert(bloom_filter_optimal_hashes(1000, 100) == 7);
    bloom_filter_t *small = bloom_filter_create(1, DBL_MIN);
    assert(small && small->num_hashes == 32);
    bloom_filter_destroy(small);
}

int main(void) {
    test_storage_bounds();
    test_sizing_bounds();
    return 0;
}
