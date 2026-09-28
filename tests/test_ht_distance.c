#include "draugr/ht_internal.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static bool count_match(uint32_t value, void *context) {
    (void)value;
    ++*(size_t *)context;
    return true;
}

static void expect_dump(const ht_bare_t *table, uint64_t hash, size_t count,
                        const char *expected, const char *forbidden) {
    FILE *stream = tmpfile();
    assert(stream);
    ht_bare_dump_stream(table, hash, count, stream);
    assert(fflush(stream) == 0 && fseek(stream, 0, SEEK_SET) == 0);
    char output[4096];
    size_t length = fread(output, 1, sizeof(output) - 1, stream);
    assert(!ferror(stream) && feof(stream));
    output[length] = '\0';
    assert(strstr(output, expected));
    if (forbidden) assert(!strstr(output, forbidden));
    fclose(stream);
}

/* Construct a reachable long run directly: building it by individual inserts
 * would obscure this boundary regression behind quadratic setup work. */
static void long_run(bool wrap) {
    ht_config_t config = {.initial_capacity = 131072,
        .max_load_factor = 0.9, .max_probe_dist = 0};
    ht_bare_t *table = ht_bare_create(&config, NULL);
    assert(table);
    const size_t count = 65537;
    const size_t home = wrap ? table->capacity - 8 : 2;
    for (size_t d = 0; d < count; ++d) {
        size_t slot = (home + d) & (table->capacity - 1);
        table->hash_pd[slot] = hpd_pack(home, d);
        table->vals[slot] = (uint32_t)d;
    }
    table->size = count;
    assert(ht_bare_check_invariants(table) == NULL);
    expect_dump(table, (home + 65536) & (table->capacity - 1), 1,
                "dist=65536 [LIVE] val=65536", "dist=65535");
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
    assert(ht_bare_check_invariants(table) == NULL);
    ht_bare_destroy(table);
}

static void reachability_layouts(void) {
    ht_config_t config = {.initial_capacity = 8, .max_load_factor = 0.9};
    ht_bare_t *table = ht_bare_create(&config, NULL);
    assert(table);
    for (size_t d = 0; d < 3; ++d) {
        table->hash_pd[2 + d] = hpd_pack(2, d);
        table->vals[2 + d] = (uint32_t)d;
    }
    table->size = 3;
    assert(ht_bare_check_invariants(table) == NULL);
    expect_dump(table, 7, 1, "EMPTY", "dist=");

    table->hash_pd[3] = HASH_EMPTY;
    table->size = 2;
    const char *error = ht_bare_check_invariants(table);
    assert(error && strstr(error, "hit EMPTY"));
    bare_set_tomb(table, 3, 2);
    table->tombstone_cnt = 1;
    assert(ht_bare_check_invariants(table) == NULL);
    expect_dump(table, 3, 1, "TOMB home=2", "dist=");

    table->hash_pd[3] = hpd_pack(3, 0);
    table->size = 3;
    table->tombstone_cnt = 0;
    error = ht_bare_check_invariants(table);
    assert(error && strstr(error, "decreasing logical home"));
    ht_bare_destroy(table);

    config.initial_capacity = 4;
    table = ht_bare_create(&config, NULL);
    assert(table);
    for (size_t d = 0; d < 4; ++d) {
        size_t slot = (2 + d) & 3;
        table->hash_pd[slot] = hpd_pack(2, d);
        table->vals[slot] = (uint32_t)d;
    }
    table->size = 4;
    assert(ht_bare_check_invariants(table) == NULL);
    bare_set_tomb(table, 3, 2);
    table->size = 3;
    table->tombstone_cnt = 1;
    assert(ht_bare_check_invariants(table) == NULL);
    table->hash_pd[3] = hpd_pack(3, 0);
    table->vals[3] = 1;
    table->size = 4;
    table->tombstone_cnt = 0;
    error = ht_bare_check_invariants(table);
    assert(error && strstr(error, "decreasing logical home"));
    ht_bare_destroy(table);

    table = ht_bare_create(&config, NULL);
    assert(table && ht_bare_insert(table, 0, 42));
    expect_dump(table, 0, 0, "Spill lane (1 entries)", NULL);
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
    expect_dump(table, 2, 0, "Overflow stash (32 entries)", NULL);
    ht_bare_destroy(table);
}

int main(void) {
    long_run(false);
    long_run(true);
    reachability_layouts();
    full_stash();
    puts("probe-distance regressions passed");
    return 0;
}
