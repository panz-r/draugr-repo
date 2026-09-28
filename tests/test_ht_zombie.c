#include "draugr/ht_internal.h"
#include "draugr/arena.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>

#ifdef DRAUGR_HT_ARENA_FAULT_TESTS
static size_t arena_fault_at, arena_attempts, arena_outstanding, arena_directory_attempt;
static bool arena_poison;
void *__real_arena_alloc_aligned(struct arena *, size_t, size_t);
void __real_arena_free_aligned(struct arena *, void *);
void *__wrap_arena_alloc_aligned(struct arena *a, size_t bytes, size_t alignment) {
    assert(alignment != 0 && (alignment & (alignment - 1)) == 0);
    ++arena_attempts;
    if (arena_directory_attempt && arena_attempts == arena_directory_attempt)
        assert(alignment >= _Alignof(uint64_t));
    if (arena_directory_attempt && arena_attempts == arena_directory_attempt + 1)
        assert(alignment >= _Alignof(uint32_t));
    if (arena_attempts == arena_fault_at) return NULL;
    void *p = __real_arena_alloc_aligned(a, bytes, alignment);
    if (p) {
        assert(((uintptr_t)p & (alignment - 1)) == 0);
        ++arena_outstanding;
        if (arena_poison) memset(p, 0xa5, bytes);
    }
    return p;
}
void __wrap_arena_free_aligned(struct arena *a, void *p) {
    if (p) {
        assert(arena_outstanding);
        --arena_outstanding;
    }
    __real_arena_free_aligned(a, p);
}

static void arena_growth_preflight(void) {
    for (size_t failure = 1; failure <= 2; ++failure) {
        struct arena *a = arena_create(4096);
        assert(a);
        ht_config_t cfg = {.initial_capacity = 4096, .max_load_factor = .75};
        ht_bare_t *b = ht_bare_create(&cfg, a);
        assert(b);
        for (uint32_t i = 0; i < 3072; ++i)
            assert(ht_bare_insert(b, i + 2, i));
        size_t outstanding = arena_outstanding;
        uint32_t credit = b->shrink_countdown;
        ht_work_reset();
        for (unsigned attempt = 0; attempt < 256; ++attempt) {
            arena_directory_attempt = arena_attempts + 1;
            arena_fault_at = arena_attempts + failure;
            assert(!ht_bare_insert(b, 3074, 3072));
            assert(b->capacity == 4096 && b->size == 3072);
            assert(b->shrink_countdown == credit);
            assert(arena_outstanding == outstanding);
            assert(ht_work_read().rebuild_visits == 0);
        }
        arena_fault_at = 0;
        arena_directory_attempt = arena_attempts + 1;
        arena_poison = true; /* Supplied plan must be cleared before reading. */
        assert(ht_bare_insert(b, 3074, 3072));
        arena_poison = false;
        arena_directory_attempt = 0;
        assert(b->capacity == 8192 && b->size == 3073);
        assert(ht_bare_check_invariants(b) == NULL);
        for (uint32_t i = 0; i <= 3072; ++i) {
            uint32_t value;
            assert(ht_bare_find(b, i + 2, &value) && value == i);
        }
        ht_bare_destroy(b);
        assert(arena_outstanding == 0);
        arena_destroy(a);
    }
}
#endif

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

/* SplitMix's bijective finalizer avoids accidentally biasing home bits. */
static uint64_t mixed_hash(uint64_t key) {
    key = (key ^ (key >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    key = (key ^ (key >> 27)) * UINT64_C(0x94d049bb133111eb);
    return key ^ (key >> 31);
}
static uint64_t matrix_hash(const void *key, size_t length, void *context) {
    (void)length; (void)context;
    return mixed_hash(*(const uint64_t *)key);
}

#ifdef DRAUGR_HT_WORK_COUNTERS
static uint64_t work_total(ht_work_counters_t w) {
    return w.probes + w.zombie_prefix + w.zombie_process +
        w.zombie_lookahead + w.zombie_writes + w.primitive_probes +
        w.rebuild_visits + w.rebuild_stash_probes + w.clear_directory_slots +
        w.spill_moves + w.spill_copies +
        w.metadata_visits + w.metadata_moves + w.metadata_initializations;
}

static void empty_aux_delete_maintenance(void) {
    for (size_t capacity = 4096; capacity <= 65536; capacity *= 16) {
        for (unsigned mode = 0; mode < 5; ++mode) {
            /* Embedded/external bulk, final single, spill-only, real shrink. */
            ht_config_t cfg = {.initial_capacity = capacity,
                .max_load_factor = .75, .min_load_factor = .2};
            ht_table_t *t = ht_create(&cfg, matrix_hash, NULL, NULL);
            assert(t);
            uint32_t value = 7;
            unsigned count = mode == 0 ? 64 : 65;
            uint64_t hash = mode == 3 ? 0 : 42;
            for (unsigned i = 0; i < count; ++i) {
                const char *key = mode == 2 && i == 64 ? "z" : "k";
                assert(ht_insert_with_hash(t, hash, key, 1, &value,
                                           sizeof(value)) == HT_INSERT_OK);
            }
            if (mode == 2) {
                assert(ht_remove_with_hash(t, hash, "k", 1) == 64);
                assert(t->entry_compact && !t->entries_in_block);
            }
            if (mode != 0) assert(!t->entries_in_block);
            if (mode == 4) t->bare.shrink_countdown = 1;
            uint32_t credit = t->bare.shrink_countdown;
            uint32_t cursor = t->bare.zombie_cursor;
            uint8_t *block = ht_table_block(t);
            ht_work_reset();
            if (mode == 2)
                assert(ht_remove_kv_one_with_hash(t, hash, "z", 1,
                                                  &value, sizeof(value)));
            else
                assert(ht_remove_with_hash(t, hash, "k", 1) == count);
            ht_work_counters_t work = ht_work_read();
            assert(t->bare.size == 0 && t->entries_in_block &&
                   !t->entry_compact && bare_spill_is_in_block(&t->bare));
            assert(work.zombie_steps == (mode < 3 ? 1u : 0u));
            if (mode == 4) {
                assert(t->bare.capacity == 64 && work.rebuild_visits == 64 &&
                       t->bare.shrink_countdown == 16 && t->bare.zombie_cursor == 0);
            } else {
                assert(t->bare.capacity == capacity && ht_table_block(t) == block &&
                       work.rebuild_visits == 0 && work.clear_directory_slots == 0);
                unsigned removed = mode == 2 ? 1 : count;
                assert(t->bare.shrink_countdown == credit - (mode == 3 ? 0 : removed));
                assert(t->bare.zombie_cursor ==
                       (mode == 3 ? cursor : (cursor + 24) % capacity));
                /* Fixed-size fixtures must not introduce a directory sweep. */
                assert(work_total(work) < 1024);
            }
            assert(ht_check_invariants(t) == NULL);
            ht_work_reset();
            assert(ht_remove_with_hash(t, hash, "missing", 7) == 0);
            assert(ht_work_read().zombie_steps == 0);
            assert(ht_insert_with_hash(t, 42, "again", 5, &value,
                                       sizeof(value)) == HT_INSERT_OK);
            assert(ht_find_with_hash(t, 42, "again", 5, NULL) != NULL);
            assert(ht_remove_with_hash(t, 42, "again", 5) == 1);
            assert(ht_check_invariants(t) == NULL);
            ht_destroy(t);
        }
    }
}

static void clear_directory_work(void) {
    for (unsigned high = 0; high < 2; ++high) {
        for (size_t capacity = 4096; capacity <= 1048576; capacity *= 16) {
            for (unsigned mode = 0; mode < 6; ++mode) {
                /* Empty, spill-only, main, tombstone-only, mixed, compacting. */
                struct arena *arena = arena_create(4096);
                assert(arena);
                ht_config_t cfg = {.initial_capacity = capacity,
                    .max_load_factor = .75, .max_probe_dist = 1};
                ht_table_t *t = high ? ht_create_with_arena(
                    &cfg, matrix_hash, NULL, NULL, arena) : NULL;
                assert(!high || t);
                ht_bare_t *b = high ? &t->bare : ht_bare_create(&cfg, arena);
                assert(b);
                /* A second owner must survive this table's clear. */
                ht_bare_t *other = ht_bare_create(&cfg, arena);
                assert(other && ht_bare_insert(other, 0, 777));
                if (mode == 2 || mode == 3 || mode == 4) {
                    for (uint32_t i = 0; i < 8; ++i) {
                        if (high) assert(ht_insert_with_hash(t, 2, &i, sizeof(i),
                            &i, sizeof(i)) == HT_INSERT_OK);
                        else assert(ht_bare_insert(b, 2, i));
                    }
                    if (mode == 3) {
                        for (uint32_t i = 0; i < 8; ++i) {
                            if (high) assert(ht_remove_with_hash(t, 2, &i, sizeof(i)) == 1);
                            else assert(ht_bare_remove_val(b, 2, i));
                        }
                        assert(b->size == 0 && b->tombstone_cnt != 0);
                    }
                }
                if (mode == 1 || mode == 4 || mode == 5) {
                    for (uint32_t i = 0; i < 256; ++i) {
                        if (high) assert(ht_insert_with_hash(t, 0, &i, sizeof(i),
                            &i, sizeof(i)) == HT_INSERT_OK);
                        else assert(ht_bare_insert(b, 0, i));
                    }
                    if (mode == 5) {
                        for (uint32_t i = 0; i < 192; ++i) {
                            if (high) assert(ht_remove_with_hash(t, 0, &i, sizeof(i)) == 1);
                            else assert(ht_bare_remove_val(b, 0, i));
                        }
                        if (high) assert(t->entry_compact);
                    }
                }
                b->shrink_countdown = 1;
                b->zombie_cursor = capacity - 1;
                for (unsigned pass = 0; pass < 2; ++pass) {
                    uint64_t epoch = b->mutation_epoch;
                    size_t expected = b->tombstone_cnt ||
                        b->size != b->spill_len + b->overflow_len ? capacity : 0;
                    ht_work_reset();
                    if (high) ht_clear(t); else ht_bare_clear(b);
                    assert(ht_work_read().clear_directory_slots == expected);
                    assert(b->capacity == capacity && b->size == 0 &&
                        b->tombstone_cnt == 0 && b->zombie_cursor == 0 &&
                        b->shrink_countdown == capacity / 4 &&
                        b->mutation_epoch == epoch + 1 && !b->overflow_block);
                    if (high) assert(t->entries_in_block && !t->entry_compact);
                    assert(high ? !ht_check_invariants(t) : !ht_bare_check_invariants(b));
                    uint32_t value;
                    assert(ht_bare_find(other, 0, &value) && value == 777);
                }
                uint32_t key = 123;
                if (high) {
                    assert(ht_insert_with_hash(t, 3, &key, sizeof(key), &key,
                                               sizeof(key)) == HT_INSERT_OK);
                    const uint32_t *found = ht_find_with_hash(t, 3, &key, sizeof(key), NULL);
                    assert(found && *found == key);
                    ht_destroy(t);
                } else {
                    uint32_t value;
                    assert(ht_bare_insert(b, 3, key));
                    assert(ht_bare_find(b, 3, &value) && value == key);
                    ht_bare_destroy(b);
                }
                ht_bare_destroy(other);
                arena_destroy(arena);
            }
        }
    }
}

static void spill_only_repack_work(void) {
    for (unsigned high = 0; high < 2; ++high) {
        for (size_t capacity = 4096; capacity <= 65536; capacity *= 4) {
            ht_config_t cfg = {.initial_capacity = 4096, .max_load_factor = .75};
            ht_table_t *t = high ? ht_create(&cfg, matrix_hash, NULL, NULL) : NULL;
            assert(!high || t);
            ht_bare_t *b = high ? &t->bare : ht_bare_create(&cfg, NULL);
            assert(b);
            /* Retired main tombstones must not prevent the empty-source path. */
            uint32_t key = 0;
            if (high) {
                assert(ht_insert_with_hash(t, 2, &key, 4, &key, 4) == HT_INSERT_OK);
                assert(ht_remove_with_hash(t, 2, &key, 4) == 1);
            } else {
                assert(ht_bare_insert(b, 2, key));
                assert(ht_bare_remove_val(b, 2, key));
            }
            assert(b->tombstone_cnt && !b->size);
            size_t count = capacity * 3 / 4;
            bool *seen = calloc(count, sizeof(*seen));
            assert(seen);
            for (key = 0; key < count; ++key) {
                if (high) assert(ht_insert_with_hash(t, key % 2, &key, 4,
                                                     &key, 4) == HT_INSERT_OK);
                else assert(ht_bare_insert(b, key % 2, key));
            }
            for (unsigned pass = 0; pass < 2; ++pass) {
                ht_work_reset();
                assert(high ? ht_repack(t, .75) : ht_bare_repack(b, .75));
                ht_work_counters_t work = ht_work_read();
                size_t primitives = (capacity + 11) / 12;
                assert(work.rebuild_visits == capacity + primitives);
                assert(work.rebuild_stash_probes == 0);
                assert(b->size == count && b->capacity == capacity &&
                       b->spill_len == count && b->overflow_len == 0 &&
                       b->tombstone_cnt == primitives && b->zombie_cursor == 0 &&
                       b->shrink_countdown == capacity / 4);
                for (size_t i = 0; i < capacity; ++i) {
                    if (i % 12 == 0)
                        assert(hpd_tomb(b->hash_pd[i]) && bare_tomb_home(b, i) == i);
                    else assert(hpd_empty(b->hash_pd[i]));
                }
                assert(high ? !ht_check_invariants(t) : !ht_bare_check_invariants(b));
                memset(seen, 0, count * sizeof(*seen));
                ht_iter_t iter = high ? ht_iter_begin(t) : ht_bare_iter_begin(b);
                for (key = 0; key < count; ++key) {
                    if (high) {
                        const void *k, *v;
                        size_t kl, vl;
                        assert(ht_iter_next(t, &iter, &k, &kl, &v, &vl));
                        uint32_t observed;
                        assert(kl == 4 && vl == 4);
                        memcpy(&observed, k, 4);
                        assert(observed < count && !seen[observed] && !memcmp(k, v, 4));
                        seen[observed] = true;
                    } else {
                        uint64_t hash;
                        uint32_t value;
                        assert(ht_bare_iter_next(b, &iter, &hash, &value));
                        assert(value < count && !seen[value] && hash == value % 2);
                        seen[value] = true;
                    }
                }
                assert(high ? !ht_iter_next(t, &iter, NULL, NULL, NULL, NULL) :
                              !ht_bare_iter_next(b, &iter, NULL, NULL));
            }
            free(seen);
            if (high) ht_destroy(t); else ht_bare_destroy(b);
        }
    }
}

static void planned_stash_work(void) {
    for (unsigned high = 0; high < 2; ++high) {
        for (size_t capacity = 4096; capacity <= 65536; capacity *= 4) {
            for (unsigned mode = 0; mode < 5; ++mode) {
                /* Sequential, disabled stash, wrapped, empty, shared home. */
                ht_config_t cfg = {.initial_capacity = capacity,
                    .max_load_factor = .75};
                ht_table_t *t = high ? ht_create(&cfg, matrix_hash, NULL, NULL) : NULL;
                assert(!high || t);
                ht_bare_t *b = high ? &t->bare : ht_bare_create(&cfg, NULL);
                assert(b);
                size_t count = mode == 3 ? 0 : mode == 4 ? 96 : capacity * 3 / 4;
                /* Initially keep everything in main. Enable stash only for
                 * rebuilding, so an increasing tail follows exhausted quotas. */
                for (uint32_t i = 0; i < count; ++i) {
                    uint64_t hash = mode == 4 ? 2 :
                        mode == 2 ? (i + capacity - 128) : i + 2;
                    if (high)
                        assert(ht_insert_with_hash(t, hash, &i, sizeof(i),
                                                   &i, sizeof(i)) == HT_INSERT_OK);
                    else assert(ht_bare_insert(b, hash, i));
                }
                b->max_probe_dist = mode == 1 ? 0 : 1;
                for (unsigned pass = 0; pass < 2; ++pass) {
                    ht_work_reset();
                    assert(high ? ht_repack(t, .75) : ht_bare_repack(b, .75));
                    ht_work_counters_t work = ht_work_read();
                    assert(b->size == count);
                    assert(work.rebuild_stash_probes <= HT_OVERFLOW_STASH_CAP * count);
                    if (mode == 1 || mode == 3) {
                        assert(b->overflow_len == 0 && work.rebuild_stash_probes == 0);
                    } else {
                        assert(b->overflow_len == 32);
                        assert(work.rebuild_stash_probes > 0);
                    }
                    assert(high ? !ht_check_invariants(t) : !ht_bare_check_invariants(b));
                    for (uint32_t i = 0; i < count; ++i) {
                        uint64_t hash = mode == 4 ? 2 :
                            mode == 2 ? (i + capacity - 128) : i + 2;
                        if (high) {
                            size_t length;
                            const uint32_t *value = ht_find_with_hash(t, hash, &i, sizeof(i), &length);
                            assert(value && length == sizeof(i) && *value == i);
                        } else if (mode == 4) {
                            match_t match = {.value = i};
                            ht_bare_find_all(b, hash, match_value, &match);
                            assert(match.matches == 1);
                        } else {
                            uint32_t value;
                            assert(ht_bare_find(b, hash, &value) && value == i);
                        }
                    }
                }
                if (high) ht_destroy(t); else ht_bare_destroy(b);
            }
        }
    }
}

static void bulk_remove_probe_work(void) {
    for (unsigned wrapped = 0; wrapped < 2; ++wrapped) {
        for (unsigned stash = 0; stash < 2; ++stash) {
            ht_config_t cfg = {.initial_capacity = 64, .max_load_factor = .9,
                .min_load_factor = 0, .max_probe_dist = stash ? 1 : 0};
            ht_bare_t *b = ht_bare_create(&cfg, NULL);
            assert(b);
            uint64_t hash = wrapped ? 60 : 2;
            for (uint32_t i = 0; i < 48; ++i)
                assert(ht_bare_insert(b, hash + (i % 2) * 64, i));
            assert(b->capacity == 64);
            if (stash) assert(b->overflow_len != 0);
            /* Count the original search path once, including its terminating
             * word, plus the independent packed overflow scan. */
            uint64_t expected = b->overflow_len;
            for (size_t distance = 0; distance < b->capacity; ++distance) {
                size_t slot = (hash + distance) & (b->capacity - 1);
                uint64_t word = b->hash_pd[slot];
                ++expected;
                if (hpd_empty(word) || (hpd_live(word) &&
                    hpd_distance(word, slot, b->capacity) < distance)) break;
            }
            ht_work_reset();
            assert(ht_bare_remove(b, hash) == 24);
            assert(ht_work_read().probes == expected);
            assert(b->size == 24 && !ht_bare_check_invariants(b));
            bool seen[48] = {false};
            ht_iter_t iter = ht_bare_iter_begin(b);
            uint64_t found_hash;
            uint32_t value;
            size_t count = 0;
            while (ht_bare_iter_next(b, &iter, &found_hash, &value)) {
                assert(found_hash == hash + 64 && value < 48 && value % 2);
                assert(!seen[value]); seen[value] = true; ++count;
            }
            assert(count == 24);
            ht_bare_destroy(b);
        }
    }
}

static void spill_drain_work(void) {
    for (size_t count = 1024; count <= 4096; count *= 2) {
        ht_config_t cfg = {.initial_capacity = 4096,
            .max_load_factor = .75, .min_load_factor = 0};
        ht_bare_t *bare = ht_bare_create(&cfg, NULL);
        ht_table_t *table = ht_create(&cfg, matrix_hash, NULL, NULL);
        assert(bare && table);
        uint64_t key = 0;
        for (size_t i = 0; i < count; ++i) {
            assert(ht_bare_insert(bare, 0, 7));
            assert(ht_insert_with_hash(table, 0, &key, sizeof(key),
                &key, sizeof(key)) == HT_INSERT_OK);
        }
        ht_work_reset();
        for (size_t i = 0; i < count; ++i) {
            assert(ht_bare_remove_val(bare, 0, 7));
            assert(ht_remove_kv_one_with_hash(table, 0, &key, sizeof(key),
                &key, sizeof(key)));
            if (bare->spill_len < bare->spill_cap) {
                assert(bare_spill_hash_pd(bare)[bare->spill_len] == HASH_EMPTY);
                assert(bare_spill_vals(bare)[bare->spill_len] == VAL_NONE);
            }
        }
        ht_work_counters_t work = ht_work_read();
        assert(work.spill_moves <= 2 * count);
        assert(work.spill_copies <= 2 * count);
        assert(work.rebuild_visits == 0);
        assert(work.zombie_steps == 0);
        assert(bare->size == 0 && ht_size(table) == 0);
        assert(!ht_bare_check_invariants(bare));
        assert(!ht_check_invariants(table));
        ht_bare_destroy(bare);
        ht_destroy(table);
    }
}

static void metadata_growth_work(void) {
    ht_config_t cfg = {.initial_capacity = 64, .max_load_factor = .75};
    ht_table_t *t = ht_create(&cfg, matrix_hash, NULL, NULL);
    assert(t);
    for (uint64_t key = 0; key < 64; ++key)
        assert(ht_insert_with_hash(t, 0, &key, 8, &key, 8) == HT_INSERT_OK);
    uint64_t key = 64;
    ht_work_reset();
    assert(ht_insert_with_hash(t, 0, &key, 8, &key, 8) == HT_INSERT_OK);
    ht_work_counters_t w = ht_work_read();
    assert(t->entry_cap == 128 && w.metadata_moves == 64);
    assert(w.metadata_initializations == 128);
    for (key = 65; key < 128; ++key)
        assert(ht_insert_with_hash(t, 0, &key, 8, &key, 8) == HT_INSERT_OK);
    ht_work_reset();
    key = 128;
    assert(ht_insert_with_hash(t, 0, &key, 8, &key, 8) == HT_INSERT_OK);
    w = ht_work_read();
    assert(t->entry_cap == 256 && w.metadata_moves == 128);
    assert(w.metadata_initializations == 128);
    assert(!ht_check_invariants(t));
    ht_destroy(t);

    /* Growth/shrink cycles exercise relocation credits, not merely fixed-size
     * hover. Include initial potential when bounding a measured sequence. */
    for (unsigned spill = 0; spill < 2; ++spill) {
        cfg.min_load_factor = .20;
        t = ht_create(&cfg, matrix_hash, NULL, NULL);
        assert(t);
        size_t inserts = 0, removals = 0, mutations = 0;
        ht_work_reset();
        for (unsigned cycle = 0; cycle < 8; ++cycle) {
            size_t peak = ((size_t)64 << (cycle % 5)) + 1;
            for (key = 0; key < peak; ++key) {
                assert(ht_insert_with_hash(t, spill ? 0 : mixed_hash(key + 2),
                    &key, 8, &key, 8) == HT_INSERT_OK);
                ++inserts; ++mutations;
            }
            for (key = 1; key < peak; ++key) {
                assert(ht_remove_with_hash(t, spill ? 0 : mixed_hash(key + 2),
                    &key, 8) == 1);
                ++removals; ++mutations;
            }
            key = 0;
            for (size_t tick = 0; tick < 2 * peak; ++tick) {
                assert(ht_upsert_with_hash(t, spill ? 0 : mixed_hash(key + 2),
                    &key, 8, &key, 8) == HT_INSERT_UPDATE);
                ++mutations;
            }
            assert(t->entries_in_block);
            assert(ht_remove_with_hash(t, spill ? 0 : mixed_hash(key + 2),
                &key, 8) == 1);
            ++removals; ++mutations;
            assert(!ht_check_invariants(t));
        }
        w = ht_work_read();
        assert(w.metadata_moves + w.metadata_initializations <=
            16 * (64 + inserts + removals));
        assert(w.metadata_visits <= 8 * mutations + removals);
        assert(w.rebuild_visits <= 128 * (64 + inserts + removals));
        if (spill) assert(w.rebuild_visits == 0);
        ht_destroy(t);
    }
}

static void empty_directory_work(void) {
    uint64_t expected_repack[3] = {0};
    assert(ht_bare_iter_begin(NULL).idx == 0 && ht_iter_begin(NULL).idx == 0);
    for (size_t capacity = 4096; capacity <= (1u << 20); capacity *= 256) {
        for (unsigned lanes = 0; lanes < 3; ++lanes) {
            ht_config_t cfg = {.initial_capacity = capacity,
                .max_load_factor = .75, .max_probe_dist = 1};
            ht_bare_t *b = ht_bare_create(&cfg, NULL);
            assert(b);
            if (lanes != 1) assert(ht_bare_insert(b, 0, 100));
            if (lanes != 0) {
                for (uint32_t v = 0; v < 8; ++v) assert(ht_bare_insert(b, 2, v));
                /* Leave only overflow entries; no maintenance repatriates them. */
                for (;;) {
                    bool removed = false;
                    for (size_t slot = 0; slot < b->capacity; ++slot) {
                        if (!hpd_live(b->hash_pd[slot])) continue;
                        uint32_t v = b->vals[slot];
                        assert(ht_bare_remove_val(b, 2, v));
                        removed = true;
                        break;
                    }
                    if (!removed) break;
                }
                assert(b->overflow_len > 0 && b->tombstone_cnt > 0);
            }
            ht_work_reset();
            ht_iter_t iter = ht_bare_iter_begin(b);
            uint32_t value;
            uint64_t hash;
            size_t count = 0;
            while (ht_bare_iter_next(b, &iter, &hash, &value)) ++count;
            assert(count == b->size && ht_work_read().iterator_main_visits == 0);
            ht_work_reset();
            assert(ht_bare_repack(b, .75));
            uint64_t visits = ht_work_read().rebuild_visits;
            if (capacity == 4096) expected_repack[lanes] = visits;
            else assert(visits == expected_repack[lanes]);
            iter = ht_bare_iter_begin(b);
            size_t remaining = 0;
            while (ht_bare_iter_next(b, &iter, &hash, &value)) {
                assert((hash == 0 && value == 100) || (hash == 2 && value < 8));
                ++remaining;
            }
            assert(remaining == count && !ht_bare_check_invariants(b));
            assert(ht_bare_insert(b, 3, 200));
            assert(ht_bare_find(b, 3, &value) && value == 200);
            ht_bare_destroy(b);
        }
        ht_config_t cfg = {.initial_capacity = capacity, .max_load_factor = .75};
        ht_table_t *t = ht_create(&cfg, matrix_hash, NULL, NULL);
        assert(t);
        uint64_t key = 1;
        assert(ht_insert_with_hash(t, 0, &key, 8, &key, 8) == HT_INSERT_OK);
        ht_work_reset();
        ht_iter_t iter = ht_iter_begin(t);
        const void *value;
        assert(ht_iter_next(t, &iter, NULL, NULL, &value, NULL));
        assert(*(const uint64_t *)value == key);
        assert(!ht_iter_next(t, &iter, NULL, NULL, NULL, NULL));
        assert(ht_work_read().iterator_main_visits == 0);
        ht_work_reset();
        assert(ht_repack(t, .75));
        assert(ht_work_read().rebuild_visits == expected_repack[0]);
        assert(!ht_check_invariants(t));
        ht_destroy(t);
    }
}

typedef struct {
    ht_bare_t *bare;
    ht_table_t *table;
    size_t calls;
} empty_lane_callback_t;

static bool empty_lane_clear_bare(uint32_t value, void *opaque) {
    (void)value;
    empty_lane_callback_t *ctx = opaque;
    ++ctx->calls;
    ht_bare_clear(ctx->bare);
    return true;
}

static bool empty_lane_clear_table(const void *key, size_t key_len,
                                    const void *value, size_t value_len,
                                    void *opaque) {
    (void)key; (void)key_len; (void)value; (void)value_len;
    empty_lane_callback_t *ctx = opaque;
    ++ctx->calls;
    ht_clear(ctx->table);
    return true;
}

static void empty_main_search_work(void) {
    for (unsigned high = 0; high < 2; ++high) {
        for (size_t capacity = 4096; capacity <= 65536; capacity *= 16) {
            ht_config_t cfg = {.initial_capacity = capacity, .max_load_factor = .97};
            ht_table_t *t = high ? ht_create(&cfg, matrix_hash, NULL, NULL) : NULL;
            assert(!high || t);
            ht_bare_t *b = high ? &t->bare : ht_bare_create(&cfg, NULL);
            assert(b);
            uint32_t key = 7;
            for (uint32_t i = 0; i < 1024; ++i) {
                if (high) assert(ht_insert_with_hash(t, 2, &key, sizeof(key),
                                                     &i, sizeof(i)) == HT_INSERT_OK);
                else assert(ht_bare_insert(b, 2, i));
            }
            assert((high ? ht_remove_with_hash(t, 2, &key, sizeof(key)) :
                           ht_bare_remove(b, 2)) == 1024);
            assert(b->size == 0 && b->tombstone_cnt > 0);
            ht_bare_t before = *b;
            ht_work_reset();
            for (unsigned repeat = 0; repeat < 16; ++repeat) {
                match_t match = {.value = 7};
                ht_bare_find_all(b, 2, match_value, &match);
                assert(match.matches == 0);
                uint32_t output = 99;
                assert(!ht_bare_find(b, 2, &output) && output == 99);
                if (high) {
                    size_t length = 99;
                    assert(!ht_find_with_hash(t, 2, &key, sizeof(key), &length));
                    assert(length == 99);
                    assert(!ht_find_kv_with_hash(t, 2, &key, sizeof(key),
                                                &key, sizeof(key), NULL));
                    assert(!ht_remove_with_hash(t, 2, &key, sizeof(key)));
                    assert(!ht_remove_kv_with_hash(t, 2, &key, sizeof(key),
                                                   &key, sizeof(key)));
                    assert(!ht_remove_kv_one_with_hash(t, 2, &key, sizeof(key),
                                                       &key, sizeof(key)));
                } else {
                    assert(!ht_bare_remove(b, 2));
                    assert(!ht_bare_remove_val(b, 2, key));
                }
            }
            ht_work_counters_t work = ht_work_read();
            /* The zero-main-probe optimization failed the paired churn gate.
             * Keep correctness and one-lap bounds without requiring that
             * rejected hot-path dispatch. Misses must not reclaim storage. */
            assert(work.probes <= 128 * capacity && work.zombie_steps == 0 &&
                   work.rebuild_visits == 0 && work.metadata_visits == 0);
            assert(memcmp(&before, b, sizeof(before)) == 0);
            if (high) {
                assert(!ht_check_invariants(t));
                ht_destroy(t);
            } else {
                assert(!ht_bare_check_invariants(b));
                ht_bare_destroy(b);
            }
        }
        for (unsigned lanes = 0; lanes < 3; ++lanes) {
            ht_config_t cfg = {.initial_capacity = 4096, .max_load_factor = .75,
                               .max_probe_dist = 1};
            ht_table_t *t = high ? ht_create(&cfg, matrix_hash, NULL, NULL) : NULL;
            assert(!high || t);
            ht_bare_t *b = high ? &t->bare : ht_bare_create(&cfg, NULL);
            assert(b);
            if (lanes != 0) {
                uint32_t key = 100;
                if (high) assert(ht_insert_with_hash(t, 0, &key, sizeof(key),
                                                     &key, sizeof(key)) == HT_INSERT_OK);
                else assert(ht_bare_insert(b, 0, key));
            }
            if (lanes != 1) {
                for (uint32_t i = 0; i < 8; ++i) {
                    if (high) assert(ht_insert_with_hash(t, 2, &i, sizeof(i),
                                                         &i, sizeof(i)) == HT_INSERT_OK);
                    else assert(ht_bare_insert(b, 2, i));
                }
                for (size_t slot = 0; slot < b->capacity;) {
                    if (!hpd_live(b->hash_pd[slot])) { ++slot; continue; }
                    uint32_t value = b->vals[slot];
                    if (high) {
                        uint32_t key;
                        memcpy(&key, ht_entry_key(&t->entries[value]), sizeof(key));
                        assert(ht_remove_with_hash(t, 2, &key, sizeof(key)) == 1);
                    } else assert(ht_bare_remove_val(b, 2, value));
                    slot = 0; /* Maintenance can relocate surviving main records. */
                }
                assert(b->overflow_len > 1);
            }
            assert(b->size == b->spill_len + b->overflow_len);
            ht_work_reset();
            assert(!ht_bare_find(b, 3, NULL));
            assert(ht_work_read().probes <= b->capacity + b->overflow_len);
            if (lanes != 1) {
                /* Every surviving key is in overflow. Updates must not mistake
                 * an empty main lane for an absent key and add a duplicate. */
                uint32_t key = 7, value = 70;
                if (high) {
                    size_t size = ht_size(t), length = 0;
                    assert(ht_upsert_with_hash(t, 2, &key, sizeof(key), &value,
                                               sizeof(value)) == HT_INSERT_UPDATE);
                    assert(ht_unsert_with_hash(t, 2, &key, sizeof(key), &value,
                                               sizeof(value)) == HT_INSERT_UPDATE);
                    bool ok = false;
                    assert(ht_inc_with_hash(t, 2, &key, sizeof(key), 5, &ok) == 5 && ok);
                    const void *found = ht_find_with_hash(t, 2, &key, sizeof(key), &length);
                    int64_t expected = 5;
                    assert(found && length == sizeof(expected) && !memcmp(found, &expected, length));
                    assert(ht_size(t) == size);
                    assert(ht_remove_kv_one_with_hash(t, 2, &key, sizeof(key),
                                                       &expected, sizeof(expected)));
                } else {
                    match_t match = {.value = key};
                    ht_bare_find_all(b, 2, match_value, &match);
                    assert(match.matches == 1);
                    assert(ht_bare_remove_val(b, 2, key));
                }
            }
            uint32_t key = 200;
            if (high) {
                assert(ht_insert_with_hash(t, 3, &key, sizeof(key), &key,
                                           sizeof(key)) == HT_INSERT_OK);
                assert(ht_find_with_hash(t, 3, &key, sizeof(key), NULL));
                assert(ht_remove_with_hash(t, 3, &key, sizeof(key)) == 1);
                assert(!ht_check_invariants(t));
            } else {
                assert(ht_bare_insert(b, 3, key));
                assert(ht_bare_find(b, 3, NULL));
                assert(ht_bare_remove_val(b, 3, key));
                assert(!ht_bare_check_invariants(b));
            }
            empty_lane_callback_t ctx = {.bare = b, .table = t};
            uint64_t hash = lanes == 1 ? 0 : 2;
            size_t clear_slots = b->tombstone_cnt ? b->capacity : 0;
            ht_work_reset();
            if (high) ht_find_all(t, hash, empty_lane_clear_table, &ctx);
            else ht_bare_find_all(b, hash, empty_lane_clear_bare, &ctx);
            assert(ctx.calls == 1 && b->size == 0);
            assert(ht_work_read().clear_directory_slots == clear_slots);
            if (high) ht_destroy(t); else ht_bare_destroy(b);
        }
    }
}

static void resize_credit_work(void) {
    /* A single member at tiny max load needs 128 slots. Resetting eagerly on
     * every erase would turn oscillation into repeated capacity-sized work. */
    for (unsigned high = 0; high < 2; ++high) {
        ht_config_t cfg = {.initial_capacity = high ? 64 : 4,
            .max_load_factor = .01, .min_load_factor = .004};
        ht_table_t *table = high ? ht_create(&cfg, matrix_hash, NULL, NULL) : NULL;
        assert(!high || table);
        ht_bare_t *bare = high ? &table->bare : ht_bare_create(&cfg, NULL);
        assert(bare);
        ht_work_reset();
        for (uint32_t i = 0; i < 1024; ++i) {
            if (high) {
                assert(ht_insert_with_hash(table, 2, &i, sizeof(i), &i,
                    sizeof(i)) == HT_INSERT_OK);
                assert(ht_remove_with_hash(table, 2, &i, sizeof(i)) == 1);
            } else {
                assert(ht_bare_insert(bare, 2, i));
                assert(ht_bare_remove_val(bare, 2, i));
            }
            assert(bare->capacity == (i % 32 == 31 ? (high ? 64u : 4u) : 128u));
            assert(bare->shrink_countdown ==
                (i % 32 == 31 ? bare->capacity / 4 : 31 - i % 32));
        }
        assert(ht_work_read().rebuild_visits < 64 * 1024);
        if (high) ht_destroy(table); else ht_bare_destroy(bare);
    }
}

static double hover_work(size_t capacity, double load, unsigned seed,
                         bool high_level, size_t stash, size_t operations) {
    ht_config_t cfg = {.initial_capacity = capacity, .max_load_factor = load,
        .min_load_factor = 0, .max_probe_dist = stash};
    ht_table_t *table = high_level ? ht_create(&cfg, matrix_hash, NULL, NULL) : NULL;
    assert(!high_level || table);
    ht_bare_t *bare = high_level ? &table->bare : ht_bare_create(&cfg, NULL);
    assert(bare);
    size_t count = (size_t)(load * capacity);
    uint64_t *keys = malloc(count * sizeof(*keys));
    assert(keys);
    uint64_t serial = ((uint64_t)seed + 1) << 40;
    for (size_t i = 0; i < count; ++i) {
        keys[i] = ++serial;
        if (high_level)
            assert(ht_insert(table, &keys[i], sizeof(keys[i]), &keys[i],
                sizeof(keys[i])) == HT_INSERT_OK);
        else assert(ht_bare_insert(bare, mixed_hash(keys[i]), (uint32_t)i));
    }
    ht_work_reset();
    for (size_t op = 0; op < operations; ++op) {
        size_t i = op % count;
        if (high_level) {
            const uint64_t *value = ht_find(table, &keys[i], sizeof(keys[i]), NULL);
            assert(value && *value == keys[i]);
            assert(ht_remove(table, &keys[i], sizeof(keys[i])) == 1);
            keys[i] = ++serial;
            assert(ht_insert(table, &keys[i], sizeof(keys[i]), &keys[i],
                sizeof(keys[i])) == HT_INSERT_OK);
        } else {
            uint32_t value;
            assert(ht_bare_find(bare, mixed_hash(keys[i]), &value) && value == i);
            assert(ht_bare_remove_val(bare, mixed_hash(keys[i]), (uint32_t)i));
            keys[i] = ++serial;
            assert(ht_bare_insert(bare, mixed_hash(keys[i]), (uint32_t)i));
        }
    }
    ht_work_counters_t work = ht_work_read();
    double per_operation = (double)work_total(work) / (3 * operations);
    assert(per_operation <= 128.0 / (1.0 - load));
    assert(bare->capacity == capacity && bare->size == count);
    for (size_t i = 0; i < count; ++i) {
        if (high_level) {
            const uint64_t *value = ht_find(table, &keys[i], sizeof(keys[i]), NULL);
            assert(value && *value == keys[i]);
        } else {
            match_t match = {.value = (uint32_t)i};
            ht_bare_find_all(bare, mixed_hash(keys[i]), match_value, &match);
            assert(match.matches == 1);
        }
    }
    assert(high_level ? !ht_check_invariants(table) : !ht_bare_check_invariants(bare));
    printf("hover,%zu,%.2f,%u,%u,%zu,%zu,%.3f,%" PRIu64 "\n",
        capacity, load, seed, high_level, stash, operations, per_operation,
        work.rebuild_visits);
    free(keys);
    if (high_level) ht_destroy(table); else ht_bare_destroy(bare);
    return per_operation;
}

static void work_matrix(bool extended) {
    const double loads[] = {.50, .75, .90, .95, .97};
    for (unsigned high = 0; high < 2; ++high)
        for (unsigned stash = 0; stash < 2; ++stash)
            for (size_t l = 0; l < sizeof(loads) / sizeof(loads[0]); ++l) {
                double minimum = 1e100, maximum = 0;
                for (size_t cap = 4096; cap <= (extended ? 65536u : 4096u); cap *= 4) {
                    double mean = 0;
                    unsigned seeds = extended ? 8 : 1;
                    for (unsigned seed = 0; seed < seeds; ++seed)
                        mean += hover_work(cap, loads[l], seed, high != 0,
                            stash ? 8 : 0, extended ? 100000 : 2000);
                    mean /= seeds;
                    if (mean < minimum) minimum = mean;
                    if (mean > maximum) maximum = mean;
                }
                assert(maximum <= 2 * minimum);
            }
}
#endif

int main(int argc, char **argv) {
#ifdef DRAUGR_HT_ARENA_FAULT_TESTS
    arena_growth_preflight();
#endif
#ifdef DRAUGR_HT_WORK_COUNTERS
    if (argc == 2 && strcmp(argv[1], "--work-matrix") == 0) {
        work_matrix(true);
        return 0;
    }
    spill_drain_work();
    empty_aux_delete_maintenance();
    planned_stash_work();
    clear_directory_work();
    spill_only_repack_work();
    bulk_remove_probe_work();
    metadata_growth_work();
    empty_directory_work();
    empty_main_search_work();
    resize_credit_work();
    work_matrix(false);
#endif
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
