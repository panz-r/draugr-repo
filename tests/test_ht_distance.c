#include "draugr/ht_internal.h"
#include <assert.h>
#include <stdio.h>

static bool count_match(uint32_t value, void *context) {
    (void)value;
    ++*(size_t *)context;
    return true;
}

/* Construct a reachable long run directly: building it by individual inserts
 * would obscure this boundary regression behind quadratic setup work. */
static void long_run(bool wrap) {
    ht_config_t config = {.initial_capacity = 131072,
        .max_load_factor = 0.9, .max_probe_dist = 0};
    ht_bare_t *table = ht_bare_create(&config, NULL);
    assert(table);
    const size_t count = 65536;
    const size_t home = wrap ? table->capacity - 8 : 2;
    for (size_t d = 0; d < count; ++d) {
        size_t slot = (home + d) & (table->capacity - 1);
        table->hash_pd[slot] = hpd_pack(home, d);
        table->vals[slot] = (uint32_t)d;
    }
    table->size = count;
    /* Different complete placement hash, same home: lookup must traverse the
     * escaped distance, not terminate against a wrapped zero. */
    uint64_t other = home + table->capacity;
    assert(ht_bare_insert(table, other, 70000));
    uint32_t value;
    assert(ht_bare_find(table, other, &value) && value == 70000);
    size_t matches = 0;
    ht_bare_find_all(table, home, count_match, &matches);
    assert(matches == count);
    assert(ht_bare_remove_val(table, other, 70000));
    assert(!ht_bare_find(table, other, NULL));
    assert(ht_bare_insert(table, home, 70001));
    matches = 0;
    ht_bare_find_all(table, home, count_match, &matches);
    assert(matches == count + 1);
    assert(ht_bare_remove_val(table, home, 70001));
    ht_bare_destroy(table);
}

static void full_stash(void) {
    ht_config_t config = {.initial_capacity = 256,
        .max_load_factor = 0.9, .max_probe_dist = 1};
    ht_bare_t *table = ht_bare_create(&config, NULL);
    assert(table);
    for (uint32_t i = 0; i < 100; ++i)
        assert(ht_bare_insert(table, 2, i));
    assert(table->capacity == 256);
    size_t matches = 0;
    ht_bare_find_all(table, 2, count_match, &matches);
    assert(matches == 100);
    assert(ht_bare_check_invariants(table) == NULL);
    ht_bare_destroy(table);
}

int main(void) {
    long_run(false);
    long_run(true);
    full_stash();
    puts("probe-distance regressions passed");
    return 0;
}
