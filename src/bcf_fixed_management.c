#include "bcf_fixed_management.h"
#include "bcf_management_test.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef DRAUGR_BCF_GROWTH_BENCHMARK
static _Thread_local bcf_growth_benchmark_stats_t fixed_growth_benchmark_stats;

static uint64_t fixed_growth_clock_ns(void) {
  struct timespec now;
  if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
    return 0u;
  return (uint64_t)now.tv_sec * UINT64_C(1000000000) +
         (uint64_t)now.tv_nsec;
}

static void fixed_growth_elapsed(uint64_t start, uint64_t *total) {
  uint64_t end = fixed_growth_clock_ns();
  if (start != 0u && end >= start && UINT64_MAX - *total >= end - start)
    *total += end - start;
}

void bcf_fixed_growth_benchmark_reset(void) {
  fixed_growth_benchmark_stats = (bcf_growth_benchmark_stats_t){0};
}

void bcf_fixed_growth_benchmark_read(bcf_growth_benchmark_stats_t *out) {
  if (out != NULL)
    *out = fixed_growth_benchmark_stats;
}
#else
void bcf_fixed_growth_benchmark_reset(void) {}
void bcf_fixed_growth_benchmark_read(bcf_growth_benchmark_stats_t *out) {
  if (out != NULL)
    *out = (bcf_growth_benchmark_stats_t){0};
}
#endif

#ifdef DRAUGR_BCF_MERGE_BENCHMARK
static _Thread_local bcf_merge_benchmark_stats_t fixed_merge_benchmark_stats;
bcf_merge_benchmark_stats_t *bcf_fixed_merge_benchmark_counters(void) {
  return &fixed_merge_benchmark_stats;
}
void bcf_fixed_merge_benchmark_reset(void) {
  fixed_merge_benchmark_stats = (bcf_merge_benchmark_stats_t){0};
}
void bcf_fixed_merge_benchmark_read(bcf_merge_benchmark_stats_t *out) {
  if (out != NULL) *out = fixed_merge_benchmark_stats;
}
#define FIXED_MERGE_COUNT(field_) (++fixed_merge_benchmark_stats.field_)
#define FIXED_MERGE_ADD(field_, value_)                                      \
  (fixed_merge_benchmark_stats.field_ += (uint64_t)(value_))
#define FIXED_MERGE_MAX(field_, value_)                                      \
  do {                                                                        \
    if (fixed_merge_benchmark_stats.field_ < (uint64_t)(value_))              \
      fixed_merge_benchmark_stats.field_ = (uint64_t)(value_);                \
  } while (0)
#else
void bcf_fixed_merge_benchmark_reset(void) {}
void bcf_fixed_merge_benchmark_read(bcf_merge_benchmark_stats_t *out) {
  if (out != NULL) *out = (bcf_merge_benchmark_stats_t){0};
}
#define FIXED_MERGE_COUNT(field_) ((void)0)
#define FIXED_MERGE_ADD(field_, value_) ((void)0)
#define FIXED_MERGE_MAX(field_, value_) ((void)0)
#endif

#ifdef DRAUGR_BCF_GROWTH_BENCHMARK
#define FIXED_GROWTH_BEGIN(name_) const uint64_t name_ = fixed_growth_clock_ns()
#define FIXED_GROWTH_END(name_, field_) \
  fixed_growth_elapsed((name_), &fixed_growth_benchmark_stats.field_)
#define FIXED_GROWTH_COUNT(field_) (++fixed_growth_benchmark_stats.field_)
#define FIXED_GROWTH_CLOSED_BEGIN(name_) ((name_) = fixed_growth_clock_ns())
#define FIXED_GROWTH_CLOSED_END(name_)                                      \
  fixed_growth_elapsed((name_),                                             \
                       &fixed_growth_benchmark_stats.closed_admission_ns)
#else
#define FIXED_GROWTH_BEGIN(name_) ((void)0)
#define FIXED_GROWTH_END(name_, field_) ((void)0)
#define FIXED_GROWTH_COUNT(field_) ((void)0)
#define FIXED_GROWTH_CLOSED_BEGIN(name_) ((void)0)
#define FIXED_GROWTH_CLOSED_END(name_) ((void)0)
#endif

static void fixed_error(bcf_err_t *out, bcf_err_t error) {
  if (out != NULL)
    *out = error;
}

static bool fixed_direct_merge_worthwhile(bcf_profile_id_t profile,
                                          size_t count,
                                          size_t target_capacity) {
  unsigned threshold;
  switch (profile) {
  case BCF_PROFILE_53:
    threshold = 85u;
    break;
  case BCF_PROFILE_52T:
    threshold = 70u;
    break;
  default:
    return false;
  }
  /* ceil(target_capacity * threshold / 100), without a size_t product. */
  size_t required = target_capacity / 100u * threshold;
  unsigned remainder =
      (unsigned)(target_capacity % 100u) * threshold;
  required += (remainder + 99u) / 100u;
  return count >= required;
}

#ifdef DRAUGR_BCF_TESTING
static bcf_managed_test_hook_t managed_test_hook;
static void *managed_test_context;
static _Thread_local bcf_err_t managed_test_pending_fixed_error;
static _Thread_local bcf_err_t managed_test_pending_x_error;
static _Thread_local bcf_err_t managed_test_validation_fixed_error;
static _Thread_local bcf_err_t managed_test_validation_x_error;
static _Thread_local bcf_err_t managed_test_candidate_fixed_error;
static _Thread_local bcf_err_t managed_test_candidate_x_error;
void bcf_managed_test_install(bcf_managed_test_hook_t hook, void *context) {
  assert(managed_test_hook == NULL);
  managed_test_hook = hook;
  managed_test_context = context;
}
void bcf_managed_test_remove(void) {
  managed_test_hook = NULL;
  managed_test_context = NULL;
}
void bcf_managed_test_point(bool dynamic_x, bcf_managed_test_phase_t phase) {
  if (managed_test_hook != NULL)
    managed_test_hook(dynamic_x, phase, managed_test_context);
}
void bcf_managed_test_force_pending_error(bool dynamic_x, bcf_err_t error) {
  assert(error != BCF_OK);
  if (dynamic_x)
    managed_test_pending_x_error = error;
  else
    managed_test_pending_fixed_error = error;
}
bcf_err_t bcf_managed_test_pending_result(bool dynamic_x, bcf_err_t result) {
  bcf_err_t *forced = dynamic_x ? &managed_test_pending_x_error
                                : &managed_test_pending_fixed_error;
  if (result == BCF_OK && *forced != BCF_OK) {
    result = *forced;
    *forced = BCF_OK;
  }
  return result;
}
void bcf_managed_test_force_validation_error(bool dynamic_x, bcf_err_t error) {
  assert(error != BCF_OK);
  if (dynamic_x)
    managed_test_validation_x_error = error;
  else
    managed_test_validation_fixed_error = error;
}
bcf_err_t bcf_managed_test_validation_result(bool dynamic_x,
                                             bcf_err_t result) {
  bcf_err_t *forced = dynamic_x ? &managed_test_validation_x_error
                                : &managed_test_validation_fixed_error;
  if (result == BCF_OK && *forced != BCF_OK) {
    result = *forced;
    *forced = BCF_OK;
  }
  return result;
}
void bcf_managed_test_force_candidate_error(bool dynamic_x, bcf_err_t error) {
  assert(error != BCF_OK);
  if (dynamic_x)
    managed_test_candidate_x_error = error;
  else
    managed_test_candidate_fixed_error = error;
}
bcf_err_t bcf_managed_test_candidate_result(bool dynamic_x, bcf_err_t result) {
  bcf_err_t *forced = dynamic_x ? &managed_test_candidate_x_error
                                : &managed_test_candidate_fixed_error;
  if (result == BCF_OK && *forced != BCF_OK) {
    result = *forced;
    *forced = BCF_OK;
  }
  return result;
}
#endif

static bcf_gate_t *fixed_gate(const bcf_fixed_descriptor_t *descriptor, void *handle) {
  return descriptor->gate_accessor == NULL ? NULL :
      descriptor->gate_accessor(handle);
}

size_t bcf_fixed_owned(const bcf_fixed_state_t *state) {
  return state->control_bytes + state->core.front_allocation_bytes +
         state->core.back_allocation_bytes;
}

void *bcf_fixed_create(const bcf_fixed_descriptor_t *descriptor,
                       const bcf_options_t *options, uint32_t level,
                       bcf_err_t *error) {
  bcf_plan_t plan;
  bcf_err_t status = bcf_policy_plan(descriptor->profile, options,
                                     descriptor->handle_bytes, &plan);
  if (status != BCF_OK) {
    fixed_error(error, status);
    return NULL;
  }
  if (level > options->max_expansions) {
    fixed_error(error, BCF_ERR_FULL);
    return NULL;
  }
  size_t steady = plan.control_bytes + plan.active_owned_bytes[level];
  if (options->max_owned_bytes != 0u && steady > options->max_owned_bytes) {
    fixed_error(error, BCF_ERR_FULL);
    return NULL;
  }
  bcf_fixed_state_t *state = aligned_alloc(descriptor->alignment,
                                          descriptor->handle_bytes);
  if (state == NULL) {
    fixed_error(error, BCF_ERR_ALLOC);
    return NULL;
  }
  memset(state, 0, descriptor->handle_bytes);
  bcf_gate_t *gate = fixed_gate(descriptor, state);
  if (gate != NULL && !bcf_gate_init(gate, options->concurrency_slots)) {
    free(state);
    fixed_error(error, BCF_ERR_ALLOC);
    return NULL;
  }
  status = bcf_internal_generation_init(&state->core, descriptor->base,
      options->initial_front_buckets, level);
  if (status != BCF_OK) {
    if (gate != NULL)
      bcf_gate_destroy(gate);
    free(state);
    fixed_error(error, status);
    return NULL;
  }
  state->policy.options = *options;
  state->control_bytes = plan.control_bytes;
  state->policy.peak_owned_bytes = steady;
  fixed_error(error, BCF_OK);
  return state;
}

void bcf_fixed_destroy(bcf_fixed_state_t *state, bcf_gate_t *gate) {
  if (state == NULL)
    return;
  bcf_internal_generation_dispose(&state->core);
  if (gate != NULL)
    bcf_gate_destroy(gate);
  free(state);
}

/* Called only after the public current-generation attempt returned FULL and
 * released every bucket lock and admission lease. The pending hash remains
 * the original caller value throughout all target-level retries. */
bcf_err_t bcf_fixed_grow_insert(bcf_fixed_state_t *state, bcf_gate_t *gate,
                                bcf_fixed_insert_fn insert, uint64_t hash) {
  bcf_err_t status = BCF_ERR_FULL;
  bool closed = false;
#ifdef DRAUGR_BCF_GROWTH_BENCHMARK
  uint64_t closed_start = 0u;
#endif
  if (gate != NULL) {
    FIXED_GROWTH_BEGIN(writer_wait_start);
    bcf_gate_writer_lock(gate);
    FIXED_GROWTH_END(writer_wait_start, writer_wait_ns);
    uint32_t lease = bcf_gate_enter(gate);
    status = insert(&state->core, hash);
    bcf_gate_leave(gate, lease);
    if (status != BCF_ERR_FULL)
      goto done;
  }
  /* Writer serialization prevents another adoption while the first candidate
   * is allocated with admission open. Only immutable/control geometry is read
   * below; payload enumeration begins after close_and_drain.
   *
   * One-off AArch64 qualification compared canonical private replay with this
   * generic single-source front transform.  The 64-front 0->1 PMU driver
   * (75% front pressure, all six profiles) reduced normalized aggregate
   * cycles by 46.7% and instructions by 45.6%; managed 512-front samples
   * reduced fixed migration component time by 25--54%.  Direct is therefore
   * selected for every fixed profile and every later target level.  The
   * generic transform also covers skipped levels; no duplicate one-level
   * splitter was retained without a separate material result. The raw
   * direct-growth artifacts were kept in an ignored local directory and are
   * not retained in this checkout.
   *
   * A direct candidate that cannot place source backyards or the pending key
   * resets and retries canonical replay at this same level.  Replay remains
   * the transactional fallback and independent construction reference. */
  bcf_config_t base = state->core.cfg;
  base.rem_bits = state->core.base_rem_bits;
  uint32_t level = state->core.expansion_level;
  for (;;) {
    status = bcf_policy_next_target_level(
        level, 0u, state->policy.options.max_expansions, &level);
    if (status != BCF_OK)
      break;
    bcf_filter_t dimensions;
    status = bcf_internal_target_plan(&base, state->policy.options.initial_front_buckets,
                                      level, &dimensions);
    if (status != BCF_OK)
      break;
    size_t candidate_bytes = sizeof(dimensions) + dimensions.front_allocation_bytes +
                             dimensions.back_allocation_bytes;
    size_t live = bcf_fixed_owned(state), peak;
    status = bcf_policy_candidate_peak(&state->policy, live, candidate_bytes, &peak);
    if (status != BCF_OK)
      break;
    status = BCF_MANAGED_TEST_CANDIDATE_RESULT(false, BCF_OK);
    if (status != BCF_OK)
      break;
    size_t candidate_peak = 0u;
    FIXED_GROWTH_BEGIN(allocation_start);
    bcf_filter_t *candidate = bcf_internal_target_create_tracked(&base,
        state->policy.options.initial_front_buckets, level, &status, &candidate_peak);
    FIXED_GROWTH_END(allocation_start, allocation_ns);
    assert(candidate_peak <= candidate_bytes);
    if (live + candidate_peak > state->policy.peak_owned_bytes)
      state->policy.peak_owned_bytes = live + candidate_peak;
    if (candidate == NULL)
      break;
    FIXED_GROWTH_COUNT(candidate_count);
    BCF_MANAGED_TEST_POINT(false, BCF_MANAGED_TEST_CANDIDATE_ALLOCATED);
    if (gate != NULL && !closed) {
      BCF_MANAGED_TEST_POINT(false, BCF_MANAGED_TEST_BEFORE_CLOSE);
      FIXED_GROWTH_CLOSED_BEGIN(closed_start);
      FIXED_GROWTH_BEGIN(drain_start);
      bcf_gate_close_and_drain(gate);
      FIXED_GROWTH_END(drain_start, drain_ns);
      closed = true;
      BCF_MANAGED_TEST_POINT(false, BCF_MANAGED_TEST_CLOSED_DRAINED);
      /* Allocation happened while admitted operations could still delete.
       * Retry before deciding that replacement is necessary. */
      FIXED_GROWTH_BEGIN(retry_start);
      status = insert(&state->core, hash);
      FIXED_GROWTH_END(retry_start, retry_ns);
      if (status != BCF_ERR_FULL) {
        BCF_MANAGED_TEST_POINT(false, BCF_MANAGED_TEST_BEFORE_DISCARD);
        FIXED_GROWTH_BEGIN(discard_start);
        bcf_internal_generation_destroy(candidate);
        FIXED_GROWTH_END(discard_start, discard_ns);
        FIXED_GROWTH_COUNT(discarded_candidate_count);
        break;
      }
    }
    FIXED_GROWTH_BEGIN(migration_start);
#if defined(__CPROVER__) || \
    (defined(DRAUGR_BCF_TESTING) && defined(BCF_MUTATE_PUBLISH_BEFORE_PENDING))
    /* Bounded controller proofs retain their established canonical-replay
     * composition boundary.  The direct tuple transform is proved locally;
     * modeling every concrete bucket rewrite here would duplicate that proof
     * at prohibitive CBMC cost. */
    status = bcf_internal_generation_migrate(&state->core, candidate);
#else
    status = bcf_internal_generation_migrate_direct(&state->core, candidate);
#endif
    FIXED_GROWTH_END(migration_start, migration_ns);
    /* Exhaustive reconstruction audits are diagnostics, not a construction
     * step. Release builds retain the builder's local checks and publish only
     * after the pending insertion succeeds; explicit validation stays available. */
#if !defined(NDEBUG)
    if (status == BCF_OK) {
      FIXED_GROWTH_BEGIN(validation_start);
      if (!bcf_filter_validate(candidate))
        status = BCF_ERR_INTEGRITY;
      FIXED_GROWTH_END(validation_start, validation_ns);
    }
#endif
    status = BCF_MANAGED_TEST_VALIDATION_RESULT(false, status);
#if defined(DRAUGR_BCF_TESTING) && \
    defined(BCF_MUTATE_PUBLISH_BEFORE_PENDING)
    /* Mutation control: publishing before the triggering insertion commits
     * violates the public transaction boundary.  The managed rollback test
     * forces the pending step to fail and must reject this build. */
    if (status == BCF_OK) {
      BCF_MANAGED_TEST_POINT(false, BCF_MANAGED_TEST_BEFORE_ADOPT);
      FIXED_GROWTH_BEGIN(commit_start);
      bcf_internal_generation_adopt(&state->core, candidate);
      FIXED_GROWTH_END(commit_start, commit_reclaim_ns);
      candidate = NULL;
      FIXED_GROWTH_BEGIN(pending_start);
      status = insert(&state->core, hash);
      FIXED_GROWTH_END(pending_start, pending_insert_ns);
      status = BCF_MANAGED_TEST_PENDING_RESULT(false, status);
      /* Intentionally do not restore the source generation. */
      break;
    }
#else
    if (status == BCF_OK) {
      FIXED_GROWTH_BEGIN(pending_start);
      status = insert(candidate, hash);
      FIXED_GROWTH_END(pending_start, pending_insert_ns);
    }
    status = BCF_MANAGED_TEST_PENDING_RESULT(false, status);
    if (status == BCF_ERR_FULL) {
      /* Direct migration has no semantic authority.  A valid private layout
       * can still reject the triggering record although canonical replay at
       * this exact level accepts it.  Reset is byte-complete and allocation
       * free, preserving the one-candidate peak while admission is closed. */
      bcf_err_t reset = bcf_internal_configured_reset(candidate);
      if (reset != BCF_OK) {
        status = reset;
      } else {
        FIXED_GROWTH_BEGIN(migration_start);
        status = bcf_internal_generation_migrate(&state->core, candidate);
        FIXED_GROWTH_END(migration_start, migration_ns);
#if !defined(NDEBUG)
        if (status == BCF_OK) {
          FIXED_GROWTH_BEGIN(validation_start);
          if (!bcf_filter_validate(candidate))
            status = BCF_ERR_INTEGRITY;
          FIXED_GROWTH_END(validation_start, validation_ns);
        }
#endif
        status = BCF_MANAGED_TEST_VALIDATION_RESULT(false, status);
        if (status == BCF_OK) {
          FIXED_GROWTH_BEGIN(pending_start);
          status = insert(candidate, hash);
          FIXED_GROWTH_END(pending_start, pending_insert_ns);
        }
        status = BCF_MANAGED_TEST_PENDING_RESULT(false, status);
      }
    }
    if (status == BCF_OK) {
      BCF_MANAGED_TEST_POINT(false, BCF_MANAGED_TEST_BEFORE_ADOPT);
      FIXED_GROWTH_BEGIN(commit_start);
      bcf_internal_generation_adopt(&state->core, candidate);
      FIXED_GROWTH_END(commit_start, commit_reclaim_ns);
      break;
    }
#endif
    BCF_MANAGED_TEST_POINT(false, BCF_MANAGED_TEST_BEFORE_DISCARD);
    FIXED_GROWTH_BEGIN(discard_start);
    bcf_internal_generation_destroy(candidate);
    FIXED_GROWTH_END(discard_start, discard_ns);
    FIXED_GROWTH_COUNT(discarded_candidate_count);
    if (status != BCF_ERR_FULL)
      break;
  }
done:
  if (gate != NULL) {
    if (closed) {
      bcf_gate_reopen(gate);
      FIXED_GROWTH_CLOSED_END(closed_start);
    }
    bcf_gate_writer_unlock(gate);
  }
  return status;
}

void *bcf_fixed_merge(const bcf_fixed_descriptor_t *descriptor,
                      const bcf_fixed_state_t *a, const bcf_fixed_state_t *b,
                      const bcf_options_t *options, bcf_err_t *error) {
  bcf_fixed_merge_benchmark_reset();
  fixed_error(error, BCF_ERR_INVALID_PARAM);
  if (a == NULL || b == NULL || options == NULL ||
      a->core.base_num_front_buckets != b->core.base_num_front_buckets ||
      a->core.base_rem_bits != b->core.base_rem_bits ||
      a->core.base_num_front_buckets != options->initial_front_buckets)
    return NULL;
  bcf_plan_t plan;
  bcf_err_t status = bcf_policy_plan(descriptor->profile, options,
                                     descriptor->handle_bytes, &plan);
  if (status != BCF_OK) {
    fixed_error(error, status);
    return NULL;
  }
  uint32_t level = a->core.expansion_level > b->core.expansion_level ?
      a->core.expansion_level : b->core.expansion_level;
  size_t left_count = bcf_filter_count(&a->core);
  size_t right_count = bcf_filter_count(&b->core);
  size_t expected;
  status = bcf_policy_count_sum(left_count, right_count, &expected);
  if (status != BCF_OK) {
    fixed_error(error, status);
    return NULL;
  }
  status = BCF_ERR_FULL;
  for (; level <= options->max_expansions; ++level) {
    FIXED_MERGE_COUNT(levels_attempted);
    /* normalized_capacity is an exact upper bound on addressable fixed slots,
     * not a placement guarantee. Exceeding it is nevertheless sufficient to
     * skip a destination that cannot possibly hold the multiset union. */
    if (expected > plan.normalized_capacity[level])
      continue;
    bcf_fixed_state_t *out = bcf_fixed_create(descriptor, options, level, &status);
    if (out == NULL)
      break;
    FIXED_MERGE_COUNT(candidates_allocated);
    FIXED_MERGE_MAX(peak_candidate_owned_bytes, bcf_fixed_owned(out));

    /* The complete builder stages the active tail on the heap. A finite
     * owned-byte policy retains the previous stack-only construction and
     * replay thresholds, including the BCF36 replay route. Unequal and
     * skipped levels retain the independently tuned sparse policy. */
    const uint32_t source_high = a->core.expansion_level >
                b->core.expansion_level ? a->core.expansion_level :
                b->core.expansion_level;
    const bool current_relation =
        a->core.expansion_level == b->core.expansion_level &&
        level == (uint32_t)a->core.expansion_level + 1u;
    const bool run_merge = current_relation && options->max_owned_bytes == 0u;
    const bool current_direct = current_relation && !run_merge &&
        fixed_direct_merge_worthwhile(
            descriptor->profile, expected, plan.normalized_capacity[level]);
    const bool sparse_direct = !current_relation &&
        (descriptor->profile == BCF_PROFILE_53 ||
         descriptor->profile == BCF_PROFILE_52T) &&
        (a->core.expansion_level != b->core.expansion_level ||
         level > source_high + 1u);
    const size_t smaller = left_count < right_count ? left_count : right_count;
    const size_t larger = left_count < right_count ? right_count : left_count;
    const bool delta = a->core.expansion_level == level &&
        b->core.expansion_level == level && larger && smaller <= larger / 8 &&
        !options->max_owned_bytes;
    const bool tried_direct = delta || run_merge || current_direct || sparse_direct;
    if (tried_direct) {
      FIXED_MERGE_COUNT(direct_attempts);
      if (delta) {
        FIXED_MERGE_COUNT(delta_attempts);
        status = bcf_internal_generation_merge_delta(
            left_count >= right_count ? &a->core : &b->core,
            left_count >= right_count ? &b->core : &a->core, smaller, &out->core);
      } else if (run_merge) {
        FIXED_MERGE_COUNT(run_attempts);
        status = bcf_internal_generation_merge_runs(
            &a->core, &b->core, &out->core);
      } else if (current_direct) {
        FIXED_MERGE_COUNT(front_attempts);
        status = bcf_internal_generation_merge_direct_fronts(
            &a->core, &b->core, &out->core);
      } else {
        FIXED_MERGE_COUNT(sparse_attempts);
        status = bcf_internal_generation_merge_direct_sparse(
            &a->core, &b->core, &out->core);
      }
      if (status == BCF_OK && bcf_filter_count(&out->core) != expected)
        status = BCF_ERR_INTEGRITY;
#if !defined(NDEBUG)
      if (status == BCF_OK && !bcf_filter_validate(&out->core))
        status = BCF_ERR_INTEGRITY;
#endif
      if (status == BCF_OK) {
        FIXED_MERGE_COUNT(direct_successes);
        FIXED_MERGE_ADD(direct_records_committed, expected);
        fixed_error(error, BCF_OK);
        return out;
      }
      if (status != BCF_ERR_FULL) {
        bcf_fixed_destroy(out, fixed_gate(descriptor, out));
        break;
      }
      FIXED_MERGE_COUNT(direct_full_failures);
      /* Only the complete builder decides fixed-tail feasibility. Keep
       * the same-level replay fallback for all routes, including injected
       * placement failures. Discard the private candidate first.
       *
       * Worst case for valid inputs, rejection occurs on the final residual
       * insertion after all source fronts and earlier back records were
       * processed.  For F source fronts and front capacity Cf, sparse
       * grouping adds only O(Cf) scratch and at most F*Cf front-spill
       * insertions before source-backyard replay. Fallback then replays the
       * complete N-record union at the same target. The failed candidate is
       * destroyed before replay allocation, preserving the one-candidate
       * peak. Integrity or overflow errors are not treated as a retry. */
      bcf_fixed_destroy(out, fixed_gate(descriptor, out));
      out = bcf_fixed_create(descriptor, options, level, &status);
      if (out == NULL)
        break;
      FIXED_MERGE_COUNT(candidates_allocated);
      FIXED_MERGE_MAX(peak_candidate_owned_bytes, bcf_fixed_owned(out));
    }

    /* Canonical replay deliberately remains live production code: it provides
     * transactional recovery from a rejected direct candidate, an independent
     * construction route for differential qualification, and the simpler
     * reference reconstruction. */
    FIXED_MERGE_COUNT(replay_attempts);
    FIXED_MERGE_ADD(replay_records_submitted, expected);
    status = bcf_internal_generation_migrate(&a->core, &out->core);
    if (status == BCF_OK)
      status = bcf_internal_generation_migrate(&b->core, &out->core);
    if (status == BCF_OK && bcf_filter_count(&out->core) != expected)
      status = BCF_ERR_INTEGRITY;
    if (status == BCF_OK) {
      fixed_error(error, BCF_OK);
      return out;
    }
    bcf_fixed_destroy(out, fixed_gate(descriptor, out));
    if (status == BCF_ERR_FULL) {
      FIXED_MERGE_COUNT(replay_full_failures);
      FIXED_MERGE_COUNT(target_full_failures);
    }
    if (status != BCF_ERR_FULL)
      break;
  }
  fixed_error(error, status);
  return NULL;
}

static bcf_err_t fixed_array_record(void *context, size_t index,
                                    uint64_t *record) {
  *record = ((const uint64_t *)context)[index];
  return BCF_OK;
}

void *bcf_fixed_restore_reader(const bcf_fixed_descriptor_t *descriptor,
    const bcf_record_stream_info_t *stream, bcf_fixed_record_reader_fn reader,
    void *context, size_t count, const bcf_options_t *options, bcf_err_t *error) {
  fixed_error(error, BCF_ERR_INTEGRITY);
  if (stream == NULL || stream->format_version != BCF_RECORD_STREAM_FORMAT_VERSION ||
      stream->profile != descriptor->profile ||
      stream->base_remainder_bits != descriptor->base->rem_bits ||
      stream->saved_level >= descriptor->base->rem_bits ||
      stream->base_front_buckets == 0u ||
      stream->base_front_buckets > BCF_MAX_FRONT_BUCKETS ||
      stream->record_count != count || (count != 0u && reader == NULL))
    return NULL;
  bcf_filter_t dimensions;
  if (bcf_internal_target_plan(descriptor->base, (size_t)stream->base_front_buckets,
                               stream->saved_level, &dimensions) != BCF_OK)
    return NULL;
  for (size_t i = 0u; i < count; ++i) {
    uint64_t record = 0u;
    bcf_err_t read_status = reader(context, i, &record);
    if (read_status != BCF_OK) {
      fixed_error(error, read_status);
      return NULL;
    }
    if ((record >> stream->base_remainder_bits) / descriptor->base->minibuckets >=
        stream->base_front_buckets)
      return NULL;
  }
  if (options == NULL || options->initial_front_buckets != stream->base_front_buckets) {
    fixed_error(error, BCF_ERR_INVALID_PARAM);
    return NULL;
  }
  bcf_plan_t plan;
  bcf_err_t status = bcf_policy_plan(descriptor->profile, options,
                                     descriptor->handle_bytes, &plan);
  if (status != BCF_OK) {
    fixed_error(error, status);
    return NULL;
  }
  status = BCF_ERR_FULL;
  for (uint32_t level = stream->saved_level; level <= options->max_expansions; ++level) {
    bcf_fixed_state_t *out = bcf_fixed_create(descriptor, options, level, &status);
    if (out == NULL)
      break;
    for (size_t i = 0u; i < count; ++i) {
      uint64_t record = 0u;
      status = reader(context, i, &record);
      if (status == BCF_OK)
        status = bcf_internal_generation_replay(&out->core, record);
      if (status != BCF_OK)
        break;
    }
    if (status == BCF_OK && bcf_filter_count(&out->core) != count)
      status = BCF_ERR_INTEGRITY;
    if (status == BCF_OK) {
      fixed_error(error, BCF_OK);
      return out;
    }
    bcf_fixed_destroy(out, fixed_gate(descriptor, out));
    if (status != BCF_ERR_FULL)
      break;
  }
  fixed_error(error, status);
  return NULL;
}

/* V1 has already checked every record, its geometry, and canonical order
 * before reaching this entry. A one-off Cortex-A720 PMU comparison used this
 * parser-trusted private replay as R1 and a direct owner builder as D, across
 * 4K--200K records and saved levels 0--3. D reduced fixed V1-load cycles by
 * 16--29% and retired instructions by 22--33% for BCF53, BCF36, and BCF52T;
 * it is therefore used for every validated V1 fixed stream, with no separate
 * size threshold. Direct construction has no semantic authority: a retryable
 * placement failure resets this private candidate and replays the same exact
 * stream at the same level. */
void *bcf_fixed_restore_reader_trusted_sorted(
    const bcf_fixed_descriptor_t *descriptor,
    const bcf_record_stream_info_t *stream, bcf_fixed_record_reader_fn reader,
    void *context, size_t count, const bcf_options_t *options, bcf_err_t *error) {
  fixed_error(error, BCF_ERR_INTEGRITY);
  if (descriptor == NULL || stream == NULL ||
      stream->format_version != BCF_RECORD_STREAM_FORMAT_VERSION ||
      stream->profile != descriptor->profile ||
      stream->base_remainder_bits != descriptor->base->rem_bits ||
      stream->saved_level >= descriptor->base->rem_bits ||
      stream->base_front_buckets == 0u ||
      stream->base_front_buckets > BCF_MAX_FRONT_BUCKETS ||
      stream->record_count != count || (count != 0u && reader == NULL))
    return NULL;
  bcf_filter_t dimensions;
  if (bcf_internal_target_plan(descriptor->base,
                               (size_t)stream->base_front_buckets,
                               stream->saved_level, &dimensions) != BCF_OK)
    return NULL;
  if (options == NULL ||
      options->initial_front_buckets != stream->base_front_buckets) {
    fixed_error(error, BCF_ERR_INVALID_PARAM);
    return NULL;
  }
  bcf_plan_t plan;
  bcf_err_t status = bcf_policy_plan(descriptor->profile, options,
                                     descriptor->handle_bytes, &plan);
  if (status != BCF_OK) {
    fixed_error(error, status);
    return NULL;
  }
  status = BCF_ERR_FULL;
  for (uint32_t level = stream->saved_level; level <= options->max_expansions;
       ++level) {
    bcf_fixed_state_t *out = bcf_fixed_create(descriptor, options, level, &status);
    if (out == NULL)
      break;
    status = bcf_internal_restore_sorted_fixed(&out->core, reader, context,
                                               count);
    if (status == BCF_ERR_FULL) {
      bcf_err_t reset = bcf_internal_configured_reset(&out->core);
      if (reset != BCF_OK)
        status = reset;
      else {
        for (size_t i = 0u; i < count; ++i) {
          uint64_t record = 0u;
          status = reader(context, i, &record);
          if (status == BCF_OK)
            status = bcf_internal_generation_replay(&out->core, record);
          if (status != BCF_OK)
            break;
        }
      }
    }
    if (status == BCF_OK && bcf_filter_count(&out->core) != count)
      status = BCF_ERR_INTEGRITY;
    if (status == BCF_OK) {
      fixed_error(error, BCF_OK);
      return out;
    }
    bcf_fixed_destroy(out, fixed_gate(descriptor, out));
    if (status != BCF_ERR_FULL)
      break;
  }
  fixed_error(error, status);
  return NULL;
}

void *bcf_fixed_restore(const bcf_fixed_descriptor_t *descriptor,
                        const bcf_record_stream_info_t *stream,
                        const uint64_t *records, size_t count,
                        const bcf_options_t *options, bcf_err_t *error) {
#if defined(BCF_CBMC_MUTATE_RESTORE_NULL_ARRAY_GUARD)
  /* Expected-failure control: omit the real rejection and stop at the
   * otherwise invalid fallthrough.  This keeps the mutation proof focused on
   * the public boundary instead of modeling unrelated restore allocation. */
  if (count != 0u && records == NULL) {
    __CPROVER_assert(false, "bcf_synthetic_restore_null_array_fixed");
    return NULL;
  }
#else
  if (count != 0u && records == NULL) {
    fixed_error(error, BCF_ERR_INVALID_PARAM);
    return NULL;
  }
#endif
  /* The public array wrapper establishes this before delegating to the
   * callback-based implementation, whose opaque context may legitimately be
   * NULL. Keep the boundary explicit for debug and CBMC contract checking. */
#if defined(__CBMC__)
  __CPROVER_assert(count == 0u || records != NULL,
                   "fixed restore array requires records for nonempty stream");
#else
  assert(count == 0u || records != NULL);
#endif
  return bcf_fixed_restore_reader(descriptor, stream, fixed_array_record,
      (void *)records, count, options, error);
}

void bcf_fixed_info(const bcf_fixed_state_t *state, bcf_profile_id_t profile,
                    uint32_t slots, size_t count, bcf_info_t *out) {
  const bcf_filter_t *core = &state->core;
  size_t capacity = 0u;
  bool valid = bcf_slot_capacity_for_geometry(&core->cfg,
                    (size_t)core->num_front_buckets, &capacity);
  assert(valid);
  (void)valid;
  *out = (bcf_info_t){
      .profile = profile, .capacity_kind = BCF_CAPACITY_FIXED_SLOTS,
      .base_front_buckets = core->base_num_front_buckets,
      .front_buckets = (size_t)core->num_front_buckets,
      .back_buckets = (size_t)core->num_back_buckets,
      .base_remainder_bits = core->base_rem_bits, .remainder_bits = core->cfg.rem_bits,
      .level = core->expansion_level, .max_expansions = state->policy.options.max_expansions,
      .front_capacity = core->cfg.front_capacity, .back_capacity = core->cfg.back_capacity,
      .concurrency_slots = slots, .count = count, .capacity = capacity,
      .logical_bytes = core->front_allocation_bytes + core->back_allocation_bytes,
      .allocated_bytes = bcf_fixed_owned(state),
      .peak_allocated_bytes = state->policy.peak_owned_bytes,
      .max_owned_bytes = state->policy.options.max_owned_bytes,
      .load_factor = capacity == 0u ? 0.0 : (double)count / (double)capacity,
  };
}
