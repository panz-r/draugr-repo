#include "bcf_management_cases.h"
#include "../src/bcf_policy.h"
#include "../src/bcf_gate.h"
#include "draugr/bcf_internal.h"

#include <assert.h>
#include <stdio.h>

static void test_plans(void) {
  for (unsigned id = BCF_PROFILE_53; id <= BCF_PROFILE_52TX; ++id) {
    bcf_profile_id_t profile = (bcf_profile_id_t)id;
    bcf_options_t options = BCF_OPTIONS_INIT(65u, 3u);
    bcf_plan_t plan;
    assert(bcf_policy_plan(profile, &options, 256u, &plan) == BCF_OK);
    const bool threaded = profile == BCF_PROFILE_52T ||
                          profile == BCF_PROFILE_52TX;
    assert(plan.control_bytes == 256u +
        (threaded ? 64u * sizeof(bcf_gate_slot_t) : 0u));
    assert(plan.level_count == 4u);
    for (uint32_t level = 0u; level < plan.level_count; ++level) {
      size_t fronts = 65u << level;
      bcf_crumb_geometry_t crumb_geometry;
      assert(bcf_crumb_geometry_for_front_count(8u, fronts,
                                                 &crumb_geometry));
      size_t backs = crumb_geometry.allocated_back_buckets;
      assert(plan.logical_bytes[level] == (fronts + backs) * 64u);
      assert(plan.active_owned_bytes[level] >= plan.logical_bytes[level]);
      assert(plan.candidate_owned_bytes[level] >= plan.active_owned_bytes[level]);
    }
    assert(plan.maximum_growth_peak_bytes == plan.control_bytes +
        plan.active_owned_bytes[2] + plan.candidate_owned_bytes[3]);
    size_t initial = plan.initial_total_bytes;
    options.max_owned_bytes = initial;
    assert(bcf_policy_plan(profile, &options, 256u, &plan) == BCF_OK);
    /* A valid policy can exclude future peaks without making plan fail. */
    assert(plan.maximum_growth_peak_bytes > options.max_owned_bytes);
    options.max_owned_bytes = initial - 1u;
    assert(bcf_policy_plan(profile, &options, 256u, &plan) == BCF_ERR_FULL);
    assert(plan.level_count == 0u && plan.initial_total_bytes == 0u);
    options.max_owned_bytes = 0u;
    options.struct_size--;
    assert(bcf_policy_plan(profile, &options, 256u, &plan) ==
           BCF_ERR_INVALID_PARAM);
    options.struct_size++;
    options.concurrency_slots = 1u;
    assert(bcf_policy_plan(profile, &options, 256u, &plan) ==
           (threaded ? BCF_OK : BCF_ERR_INVALID_PARAM));
  }
  bcf_options_t options = BCF_OPTIONS_INIT(BCF_MAX_FRONT_BUCKETS, 1u);
  bcf_plan_t plan;
  assert(bcf_policy_plan(BCF_PROFILE_53, &options, 256u, &plan) ==
         BCF_ERR_OVERFLOW);
  options.initial_front_buckets = 1u;
  assert(bcf_policy_plan(BCF_PROFILE_53, &options, SIZE_MAX, &plan) ==
         BCF_ERR_OVERFLOW);
}

static void test_candidate_budget(void) {
  bcf_policy_t policy = {.options = BCF_OPTIONS_INIT(8u, 3u)};
  size_t peak;
  assert(bcf_policy_candidate_peak(&policy, SIZE_MAX, 1u, &peak) ==
         BCF_ERR_OVERFLOW && peak == 0u);
  policy.options.max_owned_bytes = 100u;
  assert(bcf_policy_candidate_peak(&policy, 40u, 60u, &peak) == BCF_OK);
  assert(peak == 100u);
  assert(bcf_policy_candidate_peak(&policy, 40u, 61u, &peak) == BCF_ERR_FULL);
  assert(peak == 0u);
}

static void test_target_level_policy(void) {
  uint32_t next = UINT32_MAX;
  assert(bcf_policy_next_target_level(0u, 0u, 3u, &next) == BCF_OK &&
         next == 1u);
  assert(bcf_policy_next_target_level(0u, 2u, 3u, &next) == BCF_OK &&
         next == 2u);
  assert(bcf_policy_next_target_level(2u, 3u, 3u, &next) == BCF_OK &&
         next == 3u);
  assert(bcf_policy_next_target_level(3u, 0u, 3u, &next) == BCF_ERR_FULL &&
         next == 0u);
  assert(bcf_policy_next_target_level(0u, 4u, 3u, &next) == BCF_ERR_FULL &&
         next == 0u);
  assert(bcf_policy_next_target_level(4u, 0u, 3u, &next) ==
             BCF_ERR_INVALID_PARAM &&
         next == 0u);
  assert(bcf_policy_next_target_level(UINT32_MAX, UINT32_MAX, UINT32_MAX,
                                      &next) == BCF_ERR_OVERFLOW &&
         next == 0u);
  assert(bcf_policy_next_target_level(0u, 0u, 3u, NULL) ==
         BCF_ERR_INVALID_PARAM);
}

static void test_count_sum(void) {
  size_t total = SIZE_MAX;
  assert(bcf_policy_count_sum(40u, 60u, &total) == BCF_OK && total == 100u);
  assert(bcf_policy_count_sum(SIZE_MAX, 1u, &total) == BCF_ERR_OVERFLOW);
  assert(total == 0u);
  assert(bcf_policy_count_sum(1u, 1u, NULL) == BCF_ERR_INVALID_PARAM);
}

static void test_direct_generation(void) {
  const bcf_config_t *profiles[] = {&bcf53_config, &bcf36_config, &bcf52t_config};
  for (size_t i = 0u; i < 3u; ++i) {
    bcf_filter_t live = {0};
    for (uint32_t level = 0u; level < profiles[i]->rem_bits; ++level) {
      bcf_filter_t planned;
      assert(bcf_internal_target_plan(profiles[i], 1u, level, &planned) == BCF_OK);
      bcf_err_t error;
      bcf_filter_t *candidate =
          bcf_internal_target_create(profiles[i], 1u, level, &error);
      assert(candidate != NULL && error == BCF_OK);
      assert(candidate->num_front_buckets == (UINT64_C(1) << level));
      assert(candidate->base_num_front_buckets == 1u);
      assert(candidate->expansion_level == level);
      assert(candidate->cfg.rem_bits == profiles[i]->rem_bits - level);
      assert(candidate->front_allocation_bytes == planned.front_allocation_bytes);
      bcf_internal_generation_adopt(&live, candidate);
      assert(live.expansion_level == level);
    }
    bcf_internal_generation_dispose(&live);
    assert(live.front_buckets == NULL && live.back_buckets == NULL);
  }
  for (unsigned p = BCF_X_PROFILE_53; p <= BCF_X_PROFILE_52T; ++p) {
    bcf_x_geometry_t geometry;
    assert(bcf_x_geometry((bcf_x_profile_t)p, &geometry));
    uint64_t domain = (UINT64_C(65) * geometry.minibuckets)
                      << geometry.base_remainder_bits;
    for (uint32_t level = 0u; level <= 3u; ++level) {
      bcf_x_generation_plan_t plan;
      assert(bcf_x_table_plan((bcf_x_profile_t)p, 65u, level, &plan) == BCF_OK);
      bcf_err_t error;
      bcf_x_table_t *table = bcf_x_table_create_checked(
          (bcf_x_profile_t)p, 65u, level, &error);
      assert(table != NULL && error == BCF_OK);
      assert(plan.allocated_bytes == bcf_x_table_allocated_bytes(table));
      assert(plan.logical_bytes == bcf_x_table_logical_bytes(table));
      assert(plan.normalization_capacity == bcf_x_table_max_x_slot_capacity(table));
      bcf_crumb_geometry_t crumb_geometry;
      assert(bcf_crumb_geometry_for_front_count(8u, plan.front_count,
                                                 &crumb_geometry));
      assert(plan.normalization_capacity ==
             (size_t)plan.front_count * plan.front_capacity +
                 crumb_geometry.addressable_back_buckets *
                     plan.back_capacity);
      for (uint32_t tag = 0u; tag <= 3u; ++tag) {
        uint64_t span = domain << tag;
        uint64_t canonical = span - 1u;
        assert(bcf_x_replay_valid((bcf_x_profile_t)p, 65u, canonical, tag));
        assert(!bcf_x_replay_valid((bcf_x_profile_t)p, 65u, span, tag));
        size_t before = bcf_x_table_count(table);
        assert(bcf_x_table_replay(table, span, tag) == BCF_ERR_INVALID_PARAM);
        assert(bcf_x_table_count(table) == before);
        assert(bcf_x_table_replay(table, canonical, tag) ==
               (tag <= level ? BCF_OK : BCF_ERR_FULL));
        if (tag <= level) {
          assert(bcf_x_table_lookup(table, canonical));
          /* Exact replay preserves matches with unretained extension bits. */
          assert(bcf_x_table_lookup(table, canonical + span));
        } else {
          assert(bcf_x_table_count(table) == before);
        }
      }
      bcf_x_table_destroy(table);
    }
  }
}

int bcf_case_policy(void) {
  test_plans();
  test_candidate_budget();
  test_target_level_policy();
  test_count_sum();
  test_direct_generation();
  puts("BCF generation planning, ownership, and policy arithmetic passed");
  return 0;
}
