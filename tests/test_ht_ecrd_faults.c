#include "draugr/ht_ecrd.h"
#ifdef HT_ECRD_BENCH
#include "../src/ht_ecrd_bench.h"
#endif
#include "property_utils.h"
#include "ecrd_directory_pressure_fixture.h"

#include <assert.h>
#include <stdint.h>
#include <string.h>

bool __real_ht_bare_insert(ht_bare_t *table, uint64_t hash, uint32_t value);
bool __real_ht_bare_remove_val(ht_bare_t *table, uint64_t hash,
                               uint32_t value);

static bool fail_next_insert_after_mutation;
static unsigned mutating_insert_failures_remaining;
static unsigned insert_calls_until_mutating_failure;
static unsigned remove_calls_until_failure;
static bool simulated_displacement;
static size_t remove_call_count;
static size_t reset_disposals;

static uint64_t ecrd_identity_hash(const void *key, size_t key_len,
                                   void *context);
static void count_disposal(void *entry, size_t entry_size,
                           ht_ecrd_remove_reason_t reason, void *context);
static ht_ecrd_put_result_t put_u64(ht_ecrd_t *cache, uint64_t key,
                                    uint64_t cost);

static ht_ecrd_hit_status_t always_stale(
    const void *entry, size_t entry_size, void *context) {
    (void)entry;
    (void)context;
    assert(entry_size == sizeof(uint64_t));
    return HT_ECRD_HIT_STALE_RETIRE;
}

static void test_planning_limits_reject_before_allocation(void) {
    alloc_mock_reset();
    alloc_mock_begin_accounting();
    size_t disposals = 0;
    ht_ecrd_config_t config = {
        .capacity = 512,
        .entry_size = sizeof(uint64_t),
        .max_bytes = 8U * 1024U * 1024U,
        .hash_fn = ecrd_identity_hash,
        .dispose_fn = count_disposal,
        .user_ctx = &disposals,
        .eviction_sample_steps = 65,
        .eviction_sample_scores = 65,
        .max_selection_batches = 1,
    };
    assert(ht_ecrd_create(&config) == NULL);
    config.eviction_sample_steps = 64;
    config.max_affected_entries_per_admission = 65;
    assert(ht_ecrd_create(&config) == NULL);
    config.max_affected_entries_per_admission = 8;
    config.capacity = (size_t)HT_ECRD_MAX_CAPACITY + 1;
    assert(ht_ecrd_create(&config) == NULL);
    assert(alloc_mock_get_count() == 0);
    assert(alloc_mock_get_live_bytes() == 0);
    assert(disposals == 0);
    alloc_mock_end_accounting();
    alloc_mock_reset();
}

static void assert_accounting_matches_allocations(
    ht_ecrd_t *cache, size_t entries, size_t external_bytes) {
    int allocations = alloc_mock_get_count();
    ht_ecrd_telemetry_snapshot_t before, after;
    assert(ht_ecrd_telemetry_snapshot(cache, &before));
    ht_ecrd_accounting_t accounting;
    assert(ht_ecrd_accounting(cache, &accounting));
    assert(allocations == alloc_mock_get_count());
    assert(accounting.entries == entries);
    assert(accounting.external_resident_bytes == external_bytes);
    assert(accounting.internal_retained_bytes == alloc_mock_get_live_bytes());
    assert(accounting.total_accounted_retained_bytes ==
           alloc_mock_get_live_bytes() + external_bytes);
    assert(accounting.policy_charged_bytes == before.policy_charged_bytes);
    assert(accounting.total_accounted_retained_bytes ==
           before.total_accounted_retained_bytes);
    assert(accounting.total_accounted_retained_bytes ==
           before.policy_retained_bytes + before.telemetry_overhead_bytes);
    assert(ht_ecrd_telemetry_snapshot(cache, &after));
    assert(memcmp(&before, &after, sizeof(before)) == 0);
    assert(ht_ecrd_debug_validate(cache));
}

static void test_accounting_external_lifecycle(void) {
    alloc_mock_reset();
    alloc_mock_begin_accounting();
    ht_ecrd_config_t config = {
        .capacity = 1, .entry_size = sizeof(uint64_t), .max_bytes = 65536,
        .hash_fn = ecrd_identity_hash,
    };
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);
    assert_accounting_matches_allocations(cache, 0, 0);
    uint64_t key = 1;
    ht_ecrd_request_t first = HT_ECRD_REQUEST_INIT;
    ht_ecrd_request_t duplicate = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &first));
    assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &duplicate));
    unsigned char saved[sizeof(first)];
    memcpy(saved, &first, sizeof(saved));
    assert_accounting_matches_allocations(cache, 0, 0);
    assert(memcmp(saved, &first, sizeof(saved)) == 0);
    ht_ecrd_value_t value = {.external_bytes = 17,
        .estimated_cost_reduction_ns = 1};
    assert(ht_ecrd_put(cache, &first, &key, sizeof(key), &value, NULL) ==
           HT_ECRD_PUT_OK);
    assert_accounting_matches_allocations(cache, 1, 17);
    value.external_bytes = 999;
    assert(ht_ecrd_put(cache, &duplicate, &key, sizeof(key), &value, NULL) ==
           HT_ECRD_PUT_EXISTS);
    assert_accounting_matches_allocations(cache, 1, 17);
    key = 2;
    ht_ecrd_request_init(&first);
    assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &first));
    value.external_bytes = 31;
    value.estimated_cost_reduction_ns = UINT64_MAX;
    assert(ht_ecrd_put(cache, &first, &key, sizeof(key), &value, NULL) ==
           HT_ECRD_PUT_OK);
    assert_accounting_matches_allocations(cache, 1, 31); /* Eviction. */
    assert(ht_ecrd_remove(cache, &key, sizeof(key), 1));
    assert_accounting_matches_allocations(cache, 0, 0);
    assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &first));
    assert(ht_ecrd_put(cache, &first, &key, sizeof(key), &value, NULL) ==
           HT_ECRD_PUT_OK);
    assert(ht_ecrd_advance_generation(cache, 2));
    assert_accounting_matches_allocations(cache, 0, 0);
    assert(!ht_ecrd_get(cache, &key, sizeof(key), 2, &first));
    assert(ht_ecrd_put(cache, &first, &key, sizeof(key), &value, NULL) ==
           HT_ECRD_PUT_OK);
    ht_ecrd_clear(cache);
    assert_accounting_matches_allocations(cache, 0, 0);
    assert(!ht_ecrd_get(cache, &key, sizeof(key), 2, &first));
    assert(ht_ecrd_put(cache, &first, &key, sizeof(key), &value, NULL) ==
           HT_ECRD_PUT_OK);
    assert_accounting_matches_allocations(cache, 1, 31);
    ht_ecrd_destroy(cache);
    assert(alloc_mock_get_live_allocations() == 0);
    assert(alloc_mock_get_live_bytes() == 0);
    alloc_mock_end_accounting();
    alloc_mock_reset();
}

static void test_retained_memory_accounting_under_churn(void) {
    ecrd_directory_pressure_begin();
    alloc_mock_reset();
    alloc_mock_begin_accounting();
    ht_ecrd_config_t config = {
        .capacity = 512,
        .entry_size = sizeof(uint64_t),
        .max_bytes = 8U * 1024U * 1024U,
        .hash_fn = ecrd_identity_hash,
    };
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);

    assert_accounting_matches_allocations(cache, 0, 0);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.total_accounted_retained_bytes ==
           alloc_mock_get_live_bytes());
    assert(stats.policy_retained_bytes <= stats.policy_charged_bytes);
    assert(stats.total_accounted_retained_bytes ==
           stats.policy_retained_bytes + stats.telemetry_overhead_bytes);

    uint64_t keys[512];
    for (uint64_t key = 0; key < 512; ++key) {
        keys[key] = key;
        assert(put_u64(cache, key, key + 1) == HT_ECRD_PUT_OK);
    }
    for (uint64_t step = 0; step < 4096; ++step) {
        size_t slot = (size_t)(step % 512);
        assert(ht_ecrd_remove(cache, &keys[slot], sizeof(keys[slot]), 1));
        keys[slot] = 512 + step;
        assert(put_u64(cache, keys[slot], step + 1) == HT_ECRD_PUT_OK);
        if ((step & 63U) == 0) {
            assert_accounting_matches_allocations(cache, 512, 0);
            ht_ecrd_telemetry_snapshot(cache, &stats);
            assert(stats.total_accounted_retained_bytes ==
                   alloc_mock_get_live_bytes());
            assert(stats.policy_retained_bytes <= stats.policy_charged_bytes);
            assert(stats.total_accounted_retained_bytes ==
                   stats.policy_retained_bytes +
                       stats.telemetry_overhead_bytes);
            assert(ht_ecrd_debug_validate(cache));
        }
    }
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.total_accounted_retained_bytes ==
           alloc_mock_get_live_bytes());
    assert(stats.policy_retained_bytes <= stats.policy_charged_bytes);
    assert(stats.total_accounted_retained_bytes ==
           stats.policy_retained_bytes + stats.telemetry_overhead_bytes);
    assert(stats.resident_directory_maintenance_runs != 0);
    ecrd_directory_pressure_end();
    /* Compaction may temporarily hold old and new index storage together;
     * that overlap is measured, but the public bound is intentionally on
     * retained bytes after the maintenance transaction. */
    assert(alloc_mock_get_peak_bytes() > alloc_mock_get_live_bytes());
    ht_ecrd_destroy(cache);
    assert(alloc_mock_get_live_allocations() == 0);
    assert(alloc_mock_get_live_bytes() == 0);
    alloc_mock_end_accounting();
    alloc_mock_reset();
    PASS("E-CRD retained memory accounting matches live allocations");
}

bool __wrap_ht_bare_remove_val(ht_bare_t *table, uint64_t hash,
                               uint32_t value) {
    remove_call_count++;
    if (remove_calls_until_failure != 0 &&
        --remove_calls_until_failure == 0) {
        return false;
    }
    return ecrd_directory_pressure_after_remove(
        table, __real_ht_bare_remove_val(table, hash, value));
}

static void test_adaptive_retirement_and_destroy_directory_work(void) {
    alloc_mock_reset();
    size_t disposals = 0;
    ht_ecrd_config_t config = {
        .capacity = 8,
        .entry_size = sizeof(uint64_t),
        .max_bytes = 1024 * 1024,
        .hash_fn = ecrd_identity_hash,
        .dispose_fn = count_disposal,
        .user_ctx = &disposals,
    };
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);
    for (uint64_t key = 1; key <= 8; ++key)
        assert(put_u64(cache, key, key * 100) == HT_ECRD_PUT_OK);

    size_t before = remove_call_count;
    ht_ecrd_clear(cache);
    assert(remove_call_count == before);
    assert(disposals == 8);

    assert(put_u64(cache, 20, 1) == HT_ECRD_PUT_OK);
    before = remove_call_count;
    ht_ecrd_clear(cache);
    assert(remove_call_count == before + 1);
    assert(disposals == 9);

    for (uint64_t key = 30; key < 38; ++key)
        assert(put_u64(cache, key, key * 100) == HT_ECRD_PUT_OK);
    before = remove_call_count;
    assert(ht_ecrd_advance_generation(cache, 2));
    /* Generation retirement transfers resident demand to history before
     * payload teardown. Dense resident retirement itself still clears its
     * directory without per-entry removals; history replacement may remove
     * bounded metadata records while preserving demand. */
    assert(remove_call_count >= before);
    assert(remove_call_count <= before + 8);
    assert(disposals == 17);

    ht_ecrd_clear(cache);
    assert(put_u64(cache, 40, 1) == HT_ECRD_PUT_OK);
    before = remove_call_count;
    assert(ht_ecrd_advance_generation(cache, 2));
    assert(remove_call_count >= before + 1);
    assert(remove_call_count <= before + 2);
    assert(disposals == 18);

    ht_ecrd_clear(cache);
    for (uint64_t key = 50; key < 54; ++key)
        assert(put_u64(cache, key, 1) == HT_ECRD_PUT_OK);
    before = remove_call_count;
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
    assert(remove_call_count == before);
    assert(disposals == 22);
    alloc_mock_reset();
    PASS("E-CRD bounds generation carryover and retirement directory work");
}

static void test_directory_maintenance_oom_is_non_destructive(void) {
    ecrd_directory_pressure_begin();
    alloc_mock_reset();
    ht_ecrd_config_t config = {
        .capacity = 16,
        .entry_size = sizeof(uint64_t),
        .max_bytes = 1024 * 1024,
        .hash_fn = ecrd_identity_hash,
    };
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);
    uint64_t keys[16];
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    size_t live = stats.main_capacity;
    for (uint64_t key = 0; key < live; ++key) {
        keys[key] = key;
        assert(put_u64(cache, key, 1) == HT_ECRD_PUT_OK);
    }

    alloc_mock_set_max_alloc_size(1);
    for (uint64_t cycle = 0; cycle < 256; ++cycle) {
        size_t slot = (size_t)(cycle % live);
        uint64_t retired = keys[slot];
        assert(ht_ecrd_remove(cache, &retired, sizeof(retired), 1));
        keys[slot] = 1000 + cycle;
        assert(put_u64(cache, keys[slot], 1) == HT_ECRD_PUT_OK);
    }
    assert(alloc_mock_get_fail_count() > 0);
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.resident_directory_maintenance_runs == 0);

    /* Failed maintenance is rate limited by the existing removal interval,
     * rather than retried by every following operation. Once allocation is
     * available again, a later interval records a successful rebuild. */
    alloc_mock_set_max_alloc_size(SIZE_MAX);
    for (uint64_t cycle = 0; cycle < 256; ++cycle) {
        size_t slot = (size_t)(cycle % live);
        uint64_t retired = keys[slot];
        assert(ht_ecrd_remove(cache, &retired, sizeof(retired), 1));
        keys[slot] = 2000 + cycle;
        assert(put_u64(cache, keys[slot], 1) == HT_ECRD_PUT_OK);
    }
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.resident_directory_maintenance_runs != 0);
    ecrd_directory_pressure_end();
    for (size_t i = 0; i < live; ++i)
        assert(ht_ecrd_get(cache, &keys[i], sizeof(keys[i]), 1, NULL));
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
    alloc_mock_reset();
    PASS("E-CRD tolerates directory maintenance allocation failure");
}

static void test_history_get_never_services_maintenance(void) {
    alloc_mock_reset();
    ht_ecrd_config_t config = {
        .capacity = 16,
        .entry_size = sizeof(uint64_t),
        .max_bytes = 1024 * 1024,
        .hash_fn = ecrd_identity_hash,
    };
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);
    const ht_ecrd_value_t too_large = {
        .external_bytes = SIZE_MAX,
        .estimated_cost_reduction_ns = 1,
    };
    for (uint64_t key = 1; key <= 8; ++key) {
        ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
        assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &request));
        assert(ht_ecrd_put(cache, &request, &key, sizeof(key), &too_large,
                           NULL) == HT_ECRD_PUT_TOO_LARGE);
    }

    alloc_mock_set_max_alloc_size(1);
    ht_ecrd_request_t requests[8] = {HT_ECRD_REQUEST_INIT};
    ecrd_directory_pressure_begin();
    for (uint64_t key = 1; key <= 8; ++key) {
        ht_ecrd_request_t *request = &requests[key - 1];
        assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, request));
        assert(request->history_origin ==
               HT_ECRD_HISTORY_TOO_LARGE);
    }
    assert(alloc_mock_get_fail_count() == 0);
    ecrd_directory_pressure_end();
    for (size_t i = 0; i < 8; ++i)
        assert(ht_ecrd_abandon(cache, &requests[i]));
    /* The pending directory is empty when abandon services maintenance, so
     * its fixed-capacity reset is allocation-free. */
    assert(alloc_mock_get_fail_count() == 0);

    uint64_t key = 8;
    ht_ecrd_request_t restored = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &restored));
    assert(restored.history_origin ==
           HT_ECRD_HISTORY_TOO_LARGE);
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
    alloc_mock_reset();
    PASS("E-CRD defers history maintenance allocation off get");
}

bool __wrap_ht_bare_insert(ht_bare_t *table, uint64_t hash, uint32_t value) {
    bool inserted = __real_ht_bare_insert(table, hash, value);
    bool inject = fail_next_insert_after_mutation;
    if (mutating_insert_failures_remaining != 0) {
        mutating_insert_failures_remaining--;
        inject = true;
    }
    if (insert_calls_until_mutating_failure != 0)
        inject = --insert_calls_until_mutating_failure == 0;
    if (!inserted || !inject) return inserted;

    fail_next_insert_after_mutation = false;
    ht_iter_t iterator = ht_bare_iter_begin(table);
    uint64_t displaced_hash;
    uint32_t displaced_value;
    while (ht_bare_iter_next(table, &iterator, &displaced_hash,
                             &displaced_value)) {
        if (displaced_value == value) continue;
        assert(ht_bare_remove_val(table, displaced_hash, displaced_value));
        simulated_displacement = true;
        return false;
    }
    /* An insertion into an empty rebuilt directory is itself a mutation even
     * when there is no older mapping to displace. Returning failure leaves the
     * just-inserted mapping behind and exercises the same recovery contract. */
    simulated_displacement = true;
    return false;
}

static void test_failed_removal_rebuild_resets_residents(void) {
    alloc_mock_reset();
    reset_disposals = 0;
    size_t disposals = 0;
    ht_ecrd_config_t config = {
        .capacity = 4,
        .entry_size = sizeof(uint64_t),
        .max_bytes = 1024 * 1024,
        .hash_fn = ecrd_identity_hash,
        .dispose_fn = count_disposal,
        .user_ctx = &disposals,
    };
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);
    for (uint64_t key = 1; key <= 3; ++key)
        assert(put_u64(cache, key, key) == HT_ECRD_PUT_OK);

    uint64_t historical_key = 88;
    ht_ecrd_request_t historical = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &historical_key, sizeof(historical_key), 1,
                        &historical));
    assert(ht_ecrd_abandon(cache, &historical));

    uint64_t pending_key = 99;
    ht_ecrd_request_t pending = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &pending_key, sizeof(pending_key), 1,
                        &pending));

    remove_calls_until_failure = 1;
    insert_calls_until_mutating_failure = 2;
    simulated_displacement = false;
    uint64_t removed_key = 1;
    assert(!ht_ecrd_remove(cache, &removed_key, sizeof(removed_key), 1));
    assert(remove_calls_until_failure == 0);
    assert(insert_calls_until_mutating_failure == 0);
    assert(simulated_displacement);
    assert(disposals == 3);
    assert(reset_disposals == 3);

    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.entries == 0);
    assert(stats.main_entries == 0);
    assert(stats.victim_entries == 0);
    assert(stats.victim_external_bytes == 0);
    assert(stats.nonresident_history_entries == 0);
    assert(stats.policy_charged_bytes <= stats.byte_limit);
    assert(stats.internal_errors == 1);

    const ht_ecrd_value_t metadata = {
        .external_bytes = 0,
        .estimated_cost_reduction_ns = 1,
    };
    assert(ht_ecrd_put(cache, &pending, &pending_key, sizeof(pending_key),
                       &metadata, NULL) == HT_ECRD_PUT_STALE_REQUEST);
    assert(pending.kind == HT_ECRD_REQUEST_CONSUMED);
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.nonresident_history_entries == 0);
    assert(put_u64(cache, 100, 1) == HT_ECRD_PUT_OK);

    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
    assert(disposals == 4);
    alloc_mock_reset();
    PASS("E-CRD resets residents after removal and rebuild both fail");
}

static void test_stale_retirement_failure_rebases_request_evidence(void) {
    alloc_mock_reset();
    size_t disposals = 0;
    ht_ecrd_config_t config = {
        .capacity = 4,
        .entry_size = sizeof(uint64_t),
        .max_bytes = 1024 * 1024,
        .demand_exposure_window_requests = 1000,
        .hash_fn = ecrd_identity_hash,
        .dispose_fn = count_disposal,
        .user_ctx = &disposals,
    };
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);
    uint64_t key = 1;
    assert(put_u64(cache, key, 100) == HT_ECRD_PUT_OK);
    for (unsigned i = 0; i < 3; ++i)
        assert(ht_ecrd_get(cache, &key, sizeof(key), 1, NULL));

    ht_ecrd_telemetry_snapshot_t before, after;
    assert(ht_ecrd_telemetry_snapshot(cache, &before));
    remove_calls_until_failure = 1;
    insert_calls_until_mutating_failure = 1;
    simulated_displacement = false;
    ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get_if(cache, &key, sizeof(key), 1,
                           always_stale, NULL, &request));
    assert(remove_calls_until_failure == 0);
    assert(insert_calls_until_mutating_failure == 0);
    assert(simulated_displacement);
    assert(request.kind == HT_ECRD_REQUEST_OPEN_STALE);
    assert(request.demand_event_mass == HT_ECRD_DEMAND_EVENT_UNIT);
    assert(request.demand_observation_start_window == 0);
    assert(ht_ecrd_telemetry_snapshot(cache, &after));
    assert(after.entries == 0);
    assert(after.nonresident_history_entries == 0);
    assert(after.internal_errors == before.internal_errors + 1);
    assert(disposals == 1);
    assert(ht_ecrd_abandon(cache, &request));
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
    alloc_mock_reset();
    PASS("E-CRD rebases stale request evidence after retirement reset");
}

static void test_stale_retirement_failure_rebases_requestless_history(void) {
    alloc_mock_reset();
    ht_ecrd_config_t config = {
        .capacity = 4,
        .entry_size = sizeof(uint64_t),
        .max_bytes = 1024 * 1024,
        .demand_exposure_window_requests = 1000,
        .hash_fn = ecrd_identity_hash,
    };
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);
    uint64_t key = 1;
    assert(put_u64(cache, key, 100) == HT_ECRD_PUT_OK);
    for (unsigned i = 0; i < 3; ++i)
        assert(ht_ecrd_get(cache, &key, sizeof(key), 1, NULL));

    remove_calls_until_failure = 1;
    insert_calls_until_mutating_failure = 1;
    simulated_displacement = false;
    assert(!ht_ecrd_get_if(cache, &key, sizeof(key), 1,
                           always_stale, NULL, NULL));
    assert(remove_calls_until_failure == 0);
    assert(insert_calls_until_mutating_failure == 0);
    assert(simulated_displacement);

    ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &request));
    assert(request.demand_event_mass ==
           2 * HT_ECRD_DEMAND_EVENT_UNIT);
    assert(request.demand_observation_start_window == 0);
    assert(ht_ecrd_abandon(cache, &request));
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
    alloc_mock_reset();
    PASS("E-CRD rebases requestless stale history after retirement reset");
}

static ht_ecrd_t *make_stage_fault_cache(size_t *disposals) {
    ht_ecrd_config_t config = {
        .capacity = 4,
        .entry_size = sizeof(uint64_t),
        .max_bytes = 1024 * 1024,
        .eviction_sample_steps = 4,
        .eviction_sample_scores = 4,
        .max_selection_batches = 1,
        .max_affected_entries_per_admission = 4,
        .hash_fn = ecrd_identity_hash,
        .dispose_fn = count_disposal,
        .user_ctx = disposals,
    };
    ht_ecrd_bench_options_t options = {0};
    ht_ecrd_t *cache = ht_ecrd_create_bench(&config, &options);
    assert(cache);
    for (uint64_t key = 1; key <= 4; ++key)
        assert(put_u64(cache, key, key) == HT_ECRD_PUT_OK);
    return cache;
}

static void test_staging_failure_restores_directory(void) {
    alloc_mock_reset();
    size_t disposals = 0;
    ht_ecrd_t *cache = make_stage_fault_cache(&disposals);
    assert(ht_ecrd_bench_set_planner_faults(
        cache, HT_ECRD_BENCH_FAULT_STAGE_CANDIDATE));
    uint64_t candidate = 5;
    ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &candidate, sizeof(candidate), 1,
                        &request));
    const ht_ecrd_value_t value = {
        .external_bytes = 0,
        .estimated_cost_reduction_ns = 1000,
    };
    assert(ht_ecrd_put(cache, &request, &candidate, sizeof(candidate),
                       &value, NULL) == HT_ECRD_PUT_INTERNAL_ERROR);
    assert(request.kind == HT_ECRD_REQUEST_CONSUMED);
    assert(ht_ecrd_bench_set_planner_faults(cache, 0));
    for (uint64_t key = 1; key <= 4; ++key)
        assert(ht_ecrd_get(cache, &key, sizeof(key), 1, NULL));
    assert(!ht_ecrd_get(cache, &candidate, sizeof(candidate), 1, &request));
    assert(request.demand_event_mass ==
           2 * HT_ECRD_DEMAND_EVENT_UNIT);
    assert(ht_ecrd_abandon(cache, &request));
    assert(disposals == 0);
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
    assert(disposals == 4);
    alloc_mock_reset();
    PASS("E-CRD restores resident mappings after staging failure");
}

static void test_staging_and_rebuild_failure_resets_cache(void) {
    alloc_mock_reset();
    reset_disposals = 0;
    size_t disposals = 0;
    ht_ecrd_t *cache = make_stage_fault_cache(&disposals);
    assert(ht_ecrd_bench_set_planner_faults(
        cache, HT_ECRD_BENCH_FAULT_STAGE_CANDIDATE));
    uint64_t candidate = 5;
    ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &candidate, sizeof(candidate), 1,
                        &request));
    const ht_ecrd_value_t value = {
        .external_bytes = 0,
        .estimated_cost_reduction_ns = 1000,
    };
    insert_calls_until_mutating_failure = 1;
    simulated_displacement = false;
    assert(ht_ecrd_put(cache, &request, &candidate, sizeof(candidate),
                       &value, NULL) == HT_ECRD_PUT_INTERNAL_ERROR);
    assert(insert_calls_until_mutating_failure == 0);
    assert(simulated_displacement);
    assert(request.kind == HT_ECRD_REQUEST_CONSUMED);
    assert(disposals == 4);
    assert(reset_disposals == 4);
    ht_ecrd_telemetry_snapshot_t stats;
    assert(ht_ecrd_telemetry_snapshot(cache, &stats));
    assert(stats.entries == 0);
    assert(stats.nonresident_history_entries == 1);
    assert(stats.internal_errors == 1);
    assert(ht_ecrd_bench_set_planner_faults(cache, 0));

    assert(!ht_ecrd_get(cache, &candidate, sizeof(candidate), 1, &request));
    assert(request.demand_event_mass ==
           2 * HT_ECRD_DEMAND_EVENT_UNIT);
    assert(ht_ecrd_abandon(cache, &request));
    assert(put_u64(cache, 6, 1) == HT_ECRD_PUT_OK);
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
    assert(disposals == 5);
    alloc_mock_reset();
    PASS("E-CRD resets safely when staging recovery rebuild fails");
}

static void test_history_replacement_after_unlink_retry(void) {
    for (unsigned repair_fails = 0; repair_fails < 2; ++repair_fails) {
        alloc_mock_reset();
        ht_ecrd_config_t config = {
            .capacity = 2, .entry_size = sizeof(uint64_t),
            .max_bytes = 1048576, .hash_fn = ecrd_identity_hash,
        };
        ht_ecrd_t *cache = ht_ecrd_create(&config);
        assert(cache);
        uint64_t key = 10;
        assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, NULL));
        assert(ht_ecrd_debug_validate(cache));
        remove_calls_until_failure = 1;
        /* Destination creation, old-bucket rebuild, destination recreation. */
        if (repair_fails) insert_calls_until_mutating_failure = 3;
        key = 20;
        assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, NULL));
        assert(remove_calls_until_failure == 0);
        assert(insert_calls_until_mutating_failure == 0);
        assert(ht_ecrd_debug_validate(cache));
        ht_ecrd_telemetry_snapshot_t stats;
        assert(ht_ecrd_telemetry_snapshot(cache, &stats));
        assert(stats.internal_errors == repair_fails);
        assert(stats.history_evictions == (repair_fails ? 0U : 1U));
        assert(stats.nonresident_history_entries == (repair_fails ? 0U : 1U));
        ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
        assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &request));
        assert(request.demand_event_mass ==
               (repair_fails ? 1U : 2U) * HT_ECRD_DEMAND_EVENT_UNIT);
        assert(ht_ecrd_abandon(cache, &request));
        /* The recovered bucket must not also remain on the free list. */
        for (key = 30; key < 40; ++key) {
            assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, NULL));
            assert(ht_ecrd_debug_validate(cache));
        }
        ht_ecrd_destroy(cache);
        alloc_mock_reset();
    }
}

static void test_failed_history_replacement_is_not_an_eviction(void) {
    alloc_mock_reset();
    ht_ecrd_config_t config = {.capacity = 4, .entry_size = sizeof(uint64_t),
        .max_bytes = 1048576, .hash_fn = ecrd_identity_hash};
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);
    ht_ecrd_telemetry_snapshot_t before, after;
    assert(ht_ecrd_telemetry_snapshot(cache, &before));
    for (uint64_t key = 1; key <= before.nonresident_history_capacity; ++key) {
        ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
        assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &request));
        assert(ht_ecrd_abandon(cache, &request));
    }
    assert(ht_ecrd_telemetry_snapshot(cache, &before));
    uint64_t key = 100;
    ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &request));
    remove_calls_until_failure = 1;
    /* New bucket creation succeeds; rebuilding after failed unlink fails. */
    insert_calls_until_mutating_failure = 2;
    assert(ht_ecrd_abandon(cache, &request));
    assert(remove_calls_until_failure == 0);
    assert(insert_calls_until_mutating_failure == 0);
    assert(ht_ecrd_telemetry_snapshot(cache, &after));
    assert(after.history_evictions == before.history_evictions);
    assert(after.internal_errors == before.internal_errors + 1);
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
    alloc_mock_reset();
}

static void test_history_retirement_failure_is_reported(void) {
    alloc_mock_reset();
    ht_ecrd_config_t config = {
        .capacity = 8,
        .entry_size = sizeof(uint64_t),
        .max_bytes = 1024 * 1024,
        .hash_fn = ecrd_identity_hash,
    };
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);
    uint64_t key = 71;
    ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &request));
    assert(ht_ecrd_abandon(cache, &request));
    ht_ecrd_telemetry_snapshot_t before, after;
    assert(ht_ecrd_telemetry_snapshot(cache, &before));
    assert(before.nonresident_history_entries == 1);

    /* Fail the unlink and then the rebuild that would otherwise recover it. */
    remove_calls_until_failure = 1;
    insert_calls_until_mutating_failure = 1;
    ht_ecrd_clear(cache);
    assert(remove_calls_until_failure == 0);
    assert(insert_calls_until_mutating_failure == 0);
    assert(ht_ecrd_telemetry_snapshot(cache, &after));
    assert(after.nonresident_history_entries == 0);
    assert(after.internal_errors == before.internal_errors + 1);
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
    alloc_mock_reset();
    PASS("E-CRD reports failed history retirement during clear");
}

static void test_persistent_history_bucket_failure_resets_demand(void) {
    alloc_mock_reset();
    ht_ecrd_config_t config = {
        .capacity = 8,
        .entry_size = sizeof(uint64_t),
        .max_bytes = 1024 * 1024,
        .hash_fn = ecrd_identity_hash,
    };
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);
    uint64_t key = 1;
    ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &request));
    const ht_ecrd_value_t too_large = {
        .external_bytes = SIZE_MAX,
        .estimated_cost_reduction_ns = 1,
    };
    mutating_insert_failures_remaining = 2;
    simulated_displacement = false;
    assert(ht_ecrd_put(cache, &request, &key, sizeof(key), &too_large,
                       NULL) == HT_ECRD_PUT_INTERNAL_ERROR);
    assert(mutating_insert_failures_remaining == 0);
    assert(simulated_displacement);
    ht_ecrd_telemetry_snapshot_t stats;
    assert(ht_ecrd_telemetry_snapshot(cache, &stats));
    assert(stats.nonresident_history_entries == 0);
    assert(stats.internal_errors == 1);
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
    alloc_mock_reset();
    PASS("E-CRD resets demand after persistent history create failure");
}

static uint64_t ecrd_identity_hash(const void *key, size_t key_len,
                                   void *context) {
    (void)key_len;
    (void)context;
    return *(const uint64_t *)key;
}

static void count_disposal(void *entry, size_t entry_size,
                           ht_ecrd_remove_reason_t reason, void *context) {
    (void)entry;
    (void)entry_size;
    if (reason == HT_ECRD_REMOVE_INTERNAL_RESET) reset_disposals++;
    (*(size_t *)context)++;
}

static ht_ecrd_put_result_t put_u64(ht_ecrd_t *cache, uint64_t key,
                                    uint64_t cost) {
    ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &request));
    ht_ecrd_value_t value = {
        .external_bytes = 0,
        .estimated_cost_reduction_ns = cost,
    };
    return ht_ecrd_put(cache, &request, &key, sizeof(key), &value, NULL);
}

static void test_resident_directory_rebuild_after_mutating_failure(void) {
    alloc_mock_reset();
    size_t disposals = 0;
    ht_ecrd_config_t config = {
        .capacity = 9,
        .entry_size = sizeof(uint64_t),
        .max_bytes = 1024 * 1024,
        .eviction_sample_steps = 9,
        .eviction_sample_scores = 9,
        .max_selection_batches = 9,
        .max_affected_entries_per_admission = 9,
        .hash_fn = ecrd_identity_hash,
        .dispose_fn = count_disposal,
        .user_ctx = &disposals,
    };
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);

    for (uint64_t key = 1; key <= 9; ++key)
        assert(put_u64(cache, key, key * 100) == HT_ECRD_PUT_OK);

    ht_ecrd_telemetry_snapshot_t before;
    ht_ecrd_telemetry_snapshot(cache, &before);
    assert(before.main_entries == 7);
    assert(before.victim_entries == 2);

    uint64_t candidate = 10;
    ht_ecrd_request_t first_request = HT_ECRD_REQUEST_INIT;
    ht_ecrd_request_t late_request = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &candidate, sizeof(candidate), 1,
                        &first_request));
    assert(!ht_ecrd_get(cache, &candidate, sizeof(candidate), 1,
                        &late_request));
    ht_ecrd_abandon(cache, &late_request);
    const ht_ecrd_value_t candidate_value = {
        .external_bytes = 0,
        .estimated_cost_reduction_ns = 10000,
    };
    fail_next_insert_after_mutation = true;
    simulated_displacement = false;
    assert(ht_ecrd_put(cache, &first_request, &candidate,
                       sizeof(candidate), &candidate_value, NULL) ==
           HT_ECRD_PUT_OK);
    assert(first_request.kind == HT_ECRD_REQUEST_CONSUMED);
    assert(ht_ecrd_put(cache, &first_request, &candidate,
                       sizeof(candidate), &candidate_value, NULL) ==
           HT_ECRD_PUT_INVALID);
    assert(!fail_next_insert_after_mutation);
    assert(simulated_displacement);

    ht_ecrd_telemetry_snapshot_t after;
    ht_ecrd_telemetry_snapshot(cache, &after);
    assert(after.entries == before.entries);
    assert(after.main_entries == before.main_entries);
    assert(after.victim_entries == before.victim_entries);
    assert(after.policy_charged_bytes == before.policy_charged_bytes);
    assert(after.insertions == before.insertions + 1);
    assert(after.evictions == before.evictions + 1);
    assert(disposals == 1);
    assert(ht_ecrd_get(cache, &candidate, sizeof(candidate), 1, NULL));

    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
    assert(disposals == 10);
    alloc_mock_reset();
    PASS("E-CRD rebuilds resident directory after mutating insertion failure");
}

static void test_history_directory_rebuild_after_mutating_failure(void) {
    alloc_mock_reset();
    ht_ecrd_config_t config = {
        .capacity = 26,
        .entry_size = sizeof(uint64_t),
        .max_bytes = 1024 * 1024,
        .hash_fn = ecrd_identity_hash,
    };
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);

    const ht_ecrd_value_t too_large = {
        .external_bytes = SIZE_MAX,
        .estimated_cost_reduction_ns = 1,
    };
    for (uint64_t key = 2; key <= 14; ++key) {
        ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
        assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &request));
        assert(ht_ecrd_put(cache, &request, &key, sizeof(key), &too_large,
                           NULL) == HT_ECRD_PUT_TOO_LARGE);
    }

    ht_ecrd_telemetry_snapshot_t before;
    ht_ecrd_telemetry_snapshot(cache, &before);
    assert(before.nonresident_history_entries == 13);

    fail_next_insert_after_mutation = true;
    simulated_displacement = false;
    uint64_t rejected_key = 15;
    ht_ecrd_request_t rejected_request = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &rejected_key, sizeof(rejected_key), 1,
                        &rejected_request));
    assert(ht_ecrd_put(cache, &rejected_request, &rejected_key,
                       sizeof(rejected_key), &too_large, NULL) ==
           HT_ECRD_PUT_TOO_LARGE);
    assert(!fail_next_insert_after_mutation);
    assert(simulated_displacement);

    ht_ecrd_telemetry_snapshot_t after;
    ht_ecrd_telemetry_snapshot(cache, &after);
    assert(after.nonresident_history_entries == 13);
    assert(after.internal_errors == before.internal_errors);
    uint64_t retained_key = 14;
    ht_ecrd_request_t retained = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &retained_key, sizeof(retained_key), 1,
                        &retained));
    assert(retained.history_origin == HT_ECRD_HISTORY_TOO_LARGE);
    assert(ht_ecrd_abandon(cache, &retained));
    ht_ecrd_request_t rejected_again = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &rejected_key, sizeof(rejected_key), 1,
                        &rejected_again));
    assert(rejected_again.history_origin == HT_ECRD_HISTORY_TOO_LARGE);
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
    alloc_mock_reset();
    PASS("E-CRD rebuilds and retries history bucket creation");
}

static void test_generation_carry_failure_resets_demand_atomically(void) {
    alloc_mock_reset();
    size_t disposals = 0;
    ht_ecrd_config_t config = {
        .capacity = 8,
        .entry_size = sizeof(uint64_t),
        .max_bytes = 1024 * 1024,
        .hash_fn = ecrd_identity_hash,
        .dispose_fn = count_disposal,
        .user_ctx = &disposals,
    };
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);

    /* Seed history so the mutating failure can displace an existing mapping
     * while the first resident is being carried across the boundary. */
    uint64_t historical = 99;
    ht_ecrd_request_t history_request = HT_ECRD_REQUEST_INIT;
    const ht_ecrd_value_t too_large = {
        .external_bytes = SIZE_MAX,
        .estimated_cost_reduction_ns = 1,
    };
    assert(!ht_ecrd_get(cache, &historical, sizeof(historical), 1,
                        &history_request));
    assert(ht_ecrd_put(cache, &history_request, &historical,
                       sizeof(historical), &too_large, NULL) ==
           HT_ECRD_PUT_TOO_LARGE);
    assert(put_u64(cache, 1, 10) == HT_ECRD_PUT_OK);
    assert(put_u64(cache, 2, 20) == HT_ECRD_PUT_OK);

    uint64_t pending_key = 77;
    ht_ecrd_request_t pending = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &pending_key, sizeof(pending_key), 1,
                        &pending));
    ht_ecrd_telemetry_snapshot_t before, after;
    ht_ecrd_telemetry_snapshot(cache, &before);

    fail_next_insert_after_mutation = true;
    simulated_displacement = false;
    assert(ht_ecrd_advance_generation(cache, 2));
    assert(!fail_next_insert_after_mutation);
    assert(simulated_displacement);
    assert(disposals == 2);

    ht_ecrd_telemetry_snapshot(cache, &after);
    assert(after.generation == 2);
    assert(after.entries == 0);
    assert(after.nonresident_history_entries == 0);
    assert(after.internal_errors == before.internal_errors + 1);
    assert(after.generation_retirements ==
           before.generation_retirements + 2);

    const ht_ecrd_value_t metadata = {
        .external_bytes = 0,
        .estimated_cost_reduction_ns = 1,
    };
    assert(ht_ecrd_put(cache, &pending, &pending_key, sizeof(pending_key),
                       &metadata, NULL) == HT_ECRD_PUT_STALE_GENERATION);
    assert(pending.kind == HT_ECRD_REQUEST_CONSUMED);

    ht_ecrd_request_t fresh = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &historical, sizeof(historical), 2, &fresh));
    assert(fresh.history_origin == HT_ECRD_HISTORY_NONE);
    assert(fresh.demand_event_mass == 1 * HT_ECRD_DEMAND_EVENT_UNIT);
    assert(fresh.demand_observation_start_window == 0);
    assert(ht_ecrd_abandon(cache, &fresh));
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
    alloc_mock_reset();
    PASS("E-CRD resets partial generation demand carry atomically");
}

static void test_directory_removal_failure_is_rebuilt_and_retried(void) {
    alloc_mock_reset();
    size_t disposals = 0;
    ht_ecrd_config_t config = {
        .capacity = 4,
        .entry_size = sizeof(uint64_t),
        .max_bytes = 1024 * 1024,
        .hash_fn = ecrd_identity_hash,
        .dispose_fn = count_disposal,
        .user_ctx = &disposals,
    };
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);
    assert(put_u64(cache, 1, 100) == HT_ECRD_PUT_OK);

    remove_calls_until_failure = 1;
    uint64_t key = 1;
    assert(ht_ecrd_remove(cache, &key, sizeof(key), 1));
    assert(remove_calls_until_failure == 0);
    assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, NULL));
    assert(disposals == 1);

    const ht_ecrd_value_t too_large = {
        .external_bytes = SIZE_MAX,
        .estimated_cost_reduction_ns = 1,
    };
    ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &request));
    assert(ht_ecrd_put(cache, &request, &key, sizeof(key), &too_large,
                       NULL) == HT_ECRD_PUT_TOO_LARGE);
    remove_calls_until_failure = 1;
    assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &request));
    assert(remove_calls_until_failure == 0);
    assert(request.history_origin == HT_ECRD_HISTORY_TOO_LARGE);

    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
    alloc_mock_reset();
    PASS("E-CRD rebuilds and retries public directory removal failures");
}

static void test_preflight_restarts_after_later_removal_failure(void) {
    alloc_mock_reset();
    ht_ecrd_config_t config = {
        .capacity = 5,
        .entry_size = sizeof(uint64_t),
        .max_bytes = 1024 * 1024,
        .eviction_sample_steps = 8,
        .eviction_sample_scores = 8,
        .max_selection_batches = 8,
        .max_affected_entries_per_admission = 8,
        .hash_fn = ecrd_identity_hash,
    };
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);

    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    size_t external_budget = stats.byte_limit - stats.policy_charged_bytes;
    size_t resident_charge = external_budget / 8;
    assert(resident_charge != 0);
    ht_ecrd_value_t resident_value = {
        .external_bytes = resident_charge,
        .estimated_cost_reduction_ns = 1,
    };
    for (uint64_t key = 1; key <= 5; ++key) {
        ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
        resident_value.estimated_cost_reduction_ns = key == 5 ? 2 : 1;
        assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &request));
        assert(ht_ecrd_put(cache, &request, &key, sizeof(key),
                           &resident_value, NULL) == HT_ECRD_PUT_OK);
    }

    uint64_t candidate = 6;
    ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &candidate, sizeof(candidate), 1, &request));
    ht_ecrd_value_t candidate_value = {
        .external_bytes = external_budget * 3 / 4,
        .estimated_cost_reduction_ns = UINT64_MAX,
    };
    remove_calls_until_failure = 2;
    assert(ht_ecrd_put(cache, &request, &candidate, sizeof(candidate),
                       &candidate_value, NULL) == HT_ECRD_PUT_OK);
    assert(remove_calls_until_failure == 0);
    assert(ht_ecrd_get(cache, &candidate, sizeof(candidate), 1, NULL));

    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
    alloc_mock_reset();
    PASS("E-CRD restarts multi-bucket preflight after directory rebuild");
}

static void test_rescue_no_fit_does_not_remove_directory_mapping(void) {
    alloc_mock_reset();
    size_t disposals = 0;
    ht_ecrd_config_t config = {
        .capacity = 2,
        .entry_size = sizeof(uint64_t),
        .max_bytes = 1024 * 1024,
        .eviction_sample_steps = 2,
        .eviction_sample_scores = 2,
        .hash_fn = ecrd_identity_hash,
        .dispose_fn = count_disposal,
        .user_ctx = &disposals,
    };
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);
    const ht_ecrd_value_t valuable_value = {
        .external_bytes = 0,
        .estimated_cost_reduction_ns = 40,
    };
    const ht_ecrd_value_t oversized_value = {
        .external_bytes = 200000,
        .estimated_cost_reduction_ns = 50,
    };
    uint64_t valuable = 1, oversized = 2;
    ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &valuable, sizeof(valuable), 1, &request));
    assert(ht_ecrd_put(cache, &request, &valuable, sizeof(valuable),
                       &valuable_value, NULL) == HT_ECRD_PUT_OK);
    assert(!ht_ecrd_get(cache, &oversized, sizeof(oversized), 1, &request));
    assert(ht_ecrd_put(cache, &request, &oversized, sizeof(oversized),
                       &oversized_value, NULL) == HT_ECRD_PUT_OK);
    assert(ht_ecrd_get(cache, &valuable, sizeof(valuable), 1, NULL));
    assert(ht_ecrd_get(cache, &valuable, sizeof(valuable), 1, NULL));

    uint64_t trigger = 3;
    assert(!ht_ecrd_get(cache, &trigger, sizeof(trigger), 1, &request));
    const ht_ecrd_value_t too_large = {
        .external_bytes = SIZE_MAX,
        .estimated_cost_reduction_ns = 1,
    };
    remove_calls_until_failure = 1;
    assert(ht_ecrd_put(cache, &request, &trigger, sizeof(trigger),
                       &too_large, NULL) == HT_ECRD_PUT_TOO_LARGE);
    assert(remove_calls_until_failure == 1);
    assert(disposals == 0);
    assert(ht_ecrd_get(cache, &oversized, sizeof(oversized), 1, NULL));
    assert(ht_ecrd_get(cache, &valuable, sizeof(valuable), 1, NULL));

    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.victim_rescues == 0);
    assert(stats.victim_rescue_misses == 1);
    assert(stats.direct_main_drops == 0);
    remove_calls_until_failure = 0;
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
    alloc_mock_reset();
    PASS("E-CRD no-fit rescue leaves resident mappings untouched");
}

static void test_planned_main_alternative_retries_directory_removal(void) {
    alloc_mock_reset();
    ht_ecrd_config_t config = {
        .capacity = 2,
        .entry_size = sizeof(uint64_t),
        .max_bytes = 1024 * 1024,
        .eviction_sample_steps = 2,
        .eviction_sample_scores = 2,
        .max_selection_batches = 2,
        .max_affected_entries_per_admission = 2,
        .demand_exposure_window_requests = 1000,
        .hash_fn = ecrd_identity_hash,
    };
    ht_ecrd_t *probe = ht_ecrd_create(&config);
    assert(probe);
    ht_ecrd_telemetry_snapshot_t probe_stats;
    ht_ecrd_telemetry_snapshot(probe, &probe_stats);
    ht_ecrd_destroy(probe);
    config.max_bytes = probe_stats.policy_charged_bytes + 800;

    size_t disposals = 0;
    config.dispose_fn = count_disposal;
    config.user_ctx = &disposals;
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);
    uint64_t valuable_tail = 1, low_main = 2, candidate = 3;
    const ht_ecrd_value_t tail_value = {
        .external_bytes = 100,
        .estimated_cost_reduction_ns = 1,
    };
    const ht_ecrd_value_t main_value = {
        .external_bytes = 150,
        .estimated_cost_reduction_ns = 2,
    };
    const ht_ecrd_value_t candidate_value = {
        .external_bytes = 0,
        .estimated_cost_reduction_ns = 10,
    };
    ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &valuable_tail, sizeof(valuable_tail), 1,
                         &request));
    assert(ht_ecrd_put(cache, &request, &valuable_tail,
                       sizeof(valuable_tail), &tail_value, NULL) ==
           HT_ECRD_PUT_OK);
    assert(!ht_ecrd_get(cache, &low_main, sizeof(low_main), 1, &request));
    assert(ht_ecrd_put(cache, &request, &low_main, sizeof(low_main),
                       &main_value, NULL) == HT_ECRD_PUT_OK);
    for (unsigned hit = 0; hit < 19; ++hit)
        assert(ht_ecrd_get(cache, &valuable_tail, sizeof(valuable_tail),
                           1, NULL));

    assert(!ht_ecrd_get(cache, &candidate, sizeof(candidate), 1, &request));
    remove_calls_until_failure = 1;
    assert(ht_ecrd_put(cache, &request, &candidate, sizeof(candidate),
                       &candidate_value, NULL) == HT_ECRD_PUT_OK);
    assert(remove_calls_until_failure == 0);
    assert(disposals == 1);
    assert(ht_ecrd_get(cache, &valuable_tail, sizeof(valuable_tail), 1,
                        NULL));
    assert(ht_ecrd_get(cache, &candidate, sizeof(candidate), 1, NULL));
    assert(!ht_ecrd_get(cache, &low_main, sizeof(low_main), 1, NULL));

    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    assert(stats.direct_main_drops == 1);
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
    alloc_mock_reset();
    PASS("E-CRD retries planned main-alternative directory removal");
}

static void test_generation_carry_uses_no_operation_allocation(void) {
    alloc_mock_reset();
    size_t disposals = 0;
    ht_ecrd_config_t config = {
        .capacity = 4,
        .entry_size = sizeof(uint64_t),
        .max_bytes = 1024 * 1024,
        .hash_fn = ecrd_identity_hash,
        .dispose_fn = count_disposal,
        .user_ctx = &disposals,
    };
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);
    assert(put_u64(cache, 1, 10) == HT_ECRD_PUT_OK);
    assert(put_u64(cache, 2, 20) == HT_ECRD_PUT_OK);
    ht_ecrd_telemetry_snapshot_t before, after;
    ht_ecrd_telemetry_snapshot(cache, &before);

    alloc_mock_set_max_alloc_size(1);
    assert(ht_ecrd_advance_generation(cache, 2));
    alloc_mock_set_max_alloc_size(SIZE_MAX);
    ht_ecrd_telemetry_snapshot(cache, &after);
    assert(after.entries == 0 && after.nonresident_history_entries == 2);
    assert(after.internal_errors == before.internal_errors);
    assert(disposals == 2);

    uint64_t key = 1;
    ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &key, sizeof(key), 2, &request));
    assert(request.demand_event_mass == 2 * HT_ECRD_DEMAND_EVENT_UNIT);
    assert(request.demand_observation_start_window == 0);
    assert(ht_ecrd_abandon(cache, &request));
    assert(ht_ecrd_debug_validate(cache));
    ht_ecrd_destroy(cache);
    alloc_mock_reset();
    PASS("E-CRD generation carry uses fixed charged scratch");
}


static void test_ecrd_create_oom(void) {
    ht_ecrd_config_t config = {
        .capacity = 8,
        .entry_size = 32,
        .max_bytes = 65536,
        .hash_fn = simple_hash,
    };
    alloc_mock_reset();
    ht_ecrd_t *probe = ht_ecrd_create(&config);
    assert(probe != NULL);
    int allocation_count = alloc_mock_get_count();
    ht_ecrd_destroy(probe);
    assert(allocation_count > 0);

    /* The wrapped E-CRD test build enables telemetry, so this exhaustive
     * sequence includes both telemetry-sidecar allocation sites. */
    for (int allocation = 1; allocation <= allocation_count; ++allocation) {
        alloc_mock_reset();
        alloc_mock_begin_accounting();
        alloc_mock_set_alloc_num_to_fail(allocation);
        ht_ecrd_t *cache = ht_ecrd_create(&config);
        assert(cache == NULL);
        assert(alloc_mock_get_live_allocations() == 0);
        assert(alloc_mock_get_live_bytes() == 0);
        alloc_mock_end_accounting();
    }
    alloc_mock_reset();
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache != NULL);
    ht_ecrd_destroy(cache);
    printf("  ht_ecrd_create allocation failures: PASS\n");
}

static uint64_t ecrd_u64_hash(const void *key, size_t key_len, void *ctx) {
    (void)key_len;
    (void)ctx;
    return *(const uint64_t *)key;
}

static void test_ecrd_history_replacement_avoids_allocation(void) {
    alloc_mock_reset();
    ht_ecrd_config_t config = {
        .capacity = 11,
        .entry_size = sizeof(uint64_t),
        .max_bytes = 65536,
        .hash_fn = ecrd_u64_hash,
    };
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache != NULL);
    ht_ecrd_value_t too_large = {
        .external_bytes = SIZE_MAX,
        .estimated_cost_reduction_ns = 1,
    };
    for (uint64_t key = 1; key <= 6; ++key) {
        ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
        assert(ht_ecrd_get(cache, &key, sizeof(key), 1, &request) == NULL);
        assert(ht_ecrd_put(cache, &request, &key, sizeof(key), &too_large,
                           NULL) == HT_ECRD_PUT_TOO_LARGE);
    }

    uint64_t replacement = 7;
    ht_ecrd_request_t replacement_request = HT_ECRD_REQUEST_INIT;
    assert(ht_ecrd_get(cache, &replacement, sizeof(replacement), 1,
                       &replacement_request) == NULL);
    alloc_mock_set_alloc_num_to_fail(alloc_mock_get_count() + 1);
    assert(ht_ecrd_put(cache, &replacement_request, &replacement,
                       sizeof(replacement), &too_large, NULL) ==
           HT_ECRD_PUT_TOO_LARGE);
    assert(alloc_mock_get_fail_count() == 0);
    alloc_mock_set_alloc_num_to_fail(-1);

    uint64_t oldest = 1;
    ht_ecrd_request_t oldest_request = HT_ECRD_REQUEST_INIT;
    assert(ht_ecrd_get(cache, &oldest, sizeof(oldest), 1,
                       &oldest_request) == NULL);
    assert(oldest_request.history_origin == HT_ECRD_HISTORY_NONE);
    ht_ecrd_request_t retained_replacement = HT_ECRD_REQUEST_INIT;
    assert(ht_ecrd_get(cache, &replacement, sizeof(replacement), 1,
                       &retained_replacement) == NULL);
    assert(retained_replacement.history_origin ==
           HT_ECRD_HISTORY_TOO_LARGE);

    ht_ecrd_destroy(cache);
    alloc_mock_reset();
    printf("  ht_ecrd history replacement avoids allocation: PASS\n");
}

int run_ht_ecrd_fault_injection_tests(void) {
    test_ecrd_create_oom();
    test_ecrd_history_replacement_avoids_allocation();
    test_planning_limits_reject_before_allocation();
    test_accounting_external_lifecycle();
    test_retained_memory_accounting_under_churn();
    test_adaptive_retirement_and_destroy_directory_work();
    test_directory_maintenance_oom_is_non_destructive();
    test_history_get_never_services_maintenance();
    test_resident_directory_rebuild_after_mutating_failure();
    test_history_directory_rebuild_after_mutating_failure();
    test_persistent_history_bucket_failure_resets_demand();
    test_history_replacement_after_unlink_retry();
    test_failed_history_replacement_is_not_an_eviction();
    test_history_retirement_failure_is_reported();
    test_generation_carry_failure_resets_demand_atomically();
    test_generation_carry_uses_no_operation_allocation();
    test_directory_removal_failure_is_rebuilt_and_retried();
    test_preflight_restarts_after_later_removal_failure();
    test_rescue_no_fit_does_not_remove_directory_mapping();
    test_planned_main_alternative_retries_directory_removal();
    test_failed_removal_rebuild_resets_residents();
    test_stale_retirement_failure_rebases_request_evidence();
    test_stale_retirement_failure_rebases_requestless_history();
    test_staging_failure_restores_directory();
    test_staging_and_rebuild_failure_resets_cache();
    return tests_failed;
}

int main(void) {
    tests_passed = tests_failed = 0;
    return run_ht_ecrd_fault_injection_tests() ? 1 : 0;
}
