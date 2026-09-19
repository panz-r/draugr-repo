#if !defined(ECRD_TEST_REGRESSIONS)

#include "draugr/ht_ecrd.h"
#ifdef HT_ECRD_BENCH
#include "../src/ht_ecrd_bench.h"
#endif
#include "../src/ht_ecrd_math.h"
#include "ecrd_directory_pressure_fixture.h"

#if !defined(HT_ECRD_ORACLE_ONLY)
bool __real_ht_bare_remove_val(ht_bare_t *table, uint64_t hash, uint32_t value);
bool __wrap_ht_bare_remove_val(ht_bare_t *table, uint64_t hash, uint32_t value) {
    return ecrd_directory_pressure_after_remove(
        table, __real_ht_bare_remove_val(table, hash, value));
}
#endif

#include <assert.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct { uint64_t key; uint64_t value; } test_entry_t;
#define TEST_COMMON_DECAY_HALF_LIFE_WINDOWS 16U

static double common_decay_candidate_rate(uint64_t cost,
                                          uint32_t event_mass) {
    return (double)cost *
        (((double)event_mass / (double)HT_ECRD_DEMAND_EVENT_UNIT) /
         (2.0 * TEST_COMMON_DECAY_HALF_LIFE_WINDOWS));
}

typedef struct {
    uint64_t key;
    ht_ecrd_remove_reason_t reason;
} disposal_event_t;

typedef struct {
    unsigned reasons[HT_ECRD_REMOVE_INTERNAL_RESET + 1];
    unsigned disposed;
    size_t event_count;
    disposal_event_t events[128];
} test_context_t;

static uint64_t entry_hash(const void *key, size_t key_len, void *ctx) {
    (void)key_len; (void)ctx;
    return *(const uint64_t *)key;
}

static uint64_t collision_hash(const void *key, size_t key_len, void *ctx) {
    (void)key; (void)key_len; (void)ctx;
    return 7;
}

static uint64_t high_bits_hash(const void *key, size_t key_len, void *ctx) {
    (void)key_len; (void)ctx;
    return (*(const uint64_t *)key << 48) | UINT64_C(2);
}

static bool entry_equal(const void *key, size_t key_len, const void *entry,
                        size_t entry_size, void *ctx) {
    (void)key_len; (void)entry_size; (void)ctx;
    return *(const uint64_t *)key == ((const test_entry_t *)entry)->key;
}

static void dispose_entry(void *entry, size_t entry_size,
                          ht_ecrd_remove_reason_t reason, void *ctx) {
    assert(entry_size == sizeof(test_entry_t));
    test_context_t *test = ctx;
    if (test->event_count <
        sizeof(test->events) / sizeof(*test->events)) {
        const test_entry_t *disposed = entry;
        test->events[test->event_count++] =
            (disposal_event_t){disposed->key, reason};
    }
    test->disposed++;
    test->reasons[reason]++;
}

static ht_ecrd_t *make_cache_full(size_t capacity, size_t bytes,
                                  uint64_t window, uint32_t sample,
                                  ht_cache_hash_fn hash,
                                  test_context_t *context) {
    ht_ecrd_config_t config = {
        .capacity = capacity,
        .entry_size = sizeof(test_entry_t),
        .max_bytes = bytes,
        .eviction_sample_steps = capacity > 64 ? 64 :
            (sample ? sample : (uint32_t)capacity),
        .eviction_sample_scores = capacity > 64 ? 64 :
            (sample ? sample : (uint32_t)capacity),
        .max_selection_batches = capacity > 64 ? 1 : (uint32_t)capacity,
        .max_affected_entries_per_admission =
            capacity < 64 ? (uint32_t)capacity : 64,
        .demand_exposure_window_requests = window,
        .hash_fn = hash,
        .eq_fn = entry_equal,
        .dispose_fn = dispose_entry,
        .user_ctx = context,
    };
    return ht_ecrd_create(&config);
}

static ht_ecrd_t *make_cache(size_t capacity, size_t bytes,
                             ht_cache_hash_fn hash,
                             test_context_t *context) {
    return make_cache_full(capacity, bytes, 0, 0, hash, context);
}

static ht_ecrd_value_t value(size_t bytes,
                             uint64_t estimated_cost_reduction_ns) {
    return (ht_ecrd_value_t){
        .external_bytes = bytes,
        .estimated_cost_reduction_ns = estimated_cost_reduction_ns,
    };
}

static ht_ecrd_request_t miss(ht_ecrd_t *cache, uint64_t key,
                              uint64_t generation) {
    ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
    assert(ht_ecrd_get(cache, &key, sizeof(key), generation, &request) == NULL);
    assert(request.kind == HT_ECRD_REQUEST_OPEN_ABSENT);
#ifdef HT_ECRD_DEBUG
    assert(ht_ecrd_debug_validate(cache));
#endif
    return request;
}

static ht_ecrd_put_result_t request_put(ht_ecrd_t *cache,
                                         const test_entry_t *entry,
                                         uint64_t generation,
                                         const ht_ecrd_value_t *metadata) {
    ht_ecrd_request_t request = miss(cache, entry->key, generation);
    ht_ecrd_put_result_t result = ht_ecrd_put(
        cache, &request, entry, sizeof(*entry), metadata, NULL);
#ifdef HT_ECRD_DEBUG
    assert(ht_ecrd_debug_validate(cache));
#endif
    return result;
}

#ifdef HT_ECRD_DEBUG
static ht_ecrd_debug_resident_t debug_resident_for_key(
    ht_ecrd_t *cache, uint64_t key) {
    ht_ecrd_debug_resident_t residents[128];
    ht_ecrd_debug_history_t history[128];
    size_t resident_count = 0, history_count = 0;
    assert(ht_ecrd_debug_snapshot(
        cache, residents, 128, &resident_count, history, 128,
        &history_count));
    for (size_t i = 0; i < resident_count; ++i) {
        const test_entry_t *entry = residents[i].entry;
        if (entry->key == key) return residents[i];
    }
    assert(!"resident key not found");
    return (ht_ecrd_debug_resident_t){0};
}
#endif

static size_t fixed_bytes(size_t capacity, ht_cache_hash_fn hash) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache(capacity, 1024 * 1024, hash, &context);
    assert(cache);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    ht_ecrd_destroy(cache);
    return stats.policy_charged_bytes;
}

static ht_ecrd_t *make_cache_with_external_budget_and_affected_limit(
    size_t capacity, size_t external_budget, uint32_t max_affected_entries,
    test_context_t *context) {
    ht_ecrd_config_t config = {
        .capacity = capacity,
        .entry_size = sizeof(test_entry_t),
        .max_bytes = 1024 * 1024,
        .eviction_sample_steps = (uint32_t)capacity,
        .eviction_sample_scores = (uint32_t)capacity,
        .max_selection_batches = (uint32_t)capacity,
        .max_affected_entries_per_admission = max_affected_entries,
        .demand_exposure_window_requests = 1000,
        .hash_fn = entry_hash,
        .eq_fn = entry_equal,
        .dispose_fn = dispose_entry,
        .user_ctx = context,
    };
    ht_ecrd_t *probe = ht_ecrd_create(&config);
    assert(probe);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(probe, &stats);
    ht_ecrd_destroy(probe);
    assert(stats.policy_charged_bytes <= SIZE_MAX - external_budget);
    config.max_bytes = stats.policy_charged_bytes + external_budget;
    return ht_ecrd_create(&config);
}

static void test_invalid_tokens_and_budget(void) {
    assert(ht_ecrd_create(NULL) == NULL);
    ht_ecrd_config_t invalid = {0};
    assert(ht_ecrd_create(&invalid) == NULL);
    invalid = (ht_ecrd_config_t){
        .capacity = SIZE_MAX, .entry_size = sizeof(test_entry_t),
        .max_bytes = SIZE_MAX, .hash_fn = entry_hash,
    };
    assert(ht_ecrd_create(&invalid) == NULL);

    test_context_t context = {0};
    size_t fixed = fixed_bytes(1, entry_hash);
    ht_ecrd_t *cache = make_cache(1, fixed + 10, entry_hash, &context);
    assert(cache);
    test_entry_t entry = {1, 1};
    ht_ecrd_value_t metadata = value(11, 10);
    ht_ecrd_request_t request = miss(cache, entry.key, 1);
    assert(ht_ecrd_put(cache, NULL, &entry, sizeof(entry), &metadata, NULL) ==
           HT_ECRD_PUT_INVALID);
    test_entry_t wrong_key = {2, 1};
    assert(ht_ecrd_put(cache, &request, &wrong_key, sizeof(wrong_key),
                        &metadata, NULL) == HT_ECRD_PUT_INVALID);
    assert(request.kind == HT_ECRD_REQUEST_OPEN_ABSENT);
    assert(ht_ecrd_put(cache, &request, &entry, sizeof(entry), &metadata,
                        NULL) == HT_ECRD_PUT_TOO_LARGE);
    assert(request.kind == HT_ECRD_REQUEST_CONSUMED);
    ht_ecrd_request_t refault = miss(cache, entry.key, 1);
    assert(refault.history_origin == HT_ECRD_HISTORY_TOO_LARGE);
    assert(ht_ecrd_abandon(cache, &refault));
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.too_large_rejections == 1);
    assert(stats.history_too_large_hits == 1);
    ht_ecrd_destroy(cache);
}

static void test_put_rejection_result_classification(void) {
    assert(ht_ecrd_put_result_is_admission_rejection(
        HT_ECRD_PUT_REJECTED_MAIN_PROTECTION));
    assert(ht_ecrd_put_result_is_admission_rejection(
        HT_ECRD_PUT_REJECTED_FINAL_LOSS));
    assert(ht_ecrd_put_result_is_admission_rejection(
        HT_ECRD_PUT_REJECTED_WORK_BOUND));
    assert(ht_ecrd_put_result_is_admission_rejection(
        HT_ECRD_PUT_REJECTED_NO_FEASIBLE_PLAN));
    assert(ht_ecrd_put_result_is_admission_rejection(
        HT_ECRD_PUT_REJECTED_ZERO_VALUE));
    assert(ht_ecrd_put_result_is_admission_rejection(
        HT_ECRD_PUT_TOO_LARGE));
    assert(!ht_ecrd_put_result_is_admission_rejection(HT_ECRD_PUT_OK));
    assert(!ht_ecrd_put_result_is_admission_rejection(
        HT_ECRD_PUT_EXISTS));
    assert(!ht_ecrd_put_result_is_admission_rejection(
        HT_ECRD_PUT_INTERNAL_ERROR));
}

static void test_request_tokens_are_exactly_once(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache(2, 65536, entry_hash, &context);
    assert(cache);

    ht_ecrd_request_t request;
    memset(&request, 0xff, sizeof(request));
    ht_ecrd_request_init(&request);
    assert(request.kind == HT_ECRD_REQUEST_INVALID);

    uint64_t abandoned_key = 1;
    assert(!ht_ecrd_get(cache, &abandoned_key, sizeof(abandoned_key), 1,
                        &request));
    assert(ht_ecrd_abandon(cache, &request));
    assert(request.kind == HT_ECRD_REQUEST_CONSUMED);
    assert(!ht_ecrd_abandon(cache, &request));

    ht_ecrd_request_t restored = miss(cache, abandoned_key, 1);
    assert(restored.demand_event_mass == 2 * HT_ECRD_DEMAND_EVENT_UNIT);
    assert(ht_ecrd_abandon(cache, &restored));

    test_entry_t entry = {2, 2};
    ht_ecrd_value_t metadata = value(0, 100);
    ht_ecrd_request_t inserted = miss(cache, entry.key, 1);
    assert(ht_ecrd_put(cache, &inserted, &entry, sizeof(entry), &metadata,
                       NULL) == HT_ECRD_PUT_OK);
    assert(inserted.kind == HT_ECRD_REQUEST_CONSUMED);
    assert(ht_ecrd_put(cache, &inserted, &entry, sizeof(entry), &metadata,
                       NULL) == HT_ECRD_PUT_INVALID);
    assert(!ht_ecrd_abandon(cache, &inserted));

    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.entries == 1);
    assert(stats.nonresident_history_entries == 1);
    ht_ecrd_destroy(cache);
}

#if defined(HT_ECRD_BENCH) && defined(HT_ECRD_DEBUG)
static ht_ecrd_request_t force_history_take_demand_reset(
    ht_ecrd_t *cache, uint64_t history_key) {
    assert(ht_ecrd_bench_set_planner_faults(
        cache, HT_ECRD_BENCH_FAULT_HISTORY_TAKE_REMOVE));
    ht_ecrd_request_t request = miss(cache, history_key, 1);
    assert(request.demand_event_mass == HT_ECRD_DEMAND_EVENT_UNIT);
    assert(ht_ecrd_bench_set_planner_faults(cache, 0));
    return request;
}

static void test_demand_epoch_rebases_current_completions(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache(8, 1024 * 1024, entry_hash, &context);
    assert(cache);
    ht_ecrd_value_t metadata = value(0, 100);
    test_entry_t resident = {1, 1};
    assert(request_put(cache, &resident, 1, &metadata) == HT_ECRD_PUT_OK);

    uint64_t trigger = 90;
    ht_ecrd_request_t trigger_seed = miss(cache, trigger, 1);
    assert(ht_ecrd_abandon(cache, &trigger_seed));

    uint64_t put_key = 2;
    ht_ecrd_request_t put_seed = miss(cache, put_key, 1);
    assert(ht_ecrd_abandon(cache, &put_seed));
    ht_ecrd_request_t old_put = miss(cache, put_key, 1);
    assert(old_put.demand_event_mass ==
           2 * HT_ECRD_DEMAND_EVENT_UNIT);
    uint64_t old_demand_epoch = old_put.demand_epoch;

    ht_ecrd_request_t reset_request =
        force_history_take_demand_reset(cache, trigger);
    assert(reset_request.demand_epoch != old_demand_epoch);
    assert(ht_ecrd_debug_validate(cache));
    assert(debug_resident_for_key(cache, resident.key).demand_event_mass == 0);
    assert(ht_ecrd_abandon(cache, &reset_request));

    test_entry_t put_entry = {put_key, put_key};
    assert(ht_ecrd_put(cache, &old_put, &put_entry, sizeof(put_entry),
                       &metadata, NULL) == HT_ECRD_PUT_OK);
    assert(debug_resident_for_key(cache, put_key).demand_event_mass ==
           HT_ECRD_DEMAND_EVENT_UNIT);

    uint64_t abandon_key = 3;
    ht_ecrd_request_t abandon_seed = miss(cache, abandon_key, 1);
    assert(ht_ecrd_abandon(cache, &abandon_seed));
    ht_ecrd_request_t old_abandon = miss(cache, abandon_key, 1);
    assert(old_abandon.demand_event_mass ==
           2 * HT_ECRD_DEMAND_EVENT_UNIT);
    reset_request = force_history_take_demand_reset(cache, trigger);
    assert(ht_ecrd_abandon(cache, &reset_request));
    assert(ht_ecrd_abandon(cache, &old_abandon));
    ht_ecrd_request_t after_abandon = miss(cache, abandon_key, 1);
    assert(after_abandon.demand_event_mass ==
           2 * HT_ECRD_DEMAND_EVENT_UNIT);
    assert(ht_ecrd_abandon(cache, &after_abandon));

    uint64_t exists_key = 4;
    ht_ecrd_request_t first = miss(cache, exists_key, 1);
    ht_ecrd_request_t second = miss(cache, exists_key, 1);
    test_entry_t exists_entry = {exists_key, exists_key};
    assert(ht_ecrd_put(cache, &second, &exists_entry, sizeof(exists_entry),
                       &metadata, NULL) == HT_ECRD_PUT_OK);
    reset_request = force_history_take_demand_reset(cache, trigger);
    assert(ht_ecrd_abandon(cache, &reset_request));
    assert(ht_ecrd_put(cache, &first, &exists_entry, sizeof(exists_entry),
                       &metadata, NULL) == HT_ECRD_PUT_EXISTS);
    assert(debug_resident_for_key(cache, exists_key).demand_event_mass ==
           HT_ECRD_DEMAND_EVENT_UNIT);
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
}

static void test_commit_history_failure_resets_final_population(void) {
    test_context_t context = {0};
    size_t fixed = fixed_bytes(3, entry_hash);
    ht_ecrd_t *cache = make_cache_full(3, fixed + 120, 1000, 3,
                                       entry_hash, &context);
    assert(cache);
    ht_ecrd_value_t resident_value = value(60, 16);
    test_entry_t first = {1, 1}, second = {2, 2}, candidate = {3, 3};
    assert(request_put(cache, &first, 1, &resident_value) ==
           HT_ECRD_PUT_OK);
    assert(request_put(cache, &second, 1, &resident_value) ==
           HT_ECRD_PUT_OK);
    ht_ecrd_request_t request = miss(cache, candidate.key, 1);
    assert(ht_ecrd_bench_set_planner_faults(
        cache, HT_ECRD_BENCH_FAULT_HISTORY_REMEMBER));
    ht_ecrd_value_t candidate_value = value(100, 35);
    assert(ht_ecrd_put(cache, &request, &candidate, sizeof(candidate),
                       &candidate_value, NULL) == HT_ECRD_PUT_OK);
    assert(ht_ecrd_bench_set_planner_faults(cache, 0));
    ht_ecrd_debug_resident_t retained = debug_resident_for_key(
        cache, candidate.key);
    assert(retained.demand_event_mass == 0);
    ht_ecrd_telemetry_snapshot_t stats;
    assert(ht_ecrd_telemetry_snapshot(cache, &stats));
    assert(stats.admission_final_drops == 2);
    assert(stats.internal_errors == 1);
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
}
#endif

static void test_open_request_cannot_be_overwritten(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache(2, 65536, entry_hash, &context);
    assert(cache);
    uint64_t first = 1, second = 2;
    ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &first, sizeof(first), 1, &request));
    unsigned char saved_request[sizeof(request)];
    memcpy(saved_request, &request, sizeof(saved_request));
    ht_ecrd_telemetry_snapshot_t before, after;
    ht_ecrd_telemetry_snapshot(cache, &before);
    assert(!ht_ecrd_get(cache, &second, sizeof(second), 1, &request));
    ht_ecrd_telemetry_snapshot(cache, &after);
    assert(memcmp(&request, saved_request, sizeof(saved_request)) == 0);
    assert(after.misses == before.misses);
    assert(ht_ecrd_abandon(cache, &request));
    ht_ecrd_destroy(cache);
}

static void test_clear_invalidates_request_epoch(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache(2, 65536, entry_hash, &context);
    assert(cache);
    test_entry_t old_entry = {1, 1};
    ht_ecrd_request_t old_request = miss(cache, old_entry.key, 1);
    ht_ecrd_clear(cache);

    uint64_t current_key = 2;
    ht_ecrd_request_t current = miss(cache, current_key, 1);
    assert(ht_ecrd_abandon(cache, &current));
    ht_ecrd_value_t metadata = value(0, 100);
    assert(ht_ecrd_put(cache, &old_request, &old_entry, sizeof(old_entry),
                       &metadata, NULL) == HT_ECRD_PUT_STALE_REQUEST);
    assert(old_request.kind == HT_ECRD_REQUEST_CONSUMED);
    assert(ht_ecrd_put(cache, &old_request, &old_entry, sizeof(old_entry),
                       &metadata, NULL) == HT_ECRD_PUT_INVALID);

    ht_ecrd_request_t check = miss(cache, old_entry.key, 1);
    assert(check.history_origin == HT_ECRD_HISTORY_NONE);
    assert(check.demand_event_mass == 1 * HT_ECRD_DEMAND_EVENT_UNIT);
    assert(ht_ecrd_abandon(cache, &check));
    ht_ecrd_destroy(cache);
}

static void test_planning_configuration_boundaries(void) {
    const size_t capacities[] = {1, 8, 16, 32, 64, 512, 4096};
    const uint32_t limits[] = {0, 1, 8, 63, 64, 65, UINT32_MAX};
    for (size_t c = 0; c < sizeof(capacities) / sizeof(capacities[0]); ++c) {
        size_t capacity = capacities[c];
        size_t victim = (capacity + 7) / 8;
        if (victim >= capacity) victim = capacity - 1;
        for (size_t l = 0; l < sizeof(limits) / sizeof(limits[0]); ++l) {
            for (unsigned mode = 0; mode < 8; ++mode) {
                ht_ecrd_config_t config = {
                    .capacity = capacity,
                    .entry_size = sizeof(test_entry_t),
                    .max_bytes = 64U * 1024U * 1024U,
                    .hash_fn = entry_hash,
                    .eq_fn = entry_equal,
                    .eviction_sample_steps = limits[l],
                    .eviction_sample_scores = limits[l],
                    .max_selection_batches = 1,
                    .max_affected_entries_per_admission = limits[l],
                };
                if ((mode & 3U) == 1) config.eviction_sample_steps = 1;
                if ((mode & 3U) == 2) config.eviction_sample_scores = 1;
                if ((mode & 3U) == 3) config.max_selection_batches = UINT32_MAX;
                if (mode >= 4)
                    config.max_affected_entries_per_admission = 8;
                uint64_t steps = config.eviction_sample_steps ?
                    config.eviction_sample_steps : 16;
                uint64_t scores = config.eviction_sample_scores ?
                    config.eviction_sample_scores : 16;
                uint64_t sample = capacity - victim;
                if (sample > steps * config.max_selection_batches)
                    sample = steps * config.max_selection_batches;
                if (sample > scores * config.max_selection_batches)
                    sample = scores * config.max_selection_batches;
                size_t affected = config.max_affected_entries_per_admission ?
                    config.max_affected_entries_per_admission : 8;
                if (affected > capacity) affected = capacity;
                bool accepted = sample <= 64 && affected <= 64;
                ht_ecrd_t *cache = ht_ecrd_create(&config);
                assert((cache != NULL) == accepted);
                if (cache) ht_ecrd_destroy(cache);
            }
        }
    }
}

static void test_null_equality_uses_full_hash(void) {
    test_context_t context = {0};
    ht_ecrd_config_t config = {
        .capacity = 4,
        .entry_size = sizeof(test_entry_t),
        .max_bytes = 65536,
        .eviction_sample_steps = 4,
        .eviction_sample_scores = 4,
        .max_selection_batches = 4,
        .max_affected_entries_per_admission = 4,
        .hash_fn = entry_hash,
        .eq_fn = NULL,
        .dispose_fn = dispose_entry,
        .user_ctx = &context,
    };
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);
    test_entry_t entries[] = {
        {0, 10},
        {2, 20},
        {5, 30},
        {(UINT64_C(1) << 48) | 5, 40},
    };
    ht_ecrd_value_t metadata = value(0, 1);
    for (size_t i = 0; i < sizeof(entries) / sizeof(entries[0]); ++i) {
        metadata.estimated_cost_reduction_ns = UINT64_C(1) << (i * 4);
        assert(request_put(cache, &entries[i], 1, &metadata) ==
               HT_ECRD_PUT_OK);
    }
    for (size_t i = 0; i < sizeof(entries) / sizeof(entries[0]); ++i) {
        test_entry_t *found = ht_ecrd_get(cache, &entries[i].key,
                                          sizeof(entries[i].key), 1, NULL);
        assert(found && found->key == entries[i].key &&
               found->value == entries[i].value);
    }
    assert(ht_ecrd_remove(cache, &entries[0].key,
                          sizeof(entries[0].key), 1));
    assert(ht_ecrd_get(cache, &entries[0].key, sizeof(entries[0].key),
                       1, NULL) == NULL);
    test_entry_t *still_present = ht_ecrd_get(
        cache, &entries[1].key, sizeof(entries[1].key), 1, NULL);
    assert(still_present && still_present->value == entries[1].value);
    ht_ecrd_destroy(cache);
}

static void test_equal_hash_identity_contract(void) {
    test_context_t context = {0};
    ht_ecrd_config_t config = {
        .capacity = 2,
        .entry_size = sizeof(test_entry_t),
        .max_bytes = 65536,
        .eviction_sample_steps = 2,
        .eviction_sample_scores = 2,
        .max_selection_batches = 1,
        .max_affected_entries_per_admission = 2,
        .hash_fn = collision_hash,
        .eq_fn = entry_equal,
        .dispose_fn = dispose_entry,
        .user_ctx = &context,
    };
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);
    test_entry_t first = {1, 11}, second = {2, 22};
    ht_ecrd_value_t metadata = value(0, 10);
    assert(request_put(cache, &first, 1, &metadata) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &second, 1, &metadata) == HT_ECRD_PUT_OK);
    test_entry_t *found = ht_ecrd_get(
        cache, &second.key, sizeof(second.key), 1, NULL);
    assert(found && found->key == second.key);
    ht_ecrd_destroy(cache);

    memset(&context, 0, sizeof(context));
    config.eq_fn = NULL;
    cache = ht_ecrd_create(&config);
    assert(cache);
    assert(request_put(cache, &first, 1, &metadata) == HT_ECRD_PUT_OK);
    found = ht_ecrd_get(cache, &second.key, sizeof(second.key), 1, NULL);
    /* Without eq_fn, equal 64-bit hashes are intentionally one identity. */
    assert(found && found->key == first.key);
    ht_ecrd_destroy(cache);
}

static void test_oversized_duplicate_returns_exists(void) {
    test_context_t context = {0};
    size_t fixed = fixed_bytes(1, entry_hash);
    ht_ecrd_t *cache = make_cache(1, fixed + 10, entry_hash, &context);
    assert(cache);
    test_entry_t entry = {1, 1};
    ht_ecrd_request_t first = miss(cache, entry.key, 1);
    ht_ecrd_request_t second = miss(cache, entry.key, 1);
    ht_ecrd_value_t resident_value = value(5, 10);
    ht_ecrd_value_t oversized_value = value(11, 20);
    assert(ht_ecrd_put(cache, &first, &entry, sizeof(entry),
                        &resident_value, NULL) == HT_ECRD_PUT_OK);
    void *stored = NULL;
    assert(ht_ecrd_put(cache, &second, &entry, sizeof(entry),
                        &oversized_value, &stored) == HT_ECRD_PUT_EXISTS);
    assert(stored && ((test_entry_t *)stored)->key == entry.key);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.bytes_rejected == 0);
    ht_ecrd_destroy(cache);
}

static void test_internal_victim_and_history_sizing(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache(8, 65536, entry_hash, &context);
    assert(cache);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.main_capacity == 7);
    assert(stats.victim_capacity == 1);
    assert(stats.main_capacity + stats.victim_capacity == 8);
    assert(stats.nonresident_history_capacity == 4);
    assert(stats.policy_charged_bytes <= stats.byte_limit);
    ht_ecrd_destroy(cache);

    ht_ecrd_config_t large_entry = {
        .capacity = 1,
        .entry_size = 4096,
        .max_bytes = 16000,
        .hash_fn = entry_hash,
    };
    cache = ht_ecrd_create(&large_entry);
    assert(cache);
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.main_capacity == 1);
    assert(stats.victim_capacity == 0);
    assert(stats.nonresident_history_capacity == 1);
    assert(stats.policy_charged_bytes <= stats.byte_limit);
    ht_ecrd_destroy(cache);
}

static void test_victim_buffer_retains_payload(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(2, 65536, 1000, 1,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t first = {1, 1}, second = {2, 2};
    ht_ecrd_value_t first_value = value(1, 50);
    ht_ecrd_value_t second_value = value(1, 200);
    assert(request_put(cache, &first, 1, &first_value) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &second, 1, &second_value) == HT_ECRD_PUT_OK);
    assert(ht_ecrd_get(cache, &first.key, sizeof(first.key), 1, NULL) != NULL);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.main_entries == 1 && stats.victim_entries == 1);
    assert(stats.victim_demotions == 1 && stats.evictions == 0);
    assert(stats.victim_hits == 1 && context.disposed == 0);
    ht_ecrd_destroy(cache);
}

static void test_disposal_identity_and_tier_ownership(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(2, 65536, 1000, 2,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t first = {1, 1}, second = {2, 2}, third = {3, 3};
    ht_ecrd_value_t first_value = value(0, 10);
    ht_ecrd_value_t second_value = value(0, 100);
    ht_ecrd_value_t third_value = value(0, 1000);
    assert(request_put(cache, &first, 1, &first_value) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &second, 1, &second_value) == HT_ECRD_PUT_OK);
    assert(context.event_count == 0);

    assert(request_put(cache, &third, 1, &third_value) == HT_ECRD_PUT_OK);
    assert(context.event_count == 1);
    assert(context.events[0].key == first.key);
    assert(context.events[0].reason == HT_ECRD_REMOVE_EVICT);

    assert(ht_ecrd_remove(cache, &second.key, sizeof(second.key), 1));
    assert(context.event_count == 2);
    assert(context.events[1].key == second.key);
    assert(context.events[1].reason == HT_ECRD_REMOVE_EXPLICIT);

    ht_ecrd_destroy(cache);
    assert(context.event_count == 3);
    assert(context.events[2].key == third.key);
    assert(context.events[2].reason == HT_ECRD_REMOVE_DESTROY);
}

static void test_main_hole_promotes_victim(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(2, 65536, 1000, 2,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t low = {1, 1}, high = {2, 2};
    ht_ecrd_value_t low_value = value(0, 1);
    ht_ecrd_value_t high_value = value(0, 100);
    assert(request_put(cache, &low, 1, &low_value) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &high, 1, &high_value) == HT_ECRD_PUT_OK);
    /* First renewal, then queue a rescue. Removing MAIN must process that
     * queued rescue as an attempt rather than an unaccounted promotion. */
    assert(ht_ecrd_get(cache, &low.key, sizeof(low.key), 1, NULL));
    assert(ht_ecrd_get(cache, &low.key, sizeof(low.key), 1, NULL));
    ht_ecrd_telemetry_snapshot_t before, stats;
    assert(ht_ecrd_telemetry_snapshot(cache, &before));
    assert(before.rescue_requests == 1 && before.rescue_attempts == 0);
    assert(ht_ecrd_remove(cache, &high.key, sizeof(high.key), 1));
    assert(ht_ecrd_telemetry_snapshot(cache, &stats));
    assert(stats.main_entries == 1 && stats.victim_entries == 0);
    assert(stats.rescue_attempts == before.rescue_attempts + 1);
    assert(stats.victim_rescues == before.victim_rescues + 1);
    assert(stats.victim_rescues <= stats.rescue_attempts);
    assert(ht_ecrd_get(cache, &low.key, sizeof(low.key), 1, NULL));
#ifdef HT_ECRD_DEBUG
    assert(ht_ecrd_debug_validate(cache));
#endif
    ht_ecrd_destroy(cache);
}

#ifdef HT_ECRD_DEBUG
typedef struct { ht_ecrd_t *cache; } reentry_context_t;

static void reenter_stats(reentry_context_t *context) {
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(context->cache, &stats);
}

static uint64_t reentrant_hash(const void *key, size_t key_len, void *ctx) {
    (void)key_len;
    reentry_context_t *context = ctx;
    reenter_stats(context);
    return *(const uint64_t *)key;
}

static bool reentrant_equal(const void *key, size_t key_len,
                            const void *entry, size_t entry_size,
                            void *ctx) {
    (void)key_len;
    (void)entry_size;
    reenter_stats(ctx);
    return *(const uint64_t *)key == ((const test_entry_t *)entry)->key;
}

static ht_ecrd_hit_status_t reentrant_usable(
    const void *entry, size_t entry_size, void *ctx) {
    (void)entry;
    (void)entry_size;
    reenter_stats(ctx);
    return HT_ECRD_HIT_USABLE;
}

static void reentrant_dispose(void *entry, size_t entry_size,
                              ht_ecrd_remove_reason_t reason, void *ctx) {
    (void)entry;
    (void)entry_size;
    (void)reason;
    reenter_stats(ctx);
}

static ht_ecrd_t *make_reentry_cache(
    reentry_context_t *context, ht_cache_hash_fn hash_fn,
    ht_cache_eq_fn eq_fn, ht_ecrd_dispose_fn dispose_fn) {
    ht_ecrd_config_t config = {
        .capacity = 2,
        .entry_size = sizeof(test_entry_t),
        .max_bytes = 65536,
        .hash_fn = hash_fn,
        .eq_fn = eq_fn,
        .dispose_fn = dispose_fn,
        .user_ctx = context,
    };
    return ht_ecrd_create(&config);
}

static void child_reentrant_hash(void) {
    reentry_context_t context = {0};
    ht_ecrd_t *cache = make_reentry_cache(
        &context, reentrant_hash, NULL, NULL);
    assert(cache);
    context.cache = cache;
    uint64_t key = 1;
    (void)ht_ecrd_get(cache, &key, sizeof(key), 1, NULL);
}

static void child_reentrant_equal(void) {
    reentry_context_t context = {0};
    ht_ecrd_t *cache = make_reentry_cache(
        &context, entry_hash, reentrant_equal, NULL);
    assert(cache);
    test_entry_t entry = {1, 1};
    ht_ecrd_value_t metadata = value(0, 1);
    assert(request_put(cache, &entry, 1, &metadata) == HT_ECRD_PUT_OK);
    context.cache = cache;
    (void)ht_ecrd_get(cache, &entry.key, sizeof(entry.key), 1, NULL);
}

static void child_reentrant_usable(void) {
    reentry_context_t context = {0};
    ht_ecrd_t *cache = make_reentry_cache(
        &context, entry_hash, entry_equal, NULL);
    assert(cache);
    test_entry_t entry = {1, 1};
    ht_ecrd_value_t metadata = value(0, 1);
    assert(request_put(cache, &entry, 1, &metadata) == HT_ECRD_PUT_OK);
    context.cache = cache;
    (void)ht_ecrd_get_if(cache, &entry.key, sizeof(entry.key), 1,
                         reentrant_usable, &context, NULL);
}

static void child_reentrant_dispose(void) {
    reentry_context_t context = {0};
    ht_ecrd_t *cache = make_reentry_cache(
        &context, entry_hash, entry_equal, reentrant_dispose);
    assert(cache);
    test_entry_t entry = {1, 1};
    ht_ecrd_value_t metadata = value(0, 1);
    assert(request_put(cache, &entry, 1, &metadata) == HT_ECRD_PUT_OK);
    context.cache = cache;
    (void)ht_ecrd_remove(cache, &entry.key, sizeof(entry.key), 1);
}

static void expect_abort(void (*child_fn)(void)) {
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        child_fn();
        _exit(0);
    }
    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFSIGNALED(status));
    assert(WTERMSIG(status) == SIGABRT);
}

static void test_callbacks_reject_same_cache_reentry(void) {
    expect_abort(child_reentrant_hash);
    expect_abort(child_reentrant_equal);
    expect_abort(child_reentrant_usable);
    expect_abort(child_reentrant_dispose);
}
#endif

#ifdef HT_ECRD_DEBUG
static void test_debug_snapshot_is_complete_and_non_mutating(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(2, 65536, 1000, 2,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t first = {1, 11}, second = {2, 22};
    ht_ecrd_value_t first_metadata = value(7, 100);
    ht_ecrd_value_t second_metadata = value(7, 200);
    assert(request_put(cache, &first, 1, &first_metadata) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &second, 1, &second_metadata) ==
           HT_ECRD_PUT_OK);
    assert(ht_ecrd_get(cache, &first.key, sizeof(first.key), 1, NULL));
    assert(ht_ecrd_get(cache, &first.key, sizeof(first.key), 1, NULL));
    ht_ecrd_request_t absent = miss(cache, 3, 1);
    assert(ht_ecrd_abandon(cache, &absent));

    size_t resident_count = 0, history_count = 0;
    assert(!ht_ecrd_debug_snapshot(cache, NULL, 0, &resident_count,
                                   NULL, 0, &history_count));
    assert(resident_count == 2 && history_count == 1);
    ht_ecrd_debug_resident_t residents[2];
    ht_ecrd_debug_history_t history[1];
    assert(ht_ecrd_debug_snapshot(cache, residents, 2, &resident_count,
                                  history, 1, &history_count));
    assert(residents[0].tier == HT_ECRD_DEBUG_MAIN);
    assert(((const test_entry_t *)residents[0].entry)->key == 2);
    assert(residents[0].tier_position == 0);
    assert(residents[0].rescue_queue_position == SIZE_MAX);
    assert(residents[1].tier == HT_ECRD_DEBUG_VICTIM);
    assert(((const test_entry_t *)residents[1].entry)->key == 1);
    assert(residents[1].external_bytes == 7);
    assert(residents[1].victim_renewed);
    assert(residents[1].rescue_pending);
    assert(residents[1].rescue_queue_position == 0);
    assert(history[0].hash == 3);
    assert(history[0].origin == HT_ECRD_HISTORY_UNRETAINED_MISS);
    assert(history[0].demand_event_mass == 1 * HT_ECRD_DEMAND_EVENT_UNIT);

    ht_ecrd_telemetry_snapshot_t before, after;
    ht_ecrd_telemetry_snapshot(cache, &before);
    assert(ht_ecrd_debug_snapshot(cache, residents, 2, &resident_count,
                                  history, 1, &history_count));
    ht_ecrd_telemetry_snapshot(cache, &after);
    assert(before.hits == after.hits && before.misses == after.misses);
    assert(before.victim_entries == after.victim_entries);
    assert(before.nonresident_history_entries ==
           after.nonresident_history_entries);
    ht_ecrd_destroy(cache);
}

static bool plan_candidate_equal(
    const ht_ecrd_debug_plan_candidate_t *left,
    const ht_ecrd_debug_plan_candidate_t *right) {
    return left->resident_slot == right->resident_slot &&
           left->hash == right->hash &&
           left->estimated_reduction_rate == right->estimated_reduction_rate &&
           left->external_bytes == right->external_bytes &&
           left->tier == right->tier;
}

static void test_admission_snapshot_is_exact_and_non_mutating(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(2, 65536, 1000, 2,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t first = {1, 1}, second = {2, 2};
    ht_ecrd_value_t metadata = value(7, 100);
    assert(request_put(cache, &first, 1, &metadata) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &second, 1, &metadata) == HT_ECRD_PUT_OK);

    ht_ecrd_telemetry_snapshot_t before, after;
    ht_ecrd_telemetry_snapshot(cache, &before);
    ht_ecrd_debug_plan_candidate_t main_candidates[2];
    ht_ecrd_debug_plan_candidate_t victim_candidates[2];
    ht_ecrd_debug_plan_cursor_t first_cursor, second_cursor;
    size_t main_count = 0, victim_count = 0;
    assert(!ht_ecrd_debug_admission_snapshot(
        NULL, main_candidates, 2, &main_count,
        victim_candidates, 2, &victim_count, &first_cursor));
    assert(!ht_ecrd_debug_admission_snapshot(
        cache, main_candidates, 2, NULL,
        victim_candidates, 2, &victim_count, &first_cursor));
    assert(!ht_ecrd_debug_admission_snapshot(
        cache, main_candidates, 2, &main_count,
        victim_candidates, 2, NULL, &first_cursor));
    assert(!ht_ecrd_debug_admission_snapshot(
        cache, main_candidates, 2, &main_count,
        victim_candidates, 2, &victim_count, NULL));
    assert(!ht_ecrd_debug_validate(NULL));
    assert(ht_ecrd_debug_admission_snapshot(
        cache, main_candidates, 2, &main_count,
        victim_candidates, 2, &victim_count, &first_cursor));
    assert(main_count == 1 && victim_count == 1);
    assert(main_candidates[0].tier == HT_ECRD_DEBUG_MAIN);
    assert(victim_candidates[0].tier == HT_ECRD_DEBUG_VICTIM);
    ht_ecrd_debug_resident_t residents[2];
    size_t resident_count = 0, history_count = 0;
    assert(ht_ecrd_debug_snapshot(cache, residents, 2, &resident_count,
                                  NULL, 0, &history_count));
    const ht_ecrd_debug_resident_t *hand = NULL, *victim_tail = NULL;
    for (size_t i = 0; i < resident_count; ++i) {
        if (residents[i].is_main_hand) hand = &residents[i];
        if (residents[i].tier == HT_ECRD_DEBUG_VICTIM &&
            residents[i].tier_position == victim_count - 1)
            victim_tail = &residents[i];
    }
    assert(hand && victim_tail);
    assert(main_candidates[0].resident_slot == hand->resident_slot);
    assert(victim_candidates[0].resident_slot ==
           victim_tail->resident_slot);
    assert(main_candidates[0].resident_slot ==
           first_cursor.current_main_hand_slot);

    ht_ecrd_debug_plan_candidate_t main_again[2];
    ht_ecrd_debug_plan_candidate_t victim_again[2];
    assert(ht_ecrd_debug_admission_snapshot(
        cache, main_again, 2, &main_count,
        victim_again, 2, &victim_count, &second_cursor));
    for (size_t i = 0; i < main_count; ++i)
        assert(plan_candidate_equal(&main_candidates[i], &main_again[i]));
    for (size_t i = 0; i < victim_count; ++i)
        assert(plan_candidate_equal(&victim_candidates[i],
                                    &victim_again[i]));
    assert(first_cursor.current_main_hand_slot ==
           second_cursor.current_main_hand_slot);
    assert(first_cursor.next_main_hand_slot ==
           second_cursor.next_main_hand_slot);
    assert(first_cursor.victim_prefix_complete ==
           second_cursor.victim_prefix_complete);
    ht_ecrd_telemetry_snapshot(cache, &after);
    assert(before.selection_steps == after.selection_steps);
    assert(before.selection_scores == after.selection_scores);
    assert(before.entries == after.entries);
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
}

#endif

static void test_repeated_victim_hits_rescue_by_reduction_rate(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(2, 65536, 1000, 1,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t first = {1, 1}, second = {2, 2};
    ht_ecrd_value_t first_value = value(1, 50);
    ht_ecrd_value_t second_value = value(1, 200);
    assert(request_put(cache, &first, 1, &first_value) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &second, 1, &second_value) == HT_ECRD_PUT_OK);
    ht_ecrd_telemetry_snapshot_t before_hits;
    ht_ecrd_telemetry_snapshot(cache, &before_hits);
    for (unsigned hit = 0; hit < 4; ++hit)
        assert(ht_ecrd_get(cache, &first.key, sizeof(first.key), 1, NULL) !=
               NULL);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.victim_hits == 4);
    assert(stats.victim_rescue_misses == 0);
    assert(stats.victim_rescues == 0);
    assert(stats.victim_renewals == 1);
    assert(stats.rescue_requests == 1);
    assert(stats.rescue_attempts == 0);
    assert(stats.selection_steps == before_hits.selection_steps);
    assert(stats.selection_scores == before_hits.selection_scores);

    test_entry_t trigger = {3, 3};
    ht_ecrd_request_t trigger_request = miss(cache, trigger.key, 1);
    const ht_ecrd_value_t too_large = {
        .external_bytes = SIZE_MAX,
        .estimated_cost_reduction_ns = 1,
    };
    assert(ht_ecrd_put(cache, &trigger_request, &trigger, sizeof(trigger),
                       &too_large, NULL) == HT_ECRD_PUT_TOO_LARGE);
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.victim_rescues == 1);
    assert(stats.rescue_attempts == 1);
    assert(stats.rescue_no_fit == 0);
    assert(stats.rescue_rate_rejections == 0);
    assert(stats.selection_steps == before_hits.selection_steps + 1);
    assert(stats.selection_scores == before_hits.selection_scores + 1);
    assert(stats.main_entries == 1 && stats.victim_entries == 1);
    assert(ht_ecrd_get(cache, &second.key, sizeof(second.key), 1, NULL) !=
           NULL);
    ht_ecrd_destroy(cache);
}

static void test_rescue_uses_slot_value_not_byte_density(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(2, 65536, 1000, 2,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t valuable = {1, 1}, dense = {2, 2}, trigger = {3, 3};
    ht_ecrd_value_t valuable_value = value(1000, 40);
    ht_ecrd_value_t dense_value = value(1, 50);
    assert(request_put(cache, &valuable, 1, &valuable_value) ==
           HT_ECRD_PUT_OK);
    assert(request_put(cache, &dense, 1, &dense_value) == HT_ECRD_PUT_OK);
    assert(ht_ecrd_get(cache, &valuable.key, sizeof(valuable.key), 1, NULL));
    assert(ht_ecrd_get(cache, &valuable.key, sizeof(valuable.key), 1, NULL));
    ht_ecrd_request_t request = miss(cache, trigger.key, 1);
    ht_ecrd_value_t too_large = value(SIZE_MAX, 1);
    assert(ht_ecrd_put(cache, &request, &trigger, sizeof(trigger),
                       &too_large, NULL) == HT_ECRD_PUT_TOO_LARGE);
    ht_ecrd_telemetry_snapshot_t before, after;
    ht_ecrd_telemetry_snapshot(cache, &before);
    assert(before.victim_rescues == 1);
    assert(ht_ecrd_get(cache, &valuable.key, sizeof(valuable.key), 1, NULL));
    ht_ecrd_telemetry_snapshot(cache, &after);
    assert(after.main_hits == before.main_hits + 1);
    ht_ecrd_destroy(cache);
}

static void test_slot_pressure_selects_by_reduction_rate(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(3, 65536, 1000, 3,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t grace = {1, 1}, valuable = {2, 2};
    test_entry_t dense = {3, 3}, candidate = {4, 4};
    ht_ecrd_value_t grace_value = value(0, 1);
    ht_ecrd_value_t valuable_value = value(1000, 100);
    ht_ecrd_value_t dense_value = value(1, 50);
    ht_ecrd_value_t candidate_value = value(0, 60);
    assert(request_put(cache, &grace, 1, &grace_value) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &valuable, 1, &valuable_value) ==
           HT_ECRD_PUT_OK);
    assert(request_put(cache, &dense, 1, &dense_value) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &candidate, 1, &candidate_value) ==
           HT_ECRD_PUT_OK);
    ht_ecrd_telemetry_snapshot_t before, after;
    ht_ecrd_telemetry_snapshot(cache, &before);
    assert(ht_ecrd_get(cache, &valuable.key, sizeof(valuable.key), 1, NULL));
    ht_ecrd_telemetry_snapshot(cache, &after);
    assert(after.main_hits == before.main_hits + 1);
    before = after;
    assert(ht_ecrd_get(cache, &dense.key, sizeof(dense.key), 1, NULL));
    ht_ecrd_telemetry_snapshot(cache, &after);
    assert(after.victim_hits == before.victim_hits + 1);
    ht_ecrd_destroy(cache);
}

static void test_main_placement_hysteresis(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(1, 65536, 1000, 1,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t incumbent = {1, 1};
    test_entry_t boundary = {2, 2};
    test_entry_t winner = {3, 3};
    ht_ecrd_value_t incumbent_value = value(0, 16);
    ht_ecrd_value_t boundary_value = value(0, 17);
    ht_ecrd_value_t winner_value = value(0, 18);
    assert(request_put(cache, &incumbent, 1, &incumbent_value) ==
           HT_ECRD_PUT_OK);
    assert(request_put(cache, &boundary, 1, &boundary_value) ==
           HT_ECRD_PUT_REJECTED_MAIN_PROTECTION);
    ht_ecrd_telemetry_snapshot_t before, after;
    ht_ecrd_telemetry_snapshot(cache, &before);
    assert(before.entries == 1 && before.victim_capacity == 0);
    assert(request_put(cache, &winner, 1, &winner_value) ==
           HT_ECRD_PUT_OK);
    ht_ecrd_telemetry_snapshot(cache, &after);
    assert(after.entries == 1 && after.victim_entries == 0);
    assert(after.evictions == before.evictions + 1);
    assert(!ht_ecrd_get(cache, &incumbent.key, sizeof(incumbent.key), 1,
                        NULL));
    assert(ht_ecrd_get(cache, &winner.key, sizeof(winner.key), 1, NULL));
    ht_ecrd_destroy(cache);
}

static void test_weak_candidate_fills_idle_victim_reserve(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(8, 65536, 1000, 8,
                                       entry_hash, &context);
    assert(cache);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.main_capacity == 7 && stats.victim_capacity == 1);
    ht_ecrd_value_t protected_value = value(0, 100);
    for (uint64_t key = 1; key <= stats.main_capacity; ++key) {
        test_entry_t entry = {key, key};
        assert(request_put(cache, &entry, 1, &protected_value) ==
               HT_ECRD_PUT_OK);
    }

    test_entry_t weak = {100, 100};
    ht_ecrd_value_t weak_value = value(0, 1);
    assert(request_put(cache, &weak, 1, &weak_value) ==
           HT_ECRD_PUT_OK);
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.entries == stats.main_capacity + 1);
    assert(stats.main_entries == stats.main_capacity);
    assert(stats.victim_entries == 1);
    assert(stats.victim_target_admissions == 1);
    assert(stats.evictions == 0 && stats.victim_demotions == 0);
#ifdef HT_ECRD_DEBUG
    ht_ecrd_debug_resident_t residents[8];
    size_t resident_count = 0, history_count = 0;
    assert(ht_ecrd_debug_snapshot(
        cache, residents, 8, &resident_count, NULL, 0, &history_count));
    bool found_weak = false;
    for (size_t i = 0; i < resident_count; ++i) {
        const test_entry_t *entry = residents[i].entry;
        if (entry->key != weak.key) continue;
        assert(residents[i].tier == HT_ECRD_DEBUG_VICTIM);
        assert(!residents[i].victim_renewed);
        assert(!residents[i].rescue_pending);
        found_weak = true;
    }
    assert(found_weak);
#endif
    assert(ht_ecrd_get(cache, &weak.key, sizeof(weak.key), 1, NULL));
    ht_ecrd_telemetry_snapshot_t lineage_before, lineage_after;
    assert(ht_ecrd_telemetry_snapshot(cache, &lineage_before));
    assert(lineage_before.victim_target_lineage_hits == 1);
    uint64_t main_key = 1;
    assert(ht_ecrd_remove(cache, &main_key, sizeof(main_key), 1));
    assert(ht_ecrd_get(cache, &weak.key, sizeof(weak.key), 1, NULL));
    assert(ht_ecrd_telemetry_snapshot(cache, &lineage_after));
    assert(lineage_after.main_hits == lineage_before.main_hits + 1);
    assert(lineage_after.victim_target_lineage_hits ==
           lineage_before.victim_target_lineage_hits + 1);
    ht_ecrd_destroy(cache);

    memset(&context, 0, sizeof(context));
    cache = make_cache_full(8, 65536, 1000, 8, entry_hash, &context);
    assert(cache);
    ht_ecrd_telemetry_snapshot(cache, &stats);
    for (uint64_t key = 1; key <= stats.main_capacity; ++key) {
        test_entry_t entry = {key, key};
        assert(request_put(cache, &entry, 1, &protected_value) ==
               HT_ECRD_PUT_OK);
    }
    test_entry_t zero_value = {101, 101};
    ht_ecrd_value_t zero_metadata = value(0, 0);
    assert(request_put(cache, &zero_value, 1, &zero_metadata) ==
           HT_ECRD_PUT_REJECTED_ZERO_VALUE);
    test_entry_t over_target = {102, 102};
    ht_ecrd_value_t over_target_metadata = value(
        stats.victim_external_byte_target + 1, 1);
    assert(over_target_metadata.external_bytes <=
           stats.byte_limit - stats.policy_charged_bytes);
    assert(request_put(cache, &over_target, 1, &over_target_metadata) ==
           HT_ECRD_PUT_REJECTED_MAIN_PROTECTION);
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.entries == stats.main_capacity);
    assert(stats.victim_target_admissions == 0);
    ht_ecrd_destroy(cache);
}

static void test_victim_target_replaces_lower_value_victim(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(2, 65536, 1000, 2,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t main_entry = {1, 1};
    test_entry_t victim_entry = {2, 2};
    test_entry_t candidate = {3, 3};
    ht_ecrd_value_t main_value = value(0, 100);
    ht_ecrd_value_t victim_value = value(0, 1);
    ht_ecrd_value_t candidate_value = value(0, 10);

    assert(request_put(cache, &main_entry, 1, &main_value) ==
           HT_ECRD_PUT_OK);
    assert(request_put(cache, &victim_entry, 1, &victim_value) ==
           HT_ECRD_PUT_OK);
    assert(request_put(cache, &candidate, 1, &candidate_value) ==
           HT_ECRD_PUT_OK);

    assert(context.event_count == 1);
    assert(context.events[0].key == victim_entry.key);
    assert(context.events[0].reason == HT_ECRD_REMOVE_EVICT);
#ifdef HT_ECRD_DEBUG
    ht_ecrd_debug_resident_t residents[2];
    ht_ecrd_debug_history_t history[1];
    size_t resident_count = 0, history_count = 0;
    assert(ht_ecrd_debug_snapshot(
        cache, residents, 2, &resident_count, history, 1, &history_count));
    assert(resident_count == 2);
    bool found_main = false, found_candidate = false;
    for (size_t i = 0; i < resident_count; ++i) {
        const test_entry_t *entry = residents[i].entry;
        if (entry->key == main_entry.key) {
            assert(residents[i].tier == HT_ECRD_DEBUG_MAIN);
            found_main = true;
        } else if (entry->key == candidate.key) {
            assert(residents[i].tier == HT_ECRD_DEBUG_VICTIM);
            assert(!residents[i].victim_renewed);
            assert(!residents[i].rescue_pending);
            found_candidate = true;
        }
    }
    assert(found_main && found_candidate);
#endif
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.main_entries == 1 && stats.victim_entries == 1);
    assert(stats.victim_target_admissions == 2);
    assert(stats.victim_final_drops == 1 && stats.evictions == 1);
    ht_ecrd_destroy(cache);
}

#if defined(HT_ECRD_DEBUG) && defined(HT_ECRD_TELEMETRY)
typedef struct {
    bool feasible;
    size_t drop_count;
    double irreversible_loss_rate;
} victim_oracle_plan_t;

typedef enum {
    ORACLE_TARGET_MAIN,
    ORACLE_TARGET_VICTIM
} oracle_target_t;

typedef struct {
    bool feasible;
    oracle_target_t target;
    double irreversible_loss_rate;
    double net_gain_rate;
    double main_protection_gain_rate;
    size_t drop_count;
    size_t affected_count;
} local_oracle_plan_t;

#ifdef HT_ECRD_ORACLE_ONLY
typedef struct {
    bool set;
    size_t trial;
    uint32_t sample;
    uint64_t costs[5];
    uint64_t candidate;
} oracle_replay_t;

static void oracle_record_replay(oracle_replay_t *replay, size_t trial,
                                 uint32_t sample,
                                 const uint64_t costs[5],
                                 uint64_t candidate) {
    if (replay->set) return;
    replay->set = true;
    replay->trial = trial;
    replay->sample = sample;
    memcpy(replay->costs, costs, sizeof(replay->costs));
    replay->candidate = candidate;
}

static void oracle_print_replay(const char *label,
                                const oracle_replay_t *replay) {
    if (!replay->set) return;
    printf(" %s_trial=%zu %s_sample=%u "
           "%s_costs=%llu/%llu/%llu/%llu/%llu %s_candidate=%llu",
           label, replay->trial, label, replay->sample, label,
           (unsigned long long)replay->costs[0],
           (unsigned long long)replay->costs[1],
           (unsigned long long)replay->costs[2],
           (unsigned long long)replay->costs[3],
           (unsigned long long)replay->costs[4], label,
           (unsigned long long)replay->candidate);
}
#endif

static bool oracle_rate_wins(double candidate, double loss) {
    return candidate > loss + loss / 16.0;
}

#ifdef HT_ECRD_ORACLE_ONLY
static bool oracle_rate_not_less(double left, double right) {
    double scale = 1.0 + fabs(left) + fabs(right);
    return left + 1e-12 * scale >= right;
}
#endif

static bool oracle_plan_better(const local_oracle_plan_t *candidate,
                               const local_oracle_plan_t *best) {
    if (!candidate->feasible) return false;
    if (!best->feasible) return true;
    if (candidate->net_gain_rate != best->net_gain_rate)
        return candidate->net_gain_rate > best->net_gain_rate;
    if (candidate->main_protection_gain_rate !=
        best->main_protection_gain_rate)
        return candidate->main_protection_gain_rate >
            best->main_protection_gain_rate;
    if (candidate->drop_count != best->drop_count)
        return candidate->drop_count < best->drop_count;
    return candidate->affected_count < best->affected_count;
}

static const ht_ecrd_debug_resident_t *oracle_tier_position(
    const ht_ecrd_debug_resident_t *residents, size_t resident_count,
    ht_ecrd_debug_tier_t tier, size_t position) {
    for (size_t i = 0; i < resident_count; ++i)
        if (residents[i].tier == tier &&
            residents[i].tier_position == position)
            return &residents[i];
    return NULL;
}

static bool oracle_victim_is_in_dropped_prefix(
    const ht_ecrd_debug_resident_t *resident, size_t victim_count,
    size_t prefix) {
    return resident->tier == HT_ECRD_DEBUG_VICTIM &&
        resident->tier_position >= victim_count - prefix;
}

static double oracle_final_main_protection_gain(
    const ht_ecrd_telemetry_snapshot_t *stats,
    const ht_ecrd_debug_resident_t *residents, size_t resident_count,
    const ht_ecrd_debug_resident_t *const *mains, size_t main_count,
    const ht_ecrd_debug_resident_t *demotion, size_t subset,
    size_t victim_prefix, bool drop_demotion, double candidate_rate) {
    double gain = candidate_rate;
    size_t direct_drops = 0;
    if (demotion) gain -= demotion->estimated_reduction_rate;
    for (size_t i = 0; i < main_count; ++i) {
        if ((subset & ((size_t)1U << i)) == 0) continue;
        gain -= mains[i]->estimated_reduction_rate;
        direct_drops++;
    }
    size_t main_after = stats->main_entries + 1 -
        (demotion ? 1U : 0U) - direct_drops;
    size_t holes = main_after < stats->main_capacity
        ? stats->main_capacity - main_after : 0;
    for (size_t queue_position = 0;
         queue_position < stats->victim_entries && holes;
         ++queue_position) {
        for (size_t i = 0; i < resident_count; ++i) {
            const ht_ecrd_debug_resident_t *resident = &residents[i];
            if (resident->tier != HT_ECRD_DEBUG_VICTIM ||
                resident->rescue_queue_position != queue_position ||
                oracle_victim_is_in_dropped_prefix(
                    resident, stats->victim_entries, victim_prefix))
                continue;
            gain += resident->estimated_reduction_rate;
            holes--;
            break;
        }
    }
    if (holes && demotion && !drop_demotion) {
        gain += demotion->estimated_reduction_rate;
        holes--;
    }
    for (size_t position = 0;
         position < stats->victim_entries && holes; ++position) {
        const ht_ecrd_debug_resident_t *resident = oracle_tier_position(
            residents, resident_count, HT_ECRD_DEBUG_VICTIM, position);
        if (!resident || resident->rescue_queue_position != SIZE_MAX ||
            oracle_victim_is_in_dropped_prefix(
                resident, stats->victim_entries, victim_prefix))
            continue;
        gain += resident->estimated_reduction_rate;
        holes--;
    }
    return gain;
}

static size_t oracle_popcount(size_t value) {
    size_t count = 0;
    while (value != 0) {
        count += value & 1U;
        value >>= 1;
    }
    return count;
}

static bool oracle_main_is_visible(
    const ht_ecrd_debug_resident_t *resident,
    const ht_ecrd_debug_plan_candidate_t *visible_main,
    size_t visible_main_count) {
    if (!visible_main) return true;
    for (size_t i = 0; i < visible_main_count; ++i)
        if (visible_main[i].resident_slot == resident->resident_slot)
            return true;
    return false;
}

/* Exhaustive reference optimizer over a tiny, fully visible local candidate
 * set.  Victim removals are FIFO prefixes; MAIN plans enumerate every legal
 * demotion, whether that demotion is finally dropped, and every bounded subset
 * of direct-main byte-reclamation alternatives. */
static local_oracle_plan_t two_target_local_oracle(
    const ht_ecrd_telemetry_snapshot_t *stats,
    const ht_ecrd_debug_resident_t *residents, size_t resident_count,
    size_t candidate_external, double candidate_rate,
    size_t maximum_affected, size_t maximum_drops,
    const ht_ecrd_debug_plan_candidate_t *visible_main,
    size_t visible_main_count, size_t visible_victim_count) {
    local_oracle_plan_t best = {0};
    const ht_ecrd_debug_resident_t *mains[10];
    size_t main_count = 0;
    size_t live_external = 0;
    assert(resident_count <= 10);
    for (size_t i = 0; i < resident_count; ++i) {
        assert(live_external <= SIZE_MAX - residents[i].external_bytes);
        live_external += residents[i].external_bytes;
        if (residents[i].tier == HT_ECRD_DEBUG_MAIN &&
            oracle_main_is_visible(&residents[i], visible_main,
                                   visible_main_count)) {
            assert(main_count < sizeof(mains) / sizeof(*mains));
            mains[main_count++] = &residents[i];
        }
    }
    assert(stats->policy_charged_bytes >= live_external);
    size_t fixed = stats->policy_charged_bytes - live_external;
    assert(stats->byte_limit >= fixed);
    size_t external_budget = stats->byte_limit - fixed;
    if (live_external > SIZE_MAX - candidate_external) return best;

    size_t victim_prefix_limit = visible_main
        ? visible_victim_count : stats->victim_entries;
    if (victim_prefix_limit > stats->victim_entries)
        victim_prefix_limit = stats->victim_entries;
    for (size_t prefix = 0; prefix <= victim_prefix_limit; ++prefix) {
        size_t victim = stats->victim_entries + 1 - prefix;
        size_t total = stats->entries + 1 - prefix;
        double loss = 0.0;
        size_t released_external = 0;
        size_t released_victim_external = 0;
        for (size_t i = 0; i < prefix; ++i) {
            const ht_ecrd_debug_resident_t *tail = oracle_tier_position(
                residents, resident_count, HT_ECRD_DEBUG_VICTIM,
                stats->victim_entries - 1 - i);
            assert(tail);
            loss += tail->estimated_reduction_rate;
            released_external += tail->external_bytes;
            released_victim_external += tail->external_bytes;
        }
        size_t external = live_external + candidate_external -
            released_external;
        size_t victim_external = stats->victim_external_bytes +
            candidate_external - released_victim_external;
        local_oracle_plan_t plan = {
            .feasible = stats->victim_capacity != 0 &&
                victim <= stats->victim_capacity &&
                total <= stats->main_capacity + stats->victim_capacity &&
                external <= external_budget &&
                victim_external <= stats->victim_external_byte_target &&
                prefix <= maximum_affected && prefix <= maximum_drops &&
                candidate_rate > 0.0 &&
                oracle_rate_wins(candidate_rate, loss),
            .target = ORACLE_TARGET_VICTIM,
            .irreversible_loss_rate = loss,
            .net_gain_rate = candidate_rate - loss,
            .drop_count = prefix,
            .affected_count = prefix,
        };
        if (oracle_plan_better(&plan, &best)) best = plan;
    }

    bool needs_demotion = stats->main_entries >= stats->main_capacity;
    size_t choices = needs_demotion ? main_count : 1;
    for (size_t choice = 0; choice < choices; ++choice) {
        const ht_ecrd_debug_resident_t *demotion = NULL;
        if (needs_demotion) {
            demotion = mains[choice];
            if (!oracle_rate_wins(candidate_rate,
                                  demotion->estimated_reduction_rate))
                continue;
        }
        for (size_t prefix = 0; prefix <= victim_prefix_limit; ++prefix) {
            for (unsigned drop_demotion = 0;
                 drop_demotion <= (unsigned)needs_demotion;
                 ++drop_demotion) {
                size_t subset_limit = (size_t)1U << main_count;
                for (size_t subset = 0; subset < subset_limit; ++subset) {
                    if (needs_demotion && (subset & ((size_t)1U << choice)))
                        continue;
                    size_t direct_drops = oracle_popcount(subset);
                    size_t drops = prefix + drop_demotion + direct_drops;
                    size_t affected = prefix + direct_drops +
                        (needs_demotion ? 1U : 0U);
                    if (drops > maximum_affected || drops > maximum_drops ||
                        affected > maximum_affected)
                        continue;
                    size_t main = stats->main_entries + 1 -
                        (needs_demotion ? 1U : 0U) - direct_drops;
                    size_t victim = stats->victim_entries +
                        (needs_demotion ? 1U : 0U) - prefix -
                        drop_demotion;
                    size_t total = stats->entries + 1 - drops;
                    double loss = drop_demotion
                        ? demotion->estimated_reduction_rate : 0.0;
                    size_t released_external = drop_demotion
                        ? demotion->external_bytes : 0;
                    size_t released_victim_external = 0;
                    for (size_t i = 0; i < prefix; ++i) {
                        const ht_ecrd_debug_resident_t *tail =
                            oracle_tier_position(
                                residents, resident_count,
                                HT_ECRD_DEBUG_VICTIM,
                                stats->victim_entries - 1 - i);
                        assert(tail);
                        loss += tail->estimated_reduction_rate;
                        released_external += tail->external_bytes;
                        released_victim_external += tail->external_bytes;
                    }
                    for (size_t i = 0; i < main_count; ++i) {
                        if ((subset & ((size_t)1U << i)) == 0) continue;
                        loss += mains[i]->estimated_reduction_rate;
                        released_external += mains[i]->external_bytes;
                    }
                    size_t external = live_external + candidate_external -
                        released_external;
                    size_t victim_external =
                        stats->victim_external_bytes -
                        released_victim_external;
                    if (needs_demotion && !drop_demotion)
                        victim_external += demotion->external_bytes;
                    local_oracle_plan_t plan = {
                        .feasible = main <= stats->main_capacity &&
                            victim <= stats->victim_capacity &&
                            total <= stats->main_capacity +
                                stats->victim_capacity &&
                            external <= external_budget &&
                            victim_external <=
                                stats->victim_external_byte_target &&
                            oracle_rate_wins(candidate_rate, loss),
                        .target = ORACLE_TARGET_MAIN,
                        .irreversible_loss_rate = loss,
                        .net_gain_rate = candidate_rate - loss,
                        .main_protection_gain_rate =
                            oracle_final_main_protection_gain(
                                stats, residents, resident_count, mains,
                                main_count, demotion, subset, prefix,
                                drop_demotion != 0, candidate_rate),
                        .drop_count = drops,
                        .affected_count = affected,
                    };
                    if (oracle_plan_better(&plan, &best)) best = plan;
                }
            }
        }
    }
    return best;
}

/* Independent exhaustive oracle for the bounded victim-tail-prefix problem.
 * It consumes only public debug/telemetry snapshots and shares no cache
 * planner code. */
static victim_oracle_plan_t victim_prefix_oracle(
    const ht_ecrd_telemetry_snapshot_t *stats,
    const ht_ecrd_debug_resident_t *residents, size_t resident_count,
    size_t candidate_external, double candidate_rate,
    size_t maximum_drops) {
    victim_oracle_plan_t result = {0};
    if (stats->victim_capacity == 0 || candidate_rate <= 0.0 ||
        candidate_external > stats->victim_external_byte_target)
        return result;
    size_t live_external = 0;
    for (size_t i = 0; i < resident_count; ++i) {
        assert(live_external <= SIZE_MAX - residents[i].external_bytes);
        live_external += residents[i].external_bytes;
    }
    assert(stats->policy_charged_bytes >= live_external);
    size_t fixed = stats->policy_charged_bytes - live_external;
    size_t external_budget = stats->byte_limit - fixed;
    if (live_external > SIZE_MAX - candidate_external ||
        stats->victim_external_bytes > SIZE_MAX - candidate_external)
        return result;
    size_t total = stats->entries + 1;
    size_t victim = stats->victim_entries + 1;
    size_t external = live_external + candidate_external;
    size_t victim_external =
        stats->victim_external_bytes + candidate_external;
    size_t remaining_victims = stats->victim_entries;

    while (victim > stats->victim_capacity ||
           total > stats->main_capacity + stats->victim_capacity ||
           external > external_budget ||
           victim_external > stats->victim_external_byte_target) {
        if (remaining_victims == 0 || result.drop_count >= maximum_drops)
            return (victim_oracle_plan_t){0};
        size_t tail_position = remaining_victims - 1;
        const ht_ecrd_debug_resident_t *tail = NULL;
        for (size_t i = 0; i < resident_count; ++i) {
            if (residents[i].tier == HT_ECRD_DEBUG_VICTIM &&
                residents[i].tier_position == tail_position) {
                tail = &residents[i];
                break;
            }
        }
        assert(tail);
        result.irreversible_loss_rate += tail->estimated_reduction_rate;
        result.drop_count++;
        if (!(candidate_rate > result.irreversible_loss_rate +
              result.irreversible_loss_rate / 16.0))
            return (victim_oracle_plan_t){0};
        assert(total != 0 && victim != 0 &&
               external >= tail->external_bytes &&
               victim_external >= tail->external_bytes);
        total--;
        victim--;
        external -= tail->external_bytes;
        victim_external -= tail->external_bytes;
        remaining_victims--;
    }
    result.feasible = true;
    return result;
}

static ht_ecrd_t *make_oracle_cache(test_context_t *context) {
    size_t fixed = fixed_bytes(17, entry_hash);
    ht_ecrd_t *cache = make_cache_full(
        17, fixed + 1600, UINT64_MAX, 17, entry_hash, context);
    assert(cache);
    for (uint64_t key = 1; key <= 14; ++key) {
        test_entry_t entry = {key, key};
        ht_ecrd_value_t protected_value = value(0, 1000 + key);
        assert(request_put(cache, &entry, 1, &protected_value) ==
               HT_ECRD_PUT_OK);
    }
    const ht_ecrd_value_t victim_values[] = {
        {0, 1}, {50, 2}, {0, 3},
    };
    for (size_t i = 0; i < 3; ++i) {
        test_entry_t entry = {100 + i, 100 + i};
        assert(request_put(cache, &entry, 1, &victim_values[i]) ==
               HT_ECRD_PUT_OK);
    }
    return cache;
}

static void test_victim_prefix_planner_matches_local_oracle(void) {
    for (size_t candidate_external = 0; candidate_external <= 201;
         candidate_external += candidate_external < 190 ? 10 : 1) {
        for (uint64_t candidate_cost = 1; candidate_cost <= 12;
             candidate_cost += 11) {
            test_context_t context = {0};
            ht_ecrd_t *cache = make_oracle_cache(&context);
            ht_ecrd_request_t request = miss(cache, 1000, 1);
            ht_ecrd_telemetry_snapshot_t before, after;
            ht_ecrd_telemetry_snapshot(cache, &before);
            ht_ecrd_debug_resident_t residents[17];
            ht_ecrd_debug_history_t history[9];
            size_t resident_count = 0, history_count = 0;
            assert(ht_ecrd_debug_snapshot(
                cache, residents, 17, &resident_count,
                history, 9, &history_count));
            victim_oracle_plan_t oracle = victim_prefix_oracle(
                &before, residents, resident_count, candidate_external,
                common_decay_candidate_rate(
                    candidate_cost, HT_ECRD_DEMAND_EVENT_UNIT), 17);
            test_entry_t candidate = {1000, 1000};
            ht_ecrd_value_t metadata = value(
                candidate_external, candidate_cost);
            ht_ecrd_put_result_t result = ht_ecrd_put(
                cache, &request, &candidate, sizeof(candidate),
                &metadata, NULL);
            ht_ecrd_telemetry_snapshot(cache, &after);
            bool selected_victim = after.victim_target_admissions ==
                before.victim_target_admissions + 1;
            if (oracle.feasible) {
                assert(result == HT_ECRD_PUT_OK);
                assert(selected_victim);
                assert(after.evictions ==
                       before.evictions + oracle.drop_count);
            } else {
                assert(ht_ecrd_put_result_is_admission_rejection(result));
                assert(!selected_victim);
                assert(after.evictions == before.evictions);
            }
            assert(ht_ecrd_debug_validate(cache));
            ht_ecrd_destroy(cache);
        }
    }
}

static void test_two_target_planner_matches_exhaustive_zero_byte_oracle(void) {
    for (uint64_t candidate_cost = 1; candidate_cost <= 20;
         ++candidate_cost) {
        test_context_t context = {0};
        ht_ecrd_t *cache = make_cache_full(
            3, 65536, 1000, 3, entry_hash, &context);
        assert(cache);
        const uint64_t costs[] = {50, 10, 5};
        for (size_t i = 0; i < 3; ++i) {
            test_entry_t entry = {i + 1, i + 1};
            ht_ecrd_value_t metadata = value(0, costs[i]);
            assert(request_put(cache, &entry, 1, &metadata) ==
                   HT_ECRD_PUT_OK);
        }

        ht_ecrd_telemetry_snapshot_t before;
        ht_ecrd_telemetry_snapshot(cache, &before);
        assert(before.main_entries == 2 && before.victim_entries == 1);
        ht_ecrd_debug_resident_t residents[4];
        size_t resident_count = 0, history_count = 0;
        assert(ht_ecrd_debug_snapshot(cache, residents, 4,
                                      &resident_count, NULL, 0,
                                      &history_count));
        local_oracle_plan_t oracle = two_target_local_oracle(
            &before, residents, resident_count, 0,
            common_decay_candidate_rate(
                candidate_cost, HT_ECRD_DEMAND_EVENT_UNIT),
            3, 3, NULL, 0, 0);
        uint64_t old_keys[4];
        double old_rates[4];
        for (size_t i = 0; i < resident_count; ++i) {
            old_keys[i] = ((const test_entry_t *)residents[i].entry)->key;
            old_rates[i] = residents[i].estimated_reduction_rate;
        }

        test_entry_t candidate = {100, 100};
        ht_ecrd_value_t candidate_value = value(0, candidate_cost);
        ht_ecrd_put_result_t result = request_put(
            cache, &candidate, 1, &candidate_value);
        if (!oracle.feasible) {
            assert(ht_ecrd_put_result_is_admission_rejection(result));
        } else {
            assert(result == HT_ECRD_PUT_OK);
            ht_ecrd_debug_resident_t after[4];
            ht_ecrd_debug_history_t after_history[4];
            size_t after_count = 0;
            assert(ht_ecrd_debug_snapshot(cache, after, 4, &after_count,
                                          after_history, 4,
                                          &history_count));
            const ht_ecrd_debug_resident_t *placed = NULL;
            for (size_t i = 0; i < after_count; ++i) {
                const test_entry_t *entry = after[i].entry;
                if (entry->key == candidate.key) placed = &after[i];
            }
            assert(placed);
            assert((placed->tier == HT_ECRD_DEBUG_MAIN) ==
                   (oracle.target == ORACLE_TARGET_MAIN));

            double actual_loss = 0.0;
            size_t actual_drops = 0;
            for (size_t i = 0; i < resident_count; ++i) {
                bool retained = false;
                for (size_t j = 0; j < after_count; ++j) {
                    const test_entry_t *now = after[j].entry;
                    if (old_keys[i] == now->key) {
                        retained = true;
                        break;
                    }
                }
                if (!retained) {
                    actual_loss += old_rates[i];
                    actual_drops++;
                }
            }
            assert(actual_loss == oracle.irreversible_loss_rate);
            assert(actual_drops == oracle.drop_count);
        }
        assert(ht_ecrd_debug_validate(cache));
        ht_ecrd_destroy(cache);
    }
}

static void test_two_target_planner_matches_exhaustive_byte_oracle(void) {
    const size_t candidate_bytes[] = {0, 30, 80, 110, 300};
    const uint64_t candidate_costs[] = {1, 6, 25, 60, 120};
    for (size_t byte_case = 0;
         byte_case < sizeof(candidate_bytes) / sizeof(*candidate_bytes);
         ++byte_case) {
        for (size_t cost_case = 0;
             cost_case < sizeof(candidate_costs) /
                 sizeof(*candidate_costs);
             ++cost_case) {
            test_context_t context = {0};
            size_t fixed = fixed_bytes(5, entry_hash);
            ht_ecrd_t *cache = make_cache_full(
                5, fixed + 800, 1000, 5, entry_hash, &context);
            assert(cache);
            const size_t resident_bytes[] = {80, 50, 0, 70, 20};
            const uint64_t resident_costs[] = {100, 40, 30, 20, 5};
            for (size_t i = 0; i < 5; ++i) {
                test_entry_t entry = {i + 1, i + 1};
                ht_ecrd_value_t metadata = value(
                    resident_bytes[i], resident_costs[i]);
                assert(request_put(cache, &entry, 1, &metadata) ==
                       HT_ECRD_PUT_OK);
            }

            ht_ecrd_telemetry_snapshot_t before;
            ht_ecrd_telemetry_snapshot(cache, &before);
            assert(before.main_entries == 4 && before.victim_entries == 1);
            ht_ecrd_debug_resident_t residents[6];
            size_t resident_count = 0, history_count = 0;
            assert(ht_ecrd_debug_snapshot(cache, residents, 6,
                                          &resident_count, NULL, 0,
                                          &history_count));
            local_oracle_plan_t oracle = two_target_local_oracle(
                &before, residents, resident_count,
                candidate_bytes[byte_case],
                common_decay_candidate_rate(
                    candidate_costs[cost_case],
                    HT_ECRD_DEMAND_EVENT_UNIT),
                5, 5, NULL, 0, 0);
            uint64_t old_keys[6];
            double old_rates[6];
            for (size_t i = 0; i < resident_count; ++i) {
                old_keys[i] =
                    ((const test_entry_t *)residents[i].entry)->key;
                old_rates[i] = residents[i].estimated_reduction_rate;
            }

            test_entry_t candidate = {100, 100};
            ht_ecrd_value_t metadata = value(
                candidate_bytes[byte_case], candidate_costs[cost_case]);
            ht_ecrd_put_result_t result = request_put(
                cache, &candidate, 1, &metadata);
            if (!oracle.feasible) {
                assert(ht_ecrd_put_result_is_admission_rejection(result));
            } else {
                assert(result == HT_ECRD_PUT_OK);
                ht_ecrd_debug_resident_t after[6];
                ht_ecrd_debug_history_t after_history[6];
                size_t after_count = 0;
                assert(ht_ecrd_debug_snapshot(
                    cache, after, 6, &after_count, after_history, 6,
                    &history_count));
                const ht_ecrd_debug_resident_t *placed = NULL;
                for (size_t i = 0; i < after_count; ++i)
                    if (((const test_entry_t *)after[i].entry)->key ==
                        candidate.key)
                        placed = &after[i];
                assert(placed);
                assert((placed->tier == HT_ECRD_DEBUG_MAIN) ==
                       (oracle.target == ORACLE_TARGET_MAIN));
                double actual_loss = 0.0;
                size_t actual_drops = 0;
                for (size_t i = 0; i < resident_count; ++i) {
                    bool retained = false;
                    for (size_t j = 0; j < after_count; ++j)
                        if (((const test_entry_t *)after[j].entry)->key ==
                            old_keys[i])
                            retained = true;
                    if (!retained) {
                        actual_loss += old_rates[i];
                        actual_drops++;
                    }
                }
                assert(actual_loss == oracle.irreversible_loss_rate);
                assert(actual_drops == oracle.drop_count);
            }
            assert(ht_ecrd_debug_validate(cache));
            ht_ecrd_destroy(cache);
        }
    }
}

static void test_visible_and_global_oracles_separate_sampling_regret(void) {
    for (uint64_t candidate_cost = 1; candidate_cost <= 120;
         candidate_cost += 7) {
        test_context_t context = {0};
        ht_ecrd_config_t config = {
            .capacity = 5,
            .entry_size = sizeof(test_entry_t),
            .max_bytes = 65536,
            .eviction_sample_steps = 2,
            .eviction_sample_scores = 2,
            .max_selection_batches = 1,
            .max_affected_entries_per_admission = 5,
            .demand_exposure_window_requests = 1000,
            .hash_fn = entry_hash,
            .eq_fn = entry_equal,
            .dispose_fn = dispose_entry,
            .user_ctx = &context,
        };
        ht_ecrd_t *cache = ht_ecrd_create(&config);
        assert(cache);
        const uint64_t costs[5] = {100, 80, 60, 40, 20};
        for (size_t i = 0; i < 5; ++i) {
            test_entry_t entry = {i + 1, i + 1};
            ht_ecrd_value_t metadata = value(0, costs[i]);
            assert(request_put(cache, &entry, 1, &metadata) ==
                   HT_ECRD_PUT_OK);
        }

        ht_ecrd_telemetry_snapshot_t before;
        ht_ecrd_telemetry_snapshot(cache, &before);
        ht_ecrd_debug_resident_t residents[5];
        size_t resident_count = 0, history_count = 0;
        assert(ht_ecrd_debug_snapshot(cache, residents, 5,
                                      &resident_count, NULL, 0,
                                      &history_count));
        ht_ecrd_debug_plan_candidate_t visible_main[5], visible_victim[5];
        ht_ecrd_debug_plan_cursor_t cursor;
        size_t visible_main_count = 0, visible_victim_count = 0;
        assert(ht_ecrd_debug_admission_snapshot(
            cache, visible_main, 5, &visible_main_count,
            visible_victim, 5, &visible_victim_count, &cursor));
        assert(visible_main_count == 2 && visible_victim_count == 1);
        local_oracle_plan_t visible = two_target_local_oracle(
            &before, residents, resident_count, 0,
            common_decay_candidate_rate(
                candidate_cost, HT_ECRD_DEMAND_EVENT_UNIT),
            5, 5, visible_main,
            visible_main_count, visible_victim_count);
        local_oracle_plan_t global = two_target_local_oracle(
            &before, residents, resident_count, 0,
            common_decay_candidate_rate(
                candidate_cost, HT_ECRD_DEMAND_EVENT_UNIT),
            5, 5, NULL, 0, 0);
        if (visible.feasible) {
            assert(global.feasible);
            assert(global.net_gain_rate >= visible.net_gain_rate);
        }

        uint64_t old_keys[5];
        double old_rates[5];
        for (size_t i = 0; i < resident_count; ++i) {
            old_keys[i] = ((const test_entry_t *)residents[i].entry)->key;
            old_rates[i] = residents[i].estimated_reduction_rate;
        }
        test_entry_t candidate = {1000, 1000};
        ht_ecrd_value_t metadata = value(0, candidate_cost);
        ht_ecrd_put_result_t result = request_put(
            cache, &candidate, 1, &metadata);
        if (!visible.feasible) {
            assert(ht_ecrd_put_result_is_admission_rejection(result));
        } else {
            assert(result == HT_ECRD_PUT_OK);
            ht_ecrd_debug_resident_t after[5];
            ht_ecrd_debug_history_t after_history[5];
            size_t after_count = 0;
            assert(ht_ecrd_debug_snapshot(cache, after, 5, &after_count,
                                          after_history, 5,
                                          &history_count));
            double actual_loss = 0.0;
            for (size_t i = 0; i < resident_count; ++i) {
                bool retained = false;
                for (size_t j = 0; j < after_count; ++j)
                    if (((const test_entry_t *)after[j].entry)->key ==
                        old_keys[i])
                        retained = true;
                if (!retained) actual_loss += old_rates[i];
            }
            assert(actual_loss == visible.irreversible_loss_rate);
        }
        assert(ht_ecrd_debug_validate(cache));
        ht_ecrd_destroy(cache);
    }
}

#ifdef HT_ECRD_ORACLE_ONLY
static void test_seeded_visible_oracle_differential_sweep(
    size_t trials, uint64_t seed) {
    uint64_t random = seed;
    size_t accepted = 0, rejected = 0;
    size_t sampling_regret = 0;
    double total_sampling_regret = 0.0, maximum_sampling_regret = 0.0;
    oracle_replay_t sampling_replay = {0};
    for (size_t trial = 0; trial < trials; ++trial) {
        random ^= random << 13;
        random ^= random >> 7;
        random ^= random << 17;
        uint32_t sample = (uint32_t)(random % 3) + 1;
        test_context_t context = {0};
        ht_ecrd_config_t config = {
            .capacity = 5,
            .entry_size = sizeof(test_entry_t),
            .max_bytes = 65536,
            .eviction_sample_steps = sample,
            .eviction_sample_scores = sample,
            .max_selection_batches = 1,
            .max_affected_entries_per_admission = 5,
            .demand_exposure_window_requests = UINT64_MAX,
            .hash_fn = entry_hash,
            .eq_fn = entry_equal,
            .dispose_fn = dispose_entry,
            .user_ctx = &context,
        };
        ht_ecrd_t *cache = ht_ecrd_create(&config);
        assert(cache);
        uint64_t resident_costs[5];
        for (size_t i = 0; i < 5; ++i) {
            random ^= random << 13;
            random ^= random >> 7;
            random ^= random << 17;
            test_entry_t entry = {i + 1, i + 1};
            resident_costs[i] = random % 200 + 1;
            ht_ecrd_value_t metadata = value(0, resident_costs[i]);
            assert(request_put(cache, &entry, 1, &metadata) ==
                   HT_ECRD_PUT_OK);
        }
        random ^= random << 13;
        random ^= random >> 7;
        random ^= random << 17;
        uint64_t candidate_cost = random % 200 + 1;

        ht_ecrd_telemetry_snapshot_t before;
        ht_ecrd_telemetry_snapshot(cache, &before);
        ht_ecrd_debug_resident_t residents[5];
        size_t resident_count = 0, history_count = 0;
        assert(ht_ecrd_debug_snapshot(cache, residents, 5,
                                      &resident_count, NULL, 0,
                                      &history_count));
        ht_ecrd_debug_plan_candidate_t visible_main[5], visible_victim[5];
        ht_ecrd_debug_plan_cursor_t cursor;
        size_t visible_main_count = 0, visible_victim_count = 0;
        assert(ht_ecrd_debug_admission_snapshot(
            cache, visible_main, 5, &visible_main_count,
            visible_victim, 5, &visible_victim_count, &cursor));
        double candidate_rate = common_decay_candidate_rate(
            candidate_cost, HT_ECRD_DEMAND_EVENT_UNIT);
        local_oracle_plan_t visible = two_target_local_oracle(
            &before, residents, resident_count, 0,
            candidate_rate, 5, 5, visible_main,
            visible_main_count, visible_victim_count);
        local_oracle_plan_t global = two_target_local_oracle(
            &before, residents, resident_count, 0,
            candidate_rate, 5, 5, NULL, 0, 0);
        if (global.feasible &&
            (!visible.feasible ||
             global.net_gain_rate > visible.net_gain_rate)) {
            double visible_gain = visible.feasible
                ? visible.net_gain_rate : 0.0;
            double regret = global.net_gain_rate - visible_gain;
            sampling_regret++;
            total_sampling_regret += regret;
            if (regret > maximum_sampling_regret)
                maximum_sampling_regret = regret;
            oracle_record_replay(&sampling_replay, trial, sample,
                                 resident_costs, candidate_cost);
        }

        uint64_t old_keys[5];
        double old_rates[5];
        for (size_t i = 0; i < resident_count; ++i) {
            old_keys[i] = ((const test_entry_t *)residents[i].entry)->key;
            old_rates[i] = residents[i].estimated_reduction_rate;
        }
        test_entry_t candidate = {1000 + trial, trial};
        ht_ecrd_value_t metadata = value(0, candidate_cost);
        ht_ecrd_put_result_t result = request_put(
            cache, &candidate, 1, &metadata);
        if (result == HT_ECRD_PUT_OK) {
            accepted++;
            assert(visible.feasible);
            ht_ecrd_debug_resident_t after[5];
            ht_ecrd_debug_history_t after_history[5];
            size_t after_count = 0;
            assert(ht_ecrd_debug_snapshot(
                cache, after, 5, &after_count, after_history, 5,
                &history_count));
            double actual_loss = 0.0;
            for (size_t i = 0; i < resident_count; ++i) {
                bool retained = false;
                for (size_t j = 0; j < after_count; ++j)
                    if (((const test_entry_t *)after[j].entry)->key ==
                        old_keys[i])
                        retained = true;
                if (!retained) actual_loss += old_rates[i];
            }
            assert(oracle_rate_wins(candidate_rate, actual_loss));
            assert(oracle_rate_not_less(
                actual_loss, visible.irreversible_loss_rate));
        } else {
            rejected++;
            assert(ht_ecrd_put_result_is_admission_rejection(result));
        }
        assert(ht_ecrd_debug_validate(cache));
        ht_ecrd_destroy(cache);
    }
    assert(accepted + rejected == trials);
    assert(sampling_regret <= trials);
    printf("ecrd oracle seed=%llu cases=%zu accepted=%zu rejected=%zu "
           "sampling_regret=%zu "
           "sampling_total=%.9g sampling_max=%.9g",
           (unsigned long long)seed, trials, accepted, rejected,
           sampling_regret, total_sampling_regret,
           maximum_sampling_regret);
    oracle_print_replay("sampling_replay", &sampling_replay);
    putchar('\n');
}

static uint64_t oracle_random_next(uint64_t *state) {
    *state ^= *state << 13;
    *state ^= *state >> 7;
    *state ^= *state << 17;
    return *state;
}

static ht_ecrd_t *make_broad_oracle_cache(
    size_t capacity, size_t external_budget, uint32_t sample_steps,
    uint32_t sample_scores, uint32_t batches, uint32_t maximum_affected,
    uint64_t exposure_window, test_context_t *context) {
    ht_ecrd_config_t config = {
        .capacity = capacity,
        .entry_size = sizeof(test_entry_t),
        .max_bytes = 1024 * 1024,
        .eviction_sample_steps = sample_steps,
        .eviction_sample_scores = sample_scores,
        .max_selection_batches = batches,
        .max_affected_entries_per_admission = maximum_affected,
        .demand_exposure_window_requests = exposure_window,
        .hash_fn = entry_hash,
        .eq_fn = entry_equal,
        .dispose_fn = dispose_entry,
        .user_ctx = context,
    };
    ht_ecrd_t *probe = ht_ecrd_create(&config);
    assert(probe);
    ht_ecrd_telemetry_snapshot_t stats;
    assert(ht_ecrd_telemetry_snapshot(probe, &stats));
    ht_ecrd_destroy(probe);
    assert(stats.policy_charged_bytes <= SIZE_MAX - external_budget);
    config.max_bytes = stats.policy_charged_bytes + external_budget;
    return ht_ecrd_create(&config);
}

static void print_broad_oracle_replay(
    const char *kind, uint64_t seed, size_t trial) {
    printf(" %s_replay=--replay=0x%llx:%zu", kind,
           (unsigned long long)seed, trial);
}

/* Exercise the local oracle over reachable variable-size states. Sampling
 * regret remains diagnostic; feasibility, loss accounting, and hysteresis
 * remain hard assertions. */
static void test_broad_oracle_differential_sweep(
    size_t trials, uint64_t seed) {
    uint64_t random = seed;
    size_t completed = 0, attempts = 0;
    size_t accepted = 0, rejected = 0;
    size_t sampling_regret = 0;
    size_t one_drop_missed = 0;
    size_t first_sampling = SIZE_MAX;
    while (completed < trials) {
        assert(attempts++ < trials * 20 + 20);
        size_t capacity = 2 + oracle_random_next(&random) % 9;
        uint32_t steps = 1 + (uint32_t)(
            oracle_random_next(&random) % capacity);
        uint32_t scores = 1 + (uint32_t)(
            oracle_random_next(&random) % capacity);
        uint32_t batches = 1 + (uint32_t)(
            oracle_random_next(&random) % 3);
        uint32_t maximum_affected = 1 + (uint32_t)(
            oracle_random_next(&random) % capacity);
        uint64_t exposure_window = 1 + oracle_random_next(&random) % 5;
        size_t external_budget = 32 + oracle_random_next(&random) % 225;
        size_t victim_capacity = capacity / 8 + (capacity % 8 != 0);
        size_t main_capacity = capacity - victim_capacity;
        size_t victim_budget = external_budget / 8;
        size_t external[10] = {0};
        uint64_t costs[10] = {0};
        size_t victim_remaining = victim_budget;
        for (size_t i = main_capacity; i < capacity; ++i) {
            size_t remaining_slots = capacity - i;
            size_t limit = remaining_slots == 0
                ? 0 : victim_remaining / remaining_slots;
            external[i] = limit == 0
                ? 0 : oracle_random_next(&random) % (limit + 1);
            victim_remaining -= external[i];
            costs[i] = 1 + oracle_random_next(&random) % 50;
        }
        size_t used = victim_budget - victim_remaining;
        size_t main_remaining = external_budget - used;
        for (size_t i = 0; i < main_capacity; ++i) {
            size_t remaining_slots = main_capacity - i;
            size_t limit = main_remaining / (remaining_slots + 1);
            external[i] = limit == 0
                ? 0 : oracle_random_next(&random) % (limit + 1);
            main_remaining -= external[i];
            costs[i] = 100 + oracle_random_next(&random) % 200;
        }
        used = external_budget - main_remaining;

        test_context_t context = {0};
        ht_ecrd_t *cache = make_broad_oracle_cache(
            capacity, external_budget, steps, scores, batches,
            maximum_affected, exposure_window, &context);
        assert(cache);
        bool reachable = true;
        for (size_t i = 0; i < capacity; ++i) {
            test_entry_t entry = {i + 1, i + 1};
            ht_ecrd_value_t metadata = value(external[i], costs[i]);
            if (request_put(cache, &entry, 1, &metadata) !=
                HT_ECRD_PUT_OK) {
                reachable = false;
                break;
            }
        }
        if (!reachable) {
            ht_ecrd_destroy(cache);
            continue;
        }

        uint64_t candidate_key = UINT64_C(0x8000000000000000) + completed;
        unsigned prior_misses = (unsigned)(oracle_random_next(&random) % 4);
        for (unsigned i = 0; i < prior_misses; ++i) {
            ht_ecrd_request_t prior = miss(cache, candidate_key, 1);
            assert(ht_ecrd_abandon(cache, &prior));
        }
        size_t free_external = external_budget - used;
        size_t candidate_external;
        switch (oracle_random_next(&random) % 5) {
        case 0:
            candidate_external = 0;
            break;
        case 1:
            candidate_external = free_external;
            break;
        case 2:
            candidate_external = free_external < external_budget
                ? free_external + 1 : free_external;
            break;
        case 3:
            candidate_external = victim_budget < external_budget
                ? victim_budget + 1 : victim_budget;
            break;
        default:
            candidate_external = oracle_random_next(&random) %
                (external_budget + 1);
            break;
        }
        uint64_t candidate_cost = 1 + oracle_random_next(&random) % 350;
        ht_ecrd_request_t request = miss(cache, candidate_key, 1);
        double candidate_rate = common_decay_candidate_rate(
            candidate_cost, request.demand_event_mass);

        ht_ecrd_telemetry_snapshot_t before;
        assert(ht_ecrd_telemetry_snapshot(cache, &before));
        ht_ecrd_debug_resident_t residents[10];
        ht_ecrd_debug_history_t before_history[10];
        size_t resident_count = 0, history_count = 0;
        assert(ht_ecrd_debug_snapshot(cache, residents, 10,
                                      &resident_count, before_history, 10,
                                      &history_count));
        ht_ecrd_debug_plan_candidate_t visible_main[10];
        ht_ecrd_debug_plan_candidate_t visible_victim[10];
        ht_ecrd_debug_plan_cursor_t cursor;
        size_t visible_main_count = 0, visible_victim_count = 0;
        assert(ht_ecrd_debug_admission_snapshot(
            cache, visible_main, 10, &visible_main_count,
            visible_victim, 10, &visible_victim_count, &cursor));
        local_oracle_plan_t visible = two_target_local_oracle(
            &before, residents, resident_count, candidate_external,
            candidate_rate, maximum_affected, maximum_affected, visible_main,
            visible_main_count, visible_victim_count);
        local_oracle_plan_t one_drop = two_target_local_oracle(
            &before, residents, resident_count, candidate_external,
            candidate_rate, maximum_affected, 1, visible_main,
            visible_main_count, visible_victim_count);
        local_oracle_plan_t global = two_target_local_oracle(
            &before, residents, resident_count, candidate_external,
            candidate_rate, maximum_affected, maximum_affected, NULL, 0, 0);
        if (global.feasible &&
            (!visible.feasible ||
             global.net_gain_rate > visible.net_gain_rate)) {
            sampling_regret++;
            if (first_sampling == SIZE_MAX) first_sampling = completed;
        }

        uint64_t old_keys[10];
        double old_rates[10];
        for (size_t i = 0; i < resident_count; ++i) {
            old_keys[i] = ((const test_entry_t *)residents[i].entry)->key;
            old_rates[i] = residents[i].estimated_reduction_rate;
        }
        test_entry_t candidate = {candidate_key, completed};
        ht_ecrd_value_t metadata = value(
            candidate_external, candidate_cost);
        ht_ecrd_put_result_t result = ht_ecrd_put(
            cache, &request, &candidate, sizeof(candidate), &metadata, NULL);
        if (result == HT_ECRD_PUT_OK) {
            accepted++;
            assert(visible.feasible);
            ht_ecrd_debug_resident_t after[10];
            ht_ecrd_debug_history_t after_history[10];
            size_t after_count = 0;
            assert(ht_ecrd_debug_snapshot(cache, after, 10, &after_count,
                                          after_history, 10,
                                          &history_count));
            double actual_loss = 0.0;
            for (size_t i = 0; i < resident_count; ++i) {
                bool retained = false;
                for (size_t j = 0; j < after_count; ++j)
                    if (((const test_entry_t *)after[j].entry)->key ==
                        old_keys[i])
                        retained = true;
                if (!retained) actual_loss += old_rates[i];
            }
            assert(oracle_rate_wins(candidate_rate, actual_loss));
            assert(oracle_rate_not_less(
                actual_loss, visible.irreversible_loss_rate));
            if (one_drop.feasible)
                assert(oracle_rate_not_less(
                    one_drop.irreversible_loss_rate, actual_loss));
        } else {
            rejected++;
            assert(ht_ecrd_put_result_is_admission_rejection(result));
            if (one_drop.feasible) one_drop_missed++;
        }
        assert(ht_ecrd_debug_validate(cache));
        ht_ecrd_destroy(cache);
        completed++;
    }
    assert(one_drop_missed == 0);
    printf("ecrd broad oracle seed=0x%llx cases=%zu accepted=%zu "
           "rejected=%zu one_drop_missed=%zu sampling_regret=%zu",
           (unsigned long long)seed, trials, accepted, rejected,
           one_drop_missed, sampling_regret);
    if (first_sampling != SIZE_MAX)
        print_broad_oracle_replay("sampling", seed, first_sampling);
    putchar('\n');
}
#endif
#endif

static ht_ecrd_put_result_t aggregate_margin_result(
    uint64_t candidate_cost, ht_ecrd_telemetry_snapshot_t *stats) {
    test_context_t context = {0};
    size_t fixed = fixed_bytes(3, entry_hash);
    ht_ecrd_t *cache = make_cache_full(3, fixed + 120, 1000, 3,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t first = {1, 1}, second = {2, 2}, candidate = {3, 3};
    ht_ecrd_value_t resident_value = value(60, 16);
    ht_ecrd_value_t candidate_value = value(100, candidate_cost);
    assert(request_put(cache, &first, 1, &resident_value) ==
           HT_ECRD_PUT_OK);
    assert(request_put(cache, &second, 1, &resident_value) ==
           HT_ECRD_PUT_OK);
    ht_ecrd_put_result_t result = request_put(
        cache, &candidate, 1, &candidate_value);
    ht_ecrd_telemetry_snapshot(cache, stats);
#ifdef HT_ECRD_DEBUG
    assert(ht_ecrd_debug_validate(cache));
#endif
    ht_ecrd_destroy(cache);
    return result;
}

static void test_aggregate_hysteresis(void) {
    ht_ecrd_telemetry_snapshot_t stats;
    assert(aggregate_margin_result(34, &stats) ==
           HT_ECRD_PUT_REJECTED_FINAL_LOSS);
    assert(stats.entries == 2 && stats.evictions == 0);
    assert(aggregate_margin_result(35, &stats) == HT_ECRD_PUT_OK);
    assert(stats.entries == 1 && stats.evictions == 2);
}

static void test_aggregate_loss_rejects_two_expensive_drops(void) {
    test_context_t context = {0};
    size_t fixed = fixed_bytes(3, entry_hash);
    ht_ecrd_t *cache = make_cache_full(
        3, fixed + 120, 1000, 3, entry_hash, &context);
    assert(cache);
    test_entry_t first = {1, 1}, second = {2, 2}, candidate = {3, 3};
    ht_ecrd_value_t resident_value = value(60, 540);
    ht_ecrd_value_t candidate_value = value(120, 1000);
    assert(request_put(cache, &first, 1, &resident_value) ==
           HT_ECRD_PUT_OK);
    assert(request_put(cache, &second, 1, &resident_value) ==
           HT_ECRD_PUT_OK);
    assert(request_put(cache, &candidate, 1, &candidate_value) ==
           HT_ECRD_PUT_REJECTED_FINAL_LOSS);
    assert(context.disposed == 0);
    assert(ht_ecrd_get(cache, &first.key, sizeof(first.key), 1, NULL));
    assert(ht_ecrd_get(cache, &second.key, sizeof(second.key), 1, NULL));
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
}

static ht_ecrd_put_result_t density_margin_result(uint64_t candidate_cost) {
    test_context_t context = {0};
    size_t fixed = fixed_bytes(2, entry_hash);
    ht_ecrd_t *cache = make_cache_full(2, fixed + 100, 1000, 2,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t incumbent = {1, 1}, candidate = {2, 2};
    ht_ecrd_value_t incumbent_value = value(10, 160);
    ht_ecrd_value_t candidate_value = value(100, candidate_cost);
    assert(request_put(cache, &incumbent, 1, &incumbent_value) ==
           HT_ECRD_PUT_OK);
    ht_ecrd_put_result_t result = request_put(
        cache, &candidate, 1, &candidate_value);
#ifdef HT_ECRD_DEBUG
    assert(ht_ecrd_debug_validate(cache));
#endif
    ht_ecrd_destroy(cache);
    return result;
}

static void test_byte_pressure_main_placement_uses_rate(void) {
    assert(density_margin_result(170) == HT_ECRD_PUT_REJECTED_MAIN_PROTECTION);
    assert(density_margin_result(180) == HT_ECRD_PUT_OK);
}

static void test_score_extremes_remain_ordered(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(1, 65536, 1000, 1,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t incumbent = {1, 1}, winner = {2, 2};
    ht_ecrd_value_t incumbent_value = value(0, UINT64_MAX / 2);
    ht_ecrd_value_t winner_value = value(0, UINT64_MAX);
    assert(request_put(cache, &incumbent, 1, &incumbent_value) ==
           HT_ECRD_PUT_OK);
    assert(request_put(cache, &winner, 1, &winner_value) ==
           HT_ECRD_PUT_OK);
    assert(!ht_ecrd_get(cache, &incumbent.key, sizeof(incumbent.key),
                         1, NULL));
    assert(ht_ecrd_get(cache, &winner.key, sizeof(winner.key), 1, NULL));
    ht_ecrd_destroy(cache);

    memset(&context, 0, sizeof(context));
    cache = make_cache_full(2, SIZE_MAX, 1000, 2,
                            entry_hash, &context);
    assert(cache);
    test_entry_t equal_a = {3, 3}, equal_b = {4, 4};
    ht_ecrd_value_t equal_value = value(SIZE_MAX / 4, UINT64_MAX);
    assert(request_put(cache, &equal_a, 1, &equal_value) ==
           HT_ECRD_PUT_OK);
    assert(request_put(cache, &equal_b, 1, &equal_value) ==
           HT_ECRD_PUT_REJECTED_MAIN_PROTECTION);
    assert(ht_ecrd_get(cache, &equal_a.key, sizeof(equal_a.key), 1, NULL));
    ht_ecrd_destroy(cache);
}

static uint64_t rescue_margin_result(uint64_t victim_cost) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(2, 65536, 1000, 2,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t victim = {1, 1}, main = {2, 2}, trigger = {3, 3};
    ht_ecrd_value_t victim_value = value(0, victim_cost);
    ht_ecrd_value_t main_value = value(0, 48);
    assert(request_put(cache, &victim, 1, &victim_value) ==
           HT_ECRD_PUT_OK);
    assert(request_put(cache, &main, 1, &main_value) == HT_ECRD_PUT_OK);
    assert(ht_ecrd_get(cache, &victim.key, sizeof(victim.key), 1, NULL));
    assert(ht_ecrd_get(cache, &victim.key, sizeof(victim.key), 1, NULL));
    ht_ecrd_request_t request = miss(cache, trigger.key, 1);
    ht_ecrd_value_t too_large = value(SIZE_MAX, 1);
    assert(ht_ecrd_put(cache, &request, &trigger, sizeof(trigger),
                       &too_large, NULL) == HT_ECRD_PUT_TOO_LARGE);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
#ifdef HT_ECRD_DEBUG
    assert(ht_ecrd_debug_validate(cache));
#endif
    uint64_t rescues = stats.victim_rescues;
    ht_ecrd_destroy(cache);
    return rescues;
}

static void test_rescue_hysteresis(void) {
    assert(rescue_margin_result(17) == 0);
    assert(rescue_margin_result(18) == 1);
}

static void test_failed_rescue_retries_after_new_hit(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(2, 65536, 1000, 2,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t victim = {1, 1}, main = {2, 2};
    ht_ecrd_value_t victim_value = value(0, 17);
    ht_ecrd_value_t main_value = value(0, 48);
    assert(request_put(cache, &victim, 1, &victim_value) ==
           HT_ECRD_PUT_OK);
    assert(request_put(cache, &main, 1, &main_value) == HT_ECRD_PUT_OK);
    assert(ht_ecrd_get(cache, &victim.key, sizeof(victim.key), 1, NULL));
    assert(ht_ecrd_get(cache, &victim.key, sizeof(victim.key), 1, NULL));

    ht_ecrd_value_t too_large = value(SIZE_MAX, 1);
    test_entry_t first_trigger = {3, 3};
    ht_ecrd_request_t request = miss(cache, first_trigger.key, 1);
    assert(ht_ecrd_put(cache, &request, &first_trigger,
                       sizeof(first_trigger), &too_large, NULL) ==
           HT_ECRD_PUT_TOO_LARGE);
    ht_ecrd_telemetry_snapshot_t after_failure;
    ht_ecrd_telemetry_snapshot(cache, &after_failure);
    assert(after_failure.victim_rescue_misses == 1);
    assert(after_failure.victim_rescues == 0);

    assert(ht_ecrd_get(cache, &victim.key, sizeof(victim.key), 1, NULL));
    test_entry_t second_trigger = {4, 4};
    request = miss(cache, second_trigger.key, 1);
    assert(ht_ecrd_put(cache, &request, &second_trigger,
                       sizeof(second_trigger), &too_large, NULL) ==
           HT_ECRD_PUT_TOO_LARGE);
    ht_ecrd_telemetry_snapshot_t after_retry;
    ht_ecrd_telemetry_snapshot(cache, &after_retry);
    assert(after_retry.victim_rescue_misses == 1);
    assert(after_retry.victim_rescues == 1);
    assert(ht_ecrd_get(cache, &victim.key, sizeof(victim.key), 1, NULL));
    ht_ecrd_destroy(cache);
}

static void test_planned_main_drop_can_shield_valuable_tail(void) {
    test_context_t context = {0};
    size_t fixed = fixed_bytes(2, entry_hash);
    ht_ecrd_t *cache = make_cache_full(2, fixed + 800, 1000, 2,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t valuable_tail = {1, 1}, low_main = {2, 2};
    test_entry_t candidate = {3, 3};
    ht_ecrd_value_t tail_value = value(100, 1);
    ht_ecrd_value_t main_value = value(150, 2);
    ht_ecrd_value_t candidate_value = value(0, 10);
    assert(request_put(cache, &valuable_tail, 1, &tail_value) ==
           HT_ECRD_PUT_OK);
    assert(request_put(cache, &low_main, 1, &main_value) ==
           HT_ECRD_PUT_OK);
    for (unsigned hit = 0; hit < 19; ++hit)
        assert(ht_ecrd_get(cache, &valuable_tail.key,
                           sizeof(valuable_tail.key), 1, NULL));

    assert(request_put(cache, &candidate, 1, &candidate_value) ==
           HT_ECRD_PUT_OK);
    assert(ht_ecrd_get(cache, &valuable_tail.key,
                       sizeof(valuable_tail.key), 1, NULL));
    assert(ht_ecrd_get(cache, &candidate.key, sizeof(candidate.key), 1,
                       NULL));
    ht_ecrd_request_t refault = miss(cache, low_main.key, 1);
    assert(refault.history_origin == HT_ECRD_HISTORY_MAIN_DROP);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.direct_main_drops == 1);
    assert(stats.victim_entries == 1 && stats.main_entries == 1);
    ht_ecrd_destroy(cache);
}

static void test_main_bounded_multi_drop_avoids_unnecessary_oversized_drop(void) {
    test_context_t context = {0};
    size_t fixed = fixed_bytes(16, entry_hash);
    ht_ecrd_t *cache = make_cache_full(16, fixed + 800, 1000, 16,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t oversized = {1, 1};
    ht_ecrd_value_t oversized_value = value(150, 1);
    ht_ecrd_value_t protected_value = value(0, 100);
    assert(request_put(cache, &oversized, 1, &oversized_value) ==
           HT_ECRD_PUT_OK);
    for (uint64_t key = 2; key <= 14; ++key) {
        test_entry_t entry = {key, key};
        assert(request_put(cache, &entry, 1, &protected_value) ==
               HT_ECRD_PUT_OK);
    }
    test_entry_t candidate = {100, 100};
    ht_ecrd_value_t candidate_value = value(0, 200);
    assert(request_put(cache, &candidate, 1, &candidate_value) ==
           HT_ECRD_PUT_OK);

    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.entries == stats.main_capacity + 1);
    assert(stats.victim_entries == 1);
    assert(stats.direct_main_drops == 0);
    /* The bounded MAIN scan finds a zero-byte protected entry to demote.
     * This has the same zero-loss resident-set gain as direct victim
     * placement, so the protection tie-break correctly keeps the candidate
     * in MAIN without dropping the oversized entry. */
    assert(stats.victim_demotions == 1);
    assert(ht_ecrd_get(cache, &oversized.key, sizeof(oversized.key), 1,
                       NULL));
    ht_ecrd_destroy(cache);
}

static void test_multiple_oversized_demotions_are_dropped_once(void) {
    test_context_t context = {0};
    size_t fixed = fixed_bytes(16, entry_hash);
    ht_ecrd_t *cache = make_cache_full(16, fixed + 800, 1000, 16,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t first = {1, 1}, second = {2, 2};
    ht_ecrd_value_t first_value = value(101, 1);
    ht_ecrd_value_t second_value = value(200, 1);
    ht_ecrd_value_t protected_value = value(0, 100);
    assert(request_put(cache, &first, 1, &first_value) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &second, 1, &second_value) == HT_ECRD_PUT_OK);
    for (uint64_t key = 3; key <= 14; ++key) {
        test_entry_t entry = {key, key};
        assert(request_put(cache, &entry, 1, &protected_value) ==
               HT_ECRD_PUT_OK);
    }
    test_entry_t candidate = {100, 100};
    ht_ecrd_value_t candidate_value = value(700, 1000);
    assert(request_put(cache, &candidate, 1, &candidate_value) ==
           HT_ECRD_PUT_OK);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.direct_main_drops == 2);
    assert(stats.victim_entries == 0);
    assert(stats.entries == stats.main_capacity - 1);
    ht_ecrd_destroy(cache);
}

static void test_main_bounded_multi_drop_avoids_victim_byte_drain(void) {
    test_context_t context = {0};
    size_t fixed = fixed_bytes(16, entry_hash);
    ht_ecrd_t *cache = make_cache_full(16, fixed + 800, 1000, 16,
                                       entry_hash, &context);
    assert(cache);
    ht_ecrd_value_t low = value(80, 1);
    ht_ecrd_value_t high = value(0, 100);
    test_entry_t first = {1, 1}, second = {2, 2};
    assert(request_put(cache, &first, 1, &low) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &second, 1, &low) == HT_ECRD_PUT_OK);
    for (uint64_t key = 3; key <= 14; ++key) {
        test_entry_t entry = {key, key};
        assert(request_put(cache, &entry, 1, &high) == HT_ECRD_PUT_OK);
    }
    test_entry_t candidate_a = {100, 100}, candidate_b = {101, 101};
    ht_ecrd_value_t candidate_a_value = value(0, 200);
    ht_ecrd_value_t candidate_b_value = value(30, 300);
    assert(request_put(cache, &candidate_a, 1, &candidate_a_value) ==
           HT_ECRD_PUT_OK);
    assert(request_put(cache, &candidate_b, 1, &candidate_b_value) ==
           HT_ECRD_PUT_OK);

    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.victim_entries == 2);
    assert(stats.evictions == 0);
    assert(stats.victim_demotions == 2);
    assert(ht_ecrd_get(cache, &first.key, sizeof(first.key), 1, NULL));
    ht_ecrd_destroy(cache);
}

static void test_main_demotion_drop_reuses_affected_budget(void) {
    test_context_t context = {0};
    size_t fixed = fixed_bytes(8, entry_hash);
    ht_ecrd_config_t config = {
        .capacity = 8,
        .entry_size = sizeof(test_entry_t),
        .max_bytes = fixed + 100,
        .eviction_sample_steps = 8,
        .eviction_sample_scores = 8,
        .max_selection_batches = 1,
        .max_affected_entries_per_admission = 1,
        .demand_exposure_window_requests = 1000,
        .hash_fn = entry_hash,
        .eq_fn = entry_equal,
        .dispose_fn = dispose_entry,
        .user_ctx = &context,
    };
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);

    test_entry_t low_main = {1, 1};
    ht_ecrd_value_t low_value = value(4, 10);
    assert(request_put(cache, &low_main, 1, &low_value) ==
           HT_ECRD_PUT_OK);
    ht_ecrd_value_t protected_value = value(0, 100);
    for (uint64_t key = 2; key <= 7; ++key) {
        test_entry_t entry = {key, key};
        assert(request_put(cache, &entry, 1, &protected_value) ==
               HT_ECRD_PUT_OK);
    }

    test_entry_t victim = {8, 8};
    ht_ecrd_value_t victim_value = value(2, 1);
    assert(request_put(cache, &victim, 1, &victim_value) ==
           HT_ECRD_PUT_OK);

    test_entry_t candidate = {9, 9};
    ht_ecrd_value_t candidate_value = value(94, 1000);
    assert(request_put(cache, &candidate, 1, &candidate_value) ==
           HT_ECRD_PUT_OK);
    assert(ht_ecrd_get(cache, &victim.key, sizeof(victim.key), 1, NULL));
    assert(ht_ecrd_get(cache, &candidate.key, sizeof(candidate.key), 1,
                       NULL));
    ht_ecrd_request_t refault = miss(cache, low_main.key, 1);
    assert(refault.history_origin == HT_ECRD_HISTORY_MAIN_DROP);
    assert(ht_ecrd_abandon(cache, &refault));

    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.evictions == 1);
    assert(stats.direct_main_drops == 1);
    assert(stats.main_entries == 7 && stats.victim_entries == 1);
    ht_ecrd_destroy(cache);
}

static void test_rescue_no_fit_is_lossless(void) {
    test_context_t context = {0};
    size_t fixed = fixed_bytes(2, entry_hash);
    ht_ecrd_t *cache = make_cache_full(2, fixed + 800, 1000, 2,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t valuable = {1, 1}, oversized_main = {2, 2};
    ht_ecrd_value_t valuable_value = value(0, 40);
    ht_ecrd_value_t oversized_value = value(150, 50);
    assert(request_put(cache, &valuable, 1, &valuable_value) ==
           HT_ECRD_PUT_OK);
    assert(request_put(cache, &oversized_main, 1, &oversized_value) ==
           HT_ECRD_PUT_OK);
    assert(ht_ecrd_get(cache, &valuable.key, sizeof(valuable.key), 1, NULL));
    assert(ht_ecrd_get(cache, &valuable.key, sizeof(valuable.key), 1, NULL));
    ht_ecrd_telemetry_snapshot_t before, stats;
    ht_ecrd_telemetry_snapshot(cache, &before);

    test_entry_t trigger = {3, 3};
    ht_ecrd_request_t request = miss(cache, trigger.key, 1);
    ht_ecrd_value_t trigger_value = value(SIZE_MAX, 1);
    assert(ht_ecrd_put(cache, &request, &trigger, sizeof(trigger),
                       &trigger_value, NULL) == HT_ECRD_PUT_TOO_LARGE);
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.victim_rescues == before.victim_rescues);
    assert(stats.victim_rescue_misses ==
           before.victim_rescue_misses + 1);
    assert(stats.rescue_attempts == before.rescue_attempts + 1);
    assert(stats.rescue_no_fit == before.rescue_no_fit + 1);
    assert(stats.rescue_rate_rejections == before.rescue_rate_rejections);
    assert(stats.entries == before.entries && stats.policy_charged_bytes == before.policy_charged_bytes);
    assert(stats.direct_main_drops == before.direct_main_drops);
    assert(stats.victim_entries == 1 && stats.main_entries == 1);
    assert(context.disposed == 0);
    assert(ht_ecrd_get(cache, &valuable.key, sizeof(valuable.key), 1, NULL));
    assert(ht_ecrd_get(cache, &oversized_main.key,
                       sizeof(oversized_main.key), 1, NULL));
    ht_ecrd_destroy(cache);
}

static void test_pending_rescues_are_fifo(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(11, 65536, 1000, 11,
                                       entry_hash, &context);
    assert(cache);
    ht_ecrd_value_t low = value(1, 1);
    for (uint64_t key = 0; key < 9; ++key) {
        test_entry_t entry = {key, key};
        assert(request_put(cache, &entry, 1, &low) == HT_ECRD_PUT_OK);
    }
    test_entry_t high_a = {100, 100}, high_b = {101, 101};
    ht_ecrd_value_t high_a_value = value(1, 100);
    ht_ecrd_value_t high_b_value = value(1, 200);
    assert(request_put(cache, &high_a, 1, &high_a_value) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &high_b, 1, &high_b_value) == HT_ECRD_PUT_OK);

    uint64_t victims[2];
    size_t victim_count = 0;
    for (uint64_t key = 0; key < 9; ++key) {
        ht_ecrd_telemetry_snapshot_t before, after;
        ht_ecrd_telemetry_snapshot(cache, &before);
        assert(ht_ecrd_get(cache, &key, sizeof(key), 1, NULL));
        ht_ecrd_telemetry_snapshot(cache, &after);
        if (after.victim_hits != before.victim_hits)
            victims[victim_count++] = key;
    }
    assert(victim_count == 2);
    assert(ht_ecrd_get(cache, &victims[0], sizeof(victims[0]), 1, NULL));
    assert(ht_ecrd_get(cache, &victims[1], sizeof(victims[1]), 1, NULL));
    assert(ht_ecrd_get(cache, &victims[1], sizeof(victims[1]), 1, NULL));

    test_entry_t trigger = {200, 200};
    ht_ecrd_request_t trigger_request = miss(cache, trigger.key, 1);
    ht_ecrd_value_t too_large = value(SIZE_MAX, 1);
    assert(ht_ecrd_put(cache, &trigger_request, &trigger, sizeof(trigger),
                       &too_large, NULL) == HT_ECRD_PUT_TOO_LARGE);

    ht_ecrd_telemetry_snapshot_t before, after;
    ht_ecrd_telemetry_snapshot(cache, &before);
    assert(ht_ecrd_get(cache, &victims[0], sizeof(victims[0]), 1, NULL));
    ht_ecrd_telemetry_snapshot(cache, &after);
    assert(after.main_hits == before.main_hits + 1);
    ht_ecrd_destroy(cache);
}

static void test_victim_grace_and_rescue_are_bounded(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(11, 65536, 1000, 11,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t first = {1, 1}, second = {2, 2};
    ht_ecrd_value_t low = value(0, 1);
    ht_ecrd_value_t high = value(0, 1000);
    assert(request_put(cache, &first, 1, &low) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &second, 1, &low) == HT_ECRD_PUT_OK);
    for (uint64_t key = 3; key <= 9; ++key) {
        test_entry_t entry = {key, key};
        assert(request_put(cache, &entry, 1, &high) == HT_ECRD_PUT_OK);
    }
    test_entry_t demoter_a = {10, 10}, demoter_b = {11, 11};
    ht_ecrd_value_t demoter_value = value(0, 2000);
    assert(request_put(cache, &demoter_a, 1, &demoter_value) ==
           HT_ECRD_PUT_OK);
    assert(request_put(cache, &demoter_b, 1, &demoter_value) ==
           HT_ECRD_PUT_OK);

    for (unsigned hit = 0; hit < 6; ++hit)
        assert(ht_ecrd_get(cache, &first.key, sizeof(first.key), 1, NULL));
    test_entry_t rejected = {90, 90};
    ht_ecrd_request_t rejected_request = miss(cache, rejected.key, 1);
    ht_ecrd_value_t too_large = value(SIZE_MAX, 1);
    assert(ht_ecrd_put(cache, &rejected_request, &rejected,
                       sizeof(rejected), &too_large, NULL) ==
           HT_ECRD_PUT_TOO_LARGE);

    test_entry_t candidate_a = {12, 12};
    ht_ecrd_value_t candidate_a_value = value(0, 3000);
    assert(request_put(cache, &candidate_a, 1, &candidate_a_value) ==
           HT_ECRD_PUT_OK);
    for (unsigned hit = 0; hit < 6; ++hit)
        assert(ht_ecrd_get(cache, &first.key, sizeof(first.key), 1, NULL));
    test_entry_t candidate_b = {13, 13};
    ht_ecrd_value_t candidate_b_value = value(0, 4000);
    assert(request_put(cache, &candidate_b, 1, &candidate_b_value) ==
           HT_ECRD_PUT_OK);
    ht_ecrd_request_t refault = miss(cache, first.key, 1);
    assert(refault.history_origin == HT_ECRD_HISTORY_VICTIM_DROP);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.victim_rescue_misses == 2);
    ht_ecrd_destroy(cache);
}

static void test_rescue_queue_has_fixed_work_bound(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(65, 1024 * 1024, 1000, 64,
                                       entry_hash, &context);
    assert(cache);
    ht_ecrd_value_t low = value(0, 1);
    ht_ecrd_value_t high = value(0, 1000);
    for (uint64_t key = 1; key <= 9; ++key) {
        test_entry_t entry = {key, key};
        assert(request_put(cache, &entry, 1, &low) == HT_ECRD_PUT_OK);
    }
    for (uint64_t key = 10; key <= 65; ++key) {
        test_entry_t entry = {key, key};
        assert(request_put(cache, &entry, 1, &high) == HT_ECRD_PUT_OK);
    }
    for (uint64_t key = 1; key <= 9; ++key) {
        assert(ht_ecrd_get(cache, &key, sizeof(key), 1, NULL));
        assert(ht_ecrd_get(cache, &key, sizeof(key), 1, NULL));
    }

    ht_ecrd_telemetry_snapshot_t queued;
    ht_ecrd_telemetry_snapshot(cache, &queued);
    assert(queued.victim_renewals == 9);
    assert(queued.rescue_requests == 9);
    assert(queued.rescue_queue_full == 1);
    assert(queued.rescue_attempts == 0);

    ht_ecrd_value_t too_large = value(SIZE_MAX, 1);
    ht_ecrd_telemetry_snapshot_t before, after;
    ht_ecrd_telemetry_snapshot(cache, &before);
    for (uint64_t key = 100; key < 108; ++key) {
        test_entry_t entry = {key, key};
        ht_ecrd_request_t request = miss(cache, key, 1);
        assert(ht_ecrd_put(cache, &request, &entry, sizeof(entry),
                           &too_large, NULL) == HT_ECRD_PUT_TOO_LARGE);
    }
    ht_ecrd_telemetry_snapshot(cache, &after);
    assert(after.victim_rescue_misses - before.victim_rescue_misses == 8);
    assert(after.rescue_attempts - before.rescue_attempts == 8);

    uint64_t ninth = 9;
    assert(ht_ecrd_get(cache, &ninth, sizeof(ninth), 1, NULL));
    test_entry_t trigger = {200, 200};
    ht_ecrd_request_t trigger_request = miss(cache, trigger.key, 1);
    assert(ht_ecrd_put(cache, &trigger_request, &trigger, sizeof(trigger),
                       &too_large, NULL) == HT_ECRD_PUT_TOO_LARGE);
    ht_ecrd_telemetry_snapshot_t final;
    ht_ecrd_telemetry_snapshot(cache, &final);
    assert(final.victim_rescue_misses == after.victim_rescue_misses + 1);
    assert(final.rescue_requests == after.rescue_requests + 1);
    assert(final.rescue_attempts == after.rescue_attempts + 1);
    ht_ecrd_destroy(cache);
}

static void test_removed_victim_is_removed_from_rescue_queue(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(2, 65536, 1000, 1,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t first = {1, 1}, second = {2, 2}, trigger = {3, 3};
    ht_ecrd_value_t low = value(1, 1), high = value(1, 100);
    assert(request_put(cache, &first, 1, &low) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &second, 1, &high) == HT_ECRD_PUT_OK);
    assert(ht_ecrd_get(cache, &first.key, sizeof(first.key), 1, NULL));
    assert(ht_ecrd_get(cache, &first.key, sizeof(first.key), 1, NULL));
    assert(ht_ecrd_remove(cache, &first.key, sizeof(first.key), 1));

    ht_ecrd_telemetry_snapshot_t before, after;
    ht_ecrd_telemetry_snapshot(cache, &before);
    ht_ecrd_request_t request = miss(cache, trigger.key, 1);
    ht_ecrd_value_t too_large = value(SIZE_MAX, 1);
    assert(ht_ecrd_put(cache, &request, &trigger, sizeof(trigger),
                       &too_large, NULL) == HT_ECRD_PUT_TOO_LARGE);
    ht_ecrd_telemetry_snapshot(cache, &after);
    assert(after.selection_steps == before.selection_steps);
    assert(after.selection_scores == before.selection_scores);
    ht_ecrd_destroy(cache);
}

#ifdef HT_ECRD_DEBUG
static void test_removing_middle_rescue_queue_entry_compacts_queue(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(33, 1024 * 1024, 1000, 33,
                                       entry_hash, &context);
    assert(cache);
    ht_ecrd_value_t low = value(0, 1);
    ht_ecrd_value_t high = value(0, 1000);
    for (uint64_t key = 1; key <= 5; ++key) {
        test_entry_t entry = {key, key};
        assert(request_put(cache, &entry, 1, &low) == HT_ECRD_PUT_OK);
    }
    for (uint64_t key = 6; key <= 33; ++key) {
        test_entry_t entry = {key, key};
        assert(request_put(cache, &entry, 1, &high) == HT_ECRD_PUT_OK);
    }
    for (uint64_t key = 1; key <= 5; ++key) {
        assert(ht_ecrd_get(cache, &key, sizeof(key), 1, NULL));
        assert(ht_ecrd_get(cache, &key, sizeof(key), 1, NULL));
    }

    ht_ecrd_debug_resident_t residents[33];
    size_t count = 0, history_count = 0;
    assert(ht_ecrd_debug_snapshot(
        cache, residents, 33, &count, NULL, 0, &history_count));
    assert(count == 33);
    uint64_t middle_key = 0;
    for (size_t i = 0; i < count; ++i) {
        if (residents[i].rescue_queue_position == 2) {
            middle_key = ((const test_entry_t *)residents[i].entry)->key;
            break;
        }
    }
    assert(middle_key != 0);
    assert(ht_ecrd_remove(cache, &middle_key, sizeof(middle_key), 1));

    assert(ht_ecrd_debug_snapshot(
        cache, residents, 33, &count, NULL, 0, &history_count));
    bool positions[4] = {false, false, false, false};
    size_t queued = 0;
    for (size_t i = 0; i < count; ++i) {
        if (residents[i].rescue_queue_position == SIZE_MAX) continue;
        assert(residents[i].rescue_pending);
        assert(residents[i].rescue_queue_position < 4);
        assert(!positions[residents[i].rescue_queue_position]);
        positions[residents[i].rescue_queue_position] = true;
        queued++;
    }
    assert(queued == 4);
    for (size_t i = 0; i < 4; ++i) assert(positions[i]);
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
}
#endif

static void test_resident_collision_chain_unlinks_all_positions(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(4, 65536, 1000, 4,
                                       collision_hash, &context);
    assert(cache);
    ht_ecrd_value_t metadata = value(0, 100);
    for (uint64_t key = 1; key <= 4; ++key) {
        test_entry_t entry = {key, key * 10};
        assert(request_put(cache, &entry, 1, &metadata) == HT_ECRD_PUT_OK);
    }
    const uint64_t removals[] = {4, 2, 1, 3};
    for (size_t removed = 0; removed < 4; ++removed) {
        uint64_t key = removals[removed];
        assert(ht_ecrd_remove(cache, &key, sizeof(key), 1));
        assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, NULL));
        for (size_t remaining = removed + 1; remaining < 4; ++remaining) {
            uint64_t live = removals[remaining];
            test_entry_t *entry = ht_ecrd_get(
                cache, &live, sizeof(live), 1, NULL);
            assert(entry && entry->key == live && entry->value == live * 10);
        }
#ifdef HT_ECRD_DEBUG
        assert(ht_ecrd_debug_validate(cache));
#endif
    }
    ht_ecrd_destroy(cache);
}

static void test_victim_drop_transfers_history(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(2, 65536, 1000, 1,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t first = {1, 1}, second = {2, 2}, third = {3, 3};
    ht_ecrd_value_t first_value = value(1, 50);
    ht_ecrd_value_t second_value = value(1, 200);
    ht_ecrd_value_t third_value = value(1, 300);
    assert(request_put(cache, &first, 1, &first_value) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &second, 1, &second_value) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &third, 1, &third_value) == HT_ECRD_PUT_OK);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.main_entries == 1 && stats.victim_entries == 1);
    assert(stats.evictions == 1 && context.disposed == 1);
    assert(stats.victim_final_drops == 1);
    assert(stats.admission_final_drops == 1);
    assert(stats.nonresident_history_entries == 1);

    ht_ecrd_request_t request = miss(cache, first.key, 1);
    assert(request.demand_event_mass == 2 * HT_ECRD_DEMAND_EVENT_UNIT);
    assert(request.history_origin == HT_ECRD_HISTORY_VICTIM_DROP);
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.nonresident_history_entries == 0);
    assert(stats.nonresident_history_hits == 1);
    assert(stats.history_victim_drop_hits == 1);
    ht_ecrd_destroy(cache);
}

static void test_rejection_transfers_history(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(1, 65536, 1000, 1,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t resident = {1, 1}, candidate = {2, 2};
    ht_ecrd_value_t resident_value = value(1, 1000);
    ht_ecrd_value_t candidate_value = value(1, 100);
    assert(request_put(cache, &resident, 1, &resident_value) ==
           HT_ECRD_PUT_OK);
    assert(request_put(cache, &candidate, 1, &candidate_value) ==
           HT_ECRD_PUT_REJECTED_MAIN_PROTECTION);
    ht_ecrd_request_t request = miss(cache, candidate.key, 1);
    assert(request.demand_event_mass == 2 * HT_ECRD_DEMAND_EVENT_UNIT);
    assert(request.history_origin == HT_ECRD_HISTORY_MAIN_PROTECTION_REJECT);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.nonresident_history_entries == 0);
    assert(stats.history_main_protection_reject_hits == 1);
    assert(stats.admission_rejections == 1);
    assert(stats.main_protection_rejections == 1);
    assert(stats.final_loss_rejections == 0);
    assert(stats.work_bound_rejections == 0);
    ht_ecrd_destroy(cache);
}

static void test_abandon_restores_consumed_history(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(1, 65536, 1, 1,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t resident = {1, 1}, candidate = {2, 2};
    ht_ecrd_value_t high = value(0, 1000);
    ht_ecrd_value_t low = value(0, 1);
    assert(request_put(cache, &resident, 1, &high) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &candidate, 1, &low) ==
           HT_ECRD_PUT_REJECTED_MAIN_PROTECTION);
    ht_ecrd_request_t abandoned = miss(cache, candidate.key, 1);
    assert(abandoned.history_origin == HT_ECRD_HISTORY_MAIN_PROTECTION_REJECT);
    ht_ecrd_abandon(cache, &abandoned);
    ht_ecrd_request_t restored = miss(cache, candidate.key, 1);
    assert(restored.history_origin == HT_ECRD_HISTORY_MAIN_PROTECTION_REJECT);
    ht_ecrd_abandon(cache, &restored);
    ht_ecrd_destroy(cache);
}

static void test_cold_unretained_misses_create_history(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache(4, 65536, entry_hash, &context);
    assert(cache);

    ht_ecrd_request_t abandoned = miss(cache, 10, 1);
    assert(abandoned.history_origin == HT_ECRD_HISTORY_NONE);
    ht_ecrd_abandon(cache, &abandoned);
    ht_ecrd_request_t after_abandon = miss(cache, 10, 1);
    assert(after_abandon.history_origin ==
           HT_ECRD_HISTORY_UNRETAINED_MISS);
    assert(after_abandon.demand_event_mass == 2 * HT_ECRD_DEMAND_EVENT_UNIT);
    ht_ecrd_abandon(cache, &after_abandon);

    uint64_t requestless_key = 20;
    assert(ht_ecrd_get(cache, &requestless_key, sizeof(requestless_key),
                       1, NULL) == NULL);
    ht_ecrd_request_t after_requestless = miss(cache, requestless_key, 1);
    assert(after_requestless.history_origin ==
           HT_ECRD_HISTORY_UNRETAINED_MISS);
    assert(after_requestless.demand_event_mass == 2 * HT_ECRD_DEMAND_EVENT_UNIT);
#ifdef HT_ECRD_DEBUG
    assert(ht_ecrd_debug_validate(cache));
#endif
    ht_ecrd_destroy(cache);
}

static void test_stale_abandon_preserves_demand_across_generation(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache(4, 65536, entry_hash, &context);
    assert(cache);
    ht_ecrd_request_t stale = miss(cache, 33, 1);
    assert(ht_ecrd_advance_generation(cache, 2));
    assert(ht_ecrd_abandon(cache, &stale));
    assert(stale.kind == HT_ECRD_REQUEST_CONSUMED);
    assert(!ht_ecrd_abandon(cache, &stale));
    ht_ecrd_request_t current = miss(cache, 33, 2);
    assert(current.history_origin == HT_ECRD_HISTORY_UNRETAINED_MISS);
    assert(current.demand_event_mass == 2 * HT_ECRD_DEMAND_EVENT_UNIT);
#ifdef HT_ECRD_DEBUG
    assert(ht_ecrd_debug_validate(cache));
#endif
    ht_ecrd_destroy(cache);
}

static void test_multiple_stale_tokens_preserve_demand_epoch_ownership(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache(4, 65536, entry_hash, &context);
    assert(cache);

    ht_ecrd_request_t seed = miss(cache, 11, 1);
    assert(ht_ecrd_abandon(cache, &seed));
    ht_ecrd_request_t first_same = miss(cache, 11, 1);
    ht_ecrd_request_t second_same = miss(cache, 11, 1);
    ht_ecrd_request_t distinct = miss(cache, 22, 1);
    assert(first_same.demand_event_mass == 2 * HT_ECRD_DEMAND_EVENT_UNIT);
    assert(second_same.demand_event_mass == 1 * HT_ECRD_DEMAND_EVENT_UNIT);
    assert(distinct.demand_event_mass == 1 * HT_ECRD_DEMAND_EVENT_UNIT);

    assert(ht_ecrd_advance_generation(cache, 2));
    assert(ht_ecrd_abandon(cache, &first_same));
    test_entry_t same_entry = {11, 11}, distinct_entry = {22, 22};
    ht_ecrd_value_t stale_value = value(0, UINT64_C(1000000));
    assert(ht_ecrd_put(cache, &second_same, &same_entry,
                       sizeof(same_entry), &stale_value, NULL) ==
           HT_ECRD_PUT_STALE_GENERATION);
    assert(ht_ecrd_put(cache, &distinct, &distinct_entry,
                       sizeof(distinct_entry), &stale_value, NULL) ==
           HT_ECRD_PUT_STALE_GENERATION);
    assert(second_same.kind == HT_ECRD_REQUEST_CONSUMED);
    assert(distinct.kind == HT_ECRD_REQUEST_CONSUMED);
    ht_ecrd_telemetry_snapshot_t after_stale;
    assert(ht_ecrd_telemetry_snapshot(cache, &after_stale));
    assert(after_stale.entries == 0);

    ht_ecrd_request_t current_same = miss(cache, 11, 2);
    ht_ecrd_request_t current_distinct = miss(cache, 22, 2);
    assert(current_same.demand_event_mass == 4 * HT_ECRD_DEMAND_EVENT_UNIT);
    assert(current_distinct.demand_event_mass == 2 * HT_ECRD_DEMAND_EVENT_UNIT);
    assert(ht_ecrd_abandon(cache, &current_distinct));

    ht_ecrd_clear(cache);
    assert(ht_ecrd_abandon(cache, &current_same));
    ht_ecrd_request_t after_reset = miss(cache, 11, 3);
    assert(after_reset.demand_event_mass == 1 * HT_ECRD_DEMAND_EVENT_UNIT);
    assert(ht_ecrd_abandon(cache, &after_reset));
#ifdef HT_ECRD_DEBUG
    assert(ht_ecrd_debug_validate(cache));
#endif
    ht_ecrd_destroy(cache);
}

static void test_direct_main_drop_has_distinct_history(void) {
    test_context_t context = {0};
    size_t fixed = fixed_bytes(2, entry_hash);
    ht_ecrd_t *cache = make_cache_full(2, fixed + 100, 1000, 2,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t resident = {1, 1}, candidate = {2, 2};
    ht_ecrd_value_t resident_value = value(60, 50);
    ht_ecrd_value_t candidate_value = value(100, 200);
    assert(request_put(cache, &resident, 1, &resident_value) ==
           HT_ECRD_PUT_OK);
    assert(request_put(cache, &candidate, 1, &candidate_value) ==
           HT_ECRD_PUT_OK);
    ht_ecrd_request_t refault = miss(cache, resident.key, 1);
    assert(refault.history_origin == HT_ECRD_HISTORY_MAIN_DROP);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.direct_main_drops == 1);
    assert(stats.victim_demotions == 0);
    assert(stats.history_main_drop_hits == 1);
    ht_ecrd_destroy(cache);
}

static void test_nonresident_history_is_fifo_bounded(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache(4, 65536, entry_hash, &context);
    assert(cache);
    ht_ecrd_value_t too_large = value(SIZE_MAX, 1);
    for (uint64_t key = 1; key <= 3; ++key) {
        test_entry_t entry = {key, key};
        assert(request_put(cache, &entry, 1, &too_large) ==
               HT_ECRD_PUT_TOO_LARGE);
    }
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.nonresident_history_capacity == 2);
    assert(stats.nonresident_history_entries == 2);
    assert(stats.history_evictions == 1);

    ht_ecrd_request_t oldest = miss(cache, 1, 1);
    assert(oldest.demand_event_mass == 1 * HT_ECRD_DEMAND_EVENT_UNIT);
    assert(oldest.history_origin == HT_ECRD_HISTORY_NONE);
    ht_ecrd_request_t retained = miss(cache, 2, 1);
    assert(retained.demand_event_mass == 2 * HT_ECRD_DEMAND_EVENT_UNIT);
    assert(retained.history_origin == HT_ECRD_HISTORY_TOO_LARGE);
    ht_ecrd_destroy(cache);
}

static void test_history_hash_identity_is_probabilistic(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(1, 65536, 1000, 1,
                                       collision_hash, &context);
    assert(cache);
    test_entry_t resident = {1, 1}, rejected = {2, 2};
    ht_ecrd_value_t resident_value = value(1, 1000);
    ht_ecrd_value_t rejected_value = value(1, 1);
    assert(request_put(cache, &resident, 1, &resident_value) ==
           HT_ECRD_PUT_OK);
    assert(request_put(cache, &rejected, 1, &rejected_value) ==
           HT_ECRD_PUT_REJECTED_MAIN_PROTECTION);

    ht_ecrd_request_t aliased = miss(cache, 3, 1);
    assert(aliased.demand_event_mass == 2 * HT_ECRD_DEMAND_EVENT_UNIT);
    assert(aliased.history_origin == HT_ECRD_HISTORY_MAIN_PROTECTION_REJECT);
    assert(ht_ecrd_get(cache, &resident.key, sizeof(resident.key), 1, NULL) !=
           NULL);
    ht_ecrd_destroy(cache);
}

static void test_remove_reinsert_cycles_leave_index_usable(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache(16, 65536, entry_hash, &context);
    assert(cache);
    ht_ecrd_value_t metadata = value(0, 1);
    for (uint64_t cycle = 0; cycle < 1000; ++cycle) {
        test_entry_t entry = {cycle % 16, cycle};
        assert(request_put(cache, &entry, 1, &metadata) == HT_ECRD_PUT_OK);
        test_entry_t *found = ht_ecrd_get(
            cache, &entry.key, sizeof(entry.key), 1, NULL);
        assert(found && found->value == cycle);
        assert(ht_ecrd_remove(cache, &entry.key, sizeof(entry.key), 1));
    }
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.entries == 0 && stats.policy_charged_bytes <= stats.byte_limit);
    ht_ecrd_destroy(cache);
}

static void test_resident_directory_recycling_preserves_live_mappings(void) {
    ecrd_directory_pressure_begin();
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache(16, 65536, entry_hash, &context);
    assert(cache);
    ht_ecrd_value_t metadata = value(0, 100);
    uint64_t keys[16];
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    size_t live = stats.main_capacity;
    assert(live != 0);

    for (size_t i = 0; i < live; ++i) {
        keys[i] = (uint64_t)i + 1;
        test_entry_t entry = {keys[i], keys[i]};
        assert(request_put(cache, &entry, 1, &metadata) == HT_ECRD_PUT_OK);
    }

    for (uint64_t cycle = 0; cycle < 256; ++cycle) {
        size_t replaced = (size_t)(cycle % live);
        uint64_t retired = keys[replaced];
        assert(ht_ecrd_remove(cache, &retired, sizeof(retired), 1));
        assert(!ht_ecrd_get(cache, &retired, sizeof(retired), 1, NULL));

        keys[replaced] = 1000 + cycle;
        test_entry_t entry = {keys[replaced], cycle};
        assert(request_put(cache, &entry, 1, &metadata) == HT_ECRD_PUT_OK);

        for (size_t i = 0; i < live; ++i) {
            test_entry_t *found = ht_ecrd_get(
                cache, &keys[i], sizeof(keys[i]), 1, NULL);
            assert(found && found->key == keys[i]);
        }
    }

    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.entries == live);
    assert(stats.main_entries == stats.main_capacity);
    assert(stats.victim_entries == 0);
    assert(stats.policy_charged_bytes <= stats.byte_limit);
    assert(stats.resident_directory_maintenance_runs > 0);
    ecrd_directory_pressure_end();
    ht_ecrd_destroy(cache);
}

static void test_history_directory_recycling_preserves_fifo_evidence(void) {
    ecrd_directory_pressure_begin();
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache(16, 65536, entry_hash, &context);
    assert(cache);
    const ht_ecrd_value_t too_large = {
        .external_bytes = SIZE_MAX,
        .estimated_cost_reduction_ns = 1,
    };
    for (uint64_t key = 1; key <= 128; ++key) {
        test_entry_t entry = {key, key};
        ht_ecrd_request_t request = miss(cache, entry.key, 1);
        assert(ht_ecrd_put(cache, &request, &entry, sizeof(entry),
                           &too_large, NULL) == HT_ECRD_PUT_TOO_LARGE);
    }

    for (uint64_t key = 1; key <= 120; ++key) {
        ht_ecrd_request_t request = miss(cache, key, 1);
        assert(request.history_origin == HT_ECRD_HISTORY_NONE);
    }
    for (uint64_t key = 121; key <= 128; ++key) {
        ht_ecrd_request_t request = miss(cache, key, 1);
        assert(request.history_origin ==
               HT_ECRD_HISTORY_TOO_LARGE);
    }

    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.nonresident_history_entries == 0);
    assert(stats.nonresident_history_hits == 8);
    assert(stats.history_directory_maintenance_runs > 0);
    ecrd_directory_pressure_end();
    ht_ecrd_destroy(cache);
}

static void test_history_get_defers_directory_maintenance(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache(16, 65536, entry_hash, &context);
    assert(cache);
    ht_ecrd_value_t too_large = value(SIZE_MAX, 1);
    for (uint64_t key = 1; key <= 8; ++key) {
        test_entry_t entry = {key, key};
        assert(request_put(cache, &entry, 1, &too_large) ==
               HT_ECRD_PUT_TOO_LARGE);
    }

    ht_ecrd_telemetry_snapshot_t before;
    ht_ecrd_telemetry_snapshot(cache, &before);
    ht_ecrd_request_t requests[8] = {HT_ECRD_REQUEST_INIT};
    ecrd_directory_pressure_begin();
    for (uint64_t key = 1; key <= 8; ++key) {
        requests[key - 1] = miss(cache, key, 1);
        assert(requests[key - 1].history_origin ==
               HT_ECRD_HISTORY_TOO_LARGE);
    }
    ht_ecrd_telemetry_snapshot_t after_gets;
    ht_ecrd_telemetry_snapshot(cache, &after_gets);
    assert(after_gets.history_directory_maintenance_runs ==
           before.history_directory_maintenance_runs);
    ecrd_directory_pressure_end();

    assert(ht_ecrd_abandon(cache, &requests[0]));
    ht_ecrd_telemetry_snapshot_t after_mutation;
    ht_ecrd_telemetry_snapshot(cache, &after_mutation);
    assert(after_mutation.history_directory_maintenance_runs ==
           after_gets.history_directory_maintenance_runs + 1);
    for (size_t i = 1; i < 8; ++i)
        assert(ht_ecrd_abandon(cache, &requests[i]));
    ht_ecrd_destroy(cache);
}

static void test_directory_projection_preserves_complete_hash_identity(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache(64, 65536, high_bits_hash, &context);
    assert(cache);
    ht_ecrd_value_t metadata = value(0, 1);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    for (uint64_t key = 1; key <= 64; ++key) {
        test_entry_t entry = {key, key * 3};
        if (key > stats.main_capacity)
            metadata.estimated_cost_reduction_ns = 2;
        assert(request_put(cache, &entry, 1, &metadata) == HT_ECRD_PUT_OK);
    }
    for (uint64_t key = 1; key <= 64; ++key) {
        test_entry_t *found = ht_ecrd_get(
            cache, &key, sizeof(key), 1, NULL);
        assert(found && found->key == key && found->value == key * 3);
    }
    ht_ecrd_destroy(cache);
}

static void test_transaction_storage_is_clamped_to_cache_size(void) {
    test_context_t context = {0};
    ht_ecrd_config_t config = {
        .capacity = 1,
        .entry_size = sizeof(test_entry_t),
        .max_bytes = 65536,
        .max_affected_entries_per_admission = UINT32_MAX,
        .hash_fn = entry_hash,
        .eq_fn = entry_equal,
        .dispose_fn = dispose_entry,
        .user_ctx = &context,
    };
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);
    test_entry_t entry = {1, 1};
    ht_ecrd_value_t metadata = value(0, 1);
    assert(request_put(cache, &entry, 1, &metadata) == HT_ECRD_PUT_OK);
    ht_ecrd_destroy(cache);
}

static void test_transaction_bound_reuses_demotion_for_drop(void) {
    test_context_t context = {0};
    ht_ecrd_config_t config = {
        .capacity = 3,
        .entry_size = sizeof(test_entry_t),
        .max_bytes = 65536,
        .eviction_sample_steps = 1,
        .eviction_sample_scores = 1,
        .max_selection_batches = 1,
        .max_affected_entries_per_admission = 1,
        .demand_exposure_window_requests = 1000,
        .hash_fn = entry_hash,
        .eq_fn = entry_equal,
        .dispose_fn = dispose_entry,
        .user_ctx = &context,
    };
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);
    test_entry_t a = {1, 1}, b = {2, 2}, c = {3, 3}, d = {4, 4};
    ht_ecrd_value_t av = value(1, 10), bv = value(1, 20);
    ht_ecrd_value_t cv = value(1, 100), dv = value(1, 1000);
    assert(request_put(cache, &a, 1, &av) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &b, 1, &bv) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &c, 1, &cv) == HT_ECRD_PUT_OK);
    ht_ecrd_telemetry_snapshot_t before, after;
    ht_ecrd_telemetry_snapshot(cache, &before);
    assert(before.main_entries == 2 && before.victim_entries == 1);
    dv.external_bytes = before.victim_external_byte_target + 1;
    assert(dv.external_bytes <=
           before.byte_limit - before.policy_charged_bytes);
    assert(request_put(cache, &d, 1, &dv) == HT_ECRD_PUT_OK);
    ht_ecrd_telemetry_snapshot(cache, &after);
    assert(after.entries == before.entries);
    assert(after.main_entries == before.main_entries);
    assert(after.victim_entries == before.victim_entries);
    assert(after.evictions == before.evictions + 1);
    assert(context.disposed == 1);
    assert(after.work_bound_rejections == before.work_bound_rejections);
    assert(ht_ecrd_get(cache, &d.key, sizeof(d.key), 1, NULL));
    assert(after.selection_steps - before.selection_steps <= 1);
    assert(after.selection_scores - before.selection_scores <= 1);
    ht_ecrd_destroy(cache);
}

static void test_progressive_history_admission(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(1, 65536, 1000, 1,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t resident = {1, 1}, candidate = {2, 2};
    ht_ecrd_value_t resident_value = value(0, 1000);
    ht_ecrd_value_t candidate_value = value(0, 100);
    assert(request_put(cache, &resident, 1, &resident_value) ==
           HT_ECRD_PUT_OK);
    for (unsigned attempt = 0; attempt < 10; ++attempt)
        assert(request_put(cache, &candidate, 1, &candidate_value) ==
               HT_ECRD_PUT_REJECTED_MAIN_PROTECTION);
    assert(request_put(cache, &candidate, 1, &candidate_value) ==
           HT_ECRD_PUT_OK);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.nonresident_history_hits == 10 &&
           stats.admission_rejections == 10);
    ht_ecrd_destroy(cache);
}

static void test_resident_event_mass_saturates_without_overflow(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(
        1, 65536, UINT64_MAX, 1, entry_hash, &context);
    assert(cache);
    test_entry_t entry = {1, 1};
    ht_ecrd_value_t metadata = value(0, 1);
    assert(request_put(cache, &entry, 1, &metadata) == HT_ECRD_PUT_OK);
    for (size_t i = 0; i < 270000; ++i)
        assert(ht_ecrd_get(cache, &entry.key, sizeof(entry.key), 1, NULL));
#ifdef HT_ECRD_DEBUG
    ht_ecrd_debug_resident_t resident;
    size_t resident_count = 0, history_count = 0;
    assert(ht_ecrd_debug_snapshot(cache, &resident, 1, &resident_count,
                                  NULL, 0, &history_count));
    assert(resident_count == 1 && history_count == 0);
    assert(resident.demand_event_mass == UINT32_C(0x03ffffff));
#endif
    ht_ecrd_destroy(cache);
}

static void test_aggregate_multi_victim_rejection(void) {
    test_context_t context = {0};
    size_t fixed = fixed_bytes(3, collision_hash);
    ht_ecrd_t *cache = make_cache_full(3, fixed + 120, 1000, 3,
                                       collision_hash, &context);
    assert(cache);
    test_entry_t a = {1, 1}, b = {2, 2}, candidate = {3, 3};
    ht_ecrd_value_t victim = value(60, 540);
    ht_ecrd_value_t incoming = value(100, 1000);
    assert(request_put(cache, &a, 1, &victim) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &b, 1, &victim) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &candidate, 1, &incoming) ==
           HT_ECRD_PUT_REJECTED_FINAL_LOSS);
    assert(ht_ecrd_get(cache, &a.key, sizeof(a.key), 1, NULL) != NULL);
    assert(ht_ecrd_get(cache, &b.key, sizeof(b.key), 1, NULL) != NULL);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.entries == 2 && stats.evictions == 0);
    assert(stats.admission_rejections == 1);
    assert(stats.final_loss_rejections == 1);
    ht_ecrd_request_t rejected = miss(cache, candidate.key, 1);
    assert(rejected.history_origin == HT_ECRD_HISTORY_FINAL_LOSS_REJECT);
    assert(ht_ecrd_abandon(cache, &rejected));
    ht_ecrd_destroy(cache);
}

static void test_aggregate_tie_is_rejected(void) {
    test_context_t context = {0};
    size_t fixed = fixed_bytes(3, entry_hash);
    ht_ecrd_t *cache = make_cache_full(3, fixed + 100, 1000, 3,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t tiny = {1, 1}, large = {2, 2}, candidate = {3, 3};
    ht_ecrd_value_t tiny_value = value(1, 100);
    ht_ecrd_value_t large_value = value(99, 800);
    ht_ecrd_value_t candidate_value = value(100, 900);
    assert(request_put(cache, &tiny, 1, &tiny_value) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &large, 1, &large_value) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &candidate, 1, &candidate_value) ==
           HT_ECRD_PUT_REJECTED_FINAL_LOSS);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.entries == 2 && stats.evictions == 0);
    ht_ecrd_destroy(cache);
}

static void test_external_byte_density_victims(void) {
    test_context_t context = {0};
    ht_ecrd_t *slot_cache = make_cache_full(3, 65536, 1000, 3,
                                            entry_hash, &context);
    assert(slot_cache);
    test_entry_t large = {1, 1}, small = {2, 2}, candidate = {3, 3};
    ht_ecrd_value_t large_value = value(1000, 100);
    ht_ecrd_value_t small_value = value(1, 50);
    ht_ecrd_value_t candidate_value = value(0, 60);
    assert(request_put(slot_cache, &large, 1, &large_value) ==
           HT_ECRD_PUT_OK);
    assert(request_put(slot_cache, &small, 1, &small_value) ==
           HT_ECRD_PUT_OK);
    assert(request_put(slot_cache, &candidate, 1, &candidate_value) ==
           HT_ECRD_PUT_OK);
    assert(ht_ecrd_get(slot_cache, &large.key, sizeof(large.key), 1, NULL) !=
           NULL);
    assert(ht_ecrd_get(slot_cache, &small.key, sizeof(small.key), 1, NULL) !=
           NULL);
    ht_ecrd_telemetry_snapshot_t slot_stats;
    ht_ecrd_telemetry_snapshot(slot_cache, &slot_stats);
    assert(slot_stats.main_entries == 2 && slot_stats.victim_entries == 1);
    ht_ecrd_destroy(slot_cache);

    memset(&context, 0, sizeof(context));
    size_t fixed = fixed_bytes(3, entry_hash);
    ht_ecrd_t *byte_cache = make_cache_full(3, fixed + 100, 1000, 3,
                                            entry_hash, &context);
    assert(byte_cache);
    test_entry_t zero = {10, 1}, bytes = {11, 2}, incoming = {12, 3};
    ht_ecrd_value_t zero_value = value(0, 1);
    ht_ecrd_value_t bytes_value = value(100, 100);
    ht_ecrd_value_t incoming_value = value(100, 200);
    assert(request_put(byte_cache, &zero, 1, &zero_value) ==
           HT_ECRD_PUT_OK);
    assert(request_put(byte_cache, &bytes, 1, &bytes_value) ==
           HT_ECRD_PUT_OK);
    ht_ecrd_telemetry_snapshot_t before_byte_pressure;
    ht_ecrd_telemetry_snapshot(byte_cache, &before_byte_pressure);
    assert(request_put(byte_cache, &incoming, 1, &incoming_value) ==
           HT_ECRD_PUT_OK);
    assert(ht_ecrd_get(byte_cache, &zero.key, sizeof(zero.key), 1, NULL) !=
           NULL);
    assert(ht_ecrd_get(byte_cache, &bytes.key, sizeof(bytes.key), 1, NULL) ==
           NULL);
    ht_ecrd_telemetry_snapshot_t after_byte_pressure;
    ht_ecrd_telemetry_snapshot(byte_cache, &after_byte_pressure);
    assert(after_byte_pressure.selection_steps -
           before_byte_pressure.selection_steps == 2);
    ht_ecrd_destroy(byte_cache);
}

static void test_main_bounded_multi_drop_avoids_mixed_pressure_overdrop(void) {
    test_context_t context = {0};
    size_t fixed = fixed_bytes(3, entry_hash);
    ht_ecrd_t *cache = make_cache_full(3, fixed + 100, 1000, 3,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t old_zero = {1, 1}, kept_zero = {2, 2};
    test_entry_t bytes = {3, 3}, candidate = {4, 4};
    ht_ecrd_value_t old_zero_value = value(0, 1);
    ht_ecrd_value_t kept_zero_value = value(0, 10);
    ht_ecrd_value_t bytes_value = value(100, 100);
    ht_ecrd_value_t candidate_value = value(100, 1000);
    assert(request_put(cache, &old_zero, 1, &old_zero_value) ==
           HT_ECRD_PUT_OK);
    assert(request_put(cache, &kept_zero, 1, &kept_zero_value) ==
           HT_ECRD_PUT_OK);
    assert(request_put(cache, &bytes, 1, &bytes_value) ==
           HT_ECRD_PUT_OK);

    assert(request_put(cache, &candidate, 1, &candidate_value) ==
           HT_ECRD_PUT_OK);
    assert(ht_ecrd_get(cache, &kept_zero.key, sizeof(kept_zero.key), 1,
                       NULL));
    assert(ht_ecrd_get(cache, &candidate.key, sizeof(candidate.key), 1,
                       NULL));
    assert(ht_ecrd_get(cache, &old_zero.key, sizeof(old_zero.key), 1,
                       NULL));
    assert(!ht_ecrd_get(cache, &bytes.key, sizeof(bytes.key), 1, NULL));
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.entries == 3 && stats.main_entries == 2 &&
           stats.victim_entries == 1);
    assert(stats.direct_main_drops == 1 && stats.evictions == 1);
    ht_ecrd_destroy(cache);
}

static void test_main_bounded_multi_drop_avoids_mixed_pressure_fallback(void) {
    test_context_t context = {0};
    size_t fixed = fixed_bytes(17, entry_hash);
    ht_ecrd_t *cache = make_cache_full(17, fixed + 1600, 1000, 17,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t entries[18];
    ht_ecrd_value_t metadata[18];
    for (size_t i = 0; i < 18; ++i) {
        entries[i] = (test_entry_t){i + 1, i + 1};
        metadata[i] = value(0, 20);
    }
    metadata[0] = value(0, 1);       /* Oldest victim tail. */
    metadata[1] = value(50, 2);      /* Exposed after the zero-byte drop. */
    metadata[2] = value(0, 3);
    metadata[3] = value(200, 10);    /* Initially visible byte option. */
    for (size_t i = 0; i < 14; ++i)
        assert(request_put(cache, &entries[i], 1, &metadata[i]) ==
               HT_ECRD_PUT_OK);
    for (size_t i = 14; i < 17; ++i) {
        metadata[i] = value(0, 100);
        assert(request_put(cache, &entries[i], 1, &metadata[i]) ==
               HT_ECRD_PUT_OK);
    }

    metadata[17] = value(201, 50);
    assert(request_put(cache, &entries[17], 1, &metadata[17]) ==
           HT_ECRD_PUT_OK);
    assert(!ht_ecrd_get(cache, &entries[0].key, sizeof(entries[0].key),
                        1, NULL));
    assert(ht_ecrd_get(cache, &entries[1].key, sizeof(entries[1].key),
                       1, NULL));
    assert(ht_ecrd_get(cache, &entries[3].key, sizeof(entries[3].key),
                       1, NULL));
    assert(ht_ecrd_get(cache, &entries[17].key, sizeof(entries[17].key),
                       1, NULL));
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.entries == 17 && stats.evictions == 1 &&
           stats.direct_main_drops == 0);
    ht_ecrd_destroy(cache);
}

static void test_main_bounded_multi_drop_prefers_lower_loss_victim_tail(void) {
    test_context_t context = {0};
    size_t fixed = fixed_bytes(17, entry_hash);
    ht_ecrd_t *cache = make_cache_full(17, fixed + 1600, 1000, 17,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t entries[18];
    ht_ecrd_value_t metadata[18];
    for (size_t i = 0; i < 18; ++i) {
        entries[i] = (test_entry_t){i + 1, i + 1};
        metadata[i] = value(0, 20);
    }
    metadata[0] = value(0, 1);
    metadata[1] = value(50, 2);
    metadata[2] = value(0, 2);
    metadata[3] = value(200, 3);
    for (size_t i = 0; i < 14; ++i)
        assert(request_put(cache, &entries[i], 1, &metadata[i]) ==
               HT_ECRD_PUT_OK);
    for (size_t i = 14; i < 17; ++i) {
        metadata[i] = value(0, 100);
        assert(request_put(cache, &entries[i], 1, &metadata[i]) ==
               HT_ECRD_PUT_OK);
    }

    metadata[17] = value(201, 50);
    assert(request_put(cache, &entries[17], 1, &metadata[17]) ==
           HT_ECRD_PUT_OK);
    assert(!ht_ecrd_get(cache, &entries[0].key, sizeof(entries[0].key),
                        1, NULL));
    assert(ht_ecrd_get(cache, &entries[1].key, sizeof(entries[1].key),
                       1, NULL));
    assert(ht_ecrd_get(cache, &entries[3].key, sizeof(entries[3].key),
                       1, NULL));
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.entries == 17 && stats.evictions == 1 &&
           stats.direct_main_drops == 0);
    ht_ecrd_destroy(cache);
}

static void test_mixed_fallback_respects_transaction_bound(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_with_external_budget_and_affected_limit(
        17, 1600, 1, &context);
    assert(cache);
    test_entry_t entries[18];
    ht_ecrd_value_t metadata[18];
    for (size_t i = 0; i < 18; ++i) {
        entries[i] = (test_entry_t){i + 1, i + 1};
        metadata[i] = value(0, 20);
    }
    metadata[0] = value(0, 1);
    metadata[1] = value(50, 2);
    metadata[2] = value(0, 3);
    metadata[3] = value(200, 10);
    for (size_t i = 0; i < 14; ++i)
        assert(request_put(cache, &entries[i], 1, &metadata[i]) ==
               HT_ECRD_PUT_OK);
    for (size_t i = 14; i < 17; ++i) {
        metadata[i] = value(0, 100);
        assert(request_put(cache, &entries[i], 1, &metadata[i]) ==
               HT_ECRD_PUT_OK);
    }

    metadata[17] = value(201, 50);
    assert(request_put(cache, &entries[17], 1, &metadata[17]) ==
           HT_ECRD_PUT_OK);
    assert(ht_ecrd_get(cache, &entries[0].key, sizeof(entries[0].key),
                       1, NULL));
    assert(ht_ecrd_get(cache, &entries[1].key, sizeof(entries[1].key),
                       1, NULL));
    assert(!ht_ecrd_get(cache, &entries[3].key, sizeof(entries[3].key),
                        1, NULL));
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.evictions == 1 && stats.direct_main_drops == 1);
    ht_ecrd_destroy(cache);
}

static void test_common_decay_releases_old_priority(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(1, 65536, 1, 1,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t resident = {1, 1}, candidate = {2, 2};
    ht_ecrd_value_t resident_value = value(0, 100);
    ht_ecrd_value_t candidate_value = value(0, 45);
    assert(request_put(cache, &resident, 1, &resident_value) ==
           HT_ECRD_PUT_OK);
    for (uint64_t key = 90; key < 90 + 3 *
             TEST_COMMON_DECAY_HALF_LIFE_WINDOWS; ++key)
        assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, NULL));
    assert(request_put(cache, &candidate, 1, &candidate_value) ==
           HT_ECRD_PUT_OK);
    ht_ecrd_destroy(cache);
}

static void test_delayed_request_token(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(1, 65536, 1, 1,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t resident = {1, 1}, candidate = {2, 2};
    ht_ecrd_value_t resident_value = value(0, 100);
    ht_ecrd_value_t candidate_value = value(0, 40);
    assert(request_put(cache, &resident, 1, &resident_value) ==
           HT_ECRD_PUT_OK);
    ht_ecrd_request_t delayed = miss(cache, candidate.key, 1);
    (void)miss(cache, 90, 1);
    (void)miss(cache, 91, 1);
    assert(ht_ecrd_put(cache, &delayed, &candidate, sizeof(candidate),
                        &candidate_value, NULL) == HT_ECRD_PUT_REJECTED_MAIN_PROTECTION);
    ht_ecrd_destroy(cache);
}

static void test_out_of_order_history_uses_earliest_observation(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(1, 65536, 1, 1,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t resident = {1, 1}, candidate = {2, 2};
    ht_ecrd_value_t resident_value = value(0, 450);
    ht_ecrd_value_t candidate_value = value(0, 100);
    assert(request_put(cache, &resident, 1, &resident_value) ==
           HT_ECRD_PUT_OK);
    ht_ecrd_request_t earlier = miss(cache, candidate.key, 1);
    ht_ecrd_request_t later = miss(cache, candidate.key, 1);
    assert(ht_ecrd_put(cache, &later, &candidate, sizeof(candidate),
                        &candidate_value, NULL) == HT_ECRD_PUT_REJECTED_MAIN_PROTECTION);
    assert(ht_ecrd_put(cache, &earlier, &candidate, sizeof(candidate),
                        &candidate_value, NULL) == HT_ECRD_PUT_REJECTED_MAIN_PROTECTION);
    ht_ecrd_request_t accumulated = miss(cache, candidate.key, 1);
    assert(accumulated.demand_event_mass == 3 * HT_ECRD_DEMAND_EVENT_UNIT);
    ht_ecrd_abandon(cache, &accumulated);
    assert(ht_ecrd_get(cache, &resident.key, sizeof(resident.key), 1, NULL) !=
           NULL);
    ht_ecrd_destroy(cache);
}

static void test_put_merges_history_created_after_miss(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(1, 65536, 1, 1,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t resident = {1, 1}, candidate = {2, 2};
    ht_ecrd_value_t resident_value = value(0, 180);
    ht_ecrd_value_t candidate_value = value(0, 100);
    assert(request_put(cache, &resident, 1, &resident_value) ==
           HT_ECRD_PUT_OK);
    ht_ecrd_request_t earlier = miss(cache, candidate.key, 1);
    ht_ecrd_request_t later = miss(cache, candidate.key, 1);
    ht_ecrd_abandon(cache, &later);

    assert(ht_ecrd_put(cache, &earlier, &candidate, sizeof(candidate),
                       &candidate_value, NULL) == HT_ECRD_PUT_OK);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.nonresident_history_hits == 0);
    assert(stats.nonresident_history_entries == 1);
    assert(ht_ecrd_get(cache, &candidate.key, sizeof(candidate.key), 1,
                       NULL));
    assert(!ht_ecrd_get(cache, &resident.key, sizeof(resident.key), 1,
                        NULL));
    ht_ecrd_destroy(cache);
}

static void test_put_exists_consumes_late_history(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(2, 65536, 1000, 2,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t entry = {1, 1};
    ht_ecrd_value_t metadata = value(0, 100);
    ht_ecrd_request_t first = miss(cache, entry.key, 1);
    ht_ecrd_request_t late = miss(cache, entry.key, 1);
    ht_ecrd_request_t duplicate = miss(cache, entry.key, 1);
    assert(ht_ecrd_put(cache, &first, &entry, sizeof(entry), &metadata,
                       NULL) == HT_ECRD_PUT_OK);
    ht_ecrd_abandon(cache, &late);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.nonresident_history_entries == 1);
    assert(ht_ecrd_put(cache, &duplicate, &entry, sizeof(entry), &metadata,
                       NULL) == HT_ECRD_PUT_EXISTS);
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.nonresident_history_entries == 0);
    ht_ecrd_destroy(cache);
}

static void test_too_large_put_preserves_merged_late_history(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(1, 65536, 1000, 1,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t entry = {1, 1};
    ht_ecrd_request_t first = miss(cache, entry.key, 1);
    ht_ecrd_request_t late = miss(cache, entry.key, 1);
    ht_ecrd_abandon(cache, &late);
    ht_ecrd_value_t too_large = value(SIZE_MAX, 100);
    assert(ht_ecrd_put(cache, &first, &entry, sizeof(entry), &too_large,
                       NULL) == HT_ECRD_PUT_TOO_LARGE);
    ht_ecrd_request_t accumulated = miss(cache, entry.key, 1);
    assert(accumulated.demand_event_mass == 3 * HT_ECRD_DEMAND_EVENT_UNIT);
    ht_ecrd_abandon(cache, &accumulated);
    ht_ecrd_destroy(cache);
}

static ht_ecrd_hit_status_t value_at_most(
    const void *entry, size_t entry_size, void *ctx) {
    assert(entry_size == sizeof(test_entry_t));
    return ((const test_entry_t *)entry)->value <= *(const uint64_t *)ctx
        ? HT_ECRD_HIT_USABLE : HT_ECRD_HIT_STALE_RETIRE;
}

static ht_ecrd_hit_status_t always_usable(
    const void *entry, size_t entry_size, void *ctx) {
    (void)entry;
    (void)ctx;
    assert(entry_size == sizeof(test_entry_t));
    return HT_ECRD_HIT_USABLE;
}

static ht_ecrd_hit_status_t never_usable(
    const void *entry, size_t entry_size, void *ctx) {
    (void)entry;
    (void)ctx;
    assert(entry_size == sizeof(test_entry_t));
    return HT_ECRD_HIT_STALE_RETIRE;
}

static ht_ecrd_hit_status_t incompatible_keep(
    const void *entry, size_t entry_size, void *ctx) {
    (void)entry;
    (void)ctx;
    assert(entry_size == sizeof(test_entry_t));
    return HT_ECRD_HIT_INCOMPATIBLE_KEEP;
}

static void test_incompatible_match_remains_resident(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(2, 65536, 1000, 2,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t entry = {1, 11};
    ht_ecrd_value_t metadata = value(0, 100);
    assert(request_put(cache, &entry, 1, &metadata) == HT_ECRD_PUT_OK);

    ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get_if(cache, &entry.key, sizeof(entry.key), 1,
                           incompatible_keep, NULL, &request));
    assert(request.kind == HT_ECRD_REQUEST_INVALID);
    assert(context.reasons[HT_ECRD_REMOVE_STALE] == 0);
    test_entry_t *found = ht_ecrd_get(
        cache, &entry.key, sizeof(entry.key), 1, NULL);
    assert(found && found->value == entry.value);
    ht_ecrd_destroy(cache);
}

static ht_ecrd_t *make_bench_option_cache(
    size_t capacity, uint32_t disabled_features) {
    ht_ecrd_config_t config = {
        .capacity = capacity,
        .entry_size = sizeof(test_entry_t),
        .max_bytes = 1024U * 1024U,
        .hash_fn = entry_hash,
    };
    ht_ecrd_bench_options_t options = {
        .disabled_features = disabled_features,
    };
    return ht_ecrd_create_bench(&config, &options);
}

static void test_benchmark_policy_options(void) {
    ht_ecrd_t *cache = make_bench_option_cache(
        8, HT_ECRD_BENCH_DISABLE_VICTIM);
    assert(cache);
    ht_ecrd_telemetry_snapshot_t snapshot;
    ht_ecrd_telemetry_snapshot(cache, &snapshot);
    assert(snapshot.main_capacity == 8 && snapshot.victim_capacity == 0);
    ht_ecrd_destroy(cache);

    cache = make_bench_option_cache(2, HT_ECRD_BENCH_DISABLE_HISTORY);
    assert(cache);
    ht_ecrd_request_t first = miss(cache, 1, 1);
    assert(ht_ecrd_abandon(cache, &first));
    ht_ecrd_request_t second = miss(cache, 1, 1);
    assert(second.demand_event_mass == 1 * HT_ECRD_DEMAND_EVENT_UNIT);
    assert(ht_ecrd_abandon(cache, &second));
    ht_ecrd_destroy(cache);

    cache = make_bench_option_cache(
        8, HT_ECRD_BENCH_DISABLE_VICTIM_TARGET);
    assert(cache);
    ht_ecrd_value_t protected_value = value(0, 1000);
    for (uint64_t key = 1; key <= 7; ++key) {
        test_entry_t entry = {key, key};
        assert(request_put(cache, &entry, 1, &protected_value) ==
               HT_ECRD_PUT_OK);
    }
    test_entry_t weak = {99, 99};
    ht_ecrd_value_t weak_value = value(0, 1);
    assert(request_put(cache, &weak, 1, &weak_value) ==
           HT_ECRD_PUT_REJECTED_MAIN_PROTECTION);
    ht_ecrd_telemetry_snapshot(cache, &snapshot);
    assert(snapshot.victim_entries == 0);
    ht_ecrd_destroy(cache);
}

static void test_common_decay_reference_boundaries(void) {
    static const uint32_t masses[] = {
        0, 1, HT_ECRD_DEMAND_EVENT_UNIT,
        UINT32_C(0x03ffffff), UINT32_MAX,
    };
    for (uint64_t start = 0; start < 32; ++start) {
        uint32_t previous = UINT32_MAX;
        for (uint64_t now = start; now < start + 1024; ++now) {
            uint64_t elapsed =
                now / TEST_COMMON_DECAY_HALF_LIFE_WINDOWS -
                start / TEST_COMMON_DECAY_HALF_LIFE_WINDOWS;
            for (size_t i = 0; i < sizeof(masses) / sizeof(masses[0]); ++i) {
                uint32_t expected = elapsed >= 32 ? 0 :
                    masses[i] >> elapsed;
                assert(ecrd_math_common_decay_mass(
                           masses[i], now, start,
                           TEST_COMMON_DECAY_HALF_LIFE_WINDOWS) == expected);
            }
            uint32_t current = ecrd_math_common_decay_mass(
                UINT32_MAX, now, start,
                TEST_COMMON_DECAY_HALF_LIFE_WINDOWS);
            assert(current <= previous);
            previous = current;
        }
    }
    assert(ecrd_math_common_decay_mass(
               UINT32_MAX, UINT64_MAX, 0,
               TEST_COMMON_DECAY_HALF_LIFE_WINDOWS) == 0);
}

static void test_common_decay_delayed_merge_aligns_reference_time(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(
        1, 65536, 1, 1, entry_hash, &context);
    assert(cache);
    test_entry_t guard = {1, 1}, candidate = {2, 2};
    ht_ecrd_value_t guard_value = value(0, UINT64_C(1000000000));
    ht_ecrd_value_t candidate_value = value(0, 1);
    assert(request_put(cache, &guard, 1, &guard_value) == HT_ECRD_PUT_OK);

    ht_ecrd_request_t earlier = miss(cache, candidate.key, 1);
    uint32_t earlier_mass = earlier.demand_event_mass;
    uint64_t earlier_start = earlier.demand_observation_start_window;
    for (unsigned i = 0; i < 2 * TEST_COMMON_DECAY_HALF_LIFE_WINDOWS; ++i)
        assert(ht_ecrd_get(cache, &guard.key, sizeof(guard.key), 1, NULL));
    ht_ecrd_request_t later = miss(cache, candidate.key, 1);
    uint32_t later_mass = later.demand_event_mass;
    uint64_t merge_window = later.demand_observation_start_window;
    assert(ht_ecrd_abandon(cache, &later));

    uint32_t expected = ecrd_math_common_decay_mass(
        earlier_mass, merge_window, earlier_start,
        TEST_COMMON_DECAY_HALF_LIFE_WINDOWS);
    uint32_t aligned_later = ecrd_math_common_decay_mass(
        later_mass, merge_window, merge_window,
        TEST_COMMON_DECAY_HALF_LIFE_WINDOWS);
    assert(UINT32_MAX - expected >= aligned_later);
    expected += aligned_later;
    assert(ht_ecrd_put(cache, &earlier, &candidate, sizeof(candidate),
                       &candidate_value, NULL) ==
           HT_ECRD_PUT_REJECTED_MAIN_PROTECTION);

    ht_ecrd_debug_resident_t residents[1];
    ht_ecrd_debug_history_t history[2];
    size_t resident_count = 0, history_count = 0;
    assert(ht_ecrd_debug_snapshot(cache, residents, 1, &resident_count,
                                  history, 2, &history_count));
    assert(resident_count == 1 && history_count == 1);
    assert(history[0].hash == candidate.key);
    assert(history[0].demand_event_mass == expected);
    assert(history[0].demand_observation_start_window == merge_window);
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
}

static ht_ecrd_t *make_planner_test_cache(uint32_t disabled_features) {
    ht_ecrd_config_t config = {
        .capacity = 2,
        .entry_size = sizeof(test_entry_t),
        .max_bytes = 65536,
        .eviction_sample_steps = 2,
        .eviction_sample_scores = 2,
        .max_selection_batches = 1,
        .max_affected_entries_per_admission = 2,
        .demand_exposure_window_requests = 1000,
        .hash_fn = entry_hash,
        .eq_fn = entry_equal,
    };
    ht_ecrd_bench_options_t options = {
        .disabled_features = disabled_features,
    };
    ht_ecrd_t *cache = ht_ecrd_create_bench(&config, &options);
    assert(cache);
    test_entry_t main_entry = {1, 1}, victim_entry = {2, 2};
    ht_ecrd_value_t main_value = value(0, 100);
    ht_ecrd_value_t victim_value = value(0, 1);
    assert(request_put(cache, &main_entry, 1, &main_value) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &victim_entry, 1, &victim_value) ==
           HT_ECRD_PUT_OK);
    return cache;
}

static uint64_t debug_main_hand_key(ht_ecrd_t *cache) {
    ht_ecrd_debug_resident_t residents[8];
    ht_ecrd_debug_history_t history[8];
    size_t resident_count = 0, history_count = 0;
    assert(ht_ecrd_debug_snapshot(cache, residents, 8, &resident_count,
                                  history, 8, &history_count));
    for (size_t i = 0; i < resident_count; ++i)
        if (residents[i].is_main_hand)
            return ((const test_entry_t *)residents[i].entry)->key;
    return UINT64_MAX;
}

static void assert_debug_target_plans_equal(
    const ht_ecrd_debug_target_plan_t *left,
    const ht_ecrd_debug_target_plan_t *right) {
    assert(left->outcome == right->outcome);
    assert(left->irreversible_loss_rate == right->irreversible_loss_rate);
    assert(left->net_gain_rate == right->net_gain_rate);
    assert(left->main_protection_gain_rate ==
           right->main_protection_gain_rate);
    assert(left->demotion_count == right->demotion_count);
    assert(left->drop_count == right->drop_count);
    assert(left->affected_count == right->affected_count);
}

static void assert_telemetry_snapshots_equal(
    const ht_ecrd_telemetry_snapshot_t *left,
    const ht_ecrd_telemetry_snapshot_t *right) {
    size_t left_length = ht_ecrd_telemetry_format(
        left, HT_ECRD_TELEMETRY_JSON, NULL, 0);
    size_t right_length = ht_ecrd_telemetry_format(
        right, HT_ECRD_TELEMETRY_JSON, NULL, 0);
    assert(left_length != SIZE_MAX && left_length == right_length);
    char *left_json = malloc(left_length + 1);
    char *right_json = malloc(right_length + 1);
    assert(left_json && right_json);
    assert(ht_ecrd_telemetry_format(
               left, HT_ECRD_TELEMETRY_JSON, left_json,
               left_length + 1) == left_length);
    assert(ht_ecrd_telemetry_format(
               right, HT_ECRD_TELEMETRY_JSON, right_json,
               right_length + 1) == right_length);
    assert(memcmp(left_json, right_json, left_length + 1) == 0);
    free(left_json);
    free(right_json);
}

static void test_free_main_admission_skips_candidate_collection(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(
        8, 65536, 1000, 8, entry_hash, &context);
    assert(cache);
    test_entry_t first = {1, 1}, second = {2, 2};
    ht_ecrd_value_t metadata = value(1, 10);
    assert(request_put(cache, &first, 1, &metadata) == HT_ECRD_PUT_OK);
    uint64_t hand = debug_main_hand_key(cache);
    ht_ecrd_telemetry_snapshot_t before, after;
    assert(ht_ecrd_telemetry_snapshot(cache, &before));
    assert(request_put(cache, &second, 1, &metadata) == HT_ECRD_PUT_OK);
    assert(ht_ecrd_telemetry_snapshot(cache, &after));
    assert(after.selection_steps == before.selection_steps);
    assert(after.selection_scores == before.selection_scores);
    assert(debug_main_hand_key(cache) == hand);
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
}

static void test_main_plan_prefers_lower_protection_loss(void) {
    test_context_t context = {0};
    size_t fixed = fixed_bytes(16, entry_hash);
    ht_ecrd_t *cache = make_cache_full(16, fixed + 1000, 1000, 16,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t higher = {1, 1}, lower = {2, 2};
    ht_ecrd_value_t higher_value = value(100, 5);
    ht_ecrd_value_t lower_value = value(1, 1);
    ht_ecrd_value_t protected_value = value(0, 100);
    assert(request_put(cache, &higher, 1, &higher_value) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &lower, 1, &lower_value) == HT_ECRD_PUT_OK);
    for (uint64_t key = 3; key <= 14; ++key) {
        test_entry_t entry = {key, key};
        assert(request_put(cache, &entry, 1, &protected_value) ==
               HT_ECRD_PUT_OK);
    }
    ht_ecrd_debug_resident_t residents[16];
    size_t resident_count = 0, history_count = 0;
    assert(ht_ecrd_debug_snapshot(cache, residents, 16, &resident_count,
                                  NULL, 0, &history_count));
    size_t lower_slot = SIZE_MAX;
    for (size_t i = 0; i < resident_count; ++i)
        if (((const test_entry_t *)residents[i].entry)->key == lower.key)
            lower_slot = residents[i].resident_slot;
    assert(lower_slot != SIZE_MAX);

    ht_ecrd_debug_plan_preview_t preview;
    size_t demotions[16], drops[16], victim_drops[16];
    assert(ht_ecrd_debug_plan_preview(
        cache, 0, common_decay_candidate_rate(
            10, HT_ECRD_DEMAND_EVENT_UNIT),
        HT_ECRD_DEBUG_PLAN_MAIN_FIRST, &preview,
        demotions, 16, drops, 16, victim_drops, 16));
    assert(preview.main.outcome == HT_ECRD_DEBUG_PLAN_OK);
    assert(preview.main.demotion_count == 1);
    assert(demotions[0] == lower_slot);
    assert(preview.main.main_protection_gain_rate == 9.0 / 32.0);

    test_entry_t candidate = {99, 99};
    ht_ecrd_value_t candidate_value = value(0, 10);
    assert(request_put(cache, &candidate, 1, &candidate_value) ==
           HT_ECRD_PUT_OK);
    assert(ht_ecrd_debug_snapshot(cache, residents, 16, &resident_count,
                                  NULL, 0, &history_count));
    bool lower_is_victim = false;
    bool higher_is_main = false;
    bool candidate_is_main = false;
    for (size_t i = 0; i < resident_count; ++i) {
        const test_entry_t *entry = residents[i].entry;
        if (entry->key == lower.key)
            lower_is_victim =
                residents[i].tier == HT_ECRD_DEBUG_VICTIM;
        else if (entry->key == higher.key)
            higher_is_main = residents[i].tier == HT_ECRD_DEBUG_MAIN;
        else if (entry->key == candidate.key)
            candidate_is_main = residents[i].tier == HT_ECRD_DEBUG_MAIN;
    }
    assert(lower_is_victim);
    assert(higher_is_main);
    assert(candidate_is_main);
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
}

static void test_debug_plan_preview_is_order_independent(void) {
    ht_ecrd_t *cache = make_planner_test_cache(0);
    uint64_t hand_before = debug_main_hand_key(cache);
    ht_ecrd_telemetry_snapshot_t stats_before, stats_after;
    assert(ht_ecrd_telemetry_snapshot(cache, &stats_before));
    ht_ecrd_debug_plan_preview_t main_first, victim_first;
    size_t main_first_demotions[2], main_first_drops[2];
    size_t main_first_victim_drops[2];
    size_t victim_first_demotions[2], victim_first_main_drops[2];
    size_t victim_first_drops[2];
    assert(ht_ecrd_debug_plan_preview(
        cache, 0, 10.0, HT_ECRD_DEBUG_PLAN_MAIN_FIRST, &main_first,
        main_first_demotions, 2, main_first_drops, 2,
        main_first_victim_drops, 2));
    assert(ht_ecrd_debug_plan_preview(
        cache, 0, 10.0, HT_ECRD_DEBUG_PLAN_VICTIM_FIRST, &victim_first,
        victim_first_demotions, 2, victim_first_main_drops, 2,
        victim_first_drops, 2));
    assert_debug_target_plans_equal(&main_first.main, &victim_first.main);
    assert_debug_target_plans_equal(
        &main_first.victim, &victim_first.victim);
    assert(main_first.selected_outcome == victim_first.selected_outcome);
    assert(main_first.selected_target == victim_first.selected_target);
    assert(main_first.current_main_hand_slot ==
           victim_first.current_main_hand_slot);
    assert(main_first.next_main_hand_slot == victim_first.next_main_hand_slot);
    assert(main_first.main.demotion_count <= 2);
    assert(main_first.main.drop_count <= 2);
    assert(main_first.victim.drop_count <= 2);
    assert(memcmp(main_first_demotions, victim_first_demotions,
                  main_first.main.demotion_count * sizeof(size_t)) == 0);
    assert(memcmp(main_first_drops, victim_first_main_drops,
                  main_first.main.drop_count * sizeof(size_t)) == 0);
    assert(memcmp(main_first_victim_drops, victim_first_drops,
                  main_first.victim.drop_count * sizeof(size_t)) == 0);
    assert(ht_ecrd_telemetry_snapshot(cache, &stats_after));
    assert_telemetry_snapshots_equal(&stats_before, &stats_after);
    assert(debug_main_hand_key(cache) == hand_before);
    assert(ht_ecrd_debug_validate(cache));

    /* A free MAIN slot has maximal zero-loss gain. Full evaluation must agree
     * with the zero-drop shortcut without mutating the cache. */
    ht_ecrd_destroy(cache);
    test_context_t context = {0};
    cache = make_cache(8, 65536, entry_hash, &context);
    assert(cache);
    assert(ht_ecrd_debug_plan_preview(
        cache, 0, 100.0, HT_ECRD_DEBUG_PLAN_VICTIM_FIRST, &victim_first,
        victim_first_demotions, 2, victim_first_main_drops, 2,
        victim_first_drops, 2));
    assert(victim_first.main.outcome == HT_ECRD_DEBUG_PLAN_OK);
    assert(victim_first.main.irreversible_loss_rate == 0.0);
    assert(victim_first.selected_target == HT_ECRD_DEBUG_MAIN);
    assert(debug_main_hand_key(cache) == UINT64_MAX);
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
}

static void test_materialization_faults_are_atomic(void) {
    const uint32_t faults[] = {
        HT_ECRD_BENCH_FAULT_MATERIALIZE_VALIDATE,
        HT_ECRD_BENCH_FAULT_MATERIALIZE_AFTER_MARK,
    };
    for (size_t i = 0; i < sizeof(faults) / sizeof(*faults); ++i) {
        ht_ecrd_t *cache = make_planner_test_cache(0);
        uint64_t hand_before = debug_main_hand_key(cache);
        assert(ht_ecrd_bench_set_planner_faults(cache, faults[i]));
        test_entry_t candidate = {3, 3};
        ht_ecrd_value_t metadata = value(0, 10);
        ht_ecrd_request_t request = miss(cache, candidate.key, 1);
        assert(ht_ecrd_put(cache, &request, &candidate, sizeof(candidate),
                           &metadata, NULL) == HT_ECRD_PUT_INTERNAL_ERROR);
        assert(request.kind == HT_ECRD_REQUEST_CONSUMED);
        assert(debug_main_hand_key(cache) == hand_before);
        ht_ecrd_telemetry_snapshot_t stats;
        assert(ht_ecrd_telemetry_snapshot(cache, &stats));
        assert(stats.entries == 2 && stats.internal_errors == 1);
        assert(ht_ecrd_debug_validate(cache));
        assert(ht_ecrd_bench_set_planner_faults(cache, 0));
        ht_ecrd_request_t restored = miss(cache, candidate.key, 1);
        assert(restored.demand_event_mass == 2 * HT_ECRD_DEMAND_EVENT_UNIT);
        assert(ht_ecrd_abandon(cache, &restored));
        ht_ecrd_destroy(cache);
    }
}

static void test_target_planner_internal_errors_are_dominant(void) {
    const uint32_t faults[] = {
        HT_ECRD_BENCH_FAULT_MAIN_PLANNER,
        HT_ECRD_BENCH_FAULT_VICTIM_PLANNER,
    };
    const uint64_t costs[] = {10, 200};
    for (size_t i = 0; i < sizeof(faults) / sizeof(*faults); ++i) {
        ht_ecrd_t *cache = make_planner_test_cache(0);
        uint64_t hand_before = debug_main_hand_key(cache);
        assert(ht_ecrd_bench_set_planner_faults(cache, faults[i]));
        test_entry_t candidate = {3, 3};
        ht_ecrd_value_t metadata = value(0, costs[i]);
        ht_ecrd_request_t request = miss(cache, candidate.key, 1);
        assert(ht_ecrd_put(cache, &request, &candidate, sizeof(candidate),
                           &metadata, NULL) == HT_ECRD_PUT_INTERNAL_ERROR);
        assert(request.kind == HT_ECRD_REQUEST_CONSUMED);
        ht_ecrd_telemetry_snapshot_t stats;
        ht_ecrd_telemetry_snapshot(cache, &stats);
        assert(stats.entries == 2 && stats.internal_errors == 1);
        assert(debug_main_hand_key(cache) == hand_before);
        assert(ht_ecrd_debug_validate(cache));
        assert(ht_ecrd_bench_set_planner_faults(cache, 0));
        ht_ecrd_request_t restored = miss(cache, candidate.key, 1);
        assert(restored.demand_event_mass == 2 * HT_ECRD_DEMAND_EVENT_UNIT);
        assert(ht_ecrd_abandon(cache, &restored));
        ht_ecrd_destroy(cache);
    }

    /* A zero-loss MAIN plan must not short-circuit a fault reported by the
     * alternative target planner. */
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache(8, 65536, entry_hash, &context);
    assert(cache);
    assert(ht_ecrd_bench_set_planner_faults(
        cache, HT_ECRD_BENCH_FAULT_VICTIM_PLANNER));
    test_entry_t candidate = {1, 1};
    ht_ecrd_value_t metadata = value(0, 100);
    ht_ecrd_request_t request = miss(cache, candidate.key, 1);
    assert(ht_ecrd_put(cache, &request, &candidate, sizeof(candidate),
                       &metadata, NULL) == HT_ECRD_PUT_INTERNAL_ERROR);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.entries == 0 && stats.internal_errors == 1);
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
}

#ifdef HT_ECRD_TELEMETRY
static void test_telemetry_format_schema(void) {
    static const char expected_json[] =
        "{\"schema_version\":1,\"state\":{\"entries\":0,"
        "\"main_entries\":0,\"victim_entries\":0,\"main_capacity\":0,"
        "\"victim_capacity\":0,\"victim_external_bytes\":0,"
        "\"victim_external_byte_target\":0,\"unused_victim_slots\":0,"
        "\"policy_charged_bytes\":0,\"policy_retained_bytes\":0,"
        "\"telemetry_overhead_bytes\":0,"
        "\"total_accounted_retained_bytes\":0,\"byte_limit\":0,"
        "\"nonresident_history_entries\":0,"
        "\"nonresident_history_capacity\":0,\"generation\":0,"
        "\"generation_bound\":false},"
        "\"counters\":{\"hits\":0,\"main_hits\":0,\"victim_hits\":0,"
        "\"misses\":0,\"stale_matches\":0,\"insertions\":0,"
        "\"victim_target_admissions\":0,\"victim_target_lineage_hits\":0,"
        "\"evictions\":0,\"victim_demotions\":0,\"victim_rescues\":0,"
        "\"victim_rescue_misses\":0,\"victim_renewals\":0,"
        "\"rescue_requests\":0,\"rescue_queue_full\":0,"
        "\"rescue_attempts\":0,\"rescue_no_fit\":0,"
        "\"rescue_rate_rejections\":0,"
        "\"pending_rescue_final_drops\":0,\"victim_final_drops\":0,"
        "\"admission_rejections\":0,\"main_protection_rejections\":0,"
        "\"final_loss_rejections\":0,\"work_bound_rejections\":0,"
        "\"no_feasible_plan_rejections\":0,\"zero_value_rejections\":0,"
        "\"too_large_rejections\":0,"
        "\"internal_errors\":0,\"nonresident_history_hits\":0,"
        "\"history_victim_drop_hits\":0,"
        "\"history_main_protection_reject_hits\":0,"
        "\"history_final_loss_reject_hits\":0,"
        "\"history_work_bound_reject_hits\":0,"
        "\"history_no_feasible_plan_reject_hits\":0,"
        "\"history_zero_value_reject_hits\":0,"
        "\"history_too_large_hits\":0,\"history_main_drop_hits\":0,"
        "\"history_unretained_miss_hits\":0,"
        "\"history_stale_retire_hits\":0,"
        "\"history_generation_retire_hits\":0,\"direct_main_drops\":0,"
        "\"history_evictions\":0,\"admission_final_drops\":0,"
        "\"selection_steps\":0,\"selection_scores\":0,"
        "\"resident_directory_maintenance_runs\":0,"
        "\"history_directory_maintenance_runs\":0,"
        "\"generation_retirements\":0,"
        "\"bytes_rejected\":0}}\n";
    static const char expected_markdown[] =
        "# E-CRD telemetry\n\nSchema version: 1\n\n## State\n\n"
        "| Metric | Value |\n|---|---:|\n"
        "| `entries` | 0 |\n| `main_entries` | 0 |\n"
        "| `victim_entries` | 0 |\n| `main_capacity` | 0 |\n"
        "| `victim_capacity` | 0 |\n| `victim_external_bytes` | 0 |\n"
        "| `victim_external_byte_target` | 0 |\n"
        "| `unused_victim_slots` | 0 |\n"
        "| `policy_charged_bytes` | 0 |\n"
        "| `policy_retained_bytes` | 0 |\n"
        "| `telemetry_overhead_bytes` | 0 |\n"
        "| `total_accounted_retained_bytes` | 0 |\n"
        "| `byte_limit` | 0 |\n"
        "| `nonresident_history_entries` | 0 |\n"
        "| `nonresident_history_capacity` | 0 |\n"
        "| `generation` | 0 |\n| `generation_bound` | false |\n"
        "\n## Cumulative counters\n\n"
        "| Metric | Value |\n|---|---:|\n"
        "| `hits` | 0 |\n| `main_hits` | 0 |\n| `victim_hits` | 0 |\n"
        "| `misses` | 0 |\n| `stale_matches` | 0 |\n"
        "| `insertions` | 0 |\n| `victim_target_admissions` | 0 |\n"
        "| `victim_target_lineage_hits` | 0 |\n| `evictions` | 0 |\n"
        "| `victim_demotions` | 0 |\n| `victim_rescues` | 0 |\n"
        "| `victim_rescue_misses` | 0 |\n| `victim_renewals` | 0 |\n"
        "| `rescue_requests` | 0 |\n| `rescue_queue_full` | 0 |\n"
        "| `rescue_attempts` | 0 |\n| `rescue_no_fit` | 0 |\n"
        "| `rescue_rate_rejections` | 0 |\n"
        "| `pending_rescue_final_drops` | 0 |\n"
        "| `victim_final_drops` | 0 |\n| `admission_rejections` | 0 |\n"
        "| `main_protection_rejections` | 0 |\n"
        "| `final_loss_rejections` | 0 |\n"
        "| `work_bound_rejections` | 0 |\n"
        "| `no_feasible_plan_rejections` | 0 |\n"
        "| `zero_value_rejections` | 0 |\n"
        "| `too_large_rejections` | 0 |\n| `internal_errors` | 0 |\n"
        "| `nonresident_history_hits` | 0 |\n"
        "| `history_victim_drop_hits` | 0 |\n"
        "| `history_main_protection_reject_hits` | 0 |\n"
        "| `history_final_loss_reject_hits` | 0 |\n"
        "| `history_work_bound_reject_hits` | 0 |\n"
        "| `history_no_feasible_plan_reject_hits` | 0 |\n"
        "| `history_zero_value_reject_hits` | 0 |\n"
        "| `history_too_large_hits` | 0 |\n"
        "| `history_main_drop_hits` | 0 |\n"
        "| `history_unretained_miss_hits` | 0 |\n"
        "| `history_stale_retire_hits` | 0 |\n"
        "| `history_generation_retire_hits` | 0 |\n"
        "| `direct_main_drops` | 0 |\n| `history_evictions` | 0 |\n"
        "| `admission_final_drops` | 0 |\n| `selection_steps` | 0 |\n"
        "| `selection_scores` | 0 |\n"
        "| `resident_directory_maintenance_runs` | 0 |\n"
        "| `history_directory_maintenance_runs` | 0 |\n"
        "| `generation_retirements` | 0 |\n| `bytes_rejected` | 0 |\n";
    ht_ecrd_telemetry_snapshot_t snapshot = {
        .schema_version = HT_ECRD_TELEMETRY_SCHEMA_VERSION,
    };
    char json[sizeof(expected_json)];
    size_t json_required = ht_ecrd_telemetry_format(
        &snapshot, HT_ECRD_TELEMETRY_JSON, json, sizeof(json));
    assert(json_required == sizeof(expected_json) - 1);
    assert(strcmp(json, expected_json) == 0);

    char markdown[sizeof(expected_markdown)];
    size_t markdown_required = ht_ecrd_telemetry_format(
        &snapshot, HT_ECRD_TELEMETRY_MARKDOWN,
        markdown, sizeof(markdown));
    assert(markdown_required == sizeof(expected_markdown) - 1);
    assert(strcmp(markdown, expected_markdown) == 0);

    char one_short[sizeof(expected_json) - 1];
    assert(ht_ecrd_telemetry_format(
               &snapshot, HT_ECRD_TELEMETRY_JSON,
               one_short, sizeof(one_short)) == json_required);
    assert(one_short[sizeof(one_short) - 1] == '\0');
    assert(strlen(one_short) == json_required - 1);

    char one_byte = 'x';
    assert(ht_ecrd_telemetry_format(
               &snapshot, HT_ECRD_TELEMETRY_JSON,
               &one_byte, 1) == json_required);
    assert(one_byte == '\0');
    one_byte = 'x';
    assert(ht_ecrd_telemetry_format(
               &snapshot, HT_ECRD_TELEMETRY_JSON,
               &one_byte, 0) == json_required);
    assert(one_byte == 'x');
}

static void test_telemetry_snapshot_and_formats(void) {
    test_telemetry_format_schema();
    ht_ecrd_config_t config = {
        .capacity = 8,
        .entry_size = sizeof(test_entry_t),
        .max_bytes = 1024U * 1024U,
        .hash_fn = entry_hash,
        .eq_fn = entry_equal,
    };
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);
    test_entry_t entry = {1, 11};
    ht_ecrd_value_t metadata = value(64, 1000);
    assert(request_put(cache, &entry, 1, &metadata) == HT_ECRD_PUT_OK);
    assert(ht_ecrd_get(cache, &entry.key, sizeof(entry.key), 1, NULL));

    ht_ecrd_telemetry_snapshot_t snapshot;
    assert(!ht_ecrd_telemetry_snapshot(NULL, &snapshot));
    assert(!ht_ecrd_telemetry_snapshot(cache, NULL));
    assert(ht_ecrd_telemetry_snapshot(cache, &snapshot));
    assert(snapshot.schema_version == HT_ECRD_TELEMETRY_SCHEMA_VERSION);
    assert(snapshot.entries == 1 && snapshot.hits == 1);
    assert(snapshot.policy_charged_bytes <= snapshot.byte_limit);
    assert(snapshot.policy_retained_bytes <= snapshot.policy_charged_bytes);
    assert(snapshot.telemetry_overhead_bytes > 0);
    assert(snapshot.total_accounted_retained_bytes ==
           snapshot.policy_retained_bytes +
               snapshot.telemetry_overhead_bytes);

    size_t json_required = ht_ecrd_telemetry_format(
        &snapshot, HT_ECRD_TELEMETRY_JSON, NULL, 0);
    char json[8192];
    assert(json_required < sizeof(json));
    assert(ht_ecrd_telemetry_format(
               &snapshot, HT_ECRD_TELEMETRY_JSON,
               json, sizeof(json)) == json_required);
    assert(strlen(json) == json_required);
    assert(strstr(json, "\"schema_version\":1"));
    assert(strstr(json, "\"state\":{"));
    assert(strstr(json, "\"counters\":{"));
    assert(strstr(json, "\"telemetry_overhead_bytes\":"));
    assert(json[json_required - 1] == '\n');

    size_t markdown_required = ht_ecrd_telemetry_format(
        &snapshot, HT_ECRD_TELEMETRY_MARKDOWN, NULL, 0);
    char markdown[8192];
    assert(markdown_required < sizeof(markdown));
    assert(ht_ecrd_telemetry_format(
               &snapshot, HT_ECRD_TELEMETRY_MARKDOWN,
               markdown, sizeof(markdown)) == markdown_required);
    assert(strlen(markdown) == markdown_required);
    assert(strstr(markdown, "# E-CRD telemetry"));
    assert(strstr(markdown, "## Cumulative counters"));
    assert(strstr(markdown, "| `hits` | 1 |"));

    char truncated[4] = {'x', 'x', 'x', 'x'};
    assert(ht_ecrd_telemetry_format(
               &snapshot, HT_ECRD_TELEMETRY_JSON,
               truncated, sizeof(truncated)) == json_required);
    assert(truncated[sizeof(truncated) - 1] == '\0');
    assert(ht_ecrd_telemetry_format(
               NULL, HT_ECRD_TELEMETRY_JSON, NULL, 0) == SIZE_MAX);
    assert(ht_ecrd_telemetry_format(
               &snapshot, (ht_ecrd_telemetry_format_t)99,
               NULL, 0) == SIZE_MAX);
    assert(ht_ecrd_telemetry_format(
               &snapshot, HT_ECRD_TELEMETRY_JSON,
               NULL, 1) == SIZE_MAX);

    uint64_t hits = snapshot.hits;
    uint64_t misses = snapshot.misses;
    ht_ecrd_clear(cache);
    assert(ht_ecrd_telemetry_snapshot(cache, &snapshot));
    assert(snapshot.entries == 0);
    assert(snapshot.hits == hits && snapshot.misses == misses);
    ht_ecrd_destroy(cache);
}
#endif

static void test_usable_callback_paths_for_main_and_victim(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(2, 65536, 1000, 2,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t first = {1, 11}, second = {2, 22};
    ht_ecrd_value_t metadata = value(0, 100);
    ht_ecrd_value_t stronger = value(0, UINT64_MAX);
    assert(request_put(cache, &first, 1, &metadata) == HT_ECRD_PUT_OK);
    assert(ht_ecrd_get_if(cache, &first.key, sizeof(first.key), 1,
                          always_usable, NULL, NULL));
    assert(context.reasons[HT_ECRD_REMOVE_STALE] == 0);
    assert(request_put(cache, &second, 1, &stronger) == HT_ECRD_PUT_OK);

    /* After the stronger insertion, first is in VICTIM. A globally unusable
     * match must retire it and
     * leave its evidence in history even when no replacement token is asked
     * for. */
    assert(!ht_ecrd_get_if(cache, &first.key, sizeof(first.key), 1,
                           never_usable, NULL, NULL));
    assert(context.reasons[HT_ECRD_REMOVE_STALE] == 1);
    assert(!ht_ecrd_get(cache, &first.key, sizeof(first.key), 1, NULL));
    ht_ecrd_request_t refault = miss(cache, first.key, 1);
    assert(refault.history_origin == HT_ECRD_HISTORY_STALE_RETIRE);
    assert(ht_ecrd_abandon(cache, &refault));

    ht_ecrd_request_t replacement = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get_if(cache, &second.key, sizeof(second.key), 1,
                           never_usable, NULL, &replacement));
    assert(replacement.kind == HT_ECRD_REQUEST_OPEN_STALE);
    assert(context.reasons[HT_ECRD_REMOVE_STALE] == 2);
    assert(ht_ecrd_abandon(cache, &replacement));
    ht_ecrd_destroy(cache);
}

static void test_unusable_match_is_retired_and_replaced(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(1, 65536, 1000, 1,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t resident = {1, 100}, candidate = {2, 2};
    ht_ecrd_value_t resident_value = value(0, 100);
    ht_ecrd_value_t candidate_value = value(0, 150);
    assert(request_put(cache, &resident, 1, &resident_value) ==
           HT_ECRD_PUT_OK);
    uint64_t limit = 50;
    ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
    assert(ht_ecrd_get_if(cache, &resident.key, sizeof(resident.key), 1,
                          value_at_most, &limit, &request) == NULL);
    assert(request.kind == HT_ECRD_REQUEST_OPEN_STALE);
    resident.value = 25;
    assert(ht_ecrd_put(cache, &request, &resident, sizeof(resident),
                        &resident_value, NULL) == HT_ECRD_PUT_OK);
    test_entry_t *replacement = ht_ecrd_get(
        cache, &resident.key, sizeof(resident.key), 1, NULL);
    assert(replacement && replacement->value == 25);
    assert(request_put(cache, &candidate, 1, &candidate_value) ==
           HT_ECRD_PUT_REJECTED_MAIN_PROTECTION);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.stale_matches == 1);
    assert(context.reasons[HT_ECRD_REMOVE_STALE] == 1);
    ht_ecrd_destroy(cache);
}

static void test_absent_duplicate_completion_adds_demand_credit(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(1, 65536, 1000, 1,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t resident = {1, 1}, candidate = {2, 2};
    ht_ecrd_value_t resident_value = value(0, 100);
    ht_ecrd_value_t candidate_value = value(0, 150);
    ht_ecrd_request_t first = miss(cache, resident.key, 1);
    ht_ecrd_request_t duplicate = miss(cache, resident.key, 1);
    assert(ht_ecrd_put(cache, &first, &resident, sizeof(resident),
                        &resident_value, NULL) == HT_ECRD_PUT_OK);
    assert(ht_ecrd_put(cache, &duplicate, &resident, sizeof(resident),
                        &resident_value, NULL) == HT_ECRD_PUT_EXISTS);
    assert(request_put(cache, &candidate, 1, &candidate_value) ==
           HT_ECRD_PUT_REJECTED_MAIN_PROTECTION);
    ht_ecrd_destroy(cache);
}

static void test_put_exists_keeps_first_residency_metadata(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(1, 65536, 1000, 1,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t original = {1, 11};
    test_entry_t duplicate_entry = {1, 99};
    ht_ecrd_value_t original_value = value(7, 100);
    ht_ecrd_value_t ignored_value = value(SIZE_MAX, 0);
    ht_ecrd_request_t first = miss(cache, original.key, 1);
    ht_ecrd_request_t duplicate = miss(cache, original.key, 1);
    assert(ht_ecrd_put(cache, &first, &original, sizeof(original),
                       &original_value, NULL) == HT_ECRD_PUT_OK);

    ht_ecrd_telemetry_snapshot_t before_stats;
    ht_ecrd_telemetry_snapshot(cache, &before_stats);
    ht_ecrd_debug_resident_t before[1];
    size_t before_count = 0, history_count = 0;
    assert(ht_ecrd_debug_snapshot(cache, before, 1, &before_count,
                                  NULL, 0, &history_count));
    assert(before_count == 1 && history_count == 0);

    void *stored = NULL;
    assert(ht_ecrd_put(cache, &duplicate, &duplicate_entry,
                       sizeof(duplicate_entry), &ignored_value,
                       &stored) == HT_ECRD_PUT_EXISTS);
    assert(stored != NULL);
    assert(((const test_entry_t *)stored)->value == original.value);

    ht_ecrd_telemetry_snapshot_t after_stats;
    ht_ecrd_telemetry_snapshot(cache, &after_stats);
    ht_ecrd_debug_resident_t after[1];
    size_t after_count = 0;
    assert(ht_ecrd_debug_snapshot(cache, after, 1, &after_count,
                                  NULL, 0, &history_count));
    assert(after_count == 1 && history_count == 0);
    assert(after[0].estimated_cost_reduction_ns ==
           before[0].estimated_cost_reduction_ns);
    assert(after[0].external_bytes == before[0].external_bytes);
    assert(after[0].tier == before[0].tier);
    assert(after[0].tier_position == before[0].tier_position);
    assert(after[0].demand_event_mass ==
           before[0].demand_event_mass + HT_ECRD_DEMAND_EVENT_UNIT);
    assert(after_stats.entries == before_stats.entries);
    assert(after_stats.policy_retained_bytes ==
           before_stats.policy_retained_bytes);
    assert(after_stats.victim_external_bytes ==
           before_stats.victim_external_bytes);
    assert(after_stats.insertions == before_stats.insertions);
    assert(context.disposed == 0);
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
}

static void test_put_exists_credits_victim_without_replacing_it(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(2, 65536, 1000, 2,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t victim = {1, 11};
    test_entry_t protector = {2, 22};
    test_entry_t duplicate_entry = {1, 99};
    ht_ecrd_value_t victim_value = value(7, 10);
    ht_ecrd_value_t protector_value = value(0, 100);
    ht_ecrd_value_t ignored_value = value(99, UINT64_MAX);
    ht_ecrd_request_t first = miss(cache, victim.key, 1);
    ht_ecrd_request_t duplicate = miss(cache, victim.key, 1);
    assert(ht_ecrd_put(cache, &first, &victim, sizeof(victim),
                       &victim_value, NULL) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &protector, 1, &protector_value) ==
           HT_ECRD_PUT_OK);

    ht_ecrd_debug_resident_t before[2], after[2];
    size_t before_count = 0, after_count = 0, history_count = 0;
    assert(ht_ecrd_debug_snapshot(cache, before, 2, &before_count,
                                  NULL, 0, &history_count));
    assert(before_count == 2 && history_count == 0);
    const ht_ecrd_debug_resident_t *before_victim = NULL;
    for (size_t i = 0; i < before_count; ++i) {
        const test_entry_t *entry = before[i].entry;
        if (entry->key == victim.key) before_victim = &before[i];
    }
    assert(before_victim && before_victim->tier == HT_ECRD_DEBUG_VICTIM);
    assert(!before_victim->victim_renewed);

    void *stored = NULL;
    assert(ht_ecrd_put(cache, &duplicate, &duplicate_entry,
                       sizeof(duplicate_entry), &ignored_value,
                       &stored) == HT_ECRD_PUT_EXISTS);
    assert(stored && ((const test_entry_t *)stored)->value == victim.value);
    assert(ht_ecrd_debug_snapshot(cache, after, 2, &after_count,
                                  NULL, 0, &history_count));
    assert(after_count == 2 && history_count == 0);
    const ht_ecrd_debug_resident_t *after_victim = NULL;
    for (size_t i = 0; i < after_count; ++i) {
        const test_entry_t *entry = after[i].entry;
        if (entry->key == victim.key) after_victim = &after[i];
    }
    assert(after_victim && after_victim->tier == HT_ECRD_DEBUG_VICTIM);
    assert(after_victim->victim_renewed);
    assert(after_victim->estimated_cost_reduction_ns ==
           before_victim->estimated_cost_reduction_ns);
    assert(after_victim->external_bytes == before_victim->external_bytes);
    assert(after_victim->demand_event_mass ==
           before_victim->demand_event_mass + HT_ECRD_DEMAND_EVENT_UNIT);
    assert(context.disposed == 0);
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
}

static void test_rotating_scan_advances_on_rejection(void) {
    test_context_t context = {0};
    ht_ecrd_config_t config = {
        .capacity = 3,
        .entry_size = sizeof(test_entry_t),
        .max_bytes = 65536,
        .eviction_sample_steps = 1,
        .eviction_sample_scores = 1,
        .max_selection_batches = 1,
        .max_affected_entries_per_admission = 3,
        .demand_exposure_window_requests = 1000,
        .hash_fn = entry_hash,
        .eq_fn = entry_equal,
        .dispose_fn = dispose_entry,
        .user_ctx = &context,
    };
    ht_ecrd_bench_options_t options = {
        .disabled_features = HT_ECRD_BENCH_DISABLE_VICTIM_TARGET,
    };
    ht_ecrd_t *cache = ht_ecrd_create_bench(&config, &options);
    assert(cache);
    test_entry_t cold = {0, 0}, high = {1, 1}, low = {2, 2};
    test_entry_t candidate = {3, 3}, probe = {4, 4};
    ht_ecrd_value_t cold_value = value(0, 1);
    ht_ecrd_value_t high_value = value(0, 100);
    ht_ecrd_value_t low_value = value(0, 2);
    ht_ecrd_value_t candidate_value = value(0, 10);
    assert(request_put(cache, &cold, 1, &cold_value) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &low, 1, &low_value) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &high, 1, &high_value) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &probe, 1, &cold_value) ==
           HT_ECRD_PUT_REJECTED_MAIN_PROTECTION);
    ht_ecrd_put_result_t result = request_put(
        cache, &candidate, 1, &candidate_value);
    if (result == HT_ECRD_PUT_REJECTED_MAIN_PROTECTION)
        result = request_put(cache, &candidate, 1, &candidate_value);
    assert(result == HT_ECRD_PUT_OK);
    assert(ht_ecrd_get(cache, &high.key, sizeof(high.key), 1, NULL) != NULL);
    ht_ecrd_destroy(cache);
}

static void test_generation_and_stale_token(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache(4, 65536, entry_hash, &context);
    assert(cache);
    test_entry_t entry = {1, 1};
    ht_ecrd_value_t metadata = value(0, 500);
    ht_ecrd_request_t stale = miss(cache, entry.key, 10);
    assert(ht_ecrd_put(cache, &stale, &entry, sizeof(entry), &metadata, NULL) ==
           HT_ECRD_PUT_OK);
    ht_ecrd_request_t pending = miss(cache, 2, 10);
    ht_ecrd_telemetry_snapshot_t before_mismatch;
    ht_ecrd_telemetry_snapshot(cache, &before_mismatch);
    ht_ecrd_request_t mismatch = HT_ECRD_REQUEST_INIT;
    uint64_t other_key = 3;
    assert(!ht_ecrd_get(cache, &other_key, sizeof(other_key), 11,
                        &mismatch));
    assert(mismatch.kind == HT_ECRD_REQUEST_INVALID);
    ht_ecrd_telemetry_snapshot_t after_mismatch;
    ht_ecrd_telemetry_snapshot(cache, &after_mismatch);
    assert(after_mismatch.misses == before_mismatch.misses);
    assert(after_mismatch.entries == before_mismatch.entries);
    assert(ht_ecrd_advance_generation(cache, 11));
    assert(context.reasons[HT_ECRD_REMOVE_GENERATION] == 1);
    test_entry_t old = {2, 2};
    assert(ht_ecrd_put(cache, &pending, &old, sizeof(old), &metadata, NULL) ==
           HT_ECRD_PUT_STALE_GENERATION);
    assert(pending.kind == HT_ECRD_REQUEST_CONSUMED);
    assert(ht_ecrd_put(cache, &pending, &old, sizeof(old), &metadata, NULL) ==
           HT_ECRD_PUT_INVALID);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.entries == 0 && stats.generation == 11);
    assert(stats.generation_retirements == 1 &&
           stats.nonresident_history_entries == 2);
    ht_ecrd_destroy(cache);
}

static void test_generation_retires_residents_and_keeps_history(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(2, 65536, 1000, 1,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t first = {1, 1}, second = {2, 2}, rejected = {3, 3};
    ht_ecrd_value_t first_value = value(1, 50);
    ht_ecrd_value_t second_value = value(1, 200);
    ht_ecrd_value_t rejected_value = value(1, 1);
    assert(request_put(cache, &first, 1, &first_value) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &second, 1, &second_value) == HT_ECRD_PUT_OK);
    assert(request_put(cache, &rejected, 1, &rejected_value) ==
           HT_ECRD_PUT_REJECTED_FINAL_LOSS);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.main_entries == 1 && stats.victim_entries == 1);
    assert(stats.nonresident_history_entries == 1);

    assert(ht_ecrd_advance_generation(cache, 2));
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.entries == 0 && stats.nonresident_history_entries == 1);
    assert(stats.generation_retirements == 2);
    assert(context.reasons[HT_ECRD_REMOVE_GENERATION] == 2);
    ht_ecrd_destroy(cache);
}

static void test_generation_preserves_demand_but_not_cost(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(4, 65536, 1, 4,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t entry = {1, 1};
    ht_ecrd_value_t old_value = value(0, 100);
    assert(request_put(cache, &entry, 1, &old_value) == HT_ECRD_PUT_OK);
    for (unsigned i = 0; i < 3; ++i)
        assert(ht_ecrd_get(cache, &entry.key, sizeof(entry.key), 1, NULL));
    for (unsigned i = 0; i < 4; ++i) {
        ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
        assert(!ht_ecrd_get_if(cache, &entry.key, sizeof(entry.key), 1,
                               incompatible_keep, NULL, &request));
        assert(request.kind == HT_ECRD_REQUEST_INVALID);
    }
    ht_ecrd_telemetry_snapshot_t before, after;
    ht_ecrd_telemetry_snapshot(cache, &before);
    assert(ht_ecrd_advance_generation(cache, 2));
    ht_ecrd_telemetry_snapshot(cache, &after);
#ifdef HT_ECRD_DEBUG
    ht_ecrd_debug_history_t history[2];
    size_t resident_count = 0, history_count = 0;
    assert(ht_ecrd_debug_snapshot(cache, NULL, 0, &resident_count,
                                  history, 2, &history_count));
    assert(resident_count == 0 && history_count == 1);
    assert(history[0].hash == entry.key);
    assert(history[0].demand_event_mass == 4 * HT_ECRD_DEMAND_EVENT_UNIT);
    assert(history[0].demand_observation_start_window == 7);
    assert(history[0].origin == HT_ECRD_HISTORY_GENERATION_RETIRE);
#endif
    ht_ecrd_request_t request = miss(cache, entry.key, 2);
    assert(request.demand_event_mass == 5 * HT_ECRD_DEMAND_EVENT_UNIT);
    assert(request.demand_observation_start_window == 8);
    ht_ecrd_value_t fresh_value = value(0, 999);
    entry.value = 2;
    assert(ht_ecrd_put(cache, &request, &entry, sizeof(entry),
                        &fresh_value, NULL) == HT_ECRD_PUT_OK);
#ifdef HT_ECRD_DEBUG
    ht_ecrd_debug_resident_t resident;
    size_t fresh_resident_count = 0, fresh_history_count = 0;
    assert(ht_ecrd_debug_snapshot(cache, &resident, 1,
                                  &fresh_resident_count, NULL, 0,
                                  &fresh_history_count));
    assert(fresh_resident_count == 1 && fresh_history_count == 0);
    assert(resident.estimated_cost_reduction_ns == 999);
#endif
    ht_ecrd_clear(cache);
    ht_ecrd_telemetry_snapshot(cache, &after);
    assert(after.entries == 0 && after.nonresident_history_entries == 0);
    ht_ecrd_destroy(cache);
}

static void test_generation_keeps_highest_demand_priors(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(4, 65536, 1000, 4,
                                       entry_hash, &context);
    assert(cache);
    ht_ecrd_value_t metadata = value(0, 100);
    for (uint64_t key = 1; key <= 4; ++key) {
        test_entry_t entry = {key, key};
        assert(request_put(cache, &entry, 1, &metadata) == HT_ECRD_PUT_OK);
    }
    for (unsigned i = 0; i < 12; ++i) {
        uint64_t key = 1;
        assert(ht_ecrd_get(cache, &key, sizeof(key), 1, NULL));
    }
    for (unsigned i = 0; i < 6; ++i) {
        ht_ecrd_request_t request = miss(cache, 99, 1);
        assert(ht_ecrd_abandon(cache, &request));
    }

    assert(ht_ecrd_advance_generation(cache, 2));
#ifdef HT_ECRD_DEBUG
    ht_ecrd_debug_history_t history[2];
    size_t resident_count = 0, history_count = 0;
    assert(ht_ecrd_debug_snapshot(cache, NULL, 0, &resident_count,
                                  history, 2, &history_count));
    assert(resident_count == 0 && history_count == 2);
    bool found_hot_resident = false, found_hot_history = false;
    for (size_t i = 0; i < history_count; ++i) {
        found_hot_resident |= history[i].hash == 1;
        found_hot_history |= history[i].hash == 99;
    }
    assert(found_hot_resident && found_hot_history);
#endif
    ht_ecrd_destroy(cache);
}

static void test_repeated_generations_do_not_amplify_sparse_demand(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(4, 65536, 1, 4,
                                       entry_hash, &context);
    assert(cache);
    test_entry_t sparse = {1, 1};
    ht_ecrd_value_t metadata = value(0, 100);
    assert(request_put(cache, &sparse, 1, &metadata) == HT_ECRD_PUT_OK);
    for (unsigned i = 0; i < 90; ++i) {
        ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
        assert(!ht_ecrd_get_if(cache, &sparse.key, sizeof(sparse.key), 1,
                               incompatible_keep, NULL, &request));
        assert(request.kind == HT_ECRD_REQUEST_INVALID);
    }
    assert(ht_ecrd_advance_generation(cache, 2));
#ifdef HT_ECRD_DEBUG
    ht_ecrd_debug_history_t first[2], later[2];
    size_t resident_count = 0, first_count = 0, later_count = 0;
    assert(ht_ecrd_debug_snapshot(cache, NULL, 0, &resident_count,
                                  first, 2, &first_count));
    const ht_ecrd_debug_history_t *sparse_first = NULL;
    for (size_t i = 0; i < first_count; ++i)
        if (first[i].hash == sparse.key) sparse_first = &first[i];
    assert(sparse_first);
    uint32_t event_mass = sparse_first->demand_event_mass;
    uint64_t observation_start =
        sparse_first->demand_observation_start_window;
#endif
    for (uint64_t generation = 3; generation <= 8; ++generation)
        assert(ht_ecrd_advance_generation(cache, generation));
#ifdef HT_ECRD_DEBUG
    assert(ht_ecrd_debug_snapshot(cache, NULL, 0, &resident_count,
                                  later, 2, &later_count));
    const ht_ecrd_debug_history_t *sparse_later = NULL;
    for (size_t i = 0; i < later_count; ++i)
        if (later[i].hash == sparse.key) sparse_later = &later[i];
    assert(sparse_later);
    assert(sparse_later->demand_event_mass == event_mass);
    assert(sparse_later->demand_observation_start_window ==
           observation_start);
#endif
    ht_ecrd_destroy(cache);
}

static ht_ecrd_t *make_generation_order_cache(
    const uint64_t order[4], test_context_t *context) {
    ht_ecrd_t *cache = make_cache_full(4, 65536, 1000, 4,
                                       entry_hash, context);
    assert(cache);
    ht_ecrd_value_t metadata = value(0, 100);
    for (size_t i = 0; i < 4; ++i) {
        test_entry_t entry = {order[i], order[i]};
        assert(request_put(cache, &entry, 1, &metadata) == HT_ECRD_PUT_OK);
    }
    for (unsigned i = 0; i < 12; ++i) {
        uint64_t key = 1;
        assert(ht_ecrd_get(cache, &key, sizeof(key), 1, NULL));
    }
    for (unsigned i = 0; i < 6; ++i) {
        ht_ecrd_request_t request = miss(cache, 99, 1);
        assert(ht_ecrd_abandon(cache, &request));
    }
    assert(ht_ecrd_advance_generation(cache, 2));
    return cache;
}

static void test_generation_survivors_ignore_resident_traversal_order(void) {
    const uint64_t ascending[4] = {1, 2, 3, 4};
    const uint64_t shuffled[4] = {4, 2, 1, 3};
    test_context_t first_context = {0}, second_context = {0};
    ht_ecrd_t *first = make_generation_order_cache(
        ascending, &first_context);
    ht_ecrd_t *second = make_generation_order_cache(
        shuffled, &second_context);
#ifdef HT_ECRD_DEBUG
    ht_ecrd_debug_history_t first_history[2], second_history[2];
    size_t resident_count = 0, first_count = 0, second_count = 0;
    assert(ht_ecrd_debug_snapshot(first, NULL, 0, &resident_count,
                                  first_history, 2, &first_count));
    assert(ht_ecrd_debug_snapshot(second, NULL, 0, &resident_count,
                                  second_history, 2, &second_count));
    assert(first_count == 2 && second_count == 2);
    for (size_t i = 0; i < first_count; ++i) {
        bool found = false;
        for (size_t j = 0; j < second_count; ++j)
            if (first_history[i].hash == second_history[j].hash)
                found = true;
        assert(found);
    }
#endif
    ht_ecrd_destroy(first);
    ht_ecrd_destroy(second);
}

typedef struct {
    uint64_t hash;
    uint64_t observation_start;
    uint64_t exposure;
    uint32_t rank_mass;
    uint32_t event_mass;
} generation_oracle_candidate_t;

static uint64_t generation_random_next(uint64_t *state) {
    *state ^= *state << 13;
    *state ^= *state >> 7;
    *state ^= *state << 17;
    return *state;
}

static int generation_oracle_compare(const void *left_value,
                                     const void *right_value) {
    const generation_oracle_candidate_t *left = left_value;
    const generation_oracle_candidate_t *right = right_value;
    uint64_t left_product =
        (uint64_t)left->rank_mass * right->exposure;
    uint64_t right_product =
        (uint64_t)right->rank_mass * left->exposure;
    if (left_product != right_product)
        return left_product > right_product ? -1 : 1;
    if (left->rank_mass != right->rank_mass)
        return left->rank_mass > right->rank_mass ? -1 : 1;
    return left->hash < right->hash ? -1 : left->hash > right->hash;
}

static void test_randomized_generation_survivor_oracle(void) {
    uint64_t random = UINT64_C(0x3c6ef372fe94f82b);
    for (size_t trial = 0; trial < 256; ++trial) {
        size_t capacity = 4 + generation_random_next(&random) % 7;
        test_context_t context = {0};
        ht_ecrd_config_t config = {
            .capacity = capacity,
            .entry_size = sizeof(test_entry_t),
            .max_bytes = 1024 * 1024,
            .eviction_sample_steps = (uint32_t)capacity,
            .eviction_sample_scores = (uint32_t)capacity,
            .max_selection_batches = 1,
            .max_affected_entries_per_admission = (uint32_t)capacity,
            .demand_exposure_window_requests = 1,
            .hash_fn = entry_hash,
            .eq_fn = entry_equal,
            .dispose_fn = dispose_entry,
            .user_ctx = &context,
        };
        ht_ecrd_t *cache = ht_ecrd_create(&config);
        assert(cache);
        size_t order[10];
        for (size_t i = 0; i < capacity; ++i) order[i] = i;
        for (size_t i = capacity; i > 1; --i) {
            size_t selected = generation_random_next(&random) % i;
            size_t temporary = order[i - 1];
            order[i - 1] = order[selected];
            order[selected] = temporary;
        }
        ht_ecrd_value_t metadata = value(0, 100);
        size_t requests = 0;
        for (size_t i = 0; i < capacity; ++i) {
            test_entry_t entry = {order[i] + 1, order[i] + 1};
            assert(request_put(cache, &entry, 1, &metadata) ==
                   HT_ECRD_PUT_OK);
            requests++;
        }
        for (size_t i = 0; i < capacity; ++i) {
            unsigned hits = (unsigned)(generation_random_next(&random) % 9);
            uint64_t key = i + 1;
            for (unsigned hit = 0; hit < hits; ++hit) {
                assert(ht_ecrd_get(cache, &key, sizeof(key), 1, NULL));
                requests++;
            }
        }
        size_t history_keys = 1 + generation_random_next(&random) % capacity;
        for (size_t i = 0; i < history_keys; ++i) {
            unsigned demands = 1 +
                (unsigned)(generation_random_next(&random) % 5);
            uint64_t key = UINT64_C(0x100000000) + i;
            for (unsigned demand = 0; demand < demands; ++demand) {
                ht_ecrd_request_t request = miss(cache, key, 1);
                requests++;
                assert(ht_ecrd_abandon(cache, &request));
            }
        }

        ht_ecrd_telemetry_snapshot_t stats;
        assert(ht_ecrd_telemetry_snapshot(cache, &stats));
        ht_ecrd_debug_resident_t residents[10];
        ht_ecrd_debug_history_t history[10];
        size_t resident_count = 0, history_count = 0;
        assert(ht_ecrd_debug_snapshot(cache, residents, 10,
                                      &resident_count, history, 10,
                                      &history_count));
        generation_oracle_candidate_t expected[20];
        size_t expected_count = 0;
        uint64_t now = requests - 1;
        for (size_t i = 0; i < resident_count; ++i) {
            uint64_t elapsed_epochs =
                now / TEST_COMMON_DECAY_HALF_LIFE_WINDOWS -
                residents[i].demand_observation_start_window /
                    TEST_COMMON_DECAY_HALF_LIFE_WINDOWS;
            uint32_t aligned_mass = elapsed_epochs >= 32 ? 0 :
                residents[i].demand_event_mass >> elapsed_epochs;
            if (aligned_mass == 0) continue;
            expected[expected_count++] = (generation_oracle_candidate_t){
                .hash = residents[i].hash,
                .observation_start = now,
                .exposure = 1,
                .rank_mass = aligned_mass,
                .event_mass = aligned_mass,
            };
        }
        for (size_t i = 0; i < history_count; ++i) {
            uint64_t elapsed_epochs =
                now / TEST_COMMON_DECAY_HALF_LIFE_WINDOWS -
                history[i].demand_observation_start_window /
                    TEST_COMMON_DECAY_HALF_LIFE_WINDOWS;
            uint32_t aligned_mass = elapsed_epochs >= 32 ? 0 :
                history[i].demand_event_mass >> elapsed_epochs;
            expected[expected_count++] = (generation_oracle_candidate_t){
                .hash = history[i].hash,
                .observation_start =
                    history[i].demand_observation_start_window,
                .exposure = 1,
                .rank_mass = aligned_mass,
                .event_mass = history[i].demand_event_mass,
            };
        }
        qsort(expected, expected_count, sizeof(*expected),
              generation_oracle_compare);
        size_t keep = expected_count < stats.nonresident_history_capacity
            ? expected_count : stats.nonresident_history_capacity;

        assert(ht_ecrd_advance_generation(cache, 2));
        size_t after_residents = 0, after_history = 0;
        assert(ht_ecrd_debug_snapshot(cache, NULL, 0, &after_residents,
                                      history, 10, &after_history));
        assert(after_residents == 0 && after_history == keep);
        for (size_t i = 0; i < keep; ++i) {
            assert(history[i].hash == expected[i].hash);
            assert(history[i].demand_event_mass == expected[i].event_mass);
            assert(history[i].demand_observation_start_window ==
                   expected[i].observation_start);
        }
        assert(ht_ecrd_debug_validate(cache));
        ht_ecrd_destroy(cache);
    }
}

static void test_benchmark_generation_can_reset_demand(void) {
    ht_ecrd_config_t config = {
        .capacity = 4,
        .entry_size = sizeof(test_entry_t),
        .max_bytes = 65536,
        .hash_fn = entry_hash,
        .eq_fn = entry_equal,
    };
    ht_ecrd_bench_options_t options = {
        .generation_demand_policy =
            HT_ECRD_BENCH_GENERATION_RESET_DEMAND,
    };
    ht_ecrd_t *cache = ht_ecrd_create_bench(&config, &options);
    assert(cache);
    test_entry_t entry = {1, 1};
    ht_ecrd_value_t metadata = value(0, 100);
    assert(request_put(cache, &entry, 1, &metadata) == HT_ECRD_PUT_OK);
    assert(ht_ecrd_get(cache, &entry.key, sizeof(entry.key), 1, NULL));
    assert(ht_ecrd_advance_generation(cache, 2));
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.entries == 0 && stats.nonresident_history_entries == 0);
    ht_ecrd_request_t request = miss(cache, entry.key, 2);
    assert(request.demand_event_mass == 1 * HT_ECRD_DEMAND_EVENT_UNIT);
    assert(request.demand_observation_start_window == 0);
    assert(ht_ecrd_abandon(cache, &request));
    ht_ecrd_destroy(cache);
}

static void test_empty_generation_transition_clears_index_state(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache(4, 65536, entry_hash, &context);
    assert(cache);
    ht_ecrd_value_t metadata = value(0, 10);
    test_entry_t entry = {1, 1};
    assert(request_put(cache, &entry, 1, &metadata) == HT_ECRD_PUT_OK);
    assert(ht_ecrd_remove(cache, &entry.key, sizeof(entry.key), 1));
    assert(ht_ecrd_advance_generation(cache, 2));
    entry.value = 2;
    assert(request_put(cache, &entry, 2, &metadata) == HT_ECRD_PUT_OK);
    test_entry_t *found = ht_ecrd_get(
        cache, &entry.key, sizeof(entry.key), 2, NULL);
    assert(found && found->value == 2);
    ht_ecrd_destroy(cache);
}

static void test_index_reservation_is_stable_under_collisions(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache(1024, 1024 * 1024,
                                  collision_hash, &context);
    assert(cache);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    size_t initial_bytes = stats.policy_charged_bytes;
    ht_ecrd_value_t metadata = value(0, 1);
    for (uint64_t i = 0; i < 300; ++i) {
        test_entry_t entry = {i, i};
        assert(request_put(cache, &entry, 1, &metadata) == HT_ECRD_PUT_OK);
    }
    for (uint64_t i = 0; i < 300; ++i) {
        test_entry_t *found = ht_ecrd_get(
            cache, &i, sizeof(i), 1, NULL);
        assert(found && found->key == i && found->value == i);
    }
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.entries == 300 && stats.policy_charged_bytes == initial_bytes);
    assert(stats.policy_charged_bytes <= stats.byte_limit);
    ht_ecrd_destroy(cache);
}

static void test_deterministic_admission_churn_has_no_internal_errors(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache(64, 65536, entry_hash, &context);
    assert(cache);
    ht_ecrd_value_t metadata = value(0, 1000);
    for (uint64_t round = 0; round < 1000; ++round) {
        for (uint64_t stream = 0; stream < 6; ++stream) {
            test_entry_t entry = {
                .key = stream * 1000 + round % 32,
                .value = round,
            };
            ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
            if (ht_ecrd_get(cache, &entry.key, sizeof(entry.key), 1,
                            &request))
                continue;
            ht_ecrd_put_result_t put = ht_ecrd_put(
                cache, &request, &entry, sizeof(entry), &metadata, NULL);
            assert(put == HT_ECRD_PUT_OK || put == HT_ECRD_PUT_EXISTS ||
                   ht_ecrd_put_result_is_admission_rejection(put));
        }
    }
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.entries <= stats.main_capacity + stats.victim_capacity);
    assert(stats.policy_charged_bytes <= stats.byte_limit);
    ht_ecrd_destroy(cache);
}

static uint64_t next_random(uint64_t *state) {
    *state ^= *state << 13;
    *state ^= *state >> 7;
    *state ^= *state << 17;
    return *state;
}

typedef struct {
    bool resident[64];
    uint64_t values[64];
} ecrd_reference_model_t;

static void model_dispose(void *entry, size_t entry_size,
                          ht_ecrd_remove_reason_t reason, void *ctx) {
    (void)reason;
    assert(entry_size == sizeof(test_entry_t));
    const test_entry_t *removed = entry;
    ecrd_reference_model_t *model = ctx;
    assert(removed->key < 64);
    assert(model->resident[removed->key]);
    model->resident[removed->key] = false;
}

static void run_reference_model_case(size_t capacity, uint32_t sample,
                                     uint64_t window, uint64_t seed,
                                     ht_cache_hash_fn hash) {
    ecrd_reference_model_t model = {0};
    ht_ecrd_config_t config = {
        .capacity = capacity,
        .entry_size = sizeof(test_entry_t),
        .max_bytes = 1024 * 1024,
        .eviction_sample_steps = sample,
        .eviction_sample_scores = sample,
        .max_selection_batches = 3,
        .max_affected_entries_per_admission = 4,
        .demand_exposure_window_requests = window,
        .hash_fn = hash,
        .eq_fn = entry_equal,
        .dispose_fn = model_dispose,
        .user_ctx = &model,
    };
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);
    uint64_t generation = 1;
    uint64_t random = seed;
    for (size_t step = 0; step < 2000; ++step) {
        uint64_t draw = next_random(&random);
        uint64_t key = (draw >> 9) % 64;
        unsigned operation = (unsigned)(draw & 31U);
        if (operation == 0) {
            ht_ecrd_clear(cache);
            for (size_t i = 0; i < 64; ++i)
                assert(!model.resident[i]);
            continue;
        }
        if (operation == 1) {
            generation++;
            assert(ht_ecrd_advance_generation(cache, generation));
            for (size_t i = 0; i < 64; ++i)
                assert(!model.resident[i]);
            continue;
        }
        if (operation < 6) {
            bool expected = model.resident[key];
            assert(ht_ecrd_remove(cache, &key, sizeof(key), generation) ==
                   expected);
            assert(!model.resident[key]);
            continue;
        }

        ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
        test_entry_t *found = ht_ecrd_get(
            cache, &key, sizeof(key), generation, &request);
        assert((found != NULL) == model.resident[key]);
        if (found) {
            assert(found->key == key && found->value == model.values[key]);
            assert(request.kind == HT_ECRD_REQUEST_INVALID);
            continue;
        }
        assert(request.kind == HT_ECRD_REQUEST_OPEN_ABSENT);
        if (operation < 12) {
            assert(ht_ecrd_abandon(cache, &request));
            continue;
        }
        test_entry_t entry = {key, draw};
        ht_ecrd_value_t metadata = value(
            (size_t)((draw >> 18) & 255U),
            ((draw >> 32) & UINT64_C(0xfffff)) + 1);
        ht_ecrd_put_result_t result = ht_ecrd_put(
            cache, &request, &entry, sizeof(entry), &metadata, NULL);
        if (result == HT_ECRD_PUT_OK) {
            assert(!model.resident[key]);
            model.resident[key] = true;
            model.values[key] = draw;
        } else {
            assert(ht_ecrd_put_result_is_admission_rejection(result));
            assert(!model.resident[key]);
        }
#ifdef HT_ECRD_DEBUG
        assert(ht_ecrd_debug_validate(cache));
#endif
    }
    ht_ecrd_destroy(cache);
    for (size_t i = 0; i < 64; ++i) assert(!model.resident[i]);
}

static void test_reference_model_across_configurations_and_seeds(void) {
    static const size_t capacities[] = {1, 2, 3, 8, 17, 33};
    static const uint64_t seeds[] = {
        UINT64_C(1), UINT64_C(0x9e3779b97f4a7c15),
        UINT64_C(0xd1b54a32d192ed03), UINT64_C(0xffffffffffffffff),
    };
    for (size_t capacity_index = 0;
         capacity_index < sizeof(capacities) / sizeof(*capacities);
         ++capacity_index) {
        size_t capacity = capacities[capacity_index];
        uint32_t sample = capacity > 3 ? 3U : (uint32_t)capacity;
        for (size_t seed_index = 0;
             seed_index < sizeof(seeds) / sizeof(*seeds); ++seed_index) {
            run_reference_model_case(
                capacity, sample, seed_index % 2 == 0 ? 1 : 257,
                seeds[seed_index], seed_index % 2 == 0
                    ? entry_hash : collision_hash);
        }
    }
}

static void test_deterministic_randomized_state_machine(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache_full(16, 65536, 4, 8,
                                       entry_hash, &context);
    assert(cache);
    uint64_t random = UINT64_C(0xd1b54a32d192ed03);
    uint64_t generation = 1;
    for (uint64_t step = 0; step < 10000; ++step) {
        uint64_t choice = next_random(&random);
        uint64_t key = (choice >> 8) % 32;
        unsigned operation = (unsigned)(choice % 16);
        if (operation == 0) {
            ht_ecrd_clear(cache);
        } else if (operation == 1) {
            generation++;
            assert(ht_ecrd_advance_generation(cache, generation));
        } else if (operation < 4) {
            (void)ht_ecrd_remove(cache, &key, sizeof(key), generation);
        } else {
            ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
            if (!ht_ecrd_get(cache, &key, sizeof(key), generation,
                              &request)) {
                if (operation < 7) {
                    ht_ecrd_abandon(cache, &request);
                } else {
                    test_entry_t entry = {key, step};
                    ht_ecrd_value_t metadata = value(
                        (size_t)((choice >> 16) & 31U),
                        ((choice >> 24) % 1000) + 1);
                    ht_ecrd_put_result_t result = ht_ecrd_put(
                        cache, &request, &entry, sizeof(entry),
                        &metadata, NULL);
                    assert(result == HT_ECRD_PUT_OK ||
                           result == HT_ECRD_PUT_EXISTS ||
                           ht_ecrd_put_result_is_admission_rejection(result));
                }
            }
        }
#ifdef HT_ECRD_DEBUG
        ht_ecrd_telemetry_snapshot_t stats;
        ht_ecrd_telemetry_snapshot(cache, &stats);
        ht_ecrd_debug_resident_t residents[16];
        ht_ecrd_debug_history_t history[8];
        size_t resident_count = 0, history_count = 0;
        assert(ht_ecrd_debug_snapshot(
            cache, residents, 16, &resident_count,
            history, 8, &history_count));
        assert(resident_count == stats.entries);
        assert(history_count == stats.nonresident_history_entries);
        size_t main_count = 0, victim_count = 0, victim_bytes = 0;
        for (size_t i = 0; i < resident_count; ++i) {
            const test_entry_t *entry = residents[i].entry;
            assert(entry && residents[i].hash == entry->key);
            for (size_t j = 0; j < i; ++j)
                assert(((const test_entry_t *)residents[j].entry)->key !=
                       entry->key);
            if (residents[i].tier == HT_ECRD_DEBUG_MAIN) {
                assert(residents[i].tier_position == main_count++);
                assert(!residents[i].victim_renewed);
                assert(!residents[i].rescue_pending);
            } else {
                assert(residents[i].tier == HT_ECRD_DEBUG_VICTIM);
                assert(residents[i].tier_position == victim_count++);
                assert(victim_bytes <= SIZE_MAX - residents[i].external_bytes);
                victim_bytes += residents[i].external_bytes;
            }
        }
        assert(main_count == stats.main_entries);
        assert(victim_count == stats.victim_entries);
        assert(victim_bytes == stats.victim_external_bytes);
        for (size_t i = 0; i < history_count; ++i) {
            assert(history[i].history_position == i);
            assert(history[i].origin != HT_ECRD_HISTORY_NONE);
        }
#else
        ht_ecrd_telemetry_snapshot_t stats;
        ht_ecrd_telemetry_snapshot(cache, &stats);
#endif
        assert(stats.entries <= stats.main_capacity + stats.victim_capacity);
        assert(stats.policy_charged_bytes <= stats.byte_limit);
    }
    ht_ecrd_destroy(cache);
}

typedef struct {
    ht_ecrd_t *cache;
    pthread_mutex_t *mutex;
    uint64_t base;
} thread_args_t;

static void *cache_thread(void *opaque) {
    thread_args_t *args = opaque;
    ht_ecrd_value_t metadata = value(0, 1000);
    for (uint64_t i = 0; i < 1000; i++) {
        test_entry_t entry = {args->base + i % 32, i};
        pthread_mutex_lock(args->mutex);
        ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
        void *found = ht_ecrd_get(args->cache, &entry.key, sizeof(entry.key),
                                   1, &request);
        if (!found) {
            ht_ecrd_put_result_t put = ht_ecrd_put(
                args->cache, &request, &entry, sizeof(entry), &metadata, NULL);
            assert(put == HT_ECRD_PUT_OK || put == HT_ECRD_PUT_EXISTS ||
                   ht_ecrd_put_result_is_admission_rejection(put));
        }
        pthread_mutex_unlock(args->mutex);
    }
    return NULL;
}

static void test_six_worker_external_synchronization(void) {
    test_context_t context = {0};
    ht_ecrd_t *cache = make_cache(64, 65536, entry_hash, &context);
    assert(cache);
    pthread_mutex_t mutex;
    assert(pthread_mutex_init(&mutex, NULL) == 0);
    pthread_t threads[6];
    thread_args_t args[6];
    for (size_t i = 0; i < 6; i++) {
        args[i] = (thread_args_t){cache, &mutex, i * 1000};
        assert(pthread_create(&threads[i], NULL, cache_thread, &args[i]) == 0);
    }
    for (size_t i = 0; i < 6; i++)
        assert(pthread_join(threads[i], NULL) == 0);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.entries <= stats.main_capacity + stats.victim_capacity &&
           stats.policy_charged_bytes <= stats.byte_limit);
    pthread_mutex_destroy(&mutex);
    ht_ecrd_destroy(cache);
}

#ifdef HT_ECRD_ORACLE_ONLY
static uint64_t oracle_parse_integer(const char *value) {
    char *end = NULL;
    unsigned long long parsed = strtoull(value, &end, 0);
    assert(end && end != value && end[0] == '\0');
    return (uint64_t)parsed;
}

static bool oracle_parse_seed(const char *value, const char **end_out,
                              uint64_t *seed_out) {
    char *end = NULL;
    errno = 0;
    unsigned long long parsed = strtoull(value, &end, 0);
    if (value[0] == '-' || errno == ERANGE || end == value || parsed == 0 ||
        (uint64_t)parsed != parsed) {
        fputs("ecrd planner oracle: seed must be a nonzero unsigned integer\n",
              stderr);
        return false;
    }
    *seed_out = (uint64_t)parsed;
    if (end_out)
        *end_out = end;
    else if (*end != '\0') {
        fputs("ecrd planner oracle: seed must be a nonzero unsigned integer\n",
              stderr);
        return false;
    }
    return true;
}

int main(int argc, char **argv) {
    uint64_t seed = UINT64_C(0x6a09e667f3bcc909);
    size_t cases = 512;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--seed") == 0) {
            if (++i >= argc || !oracle_parse_seed(argv[i], NULL, &seed))
                return 2;
        } else if (strcmp(argv[i], "--cases") == 0) {
            assert(++i < argc);
            uint64_t parsed = oracle_parse_integer(argv[i]);
            assert(parsed != 0 && parsed <= 1000000);
            cases = (size_t)parsed;
        } else if (strncmp(argv[i], "--replay=", 9) == 0) {
            const char *value = argv[i] + 9;
            const char *end = NULL;
            if (!oracle_parse_seed(value, &end, &seed))
                return 2;
            if (*end != ':') {
                fputs("ecrd planner oracle: replay must be SEED:TRIAL\n",
                      stderr);
                return 2;
            }
            uint64_t trial = oracle_parse_integer(end + 1);
            assert(trial < 1000000);
            cases = (size_t)trial + 1;
        } else {
            assert(!"unknown planner-oracle argument");
        }
    }
    test_seeded_visible_oracle_differential_sweep(cases, seed);
    test_broad_oracle_differential_sweep(cases, seed);
    puts("ht_ecrd planner oracle passed");
    return 0;
}
#else
int main(void) {
    test_invalid_tokens_and_budget();
    test_put_rejection_result_classification();
    test_request_tokens_are_exactly_once();
#if defined(HT_ECRD_BENCH) && defined(HT_ECRD_DEBUG)
    test_demand_epoch_rebases_current_completions();
    test_commit_history_failure_resets_final_population();
#endif
    test_open_request_cannot_be_overwritten();
    test_clear_invalidates_request_epoch();
    test_planning_configuration_boundaries();
    test_null_equality_uses_full_hash();
    test_equal_hash_identity_contract();
    test_oversized_duplicate_returns_exists();
    test_internal_victim_and_history_sizing();
    test_victim_buffer_retains_payload();
    test_disposal_identity_and_tier_ownership();
    test_main_hole_promotes_victim();
#ifdef HT_ECRD_DEBUG
    test_callbacks_reject_same_cache_reentry();
    test_debug_snapshot_is_complete_and_non_mutating();
    test_admission_snapshot_is_exact_and_non_mutating();
#endif
    test_repeated_victim_hits_rescue_by_reduction_rate();
    test_rescue_uses_slot_value_not_byte_density();
    test_slot_pressure_selects_by_reduction_rate();
    test_main_placement_hysteresis();
    test_weak_candidate_fills_idle_victim_reserve();
    test_victim_target_replaces_lower_value_victim();
#if defined(HT_ECRD_DEBUG) && defined(HT_ECRD_TELEMETRY)
    test_victim_prefix_planner_matches_local_oracle();
    test_two_target_planner_matches_exhaustive_zero_byte_oracle();
    test_two_target_planner_matches_exhaustive_byte_oracle();
    test_visible_and_global_oracles_separate_sampling_regret();
#endif
    test_aggregate_hysteresis();
    test_aggregate_loss_rejects_two_expensive_drops();
    test_byte_pressure_main_placement_uses_rate();
    test_score_extremes_remain_ordered();
    test_rescue_hysteresis();
    test_failed_rescue_retries_after_new_hit();
    test_planned_main_drop_can_shield_valuable_tail();
    test_main_bounded_multi_drop_avoids_unnecessary_oversized_drop();
    test_multiple_oversized_demotions_are_dropped_once();
    test_main_bounded_multi_drop_avoids_victim_byte_drain();
    test_main_demotion_drop_reuses_affected_budget();
    test_rescue_no_fit_is_lossless();
    test_pending_rescues_are_fifo();
    test_victim_grace_and_rescue_are_bounded();
    test_rescue_queue_has_fixed_work_bound();
    test_removed_victim_is_removed_from_rescue_queue();
#ifdef HT_ECRD_DEBUG
    test_removing_middle_rescue_queue_entry_compacts_queue();
#endif
    test_resident_collision_chain_unlinks_all_positions();
    test_victim_drop_transfers_history();
    test_rejection_transfers_history();
    test_abandon_restores_consumed_history();
    test_cold_unretained_misses_create_history();
    test_stale_abandon_preserves_demand_across_generation();
    test_multiple_stale_tokens_preserve_demand_epoch_ownership();
    test_direct_main_drop_has_distinct_history();
    test_nonresident_history_is_fifo_bounded();
    test_history_hash_identity_is_probabilistic();
    test_remove_reinsert_cycles_leave_index_usable();
    test_resident_directory_recycling_preserves_live_mappings();
    test_history_directory_recycling_preserves_fifo_evidence();
    test_history_get_defers_directory_maintenance();
    test_directory_projection_preserves_complete_hash_identity();
    test_transaction_storage_is_clamped_to_cache_size();
    test_transaction_bound_reuses_demotion_for_drop();
    test_progressive_history_admission();
    test_resident_event_mass_saturates_without_overflow();
    test_aggregate_multi_victim_rejection();
    test_aggregate_tie_is_rejected();
    test_external_byte_density_victims();
    test_main_bounded_multi_drop_avoids_mixed_pressure_overdrop();
    test_main_bounded_multi_drop_avoids_mixed_pressure_fallback();
    test_main_bounded_multi_drop_prefers_lower_loss_victim_tail();
    test_mixed_fallback_respects_transaction_bound();
    test_common_decay_releases_old_priority();
    test_delayed_request_token();
    test_out_of_order_history_uses_earliest_observation();
    test_put_merges_history_created_after_miss();
    test_put_exists_consumes_late_history();
    test_too_large_put_preserves_merged_late_history();
    test_unusable_match_is_retired_and_replaced();
    test_usable_callback_paths_for_main_and_victim();
    test_incompatible_match_remains_resident();
    test_benchmark_policy_options();
    test_common_decay_reference_boundaries();
    test_common_decay_delayed_merge_aligns_reference_time();
    test_main_plan_prefers_lower_protection_loss();
    test_debug_plan_preview_is_order_independent();
    test_free_main_admission_skips_candidate_collection();
    test_materialization_faults_are_atomic();
    test_target_planner_internal_errors_are_dominant();
#ifdef HT_ECRD_TELEMETRY
    test_telemetry_snapshot_and_formats();
#endif
    test_absent_duplicate_completion_adds_demand_credit();
    test_put_exists_keeps_first_residency_metadata();
    test_put_exists_credits_victim_without_replacing_it();
    test_rotating_scan_advances_on_rejection();
    test_generation_and_stale_token();
    test_generation_retires_residents_and_keeps_history();
    test_generation_preserves_demand_but_not_cost();
    test_generation_keeps_highest_demand_priors();
    test_repeated_generations_do_not_amplify_sparse_demand();
    test_generation_survivors_ignore_resident_traversal_order();
    test_randomized_generation_survivor_oracle();
    test_benchmark_generation_can_reset_demand();
    test_empty_generation_transition_clears_index_state();
    test_index_reservation_is_stable_under_collisions();
    test_deterministic_admission_churn_has_no_internal_errors();
    test_deterministic_randomized_state_machine();
    test_reference_model_across_configurations_and_seeds();
    test_six_worker_external_synchronization();
    puts("ht_ecrd tests passed");
    return 0;
}
#endif

#else

/* White-box regression tests for internal validation and evidence ownership.
 * Exercise the actual implementation with the repository's real index. */
#include <stdarg.h>
#include <stdio.h>
#include <stdbool.h>
#include "draugr/ht_ecrd.h"
#include "draugr/ht_internal.h"
static bool fail_format;
static bool fail_remove;
static bool regression_remove(ht_bare_t *index, uint64_t hash,
                              uint32_t value) {
    return !fail_remove && ht_bare_remove_val(index, hash, value);
}
static int regression_vsnprintf(char *buffer, size_t capacity,
                                const char *format, va_list arguments) {
    return fail_format ? -1 : vsnprintf(buffer, capacity, format, arguments);
}
#define vsnprintf regression_vsnprintf
#define ht_bare_remove_val regression_remove
#include "../src/ht_ecrd.c"
#undef vsnprintf
#undef ht_bare_remove_val
#include <assert.h>
#include <math.h>

static void snapshot_object_representation(unsigned char *snapshot,
                                           const void *object, size_t size) {
    memcpy(snapshot, object, size);
}

static uint64_t key_hash(const void *key, size_t size, void *ctx) {
    (void)size;
    (void)ctx;
    uint64_t value;
    memcpy(&value, key, sizeof(value));
    return value <= 2 ? 1 : value;
}

static bool key_equal(const void *key, size_t size, const void *entry,
                      size_t entry_size, void *ctx) {
    (void)ctx;
    return size == sizeof(uint64_t) && entry_size == size &&
           memcmp(entry, key, size) == 0;
}

static ht_ecrd_t *make_cache(size_t capacity) {
    ht_ecrd_config_t config = {
        .capacity = capacity, .entry_size = sizeof(uint64_t),
        .max_bytes = 1024 * 1024, .hash_fn = key_hash, .eq_fn = key_equal,
        .demand_exposure_window_requests = 1000000,
    };
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);
    return cache;
}

static void insert_key(ht_ecrd_t *cache, uint64_t key) {
    ht_ecrd_request_t request = {0};
    assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &request));
    ht_ecrd_value_t value = {.estimated_cost_reduction_ns = key * 100};
    assert(ht_ecrd_put(cache, &request, &key, sizeof(key), &value, NULL) ==
           HT_ECRD_PUT_OK);
}

static void test_generation_coalescing(void) {
    for (size_t capacity = 2; capacity <= 4; capacity += 2) {
        ht_ecrd_t *cache = make_cache(capacity);
        insert_key(cache, 1);
        insert_key(cache, 2);
        for (size_t i = 0; i < cache->slot_capacity; ++i)
            if (resident_state(&cache->residents[i]) != ECRD_FREE)
                resident_set_event_mass(&cache->residents[i], 2 * 256);
        /* Individually each resident loses to this prior; jointly they win. */
        assert(history_remember(cache, 3, 3 * 256, cache->demand_window,
                                HT_ECRD_HISTORY_UNRETAINED_MISS));
        assert(ht_ecrd_advance_generation(cache, 2));
        assert(ht_ecrd_debug_validate(cache));
        uint32_t index = lookup_history(cache, 1, NULL);
        assert(index != ECRD_NONE);
        assert(cache->history[index].event_mass == 4 * 256);
        assert(cache->history_size == capacity / 2);
        size_t matches = 0;
        for (uint32_t i = cache->history_head; i != ECRD_NONE;
             i = cache->history[i].next)
            matches += cache->history[i].hash == 1;
        assert(matches == 1);
        uint64_t key = 1;
        ht_ecrd_request_t request = {0};
        assert(!ht_ecrd_get(cache, &key, sizeof(key), 2, &request));
        assert(ht_ecrd_abandon(cache, &request));
        ht_ecrd_telemetry_snapshot_t stats;
        assert(ht_ecrd_telemetry_snapshot(cache, &stats));
        assert(stats.generation_bound && stats.generation == 2);
        assert(stats.history_generation_retire_hits == 1);
        assert(stats.nonresident_history_hits == 1);
        ht_ecrd_clear(cache);
        assert(ht_ecrd_telemetry_snapshot(cache, &stats));
        assert(!stats.generation_bound);
        char json[8192];
        assert(ht_ecrd_telemetry_format(&stats, HT_ECRD_TELEMETRY_JSON,
                                      json, sizeof(json)) < sizeof(json));
        assert(strstr(json, "\"generation_bound\":false"));
        ht_ecrd_destroy(cache);
    }
}

static void test_materialization_prevalidation(void) {
    ht_ecrd_t *cache = make_cache(8);
    insert_key(cache, 1);
    insert_key(cache, 2);
    uint32_t first = cache->main_head;
    uint32_t second = cache->residents[first].next;
    assert(second != ECRD_NONE);
    uint32_t actions[] = {first, UINT32_MAX};
    for (unsigned drops = 0; drops < 2; ++drops) {
        for (unsigned defect = 0; defect < 3; ++defect) {
            actions[1] = defect == 0 ? UINT32_MAX :
                         defect == 1 ? first : second;
            admission_plan_t plan = {
                .target = ECRD_TARGET_MAIN, .net_gain_rate = 1,
                .demotions = drops ? NULL : actions,
                .drops = drops ? actions : NULL,
                .demotion_count = drops ? 0 : 2,
                .drop_count = drops ? 2 : 0,
                .affected_count = defect == 2 ? 1 : 2,
            };
            assert(!materialize_plan(cache, &plan));
            assert(!plan.materialized);
            assert(!cache->planned_bucket_map_active);
            assert(ht_ecrd_debug_validate(cache));
        }
    }
    admission_plan_t overlap = {
        .target = ECRD_TARGET_MAIN, .net_gain_rate = 1,
        .demotions = &first, .drops = &first,
        .demotion_count = 1, .drop_count = 1, .affected_count = 1,
    };
    assert(materialize_plan(cache, &overlap));
    clear_plan_marks(cache, &overlap);
    assert(ht_ecrd_debug_validate(cache));
    overlap.materialized = false;
    overlap.target = ECRD_TARGET_VICTIM;
    assert(!materialize_plan(cache, &overlap));
    assert(ht_ecrd_debug_validate(cache));
    for (unsigned defect = 0; defect < 12; ++defect) {
        admission_plan_t plan = {
            .target = ECRD_TARGET_MAIN, .net_gain_rate = 1,
            .demotions = &first, .demotion_count = 1, .affected_count = 1,
        };
        switch (defect) {
        case 0: plan.target = (ecrd_target_t)2; break;
        case 1: plan.net_gain_rate = 0; break;
        case 2: plan.demotions = NULL; break;
        case 3: plan.drop_count = 1; break;
        case 4:
            plan.demotion_count =
                cache->max_affected_entries_per_admission + 1;
            break;
        case 5:
            plan.drops = &second;
            plan.drop_count =
                cache->max_affected_entries_per_admission + 1;
            break;
        case 6:
            plan.affected_count =
                cache->max_affected_entries_per_admission + 1;
            break;
        case 7: plan.materialized = true; break;
        case 8: cache->planned_bucket_map_active = true; break;
        case 9: resident_set_plan_mark(&cache->residents[first], ECRD_PLAN_DROP); break;
        case 10: plan.demotions = &cache->resident_free_head; break;
        case 11: plan.net_gain_rate = NAN; break;
        }
        assert(!materialize_plan(cache, &plan));
        /* Restore only deliberate corruption; validation must not clear it. */
        if (defect == 8) assert(cache->planned_bucket_map_active);
        if (defect == 9)
            assert(resident_plan_mark(&cache->residents[first]) == ECRD_PLAN_DROP);
        cache->planned_bucket_map_active = false;
        resident_set_plan_mark(&cache->residents[first], 0);
        assert(ht_ecrd_debug_validate(cache));
    }
    ht_ecrd_destroy(cache);
}

static void test_delayed_collision_merge(void) {
    ht_ecrd_t *cache = make_cache(4);
    insert_key(cache, 1);
    insert_key(cache, 2);
    uint32_t first = cache->main_head;
    uint32_t second = cache->residents[first].next;
    cache->demand_window = 16;
    resident_set_event_mass(&cache->residents[first], 1024);
    cache->residents[first].observation_start_window = 0;
    resident_set_event_mass(&cache->residents[second], 512);
    cache->residents[second].observation_start_window = 16;
    assert(history_remember(cache, 1, 256, 0,
                            HT_ECRD_HISTORY_UNRETAINED_MISS));
    assert(ht_ecrd_advance_generation(cache, 2));
    assert(cache->history_size == 1);
    assert(cache->history[cache->history_head].event_mass == 1152);
    assert(cache->history[cache->history_head].observation_start_window == 16);
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
}

static void test_history_identity_validator(void) {
    ht_ecrd_t *cache = make_cache(4);
    assert(history_remember(cache, 1, 256, 0,
                            HT_ECRD_HISTORY_UNRETAINED_MISS));
    assert(history_remember(cache, 3, 256, 0,
                            HT_ECRD_HISTORY_UNRETAINED_MISS));
    assert(ht_ecrd_debug_validate(cache));
    uint32_t first = lookup_history(cache, 1, NULL);
    uint32_t second = lookup_history(cache, 3, NULL);
    /* Construct structurally valid chains with an invalid duplicate identity. */
    assert(history_hash_unlink(cache, second, false));
    cache->history[second].hash = 1;
    history_hash_link(cache, cache->history[first].bucket_id, second);
    assert(!ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
}

static void test_common_history_mass_limit(uint32_t mass) {
    for (unsigned path = 0; path < 7; ++path) {
        ht_ecrd_t *cache = make_cache(4);
        insert_key(cache, 1);
        uint32_t index = cache->main_head;
        resident_set_event_mass(&cache->residents[index], mass);
        if (path == 0) {
            assert(remove_resident_with_history(cache, index,
                HT_ECRD_REMOVE_EVICT, true, HT_ECRD_HISTORY_MAIN_DROP));
        } else if (path == 1) {
            assert(ht_ecrd_advance_generation(cache, 2));
        } else {
            assert(history_remember(cache, 3, path == 2 ? mass : mass - 256,
                                    cache->demand_window,
                                    HT_ECRD_HISTORY_UNRETAINED_MISS));
            if (path == 3)
                assert(history_remember(cache, 3, 256, cache->demand_window,
                                        HT_ECRD_HISTORY_UNRETAINED_MISS));
            if (path == 4) {
                uint64_t key = 3;
                assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, NULL));
            }
            if (path >= 5) {
                uint64_t key = 3;
                ht_ecrd_request_t request = {0};
                assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &request));
                ht_ecrd_value_t value = {
                    .estimated_cost_reduction_ns = path == 5 ? 0 : 100,
                    .external_bytes = path == 5 ? 0 : SIZE_MAX,
                };
                ht_ecrd_put_result_t result = ht_ecrd_put(
                    cache, &request, &key, sizeof(key), &value, NULL);
                assert(result == (path == 5 ? HT_ECRD_PUT_REJECTED_ZERO_VALUE :
                                             HT_ECRD_PUT_TOO_LARGE));
            }
        }
        uint32_t history = lookup_history(cache, path < 2 ? 1 : 3, NULL);
        assert(history != ECRD_NONE);
        assert(cache->history[history].event_mass == mass);
        assert(ht_ecrd_debug_validate(cache));
        ht_ecrd_destroy(cache);
    }
}

static void test_expired_history_remember_does_not_refresh(void) {
    ht_ecrd_t *cache = make_cache(4);
    assert(history_remember(cache, 3, HT_ECRD_DEMAND_EVENT_UNIT, 0,
                            HT_ECRD_HISTORY_VICTIM_DROP));
    assert(history_remember(cache, 4, HT_ECRD_DEMAND_EVENT_UNIT, 0,
                            HT_ECRD_HISTORY_TOO_LARGE));
    uint32_t index = lookup_history(cache, 3, NULL);
    assert(index == cache->history_tail);
    cache->demand_window = 9 * ECRD_COMMON_DECAY_HALF_LIFE_WINDOWS;

    assert(history_remember(cache, 3, HT_ECRD_DEMAND_EVENT_UNIT, 0,
                            HT_ECRD_HISTORY_TOO_LARGE));
    assert(index == cache->history_tail);
    assert(cache->history[index].event_mass == HT_ECRD_DEMAND_EVENT_UNIT);
    assert(cache->history[index].observation_start_window == 0);
    assert(cache->history_origins[index] == HT_ECRD_HISTORY_VICTIM_DROP);
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
}

static void test_expired_history_take_is_not_a_history_hit(void) {
    ht_ecrd_t *cache = make_cache(4);
    uint64_t key = 3;
    assert(history_remember(cache, key, HT_ECRD_DEMAND_EVENT_UNIT, 0,
                            HT_ECRD_HISTORY_VICTIM_DROP));
    cache->demand_window = 9 * ECRD_COMMON_DECAY_HALF_LIFE_WINDOWS;

    ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &request));
    assert(request.demand_event_mass == HT_ECRD_DEMAND_EVENT_UNIT);
    assert(request.history_origin == HT_ECRD_HISTORY_NONE);
    assert(lookup_history(cache, key, NULL) == ECRD_NONE);
    assert(cache->nonresident_history_hits == 0);
    assert(ht_ecrd_abandon(cache, &request));
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
}

static void test_expired_history_request_becomes_fresh_evidence(void) {
    ht_ecrd_t *cache = make_cache(4);
    uint64_t key = 3;
    assert(history_remember(cache, key, HT_ECRD_DEMAND_EVENT_UNIT, 0,
                            HT_ECRD_HISTORY_VICTIM_DROP));
    assert(history_remember(cache, 4, HT_ECRD_DEMAND_EVENT_UNIT, 0,
                            HT_ECRD_HISTORY_TOO_LARGE));
    cache->demand_window = 9 * ECRD_COMMON_DECAY_HALF_LIFE_WINDOWS;

    assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, NULL));
    uint32_t index = lookup_history(cache, key, NULL);
    assert(index != ECRD_NONE && index == cache->history_head);
    assert(cache->history[index].event_mass == HT_ECRD_DEMAND_EVENT_UNIT);
    assert(cache->history[index].observation_start_window ==
           cache->demand_window);
    assert(cache->history_origins[index] == HT_ECRD_HISTORY_UNRETAINED_MISS);
    assert(cache->nonresident_history_hits == 0);
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
}

static void test_saturation_properties(void) {
    ht_ecrd_t *cache = make_cache(4);
    const uint32_t masses[] = {0, 1, 256, 8000000, 60000000,
        ECRD_DEMAND_MASS_MASK - 256, ECRD_DEMAND_MASS_MASK - 100,
        ECRD_DEMAND_MASS_MASK};
    for (size_t i = 0; i < sizeof(masses) / sizeof(*masses); ++i) {
        uint32_t mass = masses[i];
        uint64_t start = 0;
        record_request(&mass, &start, 0, ECRD_DEMAND_MASS_MASK);
        assert(mass >= masses[i] && mass <= ECRD_DEMAND_MASS_MASK);
        for (size_t j = 0; j < sizeof(masses) / sizeof(*masses); ++j) {
            mass = masses[i];
            start = 0;
            merge_evidence(&mass, &start, masses[j], 0, 0,
                           ECRD_DEMAND_MASS_MASK);
            assert(mass >= masses[i] && mass >= masses[j]);
            assert(mass <= ECRD_DEMAND_MASS_MASK && start == 0);
        }
    }
    uint32_t mass = ECRD_DEMAND_MASS_MASK;
    uint64_t start = 0;
    align_common_decay_evidence(&mass, &start, 16);
    assert(mass == ECRD_DEMAND_MASS_MASK / 2);
    uint32_t decayed = mass;
    record_request(&mass, &start, 16, ECRD_DEMAND_MASS_MASK);
    assert(mass == decayed + HT_ECRD_DEMAND_EVENT_UNIT);
    ht_ecrd_destroy(cache);
}

static void test_malformed_request_evidence(void) {
    ht_ecrd_t *cache = make_cache(4);
    uint64_t key = 3;
    ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &request));
    request.demand_event_mass = ECRD_DEMAND_MASS_MASK + 1;
    unsigned char original_request[sizeof(request)];
    snapshot_object_representation(
        original_request, &request, sizeof(original_request));
    ht_ecrd_value_t value = {.estimated_cost_reduction_ns = 100};
    assert(ht_ecrd_put(cache, &request, &key, sizeof(key), &value, NULL) ==
           HT_ECRD_PUT_INVALID);
    assert(!ht_ecrd_abandon(cache, &request));
    assert(memcmp(&request, original_request, sizeof(original_request)) == 0);
    assert(cache->main_size == 0 && cache->history_size == 0);
    assert(ht_ecrd_debug_validate(cache));
    request.demand_event_mass = HT_ECRD_DEMAND_EVENT_UNIT;
    assert(ht_ecrd_abandon(cache, &request));
    ht_ecrd_destroy(cache);
}

#ifdef HT_ECRD_TELEMETRY
static void test_malformed_request_origin(void) {
    ht_ecrd_t *cache = make_cache(4);
    uint64_t key = 3;
    ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &request));
    request.history_origin = UINT32_MAX;
    unsigned char original_request[sizeof(request)];
    unsigned char original_cache[sizeof(*cache)];
    snapshot_object_representation(
        original_request, &request, sizeof(original_request));
    snapshot_object_representation(
        original_cache, cache, sizeof(original_cache));
    ht_ecrd_value_t value = {.estimated_cost_reduction_ns = 100};
    void *stored = &key;
    assert(ht_ecrd_put(cache, &request, &key, sizeof(key), &value, &stored) ==
           HT_ECRD_PUT_INVALID);
    assert(stored == NULL);
    assert(!ht_ecrd_abandon(cache, &request));
    assert(memcmp(&request, original_request, sizeof(original_request)) == 0);
    assert(memcmp(cache, original_cache, sizeof(original_cache)) == 0);
    assert(request_is_open(&request));
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
}
#endif

static void test_request_shape_and_staleness(void) {
    /* Cover current, generation-stale, clear-stale, and rebound ownership.
     * Use genuine tokens with nonzero observation windows to cover clock
     * reset ordering. */
    for (unsigned stale = 0; stale < 4; ++stale) {
        for (unsigned malformed = 0; malformed < 7; ++malformed) {
            for (unsigned abandon = 0; abandon < 2; ++abandon) {
                ht_ecrd_t *cache = make_cache(4);
                cache->demand_exposure_window_requests = 1;
                uint64_t resident_key = 3, key = 9;
                insert_key(cache, resident_key);
                for (unsigned i = 0; i < 32; ++i)
                    assert(ht_ecrd_get(cache, &resident_key,
                                      sizeof(resident_key), 1, NULL));
                ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
                assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &request));
                assert(request.demand_observation_start_window > 0);
                if (stale == 1) assert(ht_ecrd_advance_generation(cache, 2));
                if (stale >= 2) {
                    ht_ecrd_clear(cache);
                    assert(request.demand_observation_start_window >
                           cache->demand_window);
                    assert(request.request_sequence > cache->request_clock);
                    if (stale == 3)
                        assert(!ht_ecrd_get(cache, &resident_key,
                                           sizeof(resident_key), 1, NULL));
                }
                switch (malformed) {
                case 0: request.request_epoch = 0; break;
                case 1: request.demand_epoch = 0; break;
                case 2: request.request_sequence = 0; break;
                case 3: request.demand_event_mass = 0; break;
                case 4: request.demand_event_mass = ECRD_DEMAND_MASS_MASK + 1;
                        break;
                case 5:
                    /* The start-window upper bound applies only to same-epoch
                     * evidence. */
                    request.demand_epoch = cache->demand_epoch;
                    request.demand_observation_start_window =
                        cache->demand_window + 1;
                    break;
                case 6: break; /* Well-formed control. */
                }
                unsigned char original_request[sizeof(request)];
                unsigned char original_cache[sizeof(*cache)];
                snapshot_object_representation(
                    original_request, &request, sizeof(original_request));
                snapshot_object_representation(
                    original_cache, cache, sizeof(original_cache));
                ecrd_resident_t residents[5];
                ecrd_history_t history[2];
                assert(cache->slot_capacity <= 5 && cache->history_capacity <= 2);
                memcpy(residents, cache->residents,
                       cache->slot_capacity * sizeof(*residents));
                memcpy(history, cache->history,
                       cache->history_capacity * sizeof(*history));
                ht_ecrd_value_t value = {.estimated_cost_reduction_ns = 100};
                void *stored = &key;
                if (abandon) {
                    assert(ht_ecrd_abandon(cache, &request) == (malformed == 6));
                } else {
                    ht_ecrd_put_result_t result = ht_ecrd_put(
                        cache, &request, &key, sizeof(key), &value, &stored);
                    assert(result == (malformed != 6 ? HT_ECRD_PUT_INVALID :
                        stale == 3 ? HT_ECRD_PUT_STALE_REQUEST :
                        stale != 0 ? HT_ECRD_PUT_STALE_GENERATION :
                                     HT_ECRD_PUT_OK));
                    if (malformed != 6 || stale != 0) assert(stored == NULL);
                }
                if (malformed != 6) {
                    assert(memcmp(&request, original_request,
                                  sizeof(original_request)) == 0);
                    assert(request_is_open(&request));
                    assert(memcmp(cache, original_cache,
                                  sizeof(original_cache)) == 0);
                    assert(memcmp(residents, cache->residents,
                        cache->slot_capacity * sizeof(*residents)) == 0);
                    assert(memcmp(history, cache->history,
                        cache->history_capacity * sizeof(*history)) == 0);
                } else {
                    assert(request.kind == HT_ECRD_REQUEST_CONSUMED);
                }
                assert(ht_ecrd_debug_validate(cache));
                ht_ecrd_destroy(cache);
            }
        }
    }
}

static void test_format_termination(void) {
    ht_ecrd_t *cache = make_cache(4);
    ht_ecrd_telemetry_snapshot_t snapshot;
    assert(ht_ecrd_telemetry_snapshot(cache, &snapshot));
    char buffer[256];
    for (unsigned failed = 0; failed < 2; ++failed) {
        fail_format = failed != 0;
        for (size_t capacity = 1; capacity <= sizeof(buffer); ++capacity) {
            memset(buffer, 'x', sizeof(buffer));
            size_t result = ht_ecrd_telemetry_format(&snapshot,
                HT_ECRD_TELEMETRY_JSON, buffer, capacity);
            assert((result == SIZE_MAX) == fail_format);
            assert(buffer[capacity - 1] == '\0');
        }
    }
    fail_format = false;
    ht_ecrd_destroy(cache);
}

static void test_capacity_sentinel_boundary(void) {
    assert((uint64_t)HT_ECRD_MAX_CAPACITY + 1 < ECRD_NONE);
    ht_ecrd_config_t config = {.capacity = (size_t)HT_ECRD_MAX_CAPACITY + 1,
        .entry_size = sizeof(uint64_t), .max_bytes = SIZE_MAX,
        .hash_fn = key_hash};
    assert(!ht_ecrd_create(&config));
    /* Layout arithmetic, not a multi-billion-entry allocation. With history
     * disabled the maximal resident envelope has a representable staging slot. */
    if (sizeof(size_t) >= 8) {
        ecrd_layout_t layout;
        assert(layout_for(HT_ECRD_MAX_CAPACITY, 0, 0, sizeof(uint64_t),
                          8, 64, &layout));
        assert(!layout_for((size_t)HT_ECRD_MAX_CAPACITY + 1,
                           0, 0, sizeof(uint64_t), 8, 64, &layout));
    }
}

static unsigned reset_callbacks;
static void expect_reset_reason(void *entry, size_t size,
                                ht_ecrd_remove_reason_t reason, void *ctx) {
    (void)entry;
    (void)size;
    (void)ctx;
    assert(reason == HT_ECRD_REMOVE_INTERNAL_RESET);
    reset_callbacks++;
}

static void test_retirement_recovery_reporting(void) {
    for (unsigned victim = 0; victim < 2; ++victim) {
        ht_ecrd_t *cache = make_cache(64);
        insert_key(cache, 1);
        cache->dispose_fn = expect_reset_reason;
        reset_callbacks = 0;
        if (victim) demote_to_victim(cache, cache->main_head);
        assert(!directory_is_dense(cache->index));
        fail_remove = true;
        retire_residents(cache, HT_ECRD_REMOVE_GENERATION);
        fail_remove = false;
        assert(reset_callbacks == 1);
        assert(cache->internal_errors == 1);
        assert(cache->main_size == 0 && cache->victim_size == 0);
        assert(ht_ecrd_debug_validate(cache));
        ht_ecrd_destroy(cache);
    }
}

static void test_directory_reservation_uses_reachable_aux_storage(void) {
    ht_ecrd_t *cache = make_cache(256);
    size_t overflow_bytes = HT_OVERFLOW_STASH_CAP *
        (sizeof(uint64_t) + sizeof(uint32_t));

    /* E-CRD never emits bare sentinel hashes, so its fixed charge covers the
     * permanently allocated spill reserve plus only the bounded-probe
     * contingency for each of its two indexes. */
    assert(cache->fixed_reserved_bytes >= policy_retained_bytes(cache));
    assert(cache->fixed_reserved_bytes - policy_retained_bytes(cache) ==
           2 * overflow_bytes);
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
}

static void test_queued_rescue_scan_limit(void) {
    ht_ecrd_config_t config = {
        .capacity = 8, .entry_size = sizeof(uint64_t),
        .max_bytes = 1048576, .hash_fn = key_hash, .eq_fn = key_equal,
        .eviction_sample_steps = UINT32_MAX,
        .eviction_sample_scores = 1, .max_selection_batches = 1,
    };
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);
    config.max_bytes = cache->fixed_reserved_bytes + 800;
    ht_ecrd_destroy(cache);
    cache = ht_ecrd_create(&config);
    assert(cache && cache->victim_external_byte_target == 100);
    for (uint64_t key = 1; key <= 8; ++key) {
        ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
        ht_ecrd_value_t value = {
            .external_bytes = key == 8 ? 1 : 101,
            .estimated_cost_reduction_ns = key == 8 ? 1 : 1000,
        };
        assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &request));
        assert(ht_ecrd_put(cache, &request, &key, sizeof(key), &value, NULL) ==
               HT_ECRD_PUT_OK);
    }
    uint64_t key = 8;
    assert(ht_ecrd_get(cache, &key, sizeof(key), 1, NULL));
    assert(ht_ecrd_get(cache, &key, sizeof(key), 1, NULL));
    assert(cache->rescue_queue_count == 1);
    key = 9;
    ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &request));
    ht_ecrd_value_t zero = {0};
    uint64_t before = cache->selection_steps;
    assert(ht_ecrd_put(cache, &request, &key, sizeof(key), &zero, NULL) ==
           HT_ECRD_PUT_REJECTED_ZERO_VALUE);
    assert(cache->selection_steps - before == 7);
    assert(cache->rescue_attempts == 1 && cache->rescue_no_fit == 1);
    assert(cache->victim_rescue_misses == 1 && cache->rescue_queue_count == 0);
    assert(cache->main_size == 7 && cache->victim_size == 1);
    assert(cache->internal_errors == 0 && ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
}

static void test_rescue_scan_limits(void) {
    const uint32_t steps[] = {1, 16, 1000, UINT32_MAX};
    const size_t capacities[] = {8, 128};
    for (size_t c = 0; c < sizeof(capacities) / sizeof(capacities[0]); ++c) {
        for (size_t s = 0; s < sizeof(steps) / sizeof(steps[0]); ++s) {
            ht_ecrd_config_t config = {
                .capacity = capacities[c], .entry_size = sizeof(uint64_t),
                .max_bytes = 1048576, .hash_fn = key_hash, .eq_fn = key_equal,
                .eviction_sample_steps = steps[s],
                .eviction_sample_scores = 1, .max_selection_batches = 1,
            };
            ht_ecrd_t *cache = ht_ecrd_create(&config);
            assert(cache && cache->selection_capacity == 1);
            for (uint64_t key = 1; key <= cache->main_capacity; ++key)
                insert_key(cache, key);
            for (uint32_t i = cache->main_head; i != ECRD_NONE;
                 i = cache->residents[i].next)
                cache->residents[i].external_bytes = 1;
            cache->live_external_bytes = cache->main_size;
            uint64_t before = cache->selection_steps;
            uint32_t hand = cache->main_hand;
            size_t expected = cache->main_size;
            if (expected > steps[s]) expected = steps[s];
            if (expected > HT_ECRD_MAX_SELECTION_CANDIDATES)
                expected = HT_ECRD_MAX_SELECTION_CANDIDATES;
            for (size_t i = 0; i < expected; ++i)
                hand = cache->residents[hand].prev != ECRD_NONE
                    ? cache->residents[hand].prev : cache->main_tail;
            assert(select_main_for_rescue(cache, 0).index == ECRD_NONE);
            assert(cache->selection_steps - before == expected);
            assert(cache->main_hand == hand);
            /* An eligible entry still ends this one-score search immediately. */
            before = cache->selection_steps;
            hand = cache->main_hand;
            assert(select_main_for_rescue(cache, 1).index == hand);
            assert(cache->selection_steps - before == 1);
            assert(ht_ecrd_debug_validate(cache));
            ht_ecrd_destroy(cache);
        }
    }
}

int main(void) {
    test_directory_reservation_uses_reachable_aux_storage();
    test_rescue_scan_limits();
    test_queued_rescue_scan_limit();
    test_retirement_recovery_reporting();
    test_format_termination();
    test_capacity_sentinel_boundary();
    test_saturation_properties();
    test_malformed_request_evidence();
#ifdef HT_ECRD_TELEMETRY
    test_malformed_request_origin();
#endif
    test_request_shape_and_staleness();
    test_generation_coalescing();
    test_delayed_collision_merge();
    test_history_identity_validator();
    test_materialization_prevalidation();
    test_common_history_mass_limit(UINT32_C(20000000));
    test_common_history_mass_limit(ECRD_DEMAND_MASS_MASK - 256);
    test_common_history_mass_limit(ECRD_DEMAND_MASS_MASK);
    test_expired_history_remember_does_not_refresh();
    test_expired_history_take_is_not_a_history_hit();
    test_expired_history_request_becomes_fresh_evidence();
    return 0;
}

#endif
