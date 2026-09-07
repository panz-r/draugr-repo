#include "draugr/ht_internal.h"
#include <assert.h>

/* A full logical sweep must include displaced records in the wrapped prefix,
 * not clear their homes after skipping them at the start of the sweep. */
int main(void) {
    uint64_t words[16] = {0};
    uint32_t values[16] = {0};
    ht_bare_t table = {.hash_pd = words, .vals = values, .capacity = 16,
        .size = 2, .tombstone_cnt = 2, .max_load_factor = 0.75,
        .zombie_window = 16};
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
    return 0;
}
