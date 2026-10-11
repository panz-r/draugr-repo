#include "draugr/cqf_filter.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Independent check of the physical bitmap, after occupieds and runends. */
static void check_packed(const cqf_filter_t *cf)
{
    const uint64_t *physical = (const uint64_t *)(cf + 1) + 2 * cf->num_blocks;
    bool gap = false;
    uint64_t used = 0;
    for (uint64_t slot = 0; slot < cf->num_slots; ++slot) {
        bool occupied = (physical[slot / 64] >> (slot % 64)) & 1;
        assert(!occupied || !gap);
        gap |= !occupied;
        used += occupied;
    }
    assert((used == cf->num_slots) ==
           !!(physical[cf->num_blocks - 1] >> 63));
    assert(cqf_filter_validate(cf));
}

static void check_counters(uint8_t bits)
{
    cqf_filter_t *cf = cqf_filter_create(256, bits);
    assert(cf);
    uint64_t keys[] = {0, 1, (UINT64_C(127) << bits),
                       (UINT64_C(255) << bits) | ((UINT64_C(1) << bits) - 1)};
    for (unsigned k = 0; k < 4; ++k) {
        for (unsigned count = 1; count <= 300; ++count) {
            assert(cqf_filter_insert(cf, keys[k]) == CQF_OK);
            assert(cqf_filter_count_occurrences(cf, keys[k]) == count);
            check_packed(cf);
        }
    }
    cqf_filter_t *merged = cqf_filter_merge(cf, cf);
    assert(merged);
    check_packed(merged);
    for (unsigned k = 0; k < 4; ++k)
        assert(cqf_filter_count_occurrences(merged, keys[k]) == 600);
    cqf_filter_destroy(merged);
    for (unsigned k = 0; k < 4; ++k) {
        for (unsigned count = 300; count > 0; --count) {
            assert(cqf_filter_delete(cf, keys[k]) == CQF_OK);
            assert(cqf_filter_count_occurrences(cf, keys[k]) == count - 1);
            check_packed(cf);
        }
    }
    assert(cqf_filter_reset(cf) == CQF_OK);
    check_packed(cf);
    cqf_filter_destroy(cf);
}

static void check_full(size_t capacity)
{
    cqf_filter_t *cf = cqf_filter_create(capacity, 8);
    assert(cf);
    /* Permute quotient order to move both earlier and later runs. */
    for (uint64_t i = 0; i < cf->num_slots; ++i) {
        uint64_t q = (i * 37) & (cf->num_slots - 1);
        assert(cqf_filter_insert(cf, q << 8) == CQF_OK);
        check_packed(cf);
    }
    size_t bytes = cqf_filter_memory_bytes(cf);
    void *before = malloc(bytes);
    assert(before);
    memcpy(before, cf, bytes);
    assert(cqf_filter_insert(cf, 0) == CQF_ERR_FULL);
    assert(memcmp(before, cf, bytes) == 0);
    assert(cqf_filter_insert(cf, 1) == CQF_ERR_FULL);
    assert(memcmp(before, cf, bytes) == 0);
    free(before);
    for (uint64_t i = 0; i < cf->num_slots; ++i) {
        uint64_t q = (i * 53) & (cf->num_slots - 1);
        assert(cqf_filter_delete(cf, q << 8) == CQF_OK);
        check_packed(cf);
        assert(cqf_filter_insert(cf, q << 8) == CQF_OK);
        check_packed(cf);
        assert(cqf_filter_delete(cf, q << 8) == CQF_OK);
    }
    assert(cf->count == 0);
    cqf_filter_destroy(cf);
}

int main(void)
{
    check_counters(2);
    check_counters(8);
    check_counters(32);
    check_full(64);
    check_full(256);
    puts("CQF packed occupancy: passed");
    return 0;
}
