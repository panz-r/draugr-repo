#undef calloc
#undef memset

#include "draugr/cuckoo_filter.h"
#include "draugr/vacuum_filter.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>

static size_t allocated_bytes, cleared_bytes;
static void *cleared_address;

/* Only constructor headers and reset ranges are inspected. No large table is
 * allocated or accessed; ordinary operation coverage uses real small filters. */
void *large_filter_test_calloc(size_t count, size_t bytes) {
    assert(count && bytes <= SIZE_MAX / count);
    allocated_bytes = count * bytes;
    return calloc(1, 1024);
}

void *large_filter_test_memset(void *memory, int value, size_t bytes) {
    assert(value == 0);
    cleared_address = memory;
    cleared_bytes = bytes;
    return memory;
}

int main(void) {
#if SIZE_MAX > UINT32_MAX
    cuckoo_filter_t *c = cuckoo_filter_create(1000000000, 4, 32, 0);
    assert(c);
    size_t storage = (size_t)c->num_sets * 64;
    assert(storage > UINT32_MAX);
    assert(allocated_bytes == sizeof(*c) + storage);
    assert(cuckoo_filter_memory_bytes(c) == allocated_bytes);
    c->count = 1;
    assert(cuckoo_filter_reset(c) == CUCKOO_OK);
    assert(cleared_address == (void *)(c + 1) && cleared_bytes == storage);
    assert(c->count == 0);
    cuckoo_filter_destroy(c);

    vacuum_filter_t *v = vacuum_filter_create(1050000000, 4, 32, 0);
    assert(v);
    storage = (size_t)v->num_sets * 64;
    assert(storage > UINT32_MAX);
    assert(allocated_bytes == sizeof(*v) + storage);
    assert(vacuum_filter_memory_bytes(v) == allocated_bytes);
    v->count = 1;
    assert(vacuum_filter_reset(v) == VACUUM_OK);
    assert(cleared_address == (void *)(v + 1) && cleared_bytes == storage);
    assert(v->count == 0);
    vacuum_filter_destroy(v);
#endif
    return 0;
}
