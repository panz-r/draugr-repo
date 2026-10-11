#include "draugr/cqf_filter.h"
#include "draugr/memento_filter.h"
#include <assert.h>
#include <stdlib.h>

/* Fail allocation after observing the request; never allocate a huge table. */
static size_t requested;
void *quotient_test_malloc(size_t bytes) {
    requested = bytes;
    return NULL;
}

int main(void) {
    const size_t invalid[] = {0, SIZE_MAX, SIZE_MAX / 2 + 2};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        requested = 0;
        assert(cqf_filter_create(invalid[i], 8) == NULL);
        assert(requested == 0);
        assert(memento_filter_create(invalid[i], 8, 8) == NULL);
        assert(requested == 0);
    }
    const size_t capacities[] = {1, 63, 64, 65, 1024, 1048577};
    for (size_t i = 0; i < sizeof(capacities) / sizeof(capacities[0]); ++i) {
        size_t slots = 64;
        while (slots < capacities[i]) slots *= 2;
        size_t metadata = ((slots / 64) * 41 + 16 + 7) & ~(size_t)7;
        requested = 0;
        assert(cqf_filter_create(capacities[i], 8) == NULL);
        assert(requested == sizeof(cqf_filter_t) + metadata + slots);
        requested = 0;
        assert(memento_filter_create(capacities[i], 8, 8) == NULL);
        assert(requested == sizeof(memento_filter_t) + metadata + slots * 2);
    }
    /* Representable slot counts can still overflow bit or byte arithmetic. */
    requested = 0;
    assert(cqf_filter_create(SIZE_MAX / 2 + 1, 32) == NULL);
    assert(memento_filter_create(SIZE_MAX / 2 + 1, 30, 30) == NULL);
    assert(requested == 0);
    return 0;
}
