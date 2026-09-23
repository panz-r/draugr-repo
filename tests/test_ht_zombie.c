#include "draugr/ht_internal.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct { uint32_t value; size_t matches; } match_t;
static bool match_value(uint32_t value, void *context) {
    match_t *match = context;
    if (value == match->value) ++match->matches;
    return true;
}
static uint64_t random_word(uint64_t *state) {
    *state ^= *state << 13;
    *state ^= *state >> 7;
    *state ^= *state << 17;
    return *state;
}

static void check_state(ht_bare_t *table, const uint64_t *hashes,
                        const bool *live, size_t count) {
    const char *error = ht_bare_check_invariants(table);
    if (error) fprintf(stderr, "Zombie invariant: %s\n", error);
    assert(!error);
    size_t expected = 0;
    for (size_t i = 0; i < count; ++i) {
        match_t match = {.value = (uint32_t)i};
        ht_bare_find_all(table, hashes[i], match_value, &match);
        assert(match.matches == (live[i] ? 1U : 0U));
        expected += live[i];
    }
    assert(table->size == expected);
    for (size_t i = 0; i < table->capacity; ++i)
        if (hpd_tomb(table->hash_pd[i]))
            assert(bare_tomb_home(table, i) < table->capacity);
}

static void churn(size_t capacity, size_t probe_limit, bool collisions,
                  size_t operations) {
    ht_config_t cfg = {.initial_capacity = capacity, .max_load_factor = 0.85,
.max_probe_dist = probe_limit};
    ht_bare_t *table = ht_bare_create(&cfg, NULL);
    assert(table);
    uint64_t hashes[128];
    bool live[128] = {false};
    uint64_t seed = 912733 + capacity + probe_limit;
    size_t count = capacity < 64 ? capacity : 64;
    for (size_t i = 0; i < count; ++i)
        hashes[i] = collisions ? capacity - 2 : random_word(&seed) & 255;
    for (size_t operation = 0; operation < operations; ++operation) {
        size_t i = random_word(&seed) % count;
        if (live[i]) {
            assert(ht_bare_remove_val(table, hashes[i], (uint32_t)i));
            live[i] = false;
        } else {
            assert(ht_bare_insert(table, hashes[i], (uint32_t)i));
            live[i] = true;
        }
        check_state(table, hashes, live, count);
        /* Also observe states between steps without an intervening mutation. */
        if (operation % 19 == 0) {
            bare_zombie_step(table);
            check_state(table, hashes, live, count);
        }
        if (operation % 997 == 0) {
            ht_bare_repack(table, 1.0);
            assert(table->zombie_cursor == 0);
            check_state(table, hashes, live, count);
        }
    }
    ht_bare_clear(table);
    assert(table->zombie_cursor == 0);
    ht_bare_destroy(table);
}

static void pushing_boundary(size_t capacity) {
    ht_config_t cfg = {.initial_capacity = capacity, .max_load_factor = 0.5};
    ht_bare_t *table = ht_bare_create(&cfg, NULL);
    assert(table);
    /* Home 2 occupies slots 2..31; the next run starts at slot 32 with
     * home 20. Rebuilding logical homes [0,12) must scan through slot 32,
     * well past that interval, to preserve the displaced live record and
     * leave excess tombstones pushing at home 12. */
    for (size_t i = 2; i < 32; ++i) {
        bare_set_tomb(table, i, 2);
        ++table->tombstone_cnt;
    }
    table->hash_pd[32] = hpd_pack(20, 12);
    table->vals[32] = 42;
    table->size = 1;
    if (capacity >= 1024)
        assert(table->size <= capacity / 16 &&
               table->size + table->tombstone_cnt <= capacity / 8);
    bare_zombie_step(table);
    assert(table->zombie_cursor == 12);
    bool pushing = false;
    for (size_t i = 0; i < table->capacity; ++i)
        if (hpd_tomb(table->hash_pd[i]) && bare_tomb_home(table, i) == 12)
            pushing = true;
    assert(pushing);
    assert(ht_bare_find(table, 20, NULL));
    assert(ht_bare_check_invariants(table) == NULL);
    for (size_t i = 0; i < 30; ++i) {
        bare_zombie_step(table);
        assert(ht_bare_find(table, 20, NULL));
        assert(ht_bare_check_invariants(table) == NULL);
    }
    assert(table->tombstone_cnt <= (table->capacity + 5) / 6);
    size_t cursor = table->zombie_cursor;
    bare_zombie_step(table);
    assert(table->zombie_cursor != cursor);
    assert(ht_bare_check_invariants(table) == NULL);
    ht_bare_destroy(table);
}

/* A maintenance interval that starts at zero must retain records displaced
 * from homes in the wrapped suffix. This mirrors the CBMC proof so a
 * stale direct fixture cannot silently disable the native regression. */
static void wrapped_prefix(void) {
    ht_config_t cfg = {.initial_capacity = 16, .max_load_factor = .75};
    ht_bare_t *table = ht_bare_create(&cfg, NULL);
    assert(table);

    bare_set_tomb(table, 14, 14);
    bare_set_tomb(table, 15, 14);
    table->tombstone_cnt = 2;
    table->hash_pd[0] = hpd_pack(14, 2);
    table->vals[0] = 14;
    table->hash_pd[1] = hpd_pack(15, 2);
    table->vals[1] = 15;
    table->size = 2;

    bare_zombie_step(table);
    uint32_t value = 0;
    assert(ht_bare_find(table, 14, &value) && value == 14);
    assert(ht_bare_find(table, 15, &value) && value == 15);
    assert(table->size == 2 && table->zombie_cursor == 0);
    assert(ht_bare_check_invariants(table) == NULL);
    ht_bare_destroy(table);
}

static void shrinking_churn(void) {
    ht_config_t cfg = {.initial_capacity = 4, .max_load_factor = .85,
        .min_load_factor = .2, .max_probe_dist = 2};
    ht_bare_t *table = ht_bare_create(&cfg, NULL);
    assert(table);
    uint64_t hashes[64];
    bool live[64] = {false};
    uint64_t seed = 431899;
    for (unsigned cycle = 0; cycle < 10; ++cycle) {
        for (uint32_t i = 0; i < 64; ++i) {
            hashes[i] = i % 5 == 0 ? i % 2 :
                i % 3 == 0 ? 62 : random_word(&seed) & 255;
            assert(ht_bare_insert(table, hashes[i], i));
            live[i] = true;
            /* Only check initialized hashes during refill. */
            check_state(table, hashes, live, i + 1);
        }
        assert(table->capacity > 4);
        for (uint32_t i = 0; i < 64; ++i) {
            if (!live[i]) continue;
            size_t old_capacity = table->capacity;
            if ((cycle + i) % 2) {
                assert(ht_bare_remove_val(table, hashes[i], i));
                live[i] = false;
            } else {
                size_t expected = 0;
                for (uint32_t j = 0; j < 64; ++j) {
                    if (live[j] && hashes[j] == hashes[i]) {
                        live[j] = false;
                        ++expected;
                    }
                }
                assert(ht_bare_remove(table, hashes[i]) == expected);
            }
            check_state(table, hashes, live, 64);
            if (table->capacity != old_capacity) assert(table->zombie_cursor == 0);
        }
        assert(table->size == 0 && table->capacity == 4);
        ht_bare_clear(table);
    }
    ht_bare_destroy(table);
}

static void sparse_churn(size_t capacity) {
    ht_config_t cfg = {.initial_capacity = capacity, .max_load_factor = .97,
                       .min_load_factor = 0};
    ht_bare_t *table = ht_bare_create(&cfg, NULL);
    assert(table && table->capacity == capacity);
    uint64_t hashes[32];
    bool live[32];
    for (uint32_t i = 0; i < 32; ++i) {
        hashes[i] = 2 + 61 * i;
        live[i] = true;
        assert(ht_bare_insert(table, hashes[i], i));
    }
    size_t previous_cursor = table->zombie_cursor;
    bool advanced = false;
    for (uint32_t i = 0; i < 5000; ++i) {
        uint32_t value = i % 32;
        assert(ht_bare_remove_val(table, hashes[value], value));
        live[value] = false;
        assert(ht_bare_insert(table, hashes[value], value));
        live[value] = true;
        assert(table->capacity == capacity);
        assert(table->zombie_cursor < capacity);
        if (table->zombie_cursor != previous_cursor) advanced = true;
        previous_cursor = table->zombie_cursor;
        if (i % 97 == 0) {
            assert(table->size <= capacity / 16 &&
                   table->size + table->tombstone_cnt <= capacity / 8);
            check_state(table, hashes, live, 32);
        }
    }
    assert(advanced);
    check_state(table, hashes, live, 32);
    ht_bare_destroy(table);
}

static void dense_collision_churn(void) {
    const size_t capacity = 1024;
    const uint32_t count = 128;
    ht_config_t cfg = {.initial_capacity = capacity, .max_load_factor = .85,
                       .min_load_factor = 0, .max_probe_dist = 0};
    ht_bare_t *table = ht_bare_create(&cfg, NULL);
    assert(table && table->capacity == capacity);
    uint64_t hashes[count];
    bool live[count];
    for (uint32_t i = 0; i < count; ++i) {
        hashes[i] = 2;
        live[i] = true;
        assert(ht_bare_insert(table, 2, i));
    }
    assert(table->size > capacity / 16);
    for (uint32_t i = 0; i < 3000; ++i) {
        uint32_t value = i % count;
        assert(ht_bare_remove_val(table, 2, value));
        live[value] = false;
        assert(ht_bare_insert(table, 2, value));
        live[value] = true;
        if (i % 97 == 0) check_state(table, hashes, live, count);
    }
    check_state(table, hashes, live, count);
    ht_bare_destroy(table);
}

int main(int argc, char **argv) {
    size_t operations = argc > 1 ? (size_t)strtoull(argv[1], NULL, 10) : 10000;
    assert(operations > 0);
    wrapped_prefix();
    pushing_boundary(128);
    pushing_boundary(1024);
    shrinking_churn();
    sparse_churn(1024);
    sparse_churn(4096);
    dense_collision_churn();
    for (size_t capacity = 4; capacity <= 512; capacity *= 2) {
        churn(capacity, 0, false, operations);
        churn(capacity, 2, true, operations);
    }
    puts("Zombie intermediate-state regressions passed");
    return 0;
}
