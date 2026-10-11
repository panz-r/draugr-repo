#include "draugr/rsqf_filter.h"
#include "draugr/infinifilter.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

/* Bit-by-bit oracle for bitmap indexes and logical-owner offsets. */
static void check_metadata(const void *metadata, uint64_t blocks, bool backward_overflow)
{
    const uint64_t *occupied = metadata, *runs = occupied + blocks;
    const uint64_t *occupied_index = occupied + 3 * blocks;
    const uint64_t *run_index = occupied_index + blocks + 1;
    const uint8_t *offsets = (const uint8_t *)(run_index + blocks + 1);
    uint64_t slots = blocks * 64;
    uint64_t *ends = malloc(slots * sizeof(*ends));
    assert(ends);
    uint64_t run_count = 0;
    for (uint64_t bit = 0; bit < slots; ++bit)
        if ((runs[bit / 64] >> (bit % 64)) & 1) ends[run_count++] = bit;
    uint64_t rank = 0;
    for (uint64_t b = 0; b < blocks; ++b) {
        uint64_t count = 0;
        for (unsigned bit = 0; bit < 64; ++bit)
            count += (occupied[b] >> bit) & 1;
        uint64_t offset = 0;
        if (count) {
            assert(rank < run_count);
            offset = ends[rank] < b * 64 ? (backward_overflow ? 255 : 0) : ends[rank] - b * 64;
            if (offset > 254) offset = 255;
        }
        assert(offsets[b] == offset);
        rank += count;
        uint64_t node = b + 1, begin = node & (node - 1);
        uint64_t occ_sum = 0, run_sum = 0;
        for (uint64_t i = begin * 64; i < node * 64; ++i) {
            occ_sum += (occupied[i / 64] >> (i % 64)) & 1;
            run_sum += (runs[i / 64] >> (i % 64)) & 1;
        }
        assert(occupied_index[node] == occ_sum);
        assert(run_index[node] == run_sum);
    }
    assert(rank == run_count);
    free(ends);
}

static void check_rsqf(size_t capacity)
{
    rsqf_filter_t *filter = rsqf_filter_create(capacity, 8);
    assert(filter);
    enum { KEY_COUNT = 128 };
    uint64_t keys[KEY_COUNT], counts[KEY_COUNT] = {0};
    for (unsigned i = 0; i < KEY_COUNT; ++i)
        keys[i] = ((uint64_t)(i * 37) % filter->num_slots) << 8 | (i % 7);
    uint64_t state = 0x1694f898;
    for (unsigned step = 0; step < 4000; ++step) {
        state ^= state << 13; state ^= state >> 7; state ^= state << 17;
        unsigned key = (unsigned)(state % KEY_COUNT);
        if ((state >> 8) % 5 < 3) {
            rsqf_err_t status = rsqf_filter_insert(filter, keys[key]);
            assert(status == RSQF_OK || status == RSQF_ERR_FULL);
            if (status == RSQF_OK) ++counts[key];
        } else {
            rsqf_err_t status = rsqf_filter_delete(filter, keys[key]);
            assert(status == (counts[key] ? RSQF_OK : RSQF_ERR_NOT_FOUND));
            if (status == RSQF_OK) --counts[key];
        }
        check_metadata(filter + 1, filter->num_blocks, true);
        uint64_t total = 0;
        for (unsigned i = 0; i < KEY_COUNT; ++i) {
            assert(rsqf_filter_lookup(filter, keys[i]) == (counts[i] != 0));
            total += counts[i];
        }
        assert(filter->count == total);
        if (step % 97 == 0) assert(rsqf_filter_repair_offsets(filter) == 0);
    }
    assert(rsqf_filter_validate(filter));
    rsqf_filter_destroy(filter);
}

static void check_infini(size_t capacity)
{
    infinifilter_t *filter = infinifilter_create(capacity, 8);
    assert(filter);
    enum { KEY_COUNT = 128 };
    uint64_t keys[KEY_COUNT], counts[KEY_COUNT] = {0};
    for (unsigned i = 0; i < KEY_COUNT; ++i)
        keys[i] = ((uint64_t)(i % 7) << filter->quotient_bits) |
                  ((uint64_t)(i * 37) % filter->num_slots);
    uint64_t state = 0x87ea8414;
    for (unsigned step = 0; step < 4000; ++step) {
        state ^= state << 13; state ^= state >> 7; state ^= state << 17;
        unsigned key = (unsigned)(state % KEY_COUNT);
        if ((state >> 8) % 5 < 3) {
            infinifilter_err_t status = infinifilter_insert(filter, keys[key]);
            assert(status == INFINIFILTER_OK || status == INFINIFILTER_ERR_FULL);
            if (status == INFINIFILTER_OK) ++counts[key];
        } else {
            infinifilter_err_t status = infinifilter_delete(filter, keys[key]);
            assert(status == (counts[key] ? INFINIFILTER_OK : INFINIFILTER_ERR_NOT_FOUND));
            if (status == INFINIFILTER_OK) --counts[key];
        }
        check_metadata(filter + 1, filter->num_blocks, false);
        uint64_t total = 0;
        for (unsigned i = 0; i < KEY_COUNT; ++i) {
            assert(infinifilter_lookup(filter, keys[i]) == (counts[i] != 0));
            total += counts[i];
        }
        assert(filter->count == total);
    }
    assert(infinifilter_validate(filter));
    infinifilter_destroy(filter);
}

static void check_infini_growth(void)
{
    infinifilter_t *filter = infinifilter_create(256, 8);
    assert(filter);
    for (uint64_t i = 0; i < 64; ++i)
        assert(infinifilter_insert(filter, (i << 8) | (i * 3)) == INFINIFILTER_OK);
    for (unsigned step = 0; step < 2; ++step) {
        infinifilter_t *grown = infinifilter_expand(filter);
        assert(grown);
        filter = grown;
        assert(filter->count == 64);
        check_metadata(filter + 1, filter->num_blocks, false);
        for (uint64_t i = 0; i < 64; ++i)
            assert(infinifilter_lookup(filter, (i << 8) | (i * 3)));
        assert(infinifilter_validate(filter));
    }
    for (unsigned step = 0; step < 2; ++step) {
        infinifilter_t *smaller = infinifilter_contract(filter);
        assert(smaller);
        filter = smaller;
        assert(filter->count == 64);
        check_metadata(filter + 1, filter->num_blocks, false);
        for (uint64_t i = 0; i < 64; ++i)
            assert(infinifilter_lookup(filter, (i << 8) | (i * 3)));
        assert(infinifilter_validate(filter));
    }
    infinifilter_destroy(filter);
}

int main(void)
{
    check_rsqf(64);
    check_rsqf(256);
    check_rsqf(4096);
    check_infini(64);
    check_infini(256);
    check_infini(4096);
    check_infini_growth();
    puts("Quotient mutation indexes: passed");
    return 0;
}
