#include "bcfx_management.h"
#include "bcf_management_test.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(BCF_CBMC_RELEASE_CONTROLLER_BINDING)
#if !defined(__CPROVER__) || !defined(NDEBUG)
#error "The release-controller binding requires CBMC and NDEBUG in production"
#endif
/* Proof-only observers establish that the production direct-builder branch
 * actually succeeds. They neither replace a builder nor constrain its result. */
extern void bcf_cbmc_release_growth_observe(bcf_err_t status);
extern void bcf_cbmc_release_merge_observe(bcf_err_t status);
#endif

#ifdef DRAUGR_BCF_GROWTH_BENCHMARK
static _Thread_local bcf_growth_benchmark_stats_t x_growth_benchmark_stats;

static uint64_t x_growth_clock_ns(void) {
  struct timespec now;
  if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
    return 0u;
  return (uint64_t)now.tv_sec * UINT64_C(1000000000) +
         (uint64_t)now.tv_nsec;
}

static void x_growth_elapsed(uint64_t start, uint64_t *total) {
  uint64_t end = x_growth_clock_ns();
  if (start != 0u && end >= start && UINT64_MAX - *total >= end - start)
    *total += end - start;
}

void bcf_x_growth_benchmark_reset(void) {
  x_growth_benchmark_stats = (bcf_growth_benchmark_stats_t){0};
}

void bcf_x_growth_benchmark_read(bcf_growth_benchmark_stats_t *out) {
  if (out != NULL)
    *out = x_growth_benchmark_stats;
}
#else
void bcf_x_growth_benchmark_reset(void) {}
void bcf_x_growth_benchmark_read(bcf_growth_benchmark_stats_t *out) {
  if (out != NULL)
    *out = (bcf_growth_benchmark_stats_t){0};
}
#endif

#ifdef DRAUGR_BCF_MERGE_BENCHMARK
static _Thread_local bcf_merge_benchmark_stats_t x_merge_benchmark_stats;
bcf_merge_benchmark_stats_t *bcf_x_merge_benchmark_counters(void) {
  return &x_merge_benchmark_stats;
}
void bcf_x_merge_benchmark_reset(void) {
  x_merge_benchmark_stats = (bcf_merge_benchmark_stats_t){0};
}
void bcf_x_merge_benchmark_read(bcf_merge_benchmark_stats_t *out) {
  if (out != NULL) *out = x_merge_benchmark_stats;
}
#define X_MERGE_COUNT(field_) (++x_merge_benchmark_stats.field_)
#define X_MERGE_ADD(field_, value_)                                      \
  (x_merge_benchmark_stats.field_ += (uint64_t)(value_))
#define X_MERGE_MAX(field_, value_)                                      \
  do {                                                                    \
    if (x_merge_benchmark_stats.field_ < (uint64_t)(value_))              \
      x_merge_benchmark_stats.field_ = (uint64_t)(value_);                \
  } while (0)
#else
void bcf_x_merge_benchmark_reset(void) {}
void bcf_x_merge_benchmark_read(bcf_merge_benchmark_stats_t *out) {
  if (out != NULL) *out = (bcf_merge_benchmark_stats_t){0};
}
#define X_MERGE_COUNT(field_) ((void)0)
#define X_MERGE_ADD(field_, value_) ((void)0)
#define X_MERGE_MAX(field_, value_) ((void)0)
#endif

#ifdef DRAUGR_BCF_GROWTH_BENCHMARK
#define X_GROWTH_BEGIN(name_) const uint64_t name_ = x_growth_clock_ns()
#define X_GROWTH_END(name_, field_) \
  x_growth_elapsed((name_), &x_growth_benchmark_stats.field_)
#define X_GROWTH_COUNT(field_) (++x_growth_benchmark_stats.field_)
#define X_GROWTH_CLOSED_BEGIN(name_) ((name_) = x_growth_clock_ns())
#define X_GROWTH_CLOSED_END(name_)                                      \
  x_growth_elapsed((name_), &x_growth_benchmark_stats.closed_admission_ns)
#else
#define X_GROWTH_BEGIN(name_) ((void)0)
#define X_GROWTH_END(name_, field_) ((void)0)
#define X_GROWTH_COUNT(field_) ((void)0)
#define X_GROWTH_CLOSED_BEGIN(name_) ((void)0)
#define X_GROWTH_CLOSED_END(name_) ((void)0)
#endif

static void x_error(bcf_err_t *out, bcf_err_t value) {
  if (out != NULL) *out = value;
}

/* CBMC reconstruction proofs retain the public replay boundary they model;
 * native private candidates can omit locks and repeated canonical checks. */
static bcf_err_t x_candidate_migrate(const bcf_x_table_t *source,
                                     bcf_x_table_t *target) {
#if defined(__CPROVER__) && !defined(BCF_CBMC_RELEASE_CONTROLLER_BINDING)
  return bcf_x_table_migrate(source, target);
#else
  return bcf_x_table_migrate_private(source, target);
#endif
}
static bcf_gate_t *x_gate(const bcf_x_descriptor_t *descriptor, void *handle) {
  return descriptor->gate_accessor == NULL ? NULL :
      descriptor->gate_accessor(handle);
}
size_t bcf_x_managed_owned(const bcf_x_state_t *state) {
  return state->control_bytes + bcf_x_table_allocated_bytes(state->table);
}
void bcf_x_managed_destroy(bcf_x_state_t *state, bcf_gate_t *gate) {
  if (state == NULL) return;
  bcf_x_table_destroy(state->table);
  if (gate != NULL) bcf_gate_destroy(gate);
  free(state);
}

void *bcf_x_managed_create(const bcf_x_descriptor_t *descriptor,
    const bcf_options_t *options, uint32_t level, bcf_err_t *error) {
  bcf_plan_t plan;
  bcf_err_t status = bcf_policy_plan(descriptor->profile, options,
                                     descriptor->handle_bytes, &plan);
  if (status != BCF_OK) {
    x_error(error, status);
    return NULL;
  }
  if (level > options->max_expansions) {
    x_error(error, BCF_ERR_FULL);
    return NULL;
  }
  size_t steady = plan.control_bytes + plan.active_owned_bytes[level];
  if (options->max_owned_bytes != 0u && steady > options->max_owned_bytes) {
    x_error(error, BCF_ERR_FULL);
    return NULL;
  }
  bcf_x_state_t *state = aligned_alloc(descriptor->alignment, descriptor->handle_bytes);
  if (state == NULL) {
    x_error(error, BCF_ERR_ALLOC);
    return NULL;
  }
  memset(state, 0, descriptor->handle_bytes);
  bcf_gate_t *gate = x_gate(descriptor, state);
  if (gate != NULL && !bcf_gate_init(gate, options->concurrency_slots)) {
    free(state);
    x_error(error, BCF_ERR_ALLOC);
    return NULL;
  }
  state->table = bcf_x_table_create_checked(descriptor->x_profile,
      (uint32_t)options->initial_front_buckets, level, &status);
  if (state->table == NULL) {
    if (gate != NULL) bcf_gate_destroy(gate);
    free(state);
    x_error(error, status);
    return NULL;
  }
  state->policy.options = *options;
  state->policy.peak_owned_bytes = steady;
  state->control_bytes = plan.control_bytes;
  x_error(error, BCF_OK);
  return state;
}

static bcf_err_t x_pending(bcf_x_table_t *table, bcf_x_insert_fn insert,
                           const bcf_x_pending_t *pending,
                           uint32_t *retained_x) {
  if (pending->kind == BCF_X_PENDING_RAW)
    return insert(table, pending->fingerprint, retained_x);
  bcf_err_t status =
      bcf_x_table_replay(table, pending->fingerprint, pending->retained_x);
  if (status == BCF_OK && retained_x != NULL)
    *retained_x = pending->retained_x;
  return status;
}

/* The public attempt exhausted raw insertion's shorter-width fallback, or
 * exact replay needs a larger encoding level. No lease survives this call. */
bcf_err_t bcf_x_managed_grow(bcf_x_state_t *state, bcf_gate_t *gate,
    bcf_x_insert_fn insert, const bcf_x_pending_t *pending,
    uint32_t *retained_x, uint32_t *preferred_x) {
  bool closed = false;
#ifdef DRAUGR_BCF_GROWTH_BENCHMARK
  uint64_t closed_start = 0u;
#endif
  bcf_err_t status = BCF_ERR_FULL;
  if (gate != NULL) {
    X_GROWTH_BEGIN(writer_wait_start);
    bcf_gate_writer_lock(gate);
    X_GROWTH_END(writer_wait_start, writer_wait_ns);
    uint32_t lease = bcf_gate_enter(gate);
    status = x_pending(state->table, insert, pending, retained_x);
    bcf_gate_leave(gate, lease);
    if (status != BCF_ERR_FULL) {
      if (status == BCF_OK && preferred_x != NULL)
        *preferred_x = state->table->level;
      goto done;
    }
  }
  /* The writer mutex makes the current table pointer and its level/base
   * controls stable while allocation overlaps admitted operations. No table
   * payload is traversed until admission is closed and drained.
   *
   * One-off AArch64 qualification compared exact private replay with direct
   * source-front reconstruction, retaining exact (h, ex, x) tags.  The
   * shared PMU driver reduced normalized aggregate cycles by 46.7% and
   * instructions by 45.6%; 512-front managed samples reduced X migration
   * component time by 81--83%.  All X profiles therefore use the generic
   * direct transform for higher target levels.  It supports skipped levels;
   * no one-level-only splitter or width-sensitive dispatch was retained.
   * The raw direct-growth artifacts were kept in an ignored local directory
   * and are not retained in this checkout.
   *
   * A retryable direct migration or pending-placement failure resets the
   * private table and uses exact replay at the same level.  Replay remains
   * the semantic fallback and independent differential reference. */
  const uint32_t minimum_level =
      pending->kind == BCF_X_PENDING_REPLAY ? pending->retained_x : 0u;
  uint32_t level = state->table->level;
  for (;;) {
    status = bcf_policy_next_target_level(
        level, minimum_level, state->policy.options.max_expansions, &level);
    if (status != BCF_OK)
      break;
    bcf_x_generation_plan_t dimensions;
    status = bcf_x_table_plan(state->table->profile, state->table->base_front_count,
                               level, &dimensions);
    if (status != BCF_OK) break;
    size_t live = bcf_x_managed_owned(state), allowed_peak;
    status = bcf_policy_candidate_peak(&state->policy, live,
                                        dimensions.allocated_bytes, &allowed_peak);
    if (status != BCF_OK) break;
    status = BCF_MANAGED_TEST_CANDIDATE_RESULT(true, BCF_OK);
    if (status != BCF_OK) break;
    size_t allocated_peak = 0u;
    X_GROWTH_BEGIN(allocation_start);
    bcf_x_table_t *candidate = bcf_x_table_create_tracked(state->table->profile,
        state->table->base_front_count, level, &status, &allocated_peak);
    X_GROWTH_END(allocation_start, allocation_ns);
    assert(allocated_peak <= dimensions.allocated_bytes);
    if (live + allocated_peak > state->policy.peak_owned_bytes)
      state->policy.peak_owned_bytes = live + allocated_peak;
    if (candidate == NULL) break;
    X_GROWTH_COUNT(candidate_count);
    BCF_MANAGED_TEST_POINT(true, BCF_MANAGED_TEST_CANDIDATE_ALLOCATED);
    if (gate != NULL && !closed) {
      BCF_MANAGED_TEST_POINT(true, BCF_MANAGED_TEST_BEFORE_CLOSE);
      X_GROWTH_CLOSED_BEGIN(closed_start);
      X_GROWTH_BEGIN(drain_start);
      bcf_gate_close_and_drain(gate);
      X_GROWTH_END(drain_start, drain_ns);
      closed = true;
      BCF_MANAGED_TEST_POINT(true, BCF_MANAGED_TEST_CLOSED_DRAINED);
      X_GROWTH_BEGIN(retry_start);
      status = x_pending(state->table, insert, pending, retained_x);
      X_GROWTH_END(retry_start, retry_ns);
      if (status != BCF_ERR_FULL) {
        if (status == BCF_OK && preferred_x != NULL)
          *preferred_x = state->table->level;
        BCF_MANAGED_TEST_POINT(true, BCF_MANAGED_TEST_BEFORE_DISCARD);
        X_GROWTH_BEGIN(discard_start);
        bcf_x_table_destroy(candidate);
        X_GROWTH_END(discard_start, discard_ns);
        X_GROWTH_COUNT(discarded_candidate_count);
        break;
      }
    }
    X_GROWTH_BEGIN(migration_start);
#if !defined(BCF_CBMC_RELEASE_CONTROLLER_BINDING) && \
    (defined(__CPROVER__) || \
     (defined(DRAUGR_BCF_TESTING) && defined(BCF_MUTATE_PUBLISH_BEFORE_PENDING)))
    /* Keep the bounded transaction proof on its canonical exact-replay
     * boundary; direct front mapping is verified as a local transform rather
     * than multiplying whole packed-table controller state. */
    status = x_candidate_migrate(state->table, candidate);
#else
    status = bcf_x_table_migrate_direct(state->table, candidate);
#endif
#if defined(__CPROVER__) && defined(BCF_CBMC_RELEASE_CONTROLLER_BINDING)
    bcf_cbmc_release_growth_observe(status);
#endif
    X_GROWTH_END(migration_start, migration_ns);
    /* Audit the complete tagged partition in debug builds. Release growth
     * relies on checked construction and a successful pending operation;
     * either kind of failure still discards the unpublished candidate. */
#if !defined(NDEBUG)
    if (status == BCF_OK) {
      X_GROWTH_BEGIN(validation_start);
      if (!bcf_x_table_validate(candidate))
        status = BCF_ERR_INTEGRITY;
      X_GROWTH_END(validation_start, validation_ns);
    }
#endif
    status = BCF_MANAGED_TEST_VALIDATION_RESULT(true, status);
#if defined(DRAUGR_BCF_TESTING) && \
    defined(BCF_MUTATE_PUBLISH_BEFORE_PENDING)
    /* Mutation control: the pending record is part of the replacement
     * transaction.  The managed rollback test must detect publishing the
     * migrated candidate before that record has committed. */
    if (status == BCF_OK) {
      BCF_MANAGED_TEST_POINT(true, BCF_MANAGED_TEST_BEFORE_ADOPT);
      X_GROWTH_BEGIN(commit_start);
      bcf_x_table_t *old = state->table;
      state->table = candidate;
      candidate = NULL;
      bcf_x_table_destroy(old);
      X_GROWTH_END(commit_start, commit_reclaim_ns);
      X_GROWTH_BEGIN(pending_start);
      status = x_pending(state->table, insert, pending, retained_x);
      X_GROWTH_END(pending_start, pending_insert_ns);
      status = BCF_MANAGED_TEST_PENDING_RESULT(true, status);
      if (status == BCF_OK && preferred_x != NULL)
        *preferred_x = state->table->level;
      /* Intentionally do not restore the source generation. */
      break;
    }
#else
    uint32_t candidate_retained = retained_x == NULL ? 0u : *retained_x;
    if (status == BCF_OK) {
      X_GROWTH_BEGIN(pending_start);
      status = x_pending(candidate, insert, pending, &candidate_retained);
      X_GROWTH_END(pending_start, pending_insert_ns);
    }
    status = BCF_MANAGED_TEST_PENDING_RESULT(true, status);
    if (status == BCF_ERR_FULL) {
      /* The direct candidate remains unpublished.  Resetting its complete
       * table image is infallible for this non-null private table and keeps
       * the fallback allocation-free inside closed admission. */
      bcf_err_t reset = bcf_x_table_reset(candidate);
      if (reset != BCF_OK) {
        status = reset;
      } else {
        X_GROWTH_BEGIN(migration_start);
        status = x_candidate_migrate(state->table, candidate);
        X_GROWTH_END(migration_start, migration_ns);
#if !defined(NDEBUG)
        if (status == BCF_OK) {
          X_GROWTH_BEGIN(validation_start);
          if (!bcf_x_table_validate(candidate))
            status = BCF_ERR_INTEGRITY;
          X_GROWTH_END(validation_start, validation_ns);
        }
#endif
        status = BCF_MANAGED_TEST_VALIDATION_RESULT(true, status);
        if (status == BCF_OK) {
          candidate_retained = retained_x == NULL ? 0u : *retained_x;
          X_GROWTH_BEGIN(pending_start);
          status = x_pending(candidate, insert, pending, &candidate_retained);
          X_GROWTH_END(pending_start, pending_insert_ns);
        }
        status = BCF_MANAGED_TEST_PENDING_RESULT(true, status);
      }
    }
    if (status == BCF_OK) {
      BCF_MANAGED_TEST_POINT(true, BCF_MANAGED_TEST_BEFORE_ADOPT);
      X_GROWTH_BEGIN(commit_start);
      bcf_x_table_t *old = state->table;
      state->table = candidate;
      bcf_x_table_destroy(old);
      X_GROWTH_END(commit_start, commit_reclaim_ns);
      if (retained_x != NULL)
        *retained_x = candidate_retained;
      if (preferred_x != NULL)
        *preferred_x = state->table->level;
      break;
    }
#endif
    BCF_MANAGED_TEST_POINT(true, BCF_MANAGED_TEST_BEFORE_DISCARD);
    X_GROWTH_BEGIN(discard_start);
    bcf_x_table_destroy(candidate);
    X_GROWTH_END(discard_start, discard_ns);
    X_GROWTH_COUNT(discarded_candidate_count);
    if (status != BCF_ERR_FULL) break;
  }
done:
  if (gate != NULL) {
    if (closed) {
      bcf_gate_reopen(gate);
      X_GROWTH_CLOSED_END(closed_start);
    }
    bcf_gate_writer_unlock(gate);
  }
  return status;
}

void *bcf_x_managed_merge(const bcf_x_descriptor_t *descriptor,
    const bcf_x_state_t *a, const bcf_x_state_t *b, const bcf_options_t *options,
    bcf_err_t *error) {
  bcf_x_merge_benchmark_reset();
  x_error(error, BCF_ERR_INVALID_PARAM);
  if (a == NULL || b == NULL || options == NULL ||
      a->table->profile != b->table->profile ||
      a->table->base_front_count != b->table->base_front_count ||
      a->table->base_front_count != options->initial_front_buckets)
    return NULL;
  bcf_plan_t plan;
  bcf_err_t status = bcf_policy_plan(descriptor->profile, options,
                                     descriptor->handle_bytes, &plan);
  if (status != BCF_OK) {
    x_error(error, status);
    return NULL;
  }
  size_t left = bcf_x_table_count(a->table), right = bcf_x_table_count(b->table);
#if defined(__CPROVER__) && defined(BCF_CBMC_RECON_MERGE_DEDUP_SELF)
  /* Sensitivity control: treating self-merge as set union loses one copy. */
  if (a == b) right = 0u;
#endif
  size_t expected;
  status = bcf_policy_count_sum(left, right, &expected);
  if (status != BCF_OK) {
    x_error(error, status);
    return NULL;
  }
  uint32_t first = a->table->level > b->table->level ? a->table->level : b->table->level;
  status = BCF_ERR_FULL;
  for (uint32_t level = first; level <= options->max_expansions; ++level) {
    X_MERGE_COUNT(levels_attempted);
    bcf_x_state_t *out = bcf_x_managed_create(descriptor, options, level, &status);
    if (out == NULL) break;
    X_MERGE_COUNT(candidates_allocated);
    X_MERGE_MAX(peak_candidate_owned_bytes, bcf_x_managed_owned(out));
    /* Equal-level inputs contribute to one or two consecutive children
     * per parent. Other relationships need the sparse owner iterator. */
    bool direct_attempted = false;
    bool current_direct = false;
#if !defined(__CPROVER__) || defined(BCF_CBMC_RELEASE_CONTROLLER_BINDING)
    current_direct = a->table->level == b->table->level &&
        (level == a->table->level || level == a->table->level + 1u);
    direct_attempted = true;
#endif
    if (direct_attempted) {
      X_MERGE_COUNT(direct_attempts);
      if (current_direct)
        X_MERGE_COUNT(x_current_attempts);
      else
        X_MERGE_COUNT(sparse_attempts);
      status = current_direct
          ? bcf_x_table_merge_direct(a->table, b->table, out->table)
          : bcf_x_table_merge_direct_sparse(a->table, b->table, out->table);
#if defined(__CPROVER__) && defined(BCF_CBMC_RELEASE_CONTROLLER_BINDING)
      bcf_cbmc_release_merge_observe(status);
#endif
      if (status == BCF_OK && bcf_x_table_count(out->table) != expected)
        status = BCF_ERR_INTEGRITY;
#if !defined(NDEBUG)
      if (status == BCF_OK && !bcf_x_table_validate(out->table))
        status = BCF_ERR_INTEGRITY;
#endif
    }
    if (direct_attempted && status != BCF_OK) {
      if (status != BCF_ERR_FULL) {
        bcf_x_managed_destroy(out, x_gate(descriptor, out));
        break;
      }
      X_MERGE_COUNT(direct_full_failures);
      /* The bulk front layout has no semantic authority. Discard every byte
       * it touched and retry exact replay at this same destination level. */
      bcf_x_managed_destroy(out, x_gate(descriptor, out));
      out = bcf_x_managed_create(descriptor, options, level, &status);
      if (out == NULL)
        break;
      X_MERGE_COUNT(candidates_allocated);
      X_MERGE_MAX(peak_candidate_owned_bytes, bcf_x_managed_owned(out));
      direct_attempted = false;
    }
    /* Exact replay deliberately remains live production code: it provides
     * transactional recovery from a rejected direct candidate, an independent
     * construction route for differential qualification, and the simpler
     * reference reconstruction for retained-X records. */
    if (!direct_attempted) {
      X_MERGE_COUNT(replay_attempts);
      X_MERGE_ADD(replay_records_submitted, expected);
      status = x_candidate_migrate(a->table, out->table);
    }
#if defined(__CPROVER__) && defined(BCF_CBMC_RECON_MERGE_DEDUP_SELF)
    if (status == BCF_OK && a != b)
      status = x_candidate_migrate(b->table, out->table);
#elif defined(__CPROVER__) && defined(BCF_CBMC_RECON_MERGE_DROP_RIGHT)
    /* Sensitivity control: the real count guard must reject a destination
     * missing the right input; the public success obligation must then fail. */
#else
    if (!direct_attempted && status == BCF_OK)
      status = x_candidate_migrate(b->table, out->table);
#endif
    if (status == BCF_OK && bcf_x_table_count(out->table) != expected)
      status = BCF_ERR_INTEGRITY;
    if (status == BCF_OK) {
      if (direct_attempted) {
        X_MERGE_COUNT(direct_successes);
        X_MERGE_ADD(direct_records_committed, expected);
      }
      x_error(error, BCF_OK);
      return out;
    }
    bcf_x_managed_destroy(out, x_gate(descriptor, out));
    if (status == BCF_ERR_FULL) {
      X_MERGE_COUNT(replay_full_failures);
      X_MERGE_COUNT(target_full_failures);
    }
    if (status != BCF_ERR_FULL) break;
  }
  x_error(error, status);
  return NULL;
}

static bcf_err_t x_array_record(void *context, size_t index,
                                bcf_x_fingerprint_t *record) {
  *record = ((const bcf_x_fingerprint_t *)context)[index];
  return BCF_OK;
}

void *bcf_x_managed_restore_reader(const bcf_x_descriptor_t *descriptor,
    const bcf_record_stream_info_t *stream, bcf_x_record_reader_fn reader,
    void *context, size_t count, const bcf_options_t *options, bcf_err_t *error) {
  x_error(error, BCF_ERR_INTEGRITY);
  bcf_x_geometry_t geometry;
  if (!bcf_x_geometry(descriptor->x_profile, &geometry))
    return NULL;
  if (stream == NULL || stream->format_version != BCF_RECORD_STREAM_FORMAT_VERSION ||
      stream->profile != descriptor->profile ||
      stream->base_remainder_bits != geometry.base_remainder_bits ||
      stream->saved_level > geometry.maximum_x ||
      stream->base_front_buckets == 0u || stream->base_front_buckets > BCF_MAX_FRONT_BUCKETS ||
      stream->record_count != count || (count != 0u && reader == NULL))
    return NULL;
  bcf_x_generation_plan_t dimensions;
  if (bcf_x_table_plan(descriptor->x_profile, (uint32_t)stream->base_front_buckets,
                        stream->saved_level, &dimensions) != BCF_OK)
    return NULL;
  for (size_t i = 0u; i < count; ++i) {
    bcf_x_fingerprint_t record = {0u, 0u};
    bcf_err_t read_status = reader(context, i, &record);
    if (read_status != BCF_OK) {
      x_error(error, read_status);
      return NULL;
    }
    if (record.retained_x > stream->saved_level ||
        !bcf_x_replay_valid(descriptor->x_profile, (uint32_t)stream->base_front_buckets,
                            record.canonical_fingerprint, record.retained_x))
      return NULL;
  }
  if (options == NULL || options->initial_front_buckets != stream->base_front_buckets) {
    x_error(error, BCF_ERR_INVALID_PARAM);
    return NULL;
  }
  bcf_plan_t plan;
  bcf_err_t status = bcf_policy_plan(descriptor->profile, options,
                                     descriptor->handle_bytes, &plan);
  if (status != BCF_OK) {
    x_error(error, status);
    return NULL;
  }
  status = BCF_ERR_FULL;
  for (uint32_t level = stream->saved_level; level <= options->max_expansions; ++level) {
    bcf_x_state_t *out = bcf_x_managed_create(descriptor, options, level, &status);
    if (out == NULL) break;
    for (size_t i = 0u; i < count; ++i) {
      bcf_x_fingerprint_t record = {0u, 0u};
      status = reader(context, i, &record);
      if (status == BCF_OK)
        status = bcf_x_table_replay(out->table, record.canonical_fingerprint,
                                    record.retained_x);
      if (status != BCF_OK) break;
    }
    if (status == BCF_OK && bcf_x_table_count(out->table) != count)
      status = BCF_ERR_INTEGRITY;
    if (status == BCF_OK) {
      x_error(error, BCF_OK);
      return out;
    }
    bcf_x_managed_destroy(out, x_gate(descriptor, out));
    if (status != BCF_ERR_FULL) break;
  }
  x_error(error, status);
  return NULL;
}

/* V1 parsing has validated framing, CRC, exact tags, and canonical order.
 * A one-off Cortex-A720 PMU comparison used parser-trusted private exact
 * replay as R1 and the sorted owner builder as D, over level-zero and
 * expanded level 2/3 streams. D reduced V1-load cycles by 52--74% and
 * retired instructions by 53--75% for BCF53X, BCF36X, and BCF52TX; it is
 * retained for every validated V1 X stream. Direct sorted construction
 * remains optional semantically: a retryable failure resets this private
 * table and retries private exact replay at the same level before growth is
 * considered. */
void *bcf_x_managed_restore_reader_trusted_sorted(
    const bcf_x_descriptor_t *descriptor,
    const bcf_record_stream_info_t *stream, bcf_x_record_reader_fn reader,
    void *context, size_t count, const bcf_options_t *options, bcf_err_t *error) {
  x_error(error, BCF_ERR_INTEGRITY);
  if (descriptor == NULL || stream == NULL ||
      stream->format_version != BCF_RECORD_STREAM_FORMAT_VERSION ||
      stream->profile != descriptor->profile ||
      stream->base_front_buckets == 0u ||
      stream->base_front_buckets > BCF_MAX_FRONT_BUCKETS ||
      stream->record_count != count || (count != 0u && reader == NULL))
    return NULL;
  bcf_x_geometry_t geometry;
  if (!bcf_x_geometry(descriptor->x_profile, &geometry) ||
      stream->base_remainder_bits != geometry.base_remainder_bits ||
      stream->saved_level > geometry.maximum_x)
    return NULL;
  bcf_x_generation_plan_t dimensions;
  if (bcf_x_table_plan(descriptor->x_profile,
                       (uint32_t)stream->base_front_buckets,
                       stream->saved_level, &dimensions) != BCF_OK)
    return NULL;
  if (options == NULL ||
      options->initial_front_buckets != stream->base_front_buckets) {
    x_error(error, BCF_ERR_INVALID_PARAM);
    return NULL;
  }
  bcf_plan_t plan;
  bcf_err_t status = bcf_policy_plan(descriptor->profile, options,
                                     descriptor->handle_bytes, &plan);
  if (status != BCF_OK) {
    x_error(error, status);
    return NULL;
  }
  status = BCF_ERR_FULL;
  for (uint32_t level = stream->saved_level; level <= options->max_expansions;
       ++level) {
    bcf_x_state_t *out = bcf_x_managed_create(descriptor, options, level, &status);
    if (out == NULL)
      break;
    status = bcf_x_table_restore_sorted(out->table, reader, context, count);
    if (status == BCF_ERR_FULL) {
      bcf_err_t reset = bcf_x_table_reset(out->table);
      if (reset != BCF_OK)
        status = reset;
      else {
        for (size_t i = 0u; i < count; ++i) {
          bcf_x_fingerprint_t record = {0u, 0u};
          status = reader(context, i, &record);
          if (status == BCF_OK)
            status = bcf_x_table_replay_private(out->table,
                                                record.canonical_fingerprint,
                                                record.retained_x);
          if (status != BCF_OK)
            break;
        }
      }
    }
    if (status == BCF_OK && bcf_x_table_count(out->table) != count)
      status = BCF_ERR_INTEGRITY;
    if (status == BCF_OK) {
      x_error(error, BCF_OK);
      return out;
    }
    bcf_x_managed_destroy(out, x_gate(descriptor, out));
    if (status != BCF_ERR_FULL)
      break;
  }
  x_error(error, status);
  return NULL;
}

void *bcf_x_managed_restore(const bcf_x_descriptor_t *descriptor,
    const bcf_record_stream_info_t *stream, const bcf_x_fingerprint_t *records,
    size_t count, const bcf_options_t *options, bcf_err_t *error) {
#if defined(BCF_CBMC_MUTATE_RESTORE_NULL_ARRAY_GUARD)
  /* See the fixed counterpart: expected-failure instrumentation terminates
   * the omitted rejection at this API boundary. */
  if (count != 0u && records == NULL) {
    __CPROVER_assert(false, "bcf_synthetic_restore_null_array_x");
    return NULL;
  }
#else
  if (count != 0u && records == NULL) {
    x_error(error, BCF_ERR_INVALID_PARAM);
    return NULL;
  }
#endif
  /* This array-wrapper precondition is intentionally separate from the
   * callback restore path, where a NULL opaque context is valid. */
#if defined(__CBMC__)
  __CPROVER_assert(count == 0u || records != NULL,
                   "X restore array requires records for nonempty stream");
#else
  assert(count == 0u || records != NULL);
#endif
  return bcf_x_managed_restore_reader(descriptor, stream, x_array_record,
      (void *)records, count, options, error);
}

void bcf_x_managed_info(const bcf_x_state_t *state, bcf_profile_id_t profile,
                         uint32_t slots, bcf_info_t *out) {
  const bcf_x_table_t *table = state->table;
  size_t count = bcf_x_table_count(table);
  size_t capacity = bcf_x_table_max_x_slot_capacity(table);
  *out = (bcf_info_t){
    .profile = profile, .capacity_kind = BCF_CAPACITY_MAX_X_NORMALIZATION,
    .base_front_buckets = table->base_front_count, .front_buckets = table->front_count,
    .back_buckets = table->back_count, .base_remainder_bits = table->geometry.base_remainder_bits,
    .remainder_bits = table->geometry.base_remainder_bits - table->level,
    .level = table->level, .max_expansions = state->policy.options.max_expansions,
    .front_capacity = table->front_capacity, .back_capacity = table->back_capacity,
    .concurrency_slots = slots, .count = count, .capacity = capacity,
    .logical_bytes = bcf_x_table_logical_bytes(table),
    .allocated_bytes = bcf_x_managed_owned(state),
    .peak_allocated_bytes = state->policy.peak_owned_bytes,
    .max_owned_bytes = state->policy.options.max_owned_bytes,
    .load_factor = capacity == 0u ? 0.0 : (double)count / (double)capacity,
  };
}
