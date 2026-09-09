#include "draugr/ht_ecrd.h"
#include "../src/ht_ecrd_bench.h"
#include "ecrd_alloc_tracker.h"

#include <inttypes.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    uint64_t key;
    uint64_t value;
} bench_entry_t;

typedef enum {
    MODE_THROUGHPUT,
    MODE_LATENCY,
    MODE_MEMORY
} benchmark_mode_t;

static size_t current_trial;
static size_t configured_capacity;
static bool output_enabled = true;
static uint64_t configured_seed = UINT64_C(0x9e3779b97f4a7c15);

static const char *configured_variant = "default";
static ht_ecrd_bench_options_t configured_bench_options;
static uint32_t configured_steps;
static uint32_t configured_scores;
static uint32_t configured_batches;
static uint32_t configured_affected_entries;
static const char *configured_workload;
static benchmark_mode_t configured_mode = MODE_THROUGHPUT;

static void begin_memory_tracking(void) {
    if (configured_mode == MODE_MEMORY) ecrd_alloc_tracker_begin();
}

static void validate_and_destroy(ht_ecrd_t *cache);

static uint64_t entry_hash(const void *key, size_t key_len, void *ctx) {
    (void)key_len;
    (void)ctx;
    return *(const uint64_t *)key;
}

static bool entry_equal(const void *key, size_t key_len, const void *entry,
                        size_t entry_size, void *ctx) {
    (void)key_len;
    (void)entry_size;
    (void)ctx;
    return *(const uint64_t *)key == ((const bench_entry_t *)entry)->key;
}

static uint64_t monotonic_ns(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) abort();
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) +
        (uint64_t)now.tv_nsec;
}

static ht_ecrd_t *make_cache(size_t capacity) {
    ht_ecrd_config_t config = {
        .capacity = capacity,
        .entry_size = sizeof(bench_entry_t),
        .max_bytes = 256U * 1024U * 1024U,
        .eviction_sample_steps = configured_steps,
        .eviction_sample_scores = configured_scores,
        .max_selection_batches = configured_batches,
        .max_affected_entries_per_admission = configured_affected_entries,
        .hash_fn = entry_hash,
        .eq_fn = entry_equal,
    };
    begin_memory_tracking();
    ht_ecrd_t *cache = ht_ecrd_create_bench(
        &config, &configured_bench_options);
    if (!cache) abort();
    return cache;
}

static ht_ecrd_t *make_sample_one_cache(size_t capacity) {
    ht_ecrd_config_t config = {
        .capacity = capacity,
        .entry_size = sizeof(bench_entry_t),
        .max_bytes = 256U * 1024U * 1024U,
        .eviction_sample_steps = 1,
        .eviction_sample_scores = 1,
        .hash_fn = entry_hash,
        .eq_fn = entry_equal,
    };
    begin_memory_tracking();
    ht_ecrd_t *cache = ht_ecrd_create_bench(
        &config, &configured_bench_options);
    if (!cache) abort();
    return cache;
}

static ht_ecrd_t *make_near_tie_cache(size_t capacity) {
    ht_ecrd_config_t config = {
        .capacity = capacity,
        .entry_size = sizeof(bench_entry_t),
        .max_bytes = 256U * 1024U * 1024U,
        .demand_exposure_window_requests = UINT64_MAX,
        .eviction_sample_steps = configured_steps,
        .eviction_sample_scores = configured_scores,
        .max_selection_batches = configured_batches,
        .max_affected_entries_per_admission = configured_affected_entries,
        .hash_fn = entry_hash,
        .eq_fn = entry_equal,
    };
    begin_memory_tracking();
    ht_ecrd_t *cache = ht_ecrd_create_bench(
        &config, &configured_bench_options);
    if (!cache) abort();
    return cache;
}

static ht_ecrd_t *make_external_budget_cache(size_t capacity,
                                              size_t external_budget) {
    ht_ecrd_config_t config = {
        .capacity = capacity,
        .entry_size = sizeof(bench_entry_t),
        .max_bytes = 256U * 1024U * 1024U,
        .eviction_sample_steps = configured_steps,
        .eviction_sample_scores = configured_scores,
        .max_selection_batches = configured_batches,
        .max_affected_entries_per_admission = configured_affected_entries,
        .hash_fn = entry_hash,
        .eq_fn = entry_equal,
    };
    begin_memory_tracking();
    ht_ecrd_t *probe = ht_ecrd_create_bench(
        &config, &configured_bench_options);
    if (!probe) abort();
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(probe, &stats);
    validate_and_destroy(probe);
    if (external_budget > SIZE_MAX - stats.policy_charged_bytes) abort();
    config.max_bytes = stats.policy_charged_bytes + external_budget;
    begin_memory_tracking();
    ht_ecrd_t *cache = ht_ecrd_create_bench(
        &config, &configured_bench_options);
    if (!cache) abort();
    return cache;
}

static ht_ecrd_put_result_t put_value_after_miss(
    ht_ecrd_t *cache, uint64_t key, uint64_t cost,
    size_t external_bytes) {
    ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
    if (ht_ecrd_get(cache, &key, sizeof(key), 1, &request))
        return HT_ECRD_PUT_EXISTS;
    bench_entry_t entry = {.key = key, .value = key};
    ht_ecrd_value_t value = {
        .external_bytes = external_bytes,
        .estimated_cost_reduction_ns = cost,
    };
    return ht_ecrd_put(cache, &request, &entry, sizeof(entry), &value, NULL);
}

static ht_ecrd_put_result_t put_after_miss(ht_ecrd_t *cache,
                                            uint64_t key, uint64_t cost) {
    return put_value_after_miss(cache, key, cost, 64);
}

static void fill(ht_ecrd_t *cache, size_t capacity, uint64_t cost) {
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    for (size_t i = 0; i < capacity; ++i) {
        uint64_t insertion_cost = i < stats.main_capacity
            ? cost : UINT64_MAX;
        ht_ecrd_put_result_t result = HT_ECRD_PUT_REJECTED_MAIN_PROTECTION;
        for (unsigned attempt = 0;
             attempt < 16 && result == HT_ECRD_PUT_REJECTED_MAIN_PROTECTION; ++attempt)
            result = put_after_miss(cache, (uint64_t)i, insertion_cost);
        if (result != HT_ECRD_PUT_OK) {
            fprintf(stderr, "fill failed at %zu: result=%d\n", i,
                    (int)result);
            abort();
        }
    }
}

static void report(const char *name, size_t operations, uint64_t elapsed,
                   uint64_t checksum) {
    if (!output_enabled) return;
    double ns_per_operation = (double)elapsed / (double)operations;
    printf("[trial %zu] %-18s %-20s %10zu ops %9.2f ns/op  checksum=%" PRIu64
           "\n", current_trial, configured_variant, name, operations,
           ns_per_operation, checksum);
}

static void validate_and_destroy(ht_ecrd_t *cache) {
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    if (stats.entries != stats.main_entries + stats.victim_entries ||
        stats.main_entries > stats.main_capacity ||
        stats.victim_entries > stats.victim_capacity ||
        stats.unused_victim_slots !=
            stats.victim_capacity - stats.victim_entries ||
        stats.victim_external_bytes > stats.victim_external_byte_target ||
        stats.policy_charged_bytes > stats.byte_limit ||
        stats.hits != stats.main_hits + stats.victim_hits ||
        stats.victim_rescues > stats.rescue_attempts ||
        (stats.internal_errors == 0 &&
         stats.rescue_attempts !=
             stats.victim_rescues + stats.victim_rescue_misses) ||
        stats.admission_final_drops !=
            stats.direct_main_drops + stats.victim_final_drops)
        abort();
#ifdef HT_ECRD_DEBUG
    if (!ht_ecrd_debug_validate(cache)) abort();
#endif
    ht_ecrd_destroy(cache);
    if (configured_mode == MODE_MEMORY) ecrd_alloc_tracker_end();
}

static void bench_hits(size_t capacity, size_t operations) {
    ht_ecrd_t *cache = make_cache(capacity);
    fill(cache, capacity, UINT64_C(1000000));
    uint64_t checksum = 0;
    uint64_t start = monotonic_ns();
    for (size_t i = 0; i < operations; ++i) {
        uint64_t key = (uint64_t)(i % capacity);
        bench_entry_t *entry = ht_ecrd_get(
            cache, &key, sizeof(key), 1, NULL);
        if (!entry) abort();
        checksum += entry->value + 1;
    }
    report("resident hits", operations, monotonic_ns() - start, checksum);
    validate_and_destroy(cache);
}

static void bench_hits_with_token(size_t capacity, size_t operations) {
    ht_ecrd_t *cache = make_cache(capacity);
    fill(cache, capacity, UINT64_C(1000000));
    uint64_t checksum = 0;
    uint64_t start = monotonic_ns();
    for (size_t i = 0; i < operations; ++i) {
        uint64_t key = (uint64_t)(i % capacity);
        ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
        bench_entry_t *entry = ht_ecrd_get(
            cache, &key, sizeof(key), 1, &request);
        if (!entry || request.kind != HT_ECRD_REQUEST_INVALID) abort();
        checksum += entry->value + 1;
    }
    report("token hits", operations, monotonic_ns() - start, checksum);
    validate_and_destroy(cache);
}

static void bench_lifecycle(size_t capacity, size_t operations) {
    ht_ecrd_t *cache = make_cache(capacity);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    size_t live = stats.main_capacity;
    size_t cycles = operations / live;
    if (cycles == 0) cycles = 1;
    uint64_t checksum = 0;
    uint64_t next_key = 0;
    uint64_t start = monotonic_ns();
    for (size_t cycle = 0; cycle < cycles; ++cycle) {
        for (size_t i = 0; i < live; ++i) {
            if (put_after_miss(cache, next_key++, 1) != HT_ECRD_PUT_OK)
                abort();
        }
        ht_ecrd_clear(cache);
        checksum += next_key;
    }
    report("clear and refill", cycles, monotonic_ns() - start, checksum);
    validate_and_destroy(cache);
}

static void bench_victim_hits(size_t capacity, size_t operations) {
    if (capacity < 2) return;
    ht_ecrd_t *cache = make_sample_one_cache(capacity);
    fill(cache, capacity, 1);

    /* A one-entry rotating sample starts at the first inserted main entry. */
    uint64_t victim_key = 0;

    uint64_t checksum = 0;
    uint64_t start = monotonic_ns();
    for (size_t i = 0; i < operations; ++i) {
        bench_entry_t *entry = ht_ecrd_get(
            cache, &victim_key, sizeof(victim_key), 1, NULL);
        if (!entry) abort();
        checksum += entry->value + 1;
    }
    report("victim hits", operations, monotonic_ns() - start, checksum);
    validate_and_destroy(cache);
}

static void bench_admissions(size_t capacity, size_t operations) {
    ht_ecrd_t *cache = make_cache(capacity);
    fill(cache, capacity, 1);
    uint64_t accepted = 0;
    uint64_t start = monotonic_ns();
    for (size_t i = 0; i < operations; ++i) {
        uint64_t key = (uint64_t)capacity + i;
        ht_ecrd_put_result_t result = put_after_miss(
            cache, key, UINT64_C(1000000) + i);
        if (result != HT_ECRD_PUT_OK &&
            !ht_ecrd_put_result_is_admission_rejection(result))
            abort();
        accepted += result == HT_ECRD_PUT_OK;
    }
    report("admission churn", operations, monotonic_ns() - start, accepted);
    validate_and_destroy(cache);
}

static void bench_free_main_admissions(size_t capacity, size_t operations) {
    ht_ecrd_t *cache = make_cache(capacity);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(cache, &stats);
    size_t batch = stats.main_capacity;
    if (batch == 0) abort();
    uint64_t accepted = 0;
    size_t used = 0;
    uint64_t start = monotonic_ns();
    for (size_t i = 0; i < operations; ++i) {
        if (used == batch) {
            ht_ecrd_clear(cache);
            used = 0;
        }
        ht_ecrd_put_result_t result = put_after_miss(
            cache, (uint64_t)i, UINT64_C(1000000));
        if (result != HT_ECRD_PUT_OK) abort();
        accepted++;
        used++;
    }
    report("free-main admissions", operations,
           monotonic_ns() - start, accepted);
    validate_and_destroy(cache);
}

static void bench_one_drop_admissions(size_t operations) {
    ht_ecrd_t *cache = make_external_budget_cache(8, 128);
    uint64_t accepted = 0;
    uint64_t elapsed = 0;
    for (size_t iteration = 0; iteration < operations; ++iteration) {
        ht_ecrd_clear(cache);
        uint64_t base = (uint64_t)iteration * UINT64_C(16);
        for (uint32_t i = 0; i < 7; ++i) {
            uint64_t amount = UINT64_C(1) << i;
            if (put_value_after_miss(
                    cache, base + i, amount, (size_t)amount) !=
                HT_ECRD_PUT_OK)
                abort();
        }
        if (put_value_after_miss(cache, base + 7, UINT64_C(10000), 1) !=
            HT_ECRD_PUT_OK)
            abort();

        uint64_t key = base + 8;
        ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
        if (ht_ecrd_get(cache, &key, sizeof(key), 1, &request)) abort();
        bench_entry_t entry = {.key = key, .value = key};
        ht_ecrd_value_t value = {
            .external_bytes = 64,
            .estimated_cost_reduction_ns = 1000,
        };
        uint64_t start = monotonic_ns();
        ht_ecrd_put_result_t result = ht_ecrd_put(
            cache, &request, &entry, sizeof(entry), &value, NULL);
        elapsed += monotonic_ns() - start;
        if (result != HT_ECRD_PUT_OK) abort();
        accepted++;
    }
    report("one-drop admissions", operations, elapsed, accepted);
    validate_and_destroy(cache);
}

static void bench_rejections(size_t capacity, size_t operations) {
    ht_ecrd_t *cache = make_cache(capacity);
    fill(cache, capacity, UINT64_C(1000000000));
    uint64_t rejected = 0;
    uint64_t start = monotonic_ns();
    for (size_t i = 0; i < operations; ++i) {
        uint64_t key = (uint64_t)capacity + i;
        ht_ecrd_put_result_t result = put_after_miss(cache, key, 1);
        if (!ht_ecrd_put_result_is_admission_rejection(result)) abort();
        rejected += ht_ecrd_put_result_is_admission_rejection(result);
    }
    report("admission rejects", operations, monotonic_ns() - start, rejected);
    validate_and_destroy(cache);
}

static void bench_near_tie_rejections(size_t capacity, size_t operations) {
    ht_ecrd_t *cache = make_near_tie_cache(capacity);
    fill(cache, capacity, 16);
    uint64_t rejected = 0;
    uint64_t start = monotonic_ns();
    for (size_t i = 0; i < operations; ++i) {
        uint64_t key = (uint64_t)capacity + i;
        ht_ecrd_put_result_t result = put_after_miss(cache, key, 17);
        if (!ht_ecrd_put_result_is_admission_rejection(result)) abort();
        rejected += ht_ecrd_put_result_is_admission_rejection(result);
    }
    report("near-tie rejects", operations, monotonic_ns() - start, rejected);
    validate_and_destroy(cache);
}

static void bench_directory_churn(size_t capacity, size_t operations);

static void bench_byte_pressure(size_t capacity, size_t operations) {
    if (capacity < 2 || capacity > SIZE_MAX / 64) return;
    ht_ecrd_t *probe = make_cache(capacity);
    ht_ecrd_telemetry_snapshot_t stats;
    ht_ecrd_telemetry_snapshot(probe, &stats);
    size_t main_capacity = stats.main_capacity;
    validate_and_destroy(probe);
    ht_ecrd_t *cache = make_external_budget_cache(
        capacity, main_capacity * 64);
    for (size_t i = 0; i < main_capacity; ++i) {
        if (put_after_miss(cache, (uint64_t)i, 1) != HT_ECRD_PUT_OK)
            abort();
    }

    uint64_t accepted = 0;
    uint64_t start = monotonic_ns();
    for (size_t i = 0; i < operations; ++i) {
        uint64_t key = (uint64_t)capacity + i;
        ht_ecrd_put_result_t result = put_after_miss(
            cache, key, UINT64_C(1000000) + i);
        if (result != HT_ECRD_PUT_OK &&
            !ht_ecrd_put_result_is_admission_rejection(result))
            abort();
        accepted += result == HT_ECRD_PUT_OK;
    }
    report("byte-pressure plan", operations, monotonic_ns() - start,
           accepted);
    validate_and_destroy(cache);
}

static void bench_rescue_no_fit(size_t operations) {
    ht_ecrd_t *cache = make_external_budget_cache(2, 800);
    if (put_value_after_miss(cache, 1, 40, 0) != HT_ECRD_PUT_OK ||
        put_value_after_miss(cache, 2, 50, 150) != HT_ECRD_PUT_OK)
        abort();
    uint64_t victim_key = 1;
    if (!ht_ecrd_get(cache, &victim_key, sizeof(victim_key), 1, NULL) ||
        !ht_ecrd_get(cache, &victim_key, sizeof(victim_key), 1, NULL))
        abort();

    uint64_t attempts = 0;
    uint64_t trigger_key = 3;
    uint64_t start = monotonic_ns();
    for (size_t i = 0; i < operations; ++i) {
        if (i != 0 &&
            !ht_ecrd_get(cache, &victim_key, sizeof(victim_key), 1, NULL))
            abort();
        ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
        if (ht_ecrd_get(cache, &trigger_key, sizeof(trigger_key), 1,
                        &request))
            abort();
        bench_entry_t trigger = {trigger_key, trigger_key};
        ht_ecrd_value_t too_large = {
            .external_bytes = SIZE_MAX,
            .estimated_cost_reduction_ns = 1,
        };
        if (ht_ecrd_put(cache, &request, &trigger, sizeof(trigger),
                        &too_large, NULL) != HT_ECRD_PUT_TOO_LARGE)
            abort();
        attempts++;
    }
    report("rescue no-fit", operations, monotonic_ns() - start, attempts);
    validate_and_destroy(cache);
}

static void bench_mixed_fallback(size_t operations) {
    ht_ecrd_t *cache = make_external_budget_cache(17, 1600);
    uint64_t accepted = 0;
    uint64_t elapsed = 0;
    for (size_t iteration = 0; iteration < operations; ++iteration) {
        ht_ecrd_clear(cache);
        uint64_t base = (uint64_t)iteration * UINT64_C(32);
        for (size_t i = 0; i < 14; ++i) {
            size_t bytes = i == 1 ? 50 : i == 3 ? 200 : 0;
            uint64_t cost = i == 0 ? 1 : i == 1 ? 2 :
                i == 2 ? 3 : i == 3 ? 10 : 20;
            if (put_value_after_miss(cache, base + i, cost, bytes) !=
                HT_ECRD_PUT_OK)
                abort();
        }
        for (size_t i = 14; i < 17; ++i)
            if (put_value_after_miss(cache, base + i, 100, 0) !=
                HT_ECRD_PUT_OK)
                abort();

        uint64_t key = base + 17;
        ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
        if (ht_ecrd_get(cache, &key, sizeof(key), 1, &request)) abort();
        bench_entry_t entry = {.key = key, .value = key};
        ht_ecrd_value_t value = {
            .external_bytes = 0,
            .estimated_cost_reduction_ns = 50,
        };
        uint64_t start = monotonic_ns();
        ht_ecrd_put_result_t result = ht_ecrd_put(
            cache, &request, &entry, sizeof(entry), &value, NULL);
        elapsed += monotonic_ns() - start;
        if (result != HT_ECRD_PUT_OK) abort();
        accepted++;
    }
    report("mixed fallback", operations, elapsed, accepted);
    validate_and_destroy(cache);
}

static void bench_late_history_merge(size_t operations) {
    ht_ecrd_t *cache = make_cache(2);
    uint64_t merged = 0;
    uint64_t elapsed = 0;
    for (size_t i = 0; i < operations; ++i) {
        uint64_t key = (uint64_t)i;
        ht_ecrd_request_t first = HT_ECRD_REQUEST_INIT;
        ht_ecrd_request_t late = HT_ECRD_REQUEST_INIT;
        if (ht_ecrd_get(cache, &key, sizeof(key), 1, &first) ||
            ht_ecrd_get(cache, &key, sizeof(key), 1, &late))
            abort();
        ht_ecrd_abandon(cache, &late);
        bench_entry_t entry = {.key = key, .value = key};
        ht_ecrd_value_t value = {
            .external_bytes = 0,
            .estimated_cost_reduction_ns = 1000,
        };
        uint64_t start = monotonic_ns();
        ht_ecrd_put_result_t result = ht_ecrd_put(
            cache, &first, &entry, sizeof(entry), &value, NULL);
        elapsed += monotonic_ns() - start;
        if (result != HT_ECRD_PUT_OK ||
            !ht_ecrd_remove(cache, &key, sizeof(key), 1))
            abort();
        merged++;
    }
    report("late history merge", operations, elapsed, merged);
    validate_and_destroy(cache);
}

typedef struct {
    uint64_t requests;
    uint64_t hits;
    uint64_t admitted;
    uint64_t rejected;
    uint64_t rejected_main_protection;
    uint64_t rejected_final_loss;
    uint64_t rejected_work_bound;
    uint64_t rejected_no_feasible_plan;
    uint64_t rejected_zero_value;
    uint64_t rejected_too_large;
    uint64_t avoided_cost;
    uint64_t recomputation_cost;
    size_t charged_bytes;
    size_t policy_retained_bytes;
    size_t telemetry_overhead_bytes;
    size_t total_accounted_retained_bytes;
    size_t peak_bytes;
    uint64_t resident_directory_maintenance_runs;
    uint64_t history_directory_maintenance_runs;
    uint64_t estimator_absolute_error;
    uint64_t latency_histogram[64];
    uint64_t latency_samples;
    uint64_t latency_max_ns;
} policy_result_t;

static void record_policy_latency(policy_result_t *result, uint64_t ns) {
    unsigned bucket = 0;
    uint64_t scaled = ns;
    while (scaled > 1 && bucket < 63) {
        scaled >>= 1;
        bucket++;
    }
    result->latency_histogram[bucket]++;
    result->latency_samples++;
    if (ns > result->latency_max_ns) result->latency_max_ns = ns;
}

static uint64_t policy_latency_percentile(
    const policy_result_t *result, uint64_t percentile) {
    if (result->latency_samples == 0) return 0;
    uint64_t target =
        (result->latency_samples * percentile + 99) / 100;
    uint64_t seen = 0;
    for (unsigned bucket = 0; bucket < 64; ++bucket) {
        seen += result->latency_histogram[bucket];
        if (seen >= target)
            return bucket == 63
                ? UINT64_MAX
                : (UINT64_C(1) << (bucket + 1)) - 1;
    }
    return result->latency_max_ns;
}

static void capture_policy_memory(ht_ecrd_t *cache,
                                  policy_result_t *result) {
    ht_ecrd_telemetry_snapshot_t snapshot;
    if (!ht_ecrd_telemetry_snapshot(cache, &snapshot)) abort();
    result->charged_bytes = snapshot.policy_charged_bytes;
    result->policy_retained_bytes = snapshot.policy_retained_bytes;
    result->telemetry_overhead_bytes = snapshot.telemetry_overhead_bytes;
    result->total_accounted_retained_bytes =
        snapshot.total_accounted_retained_bytes;
    result->resident_directory_maintenance_runs =
        snapshot.resident_directory_maintenance_runs;
    result->history_directory_maintenance_runs =
        snapshot.history_directory_maintenance_runs;
    if (configured_mode == MODE_MEMORY)
        result->peak_bytes = ecrd_alloc_tracker_peak_bytes();
}

static uint64_t trace_random(uint64_t *state) {
    *state = *state * UINT64_C(6364136223846793005) +
        UINT64_C(1442695040888963407);
    return *state;
}

static void policy_request_observed(
    ht_ecrd_t *cache, uint64_t key, uint64_t generation,
    uint64_t actual_cost, uint64_t measured_cost,
    size_t external_bytes, policy_result_t *result) {
    uint64_t latency_start = configured_mode == MODE_LATENCY
        ? monotonic_ns() : 0;
    result->requests++;
    ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
    if (ht_ecrd_get(cache, &key, sizeof(key), generation, &request)) {
        result->hits++;
        result->avoided_cost += actual_cost;
        if (configured_mode == MODE_LATENCY)
            record_policy_latency(result, monotonic_ns() - latency_start);
        return;
    }
    result->recomputation_cost += actual_cost;
    uint64_t estimated_cost = measured_cost;
    result->estimator_absolute_error += estimated_cost >= actual_cost
        ? estimated_cost - actual_cost : actual_cost - estimated_cost;
    bench_entry_t entry = {.key = key, .value = key};
    ht_ecrd_value_t value = {
        .external_bytes = external_bytes,
        .estimated_cost_reduction_ns = estimated_cost,
    };
    ht_ecrd_put_result_t put = ht_ecrd_put(
        cache, &request, &entry, sizeof(entry), &value, NULL);
    if (put == HT_ECRD_PUT_OK) result->admitted++;
    else if (ht_ecrd_put_result_is_admission_rejection(put)) {
        result->rejected++;
        if (put == HT_ECRD_PUT_REJECTED_MAIN_PROTECTION)
            result->rejected_main_protection++;
        else if (put == HT_ECRD_PUT_REJECTED_FINAL_LOSS)
            result->rejected_final_loss++;
        else if (put == HT_ECRD_PUT_REJECTED_WORK_BOUND)
            result->rejected_work_bound++;
        else if (put == HT_ECRD_PUT_REJECTED_NO_FEASIBLE_PLAN)
            result->rejected_no_feasible_plan++;
        else if (put == HT_ECRD_PUT_REJECTED_ZERO_VALUE)
            result->rejected_zero_value++;
        else if (put == HT_ECRD_PUT_TOO_LARGE)
            result->rejected_too_large++;
        else
            abort();
    } else
        abort();
    if (configured_mode == MODE_LATENCY)
        record_policy_latency(result, monotonic_ns() - latency_start);
}

static void policy_request(ht_ecrd_t *cache, uint64_t key,
                           uint64_t generation, uint64_t cost,
                           size_t external_bytes,
                           policy_result_t *result) {
    policy_request_observed(cache, key, generation, cost, cost,
                            external_bytes, result);
}

static void report_policy(const char *name, const policy_result_t *result,
                          uint64_t elapsed) {
    if (!output_enabled) return;
    double ns_per_operation =
        (double)elapsed / (double)result->requests;
    uint64_t p50 = policy_latency_percentile(result, 50);
    uint64_t p95 = policy_latency_percentile(result, 95);
    uint64_t p99 = policy_latency_percentile(result, 99);
    printf("[trial %zu] %-18s %-20s %9.2f ns/op  hits=%" PRIu64
           " avoided=%" PRIu64 " recompute=%" PRIu64
           " admit=%" PRIu64 " reject=%" PRIu64
           " [main=%" PRIu64 " loss=%" PRIu64 " work=%" PRIu64
           " infeasible=%" PRIu64 " zero=%" PRIu64
           " too-large=%" PRIu64
           "] memory=%zu/%zu peak=%zu maintenance=%" PRIu64
           "/%" PRIu64
           " latency=%" PRIu64
           "/%" PRIu64 "/%" PRIu64 "/%" PRIu64
           " estimator-error=%" PRIu64 "\n",
           current_trial, configured_variant, name, ns_per_operation,
           result->hits,
           result->avoided_cost, result->recomputation_cost,
           result->admitted, result->rejected,
           result->rejected_main_protection,
           result->rejected_final_loss, result->rejected_work_bound,
           result->rejected_no_feasible_plan,
           result->rejected_zero_value,
           result->rejected_too_large,
           result->total_accounted_retained_bytes,
           result->charged_bytes, result->peak_bytes,
           result->resident_directory_maintenance_runs,
           result->history_directory_maintenance_runs,
           p50, p95, p99, result->latency_max_ns,
           result->estimator_absolute_error);
}

static void bench_directory_churn(size_t capacity, size_t operations) {
    size_t history_scratch_capacity = capacity / 2 + (capacity & 1U);
    uint64_t *keys = malloc(capacity * sizeof(*keys));
    ht_ecrd_request_t *requests = calloc(
        history_scratch_capacity, sizeof(*requests));
    if (!keys || !requests) abort();
    ht_ecrd_t *cache = make_cache(capacity);
    ht_ecrd_telemetry_snapshot_t stats;
    if (!ht_ecrd_telemetry_snapshot(cache, &stats)) abort();
    size_t live = stats.main_capacity;
    size_t history_capacity = stats.nonresident_history_capacity;
    if (history_capacity > history_scratch_capacity) abort();
    fill(cache, live, 1);
    for (size_t i = 0; i < live; ++i) keys[i] = (uint64_t)i;
    uint64_t next_key = (uint64_t)capacity;
    policy_result_t result = {0};
    uint64_t start = monotonic_ns();
    for (size_t i = 0; i < operations; ++i) {
        uint64_t latency_start = configured_mode == MODE_LATENCY
            ? monotonic_ns() : 0;
        size_t slot = i % live;
        uint64_t old_key = keys[slot];
        if (!ht_ecrd_remove(cache, &old_key, sizeof(old_key), 1)) abort();
        ht_ecrd_put_result_t put = put_after_miss(cache, next_key, 1);
        if (put != HT_ECRD_PUT_OK) abort();
        keys[slot] = next_key++;
        result.requests++;
        result.admitted++;
        if (configured_mode == MODE_LATENCY)
            record_policy_latency(
                &result, monotonic_ns() - latency_start);
    }
    if ((configured_bench_options.disabled_features &
         HT_ECRD_BENCH_DISABLE_HISTORY) == 0) {
        uint64_t history_base = UINT64_C(0x4000000000000000);
        size_t history_churn = history_capacity * 4;
        for (size_t i = 0; i < history_churn; ++i) {
            uint64_t latency_start = configured_mode == MODE_LATENCY
                ? monotonic_ns() : 0;
            ht_ecrd_put_result_t put = put_value_after_miss(
                cache, history_base + i, 1, SIZE_MAX);
            if (put != HT_ECRD_PUT_TOO_LARGE) abort();
            result.requests++;
            result.rejected++;
            result.rejected_too_large++;
            if (configured_mode == MODE_LATENCY)
                record_policy_latency(
                    &result, monotonic_ns() - latency_start);
        }
        for (size_t i = 0; i < history_capacity; ++i) {
            uint64_t latency_start = configured_mode == MODE_LATENCY
                ? monotonic_ns() : 0;
            uint64_t key = history_base + history_churn - history_capacity + i;
            requests[i] = (ht_ecrd_request_t)HT_ECRD_REQUEST_INIT;
            if (ht_ecrd_get(cache, &key, sizeof(key), 1, &requests[i]) ||
                requests[i].history_origin == HT_ECRD_HISTORY_NONE)
                abort();
            result.requests++;
            if (configured_mode == MODE_LATENCY)
                record_policy_latency(
                    &result, monotonic_ns() - latency_start);
        }
        for (size_t i = 0; i < history_capacity; ++i) {
            uint64_t latency_start = configured_mode == MODE_LATENCY
                ? monotonic_ns() : 0;
            if (!ht_ecrd_abandon(cache, &requests[i])) abort();
            result.requests++;
            if (configured_mode == MODE_LATENCY)
                record_policy_latency(
                    &result, monotonic_ns() - latency_start);
        }
    }
    uint64_t elapsed = monotonic_ns() - start;
    capture_policy_memory(cache, &result);
    /* Natural churn need not trigger outer maintenance: the directory may
     * reclaim tombstones incrementally. Forced maintenance is covered by
     * dedicated tests, not by changing the timed workload. */
    if (!ht_ecrd_telemetry_snapshot(cache, &stats) ||
        stats.internal_errors != 0 || stats.entries != live ||
        stats.main_entries != live || stats.victim_entries != 0) {
        fprintf(stderr, "directory churn did not preserve resident state\n");
        abort();
    }
    report_policy("ecrd directory maintenance", &result, elapsed);
    /* Check reachability and payloads after capturing every reported metric;
     * these validation lookups must not enter the measured trace. */
    for (size_t i = 0; i < live; ++i) {
        const bench_entry_t *entry = ht_ecrd_get(
            cache, &keys[i], sizeof(keys[i]), 1, NULL);
        if (!entry || entry->key != keys[i] || entry->value != keys[i]) {
            fprintf(stderr, "directory churn lost an expected resident\n");
            abort();
        }
    }
    free(keys);
    free(requests);
    validate_and_destroy(cache);
}

typedef struct {
    uint64_t key;
    uint64_t generation;
    uint64_t cost;
    uint64_t measured_cost;
    size_t external_bytes;
} policy_event_t;

static policy_event_t *allocate_events(size_t operations) {
    if (operations > SIZE_MAX / sizeof(policy_event_t)) abort();
    policy_event_t *events = calloc(operations, sizeof(*events));
    if (!events) abort();
    return events;
}

static uint64_t run_ecrd_events(ht_ecrd_t *cache,
                                const policy_event_t *events,
                                size_t operations, uint64_t *generation,
                                policy_result_t *result) {
    uint64_t start = monotonic_ns();
    for (size_t i = 0; i < operations; ++i) {
        if (*generation != 0 && events[i].generation != *generation &&
            !ht_ecrd_advance_generation(cache, events[i].generation))
            abort();
        *generation = events[i].generation;
        policy_request_observed(
            cache, events[i].key, events[i].generation, events[i].cost,
            events[i].measured_cost != 0
                ? events[i].measured_cost : events[i].cost,
            events[i].external_bytes != 0 ? events[i].external_bytes : 64,
            result);
    }
    return monotonic_ns() - start;
}

static void bench_policy_events(const char *name, size_t capacity,
                                const policy_event_t *events,
                                size_t operations) {
    ht_ecrd_t *ecrd = make_cache(capacity);
    policy_result_t ecrd_result = {0};
    uint64_t ecrd_generation = 0;
    uint64_t ecrd_elapsed = run_ecrd_events(
        ecrd, events, operations, &ecrd_generation, &ecrd_result);
    capture_policy_memory(ecrd, &ecrd_result);
    char ecrd_name[64];
    (void)snprintf(ecrd_name, sizeof(ecrd_name), "ecrd %s", name);
    report_policy(ecrd_name, &ecrd_result, ecrd_elapsed);
    validate_and_destroy(ecrd);
}

static void bench_hot_set(size_t capacity, size_t operations) {
    policy_event_t *events = allocate_events(operations);
    size_t hot = capacity / 4;
    if (hot == 0) hot = 1;
    size_t cold = capacity * 3;
    if (cold == 0) cold = 1;
    uint64_t random = configured_seed;
    for (size_t i = 0; i < operations; ++i) {
        uint64_t draw = trace_random(&random);
        events[i].key = draw % 10 < 8
            ? (draw >> 8) % hot
            : (uint64_t)hot + (draw >> 8) % cold;
        events[i].generation = 1;
        events[i].cost = UINT64_C(1000) + events[i].key % 7 * 100;
    }
    bench_policy_events("hot set", capacity, events, operations);
    free(events);
}

static void bench_phase_change(size_t capacity, size_t operations) {
    if (operations < 2) return;
    policy_event_t *events = allocate_events(operations);
    size_t hot = capacity / 2;
    if (hot == 0) hot = 1;
    size_t first_phase = operations / 2;
    for (size_t i = 0; i < operations; ++i) {
        events[i] = (policy_event_t){
            .key = i < first_phase
                ? (uint64_t)(i % hot)
                : (uint64_t)hot + (uint64_t)(i % hot),
            .generation = 1,
            .cost = 1000,
        };
    }

    ht_ecrd_t *ecrd = make_cache(capacity);
    policy_result_t ecrd_old = {0}, ecrd_new = {0};
    uint64_t ecrd_generation = 0;
    uint64_t ecrd_old_elapsed = run_ecrd_events(
        ecrd, events, first_phase, &ecrd_generation, &ecrd_old);
    capture_policy_memory(ecrd, &ecrd_old);
    uint64_t ecrd_new_elapsed = run_ecrd_events(
        ecrd, events + first_phase, operations - first_phase,
        &ecrd_generation, &ecrd_new);
    capture_policy_memory(ecrd, &ecrd_new);
    report_policy("ecrd phase old", &ecrd_old, ecrd_old_elapsed);
    report_policy("ecrd phase new", &ecrd_new, ecrd_new_elapsed);
    validate_and_destroy(ecrd);
    free(events);
}

static void bench_scan_pollution(size_t capacity, size_t operations) {
    policy_event_t *events = allocate_events(operations);
    size_t hot = capacity / 2;
    if (hot == 0) hot = 1;
    for (size_t i = 0; i < operations; ++i) {
        bool scan = i % 10 == 0;
        events[i].key = scan
            ? (uint64_t)capacity + i / 10
            : (uint64_t)(i % hot);
        events[i].generation = 1;
        events[i].cost = scan ? 10 : 1000;
    }
    bench_policy_events("scan", capacity, events, operations);
    free(events);
}

static void bench_cost_skew(size_t capacity, size_t operations) {
    policy_event_t *events = allocate_events(operations);
    size_t expensive = capacity / 4;
    if (expensive == 0) expensive = 1;
    for (size_t i = 0; i < operations; ++i) {
        bool expensive_request = i % 16 == 0;
        events[i] = (policy_event_t){
            .key = expensive_request
                ? (uint64_t)capacity + (uint64_t)(i / 16 % expensive)
                : (uint64_t)(i % capacity),
            .generation = 1,
            .cost = expensive_request ? UINT64_C(100000) : 100,
        };
    }
    bench_policy_events("cost skew", capacity, events, operations);
    free(events);
}

static void bench_timing_noise(size_t capacity, size_t operations) {
    policy_event_t *events = allocate_events(operations);
    uint64_t random = configured_seed;
    size_t keys = capacity * 2U;
    if (keys == 0) keys = 1;
    for (size_t i = 0; i < operations; ++i) {
        uint64_t draw = trace_random(&random);
        uint64_t key = draw % keys;
        uint64_t actual = key % 8U == 0 ? UINT64_C(100000) : 1000;
        int64_t noise = (int64_t)((draw >> 32) % 801U) - 400;
        uint64_t measured = noise < 0 && (uint64_t)(-noise) >= actual
            ? 1 : (uint64_t)((int64_t)actual + noise);
        events[i] = (policy_event_t){
            .key = key,
            .generation = 1,
            .cost = actual,
            .measured_cost = measured,
        };
    }
    bench_policy_events("timing noise", capacity, events, operations);
    free(events);
}

static void bench_cost_size(size_t capacity, size_t operations) {
    policy_event_t *events = allocate_events(operations);
    size_t keys = capacity * 2U;
    if (keys == 0) keys = 1;
    for (size_t i = 0; i < operations; ++i) {
        size_t bytes = (size_t)1U << (i % 8U);
        events[i] = (policy_event_t){
            .key = (uint64_t)(i % keys),
            .generation = 1,
            .cost = (uint64_t)bytes * 100U,
            .external_bytes = bytes,
        };
    }
    bench_policy_events("cost size", capacity, events, operations);
    free(events);
}

static void trace_mixed_resources(size_t capacity, size_t operations) {
    if (capacity > SIZE_MAX / 256) return;
    ht_ecrd_t *cache = make_external_budget_cache(
        capacity, capacity * 256);
    static const size_t bytes[] = {16, 64, 512, 4096};
    static const uint64_t costs[] = {100, 10000, 1000, 100000};
    size_t universe = capacity * 4;
    if (universe == 0) universe = 1;
    uint64_t random = configured_seed ^ UINT64_C(0x4b82338ba8b60716);
    policy_result_t result = {0};
    uint64_t start = monotonic_ns();
    for (size_t i = 0; i < operations; ++i) {
        uint64_t key = trace_random(&random) % universe;
        size_t class_id = (size_t)(key & 3U);
        policy_request(cache, key, 1, costs[class_id], bytes[class_id],
                       &result);
    }
    capture_policy_memory(cache, &result);
    report_policy("policy mixed", &result, monotonic_ns() - start);
    validate_and_destroy(cache);
}

static void bench_generations(size_t capacity, size_t operations) {
    policy_event_t *events = allocate_events(operations);
    size_t hot = capacity / 2;
    if (hot == 0) hot = 1;
    size_t phase = operations / 8;
    if (phase == 0) phase = 1;
    for (size_t i = 0; i < operations; ++i) {
        events[i] = (policy_event_t){
            .key = (uint64_t)(i % hot),
            .generation = 1 + (uint64_t)(i / phase),
            .cost = 1000,
        };
    }
    bench_policy_events("generations", capacity, events, operations);
    free(events);
}

static void bench_evidence_shift(size_t capacity, size_t operations) {
    if (operations < 4) return;
    ht_ecrd_t *cache = make_cache(capacity);
    policy_result_t result = {0};
    uint64_t start = monotonic_ns();
    policy_request(cache, 1, 1, 1000, 64, &result);
    size_t quiet = operations / 2;
    for (size_t i = 1; i < quiet; ++i)
        policy_request(cache, UINT64_C(1000000) + i, 1, 1, 64, &result);
    for (size_t i = quiet; i < operations; ++i)
        policy_request(cache, 1, 1, 1000, 64, &result);
    capture_policy_memory(cache, &result);
    report_policy("ecrd evidence shift", &result, monotonic_ns() - start);
    validate_and_destroy(cache);
}

static void bench_evidence_decay(size_t capacity, size_t operations) {
    if (capacity < 2 || operations < 2) return;
    ht_ecrd_t *cache = make_cache(capacity);
    policy_result_t result = {0};
    uint64_t start = monotonic_ns();
    policy_request(cache, 1, 1, 1, 0, &result);

    uint64_t sparse_key = UINT64_C(0xd3ca7);
    ht_ecrd_request_t sparse = HT_ECRD_REQUEST_INIT;
    result.requests++;
    if (ht_ecrd_get(cache, &sparse_key, sizeof(sparse_key), 1, &sparse) ||
        !ht_ecrd_abandon(cache, &sparse))
        abort();
    result.recomputation_cost += 1000;

    for (size_t i = 1; i < operations; ++i) {
        policy_request(cache, 1, 1, 1, 0, &result);
        if ((i & (i - 1)) != 0) continue;
        sparse = (ht_ecrd_request_t)HT_ECRD_REQUEST_INIT;
        result.requests++;
        if (ht_ecrd_get(cache, &sparse_key, sizeof(sparse_key), 1,
                        &sparse) ||
            !ht_ecrd_abandon(cache, &sparse))
            abort();
        result.recomputation_cost += 1000;
    }
    capture_policy_memory(cache, &result);
    report_policy("ecrd evidence decay", &result,
                  monotonic_ns() - start);
    validate_and_destroy(cache);
}

static void bench_direct_weak_reuse(size_t capacity, size_t operations) {
    if (capacity < 2) return;
    ht_ecrd_t *cache = make_cache(capacity);
    ht_ecrd_telemetry_snapshot_t snapshot;
    ht_ecrd_telemetry_snapshot(cache, &snapshot);
    for (size_t i = 0; i < snapshot.main_capacity; ++i)
        if (put_after_miss(cache, (uint64_t)i, UINT64_C(1000000)) !=
            HT_ECRD_PUT_OK)
            abort();
    policy_result_t result = {0};
    uint64_t weak_key = UINT64_C(0xf00dbeef);
    uint64_t start = monotonic_ns();
    for (size_t i = 0; i < operations; ++i)
        policy_request(cache, weak_key, 1, 1, 0, &result);
    capture_policy_memory(cache, &result);
    report_policy("ecrd direct weak", &result, monotonic_ns() - start);
    validate_and_destroy(cache);
}

static void bench_residency_first_admission(size_t operations) {
    (void)operations;
    if ((configured_bench_options.disabled_features &
         HT_ECRD_BENCH_DISABLE_VICTIM) != 0)
        return;
    uint64_t accepted = 0;
    uint64_t start = monotonic_ns();
    ht_ecrd_t *cache = make_cache(2);
    if (put_value_after_miss(cache, 1, 1, 0) != HT_ECRD_PUT_OK ||
        put_value_after_miss(cache, 2, 100, 0) != HT_ECRD_PUT_OK)
        abort();
    ht_ecrd_put_result_t result = put_value_after_miss(cache, 3, 10, 0);
    bool victim_target_disabled =
        (configured_bench_options.disabled_features &
         HT_ECRD_BENCH_DISABLE_VICTIM_TARGET) != 0;
    if (victim_target_disabled) {
        if (result != HT_ECRD_PUT_REJECTED_MAIN_PROTECTION) abort();
    } else {
        if (result != HT_ECRD_PUT_OK) abort();
        uint64_t main_key = 2, old_victim_key = 1, candidate_key = 3;
        if (!ht_ecrd_get(cache, &main_key, sizeof(main_key), 1, NULL) ||
            ht_ecrd_get(cache, &old_victim_key,
                        sizeof(old_victim_key), 1, NULL) ||
            !ht_ecrd_get(cache, &candidate_key,
                         sizeof(candidate_key), 1, NULL))
            abort();
        accepted++;
    }
    validate_and_destroy(cache);
    report("residency first", 1, monotonic_ns() - start, accepted);
}

static void run_workloads(size_t operations, size_t capacity) {
#define RUN_WORKLOAD(name, call)                                               \
    do {                                                                        \
        if (!configured_workload ||                                             \
            strcmp(configured_workload, (name)) == 0)                          \
            call;                                                               \
    } while (0)
    RUN_WORKLOAD("hits", bench_hits(capacity, operations));
    RUN_WORKLOAD("token-hits", bench_hits_with_token(capacity, operations));
    RUN_WORKLOAD("victim-hits", bench_victim_hits(capacity, operations));
    RUN_WORKLOAD("admissions", bench_admissions(capacity, operations));
    RUN_WORKLOAD("free-main",
                 bench_free_main_admissions(capacity, operations));
    RUN_WORKLOAD("one-drop", bench_one_drop_admissions(operations));
    RUN_WORKLOAD("rejections", bench_rejections(capacity, operations));
    RUN_WORKLOAD("near-tie", bench_near_tie_rejections(capacity, operations));
    RUN_WORKLOAD("byte-pressure", bench_byte_pressure(capacity, operations));
    RUN_WORKLOAD("rescue-no-fit", bench_rescue_no_fit(operations));
    RUN_WORKLOAD("mixed-fallback", bench_mixed_fallback(operations));
    RUN_WORKLOAD("late-history", bench_late_history_merge(operations));
    RUN_WORKLOAD("directory-churn",
                 bench_directory_churn(capacity, operations));
    RUN_WORKLOAD("lifecycle", bench_lifecycle(capacity, operations));
    if (capacity <= SIZE_MAX / 4) {
        RUN_WORKLOAD("hot-set", bench_hot_set(capacity, operations));
        RUN_WORKLOAD("phase-change", bench_phase_change(capacity, operations));
        RUN_WORKLOAD("scan", bench_scan_pollution(capacity, operations));
        RUN_WORKLOAD("cost-skew", bench_cost_skew(capacity, operations));
        RUN_WORKLOAD("timing-noise",
                     bench_timing_noise(capacity, operations));
        RUN_WORKLOAD("cost-size", bench_cost_size(capacity, operations));
        RUN_WORKLOAD("mixed-resources",
                     trace_mixed_resources(capacity, operations));
        RUN_WORKLOAD("generations", bench_generations(capacity, operations));
        RUN_WORKLOAD("evidence-shift",
                     bench_evidence_shift(capacity, operations));
        RUN_WORKLOAD("evidence-decay",
                     bench_evidence_decay(capacity, operations));
        RUN_WORKLOAD("direct-weak",
                     bench_direct_weak_reuse(capacity, operations));
        RUN_WORKLOAD("residency-first",
                     bench_residency_first_admission(operations));
    }
#undef RUN_WORKLOAD
}

static bool parse_size(const char *text, size_t *value) {
    char *end = NULL;
    errno = 0;
    unsigned long long parsed = strtoull(text, &end, 0);
    if (errno != 0 || !end || *end != '\0' || end == text ||
        parsed > SIZE_MAX)
        return false;
    *value = (size_t)parsed;
    return true;
}

static bool parse_u64(const char *text, uint64_t *value) {
    char *end = NULL;
    errno = 0;
    unsigned long long parsed = strtoull(text, &end, 0);
    if (errno != 0 || !end || *end != '\0' || end == text) return false;
    *value = (uint64_t)parsed;
    return true;
}

static bool select_variant(const char *name) {
    configured_bench_options = (ht_ecrd_bench_options_t){0};
    configured_steps = configured_scores = configured_batches =
        configured_affected_entries = 0;
    configured_variant = name;
    if (strcmp(name, "default") == 0) return true;
    if (strcmp(name, "no-victim") == 0) {
        configured_bench_options.disabled_features =
            HT_ECRD_BENCH_DISABLE_VICTIM;
        return true;
    }
    if (strcmp(name, "no-history") == 0) {
        configured_bench_options.disabled_features =
            HT_ECRD_BENCH_DISABLE_HISTORY;
        return true;
    }
    if (strcmp(name, "no-victim-target") == 0) {
        configured_bench_options.disabled_features =
            HT_ECRD_BENCH_DISABLE_VICTIM_TARGET;
        return true;
    }
    if (strcmp(name, "rescue-guaranteed") == 0) {
        configured_bench_options.rescue_policy =
            HT_ECRD_BENCH_RESCUE_GUARANTEED_ONCE;
        return true;
    }
    if (strcmp(name, "generation-reset") == 0) {
        configured_bench_options.generation_demand_policy =
            HT_ECRD_BENCH_GENERATION_RESET_DEMAND;
        return true;
    }
    if (strcmp(name, "selection-low") == 0) {
        configured_steps = 4;
        configured_scores = 4;
        configured_batches = 2;
        configured_affected_entries = 4;
        return true;
    }
    if (strcmp(name, "selection-high") == 0) {
        configured_steps = 64;
        configured_scores = 64;
        configured_batches = 8;
        configured_affected_entries = 16;
        return true;
    }
    return false;
}

static bool workload_is_known(const char *name) {
    static const char *const names[] = {
        "hits", "token-hits", "victim-hits", "admissions",
        "rejections", "near-tie", "byte-pressure", "rescue-no-fit",
        "mixed-fallback", "late-history", "directory-churn", "lifecycle",
        "hot-set", "phase-change", "scan", "cost-skew", "timing-noise",
        "cost-size",
        "mixed-resources", "generations", "free-main", "one-drop",
        "evidence-shift", "evidence-decay",
        "direct-weak",
        "residency-first",
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i)
        if (strcmp(name, names[i]) == 0) return true;
    return false;
}

static void usage(const char *program) {
    fprintf(stderr,
            "usage: %s [--operations N] [--capacity N] [--trials N] "
            "[--warmup N] [--seed N] [--variant NAME|--matrix] "
            "[--workload NAME] "
            "[--mode throughput|latency|memory] [--verify]\n",
            program);
}

int main(int argc, char **argv) {
    size_t operations = 100000;
    size_t capacity = 4096;
    size_t trials = 5;
    size_t warmups = 1;
    bool verify = false;
    bool matrix = false;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--verify") == 0) {
            verify = true;
        } else if (strcmp(argv[i], "--matrix") == 0) {
            matrix = true;
        } else if (strcmp(argv[i], "--variant") == 0 && i + 1 < argc) {
            if (!select_variant(argv[++i])) return 2;
        } else if (strcmp(argv[i], "--workload") == 0 && i + 1 < argc) {
            configured_workload = argv[++i];
            if (!workload_is_known(configured_workload)) return 2;
        } else if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
            const char *mode = argv[++i];
            if (strcmp(mode, "throughput") == 0)
                configured_mode = MODE_THROUGHPUT;
            else if (strcmp(mode, "latency") == 0)
                configured_mode = MODE_LATENCY;
            else if (strcmp(mode, "memory") == 0)
                configured_mode = MODE_MEMORY;
            else
                return 2;
        } else if (strcmp(argv[i], "--operations") == 0 && i + 1 < argc) {
            if (!parse_size(argv[++i], &operations)) return 2;
        } else if (strcmp(argv[i], "--capacity") == 0 && i + 1 < argc) {
            if (!parse_size(argv[++i], &capacity)) return 2;
        } else if (strcmp(argv[i], "--trials") == 0 && i + 1 < argc) {
            if (!parse_size(argv[++i], &trials)) return 2;
        } else if (strcmp(argv[i], "--warmup") == 0 && i + 1 < argc) {
            if (!parse_size(argv[++i], &warmups)) return 2;
        } else if (strcmp(argv[i], "--seed") == 0 && i + 1 < argc) {
            if (!parse_u64(argv[++i], &configured_seed)) return 2;
        } else if (strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            usage(argv[0]);
            return 2;
        }
    }
    if (verify) {
        trials = 1;
        warmups = 0;
        output_enabled = false;
    }
    if (operations == 0 || capacity == 0 || trials == 0) return 2;
    configured_capacity = capacity;
    static const char *const variants[] = {
        "default", "no-victim", "no-history", "no-victim-target",
        "rescue-guaranteed", "generation-reset",
        "selection-low", "selection-high",
    };
    size_t variant_count = matrix
        ? sizeof(variants) / sizeof(variants[0]) : 1;
    const char *single_variant = configured_variant;
    for (size_t variant = 0; variant < variant_count; ++variant) {
        if (!select_variant(matrix ? variants[variant] : single_variant))
            return 2;
        output_enabled = false;
        for (size_t warmup = 0; warmup < warmups; ++warmup) {
            current_trial = warmup;
            run_workloads(operations, capacity);
        }
        output_enabled = !verify;
        for (current_trial = 1; current_trial <= trials; ++current_trial)
            run_workloads(operations, capacity);
    }
    return 0;
}
