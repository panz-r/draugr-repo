#include "bcf_policy.h"
#include "bcf_gate.h"
#include "draugr/bcf_internal.h"

#include <string.h>

static bool policy_add(size_t a, size_t b, size_t *sum) {
  if (a > SIZE_MAX - b)
    return false;
  *sum = a + b;
  return true;
}

bcf_err_t bcf_policy_candidate_peak(const bcf_policy_t *policy,
                                    size_t live_bytes, size_t candidate_bytes,
                                    size_t *peak) {
  if (peak == NULL)
    return BCF_ERR_INVALID_PARAM;
  *peak = 0u;
  if (policy == NULL)
    return BCF_ERR_INVALID_PARAM;
  size_t required;
#if defined(__CPROVER__) && defined(BCF_CBMC_MUTATE_OMIT_LIVE_BYTES)
  live_bytes = 0u;
#endif
  if (!policy_add(live_bytes, candidate_bytes, &required))
    return BCF_ERR_OVERFLOW;
  if (policy->options.max_owned_bytes != 0u &&
      required > policy->options.max_owned_bytes)
    return BCF_ERR_FULL;
  *peak = required;
  return BCF_OK;
}

bcf_err_t bcf_policy_next_target_level(uint32_t current_level,
                                       uint32_t minimum_level,
                                       uint32_t maximum_level,
                                       uint32_t *next_level) {
  if (next_level == NULL)
    return BCF_ERR_INVALID_PARAM;
  *next_level = 0u;
  if (current_level > maximum_level)
    return BCF_ERR_INVALID_PARAM;
  if (current_level == UINT32_MAX)
    return BCF_ERR_OVERFLOW;
#if defined(__CPROVER__) && defined(BCF_CBMC_MUTATE_TARGET_LEVEL_REUSE)
  uint32_t next = current_level;
#else
  uint32_t next = current_level + 1u;
#endif
  if (minimum_level > next)
    next = minimum_level;
  if (next > maximum_level)
    return BCF_ERR_FULL;
  *next_level = next;
  return BCF_OK;
}

bcf_err_t bcf_policy_count_sum(size_t left, size_t right, size_t *total) {
  if (total == NULL)
    return BCF_ERR_INVALID_PARAM;
  *total = 0u;
#if defined(__CPROVER__) && defined(BCF_CBMC_MUTATE_COUNT_SUM_WRAP)
  *total = left + right;
  return BCF_OK;
#else
  if (!policy_add(left, right, total))
    return BCF_ERR_OVERFLOW;
  return BCF_OK;
#endif
}

bcf_err_t bcf_policy_plan(bcf_profile_id_t profile, const bcf_options_t *options,
                          size_t handle_bytes, bcf_plan_t *out) {
  if (out == NULL)
    return BCF_ERR_INVALID_PARAM;
  memset(out, 0, sizeof(*out));
  if (options == NULL || options->struct_size != sizeof(*options) ||
      options->initial_front_buckets == 0u ||
      options->initial_front_buckets > BCF_MAX_FRONT_BUCKETS)
    return BCF_ERR_INVALID_PARAM;
  const bcf_config_t *fixed = NULL;
  bcf_x_profile_t x_profile = BCF_X_PROFILE_53;
  bool variable = false, concurrent = false;
  uint32_t ceiling;
  switch (profile) {
  case BCF_PROFILE_53: fixed = &bcf53_config; ceiling = 7u; break;
  case BCF_PROFILE_36: fixed = &bcf36_config; ceiling = 15u; break;
  case BCF_PROFILE_52T:
    fixed = &bcf52t_config; ceiling = 7u; concurrent = true; break;
  case BCF_PROFILE_53X:
    variable = true; x_profile = BCF_X_PROFILE_53; ceiling = 3u; break;
  case BCF_PROFILE_36X:
    variable = true; x_profile = BCF_X_PROFILE_36; ceiling = 3u; break;
  case BCF_PROFILE_52TX:
    variable = true; x_profile = BCF_X_PROFILE_52T;
    ceiling = 3u; concurrent = true; break;
  default: return BCF_ERR_INVALID_PARAM;
  }
  if (options->max_expansions > ceiling ||
      (!concurrent && options->concurrency_slots != 0u))
    return BCF_ERR_INVALID_PARAM;

  bcf_plan_t plan = {0};
  plan.control_bytes = handle_bytes;
  if (concurrent) {
    uint32_t slots;
    size_t bytes;
    if (!bcf_gate_plan(options->concurrency_slots, &slots, &bytes) ||
        !policy_add(plan.control_bytes, bytes, &plan.control_bytes))
      return BCF_ERR_OVERFLOW;
  }
  plan.level_count = options->max_expansions + 1u;
  for (uint32_t level = 0u; level < plan.level_count; ++level) {
    if (variable) {
      bcf_x_generation_plan_t generation;
      bcf_err_t error = bcf_x_table_plan(x_profile,
          (uint32_t)options->initial_front_buckets, level, &generation);
      if (error != BCF_OK)
        return error;
      plan.active_owned_bytes[level] = generation.allocated_bytes;
      plan.candidate_owned_bytes[level] = generation.allocated_bytes;
      plan.logical_bytes[level] = generation.logical_bytes;
      plan.normalized_capacity[level] = generation.normalization_capacity;
    } else {
      bcf_filter_t generation;
      bcf_err_t error = bcf_internal_target_plan(fixed,
          options->initial_front_buckets, level, &generation);
      if (error != BCF_OK)
        return error;
      if (!policy_add(generation.front_allocation_bytes,
                      generation.back_allocation_bytes,
                      &plan.active_owned_bytes[level]) ||
          !policy_add(plan.active_owned_bytes[level], sizeof(generation),
                      &plan.candidate_owned_bytes[level]) ||
          !bcf_slot_capacity_for_geometry(&generation.cfg,
                      (size_t)generation.num_front_buckets,
                      &plan.normalized_capacity[level]))
        return BCF_ERR_OVERFLOW;
      /* All managed fixed profiles use 64-byte buckets without region slack. */
      plan.logical_bytes[level] = plan.active_owned_bytes[level];
    }
    size_t steady;
    if (!policy_add(plan.control_bytes, plan.active_owned_bytes[level], &steady))
      return BCF_ERR_OVERFLOW;
    if (level == 0u)
      plan.initial_total_bytes = steady;
    if (steady > plan.maximum_steady_total_bytes)
      plan.maximum_steady_total_bytes = steady;
    /* Direct jumps may skip any failed intermediate candidate. Only one
     * candidate exists at a time; every source/target pair is checked. */
    for (uint32_t source = 0u; source < level; ++source) {
      size_t peak;
      if (!policy_add(plan.control_bytes, plan.active_owned_bytes[source], &peak) ||
          !policy_add(peak, plan.candidate_owned_bytes[level], &peak))
        return BCF_ERR_OVERFLOW;
      if (peak > plan.maximum_growth_peak_bytes)
        plan.maximum_growth_peak_bytes = peak;
    }
  }
  if (plan.maximum_steady_total_bytes > plan.maximum_growth_peak_bytes)
    plan.maximum_growth_peak_bytes = plan.maximum_steady_total_bytes;
  if (options->max_owned_bytes != 0u &&
      plan.initial_total_bytes > options->max_owned_bytes)
    return BCF_ERR_FULL;
  *out = plan;
  return BCF_OK;
}
