#include "draugr/ht_internal.h"
#include <assert.h>

/* These stack fixtures are bare tables, not embedded ht_table_t members. */
/* A full logical sweep must include displaced records in the wrapped prefix,
 * not clear their homes after skipping them at the start of the sweep. */
static void check_wrapped_prefix(void) {
    uint64_t words[16] = {0};
    uint32_t values[16] = {0};
    ht_bare_t table = {.hash_pd = words, .vals = values, .capacity = 16,
        .size = 2, .tombstone_cnt = 2, .max_load_factor = 0.75,
        .flags = HT_BARE_FLAG_STANDALONE};
    bare_set_tomb(&table, 14, 14);
    bare_set_tomb(&table, 15, 14);
    words[0] = hpd_pack(14, 2);
    values[0] = 14;
    words[1] = hpd_pack(15, 2);
    values[1] = 15;
    bare_zombie_step(&table);
    uint32_t value = 0;
    assert(ht_bare_find(&table, 14, &value) && value == 14);
    assert(ht_bare_find(&table, 15, &value) && value == 15);
    assert(table.size == 2);
    assert(table.zombie_cursor == 0);
}

/* The interval boundary limits logical homes, not physical slots.  This run's
 * live tail lies beyond the interval and must stay reachable through pushing
 * tombstones left at the boundary. */
static void check_pushing_boundary(void) {
    uint64_t words[16] = {0};
    uint32_t values[16] = {0};
    ht_bare_t table = {.hash_pd = words, .vals = values, .capacity = 16,
        .size = 1, .tombstone_cnt = 13, .max_load_factor = 0.5,
        .flags = HT_BARE_FLAG_STANDALONE};
    for (size_t slot = 2; slot <= 14; ++slot)
        bare_set_tomb(&table, slot, 2);
    words[15] = hpd_pack(12, 3);
    values[15] = 42;

    bare_zombie_step(&table);

    uint32_t value = 0;
    assert(ht_bare_find(&table, 12, &value) && value == 42);
    assert(table.size == 1);
    assert(table.zombie_cursor == 12);
    assert(hpd_tomb(words[12]) || hpd_tomb(words[13]) || hpd_tomb(words[14]));
}

int main(void) {
    check_wrapped_prefix();
    check_pushing_boundary();
    return 0;
}
