#if (defined(ECRD_TEST_NO_TELEMETRY) + \
     defined(ECRD_TEST_POLICY_DIGEST) + \
     defined(ECRD_TEST_TELEMETRY_FIXTURE) + \
     defined(ECRD_TEST_REQUEST_ABI_CALLER) + \
     defined(ECRD_TEST_REQUEST_ABI_LIBRARY)) != 1
#error "select exactly one E-CRD mode-test mode"
#endif

#if defined(ECRD_TEST_NO_TELEMETRY)
#include "draugr/ht_ecrd.h"
#include "ecrd_test_support.h"

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

typedef ecrd_test_u64_entry_t entry_t;

static ht_ecrd_put_result_t put_entry(ht_ecrd_t *cache, uint64_t key,
                                      uint64_t generation, size_t bytes,
                                      uint64_t cost) {
    ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &key, sizeof(key), generation, &request));
    entry_t entry = {.key = key, .value = key * 10};
    ht_ecrd_value_t value = {
        .external_bytes = bytes,
        .estimated_cost_reduction_ns = cost,
    };
    return ht_ecrd_put(cache, &request, &entry, sizeof(entry), &value, NULL);
}

static void test_accounting_release(void) {
    ht_ecrd_config_t config = {
        .capacity = 1, .entry_size = sizeof(entry_t), .max_bytes = 65536,
        .hash_fn = ecrd_test_u64_hash,
    };
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);
    ht_ecrd_accounting_t fresh, current;
    memset(&current, 0xa5, sizeof(current));
    unsigned char saved[sizeof(current)];
    memcpy(saved, &current, sizeof(saved));
    assert(!ht_ecrd_accounting(NULL, &current));
    assert(memcmp(saved, &current, sizeof(saved)) == 0);
    assert(!ht_ecrd_accounting(cache, NULL));
    assert(!ht_ecrd_accounting(NULL, NULL));
    assert(ht_ecrd_accounting(cache, &fresh));
    assert(fresh.entries == 0 && fresh.external_resident_bytes == 0);
    assert(fresh.internal_retained_bytes > 0);
    assert(fresh.total_accounted_retained_bytes == fresh.internal_retained_bytes);
    assert(fresh.internal_retained_bytes <= fresh.policy_charged_bytes);

    uint64_t key = 1;
    ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &request));
    unsigned char token[sizeof(request)];
    memcpy(token, &request, sizeof(token));
    for (unsigned i = 0; i < 3; ++i) {
        assert(ht_ecrd_accounting(cache, &current));
        assert(current.entries == 0);
    }
    assert(memcmp(token, &request, sizeof(token)) == 0);
    uint64_t other = 99;
    ht_ecrd_request_t next = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &other, sizeof(other), 1, &next));
    assert(next.request_sequence == request.request_sequence + 1);
    assert(ht_ecrd_abandon(cache, &next));
    entry_t entry = {.key = key};
    ht_ecrd_value_t value = {.external_bytes = 17,
        .estimated_cost_reduction_ns = 1};
    assert(ht_ecrd_put(cache, &request, &entry, sizeof(entry), &value, NULL) ==
           HT_ECRD_PUT_OK);
    assert(ht_ecrd_accounting(cache, &current));
    assert(current.entries == 1 && current.external_resident_bytes == 17);
    assert(current.internal_retained_bytes == fresh.internal_retained_bytes);
    assert(current.policy_charged_bytes == fresh.policy_charged_bytes + 17);
    assert(current.total_accounted_retained_bytes == fresh.internal_retained_bytes + 17);
    /* No physical external allocation is needed to test the caller's charge. */
    assert(put_entry(cache, 2, 1, 31, UINT64_MAX) == HT_ECRD_PUT_OK);
    assert(ht_ecrd_accounting(cache, &current));
    assert(current.entries == 1 && current.external_resident_bytes == 31);
    key = 2;
    assert(ht_ecrd_remove(cache, &key, sizeof(key), 1));
    assert(ht_ecrd_accounting(cache, &current));
    assert(current.entries == 0 && current.external_resident_bytes == 0);
    assert(put_entry(cache, 3, 1, 41, 100) == HT_ECRD_PUT_OK);
    assert(ht_ecrd_advance_generation(cache, 2));
    assert(ht_ecrd_accounting(cache, &current));
    assert(current.entries == 0 && current.external_resident_bytes == 0);
    assert(current.internal_retained_bytes == fresh.internal_retained_bytes);
    assert(put_entry(cache, 4, 2, 53, 100) == HT_ECRD_PUT_OK);
    ht_ecrd_clear(cache);
    assert(ht_ecrd_accounting(cache, &current));
    assert(current.entries == 0 && current.external_resident_bytes == 0);
    assert(current.total_accounted_retained_bytes == fresh.internal_retained_bytes);
    ht_ecrd_destroy(cache); /* No snapshot is legal after destruction. */
}

/* The same public validation contract must hold with and without telemetry. */
static void test_invalid_tokens(const ht_ecrd_config_t *config) {
    for (unsigned stale = 0; stale < 3; ++stale) {
        for (unsigned field = 0; field < 5; ++field) {
            ht_ecrd_t *cache = ht_ecrd_create(config);
            assert(cache);
            uint64_t key = 100;
            ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
            assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &request));
            if (stale == 1) assert(ht_ecrd_advance_generation(cache, 2));
            if (stale == 2) ht_ecrd_clear(cache);
            ht_ecrd_request_t valid = request;
            switch (field) {
            case 0: request.request_epoch = 0; break;
            case 1: request.demand_epoch = 0; break;
            case 2: request.request_sequence = 0; break;
            case 3: request.demand_event_mass = 0; break;
            case 4: request.demand_event_mass = UINT32_MAX; break;
            }
            unsigned char malformed_request[sizeof(request)];
            memcpy(malformed_request, &request, sizeof(malformed_request));
            assert(!ht_ecrd_abandon(cache, &request));
            assert(memcmp(&request, malformed_request,
                          sizeof(malformed_request)) == 0);
            entry_t candidate = {.key = key};
            ht_ecrd_value_t value = {.estimated_cost_reduction_ns = 100};
            void *stored = &candidate;
            assert(ht_ecrd_put(cache, &request, &candidate, sizeof(candidate),
                               &value, &stored) == HT_ECRD_PUT_INVALID);
            assert(stored == NULL);
            assert(memcmp(&request, malformed_request,
                          sizeof(malformed_request)) == 0);
            request = valid;
            assert(ht_ecrd_abandon(cache, &request));
            assert(request.kind == HT_ECRD_REQUEST_CONSUMED);
            ht_ecrd_destroy(cache);
        }
    }
}

int main(void) {
    ht_ecrd_config_t config = {
        .capacity = 8,
        .entry_size = sizeof(entry_t),
        .max_bytes = 65536,
        .eviction_sample_steps = 8,
        .eviction_sample_scores = 8,
        .max_selection_batches = 8,
        .max_affected_entries_per_admission = 8,
        .hash_fn = ecrd_test_u64_hash,
        .eq_fn = ecrd_test_u64_entry_equal,
    };
    test_accounting_release();
    test_invalid_tokens(&config);
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);
    for (uint64_t key = 1; key <= 8; ++key)
        assert(put_entry(cache, key, 1, key & 1U ? 0 : 8, key) ==
               HT_ECRD_PUT_OK);
    for (uint64_t key = 1; key <= 8; ++key) {
        entry_t *entry = ht_ecrd_get(cache, &key, sizeof(key), 1, NULL);
        assert(entry && entry->value == key * 10);
    }

    uint64_t absent = 100;
    ht_ecrd_request_t first = HT_ECRD_REQUEST_INIT;
    ht_ecrd_request_t late = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &absent, sizeof(absent), 1, &first));
    assert(!ht_ecrd_get(cache, &absent, sizeof(absent), 1, &late));
    assert(ht_ecrd_abandon(cache, &late));
    entry_t candidate = {.key = absent, .value = 1000};
    ht_ecrd_value_t candidate_value = {
        .estimated_cost_reduction_ns = UINT64_MAX,
    };
    ht_ecrd_put_result_t result = ht_ecrd_put(
        cache, &first, &candidate, sizeof(candidate), &candidate_value, NULL);
    assert(result == HT_ECRD_PUT_OK || result == HT_ECRD_PUT_REJECTED_MAIN_PROTECTION);
    assert(first.kind == HT_ECRD_REQUEST_CONSUMED);

    ht_ecrd_request_t stale = HT_ECRD_REQUEST_INIT;
    uint64_t missing = 200;
    assert(!ht_ecrd_get(cache, &missing, sizeof(missing), 1, &stale));
    assert(ht_ecrd_advance_generation(cache, 2));
    entry_t stale_entry = {.key = missing, .value = missing};
    assert(ht_ecrd_put(cache, &stale, &stale_entry, sizeof(stale_entry),
                       &candidate_value, NULL) ==
           HT_ECRD_PUT_STALE_GENERATION);
    assert(stale.kind == HT_ECRD_REQUEST_CONSUMED);

    ht_ecrd_clear(cache);
    for (uint64_t key = 1; key <= 8; ++key)
        assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, NULL));
    ht_ecrd_destroy(cache);
    return 0;
}
#elif defined(ECRD_TEST_POLICY_DIGEST)
#include "draugr/ht_ecrd.h"
#include "ecrd_test_support.h"

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef ecrd_test_u64_entry_t digest_entry_t;

typedef struct {
    uint64_t collision_modulus;
    uint64_t disposal_digest;
} digest_context_t;

static uint64_t digest_hash(const void *key, size_t key_len, void *context) {
    (void)key_len;
    uint64_t value = *(const uint64_t *)key;
    const digest_context_t *digest_context = context;
    if (digest_context->collision_modulus != 0)
        return value % digest_context->collision_modulus;
    value ^= value >> 30;
    value *= UINT64_C(0xbf58476d1ce4e5b9);
    value ^= value >> 27;
    value *= UINT64_C(0x94d049bb133111eb);
    return value ^ (value >> 31);
}

static uint64_t mix_digest(uint64_t digest, uint64_t value) {
    digest ^= value + UINT64_C(0x9e3779b97f4a7c15) +
        (digest << 6) + (digest >> 2);
    return digest;
}

static void digest_dispose(void *entry, size_t entry_size,
                           ht_ecrd_remove_reason_t reason, void *context) {
    (void)entry_size;
    digest_context_t *state = context;
    const digest_entry_t *disposed = entry;
    state->disposal_digest = mix_digest(state->disposal_digest, disposed->key);
    state->disposal_digest = mix_digest(state->disposal_digest, disposed->value);
    state->disposal_digest = mix_digest(state->disposal_digest, reason);
}

static uint64_t mix_target_plan(uint64_t digest,
                                const ht_ecrd_debug_target_plan_t *plan) {
    digest = mix_digest(digest, plan->outcome);
    digest = mix_digest(digest, plan->demotion_count);
    digest = mix_digest(digest, plan->drop_count);
    digest = mix_digest(digest, plan->affected_count);
    const double objectives[] = {plan->irreversible_loss_rate,
                                plan->net_gain_rate,
                                plan->main_protection_gain_rate};
    for (size_t i = 0; i < 3; ++i) {
        uint64_t bits;
        memcpy(&bits, &objectives[i], sizeof(bits));
        digest = mix_digest(digest, bits);
    }
    return digest;
}

static bool mix_semantic_state(ht_ecrd_t *cache, uint64_t *digest) {
    ht_ecrd_debug_resident_t residents[66];
    ht_ecrd_debug_history_t history[66];
    size_t resident_count, history_count;
    if (!ht_ecrd_debug_snapshot(cache, residents, 66, &resident_count,
                                history, 66, &history_count))
        return false;
    ht_ecrd_accounting_t accounting;
    if (!ht_ecrd_accounting(cache, &accounting) ||
        accounting.entries != resident_count ||
        accounting.total_accounted_retained_bytes !=
            accounting.internal_retained_bytes + accounting.external_resident_bytes)
        return false;
    size_t external_bytes = 0;
    for (size_t i = 0; i < resident_count; ++i)
        external_bytes += residents[i].external_bytes;
    if (accounting.external_resident_bytes != external_bytes) return false;
    /* Charge is policy-visible and must match across DEBUG-only and telemetry
     * builds; diagnostic retained storage intentionally differs. */
    *digest = mix_digest(*digest, accounting.policy_charged_bytes);
    *digest = mix_digest(*digest, resident_count);
    *digest = mix_digest(*digest, history_count);
    for (size_t i = 0; i < resident_count; ++i) {
        const digest_entry_t *entry = residents[i].entry;
        uint64_t rate_bits;
        memcpy(&rate_bits, &residents[i].estimated_reduction_rate,
               sizeof(rate_bits));
        *digest = mix_digest(*digest, entry->key);
        *digest = mix_digest(*digest, entry->value);
        *digest = mix_digest(*digest, residents[i].resident_slot);
        *digest = mix_digest(*digest, residents[i].hash);
        *digest = mix_digest(*digest,
                             residents[i].estimated_cost_reduction_ns);
        *digest = mix_digest(*digest, rate_bits);
        *digest = mix_digest(*digest, residents[i].external_bytes);
        *digest = mix_digest(*digest, residents[i].demand_event_mass);
        *digest = mix_digest(*digest,
                            residents[i].demand_observation_start_window);
        *digest = mix_digest(*digest, residents[i].tier);
        *digest = mix_digest(*digest, residents[i].tier_position);
        *digest = mix_digest(*digest, residents[i].rescue_queue_position);
        *digest = mix_digest(*digest, residents[i].victim_renewed);
        *digest = mix_digest(*digest, residents[i].rescue_pending);
        *digest = mix_digest(*digest, residents[i].is_main_hand);
    }
    for (size_t i = 0; i < history_count; ++i) {
        *digest = mix_digest(*digest, history[i].hash);
        *digest = mix_digest(
            *digest, history[i].demand_observation_start_window);
        *digest = mix_digest(*digest, history[i].history_position);
        *digest = mix_digest(*digest, history[i].demand_event_mass);
    }
    ht_ecrd_debug_plan_preview_t preview;
    size_t demotions[64], drops[64], victim_drops[64];
    if (!ht_ecrd_debug_plan_preview(
            cache, 1, 1000.0, HT_ECRD_DEBUG_PLAN_MAIN_FIRST,
            &preview, demotions, 64, drops, 64, victim_drops, 64))
        return false;
    *digest = mix_target_plan(*digest, &preview.main);
    *digest = mix_target_plan(*digest, &preview.victim);
    *digest = mix_digest(*digest, preview.selected_outcome);
    *digest = mix_digest(*digest, preview.selected_target);
    *digest = mix_digest(*digest, preview.current_main_hand_slot);
    *digest = mix_digest(*digest, preview.next_main_hand_slot);
    for (size_t i = 0; i < preview.main.demotion_count; ++i)
        *digest = mix_digest(*digest, demotions[i]);
    for (size_t i = 0; i < preview.main.drop_count; ++i)
        *digest = mix_digest(*digest, drops[i]);
    for (size_t i = 0; i < preview.victim.drop_count; ++i)
        *digest = mix_digest(*digest, victim_drops[i]);
    return true;
}

static ht_ecrd_hit_status_t fixed_hit_status(
    const void *entry, size_t entry_size, void *context) {
    (void)entry;
    (void)entry_size;
    return *(const ht_ecrd_hit_status_t *)context;
}

typedef struct {
    size_t capacity;
    size_t max_bytes;
    uint32_t steps;
    uint32_t scores;
    uint32_t batches;
    uint32_t affected_entries;
    uint64_t exposure_window;
    size_t external_scale;
    uint64_t collision_modulus;
    uint64_t seed;
    uint64_t operations;
} digest_scenario_t;

static bool run_scenario(const digest_scenario_t *scenario,
                         uint64_t *digest) {
    digest_context_t context = {
        .collision_modulus = scenario->collision_modulus,
    };
    ht_ecrd_config_t config = {
        .capacity = scenario->capacity,
        .entry_size = sizeof(digest_entry_t),
        .max_bytes = scenario->max_bytes,
        .eviction_sample_steps = scenario->steps,
        .eviction_sample_scores = scenario->scores,
        .max_selection_batches = scenario->batches,
        .max_affected_entries_per_admission = scenario->affected_entries,
        .demand_exposure_window_requests = scenario->exposure_window,
        .hash_fn = digest_hash,
        .eq_fn = ecrd_test_u64_entry_equal,
        .dispose_fn = digest_dispose,
        .user_ctx = &context,
    };
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    if (!cache) return false;
    uint64_t random = scenario->seed;
    uint64_t generation = 1;
    for (uint64_t operation = 0; operation < scenario->operations;
         ++operation) {
        random = random * UINT64_C(6364136223846793005) +
            UINT64_C(1442695040888963407);
        if (operation % 251 == 0 && !mix_semantic_state(cache, digest)) {
            ht_ecrd_destroy(cache);
            return false;
        }
        if (operation != 0 && operation % 1009 == 0) {
            generation++;
            *digest = mix_digest(
                *digest, ht_ecrd_advance_generation(cache, generation));
        }
        uint64_t key = (random >> 16) % 257;
        if (operation % 97 == 0) {
            *digest = mix_digest(
                *digest,
                ht_ecrd_remove(cache, &key, sizeof(key), generation));
            continue;
        }

        if (operation != 0 && operation % 997 == 0) {
            uint64_t stale_key = UINT64_C(0x8000000000000000) | operation;
            ht_ecrd_request_t stale_request = HT_ECRD_REQUEST_INIT;
            if (ht_ecrd_get(cache, &stale_key, sizeof(stale_key), generation,
                            &stale_request)) {
                ht_ecrd_destroy(cache);
                return false;
            }
            ht_ecrd_clear(cache);
            digest_entry_t stale_entry = {stale_key, operation};
            ht_ecrd_value_t stale_value = {
                .estimated_cost_reduction_ns = operation + 1,
            };
            *digest = mix_digest(
                *digest,
                (uint64_t)ht_ecrd_put(
                    cache, &stale_request, &stale_entry,
                    sizeof(stale_entry), &stale_value, NULL));
            continue;
        }

        if (operation % 113 == 0) {
            uint64_t overlap_key = UINT64_C(0x4000000000000000) | operation;
            ht_ecrd_request_t first = HT_ECRD_REQUEST_INIT;
            ht_ecrd_request_t second = HT_ECRD_REQUEST_INIT;
            if (ht_ecrd_get(cache, &overlap_key, sizeof(overlap_key),
                            generation, &first) ||
                ht_ecrd_get(cache, &overlap_key, sizeof(overlap_key),
                            generation, &second) ||
                !ht_ecrd_abandon(cache, &second)) {
                ht_ecrd_destroy(cache);
                return false;
            }
            digest_entry_t overlap_entry = {overlap_key, random};
            ht_ecrd_value_t overlap_value = {
                .external_bytes = scenario->external_scale,
                .estimated_cost_reduction_ns = (random >> 32) + 1,
            };
            *digest = mix_digest(
                *digest,
                (uint64_t)ht_ecrd_put(
                    cache, &first, &overlap_entry, sizeof(overlap_entry),
                    &overlap_value, NULL));
            continue;
        }

        ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
        ht_ecrd_hit_status_t status = HT_ECRD_HIT_USABLE;
        if (operation % 211 == 0)
            status = HT_ECRD_HIT_INCOMPATIBLE_KEEP;
        else if (operation % 223 == 0)
            status = HT_ECRD_HIT_STALE_RETIRE;
        digest_entry_t *found = ht_ecrd_get_if(
            cache, &key, sizeof(key), generation,
            fixed_hit_status, &status, &request);
        *digest = mix_digest(*digest, found != NULL);
        if (found) {
            *digest = mix_digest(*digest, found->value);
            continue;
        }
        if (request.kind == HT_ECRD_REQUEST_INVALID) {
            *digest = mix_digest(*digest, UINT64_C(0xf00dcafe));
            continue;
        }
        digest_entry_t entry = {key, key ^ generation};
        ht_ecrd_value_t value = {
            .external_bytes =
                (size_t)(key & 7U) * scenario->external_scale,
            .estimated_cost_reduction_ns =
                UINT64_C(1) + ((random >> 32) & UINT64_C(0xfffff)),
        };
        ht_ecrd_put_result_t result = ht_ecrd_put(
            cache, &request, &entry, sizeof(entry), &value, NULL);
        *digest = mix_digest(*digest, (uint64_t)result);
    }
    bool valid = mix_semantic_state(cache, digest) &&
        ht_ecrd_debug_validate(cache);
    ht_ecrd_destroy(cache);
    *digest = mix_digest(*digest, context.disposal_digest);
    return valid;
}

int main(void) {
    static const digest_scenario_t scenarios[] = {
        {1, 65536, 1, 1, 1, 1, 3, 0, 0,
         UINT64_C(0x4d595df4d0f33173), 6000},
        {8, 262144, 8, 8, 4, 8, 5, 4096, 0,
         UINT64_C(0x243f6a8885a308d3), 10000},
        {8, 262144, 4, 4, 2, 4, 7, 4096, 4,
         UINT64_C(0x13198a2e03707344), 10000},
        {32, 1048576, 12, 10, 3, 6, 17, 8192, 0,
         UINT64_C(0xa4093822299f31d0), 16000},
        {65, 2097152, 1, 1, 1, 2, 2, 16384, 0,
         UINT64_C(0x082efa98ec4e6c89), 16000},
    };
    uint64_t digest = UINT64_C(0x6a09e667f3bcc909);
    for (size_t i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); ++i) {
        digest = mix_digest(digest, i);
        if (!run_scenario(&scenarios[i], &digest)) return 1;
    }
    printf("%016" PRIx64 "\n", digest);
    return 0;
}
#elif defined(ECRD_TEST_TELEMETRY_FIXTURE)
#include "draugr/ht_ecrd.h"
#include "ecrd_test_support.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void) {
    ht_ecrd_config_t config = {.capacity = 8, .entry_size = sizeof(uint64_t),
        .max_bytes = 65536, .hash_fn = ecrd_test_u64_hash};
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);
    uint64_t key = 17;
    ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
    assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &request));
    ht_ecrd_value_t value = {.estimated_cost_reduction_ns = 100};
    assert(ht_ecrd_put(cache, &request, &key, sizeof(key), &value, NULL) ==
           HT_ECRD_PUT_OK);
    assert(ht_ecrd_get(cache, &key, sizeof(key), 1, NULL));
    ht_ecrd_telemetry_snapshot_t snapshot, after;
    assert(ht_ecrd_telemetry_snapshot(cache, &snapshot));
    ht_ecrd_accounting_t accounting;
    assert(ht_ecrd_accounting(cache, &accounting));
    assert(accounting.entries == snapshot.entries);
    assert(accounting.policy_charged_bytes == snapshot.policy_charged_bytes);
    assert(accounting.total_accounted_retained_bytes ==
           snapshot.total_accounted_retained_bytes);
    assert(accounting.internal_retained_bytes ==
           snapshot.policy_retained_bytes + snapshot.telemetry_overhead_bytes);
    assert(ht_ecrd_telemetry_snapshot(cache, &after));
    assert(memcmp(&snapshot, &after, sizeof(snapshot)) == 0);
    size_t length = ht_ecrd_telemetry_format(
        &snapshot, HT_ECRD_TELEMETRY_JSON, NULL, 0);
    assert(length != SIZE_MAX);
    char *json = malloc(length + 1);
    assert(json);
    assert(ht_ecrd_telemetry_format(&snapshot, HT_ECRD_TELEMETRY_JSON,
                                  json, length + 1) == length);
    assert(fwrite(json, 1, length, stdout) == length);
    free(json);
    ht_ecrd_destroy(cache);
    return 0;
}
#elif defined(ECRD_TEST_REQUEST_ABI_CALLER)
#if defined(HT_ECRD_TELEMETRY) != ECRD_ABI_CALLER_TELEMETRY
#error "E-CRD caller telemetry mode does not match the ABI test case"
#endif
#include "draugr/ht_ecrd.h"
#include "ecrd_test_support.h"
#include <assert.h>
#include <string.h>

extern size_t ecrd_abi_request_size(void);
extern size_t ecrd_abi_kind_offset(void);
typedef ecrd_test_u64_entry_t entry_t;

int main(void) {
    assert(sizeof(ht_ecrd_request_t) == ecrd_abi_request_size());
    assert(offsetof(ht_ecrd_request_t, kind) == ecrd_abi_kind_offset());
    ht_ecrd_config_t config = {.capacity = 8, .entry_size = sizeof(entry_t),
        .max_bytes = 1048576, .hash_fn = ecrd_test_u64_hash};
    ht_ecrd_t *cache = ht_ecrd_create(&config);
    assert(cache);
    struct {
        uint64_t before;
        ht_ecrd_request_t request;
        uint64_t after;
    } guarded = {.before = UINT64_MAX, .after = UINT64_MAX};
    uint64_t key = 7;
    assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &guarded.request));
    assert(guarded.request.kind == HT_ECRD_REQUEST_OPEN_ABSENT);
    ht_ecrd_value_t value = {.estimated_cost_reduction_ns = 100};
    entry_t entry = {.key = key, .value = 1};
    void *stored = NULL;
    assert(ht_ecrd_put(cache, &guarded.request, &entry, sizeof(entry), &value,
                       &stored) == HT_ECRD_PUT_OK);
    assert(guarded.request.kind == HT_ECRD_REQUEST_CONSUMED);
    assert(stored && *(uint64_t *)stored == key);
    /* Value-only mutation is permitted: key identity, external ownership,
     * and disposal metadata remain unchanged. Mutating entry.key is forbidden. */
    ((entry_t *)stored)->value = 42;
    entry_t *hit = ht_ecrd_get(cache, &key, sizeof(key), 1, NULL);
    assert(hit == stored && hit->key == key && hit->value == 42);
    key = 8;
    assert(!ht_ecrd_get(cache, &key, sizeof(key), 1, &guarded.request));
    assert(ht_ecrd_abandon(cache, &guarded.request));
    assert(guarded.before == UINT64_MAX && guarded.after == UINT64_MAX);
    ht_ecrd_destroy(cache);
    return 0;
}
#else
/* Deliberately independent of the caller's telemetry definition. */
#undef HT_ECRD_TELEMETRY
#if ECRD_ABI_LIBRARY_TELEMETRY
#define HT_ECRD_TELEMETRY
#endif
#include "../src/ht_ecrd.c"

size_t ecrd_abi_request_size(void) { return sizeof(ht_ecrd_request_t); }
size_t ecrd_abi_kind_offset(void) { return offsetof(ht_ecrd_request_t, kind); }
#endif
