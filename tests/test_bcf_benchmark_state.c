/* Exercise the stateful churn helper in the benchmark driver with a controlled
 * replacement failure.  The production worker must stop before it reuses the
 * deleted key as though the replacement had succeeded. */
#define DRAUGR_BCF_BENCHMARK_TESTING
#define main bcf_benchmark_program_main
#include "../benchmarks/bcf/bcf_benchmark.c"
#undef main

typedef struct {
  size_t deletes;
  size_t inserts;
} failing_churn_context_t;

/* A small adapter lets this translation-unit test exercise the benchmark
 * driver itself after prefill, without relying on a real filter to manufacture
 * allocation or integrity failures. */
typedef struct {
  size_t prefill_remaining;
  size_t count;
  size_t inserts;
  size_t deletes;
  size_t lookups;
  uint64_t observed_insert_keys[8];
  bcf_err_t insert_status;
  bcf_err_t delete_status;
  bcf_batch_result_t batch_insert_result;
} controlled_mutation_context_t;

static controlled_mutation_context_t *controlled_mutation_context;

static void *controlled_mutation_create(const options_t *options) {
  (void)options;
  return controlled_mutation_context;
}

static void controlled_mutation_destroy(void *opaque) { (void)opaque; }

static bcf_err_t controlled_mutation_insert(void *opaque,
                                             uint64_t fingerprint) {
  controlled_mutation_context_t *context = opaque;
  if (context->inserts < sizeof(context->observed_insert_keys) /
                             sizeof(context->observed_insert_keys[0]))
    context->observed_insert_keys[context->inserts] = fingerprint;
  ++context->inserts;
  if (context->prefill_remaining != 0u) {
    --context->prefill_remaining;
    ++context->count;
    return BCF_OK;
  }
  return context->insert_status;
}

static bcf_err_t controlled_mutation_delete(void *opaque,
                                             uint64_t fingerprint) {
  (void)fingerprint;
  controlled_mutation_context_t *context = opaque;
  ++context->deletes;
  return context->delete_status;
}

static bool controlled_mutation_lookup(void *opaque, uint64_t fingerprint) {
  (void)fingerprint;
  ++((controlled_mutation_context_t *)opaque)->lookups;
  return false;
}

static bcf_batch_result_t controlled_mutation_batch_insert(
    void *opaque, const uint64_t *fingerprints, size_t count) {
  (void)fingerprints;
  controlled_mutation_context_t *context = opaque;
  assert(context->batch_insert_result.completed <= count);
  context->count += context->batch_insert_result.completed;
  return context->batch_insert_result;
}

static size_t controlled_mutation_count(void *opaque) {
  return ((controlled_mutation_context_t *)opaque)->count;
}

static bool controlled_mutation_validate(void *opaque) {
  (void)opaque;
  return true;
}

static size_t controlled_mutation_capacity(void *opaque) {
  (void)opaque;
  return 16u;
}

static size_t controlled_mutation_bytes(void *opaque) {
  (void)opaque;
  return 64u;
}

static const variant_t controlled_mutation_variant = {
    .name = "controlled",
    .create = controlled_mutation_create,
    .destroy = controlled_mutation_destroy,
    .insert = controlled_mutation_insert,
    .lookup = controlled_mutation_lookup,
    .delete_one = controlled_mutation_delete,
    .batch_insert = controlled_mutation_batch_insert,
    .count = controlled_mutation_count,
    .validate = controlled_mutation_validate,
    .normalization_capacity = controlled_mutation_capacity,
    .logical_bytes = controlled_mutation_bytes,
    .allocated_bytes = controlled_mutation_bytes,
    .remainder_bits = 8u,
};

/* The benchmark timing boundary must exclude post-loop inspection.  A fake
 * clock makes this deterministic: diagnostic callbacks advance it, while the
 * requested mutation operations do not. */
typedef struct {
  size_t count;
  double diagnostic_seconds;
  unsigned diagnostic_calls;
} timing_context_t;

static timing_context_t *timing_context;
static double timing_now_seconds;

static double timing_now(void) { return timing_now_seconds; }

static void timing_diagnostic(timing_context_t *context) {
  ++context->diagnostic_calls;
  timing_now_seconds += context->diagnostic_seconds;
}

static void *timing_create(const options_t *options) {
  (void)options;
  return timing_context;
}

static void timing_destroy(void *opaque) { (void)opaque; }

static bcf_err_t timing_insert(void *opaque, uint64_t fingerprint) {
  (void)fingerprint;
  ++((timing_context_t *)opaque)->count;
  return BCF_OK;
}

static bcf_err_t timing_delete(void *opaque, uint64_t fingerprint) {
  (void)fingerprint;
  timing_context_t *context = opaque;
  assert(context->count != 0u);
  --context->count;
  return BCF_OK;
}

static bool timing_validate(void *opaque) {
  timing_diagnostic(opaque);
  return true;
}

static size_t timing_count(void *opaque) {
  timing_context_t *context = opaque;
  timing_diagnostic(context);
  return context->count;
}

static size_t timing_capacity(void *opaque) {
  timing_diagnostic(opaque);
  return 16u;
}

static size_t timing_bytes(void *opaque) {
  (void)opaque;
  return 64u;
}

static const variant_t timing_variant = {
    .name = "timing",
    .create = timing_create,
    .destroy = timing_destroy,
    .insert = timing_insert,
    .delete_one = timing_delete,
    .count = timing_count,
    .validate = timing_validate,
    .normalization_capacity = timing_capacity,
    .logical_bytes = timing_bytes,
    .allocated_bytes = timing_bytes,
    .remainder_bits = 8u,
};

static options_t controlled_options(const char *query_set, size_t operations,
                                    size_t batch_size) {
  return (options_t){.workload = "throughput",
                     .variant = "controlled",
                     .operation = "insert",
                     .query_set = query_set,
                     .merge_mode = "public",
                     .front_skew = "uniform",
                     .interface = "static",
                     .dynamic_size = "auto",
                     .initial_state = "populated",
                     .buckets = 1u,
                     .items = 1u,
                     .operations = operations,
                     .batch = batch_size,
                     .trials = 1u,
                     .threads = 1u,
                     .seed = UINT64_C(42),
                     .master_seed = UINT64_C(42)};
}

static result_t capture_scalar_result(controlled_mutation_context_t *context,
                                      const char *query_set,
                                      bench_operation_t operation) {
  result_t result = {0};
  const size_t operations =
      operation == BCF_BENCH_DELETE && !strcmp(query_set, "present") ? 1u : 2u;
  options_t options = controlled_options(query_set, operations, 1u);
  controlled_mutation_context = context;
  captured_result = &result;
  scalar(&controlled_mutation_variant, &options, operation);
  captured_result = NULL;
  controlled_mutation_context = NULL;
  return result;
}

static result_t capture_batch_result(controlled_mutation_context_t *context,
                                     size_t operations, size_t batch_size) {
  result_t result = {0};
  options_t options =
      controlled_options("present", operations, batch_size);
  controlled_mutation_context = context;
  captured_result = &result;
  batch(&controlled_mutation_variant, &options, BCF_BENCH_INSERT);
  captured_result = NULL;
  controlled_mutation_context = NULL;
  return result;
}

static result_t capture_load_result(controlled_mutation_context_t *context,
                                    size_t operations) {
  result_t result = {0};
  options_t options = controlled_options("present", operations, 1u);
  options.workload = "load";
  controlled_mutation_context = context;
  captured_result = &result;
  load(&controlled_mutation_variant, &options);
  captured_result = NULL;
  controlled_mutation_context = NULL;
  return result;
}

static result_t capture_timing_result(const char *workload,
                                      timing_context_t *context) {
  result_t result = {0};
  options_t options = controlled_options("present", 1u, 1u);
  options.workload = workload;
  timing_context = context;
  captured_result = &result;
  if (!strcmp(workload, "load"))
    load(&timing_variant, &options);
  else {
    assert(!strcmp(workload, "aging"));
    aging(&timing_variant, &options);
  }
  captured_result = NULL;
  timing_context = NULL;
  return result;
}

static bcf_err_t failing_delete(void *opaque, uint64_t fingerprint) {
  (void)fingerprint;
  failing_churn_context_t *context = opaque;
  ++context->deletes;
  return BCF_OK;
}

static bcf_err_t failing_insert(void *opaque, uint64_t fingerprint) {
  (void)fingerprint;
  failing_churn_context_t *context = opaque;
  ++context->inserts;
  return BCF_ERR_FULL;
}

static bool one_key_shift(const uint64_t *earlier, const uint64_t *later,
                          size_t count) {
  if (earlier == NULL || later == NULL || count < 2u)
    return false;
  for (size_t i = 0u; i + 1u < count; ++i)
    if (earlier[i + 1u] != later[i])
      return false;
  return true;
}

int main(void) {
  const variant_t variant = {.delete_one = failing_delete,
                             .insert = failing_insert};
  failing_churn_context_t context = {0u, 0u};
  uint64_t live[] = {UINT64_C(0x1234)};
  worker_t worker = {.v = &variant,
                     .filter = &context,
                     .keys = live,
                     .seed = UINT64_C(42),
                     .key_count = 1u,
                     .operation_error = BCF_OK};

  size_t pair = 0u;
  for (; pair < 2u; ++pair)
    if (!worker_churn_pair(&worker, pair))
      break;

  assert(pair == 0u);
  assert(worker.completed == 2u);
  assert(worker.successes == 1u);
  assert(worker.operation_error == BCF_ERR_FULL);
  assert(context.deletes == 1u);
  assert(context.inserts == 1u);
  assert(live[0] == UINT64_C(0x1234));

  /* Pure scalar mutation loops must censor unexpected library errors rather
   * than reducing them to ordinary unsuccessful operations. */
  controlled_mutation_context_t controlled = {
      .prefill_remaining = 1u, .insert_status = BCF_ERR_ALLOC};
  result_t result =
      capture_scalar_result(&controlled, "present", BCF_BENCH_INSERT);
  assert(result.completed == 1u);
  assert(result.successes == 0u);
  assert(result.operation_error == BCF_ERR_ALLOC);
  assert(controlled.inserts == 2u);

  controlled = (controlled_mutation_context_t){
      .prefill_remaining = 1u, .delete_status = BCF_ERR_INTEGRITY};
  result = capture_scalar_result(&controlled, "present", BCF_BENCH_DELETE);
  assert(result.completed == 1u);
  assert(result.successes == 0u);
  assert(result.operation_error == BCF_ERR_INTEGRITY);
  assert(controlled.deletes == 1u);

  /* FULL insertion and verified-negative deletion are intentionally measured
   * rejected attempts. A present deletion that misses is instead censored. */
  controlled = (controlled_mutation_context_t){
      .prefill_remaining = 1u, .insert_status = BCF_ERR_FULL};
  result = capture_scalar_result(&controlled, "present", BCF_BENCH_INSERT);
  assert(result.completed == 2u);
  assert(result.successes == 0u);
  assert(result.operation_error == BCF_OK);

  controlled = (controlled_mutation_context_t){
      .prefill_remaining = 1u, .delete_status = BCF_ERR_NOT_FOUND};
  result = capture_scalar_result(&controlled, "absent", BCF_BENCH_DELETE);
  assert(result.completed == 2u);
  assert(result.successes == 0u);
  assert(result.operation_error == BCF_OK);
  assert(controlled.lookups == 2u);
  assert(controlled.deletes == 2u);
  assert(controlled.count == 1u);

  controlled = (controlled_mutation_context_t){
      .prefill_remaining = 1u, .delete_status = BCF_ERR_NOT_FOUND};
  result = capture_scalar_result(&controlled, "present", BCF_BENCH_DELETE);
  assert(result.completed == 1u);
  assert(result.operation_error == BCF_ERR_NOT_FOUND);

  /* Batch error reporting retains the successful prefix and attempted failed
   * item, then censors an unexpected error instead of exiting silently. */
  controlled = (controlled_mutation_context_t){
      .prefill_remaining = 1u,
      .batch_insert_result = {1u, BCF_ERR_INTEGRITY}};
  result = capture_batch_result(&controlled, 3u, 3u);
  assert(result.completed == 2u);
  assert(result.successes == 1u);
  assert(result.operation_error == BCF_ERR_INTEGRITY);

  controlled = (controlled_mutation_context_t){
      .prefill_remaining = 1u,
      .batch_insert_result = {0u, BCF_ERR_FULL}};
  result = capture_batch_result(&controlled, 2u, 1u);
  assert(result.completed == 2u);
  assert(result.successes == 0u);
  assert(result.operation_error == BCF_OK);

  /* The worker branch delegates to the same classifier: unexpected statuses
   * stop the worker, while intentional bounded-workload rejections continue. */
  worker = (worker_t){.operation = BCF_BENCH_INSERT,
                      .operation_error = BCF_OK};
  assert(!worker_record_mutation_attempt(&worker, BCF_ERR_ALLOC));
  assert(worker.completed == 1u);
  assert(worker.operation_error == BCF_ERR_ALLOC);

  worker = (worker_t){.operation = BCF_BENCH_INSERT,
                      .operation_error = BCF_OK};
  assert(worker_record_mutation_attempt(&worker, BCF_ERR_FULL));
  assert(worker.completed == 1u);
  assert(worker.successes == 0u);
  assert(worker.operation_error == BCF_OK);

  worker = (worker_t){.operation = BCF_BENCH_DELETE,
                      .absent_delete = true,
                      .operation_error = BCF_OK};
  assert(worker_record_mutation_attempt(&worker, BCF_ERR_NOT_FOUND));
  assert(worker.operation_error == BCF_OK);

  worker = (worker_t){.operation = BCF_BENCH_DELETE,
                      .operation_error = BCF_OK};
  assert(!worker_record_mutation_attempt(&worker, BCF_ERR_NOT_FOUND));
  assert(worker.operation_error == BCF_ERR_NOT_FOUND);

  /* Load stops normally at FULL or the attempt cap. Other library failures
   * censor the trial and retain the exact status for repeated aggregation. */
  controlled = (controlled_mutation_context_t){
      .prefill_remaining = 1u, .insert_status = BCF_ERR_ALLOC};
  result = capture_load_result(&controlled, 3u);
  assert(result.completed == 2u);
  assert(result.successes == 1u);
  assert(result.operation_error == BCF_ERR_ALLOC);

  controlled = (controlled_mutation_context_t){
      .prefill_remaining = 1u, .insert_status = BCF_ERR_INTEGRITY};
  result = capture_load_result(&controlled, 3u);
  assert(result.completed == 2u);
  assert(result.successes == 1u);
  assert(result.operation_error == BCF_ERR_INTEGRITY);

  controlled = (controlled_mutation_context_t){
      .prefill_remaining = 1u, .insert_status = BCF_ERR_FULL};
  result = capture_load_result(&controlled, 3u);
  assert(result.completed == 2u);
  assert(result.successes == 1u);
  assert(result.operation_error == BCF_OK);

  controlled = (controlled_mutation_context_t){
      .prefill_remaining = 3u, .insert_status = BCF_ERR_ALLOC};
  result = capture_load_result(&controlled, 3u);
  assert(result.completed == 3u);
  assert(result.successes == 3u);
  assert(result.operation_error == BCF_OK);

  /* Safe-load discovery must see the same ordered keys as timed empty-state
   * insertion and certification, without materializing the discovery cap. */
  for (unsigned canonical = 0u; canonical < 2u; ++canonical) {
    options_t discovery = controlled_options("present", 4u, 1u);
    discovery.workload = "load";
    discovery.initial_state = "empty";
    discovery.key_schedule = "permutation";
    discovery.canonical_domain = canonical ? 257u : 0u;
    controlled = (controlled_mutation_context_t){.prefill_remaining = 4u};
    captured_result = &result;
    controlled_mutation_context = &controlled;
    load(&controlled_mutation_variant, &discovery);
    controlled_mutation_context = NULL;
    captured_result = NULL;
    assert(result.completed == 4u && result.successes == 4u);
    const options_t trial = benchmark_trial_options(&discovery, 0u);
    uint64_t *expected = insertion_schedule(4u, &trial);
    assert(expected != NULL);
    assert(!memcmp(controlled.observed_insert_keys, expected,
                   4u * sizeof(*expected)));
    free(expected);
  }

  /* Count, capacity, and validation are post-run diagnostics. Their
   * deterministic clock advances must not alter mutation throughput. */
  timing_context_t timing = {.diagnostic_seconds = 7.0};
  timing_now_seconds = 0.0;
  bcf_benchmark_test_now = timing_now;
  result = capture_timing_result("load", &timing);
  assert(result.seconds == 0.0);
  assert(timing.diagnostic_calls == 2u);
  assert(timing_now_seconds == 14.0);

  timing = (timing_context_t){.diagnostic_seconds = 7.0};
  timing_now_seconds = 0.0;
  result = capture_timing_result("aging", &timing);
  assert(result.seconds == 0.0);
  assert(timing.diagnostic_calls == 3u);
  assert(timing_now_seconds == 21.0);
  bcf_benchmark_test_now = NULL;

  /* Trial roots are nonlinear derivations, and each workload input receives
   * a separate root.  In particular, adjacent populations must not be the
   * old one-key-shifted random64() stream. */
  const uint64_t master_seed = UINT64_C(42);
  const uint64_t trial0 = benchmark_trial_seed(master_seed, 0u);
  const uint64_t trial1 = benchmark_trial_seed(master_seed, 1u);
  assert(trial0 == benchmark_trial_seed(master_seed, 0u));
  assert(trial0 != trial1);
  const uint64_t population0 =
      benchmark_stream_seed(trial0, benchmark_seed_population, 0u);
  const uint64_t schedule0 =
      benchmark_stream_seed(trial0, benchmark_seed_lookup_schedule, 0u);
  const uint64_t worker0 =
      benchmark_stream_seed(trial0, benchmark_seed_worker, 0u);
  const uint64_t worker1 =
      benchmark_stream_seed(trial0, benchmark_seed_worker, 1u);
  assert(population0 != schedule0);
  assert(population0 != worker0);
  assert(schedule0 != worker0);
  assert(worker0 != worker1);

  uint64_t *first = keys(1000u, population0);
  uint64_t *second = keys(
      1000u, benchmark_stream_seed(trial1, benchmark_seed_population, 0u));
  assert(first != NULL);
  assert(second != NULL);
  assert(!one_key_shift(first, second, 1000u));
  free(second);
  free(first);

  /* Trial zero is always derived, even for --trials 1.  The two orchestration
   * choices must therefore hand identical population and insertion schedules
   * to their once-only workload bodies. */
  options_t one_trial = controlled_options("present", 32u, 1u);
  one_trial.items = 64u;
  one_trial.seed = one_trial.master_seed = master_seed;
  one_trial.trials = 1u;
  options_t two_trials = one_trial;
  two_trials.trials = 2u;
  const options_t single_zero = benchmark_trial_options(&one_trial, 0u);
  const options_t repeated_zero = benchmark_trial_options(&two_trials, 0u);
  assert(single_zero.seed == trial0);
  assert(single_zero.seed == repeated_zero.seed);
  uint64_t *single_population = population_keys(one_trial.items, &single_zero);
  uint64_t *repeated_population =
      population_keys(two_trials.items, &repeated_zero);
  uint64_t *single_insert = insertion_schedule(one_trial.operations, &single_zero);
  uint64_t *repeated_insert =
      insertion_schedule(two_trials.operations, &repeated_zero);
  assert(single_population != NULL && repeated_population != NULL &&
         single_insert != NULL && repeated_insert != NULL);
  assert(!memcmp(single_population, repeated_population,
                 one_trial.items * sizeof(*single_population)));
  assert(!memcmp(single_insert, repeated_insert,
                 one_trial.operations * sizeof(*single_insert)));
  free(repeated_insert);
  free(single_insert);
  free(repeated_population);
  free(single_population);

  /* Trial offsets provide disjoint, reproducible seed families to the report
   * orchestrator without changing a leaf workload's seed convention. */
  options_t offset_trials = one_trial;
  offset_trials.trial_offset = 37u;
  const options_t offset_zero = benchmark_trial_options(&offset_trials, 0u);
  assert(offset_zero.seed == benchmark_trial_seed(master_seed, 37u));
  assert(offset_zero.seed != single_zero.seed);

  /* The publication schedule is a lower-half-domain permutation. Initial and
   * mutation inputs use adjacent non-overlapping counter intervals; the high
   * half remains available for exact-key-absent lookup schedules. */
  options_t permutation = single_zero;
  permutation.key_schedule = "permutation";
  permutation.items = 257u;
  permutation.operations = 311u;
  uint64_t *permutation_population =
      population_keys(permutation.items, &permutation);
  uint64_t *permutation_insert =
      insertion_schedule(permutation.operations, &permutation);
  assert(permutation_population != NULL && permutation_insert != NULL);
  for (size_t i = 0u; i < permutation.items; ++i) {
    assert((permutation_population[i] & (UINT64_C(1) << 63)) == 0u);
    for (size_t j = i + 1u; j < permutation.items; ++j)
      assert(permutation_population[i] != permutation_population[j]);
    for (size_t j = 0u; j < permutation.operations; ++j)
      assert(permutation_population[i] != permutation_insert[j]);
  }
  for (size_t i = 0u; i < permutation.operations; ++i)
    assert((permutation_insert[i] & (UINT64_C(1) << 63)) == 0u);
  uint64_t *permutation_absent = lookup_schedule(
      permutation_population, permutation.items, permutation.operations, true,
      benchmark_stream_seed(permutation.seed,
                            benchmark_seed_lookup_schedule, 0u),
      &permutation);
  assert(permutation_absent != NULL);
  for (size_t i = 0u; i < permutation.operations; ++i)
    for (size_t j = 0u; j < permutation.items; ++j)
      assert(permutation_absent[i] != permutation_population[j]);
  free(permutation_absent);
  free(permutation_insert);
  free(permutation_population);

  /* An affine-only permutation once sent 47,606 consecutive keys of this
   * report trial to just 570 of 9,893 BCF53X fronts. That caused premature
   * placement failures and hours of rejected certification attempts. */
  size_t front_counts[9893] = {0};
  const uint64_t clustered_seed = benchmark_stream_seed(
      UINT64_C(3520600392070375938), benchmark_seed_population, 0u);
  for (uint64_t i = 0u; i < 47606u; ++i) {
    const uint64_t key = benchmark_permuted_key(clustered_seed, i);
    const size_t front = (size_t)((key % (UINT64_C(9893) * 53u * 256u)) /
                                  (53u * 256u));
    ++front_counts[front];
  }
  size_t occupied_fronts = 0u;
  size_t maximum_front_count = 0u;
  for (size_t i = 0u; i < 9893u; ++i) {
    occupied_fronts += front_counts[i] != 0u;
    if (front_counts[i] > maximum_front_count)
      maximum_front_count = front_counts[i];
  }
  assert(occupied_fronts > 9000u);
  assert(maximum_front_count < 20u);

  /* Independent absent application-key streams may collide with inserted
   * canonical fingerprints. Those collisions are the FPR signal; excluding
   * them would make the benchmark report a false zero. */
  options_t canonical = permutation;
  canonical.canonical_domain = 1024u;
  canonical.items = 257u;
  canonical.operations = 311u;
  uint64_t *canonical_population = population_keys(canonical.items, &canonical);
  uint64_t *canonical_absent = lookup_schedule(
      canonical_population, canonical.items, canonical.operations, true,
      benchmark_stream_seed(canonical.seed, benchmark_seed_lookup_schedule,
                            0u),
      &canonical);
  assert(canonical_population != NULL && canonical_absent != NULL);
  size_t canonical_collisions = 0u;
  for (size_t i = 0u; i < canonical.operations; ++i) {
    assert(canonical_absent[i] < canonical.canonical_domain);
    for (size_t j = i + 1u; j < canonical.operations; ++j)
      assert(canonical_absent[i] != canonical_absent[j]);
    for (size_t j = 0u; j < canonical.items; ++j)
      canonical_collisions +=
          canonical_absent[i] == canonical_population[j];
  }
  assert(canonical_collisions > 0u &&
         canonical_collisions < canonical.operations);
  uint64_t *canonical_fpr =
      fpr_query_schedule(canonical.operations, &canonical, 0u);
  assert(canonical_fpr != NULL);
  size_t fpr_collisions = 0u;
  for (size_t i = 0u; i < canonical.operations; ++i) {
    assert(canonical_fpr[i] < canonical.canonical_domain);
    for (size_t j = 0u; j < canonical.items; ++j)
      fpr_collisions += canonical_fpr[i] == canonical_population[j];
  }
  assert(fpr_collisions > 0u && fpr_collisions < canonical.operations);
  free(canonical_fpr);
  free(canonical_absent);
  free(canonical_population);

  int parsed_cpus[4] = {-1, -1, -1, -1};
  size_t parsed_count = 0u;
  assert(parse_cpu_list("1,3,7", parsed_cpus, 4u, &parsed_count));
  assert(parsed_count == 3u && parsed_cpus[0] == 1 && parsed_cpus[1] == 3 &&
         parsed_cpus[2] == 7);
  assert(!parse_cpu_list("1,1", parsed_cpus, 4u, &parsed_count));
  assert(!parse_cpu_list("1,", parsed_cpus, 4u, &parsed_count));

  /* A one-thread concurrent insertion is now the same populated insertion
   * experiment as scalar throughput: same trial root, initial state, and
   * precomputed mutation stream. The retained distinction is gate/worker
   * overhead, not occupancy or PRNG work in the timed loop. */
  options_t paired = controlled_options("present", 50u, 1u);
  paired.variant = "bcf52t";
  paired.interface = "dynamic";
  paired.buckets = 64u;
  paired.items = 400u;
  paired.threads = 1u;
  paired.max_expansions = 0u;
  paired.seed = paired.master_seed = master_seed;
  result_t scalar_paired = {0};
  captured_result = &scalar_paired;
  scalar(&managed_variants[2], &paired, BCF_BENCH_INSERT);
  captured_result = NULL;
  const options_t paired_trial = benchmark_trial_options(&paired, 0u);
  const result_t concurrent_paired =
      concurrent_once(&managed_variants[2], &paired_trial, BCF_BENCH_INSERT);
  assert(scalar_paired.seed == trial0);
  assert(scalar_paired.master_seed == master_seed);
  assert(scalar_paired.initial_stored == paired.items);
  assert(concurrent_paired.initial_stored == paired.items);
  assert(scalar_paired.initial_normalization_capacity ==
         concurrent_paired.initial_normalization_capacity);
  assert(scalar_paired.initial_load == concurrent_paired.initial_load);
  assert(scalar_paired.final_info.count == paired.items + paired.operations);
  assert(concurrent_paired.final_info.count == paired.items + paired.operations);

  /* Building from empty remains available, but it is an explicitly labeled
   * insert-only experiment rather than an accidental concurrent baseline. */
  options_t empty = paired;
  empty.initial_state = "empty";
  result_t scalar_empty = {0};
  captured_result = &scalar_empty;
  scalar(&managed_variants[2], &empty, BCF_BENCH_INSERT);
  captured_result = NULL;
  assert(!strcmp(scalar_empty.initial_state, "empty"));
  assert(scalar_empty.initial_stored == 0u);
  assert(scalar_empty.final_info.count == empty.operations);

  /* A pooled FPR result preserves every trial's state range rather than
   * assigning trial zero's capacity and footprint to all observations. */
  result_t fpr_runs[2] = {
      {.variant = "bcf53x",
       .workload = "fpr",
       .operation = "lookup",
       .buckets = 16u,
       .items = 1051u,
       .operations = 100u,
       .seconds = 1.0,
       .load = 0.958941606,
       .completed = 100u,
       .false_positives = 1u,
       .logical_bytes = 1536u,
       .allocated_bytes = 1728u,
       .normalization_capacity = 1096u,
       .observed_level = 0u,
       .has_retained_x = true,
       .retained_x = {1051u, 0u, 0u, 0u}},
      {.variant = "bcf53x",
       .workload = "fpr",
       .operation = "lookup",
       .buckets = 16u,
       .items = 1051u,
       .operations = 100u,
       .seconds = 1.0,
       .load = 0.549686192,
       .completed = 100u,
       .false_positives = 2u,
       .logical_bytes = 2560u,
       .allocated_bytes = 2752u,
       .normalization_capacity = 1912u,
       .observed_level = 1u,
       .has_retained_x = true,
       .retained_x = {525u, 526u, 0u, 0u}}};
  const result_t pooled = fpr_pooled_result(fpr_runs, 2u, false, 0u);
  assert(pooled.fpr_pooled);
  assert(pooled.completed == 200u);
  assert(pooled.false_positives == 3u);
  assert(pooled.fpr_state_range.level_min == 0u);
  assert(pooled.fpr_state_range.level_max == 1u);
  assert(pooled.fpr_state_range.capacity_min == 1096u);
  assert(pooled.fpr_state_range.capacity_max == 1912u);
  assert(pooled.fpr_state_range.logical_min == 1536u);
  assert(pooled.fpr_state_range.logical_max == 2560u);
  assert(pooled.fpr_state_range.retained_x_min[0] == 525u);
  assert(pooled.fpr_state_range.retained_x_max[1] == 526u);

  bcf_x_table_t *bit_table = bcf_x_table_create(BCF_X_PROFILE_53, 8u, 0u);
  assert(bit_table != NULL);
  size_t empty_bits = 0u, available_bits = 0u;
  assert(bcf_x_table_bit_usage(bit_table, &empty_bits, &available_bits) ==
         BCF_OK);
  assert(empty_bits != 0u && empty_bits < available_bits);
  assert(bcf_x_table_insert_dynamic_53(bit_table, UINT64_C(0x12345678)) ==
         BCF_OK);
  size_t populated_bits = 0u, populated_available = 0u;
  assert(bcf_x_table_bit_usage(bit_table, &populated_bits,
                               &populated_available) == BCF_OK);
  assert(populated_bits > empty_bits && populated_available == available_bits);
  bcf_x_table_destroy(bit_table);

  options_t history = controlled_options("present", 100u, 10u);
  history.variant = "bcf53x";
  history.interface = "dynamic";
  history.dynamic_size = "history";
  history.buckets = 8u;
  history.items = 100u;
  history.operations = 10u;
  history.max_expansions = 3u;
  history.key_schedule = "permutation";
  history.seed = history.master_seed = master_seed;
  result_t history_result = {0};
  captured_result = &history_result;
  scalar(&managed_variants[3], &history, BCF_BENCH_LOOKUP);
  captured_result = NULL;
  assert(history_result.final_info.level == 3u);
  assert(history_result.has_initial_retained_x);
  assert(history_result.has_retained_x);
  size_t represented_classes = 0u;
  uint64_t represented_records = 0u;
  for (size_t tag = 0u; tag < 4u; ++tag) {
    represented_classes += history_result.retained_x[tag] != 0u;
    represented_records += history_result.retained_x[tag];
  }
  assert(represented_classes >= 2u && represented_records == history.items);
  assert(memcmp(history_result.initial_retained_x, history_result.retained_x,
                sizeof(history_result.retained_x)) == 0);
  assert(history_result.initial_x_used_bits == history_result.x_used_bits);
  assert(history_result.initial_x_available_bits ==
         history_result.x_available_bits);
  assert(history_result.x_used_bits < history_result.x_available_bits);

  /* Scalar churn is a complete delete/insert-pair workload: it preserves the
   * named operating point and precomputes every replacement before timing. */
  options_t churn = history;
  churn.variant = "bcf53";
  churn.items = 200u;
  churn.operations = 400u;
  result_t churn_result = {0};
  captured_result = &churn_result;
  scalar(&managed_variants[0], &churn, BCF_BENCH_CHURN);
  captured_result = NULL;
  assert(churn_result.operation_error == BCF_OK);
  assert(churn_result.completed == churn.operations);
  assert(churn_result.successes == churn.operations);
  assert(churn_result.initial_stored == churn.items);
  assert(churn_result.final_info.count == churn.items);
  assert(churn_result.operation_digest != 0u);

  /* Load calibration streams the exact population keys later used by timed
   * fill, rather than switching to a separate random generator. */
  controlled_mutation_context_t load_context = {.insert_status = BCF_OK};
  options_t load_options = controlled_options("present", 3u, 1u);
  load_options.key_schedule = "permutation";
  load_options.canonical_domain = 1000u;
  options_t seeded_load_options = benchmark_trial_options(&load_options, 0u);
  uint64_t *expected_load_keys = population_keys(3u, &seeded_load_options);
  assert(expected_load_keys != NULL);
  controlled_mutation_context = &load_context;
  result_t load_result = {0};
  captured_result = &load_result;
  load(&controlled_mutation_variant, &load_options);
  captured_result = NULL;
  controlled_mutation_context = NULL;
  assert(load_context.inserts == 3u);
  for (size_t i = 0u; i < 3u; ++i)
    assert(load_context.observed_insert_keys[i] == expected_load_keys[i]);
  free(expected_load_keys);

  /* Adjacent population indices must not form the old affine progression:
   * its low-bit regularity caused seed-dependent premature placement failure. */
  const uint64_t p0 = benchmark_permuted_key(UINT64_C(42), 0u);
  const uint64_t p1 = benchmark_permuted_key(UINT64_C(42), 1u);
  const uint64_t p2 = benchmark_permuted_key(UINT64_C(42), 2u);
  assert((p0 >> 63u) == 0u && (p1 >> 63u) == 0u && (p2 >> 63u) == 0u);
  assert(p0 != p1 && p1 != p2 && p0 != p2);
  assert(p1 - p0 != p2 - p1);
  return 0;
}
