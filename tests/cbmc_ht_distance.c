/* Verify the production packed-distance escape across its real 16-bit edge. */
#include "draugr/ht_internal.h"
#include <assert.h>

extern size_t nondet_size_t(void);
int main(void) {
    const size_t capacity = 131072;
    size_t home = nondet_size_t();
    size_t distance = nondet_size_t();
    __CPROVER_assume(home >= 2 && home < capacity);
    __CPROVER_assume(distance < capacity);
    size_t slot = (home + distance) & (capacity - 1);
#ifdef HT_DISTANCE_MUTATION
    uint64_t packed = ((uint64_t)(uint16_t)distance << 48) | home;
#else
    uint64_t packed = hpd_pack(home, distance);
#endif
    assert(hpd_hash(packed) == home);
    assert(hpd_distance(packed, slot, capacity) == distance);
    return 0;
}
