#include "draugr/ht_internal.h"
#include <assert.h>

/* These stack fixtures are bare tables, not embedded ht_table_t members. */
/* A full logical sweep must include displaced records in the wrapped prefix,
 * not clear their homes after skipping them at the start of the sweep. */
static void check_wrapped_prefix(size_t cursor) {
    uint64_t words[16] = {0};
    uint32_t values[16] = {0};
    uint64_t spill[1] = {0};
    ht_bare_t table = {.hash_pd = words, .vals = values, .capacity = 16,
        .spill_block = (uint8_t *)spill,
        .size = 2, .tombstone_cnt = 2, .max_load_factor = 0.75,
        .flags = HT_BARE_FLAG_STANDALONE};
    bare_set_tomb(&table, 14, 14);
    bare_set_tomb(&table, 15, 14);
    words[0] = hpd_pack(14, 2);
    values[0] = 14;
    words[1] = hpd_pack(15, 2);
    values[1] = 15;
    table.zombie_cursor = cursor;
    ht_work_reset();
    assert(ht_bare_check_invariants(&table) == NULL);
    bare_zombie_step(&table);
    assert(ht_bare_check_invariants(&table) == NULL);
    uint32_t value = 0;
    assert(ht_bare_find(&table, 14, &value) && value == 14);
    assert(ht_bare_find(&table, 15, &value) && value == 15);
    assert(table.size == 2);
    assert(table.zombie_cursor == 0);
}

/* The interval boundary limits logical homes, not physical slots.  This run's
 * live tail lies beyond the interval and must stay reachable through pushing
 * tombstones left at the boundary. */
static void check_pushing_boundary(size_t cursor) {
    uint64_t words[16] = {0};
    uint32_t values[16] = {0};
    uint64_t spill[1] = {0};
    ht_bare_t table = {.hash_pd = words, .vals = values, .capacity = 16,
        .spill_block = (uint8_t *)spill,
        .size = 1, .tombstone_cnt = 13, .max_load_factor = 0.5,
        .flags = HT_BARE_FLAG_STANDALONE};
    for (size_t slot = 2; slot <= 14; ++slot)
        bare_set_tomb(&table, slot, 2);
    words[15] = hpd_pack(12, 3);
    values[15] = 42;
    table.zombie_cursor = cursor;
    ht_work_reset();

    assert(ht_bare_check_invariants(&table) == NULL);
    bare_zombie_step(&table);
    assert(ht_bare_check_invariants(&table) == NULL);

    uint32_t value = 0;
    assert(ht_bare_find(&table, 12, &value) && value == 42);
    assert(table.size == 1);
    if (cursor == 0) {
        assert(table.zombie_cursor == 12);
        assert(hpd_tomb(words[12]) || hpd_tomb(words[13]) || hpd_tomb(words[14]));
    }
}

extern unsigned nondet_unsigned(void);
int main(void) {
    /* Literal cursor alternatives keep array indices easy to simplify. A
     * fully symbolic cursor here exhausts the bounded runner's memory. Cover
     * the original sweeps, a displaced prefix and the last wrapped home. */
    unsigned choice = nondet_unsigned();
    __CPROVER_assume(choice < 6);
    switch (choice) {
    case 0: check_wrapped_prefix(0); break;
    case 1: check_wrapped_prefix(1); break;
    case 2: check_wrapped_prefix(15); break;
    case 3: check_pushing_boundary(0); break;
    case 4: check_pushing_boundary(1); break;
    case 5: check_pushing_boundary(15); break;
    }
    return 0;
}
