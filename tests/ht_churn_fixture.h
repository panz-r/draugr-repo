#ifndef HT_CHURN_FIXTURE_H
#define HT_CHURN_FIXTURE_H
#include "draugr/ht_internal.h"
#include <assert.h>

/* An older-home resident lies seventeen positions beyond the insertion's
 * first tombstone. The old sixteen-slot lookahead misses that resident. */
static void check_churn_reachability(void) {
    uint64_t words[32] = {0};
    uint32_t values[32] = {0};
    ht_bare_t table = {.hash_pd = words, .vals = values, .capacity = 32,
        .size = 1, .tombstone_cnt = 18,
        .flags = HT_BARE_FLAG_RESIZING};
    for (size_t i = 2; i < 20; ++i) {
        words[i] = HASH_TOMB;
        values[i] = 2; /* tombstone logical home; old code ignored it */
    }
    words[20] = hpd_pack(2, 18);
    values[20] = 123;
    assert(bare_rh_insert_bounded(&table, 3, 456));
    uint32_t result = 0;
    assert(ht_bare_find(&table, 2, &result));
    assert(result == 123);
    assert(ht_bare_find(&table, 3, &result));
    assert(result == 456);
    assert(table.size == 2);
}
#endif
