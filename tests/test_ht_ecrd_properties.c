#if defined(ECRD_TEST_METAMORPHIC) || defined(ECRD_TEST_FUZZ)
#include "draugr/ht_ecrd.h"
#include "../src/ht_ecrd_bench.h"

#endif

#if defined(ECRD_TEST_METAMORPHIC)

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  uint64_t key;
  uint64_t value;
} meta_entry_t;

typedef struct {
  uint64_t key_mask;
  uint64_t value_mask;
  unsigned collision_mode;
} meta_context_t;

static ht_ecrd_bench_options_t configured_bench_options;

typedef struct {
  size_t capacity;
  uint32_t sample_steps;
  uint32_t sample_scores;
  uint32_t selection_batches;
  uint32_t maximum_affected;
  uint64_t exposure_window;
} meta_config_t;

enum { META_SNAPSHOT_CAPACITY = 80 };

static uint64_t canonical_key(uint64_t physical, const meta_context_t *ctx) {
  return physical ^ ctx->key_mask;
}

static uint64_t canonical_value(uint64_t physical, const meta_context_t *ctx) {
  return physical ^ ctx->value_mask;
}

static uint64_t meta_hash(const void *key, size_t key_len, void *context) {
  (void)key_len;
  uint64_t value = canonical_key(*(const uint64_t *)key, context);
  const meta_context_t *ctx = context;
  if (ctx->collision_mode == 1)
    return value & 3U;
  if (ctx->collision_mode == 2)
    return UINT64_C(0x6a09e667f3bcc909);
  value ^= value >> 30;
  value *= UINT64_C(0xbf58476d1ce4e5b9);
  value ^= value >> 27;
  value *= UINT64_C(0x94d049bb133111eb);
  return value ^ (value >> 31);
}

static bool meta_equal(const void *key, size_t key_len, const void *entry,
                       size_t entry_size, void *context) {
  (void)key_len;
  (void)entry_size;
  const meta_context_t *ctx = context;
  return canonical_key(*(const uint64_t *)key, ctx) ==
         canonical_key(((const meta_entry_t *)entry)->key, ctx);
}

static uint64_t next_random(uint64_t *state) {
  *state =
      *state * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407);
  return *state;
}

static bool same_semantic_telemetry(ht_ecrd_t *left, ht_ecrd_t *right,
                                    size_t byte_scale) {
  ht_ecrd_telemetry_snapshot_t l, r;
  if (!ht_ecrd_telemetry_snapshot(left, &l) ||
      !ht_ecrd_telemetry_snapshot(right, &r))
    return false;
#define META_COUNTER_EQUAL(field)                                               \
  do {                                                                          \
    if (l.field != r.field)                                                      \
      return false;                                                             \
  } while (0)
  META_COUNTER_EQUAL(entries);
  META_COUNTER_EQUAL(main_entries);
  META_COUNTER_EQUAL(victim_entries);
  META_COUNTER_EQUAL(nonresident_history_entries);
  META_COUNTER_EQUAL(generation);
  META_COUNTER_EQUAL(generation_bound);
  META_COUNTER_EQUAL(hits);
  META_COUNTER_EQUAL(main_hits);
  META_COUNTER_EQUAL(victim_hits);
  META_COUNTER_EQUAL(misses);
  META_COUNTER_EQUAL(stale_matches);
  META_COUNTER_EQUAL(insertions);
  META_COUNTER_EQUAL(victim_target_admissions);
  META_COUNTER_EQUAL(evictions);
  META_COUNTER_EQUAL(victim_demotions);
  META_COUNTER_EQUAL(victim_rescues);
  META_COUNTER_EQUAL(admission_rejections);
  META_COUNTER_EQUAL(main_protection_rejections);
  META_COUNTER_EQUAL(final_loss_rejections);
  META_COUNTER_EQUAL(work_bound_rejections);
  META_COUNTER_EQUAL(no_feasible_plan_rejections);
  META_COUNTER_EQUAL(zero_value_rejections);
  META_COUNTER_EQUAL(too_large_rejections);
  META_COUNTER_EQUAL(internal_errors);
  META_COUNTER_EQUAL(nonresident_history_hits);
  META_COUNTER_EQUAL(history_generation_retire_hits);
  META_COUNTER_EQUAL(selection_steps);
  META_COUNTER_EQUAL(selection_scores);
#undef META_COUNTER_EQUAL
  return r.victim_external_bytes == l.victim_external_bytes * byte_scale &&
         r.bytes_rejected == l.bytes_rejected * byte_scale;
}

static bool same_state(ht_ecrd_t *left, ht_ecrd_t *right,
                       const meta_context_t *left_ctx,
                       const meta_context_t *right_ctx, uint64_t cost_scale,
                       size_t byte_scale, bool compare_telemetry) {
  ht_ecrd_debug_resident_t lr[META_SNAPSHOT_CAPACITY];
  ht_ecrd_debug_resident_t rr[META_SNAPSHOT_CAPACITY];
  ht_ecrd_debug_history_t lh[META_SNAPSHOT_CAPACITY];
  ht_ecrd_debug_history_t rh[META_SNAPSHOT_CAPACITY];
  size_t lrc, rrc, lhc, rhc;
  if (!ht_ecrd_debug_snapshot(left, lr, META_SNAPSHOT_CAPACITY, &lrc, lh,
                              META_SNAPSHOT_CAPACITY, &lhc) ||
      !ht_ecrd_debug_snapshot(right, rr, META_SNAPSHOT_CAPACITY, &rrc, rh,
                              META_SNAPSHOT_CAPACITY, &rhc) ||
      lrc != rrc || lhc != rhc)
    return false;
  for (size_t i = 0; i < lrc; ++i) {
    const meta_entry_t *le = lr[i].entry;
    const meta_entry_t *re = rr[i].entry;
    if (canonical_key(le->key, left_ctx) != canonical_key(re->key, right_ctx) ||
        canonical_value(le->value, left_ctx) !=
            canonical_value(re->value, right_ctx) ||
        lr[i].resident_slot != rr[i].resident_slot ||
        lr[i].hash != rr[i].hash ||
        rr[i].estimated_cost_reduction_ns !=
            lr[i].estimated_cost_reduction_ns * cost_scale ||
        rr[i].external_bytes != lr[i].external_bytes * byte_scale ||
        rr[i].estimated_reduction_rate !=
            lr[i].estimated_reduction_rate * (double)cost_scale ||
        lr[i].demand_observation_start_window !=
            rr[i].demand_observation_start_window ||
        lr[i].tier_position != rr[i].tier_position ||
        lr[i].rescue_queue_position != rr[i].rescue_queue_position ||
        lr[i].demand_event_mass != rr[i].demand_event_mass ||
        lr[i].tier != rr[i].tier ||
        lr[i].victim_renewed != rr[i].victim_renewed ||
        lr[i].rescue_pending != rr[i].rescue_pending ||
        lr[i].is_main_hand != rr[i].is_main_hand)
      return false;
  }
  for (size_t i = 0; i < lhc; ++i) {
    if (lh[i].hash != rh[i].hash ||
        lh[i].demand_observation_start_window !=
            rh[i].demand_observation_start_window ||
        lh[i].history_position != rh[i].history_position ||
        lh[i].demand_event_mass != rh[i].demand_event_mass)
      return false;
  }
  return (!compare_telemetry ||
          same_semantic_telemetry(left, right, byte_scale)) &&
         ht_ecrd_debug_validate(left) && ht_ecrd_debug_validate(right);
}

static void describe_state(ht_ecrd_t *cache, const char *name) {
  ht_ecrd_debug_resident_t residents[META_SNAPSHOT_CAPACITY];
  ht_ecrd_debug_history_t history[META_SNAPSHOT_CAPACITY];
  size_t resident_count = 0, history_count = 0;
  if (!ht_ecrd_debug_snapshot(cache, residents, META_SNAPSHOT_CAPACITY,
                              &resident_count, history,
                              META_SNAPSHOT_CAPACITY, &history_count)) {
    fprintf(stderr, "%s snapshot failed\n", name);
    return;
  }
  fprintf(stderr, "%s residents=%zu history=%zu\n", name, resident_count,
          history_count);
  for (size_t i = 0; i < resident_count; ++i)
    fprintf(stderr,
            "  r%zu hash=%" PRIu64 " slot=%zu tier=%d bytes=%zu rate=%.17g "
            "mass=%u start=%" PRIu64 "\n",
            i, residents[i].hash, residents[i].resident_slot,
            (int)residents[i].tier, residents[i].external_bytes,
            residents[i].estimated_reduction_rate,
            residents[i].demand_event_mass,
            residents[i].demand_observation_start_window);
}

static bool observe_without_mutation(ht_ecrd_t *cache) {
  ht_ecrd_debug_resident_t residents[META_SNAPSHOT_CAPACITY];
  ht_ecrd_debug_history_t history[META_SNAPSHOT_CAPACITY];
  ht_ecrd_debug_plan_candidate_t mains[META_SNAPSHOT_CAPACITY];
  ht_ecrd_debug_plan_candidate_t victims[META_SNAPSHOT_CAPACITY];
  ht_ecrd_debug_plan_cursor_t cursor;
  size_t resident_count, history_count, main_count, victim_count;
  return ht_ecrd_debug_snapshot(cache, residents, META_SNAPSHOT_CAPACITY,
                                &resident_count, history,
                                META_SNAPSHOT_CAPACITY, &history_count) &&
         ht_ecrd_debug_admission_snapshot(
             cache, mains, META_SNAPSHOT_CAPACITY, &main_count, victims,
             META_SNAPSHOT_CAPACITY, &victim_count, &cursor);
}

static ht_ecrd_t *create_cache(meta_context_t *context,
                               const meta_config_t *meta, size_t max_bytes) {
  ht_ecrd_config_t config = {
      .capacity = meta->capacity,
      .entry_size = sizeof(meta_entry_t),
      .max_bytes = max_bytes,
      .eviction_sample_steps = meta->sample_steps,
      .eviction_sample_scores = meta->sample_scores,
      .max_selection_batches = meta->selection_batches,
      .max_affected_entries_per_admission = meta->maximum_affected,
      .demand_exposure_window_requests = meta->exposure_window,
      .hash_fn = meta_hash,
      .eq_fn = meta_equal,
      .user_ctx = context,
  };
  return ht_ecrd_create_bench(&config, &configured_bench_options);
}

static ht_ecrd_hit_status_t always_usable(const void *entry,
                                           size_t entry_size, void *context) {
  (void)entry;
  (void)entry_size;
  (void)context;
  return HT_ECRD_HIT_USABLE;
}

static bool api_equivalence_relations(void) {
  const meta_config_t meta = {8, 4, 4, 2, 4, 5};
  meta_context_t left_ctx = {0, 0, 0};
  meta_context_t right_ctx = {0, 0, 0};
  ht_ecrd_t *left = create_cache(&left_ctx, &meta, 131072);
  ht_ecrd_t *right = create_cache(&right_ctx, &meta, 131072);
  if (!left || !right) {
    ht_ecrd_destroy(right);
    ht_ecrd_destroy(left);
    return false;
  }
  bool ok = ht_ecrd_advance_generation(left, 1) &&
            ht_ecrd_advance_generation(right, 1);
  uint64_t key = 7;
  ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
  if (ok)
    ok = !ht_ecrd_get(left, &key, sizeof(key), 1, NULL) &&
         !ht_ecrd_get(right, &key, sizeof(key), 1, &request) &&
         ht_ecrd_abandon(right, &request) &&
         same_state(left, right, &left_ctx, &right_ctx, 1, 1, true);
  if (!ok)
    fprintf(stderr, "requestless/abandon relation failed\n");

  key = 8;
  ht_ecrd_request_t left_request = HT_ECRD_REQUEST_INIT;
  ht_ecrd_request_t right_request = HT_ECRD_REQUEST_INIT;
  meta_entry_t entry = {key, 80};
  ht_ecrd_value_t value = {3, 100};
  if (ok)
    ok = !ht_ecrd_get(left, &key, sizeof(key), 1, &left_request) &&
         !ht_ecrd_get(right, &key, sizeof(key), 1, &right_request) &&
         ht_ecrd_put(left, &left_request, &entry, sizeof(entry), &value,
                     NULL) == HT_ECRD_PUT_OK &&
         ht_ecrd_put(right, &right_request, &entry, sizeof(entry) - 1,
                     &value, NULL) == HT_ECRD_PUT_INVALID &&
         ht_ecrd_put(right, &right_request, &entry, sizeof(entry), &value,
                     NULL) == HT_ECRD_PUT_OK &&
         same_state(left, right, &left_ctx, &right_ctx, 1, 1, true);
  if (!ok)
    fprintf(stderr, "corrected-put relation failed\n");
  if (ok) {
    meta_entry_t *ordinary = ht_ecrd_get(left, &key, sizeof(key), 1, NULL);
    meta_entry_t *conditional = ht_ecrd_get_if(
        right, &key, sizeof(key), 1, always_usable, NULL, NULL);
    ok = ordinary && conditional && ordinary->value == conditional->value &&
         same_state(left, right, &left_ctx, &right_ctx, 1, 1, true);
    if (!ok)
      fprintf(stderr, "get/get_if relation failed\n");
  }

  key = 9;
  left_request = (ht_ecrd_request_t)HT_ECRD_REQUEST_INIT;
  right_request = (ht_ecrd_request_t)HT_ECRD_REQUEST_INIT;
  entry = (meta_entry_t){key, 90};
  if (ok)
    ok = !ht_ecrd_get(left, &key, sizeof(key), 1, &left_request) &&
         !ht_ecrd_get(right, &key, sizeof(key), 1, &right_request) &&
         ht_ecrd_advance_generation(left, 2) &&
         ht_ecrd_advance_generation(right, 2) &&
         ht_ecrd_put(left, &left_request, &entry, sizeof(entry), &value,
                     NULL) == HT_ECRD_PUT_STALE_GENERATION &&
         ht_ecrd_abandon(right, &right_request) &&
         same_state(left, right, &left_ctx, &right_ctx, 1, 1, true);
  if (!ok)
    fprintf(stderr, "stale-put/abandon relation failed\n");
  ht_ecrd_destroy(right);
  ht_ecrd_destroy(left);
  return ok;
}

static bool epoch_rebase_discards_prior_relation(void) {
  const meta_config_t meta = {16, 8, 8, 3, 6, 7};
  meta_context_t left_ctx = {0, 0, 0};
  meta_context_t right_ctx = {0, 0, 0};
  ht_ecrd_t *left = create_cache(&left_ctx, &meta, 131072);
  ht_ecrd_t *right = create_cache(&right_ctx, &meta, 131072);
  if (!left || !right)
    return false;
  bool ok = ht_ecrd_advance_generation(left, 1) &&
            ht_ecrd_advance_generation(right, 1);
  uint64_t trigger = 900;
  uint64_t subject = 901;
  ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
  if (ok)
    ok = !ht_ecrd_get(left, &trigger, sizeof(trigger), 1, &request) &&
         ht_ecrd_abandon(left, &request);
  request = (ht_ecrd_request_t)HT_ECRD_REQUEST_INIT;
  if (ok)
    ok = !ht_ecrd_get(right, &trigger, sizeof(trigger), 1, &request) &&
         ht_ecrd_abandon(right, &request);

  ht_ecrd_request_t left_open = HT_ECRD_REQUEST_INIT;
  ht_ecrd_request_t right_open = HT_ECRD_REQUEST_INIT;
  request = (ht_ecrd_request_t)HT_ECRD_REQUEST_INIT;
  if (ok)
    ok = !ht_ecrd_get(left, &subject, sizeof(subject), 1, &request) &&
         ht_ecrd_abandon(left, &request) &&
         !ht_ecrd_get(left, &subject, sizeof(subject), 1, &left_open);
  for (size_t i = 0; ok && i < 5; ++i) {
    uint64_t filler = 1000 + i;
    ht_ecrd_request_t filler_request = HT_ECRD_REQUEST_INIT;
    ok = !ht_ecrd_get(left, &filler, sizeof(filler), 1,
                      &filler_request) &&
         ht_ecrd_abandon(left, &filler_request);
    request = (ht_ecrd_request_t)HT_ECRD_REQUEST_INIT;
    ok = ok &&
         !ht_ecrd_get(right, &subject, sizeof(subject), 1, &request) &&
         ht_ecrd_abandon(right, &request);
  }
  if (ok)
    ok = !ht_ecrd_get(right, &subject, sizeof(subject), 1, &right_open) &&
         left_open.demand_event_mass != right_open.demand_event_mass;

  if (ok)
    ok = ht_ecrd_bench_set_planner_faults(
             left, HT_ECRD_BENCH_FAULT_HISTORY_TAKE_REMOVE) &&
         ht_ecrd_bench_set_planner_faults(
             right, HT_ECRD_BENCH_FAULT_HISTORY_TAKE_REMOVE);
  ht_ecrd_request_t left_reset = HT_ECRD_REQUEST_INIT;
  ht_ecrd_request_t right_reset = HT_ECRD_REQUEST_INIT;
  if (ok)
    ok = !ht_ecrd_get(left, &trigger, sizeof(trigger), 1, &left_reset) &&
         !ht_ecrd_get(right, &trigger, sizeof(trigger), 1, &right_reset) &&
         ht_ecrd_bench_set_planner_faults(left, 0) &&
         ht_ecrd_bench_set_planner_faults(right, 0) &&
         ht_ecrd_abandon(left, &left_reset) &&
         ht_ecrd_abandon(right, &right_reset);
  meta_entry_t entry = {subject, subject};
  ht_ecrd_value_t value = {0, 100};
  if (ok)
    ok = ht_ecrd_put(left, &left_open, &entry, sizeof(entry), &value,
                     NULL) == HT_ECRD_PUT_OK &&
         ht_ecrd_put(right, &right_open, &entry, sizeof(entry), &value,
                     NULL) == HT_ECRD_PUT_OK &&
         same_state(left, right, &left_ctx, &right_ctx, 1, 1, false);
  ht_ecrd_destroy(right);
  ht_ecrd_destroy(left);
  return ok;
}

static bool run_case(uint64_t seed, size_t case_index) {
  static const size_t capacities[] = {1, 2, 8, 16, 65};
  const uint64_t cost_scale = 2;
  const size_t byte_scale = 2;
  meta_config_t meta = {
      .capacity = capacities[case_index %
                             (sizeof(capacities) / sizeof(capacities[0]))],
      .sample_steps = (uint32_t)(1 + case_index % 9),
      .sample_scores = (uint32_t)(1 + (case_index / 3) % 9),
      .selection_batches = (uint32_t)(1 + (case_index / 5) % 4),
      .maximum_affected = (uint32_t)(1 + (case_index / 7) % 8),
      .exposure_window = 1 + (case_index % 17),
  };
  meta_context_t left_ctx = {0, 0, (unsigned)((case_index / 11) % 3)};
  meta_context_t right_ctx = {
      UINT64_C(0xd6e8feb86659fd93),
      UINT64_C(0xa5a5a5a5a5a5a5a5),
      left_ctx.collision_mode,
  };
  const size_t probe_max = 16U * 1024U * 1024U;
  ht_ecrd_t *probe = create_cache(&left_ctx, &meta, probe_max);
  if (!probe)
    return false;

  ht_ecrd_debug_plan_candidate_t candidates[META_SNAPSHOT_CAPACITY];
  ht_ecrd_debug_plan_cursor_t cursor;
  size_t mc, vc;
  if (!ht_ecrd_debug_admission_snapshot(
          probe, candidates, META_SNAPSHOT_CAPACITY, &mc, candidates,
          META_SNAPSHOT_CAPACITY, &vc, &cursor)) {
    ht_ecrd_destroy(probe);
    return false;
  }
  size_t fixed = probe_max - cursor.external_budget;
  ht_ecrd_destroy(probe);
  /* Keep the budget divisible by the internal victim fraction so scaling
   * preserves both the total and victim-byte feasibility boundaries. */
  size_t external_budget = 32 + 8 * (case_index % 13);
  ht_ecrd_t *left =
      create_cache(&left_ctx, &meta, fixed + external_budget);
  ht_ecrd_t *right = create_cache(
      &right_ctx, &meta, fixed + external_budget * byte_scale);
  if (!left || !right) {
    ht_ecrd_destroy(right);
    ht_ecrd_destroy(left);
    return false;
  }

  uint64_t random = seed ^ (UINT64_C(0x9e3779b97f4a7c15) * (case_index + 1));
  uint64_t generation = 1;
  bool ok = ht_ecrd_advance_generation(left, generation) &&
            ht_ecrd_advance_generation(right, generation);
  for (size_t operation = 0; ok && operation < 200; ++operation) {
    uint64_t value = next_random(&random);
    uint64_t canonical = (value >> 17) & 31U;
    /* Completion order is a valid metamorphic relation for equivalent fresh
     * misses. Stored nonresident evidence can give the tokens different demand
     * state, so keep this branch in the fresh-key domain. */
    if (operation == 1)
      canonical = 64 + case_index;
    uint64_t left_key = canonical;
    uint64_t right_key = canonical ^ right_ctx.key_mask;

    /* Observer and correctable-invalid calls are inserted in only one
     * execution and must be observationally inert. */
    ok = observe_without_mutation(right) &&
         !ht_ecrd_remove(right, &right_key, sizeof(right_key), generation + 1);
    if (!ok)
      break;

    if (operation != 0 && operation % 53 == 0) {
      ht_ecrd_clear(left);
      ht_ecrd_clear(right);
      ht_ecrd_clear(right); /* clear is idempotent */
    } else if (operation != 0 && operation % 47 == 0) {
      generation += 2;
      ok = ht_ecrd_advance_generation(left, generation) &&
           ht_ecrd_advance_generation(right, generation - 1) &&
           ht_ecrd_advance_generation(right, generation);
    } else if (operation % 17 == 0) {
      bool l = ht_ecrd_remove(left, &left_key, sizeof(left_key), generation);
      bool r = ht_ecrd_remove(right, &right_key, sizeof(right_key), generation);
      ok = l == r;
    } else {
      ht_ecrd_request_t lreq = HT_ECRD_REQUEST_INIT;
      ht_ecrd_request_t rreq = HT_ECRD_REQUEST_INIT;
      meta_entry_t *lentry =
          ht_ecrd_get(left, &left_key, sizeof(left_key), generation, &lreq);
      meta_entry_t *rentry =
          ht_ecrd_get(right, &right_key, sizeof(right_key), generation, &rreq);
      ok = (lentry != NULL) == (rentry != NULL);
      if (ok && lentry)
        ok = canonical_value(lentry->value, &left_ctx) ==
             canonical_value(rentry->value, &right_ctx);
      if (ok && !lentry) {
        uint64_t semantic_value = canonical ^ generation;
        meta_entry_t le = {left_key, semantic_value};
        meta_entry_t re = {right_key, semantic_value ^ right_ctx.value_mask};
        size_t bytes = (size_t)((value >> 32) & 63U);
        uint64_t cost = operation % 41 == 0
                            ? 0
                            : 1 + ((value >> 40) & 1023U);
        ht_ecrd_value_t lv = {bytes, cost};
        ht_ecrd_value_t rv = {bytes * byte_scale, cost * cost_scale};
        if (operation == 1) {
          ht_ecrd_request_t lsecond = HT_ECRD_REQUEST_INIT;
          ht_ecrd_request_t rsecond = HT_ECRD_REQUEST_INIT;
          ok = !ht_ecrd_get(left, &left_key, sizeof(left_key), generation,
                            &lsecond) &&
               !ht_ecrd_get(right, &right_key, sizeof(right_key), generation,
                            &rsecond);
          ht_ecrd_put_result_t lp1 =
              ht_ecrd_put(left, &lreq, &le, sizeof(le), &lv, NULL);
          ht_ecrd_put_result_t lp2 =
              ht_ecrd_put(left, &lsecond, &le, sizeof(le), &lv, NULL);
          /* Reverse equivalent duplicate completions. */
          ht_ecrd_put_result_t rp1 =
              ht_ecrd_put(right, &rsecond, &re, sizeof(re), &rv, NULL);
          ht_ecrd_put_result_t rp2 =
              ht_ecrd_put(right, &rreq, &re, sizeof(re), &rv, NULL);
          ok = ok && lp1 == rp1 && lp2 == rp2;
        } else if (operation % 13 == 0) {
          ok = ht_ecrd_abandon(left, &lreq) &&
               ht_ecrd_abandon(right, &rreq);
        } else {
          ht_ecrd_put_result_t lp =
              ht_ecrd_put(left, &lreq, &le, sizeof(le), &lv, NULL);
          ht_ecrd_put_result_t rp =
              ht_ecrd_put(right, &rreq, &re, sizeof(re), &rv, NULL);
          ok = lp == rp;
        }
      }
    }
    if (ok)
      ok = same_state(left, right, &left_ctx, &right_ctx, cost_scale,
                      byte_scale, true);
    if (!ok)
      fprintf(stderr,
              "metamorphic mismatch seed=0x%016" PRIx64
              " case=%zu operation=%zu\n",
              seed, case_index, operation);
    if (!ok) {
      describe_state(left, "left");
      describe_state(right, "right");
    }
  }
  ht_ecrd_destroy(right);
  ht_ecrd_destroy(left);
  return ok;
}

int main(int argc, char **argv) {
  uint64_t seed = 42;
  size_t cases = 50;
  size_t first_case = 0;
  for (int i = 1; i + 1 < argc; i += 2) {
    if (strcmp(argv[i], "--seed") == 0)
      seed = strtoull(argv[i + 1], NULL, 0);
    else if (strcmp(argv[i], "--cases") == 0)
      cases = (size_t)strtoull(argv[i + 1], NULL, 0);
    else if (strcmp(argv[i], "--first-case") == 0)
      first_case = (size_t)strtoull(argv[i + 1], NULL, 0);
    else if (strcmp(argv[i], "--case") == 0) {
      first_case = (size_t)strtoull(argv[i + 1], NULL, 0);
      cases = 1;
    } else
      return 2;
  }
  if (!api_equivalence_relations())
    return 1;
  if (!epoch_rebase_discards_prior_relation())
    return 1;
  for (size_t i = 0; i < cases; ++i) {
    size_t case_index = first_case + i;
    if (!run_case(seed, case_index))
      return 1;
  }
  return 0;
}
#elif defined(ECRD_TEST_FUZZ)
#include "draugr/ht_ecrd.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  uint64_t key;
  uint64_t value;
} fuzz_entry_t;

typedef struct {
  unsigned collision_mode;
} fuzz_context_t;

typedef struct {
  ht_ecrd_request_t request;
  uint64_t key;
  uint64_t generation;
  uint64_t ownership_epoch;
  bool open;
} fuzz_token_t;

static uint64_t fuzz_hash(const void *key, size_t key_len, void *context) {
  (void)key_len;
  uint64_t value = *(const uint64_t *)key;
  unsigned mode = ((const fuzz_context_t *)context)->collision_mode;
  if (mode == 1)
    return value & 3U;
  if (mode == 2)
    return UINT64_C(0xbb67ae8584caa73b);
  value ^= value >> 30;
  value *= UINT64_C(0xbf58476d1ce4e5b9);
  value ^= value >> 27;
  value *= UINT64_C(0x94d049bb133111eb);
  return value ^ (value >> 31);
}

static bool fuzz_equal(const void *key, size_t key_len, const void *entry,
                       size_t entry_size, void *context) {
  (void)key_len;
  (void)entry_size;
  (void)context;
  return *(const uint64_t *)key == ((const fuzz_entry_t *)entry)->key;
}

static uint64_t fuzz_next(uint64_t *state) {
  *state ^= *state >> 12;
  *state ^= *state << 25;
  *state ^= *state >> 27;
  return *state * UINT64_C(2685821657736338717);
}

static ht_ecrd_hit_status_t fuzz_status(const void *entry, size_t entry_size,
                                        void *context) {
  (void)entry;
  (void)entry_size;
  uintptr_t status = (uintptr_t)context;
  return (ht_ecrd_hit_status_t)(status % 3U);
}

static bool request_is_open(const ht_ecrd_request_t *request) {
  return request->kind == HT_ECRD_REQUEST_OPEN_ABSENT ||
         request->kind == HT_ECRD_REQUEST_OPEN_STALE;
}

static int fail(uint64_t seed, size_t operation, const char *message) {
  fprintf(stderr, "ecrd fuzz seed=0x%016" PRIx64 " operation=%zu: %s\n",
          seed, operation, message);
  return 1;
}

int main(int argc, char **argv) {
  uint64_t seed = 42;
  size_t operations = 10000;
  size_t capacity = 16;
  bool pressure = false;
  ht_ecrd_bench_options_t options = {0};
  for (int i = 1; i + 1 < argc; i += 2) {
    if (strcmp(argv[i], "--seed") == 0)
      seed = strtoull(argv[i + 1], NULL, 0);
    else if (strcmp(argv[i], "--operations") == 0)
      operations = (size_t)strtoull(argv[i + 1], NULL, 0);
    else if (strcmp(argv[i], "--capacity") == 0)
      capacity = (size_t)strtoull(argv[i + 1], NULL, 0);
    else if (strcmp(argv[i], "--pressure") == 0)
      pressure = strtoul(argv[i + 1], NULL, 0) != 0;
    else
      return 2;
  }
  if (capacity == 0 || capacity > 4096)
    return 2;

  uint64_t random = seed ? seed : UINT64_C(0x9e3779b97f4a7c15);
  fuzz_context_t context = {(unsigned)(seed % 3U)};
  ht_ecrd_config_t config = {
      .capacity = capacity,
      .entry_size = sizeof(fuzz_entry_t),
      .max_bytes = 16U * 1024U * 1024U,
      .eviction_sample_steps = 7,
      .eviction_sample_scores = 5,
      .max_selection_batches = 3,
      .max_affected_entries_per_admission = 6,
      .demand_exposure_window_requests = 5,
      .hash_fn = fuzz_hash,
      .eq_fn = fuzz_equal,
      .user_ctx = &context,
  };
  ht_ecrd_t *cache = ht_ecrd_create_bench(&config, &options);
  if (!cache)
    return fail(seed, 0, "create failed");
  if (pressure) {
    ht_ecrd_telemetry_snapshot_t initial;
    if (!ht_ecrd_telemetry_snapshot(cache, &initial)) return 1;
    config.max_bytes = initial.policy_charged_bytes + capacity * 16;
    ht_ecrd_destroy(cache);
    cache = ht_ecrd_create_bench(&config, &options);
    if (!cache) return fail(seed, 0, "pressure create failed");
  }
  uint64_t generation = 1;
  uint64_t ownership_epoch = 1;
  if (!ht_ecrd_advance_generation(cache, generation)) {
    ht_ecrd_destroy(cache);
    return fail(seed, 0, "initial generation failed");
  }

  fuzz_token_t tokens[8] = {0};
  size_t pressure_drops = 0, pressure_rejections = 0;
  size_t single_drop_plans = 0, multi_drop_plans = 0;
  for (size_t operation = 0; operation < operations; ++operation) {
    uint64_t bits = fuzz_next(&random);
    size_t slot = (size_t)((bits >> 8) % 8U);
    uint64_t key = (bits >> 16) % (capacity * 4 + 1);
    if (pressure && capacity > 64 && operation < capacity)
      key = operation;
    unsigned action = (unsigned)(bits % 9U);

    /* Most of each epoch sustains residency. The final tail retains the
     * adversarial token/reset state machine. */
    if (pressure && operation % (8192 + capacity) < 8192) {
      ht_ecrd_request_t request = HT_ECRD_REQUEST_INIT;
      const fuzz_entry_t *hit = ht_ecrd_get(
          cache, &key, sizeof(key), generation, &request);
      if (hit) {
        if (hit->key != key || hit->value != (key ^ generation))
          return fail(seed, operation, "pressure payload mismatch");
      } else if (request_is_open(&request)) {
        fuzz_entry_t entry = {key, key ^ generation};
        ht_ecrd_value_t metadata = {
            .external_bytes = (operation / 2048) % 2 == 0 ? 0 :
                ((bits & 15U) == 0 ? capacity * 8 : 16),
            .estimated_cost_reduction_ns = 1 + ((bits >> 40) & 65535U),
        };
        if (capacity > 64)
          metadata.external_bytes = operation < capacity ? 0 :
              ((bits & 15U) == 0 ? capacity * 8 : 16);
        ht_ecrd_telemetry_snapshot_t before, after;
        if (!ht_ecrd_telemetry_snapshot(cache, &before)) return 1;
        ht_ecrd_put_result_t result = ht_ecrd_put(
            cache, &request, &entry, sizeof(entry), &metadata, NULL);
        if (!ht_ecrd_telemetry_snapshot(cache, &after)) return 1;
        if (after.internal_errors != before.internal_errors)
          return fail(seed, operation, "unexpected pressure recovery");
        uint64_t drops = after.admission_final_drops - before.admission_final_drops;
        pressure_drops += drops;
        single_drop_plans += drops == 1;
        multi_drop_plans += drops > 1;
        pressure_rejections += result != HT_ECRD_PUT_OK &&
                               result != HT_ECRD_PUT_EXISTS;
      }
      if (!ht_ecrd_debug_validate(cache))
        return fail(seed, operation, "pressure invariant failure");
      continue;
    }

    if (action <= 2) {
      ht_ecrd_request_t *request = NULL;
      if (!tokens[slot].open) {
        tokens[slot].request = (ht_ecrd_request_t)HT_ECRD_REQUEST_INIT;
        request = action == 2 ? NULL : &tokens[slot].request;
      }
      if (action == 1)
        (void)ht_ecrd_get_if(cache, &key, sizeof(key), generation,
                             fuzz_status, (void *)(uintptr_t)(bits >> 32),
                             request);
      else
        (void)ht_ecrd_get(cache, &key, sizeof(key), generation, request);
      if (request && request_is_open(request)) {
        tokens[slot].key = key;
        tokens[slot].generation = generation;
        tokens[slot].ownership_epoch = ownership_epoch;
        tokens[slot].open = true;
      }
    } else if (action == 3 && tokens[slot].open) {
      fuzz_entry_t entry = {tokens[slot].key,
                            tokens[slot].key ^ tokens[slot].generation};
      ht_ecrd_value_t value = {
          .external_bytes = (size_t)((bits >> 24) & 255U),
          .estimated_cost_reduction_ns =
              (bits & UINT64_C(0x100000000)) ? 0 : 1 + ((bits >> 40) & 4095U),
      };
      if ((bits & UINT64_C(0x200000000)) != 0 &&
          tokens[slot].ownership_epoch == ownership_epoch) {
        ht_ecrd_put_result_t invalid = ht_ecrd_put(
            cache, &tokens[slot].request, &entry, sizeof(entry) - 1, &value,
            NULL);
        if (invalid != HT_ECRD_PUT_INVALID ||
            !request_is_open(&tokens[slot].request)) {
          ht_ecrd_destroy(cache);
          return fail(seed, operation, "correctable put consumed token");
        }
      }
      ht_ecrd_put_result_t result = ht_ecrd_put(
          cache, &tokens[slot].request, &entry, sizeof(entry), &value, NULL);
      if (result == HT_ECRD_PUT_INVALID) {
        ht_ecrd_destroy(cache);
        return fail(seed, operation, "valid put rejected as invalid");
      }
      tokens[slot].open = false;
    } else if (action == 4 && tokens[slot].open) {
      if (!ht_ecrd_abandon(cache, &tokens[slot].request)) {
        ht_ecrd_destroy(cache);
        return fail(seed, operation, "open token could not be abandoned");
      }
      tokens[slot].open = false;
    } else if (action == 5) {
      (void)ht_ecrd_remove(cache, &key, sizeof(key), generation);
    } else if (action == 6) {
      generation += 1 + ((bits >> 32) & 1U);
      ownership_epoch++;
      if (!ht_ecrd_advance_generation(cache, generation)) {
        ht_ecrd_destroy(cache);
        return fail(seed, operation, "generation advance failed");
      }
    } else if (action == 7) {
      ht_ecrd_clear(cache);
      ownership_epoch++;
      if (!ht_ecrd_advance_generation(cache, generation)) {
        ht_ecrd_destroy(cache);
        return fail(seed, operation, "generation rebind failed");
      }
    } else {
      /* Invalid generations and open-token reuse must be inert. */
      ht_ecrd_request_t invalid = HT_ECRD_REQUEST_INIT;
      (void)ht_ecrd_get(cache, &key, sizeof(key), generation + 1, &invalid);
      if (invalid.kind != HT_ECRD_REQUEST_INVALID) {
        ht_ecrd_destroy(cache);
        return fail(seed, operation, "wrong generation opened a token");
      }
    }

    for (size_t i = 0; i < 8; ++i) {
      if (tokens[i].open != request_is_open(&tokens[i].request)) {
        ht_ecrd_destroy(cache);
        return fail(seed, operation, "token ownership mismatch");
      }
    }
    if (!ht_ecrd_debug_validate(cache)) {
      ht_ecrd_destroy(cache);
      return fail(seed, operation, "cache invariant failure");
    }
  }

  for (size_t i = 0; i < 8; ++i)
    if (tokens[i].open && !ht_ecrd_abandon(cache, &tokens[i].request)) {
      ht_ecrd_destroy(cache);
      return fail(seed, operations, "final token cleanup failed");
    }
  bool valid = ht_ecrd_debug_validate(cache);
  ht_ecrd_telemetry_snapshot_t final_stats = {0};
  if (!ht_ecrd_telemetry_snapshot(cache, &final_stats)) valid = false;
  if (pressure && operations >= 8192 && capacity >= 8 &&
      (pressure_drops == 0 || pressure_rejections == 0))
    valid = false;
  /* This fixed coverage fixture must continue reaching both admission
   * paths; random operation totals alone are not a coverage assertion. */
  if (pressure && seed == 42 && capacity == 64 && operations >= 16384 &&
      (single_drop_plans == 0 || multi_drop_plans == 0 ||
       final_stats.victim_hits == 0 || final_stats.nonresident_history_hits == 0 ||
       final_stats.rescue_requests == 0))
    valid = false;
  if (pressure)
    printf("pressure capacity=%zu drops=%zu single=%zu multi=%zu rejections=%zu\n",
           capacity, pressure_drops, single_drop_plans, multi_drop_plans,
           pressure_rejections);
  if (pressure)
    printf("victim_hits=%" PRIu64 " history_hits=%" PRIu64
           " rescue_requests=%" PRIu64 " internal_errors=%" PRIu64 "\n",
           final_stats.victim_hits, final_stats.nonresident_history_hits,
           final_stats.rescue_requests, final_stats.internal_errors);
  ht_ecrd_destroy(cache);
  return valid ? 0 : fail(seed, operations, "final invariant failure");
}
#else
#error "select one E-CRD property-test mode"
#endif
