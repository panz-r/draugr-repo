#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L
#include "draugr/bcf_internal.h"
#include "bcf_benchmark_pmu.h"
#include "reference/bcf_reference_schedule.h"
#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(__linux__)
#include <sched.h>
#endif

typedef struct {
  const char *workload, *variant, *operation, *query_set, *merge_mode, *merge_inputs;
  const char *front_skew, *interface, *dynamic_size, *initial_state;
  const char *output, *key_schedule, *cpu_list, *pmu, *kernel;
  size_t buckets, items, operations, batch, expansion_level, canonical_domain;
  size_t trials, trial_offset, latency_sample, latency_batch;
  size_t max_expansions, max_owned_bytes, concurrency_slots;
  unsigned threads;
  /* `seed` is the current trial root. `master_seed` remains the user input
   * while an orchestrator invokes a once-only workload body. */
  uint64_t seed, master_seed;
  bool compact_affinity, x_history, trial_seeded;
} options_t;

/* `--seed` is a master seed.  A nonlinear derivation gives each trial and
 * each independent workload input a distinct random64() state; do not seed a
 * second trial by adding random64()'s state increment, as that merely shifts
 * the generated stream by one value. */
static const uint64_t benchmark_seed_trial = UINT64_C(0x243f6a8885a308d3);
static const uint64_t benchmark_seed_population =
    UINT64_C(0x13198a2e03707344);
static const uint64_t benchmark_seed_insert_schedule =
    UINT64_C(0x7f4a7c159e3779b9);
static const uint64_t benchmark_seed_lookup_schedule =
    UINT64_C(0xa4093822299f31d0);
static const uint64_t benchmark_seed_negative_delete_schedule =
    UINT64_C(0x299f31d0a4093822);
static const uint64_t benchmark_seed_mutation =
    UINT64_C(0x082efa98ec4e6c89);
static const uint64_t benchmark_seed_dynamic_warmup =
    UINT64_C(0x452821e638d01377);
static const uint64_t benchmark_seed_load = UINT64_C(0xbe5466cf34e90c6c);
static const uint64_t benchmark_seed_fpr_query =
    UINT64_C(0xc0ac29b7c97c50dd);
static const uint64_t benchmark_seed_failure =
    UINT64_C(0x3f84d5b5b5470917);
static const uint64_t benchmark_seed_aging = UINT64_C(0x9216d5d98979fb1b);
static const uint64_t benchmark_seed_growth = UINT64_C(0xd1310ba698dfb5ac);
static const uint64_t benchmark_seed_merge_left =
    UINT64_C(0x2ffd72dbd01adfb7);
static const uint64_t benchmark_seed_merge_right =
    UINT64_C(0xb8e1afed6a267e96);
static const uint64_t benchmark_seed_worker = UINT64_C(0xba7c9045f12c7f99);
typedef enum {
  BCF_BENCH_INSERT,
  BCF_BENCH_LOOKUP,
  BCF_BENCH_DELETE,
  BCF_BENCH_MIXED,
  BCF_BENCH_CHURN,
} bench_operation_t;

typedef struct {
  uint64_t completed;
  uint64_t successes;
  bcf_err_t error;
} scalar_mutation_result_t;

typedef struct {
  const char *name;
  void *(*create)(const options_t *);
  void (*destroy)(void *);
  bcf_err_t (*insert)(void *, uint64_t);
  bool (*lookup)(void *, uint64_t);
  uint64_t (*scalar_query)(void *, const uint64_t *, size_t);
  scalar_mutation_result_t (*scalar_insert)(void *, const uint64_t *, size_t);
  scalar_mutation_result_t (*scalar_delete)(void *, const uint64_t *, size_t,
                                             bool);
  bcf_lookup_trace_t (*trace_lookup)(const void *, uint64_t);
  bcf_err_t (*delete_one)(void *, uint64_t);
  bcf_err_t (*reset)(void *);
  bcf_err_t (*reinsert)(void *, uint64_t, uint32_t);
  bcf_batch_result_t (*batch_insert)(void *, const uint64_t *, size_t);
  uint64_t (*batch_query)(void *, const uint64_t *, size_t);
  bcf_batch_result_t (*batch_delete)(void *, const uint64_t *, size_t);
  size_t (*count)(void *);
  bool (*validate)(void *);
  /* Fixed-record capacity or X maximum-width normalization capacity. */
  size_t (*normalization_capacity)(void *);
  size_t (*logical_bytes)(void *);
  size_t (*allocated_bytes)(void *);
  bcf_err_t (*enumerate)(const void *, bcf_fingerprint_fn, void *);
  bcf_err_t (*retained_x_histogram)(void *, uint64_t counts[4]);
  bcf_err_t (*x_bit_usage)(void *, size_t *, size_t *);
  void *(*expand)(const void *, bcf_err_t *);
  void *(*merge)(const void *, const void *, const options_t *, bcf_err_t *);
  size_t remainder_bits;
  bool concurrent, managed;
  bcf_err_t (*get_info)(void *, bcf_info_t *);
  void (*growth_stats_reset)(void);
  void (*growth_stats_read)(bcf_growth_benchmark_stats_t *);
  void (*merge_stats_reset)(void);
  void (*merge_stats_read)(bcf_merge_benchmark_stats_t *);
} variant_t;

typedef struct {
  uint32_t level_min, level_max;
  size_t stored_min, stored_max;
  size_t capacity_min, capacity_max;
  size_t logical_min, logical_max;
  size_t allocated_min, allocated_max;
  double load_min, load_max;
  uint64_t retained_x_min[4], retained_x_max[4];
  bool has_retained_x;
} fpr_state_range_t;

typedef struct {
  const char *variant, *workload, *operation;
  unsigned threads;
  size_t buckets, items, operations, batch;
  double seconds, load;
  uint64_t completed, successes;
  size_t trials;
  uint64_t false_positives;
  double ci_low, ci_high, q01, q10, q50;
  size_t logical_bytes, allocated_bytes, normalization_capacity;
  size_t trial, epoch;
  uint64_t seed, master_seed;
  const char *statistic;
  const char *merge_mode;
  size_t expansion_level;
  double front_probes_per_op, back_queries_per_op;
  double distinct_back_buckets_per_op;
  const char *query_set;
  const char *front_skew;
  const char *initial_state;
  size_t initial_stored, initial_normalization_capacity;
  double initial_load;
  uint64_t lock_acquisitions, lock_failures, lock_maximum_failures;
  uint64_t latency_samples;
  double latency_p50_us, latency_p95_us, latency_p99_us, latency_max_us;
  double latency_timer_p50_us, latency_timer_p99_us;
  uint64_t initial_retained_x[4];
  uint64_t retained_x[4];
  uint64_t population_digest, operation_digest;
  size_t initial_x_used_bits, initial_x_available_bits;
  size_t x_used_bits, x_available_bits;
  bcf_err_t merge_error;
  bcf_err_t operation_error;
  size_t merge_attempts, merge_successes, merge_full_failures;
  size_t merge_left_level, merge_right_level;
  size_t merge_left_records, merge_right_records, merge_peak_total_bytes;
  size_t failure_trials, censored_trials;
  uint32_t observed_level;
  bool has_initial_retained_x, has_retained_x, failure_quantiles_valid,
      has_epoch;
  bool fpr_pooled, has_fpr_state_range;
  fpr_state_range_t fpr_state_range;
  bool has_final_info;
  bcf_info_t final_info;
  size_t growth_events;
  bcf_benchmark_pmu_result_t pmu;
  bcf_merge_benchmark_stats_t merge_stats;
} result_t;

static void *array_calloc(size_t count, size_t size) {
  if (size != 0u && count > SIZE_MAX / size)
    return NULL;
  return calloc(count, size);
}

static void *array_malloc(size_t count, size_t size) {
  if (size != 0u && count > SIZE_MAX / size)
    return NULL;
  return malloc(count * size);
}

/* floor(total * index / parts) without forming a potentially overflowing
 * product. index < parts and parts is nonzero at every call site. */
static size_t partition_start(size_t total, unsigned index, unsigned parts) {
  return total / parts * index + total % parts * index / parts;
}

typedef struct {
  bcf_fingerprint_fn callback;
  void *context;
} x_fingerprint_enumeration_adapter_t;

static bool x_enumerate_as_fingerprint(uint64_t fingerprint,
                                       uint32_t retained_x, void *opaque) {
  (void)retained_x;
  x_fingerprint_enumeration_adapter_t *adapter = opaque;
  return adapter->callback(fingerprint, adapter->context);
}

/* Static-generation adapters measure the actual specialized bucket kernels.
 * They own raw cores, not managed handles; T/TX retain bucket locks but have
 * no admission/growth layer. Managed adapters are selected separately. */
#define STATIC_BATCHES(p)                                                     \
  static bcf_batch_result_t p##_bia(void *f, const uint64_t *keys, size_t n) { \
    bcf_batch_result_t result = {0u, BCF_OK};                                 \
    for (; result.completed < n; ++result.completed) {                       \
      result.error = p##_ia(f, keys[result.completed]);                      \
      if (result.error != BCF_OK) break;                                     \
    }                                                                        \
    return result;                                                           \
  }                                                                          \
  static bcf_batch_result_t p##_bda(void *f, const uint64_t *keys, size_t n) { \
    bcf_batch_result_t result = {0u, BCF_OK};                                 \
    for (; result.completed < n; ++result.completed) {                       \
      result.error = p##_xa(f, keys[result.completed]);                      \
      if (result.error != BCF_OK) break;                                     \
    }                                                                        \
    return result;                                                           \
  }

#define SCALAR_MUTATIONS(p)                                                   \
  static scalar_mutation_result_t p##_sia(void *f, const uint64_t *keys,      \
                                           size_t n) {                        \
    scalar_mutation_result_t result = {0u, 0u, BCF_OK};                      \
    for (; result.completed < n; ++result.completed) {                       \
      const bcf_err_t status = p##_ia(f, keys[result.completed]);            \
      if (status == BCF_OK) {                                                \
        ++result.successes;                                                  \
      } else if (status != BCF_ERR_FULL) {                                   \
        result.error = status;                                               \
        ++result.completed;                                                  \
        break;                                                               \
      }                                                                      \
    }                                                                        \
    return result;                                                           \
  }                                                                          \
  static scalar_mutation_result_t p##_sda(void *f, const uint64_t *keys,      \
                                           size_t n, bool absent) {           \
    scalar_mutation_result_t result = {0u, 0u, BCF_OK};                      \
    for (; result.completed < n; ++result.completed) {                       \
      const bcf_err_t status = p##_xa(f, keys[result.completed]);            \
      if (status == BCF_OK) {                                                \
        ++result.successes;                                                  \
      } else if (!(absent && status == BCF_ERR_NOT_FOUND)) {                 \
        result.error = status;                                               \
        ++result.completed;                                                  \
        break;                                                               \
      }                                                                      \
    }                                                                        \
    return result;                                                           \
  }

/* Fixed generations bind their immutable whole-key leaf at construction.
 * Select it once here, as the pinned C++ reference selects its template
 * before the timed loop. Each iteration remains one ordinary point query;
 * this adds neither batch prefetching nor a different lookup algorithm. */
#define STATIC_FIXED(p)                                                       \
  static void *p##_ca(const options_t *o) { return bcf_internal_target_create(&p##_config, o->buckets, 0u, NULL); } \
  static void p##_da(void *f) { bcf_internal_generation_destroy(f); }          \
  static bcf_err_t p##_ia(void *f, uint64_t key) { return p##_internal_insert_static(f, key); } \
  static bool p##_la(void *f, uint64_t key) { return p##_internal_lookup_static(f, key); } \
  static uint64_t p##_sqa(void *f, const uint64_t *keys, size_t n) {          \
    uint64_t found = 0u;                                                     \
    bcf_filter_t *core = f;                                                  \
    bcf_fixed_lookup_key_fn lookup = core->fixed_lookup_key;                 \
    if (lookup != NULL) {                                                    \
      for (size_t i = 0u; i < n; ++i)                                       \
        found += lookup(core, keys[i]);                                      \
    } else {                                                                 \
      for (size_t i = 0u; i < n; ++i)                                       \
        found += p##_internal_lookup_static(core, keys[i]);                  \
    }                                                                        \
    return found;                                                            \
  }                                                                          \
  static bcf_err_t p##_xa(void *f, uint64_t key) { return p##_internal_delete_static(f, key); } \
  SCALAR_MUTATIONS(p)                                                        \
  STATIC_BATCHES(p)                                                           \
  static uint64_t p##_bqa(void *f, const uint64_t *keys, size_t n) {           \
    return p##_internal_batch_query_static(f, keys, n);                       \
  }                                                                          \
  static size_t p##_na(void *f) { return bcf_filter_count(f); }          \
  static bool p##_va(void *f) { return bcf_filter_validate(f); }         \
  static size_t p##_sa(void *f) { return bcf_filter_slot_capacity(f); } \
  static size_t p##_lba(void *f) { return bcf_filter_logical_bytes(f); } \
  static size_t p##_aba(void *f) { return bcf_filter_allocated_bytes(f); } \
  static bcf_err_t p##_ea(const void *f, bcf_fingerprint_fn fn, void *ctx) {   \
    return bcf_filter_enumerate(f, fn, ctx);                                   \
  }                                                                          \
  static void *p##_exa(const void *f, bcf_err_t *error) { return bcf_filter_expand(f, error); } \
  static void *p##_ma(const void *a, const void *b, const options_t *o, bcf_err_t *error) {        \
    (void)o; return bcf_filter_merge(a, b, error);                                     \
  }                                                                          \
  static bcf_lookup_trace_t p##_ta(const void *f, uint64_t key) {              \
    return bcf_internal_trace_lookup(f, key);                                 \
  }
STATIC_FIXED(bcf53)
STATIC_FIXED(bcf36)
STATIC_FIXED(bcf52t)
#undef STATIC_FIXED

static bool static_x_histogram_record(uint64_t canonical, uint32_t tag,
                                      void *opaque) {
  (void)canonical;
  uint64_t *counts = opaque;
  if (tag > 3u || counts[tag] == UINT64_MAX) return false;
  ++counts[tag];
  return true;
}
#define STATIC_X(p, profile_, suffix_, batch_)                                \
  static void *p##_ca(const options_t *o) {                                            \
    return o->buckets > UINT32_MAX ? NULL : bcf_x_table_create(profile_, (uint32_t)o->buckets, 0u); \
  }                                                                          \
  static void p##_da(void *f) { bcf_x_table_destroy(f); }                      \
  static bcf_err_t p##_ia(void *f, uint64_t key) {                             \
    return bcf_x_table_insert_dynamic_##suffix_(f, key);                      \
  }                                                                          \
  static bool p##_la(void *f, uint64_t key) { return bcf_x_table_lookup_##suffix_(f, key); } \
  static uint64_t p##_sqa(void *f, const uint64_t *keys, size_t n) {          \
    uint64_t found = 0u;                                                     \
    for (size_t i = 0u; i < n; ++i)                                         \
      found += bcf_x_table_lookup_##suffix_(f, keys[i]);                     \
    return found;                                                            \
  }                                                                          \
  static bcf_err_t p##_xa(void *f, uint64_t key) { return bcf_x_table_delete_##suffix_(f, key); } \
  SCALAR_MUTATIONS(p)                                                        \
  STATIC_BATCHES(p)                                                           \
  static uint64_t p##_bqa(void *f, const uint64_t *keys, size_t n) { return batch_(f, keys, n); } \
  static size_t p##_na(void *f) { return bcf_x_table_count(f); }          \
  static bool p##_va(void *f) { return bcf_x_table_validate(f); }         \
  static size_t p##_sa(void *f) { return bcf_x_table_max_x_slot_capacity(f); } \
  static size_t p##_lba(void *f) { return bcf_x_table_logical_bytes(f); } \
  static size_t p##_aba(void *f) { return bcf_x_table_allocated_bytes(f); } \
  static bcf_err_t p##_ea(const void *f, bcf_fingerprint_fn fn, void *ctx) {   \
    x_fingerprint_enumeration_adapter_t adapter = {fn, ctx};                  \
    return bcf_x_table_enumerate(f, x_enumerate_as_fingerprint, &adapter);      \
  }                                                                          \
  static bcf_err_t p##_rha(void *f, uint64_t counts[4]) {                     \
    memset(counts, 0, 4u * sizeof(*counts));                                  \
    return bcf_x_table_enumerate(f, static_x_histogram_record, counts);        \
  }                                                                          \
  static bcf_err_t p##_xbua(void *f, size_t *used, size_t *available) {       \
    return bcf_x_table_bit_usage(f, used, available);                         \
  }                                                                          \
  static void *p##_exa(const void *f, bcf_err_t *error) { return bcf_x_table_expand(f, error); } \
  static void *p##_ma(const void *a, const void *b, const options_t *o, bcf_err_t *error) {        \
    (void)o; return bcf_x_table_merge(a, b, error);                                    \
  }                                                                          \
  static bcf_lookup_trace_t p##_ta(const void *f, uint64_t key) {              \
    return bcf_x_table_trace_lookup(f, key);                                  \
  }
STATIC_X(bcf53x, BCF_X_PROFILE_53, 53, bcf_x_table_batch_lookup_unlocked)
STATIC_X(bcf36x, BCF_X_PROFILE_36, 36, bcf_x_table_batch_lookup_unlocked)
STATIC_X(bcf52tx, BCF_X_PROFILE_52T, 52t, bcf_x_table_batch_lookup_52t)
#undef STATIC_X
#undef SCALAR_MUTATIONS
#undef STATIC_BATCHES

#define VARIANT(p, rb, mt, rha, xbua, growth_reset_, growth_read_)            \
  {#p, p##_ca, p##_da, p##_ia, p##_la, p##_sqa, p##_sia, p##_sda, p##_ta, p##_xa, NULL, NULL, p##_bia, \
   p##_bqa, p##_bda, p##_na, p##_va, p##_sa, p##_lba, p##_aba, p##_ea,         \
   rha, xbua, p##_exa, p##_ma, rb, mt, false, NULL, growth_reset_, growth_read_, \
   NULL, NULL}
static const variant_t variants[] = {
    VARIANT(bcf53, BCF53_REM_BITS, false, NULL, NULL,
            bcf_fixed_growth_benchmark_reset, bcf_fixed_growth_benchmark_read),
    VARIANT(bcf36, BCF36_REM_BITS, false, NULL, NULL,
            bcf_fixed_growth_benchmark_reset, bcf_fixed_growth_benchmark_read),
    VARIANT(bcf52t, BCF52T_REM_BITS, true, NULL, NULL,
            bcf_fixed_growth_benchmark_reset, bcf_fixed_growth_benchmark_read),
    VARIANT(bcf53x, 4u, false, bcf53x_rha, bcf53x_xbua,
            bcf_x_growth_benchmark_reset, bcf_x_growth_benchmark_read),
    VARIANT(bcf36x, 4u, false, bcf36x_rha, bcf36x_xbua,
            bcf_x_growth_benchmark_reset, bcf_x_growth_benchmark_read),
    VARIANT(bcf52tx, 4u, true, bcf52tx_rha, bcf52tx_xbua,
            bcf_x_growth_benchmark_reset, bcf_x_growth_benchmark_read)};

static bcf_options_t managed_policy(const options_t *o, bool concurrent) {
  bcf_options_t policy = BCF_OPTIONS_INIT(o->buckets, (uint32_t)o->max_expansions);
  policy.max_owned_bytes = o->max_owned_bytes;
  /* One `--variant all --concurrency-slots N` run applies admission slots to
   * T/TX only. Passing them to a single-threaded public constructor is an
   * intentional invalid-parameter error, not a benchmark comparison mode. */
  policy.concurrency_slots = concurrent ? (uint32_t)o->concurrency_slots : 0u;
  return policy;
}

#define MANAGED_ADAPTERS(p, insert_, capacity_, concurrent_)                  \
  static void *p##_mca(const options_t *o) {                                  \
    bcf_options_t policy = managed_policy(o, (concurrent_));                 \
    return p##_create(&policy, NULL);                                        \
  }                                                                          \
  static void p##_mda(void *f) { p##_destroy(f); }                            \
  static bcf_err_t p##_mia(void *f, uint64_t key) { return insert_(f, key); } \
  static bool p##_mla(void *f, uint64_t key) { return p##_lookup(f, key); }    \
  static uint64_t p##_msqa(void *f, const uint64_t *keys, size_t n) {         \
    uint64_t found = 0u;                                                     \
    for (size_t i = 0u; i < n; ++i)                                         \
      found += p##_lookup(f, keys[i]);                                       \
    return found;                                                            \
  }                                                                          \
  static bcf_err_t p##_mxa(void *f, uint64_t key) { return p##_delete(f, key); } \
  static scalar_mutation_result_t p##_msia(void *f, const uint64_t *keys,     \
                                            size_t n) {                       \
    scalar_mutation_result_t result = {0u, 0u, BCF_OK};                      \
    for (; result.completed < n; ++result.completed) {                       \
      const bcf_err_t status = insert_(f, keys[result.completed]);           \
      if (status == BCF_OK) {                                                \
        ++result.successes;                                                  \
      } else if (status != BCF_ERR_FULL) {                                   \
        result.error = status;                                               \
        ++result.completed;                                                  \
        break;                                                               \
      }                                                                      \
    }                                                                        \
    return result;                                                           \
  }                                                                          \
  static scalar_mutation_result_t p##_msda(void *f, const uint64_t *keys,    \
                                            size_t n, bool absent) {          \
    scalar_mutation_result_t result = {0u, 0u, BCF_OK};                      \
    for (; result.completed < n; ++result.completed) {                       \
      const bcf_err_t status = p##_delete(f, keys[result.completed]);        \
      if (status == BCF_OK) {                                                \
        ++result.successes;                                                  \
      } else if (!(absent && status == BCF_ERR_NOT_FOUND)) {                 \
        result.error = status;                                               \
        ++result.completed;                                                  \
        break;                                                               \
      }                                                                      \
    }                                                                        \
    return result;                                                           \
  }                                                                          \
  static bcf_err_t p##_mra(void *f) { return p##_reset(f); }                   \
  static bcf_batch_result_t p##_mbia(void *f, const uint64_t *k, size_t n) {  \
    return p##_batch_insert(f, k, n);                                        \
  }                                                                          \
  static bcf_batch_result_t p##_mbda(void *f, const uint64_t *k, size_t n) {  \
    return p##_batch_delete(f, k, n);                                        \
  }                                                                          \
  static uint64_t p##_mbqa(void *f, const uint64_t *k, size_t n) {             \
    return p##_batch_query(f, k, n);                                         \
  }                                                                          \
  static size_t p##_mna(void *f) { return p##_count(f); }                      \
  static bool p##_mva(void *f) { return p##_validate(f); }                     \
  static size_t p##_msa(void *f) { return capacity_(f); }                    \
  static size_t p##_mlba(void *f) { return p##_logical_bytes(f); }            \
  static size_t p##_maba(void *f) { return p##_allocated_bytes(f); }          \
  static bcf_err_t p##_mgi(void *f, bcf_info_t *info) { return p##_get_info(f, info); } \
  static void *p##_mma(const void *a, const void *b, const options_t *o, bcf_err_t *e) { \
    bcf_options_t policy = managed_policy(o, (concurrent_));                 \
    return p##_merge(a, b, &policy, e);                                      \
  }
#define MANAGED_FIXED(p, capacity_, concurrent_)                              \
  MANAGED_ADAPTERS(p, p##_insert, capacity_, concurrent_)                     \
  static bcf_err_t p##_mea(const void *f, bcf_fingerprint_fn fn, void *ctx) { \
    return p##_enumerate(f, fn, ctx);                                        \
  }                                                                          \
  static bcf_lookup_trace_t p##_mta(const void *f, uint64_t key) {             \
    return bcf_internal_trace_lookup(p##_internal_core_const(f), key);        \
  }
MANAGED_FIXED(bcf53, bcf53_slot_capacity, false)
MANAGED_FIXED(bcf36, bcf36_slot_capacity, false)
MANAGED_FIXED(bcf52t, bcf52t_slot_capacity, true)
#undef MANAGED_FIXED
#define MANAGED_X(p, concurrent_)                                             \
  static bcf_err_t p##_insert_without_info(struct p##_t *f, uint64_t key) {   \
    return p##_insert(f, key, NULL);                                           \
  }                                                                            \
  MANAGED_ADAPTERS(p, p##_insert_without_info, p##_max_x_slot_capacity,       \
                   concurrent_)                                                \
  static bcf_err_t p##_mria(void *f, uint64_t canonical, uint32_t retained_x) { \
    return p##_reinsert(f, canonical, retained_x);                             \
  }                                                                            \
  static bcf_err_t p##_mea(const void *f, bcf_fingerprint_fn fn, void *ctx) { \
    x_fingerprint_enumeration_adapter_t adapter = {fn, ctx};                  \
    return p##_enumerate(f, x_enumerate_as_fingerprint, &adapter);             \
  }                                                                          \
  static bcf_lookup_trace_t p##_mta(const void *f, uint64_t key) {             \
    return p##_trace_lookup(f, key);                                         \
  }                                                                          \
  static bcf_err_t p##_mrha(void *f, uint64_t counts[4]) {                    \
    return p##_retained_x_histogram(f, counts);                               \
  }                                                                          \
  static bcf_err_t p##_mxbua(void *f, size_t *used, size_t *available) {      \
    return bcf_x_table_bit_usage(p##_internal_table(f), used, available);     \
  }
MANAGED_X(bcf53x, false)
MANAGED_X(bcf36x, false)
MANAGED_X(bcf52tx, true)
#undef MANAGED_X
#undef MANAGED_ADAPTERS
#define MANAGED_VARIANT(p, rb, mt, hist_, xbits_, reinsert_, growth_reset_, growth_read_, \
                        merge_reset_, merge_read_)                            \
  {#p, p##_mca, p##_mda, p##_mia, p##_mla, p##_msqa, p##_msia, p##_msda, p##_mta, p##_mxa, p##_mra, reinsert_, \
   p##_mbia,                                                                  \
   p##_mbqa, p##_mbda, p##_mna, p##_mva, p##_msa, p##_mlba, p##_maba,        \
   p##_mea, hist_, xbits_, NULL, p##_mma, rb, mt, true, p##_mgi, growth_reset_, \
   growth_read_, merge_reset_, merge_read_}
static const variant_t managed_variants[] = {
    MANAGED_VARIANT(bcf53, BCF53_REM_BITS, false, NULL, NULL, NULL,
                    bcf_fixed_growth_benchmark_reset, bcf_fixed_growth_benchmark_read,
                    bcf_fixed_merge_benchmark_reset, bcf_fixed_merge_benchmark_read),
    MANAGED_VARIANT(bcf36, BCF36_REM_BITS, false, NULL, NULL, NULL,
                    bcf_fixed_growth_benchmark_reset, bcf_fixed_growth_benchmark_read,
                    bcf_fixed_merge_benchmark_reset, bcf_fixed_merge_benchmark_read),
    MANAGED_VARIANT(bcf52t, BCF52T_REM_BITS, true, NULL, NULL, NULL,
                    bcf_fixed_growth_benchmark_reset, bcf_fixed_growth_benchmark_read,
                    bcf_fixed_merge_benchmark_reset, bcf_fixed_merge_benchmark_read),
    MANAGED_VARIANT(bcf53x, 4u, false, bcf53x_mrha, bcf53x_mxbua, bcf53x_mria,
                    bcf_x_growth_benchmark_reset, bcf_x_growth_benchmark_read,
                    bcf_x_merge_benchmark_reset, bcf_x_merge_benchmark_read),
    MANAGED_VARIANT(bcf36x, 4u, false, bcf36x_mrha, bcf36x_mxbua, bcf36x_mria,
                    bcf_x_growth_benchmark_reset, bcf_x_growth_benchmark_read,
                    bcf_x_merge_benchmark_reset, bcf_x_merge_benchmark_read),
    MANAGED_VARIANT(bcf52tx, 4u, true, bcf52tx_mrha, bcf52tx_mxbua, bcf52tx_mria,
                    bcf_x_growth_benchmark_reset, bcf_x_growth_benchmark_read,
                    bcf_x_merge_benchmark_reset, bcf_x_merge_benchmark_read)};
#undef MANAGED_VARIANT

/* Called after timing and, for threaded runs, after all workers have joined. */
static void capture_final_info(const variant_t *variant, void *filter,
                                result_t *result) {
  if (filter == NULL) return;
  if (variant->x_bit_usage != NULL &&
      variant->x_bit_usage(filter, &result->x_used_bits,
                           &result->x_available_bits) != BCF_OK)
    exit(2);
  if (variant->retained_x_histogram != NULL) {
    if (variant->retained_x_histogram(filter, result->retained_x) != BCF_OK ||
        result->retained_x[0] + result->retained_x[1] +
                result->retained_x[2] + result->retained_x[3] !=
            variant->count(filter))
      exit(2);
    result->has_retained_x = true;
  }
  if (variant->get_info != NULL) {
    if (variant->get_info(filter, &result->final_info) != BCF_OK) exit(2);
    result->has_final_info = true;
  }
}

static bool prepare_dynamic_size_max(const variant_t *variant,
                                     const options_t *options, void *filter);

static void *create_at_level(const variant_t *variant,
                             const options_t *options) {
  if (options->expansion_level >= variant->remainder_bits)
    return NULL;
  void *filter = variant->create(options);
  if (variant->managed) {
    if (filter != NULL && !prepare_dynamic_size_max(variant, options, filter)) {
      variant->destroy(filter);
      return NULL;
    }
    return filter;
  }
  for (size_t level = 0; filter != NULL && level < options->expansion_level;
       ++level) {
    bcf_err_t error = BCF_OK;
    void *next = variant->expand(filter, &error);
    variant->destroy(filter);
    filter = error == BCF_OK ? next : NULL;
  }
  return filter;
}

static uint64_t benchmark_mix64(uint64_t z) {
  z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
  z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
  return z ^ (z >> 31);
}

static uint64_t benchmark_seed_derive(uint64_t root, uint64_t domain,
                                      uint64_t index) {
  return benchmark_mix64(root + domain +
                         index * UINT64_C(0xd1342543de82ef95));
}

static uint64_t benchmark_trial_seed(uint64_t master_seed, size_t trial) {
  return benchmark_seed_derive(master_seed, benchmark_seed_trial,
                               (uint64_t)trial);
}

/* Leaf workloads receive an already-derived root.  Keeping this conversion in
 * one helper makes a --trials 1 run exactly trial zero of a repeated run. */
static options_t benchmark_trial_options(const options_t *master,
                                         size_t trial) {
  assert(master != NULL);
  options_t one = *master;
  assert(trial <= SIZE_MAX - master->trial_offset);
  one.seed = benchmark_trial_seed(master->master_seed,
                                  trial + master->trial_offset);
  one.trials = 1u;
  one.trial_seeded = true;
  return one;
}

static uint64_t benchmark_stream_seed(uint64_t trial_seed, uint64_t domain,
                                      uint64_t index) {
  return benchmark_seed_derive(trial_seed, domain, index);
}

static uint64_t random64(uint64_t *s) {
  *s += UINT64_C(0x9e3779b97f4a7c15);
  return benchmark_mix64(*s);
}

static uint64_t key_digest(const uint64_t *values, size_t count) {
  uint64_t result = UINT64_C(1469598103934665603);
  for (size_t i = 0u; i < count; ++i) {
    result ^= values[i];
    result *= UINT64_C(1099511628211);
  }
  return result;
}

/* Prepare a common steady-state dynamic-size ceiling through the public API.
 * The warm-up is deliberately outside timed work: it grows the instance,
 * resets it without shrinking, then lets the caller load the measured
 * population. Exact X replay requests the target level directly; fixed
 * profiles use ordinary insertion. Thus every profile has the same final
 * level/64-byte bucket footprint without constructing a static generation
 * directly.
 *
 * max_owned_bytes cannot express this setup: that API cap intentionally covers
 * the temporary source-plus-candidate peak, whereas this benchmark mode fixes
 * the committed generation's steady footprint. */
static bool prepare_dynamic_size_max(const variant_t *variant,
                                     const options_t *options, void *filter) {
  if (!variant->managed || strcmp(options->dynamic_size, "max") != 0)
    return true;
  if (filter == NULL || variant->get_info == NULL || variant->reset == NULL)
    return false;

  bcf_info_t info;
  if (variant->get_info(filter, &info) != BCF_OK)
    return false;
  if (variant->reinsert != NULL && options->max_expansions != 0u) {
    if (variant->reinsert(filter, 0u, (uint32_t)options->max_expansions) !=
        BCF_OK)
      return false;
    if (variant->reset(filter) != BCF_OK ||
        variant->get_info(filter, &info) != BCF_OK)
      return false;
    return info.level == options->max_expansions && info.count == 0u;
  }
  uint64_t state = benchmark_stream_seed(options->seed,
                                         benchmark_seed_dynamic_warmup, 0u);
  size_t attempts = 0u;
  while (info.level < options->max_expansions) {
    /* Match the measured population's half-domain. Its high bit is reserved
     * for the disjoint absent-query stream. */
    bcf_err_t status =
        variant->insert(filter, random64(&state) & ~(UINT64_C(1) << 63));
    if (status != BCF_OK) {
      /* A small fixed filter can reach the target level between periodic
       * metadata checks, then fill before the next check. FULL is successful
       * setup only when this immediate refresh confirms that level. */
      if (status != BCF_ERR_FULL ||
          variant->get_info(filter, &info) != BCF_OK ||
          info.level < options->max_expansions)
        return false;
      break;
    }
    if (attempts == SIZE_MAX)
      return false;
    ++attempts;
    /* get_info may scan metadata for T/TX; inspect at bounded intervals. */
    if ((attempts & 4095u) == 0u &&
        variant->get_info(filter, &info) != BCF_OK)
      return false;
  }
  if (variant->reset(filter) != BCF_OK ||
      variant->get_info(filter, &info) != BCF_OK)
    return false;
  return info.level == options->max_expansions && info.count == 0u;
}

#ifdef DRAUGR_BCF_BENCHMARK_TESTING
static double (*bcf_benchmark_test_now)(void);
#endif

static double now(void) {
#ifdef DRAUGR_BCF_BENCHMARK_TESTING
  if (bcf_benchmark_test_now != NULL)
    return bcf_benchmark_test_now();
#endif
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

static void pmu_start(const options_t *options, bcf_benchmark_pmu_t *group) {
  const char *mode = options->pmu != NULL ? options->pmu : "none";
  if (!bcf_benchmark_pmu_open(group, mode) ||
      !bcf_benchmark_pmu_begin(group)) {
    fprintf(stderr, "PMU group '%s' is unavailable or cannot be enabled\n",
            mode);
    exit(2);
  }
}

static void pmu_stop(bcf_benchmark_pmu_t *group,
                     bcf_benchmark_pmu_result_t *result) {
  if (!bcf_benchmark_pmu_end(group, result)) {
    fputs("PMU group was multiplexed or could not be read\n", stderr);
    bcf_benchmark_pmu_close(group);
    exit(2);
  }
  bcf_benchmark_pmu_close(group);
}
static double ratio_size(size_t numerator, size_t denominator) {
  return denominator == 0u ? 0.0
                           : (double)numerator / (double)denominator;
}
static double ratio_u64(uint64_t numerator, uint64_t denominator) {
  return denominator == 0u ? 0.0
                           : (double)numerator / (double)denominator;
}

/* Stateful mixed/churn runs may end part way through a local cycle.  The
 * expected population is therefore defined by committed mutations, not by
 * the requested operation count. */
static bool expected_mutation_count(size_t initial_count, size_t deletes,
                                    size_t inserts, size_t *out) {
  if (out == NULL || inserts > SIZE_MAX - initial_count)
    return false;
  const size_t available = initial_count + inserts;
  if (deletes > available)
    return false;
  *out = available - deletes;
  return true;
}

static bool number(const char *s, size_t *out) {
  char *end;
  errno = 0;
  unsigned long long n = strtoull(s, &end, 0);
  if (errno || end == s || *end || n > SIZE_MAX)
    return false;
  *out = (size_t)n;
  return true;
}

static bool parse_cpu_list(const char *text, int *cpus, size_t capacity,
                           size_t *count_out) {
  if (text == NULL || cpus == NULL || count_out == NULL)
    return false;
  size_t count = 0u;
  const char *cursor = text;
  while (*cursor != '\0') {
    char *end = NULL;
    errno = 0;
    unsigned long value = strtoul(cursor, &end, 10);
    if (errno != 0 || end == cursor || value > INT_MAX || count == capacity)
      return false;
    for (size_t i = 0u; i < count; ++i)
      if (cpus[i] == (int)value)
        return false;
    cpus[count++] = (int)value;
    if (*end == '\0') {
      cursor = end;
      break;
    }
    if (*end != ',')
      return false;
    cursor = end + 1;
    if (*cursor == '\0')
      return false;
  }
  *count_out = count;
  return count != 0u;
}
static bool choice(const char *value, const char *const *values, size_t count) {
  for (size_t i = 0; i < count; i++)
    if (!strcmp(value, values[i]))
      return true;
  return false;
}
static void usage(const char *p) {
  fprintf(
      stderr,
      "Usage: %s [--workload "
      "all|throughput|batch|load|fpr|failure|aging|enumerate|expand|merge|growth|"
      "concurrent|count]\n"
      " [--variant "
      "all|bcf53|bcf36|bcf52t|bcf53x|bcf36x|bcf52tx]\n"
      " [--operation all|insert|lookup|delete|mixed|churn]\n"
      " [--buckets N] [--items N] [--operations N] [--batch-size 1..64]\n"
      " [--expansion-level 0..15]\n"
      " [--merge-inputs paired|self|right-max|saturated|delta|delta8|delta256] (right-max requires dynamic merge)\n"
      " [--merge-mode public|reinsert|direct-ordered|direct-shuffled]\n"
      " [--threads N] [--trials N] [--seed master-seed]\n"
      " [--trial-offset N] [--output human|kv] [--key-schedule prng|permutation]\n"
      " [--canonical-domain N] (reference-paired hash boundary)\n"
      " [--pmu none|core|cache|frontend] (separate exact-timed-region run)\n"
      " [--kernel auto|scalar|avx2|avx512] (quiescent benchmark override)\n"
      " [--initial-state populated|empty] (throughput/batch/concurrent insert; default: populated)\n"
      " [--query-set present|absent] (lookup; delete absent is verified negative)"
      " [--affinity none|compact] [--cpu-list 0,2,4] [--front-skew uniform|hot]"
      " [--latency-sample stride --latency-batch operations]"
      " [--x-history off|mixed] (static only; default: mixed)\n"
      " [--interface dynamic|static] (default: dynamic)"
      " [--dynamic-size auto|max|history] (dynamic only; default: auto)\n"
      " [--max-expansions levels --max-owned-bytes bytes --concurrency-slots slots]\n",
      p);
}
static size_t merge_delta_divisor(const char *inputs) {
  if (!strcmp(inputs, "delta8")) return 8;
  if (!strcmp(inputs, "delta")) return 64;
  if (!strcmp(inputs, "delta256")) return 256;
  return 0;
}

static bool options(int argc, char **argv, options_t *o) {
  static const char *const workloads[] = {
      "all",   "throughput", "batch",  "load",  "fpr",        "failure",
      "aging", "enumerate",  "expand", "merge", "concurrent", "count", "growth"};
  static const char *const variant_names[] = {
      "all", "bcf53", "bcf36", "bcf52t", "bcf53x", "bcf36x", "bcf52tx"};
  static const char *const operations[] = {"all", "insert", "lookup", "delete",
                                           "mixed", "churn"};
  static const char *const query_sets[] = {"present", "absent"};
  /* With --variant all, the shared default bucket count and population are an
   * equal-logical-bucket-space comparison: every profile uses the same number
   * of 64-byte front and backyard buckets. Their slot capacities differ. */
  *o = (options_t){.workload = "all",
                   .variant = "all",
                   .operation = "all",
                   .query_set = "present",
                   .merge_mode = "public",
                   .merge_inputs = "paired",
                   .front_skew = "uniform",
                   .interface = "dynamic",
                   .dynamic_size = "auto",
                   .initial_state = "populated",
                   .output = "human",
                   .key_schedule = "prng",
                   .cpu_list = NULL,
                   .pmu = "none",
                   .kernel = "auto",
                   .max_expansions = 3u,
                   .buckets = 16384,
                   .items = 131072,
                   .operations = 262144,
                   .batch = 64,
                   .expansion_level = 0,
                   .trials = 32,
                   .threads = 4,
                   .seed = 42,
                   .master_seed = 42,
                   .compact_affinity = false,
                   .latency_sample = 0u,
                   .latency_batch = 16u,
                   .x_history = true};
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--help")) {
      usage(argv[0]);
      exit(0);
    }
    if (++i >= argc)
      return false;
    const char *n = argv[i - 1], *v = argv[i];
    size_t x;
    if (!strcmp(n, "--workload"))
      o->workload = v;
    else if (!strcmp(n, "--variant"))
      o->variant = v;
    else if (!strcmp(n, "--operation"))
      o->operation = v;
    else if (!strcmp(n, "--interface"))
      o->interface = v;
    else if (!strcmp(n, "--dynamic-size"))
      o->dynamic_size = v;
    else if (!strcmp(n, "--max-expansions") && number(v, &x))
      o->max_expansions = x;
    else if (!strcmp(n, "--max-owned-bytes") && number(v, &x))
      o->max_owned_bytes = x;
    else if (!strcmp(n, "--concurrency-slots") && number(v, &x))
      o->concurrency_slots = x;
    else if (!strcmp(n, "--buckets") && number(v, &x))
      o->buckets = x;
    else if (!strcmp(n, "--items") && number(v, &x))
      o->items = x;
    else if (!strcmp(n, "--operations") && number(v, &x))
      o->operations = x;
    else if (!strcmp(n, "--batch-size") && number(v, &x))
      o->batch = x;
    else if (!strcmp(n, "--expansion-level") && number(v, &x))
      o->expansion_level = x;
    else if (!strcmp(n, "--canonical-domain") && number(v, &x))
      o->canonical_domain = x;
    else if (!strcmp(n, "--threads") && number(v, &x) && x < UINT_MAX)
      o->threads = (unsigned)x;
    else if (!strcmp(n, "--trials") && number(v, &x))
      o->trials = x;
    else if (!strcmp(n, "--trial-offset") && number(v, &x))
      o->trial_offset = x;
    else if (!strcmp(n, "--seed") && number(v, &x))
      o->seed = o->master_seed = x;
    else if (!strcmp(n, "--initial-state"))
      o->initial_state = v;
    else if (!strcmp(n, "--query-set"))
      o->query_set = v;
    else if (!strcmp(n, "--merge-inputs"))
      o->merge_inputs = v;
    else if (!strcmp(n, "--merge-mode"))
      o->merge_mode = v;
    else if (!strcmp(n, "--output"))
      o->output = v;
    else if (!strcmp(n, "--key-schedule"))
      o->key_schedule = v;
    else if (!strcmp(n, "--cpu-list"))
      o->cpu_list = v;
    else if (!strcmp(n, "--pmu"))
      o->pmu = v;
    else if (!strcmp(n, "--kernel"))
      o->kernel = v;
    else if (!strcmp(n, "--affinity")) {
      if (!strcmp(v, "none"))
        o->compact_affinity = false;
      else if (!strcmp(v, "compact"))
        o->compact_affinity = true;
      else
        return false;
    } else if (!strcmp(n, "--front-skew")) {
      o->front_skew = v;
    } else if (!strcmp(n, "--latency-sample") && number(v, &x)) {
      o->latency_sample = x;
    } else if (!strcmp(n, "--latency-batch") && number(v, &x)) {
      o->latency_batch = x;
    } else if (!strcmp(n, "--x-history")) {
      if (!strcmp(v, "off"))
        o->x_history = false;
      else if (!strcmp(v, "mixed"))
        o->x_history = true;
      else
        return false;
    } else
      return false;
  }
  bool portable_domain = true;
#if !defined(__SIZEOF_INT128__) || __SIZEOF_INT128__ < 16 ||                  \
    defined(DRAUGR_BCF_TEST_FORCE_NO_UINT128)
  portable_domain = o->canonical_domain == 0u;
#endif
  return portable_domain && o->buckets && o->items && o->operations &&
         o->trials && o->threads &&
         o->max_expansions < 16u && o->concurrency_slots <= UINT32_MAX &&
         choice(o->interface, (const char *const[]){"dynamic", "static"}, 2) &&
         choice(o->dynamic_size,
                (const char *const[]){"auto", "max", "history"}, 3) &&
         (strcmp(o->interface, "dynamic") != 0 ||
          (o->expansion_level == 0u && !strcmp(o->merge_mode, "public") &&
           strcmp(o->workload, "expand") && strcmp(o->workload, "aging"))) &&
         (strcmp(o->interface, "static") != 0 || !strcmp(o->dynamic_size, "auto")) &&
         (!strcmp(o->dynamic_size, "auto") || strcmp(o->workload, "growth")) &&
         o->batch && o->batch <= 64 &&
         (o->latency_sample == 0u ||
          (o->latency_batch != 0u &&
           o->latency_sample >= o->latency_batch)) &&
         o->expansion_level < 16 &&
         choice(o->workload, workloads,
                sizeof(workloads) / sizeof(*workloads)) &&
         choice(o->variant, variant_names,
                sizeof(variant_names) / sizeof(*variant_names)) &&
         choice(o->operation, operations,
                sizeof(operations) / sizeof(*operations)) &&
         choice(o->query_set, query_sets,
                sizeof(query_sets) / sizeof(*query_sets)) &&
         choice(o->initial_state,
                (const char *const[]){"populated", "empty"}, 2) &&
         choice(o->output, (const char *const[]){"human", "kv"}, 2) &&
         choice(o->key_schedule,
                (const char *const[]){"prng", "permutation"}, 2) &&
         choice(o->pmu,
                (const char *const[]){"none", "core", "cache", "frontend"},
                4) &&
         choice(o->kernel,
                (const char *const[]){"auto", "scalar", "avx2", "avx512"}, 4) &&
         choice(o->front_skew, (const char *const[]){"uniform", "hot"}, 2) &&
         (!strcmp(o->merge_inputs, "paired") ||
          (!strcmp(o->workload, "merge") &&
           (!strcmp(o->merge_inputs, "self") ||
            (merge_delta_divisor(o->merge_inputs) &&
             o->items >= merge_delta_divisor(o->merge_inputs) &&
             !strcmp(o->interface, "dynamic") && strcmp(o->variant, "all")) ||
            (!strcmp(o->merge_inputs, "saturated") &&
             !o->expansion_level && !o->canonical_domain &&
             !strcmp(o->dynamic_size, "auto") &&
             o->items % o->buckets == 0 &&
             strcmp(o->variant, "all") &&
             o->items / o->buckets == (strstr(o->variant, "36") ? 29u : 53u)) ||
            (!strcmp(o->merge_inputs, "right-max") &&
             !strcmp(o->interface, "dynamic") &&
             !strcmp(o->dynamic_size, "auto") && o->max_expansions > 0)))) &&
         choice(o->merge_mode,
                (const char *const[]){"public", "reinsert", "direct-ordered",
                                      "direct-shuffled"},
                4);
}
static bool selected(const char *want, const char *value) {
  return !strcmp(want, "all") || !strcmp(want, value);
}
static const char *bench_operation_name(bench_operation_t operation) {
  static const char *const names[] = {"insert", "lookup", "delete", "mixed",
                                      "churn"};
  return names[operation];
}

/* Rejected mutations are part of two deliberately bounded workloads: an
 * insertion can run out of placement, and a verified-negative deletion finds
 * no matching record. Every other mutation error censors the trial. */
static bool benchmark_expected_mutation_rejection(
    bench_operation_t operation, bool absent_delete, bcf_err_t status) {
  return (operation == BCF_BENCH_INSERT && status == BCF_ERR_FULL) ||
         (operation == BCF_BENCH_DELETE && absent_delete &&
          status == BCF_ERR_NOT_FOUND);
}

/* Record one scalar mutation attempt. `completed` deliberately counts every
 * attempted call, including expected bounded-workload rejections; it is the
 * numerator for the emitted attempted-operation rate. */
static bool benchmark_record_mutation_attempt(
    bench_operation_t operation, bool absent_delete, bcf_err_t status,
    uint64_t *completed, uint64_t *successes, bcf_err_t *operation_error) {
  assert(completed != NULL && successes != NULL && operation_error != NULL);
  ++*completed;
  if (status == BCF_OK) {
    ++*successes;
    return true;
  }
  if (benchmark_expected_mutation_rejection(operation, absent_delete, status))
    return true;
  *operation_error = status;
  return false;
}

static result_t *captured_result;
static double result_mops(const result_t *result) {
  /* This is attempted-operation throughput; successful mutations are emitted
   * separately because bounded workloads may intentionally reject attempts. */
  return result->seconds != 0.0
             ? (double)result->completed / result->seconds / 1e6
             : 0.0;
}
static int result_mops_compare(const void *lhs, const void *rhs) {
  const result_t *a = lhs;
  const result_t *b = rhs;
  const double amops = result_mops(a);
  const double bmops = result_mops(b);
  return (amops > bmops) - (amops < bmops);
}
static int result_completed_compare(const void *lhs, const void *rhs) {
  const result_t *a = lhs;
  const result_t *b = rhs;
  return (a->completed > b->completed) - (a->completed < b->completed);
}
static int result_successes_compare(const void *lhs, const void *rhs) {
  const result_t *a = lhs;
  const result_t *b = rhs;
  return (a->successes > b->successes) - (a->successes < b->successes);
}
static int result_load_compare(const void *lhs, const void *rhs) {
  const result_t *a = lhs;
  const result_t *b = rhs;
  return (a->load > b->load) - (a->load < b->load);
}
static const char *bcf_error_name(bcf_err_t error) {
  switch (error) {
  case BCF_OK:
    return "BCF_OK";
  case BCF_ERR_INVALID_PARAM:
    return "BCF_ERR_INVALID_PARAM";
  case BCF_ERR_FULL:
    return "BCF_ERR_FULL";
  case BCF_ERR_NOT_FOUND:
    return "BCF_ERR_NOT_FOUND";
  case BCF_ERR_ALLOC:
    return "BCF_ERR_ALLOC";
  case BCF_ERR_INTEGRITY:
    return "BCF_ERR_INTEGRITY";
  case BCF_ERR_STOPPED:
    return "BCF_ERR_STOPPED";
  case BCF_ERR_OVERFLOW:
    return "BCF_ERR_OVERFLOW";
  case BCF_ERR_BUFFER_TOO_SMALL:
    return "BCF_ERR_BUFFER_TOO_SMALL";
  }
  return "BCF_ERR_UNKNOWN";
}

/* Stable, whitespace-separated key=value output for report orchestration.
 * Values are deliberately token-safe. New fields may be appended; existing
 * field meanings are kept stable. */
static void emit_kv(const options_t *o, const result_t *r) {
  const char *query_set = r->query_set != NULL ? r->query_set : o->query_set;
  const bcf_err_t reported_error = !strcmp(r->workload, "merge")
                                       ? r->merge_error
                                       : r->operation_error;
  printf("bcf_result schema=1 variant=%s workload=%s operation=%s "
         "interface=%s kernel=%s selected_kernel=%d query_set=%s "
         "threads=%u buckets=%zu items=%zu "
         "operations=%zu batch=%zu completed=%" PRIu64
         " successes=%" PRIu64 " seconds=%.17g attempt_mops=%.17g "
         "successful_mops=%.17g load=%.17g logical_bytes=%zu "
         "allocated_bytes=%zu normalization_capacity=%zu "
         "false_positives=%" PRIu64 " ci_low=%.17g ci_high=%.17g "
         "master_seed=%" PRIu64 " trial_seed=%" PRIu64
         " trial=%zu trials=%zu trial_offset=%zu key_schedule=%s "
         "canonical_domain=%zu status=%s merge_attempts=%zu "
         "merge_successes=%zu merge_full_failures=%zu\n",
         r->variant, r->workload, r->operation, o->interface, o->kernel,
         bcf_runtime_dispatch_get_selected_kernel(), query_set,
         r->threads, r->buckets, r->items, r->operations, r->batch,
         r->completed, r->successes, r->seconds, result_mops(r),
         r->seconds != 0.0 ? (double)r->successes / r->seconds / 1e6 : 0.0,
         r->load, r->logical_bytes, r->allocated_bytes,
         r->normalization_capacity, r->false_positives, r->ci_low, r->ci_high,
         r->master_seed, r->seed, r->trial,
         r->trials, o->trial_offset, o->key_schedule, o->canonical_domain,
         bcf_error_name(reported_error), r->merge_attempts,
         r->merge_successes, r->merge_full_failures);
  printf("bcf_schedule schema=1 variant=%s trial=%zu population_digest=%" PRIu64
         " operation_digest=%" PRIu64 "\n",
         r->variant, r->trial, r->population_digest, r->operation_digest);
  if (r->has_initial_retained_x)
    printf("bcf_x_initial schema=1 variant=%s trial=%zu x0=%" PRIu64
           " x1=%" PRIu64 " x2=%" PRIu64 " x3=%" PRIu64
           " used_bits=%zu available_bits=%zu utilization=%.17g\n",
           r->variant, r->trial, r->initial_retained_x[0],
           r->initial_retained_x[1], r->initial_retained_x[2],
           r->initial_retained_x[3], r->initial_x_used_bits,
           r->initial_x_available_bits,
           ratio_size(r->initial_x_used_bits, r->initial_x_available_bits));
  if (r->has_final_info)
    printf("bcf_state schema=1 variant=%s trial=%zu level=%u "
           "front_buckets=%zu stored=%zu capacity=%zu peak_owned_bytes=%zu\n",
           r->variant, r->trial, r->final_info.level,
           r->final_info.front_buckets, r->final_info.count,
           r->final_info.capacity, r->final_info.peak_allocated_bytes);
  if (r->has_retained_x)
    printf("bcf_x_state schema=1 variant=%s trial=%zu x0=%" PRIu64
           " x1=%" PRIu64 " x2=%" PRIu64 " x3=%" PRIu64
           " used_bits=%zu available_bits=%zu utilization=%.17g\n",
           r->variant, r->trial, r->retained_x[0], r->retained_x[1],
           r->retained_x[2], r->retained_x[3], r->x_used_bits,
           r->x_available_bits,
           ratio_size(r->x_used_bits, r->x_available_bits));
  if (r->front_probes_per_op != 0.0)
    printf("bcf_trace schema=1 variant=%s trial=%zu front_probes_per_op=%.17g "
           "back_queries_per_op=%.17g distinct_back_buckets_per_op=%.17g\n",
           r->variant, r->trial, r->front_probes_per_op,
           r->back_queries_per_op, r->distinct_back_buckets_per_op);
  if (!strcmp(r->workload, "fpr"))
    printf("bcf_fpr schema=1 variant=%s trial=%zu samples=%" PRIu64
           " false_positives=%" PRIu64 " estimate=%.17g ci_low=%.17g "
           "ci_high=%.17g\n",
           r->variant, r->trial, r->completed, r->false_positives,
           ratio_u64(r->false_positives, r->completed), r->ci_low, r->ci_high);
  if (!strcmp(r->workload, "merge") && r->trial != 0u)
    printf("bcf_merge_inputs schema=1 variant=%s trial=%zu mode=%s inputs=%s "
           "left_level=%zu right_level=%zu cap=%zu\n",
           r->variant, r->trial, r->merge_mode, o->merge_inputs,
           r->merge_left_level, r->merge_right_level, o->max_owned_bytes);
  if (!strcmp(r->workload, "merge") && r->merge_stats.levels_attempted != 0u)
    printf("bcf_merge_path schema=1 variant=%s trial=%zu levels=%" PRIu64
           " candidates=%" PRIu64 " direct_attempts=%" PRIu64
           " direct_successes=%" PRIu64 " direct_full=%" PRIu64
           " replay_attempts=%" PRIu64 " replay_full=%" PRIu64
           " target_full=%" PRIu64 " direct_records=%" PRIu64
           " replay_records_submitted=%" PRIu64
           " delta=%" PRIu64 " delta_rebuilds=%" PRIu64
           " touched=%" PRIu64 " cloned_bytes=%" PRIu64 " packed_delta=%" PRIu64
           " delta_examined=%" PRIu64 " delta_moves=%" PRIu64
           " base_back_decoded=%" PRIu64 " active_buckets=%" PRIu64
           " max_rank=%" PRIu64 " certified=%" PRIu64 " flow_calls=%" PRIu64
           " infeasible=%" PRIu64 " assign_ns=%" PRIu64 " flow_ns=%" PRIu64
           " x_blocked=%" PRIu64 " x_moves=%" PRIu64 " x_capped=%" PRIu64
           " x_searches=%" PRIu64 " x_reassigned=%" PRIu64
           " x_max_tie=%" PRIu64 " x_pairs=%" PRIu64 " x_compile_ns=%" PRIu64
           " runs=%" PRIu64 " fronts=%" PRIu64 " sparse=%" PRIu64
           " x_current=%" PRIu64 " packed_parents=%" PRIu64
           " back_visits=%" PRIu64 " back_scans=%" PRIu64 " back_decoded=%" PRIu64
           " source_back=%" PRIu64 " tail=%" PRIu64
           " splits=%" PRIu64 " aliases=%" PRIu64 " combined=%" PRIu64
           " peeled=%" PRIu64 " cores=%" PRIu64 " simple_cycles=%" PRIu64
           " left_records=%zu right_records=%zu peak_total_bytes=%zu\n",
           r->variant, r->trial, r->merge_stats.levels_attempted,
           r->merge_stats.candidates_allocated, r->merge_stats.direct_attempts,
           r->merge_stats.direct_successes, r->merge_stats.direct_full_failures,
           r->merge_stats.replay_attempts, r->merge_stats.replay_full_failures,
           r->merge_stats.target_full_failures,
           r->merge_stats.direct_records_committed,
           r->merge_stats.replay_records_submitted,
           r->merge_stats.delta_attempts, r->merge_stats.delta_rebuilds,
           r->merge_stats.delta_touched, r->merge_stats.cloned_bytes,
           r->merge_stats.delta_packed, r->merge_stats.delta_examined,
           r->merge_stats.delta_moves, r->merge_stats.base_back_decoded,
           r->merge_stats.active_buckets, r->merge_stats.max_cycle_rank,
           r->merge_stats.certified_cores, r->merge_stats.flow_calls,
           r->merge_stats.infeasible_tails, r->merge_stats.assign_ns,
           r->merge_stats.flow_ns,
           r->merge_stats.x_blocked, r->merge_stats.x_moves, r->merge_stats.x_capped,
           r->merge_stats.x_searches, r->merge_stats.x_reassigned,
           r->merge_stats.x_max_tie, r->merge_stats.x_pairs, r->merge_stats.x_compile_ns,
           r->merge_stats.run_attempts, r->merge_stats.front_attempts,
           r->merge_stats.sparse_attempts, r->merge_stats.x_current_attempts,
           r->merge_stats.packed_parents, r->merge_stats.source_back_visits,
           r->merge_stats.source_back_scans, r->merge_stats.source_back_decoded,
           r->merge_stats.source_back_records, r->merge_stats.tail_records,
           r->merge_stats.split_runs, r->merge_stats.alias_groups,
           r->merge_stats.combined_groups, r->merge_stats.peeled_edges,
           r->merge_stats.cyclic_components, r->merge_stats.simple_cycles,
           r->merge_left_records,
           r->merge_right_records, r->merge_peak_total_bytes);
  if (r->latency_samples != 0u)
    printf("bcf_latency schema=1 variant=%s trial=%zu samples=%" PRIu64
           " stride=%zu batch=%zu p50_us=%.17g p95_us=%.17g "
           "p99_us=%.17g max_us=%.17g timer_pair_p50_us=%.17g "
           "timer_pair_p99_us=%.17g\n",
           r->variant, r->trial, r->latency_samples, o->latency_sample,
           o->latency_batch, r->latency_p50_us, r->latency_p95_us,
           r->latency_p99_us, r->latency_max_us,
           r->latency_timer_p50_us, r->latency_timer_p99_us);
  if (r->lock_acquisitions != 0u)
    printf("bcf_lock schema=1 variant=%s trial=%zu acquisitions=%" PRIu64
           " failed_acquire_attempts=%" PRIu64
           " spin_attempts_per_op=%.17g max_spin_attempts=%" PRIu64 "\n",
           r->variant, r->trial, r->lock_acquisitions, r->lock_failures,
           ratio_u64(r->lock_failures, r->completed),
           r->lock_maximum_failures);
  if (r->pmu.count != 0u) {
    printf("bcf_pmu schema=1 variant=%s trial=%zu", r->variant, r->trial);
    for (size_t i = 0u; i < r->pmu.count; ++i)
      printf(" %s=%" PRIu64, r->pmu.names[i], r->pmu.values[i]);
    putchar('\n');
  }
}

static void emit_interface_context(const options_t *o) {
  if (!strcmp(o->interface, "dynamic"))
    printf("          interface=dynamic dynamic_size=%s max_expansions=%zu\n",
           o->dynamic_size, o->max_expansions);
  else
    printf("          interface=static expansion_level=%zu\n",
           o->expansion_level);
}

static void emit(const options_t *o, const result_t *r) {
  result_t normalized = *r;
  normalized.expansion_level = o->expansion_level;
  normalized.master_seed = o->master_seed;
  normalized.merge_mode = !strcmp(normalized.workload, "merge")
                              ? (normalized.merge_mode != NULL
                                     ? normalized.merge_mode
                                     : "unknown")
                              : "n/a";
  normalized.front_skew =
      !strcmp(normalized.workload, "concurrent") ? o->front_skew : "n/a";
  if (normalized.trials == 0)
    normalized.trials = 1;
  r = &normalized;
  if (captured_result != NULL) {
    *captured_result = *r;
    return;
  }
  if (o->output != NULL && !strcmp(o->output, "kv")) {
    emit_kv(o, r);
    return;
  }
  const bool is_merge = !strcmp(r->workload, "merge");
  const bool is_failure = !strcmp(r->workload, "failure");
  const bool is_fpr = !strcmp(r->workload, "fpr");
  const bool is_censored = r->operation_error != BCF_OK;
  char level_text[32];
  if (!strcmp(o->interface, "dynamic"))
    snprintf(level_text, sizeof(level_text), "auto<=%zu", o->max_expansions);
  else
    snprintf(level_text, sizeof(level_text), "%zu", r->expansion_level);
  emit_interface_context(o);
  if (r->has_final_info && !is_fpr)
    printf("          final_level=%u final_front_buckets=%zu stored=%zu "
           "normalization_capacity=%zu owned_peak=%zuB\n",
           r->final_info.level, r->final_info.front_buckets,
           r->final_info.count, r->final_info.capacity,
           r->final_info.peak_allocated_bytes);
  if (r->initial_state != NULL)
    printf("          initial_state=%s initial_stored=%zu "
           "initial_normalization_capacity=%zu initial_load=%.4f\n",
           r->initial_state, r->initial_stored,
           r->initial_normalization_capacity, r->initial_load);
  if (r->has_initial_retained_x)
    printf("          initial_retained_x=x0=%" PRIu64 " x1=%" PRIu64
           " x2=%" PRIu64 " x3=%" PRIu64
           " occupied_bits=%zu/%zu (%.4f)\n",
           r->initial_retained_x[0], r->initial_retained_x[1],
           r->initial_retained_x[2], r->initial_retained_x[3],
           r->initial_x_used_bits, r->initial_x_available_bits,
           ratio_size(r->initial_x_used_bits, r->initial_x_available_bits));
  if (!strcmp(r->workload, "growth"))
    printf("          growth_events=%zu\n", r->growth_events);
  const char *query_set = r->query_set != NULL
                              ? r->query_set
                              : (!strcmp(r->operation, "lookup") ||
                                         !strcmp(r->operation, "delete")
                                     ? o->query_set
                                     : "n/a");
  if (is_censored) {
    printf("%-7s %-10s %-6s set=%-7s t=%-3u buckets=%-7zu level=%-8s "
           "skew=%-7s attempted=%-9" PRIu64 " batch=%-2zu "
           "%9s attempt_Mops/s success=%" PRIu64 " load=%.4f\n",
           r->variant, r->workload, r->operation, query_set, r->threads,
           r->buckets, level_text, r->front_skew, r->completed,
           r->batch, "n/a", r->successes, r->load);
  } else if (is_failure && !r->failure_quantiles_valid) {
    printf("%-7s %-10s %-6s set=%-7s t=%-3u buckets=%-7zu level=%-8s "
           "skew=%-7s attempted=%-9" PRIu64 " batch=%-2zu "
           "%9s attempt_Mops/s success=%" PRIu64 " load=%s\n",
           r->variant, r->workload, r->operation, query_set, r->threads,
           r->buckets, level_text, r->front_skew, r->completed,
           r->batch, "n/a", r->successes, "n/a");
  } else if (is_merge && r->merge_error != BCF_OK) {
    printf("%-7s %-10s %-6s set=%-7s t=%-3u buckets=%-7zu level=%-8s "
           "skew=%-7s attempted=%-9" PRIu64 " batch=%-2zu "
           "%9s attempt_Mops/s success=%" PRIu64 " load=%.4f\n",
           r->variant, r->workload, r->operation, query_set, r->threads,
           r->buckets, level_text, r->front_skew, r->completed,
           r->batch, "n/a", r->successes, r->load);
  } else if (is_fpr && r->fpr_pooled) {
    const double mops = result_mops(r);
    printf("%-7s %-10s %-6s set=%-7s t=%-3u buckets=%-7zu level=%-8s "
           "skew=%-7s attempted=%-9" PRIu64 " batch=%-2zu "
           "%9.3f attempt_Mops/s success=%" PRIu64 " load=%s\n",
           r->variant, r->workload, r->operation, query_set, r->threads,
           r->buckets, level_text, r->front_skew, r->completed,
           r->batch, mops, r->successes, "pooled");
  } else {
    const double mops = result_mops(r);
    printf("%-7s %-10s %-6s set=%-7s t=%-3u buckets=%-7zu level=%-8s "
           "skew=%-7s attempted=%-9" PRIu64 " batch=%-2zu "
           "%9.3f attempt_Mops/s success=%" PRIu64 " load=%.4f\n",
           r->variant, r->workload, r->operation, query_set, r->threads,
           r->buckets, level_text, r->front_skew, r->completed,
           r->batch, mops, r->successes, r->load);
  }
  if (is_merge) {
    printf("          merge_mode=%s merge_status=%s elapsed=%.3f ms\n",
           r->merge_mode, bcf_error_name(r->merge_error),
           r->seconds * 1e3);
    if (r->merge_attempts != 0u)
      printf("          merge_trials=%zu merge_successes=%zu "
             "merge_full_failures=%zu failure_rate=%.4f\n",
             r->merge_attempts, r->merge_successes, r->merge_full_failures,
             ratio_size(r->merge_full_failures, r->merge_attempts));
    if (r->merge_stats.candidates_allocated != 0u)
      printf("          merge_path levels=%" PRIu64 " candidates=%" PRIu64
             " direct=%" PRIu64 "/%" PRIu64 "/%" PRIu64
             " replay=%" PRIu64 "/%" PRIu64 " target_full=%" PRIu64
             " direct_records=%" PRIu64 " replay_records_submitted=%" PRIu64
             " left_records=%zu right_records=%zu peak_total=%zuB\n",
             r->merge_stats.levels_attempted,
             r->merge_stats.candidates_allocated,
             r->merge_stats.direct_attempts, r->merge_stats.direct_successes,
             r->merge_stats.direct_full_failures,
             r->merge_stats.replay_attempts,
             r->merge_stats.replay_full_failures,
             r->merge_stats.target_full_failures,
             r->merge_stats.direct_records_committed,
             r->merge_stats.replay_records_submitted, r->merge_left_records,
             r->merge_right_records, r->merge_peak_total_bytes);
  }
  if (is_failure) {
    printf("          failure_trials=%zu censored_trials=%zu\n",
           r->failure_trials, r->censored_trials);
    if (r->failure_quantiles_valid)
      printf("          failure_load_q01=%.6f failure_load_q10=%.6f "
             "failure_load_q50=%.6f\n",
             r->q01, r->q10, r->q50);
    else
      puts("          failure_load_quantiles=unavailable (operation cap reached)");
  }
  if (is_censored)
    printf("          trial_status=censored operation_status=%s "
           "requested_operations=%zu\n",
           bcf_error_name(r->operation_error), r->operations);
  if (o->x_history &&
      (!strcmp(r->variant, "bcf53x") || !strcmp(r->variant, "bcf36x") ||
       !strcmp(r->variant, "bcf52tx")))
    puts(!strcmp(o->interface, "dynamic")
             ? "          x_population=automatic"
             : "          x_population=mixed");
  if (r->has_retained_x)
    printf("          retained_x=x0=%" PRIu64 " x1=%" PRIu64
           " x2=%" PRIu64 " x3=%" PRIu64
           " occupied_bits=%zu/%zu (%.4f)\n",
           r->retained_x[0], r->retained_x[1], r->retained_x[2],
           r->retained_x[3], r->x_used_bits, r->x_available_bits,
           ratio_size(r->x_used_bits, r->x_available_bits));
  if (!strcmp(r->workload, "count") && r->completed != 0u)
    printf("          latency=%.3f us/count\n",
           r->seconds * 1e6 / (double)r->completed);
  if (r->front_probes_per_op != 0.0)
    printf("          probes/op front=%.4f back_queries=%.4f "
           "distinct_back_buckets=%.4f\n",
           r->front_probes_per_op, r->back_queries_per_op,
           r->distinct_back_buckets_per_op);
  if (r->lock_acquisitions != 0u)
    printf("          lock_stats acquisitions=%" PRIu64
           " failed_acquire_attempts=%" PRIu64
           " spin_attempts/op=%.4f max_spin_attempts=%" PRIu64 "\n",
           r->lock_acquisitions, r->lock_failures,
           ratio_u64(r->lock_failures, r->completed),
           r->lock_maximum_failures);
  if (r->latency_samples != 0u)
    printf("          microbatch_op_us samples=%" PRIu64
           " stride=%zu batch=%zu p50=%.3f p95=%.3f p99=%.3f max=%.3f\n",
           r->latency_samples, o->latency_sample, o->latency_batch,
           r->latency_p50_us, r->latency_p95_us, r->latency_p99_us,
           r->latency_max_us);
  if (r->latency_samples != 0u)
    printf("          timer_pair_us p50=%.3f p99=%.3f (not subtracted)\n",
           r->latency_timer_p50_us, r->latency_timer_p99_us);
  if (r->pmu.count != 0u) {
    printf("          pmu");
    for (size_t i = 0u; i < r->pmu.count; ++i)
      printf(" %s=%" PRIu64, r->pmu.names[i], r->pmu.values[i]);
    putchar('\n');
  }
  if (r->statistic != NULL) {
    printf("          statistic=%s trial=%zu master_seed=%" PRIu64,
           r->statistic, r->trial, r->master_seed);
    if (!strcmp(r->statistic, "trial"))
      printf(" trial_seed=%" PRIu64, r->seed);
    if (r->has_epoch)
      printf(" epoch=%zu", r->epoch);
    putchar('\n');
  }
  if (is_fpr) {
    if (r->fpr_pooled && r->has_fpr_state_range) {
      const fpr_state_range_t *state = &r->fpr_state_range;
      printf("          pooled_fpr_state level=[%u,%u] stored=[%zu,%zu] "
             "normalization_capacity=[%zu,%zu] load=[%.6f,%.6f]\n",
             state->level_min, state->level_max, state->stored_min,
             state->stored_max, state->capacity_min, state->capacity_max,
             state->load_min, state->load_max);
      printf("          pooled_trial_storage logical=[%zu,%zu]B "
             "allocated=[%zu,%zu]B\n",
             state->logical_min, state->logical_max, state->allocated_min,
             state->allocated_max);
      if (state->has_retained_x)
        printf("          pooled_retained_x x0=[%" PRIu64 ",%" PRIu64
               "] x1=[%" PRIu64 ",%" PRIu64 "] x2=[%" PRIu64
               ",%" PRIu64 "] x3=[%" PRIu64 ",%" PRIu64 "]\n",
               state->retained_x_min[0], state->retained_x_max[0],
               state->retained_x_min[1], state->retained_x_max[1],
               state->retained_x_min[2], state->retained_x_max[2],
               state->retained_x_min[3], state->retained_x_max[3]);
      /* This interval samples queries from the pooled constructed filters;
       * seed-identified trial rows and the state ranges above describe
       * construction variation instead. */
      printf("          trials=%zu pooled_fp=%" PRIu64
             " pooled_query_ci95=[%.9g,%.9g]\n",
             r->trials, r->false_positives, r->ci_low, r->ci_high);
    } else {
      printf("          fpr_state level=%u stored=%zu normalization_capacity=%zu "
             "logical=%zuB allocated=%zuB\n",
             r->observed_level, r->items, r->normalization_capacity,
             r->logical_bytes, r->allocated_bytes);
      /* Conditional on this constructed filter, this is query-sampling
       * uncertainty only; its seed identifies the construction trial. */
      printf("          trials=%zu fp=%" PRIu64 " query_ci95=[%.9g,%.9g]\n",
             r->trials, r->false_positives, r->ci_low, r->ci_high);
    }
  } else
    printf("          trials=%zu logical=%zuB allocated=%zuB\n", r->trials,
           r->logical_bytes, r->allocated_bytes);
}

/* Report a distribution, not the state of an elapsed-time-selected run.
 * Different seeds can reach different loads or dynamic levels, so only the
 * rate q50 is a timing statistic; all state is summarized independently. */
static void emit_repeated_summary(const options_t *o, result_t *runs,
                                  size_t run_count, size_t attempts,
                                  size_t excluded_trials) {
  assert(runs != NULL && run_count != 0u);
  const result_t identity = runs[0];
  const size_t middle = run_count / 2u;
  const bool is_merge = !strcmp(identity.workload, "merge");
  const char *front_skew =
      !strcmp(identity.workload, "concurrent") ? o->front_skew : "n/a";
  const char *query_set =
      identity.query_set != NULL
          ? identity.query_set
          : (!strcmp(identity.operation, "lookup") ||
                     !strcmp(identity.operation, "delete")
                 ? o->query_set
                 : "n/a");

  size_t logical_min = SIZE_MAX, logical_max = 0u;
  size_t allocated_min = SIZE_MAX, allocated_max = 0u;
  size_t growth_min = SIZE_MAX, growth_max = 0u;
  size_t front_buckets_min = SIZE_MAX, front_buckets_max = 0u;
  size_t stored_min = SIZE_MAX, stored_max = 0u;
  size_t owned_peak_min = SIZE_MAX, owned_peak_max = 0u;
  uint32_t level_min = UINT32_MAX, level_max = 0u;
  bool all_final_info = true;
  for (size_t i = 0u; i < run_count; ++i) {
    if (runs[i].logical_bytes < logical_min)
      logical_min = runs[i].logical_bytes;
    if (runs[i].logical_bytes > logical_max)
      logical_max = runs[i].logical_bytes;
    if (runs[i].allocated_bytes < allocated_min)
      allocated_min = runs[i].allocated_bytes;
    if (runs[i].allocated_bytes > allocated_max)
      allocated_max = runs[i].allocated_bytes;
    if (runs[i].growth_events < growth_min)
      growth_min = runs[i].growth_events;
    if (runs[i].growth_events > growth_max)
      growth_max = runs[i].growth_events;
    if (!runs[i].has_final_info) {
      all_final_info = false;
      continue;
    }
    if (runs[i].final_info.level < level_min)
      level_min = runs[i].final_info.level;
    if (runs[i].final_info.level > level_max)
      level_max = runs[i].final_info.level;
    if (runs[i].final_info.front_buckets < front_buckets_min)
      front_buckets_min = runs[i].final_info.front_buckets;
    if (runs[i].final_info.front_buckets > front_buckets_max)
      front_buckets_max = runs[i].final_info.front_buckets;
    if (runs[i].final_info.count < stored_min)
      stored_min = runs[i].final_info.count;
    if (runs[i].final_info.count > stored_max)
      stored_max = runs[i].final_info.count;
    if (runs[i].final_info.peak_allocated_bytes < owned_peak_min)
      owned_peak_min = runs[i].final_info.peak_allocated_bytes;
    if (runs[i].final_info.peak_allocated_bytes > owned_peak_max)
      owned_peak_max = runs[i].final_info.peak_allocated_bytes;
  }

  qsort(runs, run_count, sizeof(*runs), result_mops_compare);
  const double mops_q50 = result_mops(&runs[middle]);
  qsort(runs, run_count, sizeof(*runs), result_completed_compare);
  const uint64_t completed_min = runs[0].completed;
  const uint64_t completed_q50 = runs[middle].completed;
  const uint64_t completed_max = runs[run_count - 1u].completed;
  qsort(runs, run_count, sizeof(*runs), result_successes_compare);
  const uint64_t successes_min = runs[0].successes;
  const uint64_t successes_q50 = runs[middle].successes;
  const uint64_t successes_max = runs[run_count - 1u].successes;
  qsort(runs, run_count, sizeof(*runs), result_load_compare);
  const double load_min = runs[0].load;
  const double load_q50 = runs[middle].load;
  const double load_max = runs[run_count - 1u].load;

  if (o->output != NULL && !strcmp(o->output, "kv")) {
    printf("bcf_summary schema=1 variant=%s workload=%s operation=%s "
           "interface=%s trials=%zu censored=%zu master_seed=%" PRIu64
           " trial_offset=%zu attempt_mops_q50=%.17g "
           "completed_min=%" PRIu64 " completed_q50=%" PRIu64
           " completed_max=%" PRIu64 " successes_min=%" PRIu64
           " successes_q50=%" PRIu64 " successes_max=%" PRIu64
           " load_min=%.17g load_q50=%.17g load_max=%.17g "
           "logical_bytes_min=%zu logical_bytes_max=%zu "
           "allocated_bytes_min=%zu allocated_bytes_max=%zu\n",
           identity.variant, identity.workload, identity.operation,
           o->interface, run_count, excluded_trials, o->master_seed,
           o->trial_offset, mops_q50, completed_min, completed_q50,
           completed_max, successes_min, successes_q50, successes_max,
           load_min, load_q50, load_max, logical_min, logical_max,
           allocated_min, allocated_max);
    return;
  }

  char level_text[32];
  if (!strcmp(o->interface, "dynamic"))
    snprintf(level_text, sizeof(level_text), "auto<=%zu", o->max_expansions);
  else
    snprintf(level_text, sizeof(level_text), "%zu", o->expansion_level);
  emit_interface_context(o);
  printf("%-7s %-10s %-6s set=%-7s t=%-3u buckets=%-7zu level=%-8s "
         "skew=%-7s attempted=%-9s batch=%-2zu %9.3f attempt_Mops/s "
         "success=%-9s load=%s\n",
         identity.variant, identity.workload, identity.operation, query_set,
         identity.threads, identity.buckets, level_text, front_skew,
         "aggregate", identity.batch, mops_q50, "aggregate", "aggregate");
  if (is_merge)
    printf("          merge_mode=%s merge_status=BCF_OK\n",
           identity.merge_mode);
  printf("          statistic=median-rate trials=%zu master_seed=%" PRIu64
         "\n",
         run_count, o->master_seed);
  printf("          trial_state attempted=[%" PRIu64 ",%" PRIu64 ",%" PRIu64
         "] successes=[%" PRIu64 ",%" PRIu64 ",%" PRIu64
         "] load=[%.6f,%.6f,%.6f]\n",
         completed_min, completed_q50, completed_max, successes_min,
         successes_q50, successes_max, load_min, load_q50, load_max);
  printf("          trial_storage logical=[%zu,%zu]B allocated=[%zu,%zu]B\n",
         logical_min, logical_max, allocated_min, allocated_max);
  if (all_final_info)
    printf("          trial_final level=[%" PRIu32 ",%" PRIu32
           "] front_buckets=[%zu,%zu] stored=[%zu,%zu] owned_peak=[%zu,%zu]B\n",
           level_min, level_max, front_buckets_min, front_buckets_max,
           stored_min, stored_max, owned_peak_min, owned_peak_max);
  if (!strcmp(identity.workload, "growth"))
    printf("          trial_growth_events=[%zu,%zu]\n", growth_min, growth_max);
  if (is_merge)
    printf("          merge_trials=%zu merge_successes=%zu "
           "merge_full_failures=%zu failure_rate=%.4f\n",
           attempts, run_count, excluded_trials,
           ratio_size(excluded_trials, attempts));
  else if (excluded_trials != 0u)
    printf("          trial_status successful=%zu censored=%zu\n",
           run_count, excluded_trials);
}

#define RUN_REPEATED(call_)                                                     \
  do {                                                                          \
    if (!o->trial_seeded) {                                                     \
      result_t *runs = array_calloc(o->trials, sizeof(*runs));                  \
      if (runs == NULL)                                                         \
        exit(2);                                                                \
      result_t *const outer_capture = captured_result;                         \
      size_t successful = 0u;                                                   \
      for (size_t repeat_trial = 0u; repeat_trial < o->trials;                  \
           ++repeat_trial) {                                                    \
        options_t one = benchmark_trial_options(o, repeat_trial);              \
        captured_result = &runs[repeat_trial];                                  \
        call_;                                                                  \
        captured_result = outer_capture;                                        \
        runs[repeat_trial].trial = repeat_trial + 1u;                           \
        runs[repeat_trial].seed = one.seed;                                     \
        runs[repeat_trial].master_seed = o->master_seed;                       \
        runs[repeat_trial].trials = o->trials;                                  \
        runs[repeat_trial].statistic = "trial";                                 \
        if (outer_capture == NULL)                                              \
          emit(o, &runs[repeat_trial]);                                         \
        if (runs[repeat_trial].operation_error == BCF_OK)                       \
          runs[successful++] = runs[repeat_trial];                              \
      }                                                                         \
      if (outer_capture != NULL) {                                              \
        *outer_capture = runs[0];                                               \
      } else if (o->trials > 1u && successful != 0u) {                         \
        emit_repeated_summary(o, runs, successful, o->trials,                  \
                              o->trials - successful);                          \
      } else if (o->trials > 1u) {                                              \
        result_t summary = runs[0];                                             \
        summary.trial = 0u;                                                     \
        summary.trials = o->trials;                                             \
        summary.statistic = "summary";                                         \
        summary.censored_trials = o->trials;                                    \
        emit(o, &summary);                                                      \
      }                                                                         \
      free(runs);                                                               \
      return;                                                                   \
    }                                                                           \
  } while (0)
/* The low 63-bit domain reserves the high bit for exact-key-absent queries.
 * A mixed Feistel permutation keeps population keys unique without the
 * low-bit arithmetic progressions of the former affine schedule, which could
 * create pathological early placement failures during load calibration.
 * Reference pairing uses the same permutation through benchmark_domain_key(). */
static uint64_t benchmark_permuted_key(uint64_t seed, uint64_t index) {
  return bcf_reference_schedule_key(seed, index, UINT64_C(1) << 63);
}

static uint64_t benchmark_domain_key(uint64_t seed, uint64_t index,
                                     uint64_t domain) {
#if defined(__SIZEOF_INT128__) && __SIZEOF_INT128__ >= 16 &&                 \
    !defined(DRAUGR_BCF_TEST_FORCE_NO_UINT128)
  return bcf_reference_schedule_key(seed, index, domain);
#else
  /* The optional reference-pairing mode is rejected at option parsing on
   * targets without the extension; ordinary benchmark schedules remain fully
   * portable. */
  (void)index;
  return 0u;
#endif
}

static uint64_t *keys_at(size_t n, uint64_t seed, uint64_t first,
                         bool permutation) {
  uint64_t *a = array_malloc(n, sizeof(*a));
  if (!a)
    return NULL;
  if (permutation &&
      (first >= (UINT64_C(1) << 63) ||
       (uint64_t)n > (UINT64_C(1) << 63) - first)) {
    free(a);
    return NULL;
  }
  for (size_t i = 0; i < n; i++)
    a[i] = permutation ? benchmark_permuted_key(seed, first + (uint64_t)i)
                       : random64(&seed) & ~(UINT64_C(1) << 63);
  return a;
}

static uint64_t *keys(size_t n, uint64_t seed) {
  return keys_at(n, seed, 0u, false);
}

static uint64_t *population_keys(size_t n, const options_t *options) {
  const uint64_t seed = benchmark_stream_seed(
      options->seed, benchmark_seed_population, 0u);
  if (options->canonical_domain != 0u) {
    if (n > options->canonical_domain)
      return NULL;
    uint64_t *out = array_malloc(n, sizeof(*out));
    if (out == NULL) return NULL;
    for (size_t i = 0u; i < n; ++i)
      out[i] = benchmark_domain_key(seed, i, options->canonical_domain);
    return out;
  }
  return keys_at(n, seed, 0u, options->key_schedule != NULL &&
                                  !strcmp(options->key_schedule, "permutation"));
}

/* Keep mutation inputs out of timed loops.  This is deliberately a separate
 * stream from the initial population, so scalar and concurrent insertion can
 * consume exactly the same precomputed inputs. */
static uint64_t *insertion_schedule(size_t n, const options_t *options) {
  const size_t first = options->initial_state != NULL &&
                               !strcmp(options->initial_state, "empty")
                           ? 0u
                           : options->items;
  if (options->key_schedule != NULL &&
      !strcmp(options->key_schedule, "permutation")) {
    const uint64_t seed = benchmark_stream_seed(
        options->seed, benchmark_seed_population, 0u);
    if (options->canonical_domain != 0u) {
      if (n > options->canonical_domain ||
          first > options->canonical_domain - n)
        return NULL;
      uint64_t *out = array_malloc(n, sizeof(*out));
      if (out == NULL) return NULL;
      for (size_t i = 0u; i < n; ++i)
        out[i] = benchmark_domain_key(seed, first + i,
                                      options->canonical_domain);
      return out;
    }
    return keys_at(n, seed, (uint64_t)first, true);
  }
  return keys_at(n,
                 benchmark_stream_seed(options->seed,
                                       benchmark_seed_insert_schedule, 0u),
                 0u, false);
}

static uint64_t *fpr_query_schedule(size_t n, const options_t *options,
                                    uint64_t stream_index) {
  if (options->key_schedule != NULL &&
      !strcmp(options->key_schedule, "permutation")) {
    const uint64_t seed = benchmark_stream_seed(
        options->seed, benchmark_seed_population, 0u);
    if (stream_index > UINT64_MAX - (uint64_t)options->items)
      return NULL;
    if (options->canonical_domain == 0u)
      return keys_at(n, seed, (uint64_t)options->items + stream_index, true);
  }
  uint64_t state = benchmark_stream_seed(options->seed,
                                         benchmark_seed_fpr_query, 0u);
  uint64_t *queries = array_malloc(n, sizeof(*queries));
  if (queries == NULL) return NULL;
  for (size_t i = 0u; i < n; ++i) {
    if (options->canonical_domain != 0u) {
      /* These are independent absent application keys. Their canonical
       * fingerprints may collide with inserted keys: that is precisely what
       * the false-positive experiment must measure. */
      const uint64_t index =
          (stream_index + (uint64_t)i) % options->canonical_domain;
      queries[i] = benchmark_domain_key(
          state, index, options->canonical_domain);
    } else {
      queries[i] = random64(&state) | (UINT64_C(1) << 63);
    }
  }
  return queries;
}

/* Precompute the complete lookup stream outside the timed region.  Sampling
 * with replacement permits natural repeated keys without cycling a fixed
 * sequence once operations exceed the populated key count. */
static uint64_t *lookup_schedule(const uint64_t *population,
                                 size_t population_count, size_t operations,
                                 bool absent_queries, uint64_t seed,
                                 const options_t *options) {
  if (population == NULL || population_count == 0u || operations == 0u)
    return NULL;
  uint64_t *schedule = array_malloc(operations, sizeof(*schedule));
  if (schedule == NULL)
    return NULL;
  for (size_t i = 0u; i < operations; ++i) {
    if (absent_queries && options->canonical_domain != 0u) {
      schedule[i] = benchmark_domain_key(
          seed, (uint64_t)i % options->canonical_domain,
          options->canonical_domain);
    }
    else if (absent_queries && !strcmp(options->key_schedule, "permutation")) {
      if ((uint64_t)population_count > (UINT64_C(1) << 63) - 1u - i) {
        free(schedule);
        return NULL;
      }
      const uint64_t population_seed = benchmark_stream_seed(
          options->seed, benchmark_seed_population, 0u);
      schedule[i] = benchmark_permuted_key(
          population_seed, (uint64_t)population_count + (uint64_t)i);
    }
    else {
      uint64_t key = population[random64(&seed) % population_count];
      schedule[i] = absent_queries ? key | (UINT64_C(1) << 63) : key;
    }
  }
  return schedule;
}

/* Build a stable unsuccessful-delete stream before timing.  The high bit keeps
 * candidates outside the population's raw-key domain; lookup rejection then
 * establishes negative membership for the unchanged populated filter. */
static uint64_t *negative_delete_schedule(const variant_t *variant,
                                          void *filter, size_t operations,
                                          uint64_t seed) {
  enum { max_attempts_per_key = 1u << 20 };
  if (variant == NULL || filter == NULL || variant->lookup == NULL ||
      operations == 0u)
    return NULL;
  uint64_t *schedule = array_malloc(operations, sizeof(*schedule));
  if (schedule == NULL)
    return NULL;
  for (size_t i = 0u; i < operations; ++i) {
    bool found = false;
    for (unsigned attempt = 0u; attempt < max_attempts_per_key; ++attempt) {
      const uint64_t candidate = random64(&seed) | (UINT64_C(1) << 63);
      if (!variant->lookup(filter, candidate)) {
        schedule[i] = candidate;
        found = true;
        break;
      }
    }
    if (!found) {
      free(schedule);
      return NULL;
    }
  }
  return schedule;
}

static size_t fill(const variant_t *v, void *f, const uint64_t *a, size_t n) {
  size_t ok = 0;
  for (size_t i = 0; i < n; i++)
    ok += v->insert(f, a[i]) == BCF_OK;
  return ok;
}
static bool adaptive_variant(const variant_t *variant) {
  return !strcmp(variant->name, "bcf53x") || !strcmp(variant->name, "bcf36x") ||
         !strcmp(variant->name, "bcf52tx");
}

/* X profiles expose only their public replay merge.  Direct fixed-table
 * transforms do not apply to their variable-width record representation. */
static bool merge_mode_supported(const variant_t *variant,
                                 const char *merge_mode) {
  return !adaptive_variant(variant) || !strcmp(merge_mode, "public");
}

/* Validate the whole selected set before printing a heading or running any
 * trial.  In particular, --variant all must not yield fixed-only rows when an
 * X profile cannot execute the requested merge mode. */
static bool validate_selected_merge_modes(const options_t *options) {
  if (!selected(options->workload, "merge"))
    return true;
  for (size_t i = 0u; i < sizeof(variants) / sizeof(*variants); ++i) {
    const variant_t *variant = !strcmp(options->interface, "dynamic")
                                   ? &managed_variants[i]
                                   : &variants[i];
    if (selected(options->variant, variant->name) &&
        !merge_mode_supported(variant, options->merge_mode)) {
      fprintf(stderr,
              "%s supports only --merge-mode public; requested %s\n",
              variant->name, options->merge_mode);
      return false;
    }
  }
  return true;
}

/* A mixed X population partitions the requested item population across the
 * expanding table epochs, so older cohorts retain shorter X lengths while the
 * final cohort uses the current maximum X. */
static void *create_populated(const variant_t *v, const options_t *o,
                              const uint64_t *initial, size_t initial_count) {
  if (v->managed && !strcmp(o->dynamic_size, "history")) {
    /* Partition measured records across real public growth epochs. Temporary
     * records force each transition and are then deleted at the new level.
     * A collision can exchange indistinguishable stored predicates, but each
     * successful deletion removes exactly one temporary copy, so the final
     * logical multiset and requested population remain unchanged. */
    enum { history_attempts = 64 };
    const size_t final_scale = (size_t)1u << o->max_expansions;
    const char *last_stage = "create";
    size_t last_epoch = 0u;
    if (v->get_info == NULL || v->delete_one == NULL)
      return NULL;
    for (uint64_t attempt = 0u; attempt < history_attempts; ++attempt) {
      void *filter = v->create(o);
      size_t inserted = 0u, temporary_index = 0u;
      if (filter == NULL)
        return NULL;
      for (size_t epoch = 0u; epoch <= o->max_expansions; ++epoch) {
        last_epoch = epoch;
        /* Keep each pre-final measured cohort well below that generation's
         * practical placement limit. The extra factor of two leaves room for
         * the temporary growth-driving cohort and avoids selecting histories
         * that grow while the next measured cohort is being installed. */
        const size_t cumulative_scale = (size_t)1u << epoch;
        const size_t end =
            epoch == o->max_expansions
                ? initial_count
                : partition_start(initial_count, (unsigned)cumulative_scale,
                                  (unsigned)(final_scale * 2u));
        last_stage = "measured-cohort";
        if (fill(v, filter, initial + inserted, end - inserted) !=
            end - inserted)
          goto history_attempt_failure;
        inserted = end;
        bcf_info_t info;
        last_stage = "cohort-level";
        if (v->get_info(filter, &info) != BCF_OK || info.level != epoch)
          goto history_attempt_failure;
        if (epoch == o->max_expansions)
          break;
        uint64_t *temporary = NULL;
        size_t count = 0u, capacity = 0u;
        const uint64_t seed = benchmark_stream_seed(
            o->seed, benchmark_seed_population, attempt + 1u);
        while (info.level == epoch) {
          last_stage = "temporary-storage";
          if (count == capacity) {
            const size_t next = capacity == 0u ? 1024u : capacity * 2u;
            if (next < capacity || next > SIZE_MAX / sizeof(*temporary)) {
              free(temporary);
              goto history_attempt_failure;
            }
            uint64_t *grown = realloc(temporary, next * sizeof(*temporary));
            if (grown == NULL) {
              free(temporary);
              goto history_attempt_failure;
            }
            temporary = grown;
            capacity = next;
          }
          if (temporary_index > UINT64_MAX - initial_count) {
            free(temporary);
            goto history_attempt_failure;
          }
          const uint64_t index = (uint64_t)initial_count + temporary_index++;
          const uint64_t key =
              o->canonical_domain != 0u
                  ? benchmark_domain_key(seed, index, o->canonical_domain)
                  : benchmark_permuted_key(seed, index);
          last_stage = "temporary-insert";
          if (v->insert(filter, key) != BCF_OK) {
            free(temporary);
            goto history_attempt_failure;
          }
          temporary[count++] = key;
          last_stage = "temporary-level";
          if (v->get_info(filter, &info) != BCF_OK ||
              info.level > epoch + 1u) {
            free(temporary);
            goto history_attempt_failure;
          }
        }
        last_stage = "transition-level";
        if (info.level != epoch + 1u) {
          free(temporary);
          goto history_attempt_failure;
        }
        last_stage = "temporary-delete";
        for (size_t i = count; i != 0u; --i)
          if (v->delete_one(filter, temporary[i - 1u]) != BCF_OK) {
            free(temporary);
            goto history_attempt_failure;
          }
        free(temporary);
      }
      bcf_info_t info;
      last_stage = "final-validation";
      if (v->get_info(filter, &info) != BCF_OK ||
          info.level != o->max_expansions || info.count != initial_count ||
          !v->validate(filter))
        goto history_attempt_failure;
      return filter;
    history_attempt_failure:
      v->destroy(filter);
    }
    fprintf(stderr,
            "could not construct managed history for %s after %u attempts "
            "(epoch=%zu stage=%s)\n",
            v->name, history_attempts, last_epoch, last_stage);
    return NULL;
  }
  if (v->managed || !o->x_history || !adaptive_variant(v) || o->expansion_level == 0u) {
    void *filter = create_at_level(v, o);
    if (filter == NULL || fill(v, filter, initial, initial_count) != initial_count) {
      if (filter != NULL)
        v->destroy(filter);
      return NULL;
    }
    return filter;
  }

  void *filter = v->create(o);
  unsigned epochs = (unsigned)o->expansion_level + 1u;
  if (filter == NULL)
    return NULL;
  uint32_t final_scale = UINT32_C(1) << o->expansion_level;
  for (unsigned epoch = 0u; epoch < epochs; ++epoch) {
    uint32_t prior_scale = epoch == 0u ? 0u : UINT32_C(1) << (epoch - 1u);
    uint32_t current_scale = UINT32_C(1) << epoch;
    size_t begin = partition_start(initial_count, prior_scale, final_scale);
    size_t end = partition_start(initial_count, current_scale, final_scale);
    if (fill(v, filter, initial + begin, end - begin) != end - begin) {
      v->destroy(filter);
      return NULL;
    }
    if (epoch + 1u != epochs) {
      bcf_err_t error = BCF_OK;
      void *next = v->expand(filter, &error);
      v->destroy(filter);
      if (next == NULL || error != BCF_OK)
        return NULL;
      filter = next;
    }
  }
  return filter;
}

static bool initial_state_populated(const options_t *o) {
  assert(o != NULL);
  assert(o->initial_state != NULL);
  return !strcmp(o->initial_state, "populated");
}

static void require_insertion_initial_state(const options_t *o,
                                            bench_operation_t operation,
                                            const char *workload) {
  if (!initial_state_populated(o) && operation != BCF_BENCH_INSERT) {
    fprintf(stderr, "%s --initial-state empty supports insert only\n", workload);
    exit(2);
  }
}

static void capture_initial_state(const variant_t *v, void *filter,
                                  const options_t *o, result_t *result) {
  assert(v != NULL && filter != NULL && o != NULL && result != NULL);
  result->initial_state = o->initial_state;
  result->initial_stored = v->count(filter);
  result->initial_normalization_capacity = v->normalization_capacity(filter);
  result->initial_load =
      ratio_size(result->initial_stored, result->initial_normalization_capacity);
  if (v->x_bit_usage != NULL &&
      v->x_bit_usage(filter, &result->initial_x_used_bits,
                     &result->initial_x_available_bits) != BCF_OK)
    exit(2);
  if (v->retained_x_histogram != NULL) {
    if (v->retained_x_histogram(filter, result->initial_retained_x) != BCF_OK ||
        result->initial_retained_x[0] + result->initial_retained_x[1] +
                result->initial_retained_x[2] + result->initial_retained_x[3] !=
            result->initial_stored)
      exit(2);
    result->has_initial_retained_x = true;
  }
}

static void copy_initial_state(result_t *destination, const result_t *source) {
  assert(destination != NULL && source != NULL);
  destination->initial_state = source->initial_state;
  destination->initial_stored = source->initial_stored;
  destination->initial_normalization_capacity =
      source->initial_normalization_capacity;
  destination->initial_load = source->initial_load;
  memcpy(destination->initial_retained_x, source->initial_retained_x,
         sizeof(destination->initial_retained_x));
  destination->initial_x_used_bits = source->initial_x_used_bits;
  destination->initial_x_available_bits = source->initial_x_available_bits;
  destination->has_initial_retained_x = source->has_initial_retained_x;
}

static void scalar(const variant_t *v, const options_t *o,
                   bench_operation_t operation) {
  const char *op = bench_operation_name(operation);
  RUN_REPEATED(scalar(v, &one, operation));
  require_insertion_initial_state(o, operation, "throughput");
  const bool absent_queries = !strcmp(o->query_set, "absent");
  if (operation == BCF_BENCH_DELETE && !absent_queries &&
      o->operations > o->items) {
    fputs("delete throughput requires operations <= items\n", stderr);
    exit(2);
  }
  if (operation == BCF_BENCH_MIXED && o->items < 3u)
    exit(2);
  if (operation == BCF_BENCH_CHURN && (o->operations & 1u) != 0u) {
    fputs("scalar churn requires an even operation count\n", stderr);
    exit(2);
  }
  const bool populated = initial_state_populated(o);
  uint64_t *a = populated ? population_keys(o->items, o) : NULL;
  uint64_t *insert_keys = operation == BCF_BENCH_INSERT
                              ? insertion_schedule(o->operations, o)
                              : NULL;
  uint64_t *churn_keys = operation == BCF_BENCH_CHURN
                             ? insertion_schedule(o->operations / 2u, o)
                             : NULL;
  void *f = populated ? (a == NULL ? NULL : create_populated(v, o, a, o->items))
                      : create_at_level(v, o);
  if (f == NULL)
    exit(2);
  if (operation == BCF_BENCH_INSERT && insert_keys == NULL)
    exit(2);
  if (operation == BCF_BENCH_CHURN && churn_keys == NULL)
    exit(2);
  uint64_t *schedule = operation == BCF_BENCH_LOOKUP
                           ? lookup_schedule(a, o->items, o->operations,
                                             absent_queries,
                                             benchmark_stream_seed(
                                                 o->seed,
                                                 benchmark_seed_lookup_schedule,
                                                 0u),
                                             o)
                           : NULL;
  if (operation == BCF_BENCH_LOOKUP && schedule == NULL)
    exit(2);
  uint64_t *delete_schedule = NULL;
  if (operation == BCF_BENCH_DELETE && absent_queries) {
    delete_schedule = negative_delete_schedule(
        v, f, o->operations,
        benchmark_stream_seed(o->seed, benchmark_seed_negative_delete_schedule,
                              0u));
    if (delete_schedule == NULL) {
      fputs("could not prepare a verified negative delete schedule\n", stderr);
      exit(2);
    }
  }
  result_t initial = {0};
  capture_initial_state(v, f, o, &initial);
  const uint64_t population_digest = key_digest(a, populated ? o->items : 0u);
  uint64_t ok = 0, completed = 0;
  bcf_err_t operation_error = BCF_OK;
  size_t successful_deletes = 0u, successful_inserts = 0u;
  uint64_t mixed_state =
      benchmark_stream_seed(o->seed, benchmark_seed_mutation, 0u);
  size_t vacant[3] = {0, 0, 0};
  bcf_benchmark_pmu_t pmu;
  bcf_benchmark_pmu_result_t pmu_result;
  pmu_start(o, &pmu);
  double start = now();
  /* The pinned reference selects a profile template before entering its
   * timed loop. Do the same here so a runtime variant-adapter call is not
   * charged to every scalar query. The selected callback still performs one
   * ordinary point lookup per key; it is not a batch API. */
  if (operation == BCF_BENCH_LOOKUP && v->scalar_query != NULL) {
    completed = o->operations;
    ok = v->scalar_query(f, schedule, o->operations);
  } else if (operation == BCF_BENCH_INSERT && v->scalar_insert != NULL) {
    const scalar_mutation_result_t mutation =
        v->scalar_insert(f, insert_keys, o->operations);
    completed = mutation.completed;
    ok = mutation.successes;
    operation_error = mutation.error;
  } else if (operation == BCF_BENCH_DELETE && v->scalar_delete != NULL) {
    const uint64_t *keys = absent_queries ? delete_schedule : a;
    const scalar_mutation_result_t mutation =
        v->scalar_delete(f, keys, o->operations, absent_queries);
    completed = mutation.completed;
    ok = mutation.successes;
    operation_error = mutation.error;
  } else for (size_t i = 0; i < o->operations; i++) {
    if (operation == BCF_BENCH_INSERT) {
      if (!benchmark_record_mutation_attempt(
              operation, false, v->insert(f, insert_keys[i]), &completed,
              &ok, &operation_error))
        break;
    } else if (operation == BCF_BENCH_LOOKUP) {
      ++completed;
      ok += v->lookup(f, schedule[i]);
    } else if (operation == BCF_BENCH_DELETE) {
      const uint64_t key = absent_queries ? delete_schedule[i] : a[i];
      if (!benchmark_record_mutation_attempt(
              operation, absent_queries, v->delete_one(f, key), &completed,
              &ok, &operation_error))
        break;
    } else if (operation == BCF_BENCH_MIXED) {
      size_t phase = i % 10u;
      if (phase < 3u) {
        size_t pos = ((i / 10u) * 3u + phase) % o->items;
        vacant[phase] = pos;
        ++completed;
        bcf_err_t status = v->delete_one(f, a[pos]);
        if (status != BCF_OK) {
          operation_error = status;
          break;
        }
        ++ok;
        ++successful_deletes;
      } else if (phase < 7u) {
        ++completed;
        ok += v->lookup(f, a[random64(&mixed_state) % o->items]);
      } else {
        size_t pos = vacant[phase - 7u];
        uint64_t replacement = random64(&mixed_state) & ~(UINT64_C(1) << 63);
        ++completed;
        bcf_err_t status = v->insert(f, replacement);
        if (status != BCF_OK) {
          operation_error = status;
          break;
        }
        a[pos] = replacement;
        ++ok;
        ++successful_inserts;
      }
    } else {
      const size_t pair = i / 2u;
      const size_t pos = pair % o->items;
      if ((i & 1u) == 0u) {
        ++completed;
        bcf_err_t status = v->delete_one(f, a[pos]);
        if (status != BCF_OK) {
          operation_error = status;
          break;
        }
        ++ok;
        ++successful_deletes;
      } else {
        ++completed;
        bcf_err_t status = v->insert(f, churn_keys[pair]);
        if (status != BCF_OK) {
          operation_error = status;
          break;
        }
        a[pos] = churn_keys[pair];
        ++ok;
        ++successful_inserts;
      }
    }
  }
  const double elapsed = now() - start;
  pmu_stop(&pmu, &pmu_result);
  if (operation == BCF_BENCH_DELETE && absent_queries &&
      (operation_error != BCF_OK || completed != o->operations || ok != 0u ||
       !v->validate(f) || v->count(f) != o->items)) {
    fputs("verified negative deletion changed the populated filter\n", stderr);
    exit(2);
  }
  result_t r = {.variant = v->name,
                .workload = "throughput",
                .operation = op,
                .threads = 1u,
                .buckets = o->buckets,
                .items = o->items,
                .operations = o->operations,
                .batch = 1u,
                .seconds = elapsed,
                .completed = completed,
                .successes = ok,
                .operation_error = operation_error,
                .initial_state = initial.initial_state,
                .initial_stored = initial.initial_stored,
                .initial_normalization_capacity =
                    initial.initial_normalization_capacity,
                .initial_load = initial.initial_load,
                .population_digest = population_digest,
                .pmu = pmu_result};
  copy_initial_state(&r, &initial);
  if (operation == BCF_BENCH_INSERT)
    r.operation_digest = key_digest(insert_keys, o->operations);
  else if (operation == BCF_BENCH_LOOKUP)
    r.operation_digest = key_digest(schedule, o->operations);
  else if (operation == BCF_BENCH_DELETE)
    r.operation_digest = key_digest(absent_queries ? delete_schedule : a,
                                    o->operations);
  else if (operation == BCF_BENCH_CHURN)
    r.operation_digest = key_digest(churn_keys, o->operations / 2u);
  size_t normalization_capacity = v->normalization_capacity(f);
  r.normalization_capacity = normalization_capacity;
  r.load = ratio_size(v->count(f), normalization_capacity);
  r.logical_bytes = v->logical_bytes(f);
  r.allocated_bytes = v->allocated_bytes(f);
  if (operation == BCF_BENCH_MIXED || operation == BCF_BENCH_CHURN) {
    if (!v->validate(f))
      exit(2);
    if (operation_error == BCF_OK) {
      size_t expected_count;
      if (!expected_mutation_count(o->items, successful_deletes,
                                   successful_inserts, &expected_count) ||
          v->count(f) != expected_count)
        exit(2);
    }
  }
  if (operation == BCF_BENCH_LOOKUP && o->operations != 0u) {
    uint64_t front_probes = 0, back_queries = 0, distinct_back = 0;
    for (size_t i = 0; i < o->operations; i++) {
      bcf_lookup_trace_t trace = v->trace_lookup(f, schedule[i]);
      if (trace.found != v->lookup(f, schedule[i]))
        abort();
      front_probes += trace.front_bucket_probes;
      back_queries += trace.backyard_queries;
      distinct_back += trace.distinct_backyard_buckets;
    }
    r.front_probes_per_op = ratio_u64(front_probes, o->operations);
    r.back_queries_per_op = ratio_u64(back_queries, o->operations);
    r.distinct_back_buckets_per_op = ratio_u64(distinct_back, o->operations);
  }
  capture_final_info(v, f, &r);
  emit(o, &r);
  v->destroy(f);
  free(insert_keys);
  free(churn_keys);
  free(delete_schedule);
  free(schedule);
  free(a);
}
static void batch(const variant_t *v, const options_t *o,
                  bench_operation_t operation) {
  const char *op = bench_operation_name(operation);
  RUN_REPEATED(batch(v, &one, operation));
  require_insertion_initial_state(o, operation, "batch");
  const bool absent_queries = !strcmp(o->query_set, "absent");
  if (operation == BCF_BENCH_DELETE && absent_queries) {
    fputs("batch delete with query-set absent is unsupported: batch mutation "
          "stops at its first unsuccessful input\n",
          stderr);
    exit(2);
  }
  if (operation == BCF_BENCH_DELETE && !absent_queries &&
      o->operations > o->items) {
    fputs("batch delete requires operations <= items\n", stderr);
    exit(2);
  }
  const bool populated = initial_state_populated(o);
  uint64_t *a = populated ? population_keys(o->items, o) : NULL;
  uint64_t *insert_keys = operation == BCF_BENCH_INSERT
                              ? insertion_schedule(o->operations, o)
                              : NULL;
  void *f = populated ? (a == NULL ? NULL : create_populated(v, o, a, o->items))
                      : create_at_level(v, o);
  if (f == NULL)
    exit(2);
  if (operation == BCF_BENCH_INSERT && insert_keys == NULL)
    exit(2);
  uint64_t *schedule = operation == BCF_BENCH_LOOKUP
                           ? lookup_schedule(a, o->items, o->operations,
                                             absent_queries,
                                             benchmark_stream_seed(
                                                 o->seed,
                                                 benchmark_seed_lookup_schedule,
                                                 0u),
                                             o)
                           : NULL;
  if (operation == BCF_BENCH_LOOKUP && schedule == NULL)
    exit(2);
  result_t initial = {0};
  capture_initial_state(v, f, o, &initial);
  uint64_t ok = 0;
  size_t done = 0;
  bcf_err_t operation_error = BCF_OK;
  bcf_benchmark_pmu_t pmu;
  bcf_benchmark_pmu_result_t pmu_result;
  pmu_start(o, &pmu);
  double start = now();
  while (done < o->operations) {
    size_t n = o->batch;
    if (n > o->operations - done)
      n = o->operations - done;
    const uint64_t *p;
    if (operation == BCF_BENCH_INSERT)
      p = insert_keys + done;
    else if (operation == BCF_BENCH_DELETE)
      p = a + done;
    else
      p = schedule + done;
    if (operation == BCF_BENCH_LOOKUP) {
      ok += (unsigned)__builtin_popcountll(v->batch_query(f, p, n));
      done += n;
    } else {
      bcf_batch_result_t result = operation == BCF_BENCH_INSERT
          ? v->batch_insert(f, p, n) : v->batch_delete(f, p, n);
      ok += result.completed;
      /* A failed item was attempted; its suffix was not. Resume the next
       * batch at that suffix rather than crediting unexecuted operations. */
      done += result.completed + (result.error != BCF_OK);
      if (result.error != BCF_OK &&
          !benchmark_expected_mutation_rejection(operation, absent_queries,
                                                 result.error)) {
        operation_error = result.error;
        break;
      }
    }
  }
  const double elapsed = now() - start;
  pmu_stop(&pmu, &pmu_result);
  result_t r = {.variant = v->name,
                .workload = "batch",
                .operation = op,
                .threads = 1u,
                .buckets = o->buckets,
                .items = o->items,
                .operations = o->operations,
                .batch = o->batch,
                .seconds = elapsed,
                .completed = done,
                .successes = ok,
                .operation_error = operation_error,
                .initial_state = initial.initial_state,
                .initial_stored = initial.initial_stored,
                .initial_normalization_capacity =
                    initial.initial_normalization_capacity,
                .initial_load = initial.initial_load,
                .pmu = pmu_result};
  copy_initial_state(&r, &initial);
  r.population_digest = key_digest(a, populated ? o->items : 0u);
  if (operation == BCF_BENCH_INSERT)
    r.operation_digest = key_digest(insert_keys, o->operations);
  else if (operation == BCF_BENCH_LOOKUP)
    r.operation_digest = key_digest(schedule, o->operations);
  else if (operation == BCF_BENCH_DELETE)
    r.operation_digest = key_digest(a, o->operations);
  size_t normalization_capacity = v->normalization_capacity(f);
  r.normalization_capacity = normalization_capacity;
  r.load = ratio_size(v->count(f), normalization_capacity);
  r.logical_bytes = v->logical_bytes(f);
  r.allocated_bytes = v->allocated_bytes(f);
  capture_final_info(v, f, &r);
  emit(o, &r);
  v->destroy(f);
  free(insert_keys);
  free(schedule);
  free(a);
}
static void load(const variant_t *v, const options_t *o) {
  RUN_REPEATED(load(v, &one));
  void *f = create_at_level(v, o);
  uint64_t state = benchmark_stream_seed(o->seed, benchmark_seed_load, 0u);
  const bool permutation = o->key_schedule != NULL &&
                           !strcmp(o->key_schedule, "permutation");
  const uint64_t population_seed = benchmark_stream_seed(
      o->seed, benchmark_seed_population, 0u);
  uint64_t attempts = 0;
  bcf_err_t operation_error = BCF_OK;
  if (!f)
    exit(2);
  bcf_benchmark_pmu_t pmu;
  bcf_benchmark_pmu_result_t pmu_result;
  pmu_start(o, &pmu);
  double start = now();
  while (attempts < o->operations) {
    const uint64_t index = attempts++;
    /* Discovery must use the same ordered keys as empty-state insertion and
     * certification. Generate them on demand: the attempt cap can be huge,
     * but placement normally fails long before it is reached. */
    const uint64_t key = permutation
        ? (o->canonical_domain != 0u
               ? benchmark_domain_key(population_seed, index,
                                      o->canonical_domain)
               : benchmark_permuted_key(population_seed, index))
        : random64(&state);
    bcf_err_t status = v->insert(f, key);
    if (status == BCF_OK)
      continue;
    if (status != BCF_ERR_FULL)
      operation_error = status;
    /* FULL is the load workload's expected terminal observation. Every other
     * error censors the trial through operation_error. */
    break;
  }
  const double elapsed = now() - start;
  pmu_stop(&pmu, &pmu_result);
  size_t stored = v->count(f);
  size_t normalization_capacity = v->normalization_capacity(f);
  result_t r = {.variant = v->name,
                .workload = "load",
                .operation = "insert",
                .threads = 1u,
                .buckets = o->buckets,
                .items = o->items,
                .operations = o->operations,
                .batch = 1u,
                .seconds = elapsed,
                .load = ratio_size(stored, normalization_capacity),
                .completed = attempts,
                .successes = stored,
                .operation_error = operation_error,
                .normalization_capacity = normalization_capacity,
                .logical_bytes = v->logical_bytes(f),
                .allocated_bytes = v->allocated_bytes(f),
                .pmu = pmu_result};
  capture_final_info(v, f, &r);
  emit(o, &r);
  v->destroy(f);
}

static volatile uint64_t count_cache_sink;

/* Choose a bounded unrelated working set for count-cache eviction. This is a
 * protocol, not a claim that every cache hierarchy is completely cold. */
static size_t count_eviction_workspace_bytes(size_t table_bytes) {
  size_t bytes = table_bytes;
  const size_t minimum = 8u * 1024u * 1024u;
  const size_t maximum = 64u * 1024u * 1024u;
  if (bytes < minimum)
    bytes = minimum;
  if (bytes > maximum)
    bytes = maximum;
  return bytes;
}

/* Every cache-line store and load is volatile, so optimized builds retain
 * this eviction sweep before the separately timed count operation. */
static void evict_count_cache(volatile uint8_t *scratch, size_t bytes) {
  assert(scratch != NULL);
  uint64_t sum = 0u;
  for (size_t offset = 0u; offset < bytes; offset += 64u) {
    scratch[offset] = (uint8_t)offset;
    sum += scratch[offset];
  }
  count_cache_sink ^= sum;
}

static void count_mode(const variant_t *v, const options_t *o, bool evicted) {
  RUN_REPEATED(count_mode(v, &one, evicted));
  uint64_t *initial = population_keys(o->items, o);
  void *filter =
      initial == NULL ? NULL : create_populated(v, o, initial, o->items);
  if (filter == NULL)
    exit(2);
  const size_t workspace_bytes =
      evicted ? count_eviction_workspace_bytes(v->logical_bytes(filter)) : 0u;
  uint8_t *workspace =
      evicted ? array_malloc(workspace_bytes, sizeof(*workspace)) : NULL;
  if (evicted && workspace == NULL)
    exit(2);
  size_t expected = v->count(filter);
  size_t observed = 0u;
  double seconds = 0.0;
  for (size_t i = 0u; i < o->operations; ++i) {
    if (evicted)
      evict_count_cache(workspace, workspace_bytes);
    double start = now();
    observed = v->count(filter);
    seconds += now() - start;
    if (observed != expected)
      abort();
  }
  result_t result = {.variant = v->name,
                     .workload = "count",
                     .operation = evicted ? "evicted" : "hot",
                     .threads = 1u,
                     .buckets = o->buckets,
                     .items = o->items,
                     .operations = o->operations,
                     .batch = 1u,
                     .seconds = seconds,
                     .load = ratio_size(observed,
                                        v->normalization_capacity(filter)),
                     .completed = o->operations,
                     .successes = observed,
                     .logical_bytes = v->logical_bytes(filter),
                     .allocated_bytes = v->allocated_bytes(filter)};
  emit(o, &result);
  free(workspace);
  free(initial);
  v->destroy(filter);
}

static void count_workload(const variant_t *v, const options_t *o) {
  count_mode(v, o, false);
  count_mode(v, o, true);
}

static void wilson95(uint64_t hits, uint64_t samples, double *low,
                     double *high) {
  if (samples == 0) {
    *low = *high = 0;
    return;
  }
  const double z = 1.959963984540054;
  const double n = (double)samples;
  const double p = (double)hits / n;
  const double z2 = z * z;
  const double denom = 1.0 + z2 / n;
  const double center = (p + z2 / (2.0 * n)) / denom;
  const double half = z * sqrt((p * (1.0 - p) + z2 / (4.0 * n)) / n) / denom;
  *low = center > half ? center - half : 0;
  *high = center + half < 1.0 ? center + half : 1.0;
}

static result_t fpr_trial_result(const variant_t *variant,
                                 const options_t *options, void *filter,
                                 uint64_t seed, size_t trial, bool has_epoch,
                                 size_t epoch, uint64_t false_positives,
                                 uint64_t samples, double seconds) {
  double low, high;
  wilson95(false_positives, samples, &low, &high);
  const size_t stored = variant->count(filter);
  result_t result = {.variant = variant->name,
                     .workload = "fpr",
                     .operation = "lookup",
                     .query_set = "absent",
                     .threads = 1u,
                     .buckets = options->buckets,
                     .items = stored,
                     .operations = (size_t)samples,
                     .batch = 1u,
                     .seconds = seconds,
                     .load = ratio_size(
                         stored, variant->normalization_capacity(filter)),
                     .completed = samples,
                     .successes = false_positives,
                     .trials = 1u,
                     .false_positives = false_positives,
                     .ci_low = low,
                     .ci_high = high,
                     .logical_bytes = variant->logical_bytes(filter),
                     .allocated_bytes = variant->allocated_bytes(filter),
                     .normalization_capacity =
                         variant->normalization_capacity(filter),
                     .trial = trial + 1u,
                     .seed = seed,
                     .statistic = "trial",
                     .observed_level = (uint32_t)options->expansion_level,
                     .has_epoch = has_epoch,
                     .epoch = epoch};
  capture_final_info(variant, filter, &result);
  if (result.has_final_info)
    result.observed_level = result.final_info.level;
  if (variant->retained_x_histogram != NULL) {
    if (variant->retained_x_histogram(filter, result.retained_x) != BCF_OK ||
        result.retained_x[0] + result.retained_x[1] +
                result.retained_x[2] + result.retained_x[3] !=
            stored)
      exit(2);
    result.has_retained_x = true;
  }
  return result;
}

static fpr_state_range_t fpr_state_range_init(const result_t *result) {
  fpr_state_range_t state = {
      .level_min = result->observed_level,
      .level_max = result->observed_level,
      .stored_min = result->items,
      .stored_max = result->items,
      .capacity_min = result->normalization_capacity,
      .capacity_max = result->normalization_capacity,
      .logical_min = result->logical_bytes,
      .logical_max = result->logical_bytes,
      .allocated_min = result->allocated_bytes,
      .allocated_max = result->allocated_bytes,
      .load_min = result->load,
      .load_max = result->load,
      .has_retained_x = result->has_retained_x};
  if (state.has_retained_x)
    for (size_t retained = 0u; retained < 4u; ++retained)
      state.retained_x_min[retained] = state.retained_x_max[retained] =
          result->retained_x[retained];
  return state;
}

static void fpr_state_range_add(fpr_state_range_t *state,
                                const result_t *result) {
  if (result->observed_level < state->level_min)
    state->level_min = result->observed_level;
  if (result->observed_level > state->level_max)
    state->level_max = result->observed_level;
  if (result->items < state->stored_min)
    state->stored_min = result->items;
  if (result->items > state->stored_max)
    state->stored_max = result->items;
  if (result->normalization_capacity < state->capacity_min)
    state->capacity_min = result->normalization_capacity;
  if (result->normalization_capacity > state->capacity_max)
    state->capacity_max = result->normalization_capacity;
  if (result->logical_bytes < state->logical_min)
    state->logical_min = result->logical_bytes;
  if (result->logical_bytes > state->logical_max)
    state->logical_max = result->logical_bytes;
  if (result->allocated_bytes < state->allocated_min)
    state->allocated_min = result->allocated_bytes;
  if (result->allocated_bytes > state->allocated_max)
    state->allocated_max = result->allocated_bytes;
  if (result->load < state->load_min)
    state->load_min = result->load;
  if (result->load > state->load_max)
    state->load_max = result->load;
  if (!result->has_retained_x)
    return;
  if (!state->has_retained_x) {
    state->has_retained_x = true;
    for (size_t retained = 0u; retained < 4u; ++retained)
      state->retained_x_min[retained] = state->retained_x_max[retained] =
          result->retained_x[retained];
    return;
  }
  for (size_t retained = 0u; retained < 4u; ++retained) {
    if (result->retained_x[retained] < state->retained_x_min[retained])
      state->retained_x_min[retained] = result->retained_x[retained];
    if (result->retained_x[retained] > state->retained_x_max[retained])
      state->retained_x_max[retained] = result->retained_x[retained];
  }
}

static bool fpr_controlled_footprint(const options_t *options) {
  return !strcmp(options->interface, "static") ||
         !strcmp(options->dynamic_size, "max");
}

static bool fpr_same_geometry(const result_t *left, const result_t *right) {
  if (left->observed_level != right->observed_level ||
      left->normalization_capacity != right->normalization_capacity ||
      left->logical_bytes != right->logical_bytes ||
      left->allocated_bytes != right->allocated_bytes ||
      left->has_final_info != right->has_final_info)
    return false;
  return !left->has_final_info ||
         left->final_info.front_buckets == right->final_info.front_buckets;
}

static void fpr_validate_controlled_footprint(const options_t *options,
                                              const result_t *runs,
                                              size_t count) {
  if (!fpr_controlled_footprint(options) || count == 0u)
    return;
  for (size_t trial = 1u; trial < count; ++trial)
    if (!fpr_same_geometry(&runs[0], &runs[trial])) {
      fputs("controlled FPR trials reached different footprints\n", stderr);
      exit(2);
    }
}

static result_t fpr_pooled_result(const result_t *runs, size_t count,
                                  bool has_epoch, size_t epoch) {
  /* The pooled FPR and Wilson interval describe the aggregate query rate, not
   * construction-seed variation or one representative footprint. Seed-tagged
   * trial rows and this result's state range retain those boundaries when
   * automatic growth selected different generations. */
  assert(runs != NULL && count != 0u);
  uint64_t false_positives = 0u, samples = 0u;
  size_t inserted = 0u;
  double seconds = 0.0;
  fpr_state_range_t state = fpr_state_range_init(&runs[0]);
  for (size_t trial = 0u; trial < count; ++trial) {
    if (runs[trial].false_positives > UINT64_MAX - false_positives ||
        runs[trial].completed > UINT64_MAX - samples ||
        runs[trial].items > SIZE_MAX - inserted)
      exit(2);
    false_positives += runs[trial].false_positives;
    samples += runs[trial].completed;
    inserted += runs[trial].items;
    seconds += runs[trial].seconds;
    if (trial != 0u)
      fpr_state_range_add(&state, &runs[trial]);
  }
  double low, high;
  wilson95(false_positives, samples, &low, &high);
  return (result_t){.variant = runs[0].variant,
                    .workload = "fpr",
                    .operation = "lookup",
                    .query_set = "absent",
                    .threads = 1u,
                    .buckets = runs[0].buckets,
                    .items = inserted / count,
                    .operations = runs[0].operations,
                    .batch = 1u,
                    .seconds = seconds,
                    .completed = samples,
                    .successes = false_positives,
                    .trials = count,
                    .false_positives = false_positives,
                    .ci_low = low,
                    .ci_high = high,
                    .statistic = "pooled",
                    .has_epoch = has_epoch,
                    .epoch = epoch,
                    .fpr_pooled = true,
                    .has_fpr_state_range = true,
                    .fpr_state_range = state};
}

static void fpr_mixed_history(const variant_t *v, const options_t *o) {
  const size_t epochs = o->expansion_level + 1u;
  if (epochs > 4u || o->trials > SIZE_MAX / epochs)
    exit(2);
  result_t *runs = array_calloc(epochs * o->trials, sizeof(*runs));
  if (runs == NULL)
    exit(2);
  for (size_t trial = 0u; trial < o->trials; ++trial) {
    const options_t one = benchmark_trial_options(o, trial);
    const uint64_t seed = one.seed;
    uint64_t *initial = keys(
        o->items,
        benchmark_stream_seed(seed, benchmark_seed_population, 0u));
    void *filter = initial == NULL ? NULL : v->create(&one);
    if (filter == NULL)
      exit(2);
    const size_t final_scale = (size_t)1u << o->expansion_level;
    for (size_t epoch = 0u; epoch < epochs; ++epoch) {
      size_t prior_scale = epoch == 0u ? 0u : (size_t)1u << (epoch - 1u);
      size_t current_scale = (size_t)1u << epoch;
      size_t begin = partition_start(o->items, (unsigned)prior_scale,
                                    (unsigned)final_scale);
      size_t end = partition_start(o->items, (unsigned)current_scale,
                                  (unsigned)final_scale);
      if (fill(v, filter, initial + begin, end - begin) != end - begin)
        exit(2);
      uint64_t *queries = fpr_query_schedule(o->operations, &one,
                                             (uint64_t)epoch * o->operations);
      if (queries == NULL)
        exit(2);
      double start = now();
      uint64_t false_positives = 0u;
      for (size_t i = 0u; i < o->operations; ++i)
        false_positives += v->lookup(filter, queries[i]);
      options_t at_epoch = one;
      at_epoch.expansion_level = epoch;
      runs[epoch * o->trials + trial] = fpr_trial_result(
          v, &at_epoch, filter, seed, trial, true, epoch, false_positives,
          (uint64_t)o->operations, now() - start);
      emit(&at_epoch, &runs[epoch * o->trials + trial]);
      free(queries);
      if (epoch + 1u != epochs) {
        bcf_err_t error = BCF_ERR_INVALID_PARAM;
        void *next = v->expand(filter, &error);
        v->destroy(filter);
        if (next == NULL || error != BCF_OK)
          exit(2);
        filter = next;
      }
    }
    v->destroy(filter);
    free(initial);
  }
  for (size_t epoch = 0u; epoch < epochs; ++epoch) {
    options_t at_epoch = *o;
    at_epoch.expansion_level = epoch;
    result_t *epoch_runs = runs + epoch * o->trials;
    fpr_validate_controlled_footprint(&at_epoch, epoch_runs, o->trials);
    result_t pooled = fpr_pooled_result(epoch_runs, o->trials, true, epoch);
    emit(&at_epoch, &pooled);
  }
  free(runs);
}

static void fpr(const variant_t *v, const options_t *o) {
  if (!v->managed && o->x_history && adaptive_variant(v) && o->expansion_level != 0u) {
    fpr_mixed_history(v, o);
    return;
  }
  result_t *runs = array_calloc(o->trials, sizeof(*runs));
  if (runs == NULL)
    exit(2);
  for (size_t trial = 0; trial < o->trials; ++trial) {
    const options_t one = benchmark_trial_options(o, trial);
    const uint64_t seed = one.seed;
    uint64_t *initial = population_keys(o->items, &one);
    void *f =
        initial == NULL ? NULL : create_populated(v, &one, initial, o->items);
    if (f == NULL)
      exit(2);
    uint64_t *queries = fpr_query_schedule(o->operations, &one, 0u);
    if (queries == NULL)
      exit(2);
    bcf_benchmark_pmu_t pmu;
    bcf_benchmark_pmu_result_t pmu_result;
    pmu_start(&one, &pmu);
    double start = now();
    uint64_t false_positives = 0u;
    for (size_t i = 0; i < o->operations; i++)
      false_positives += v->lookup(f, queries[i]);
    const double elapsed = now() - start;
    pmu_stop(&pmu, &pmu_result);
    runs[trial] = fpr_trial_result(v, &one, f, seed, trial, false, 0u,
                                   false_positives, (uint64_t)o->operations,
                                   elapsed);
    runs[trial].population_digest = key_digest(initial, o->items);
    runs[trial].operation_digest = key_digest(queries, o->operations);
    runs[trial].pmu = pmu_result;
    emit(o, &runs[trial]);
    v->destroy(f);
    free(queries);
    free(initial);
  }
  fpr_validate_controlled_footprint(o, runs, o->trials);
  result_t pooled = fpr_pooled_result(runs, o->trials, false, 0u);
  emit(o, &pooled);
  free(runs);
}

static int compare_double(const void *a, const void *b) {
  double x = *(const double *)a, y = *(const double *)b;
  return (x > y) - (x < y);
}

static void failure(const variant_t *v, const options_t *o) {
  double *loads = array_malloc(o->trials, sizeof(*loads));
  if (!loads)
    exit(2);
  uint64_t total = 0;
  size_t failures = 0u, censored = 0u;
  size_t logical = 0, allocated = 0;
  double start = now();
  for (size_t trial = 0; trial < o->trials; trial++) {
    const options_t one = benchmark_trial_options(o, trial);
    void *f = create_at_level(v, &one);
    if (!f)
      exit(2);
    uint64_t state =
        benchmark_stream_seed(one.seed, benchmark_seed_failure, 0u);
    size_t attempts = 0;
    bcf_err_t status = BCF_OK;
    while (attempts < o->operations) {
      attempts++;
      status = v->insert(f, random64(&state));
      if (status != BCF_OK)
        break;
    }
    size_t stored = v->count(f);
    size_t normalization_capacity = v->normalization_capacity(f);
    if (status == BCF_ERR_FULL) {
      loads[failures++] = ratio_size(stored, normalization_capacity);
    } else if (status == BCF_OK) {
      censored++;
    } else {
      fprintf(stderr, "failure workload trial %zu stopped with %s\n", trial + 1u,
              bcf_error_name(status));
      v->destroy(f);
      free(loads);
      exit(2);
    }
    total += stored;
    if (trial == 0) {
      logical = v->logical_bytes(f);
      allocated = v->allocated_bytes(f);
    }
    v->destroy(f);
  }
  double elapsed = now() - start;
  const bool quantiles_valid = failures == o->trials;
  size_t i01 = 0u, i10 = 0u, i50 = 0u;
  if (quantiles_valid) {
    qsort(loads, failures, sizeof(*loads), compare_double);
    i01 = (failures - 1u) / 100u;
    i10 = (failures - 1u) / 10u;
    i50 = (failures - 1u) / 2u;
  }
  result_t r = {.variant = v->name,
                .workload = "failure",
                .operation = "insert",
                .threads = 1,
                .buckets = o->buckets,
                .operations = o->operations,
                .batch = 1,
                .seconds = elapsed,
                .load = quantiles_valid ? loads[i50] : 0.0,
                .completed = total,
                .successes = total,
                .trials = o->trials,
                .q01 = quantiles_valid ? loads[i01] : 0.0,
                .q10 = quantiles_valid ? loads[i10] : 0.0,
                .q50 = quantiles_valid ? loads[i50] : 0.0,
                .logical_bytes = logical,
                .allocated_bytes = allocated,
                .failure_trials = failures,
                .censored_trials = censored,
                .failure_quantiles_valid = quantiles_valid};
  emit(o, &r);
  free(loads);
}

static void aging(const variant_t *v, const options_t *o) {
  RUN_REPEATED(aging(v, &one));
  uint64_t *live = population_keys(o->items, o);
  void *f = live == NULL ? NULL : create_populated(v, o, live, o->items);
  if (f == NULL)
    exit(2);
  uint64_t state = benchmark_stream_seed(o->seed, benchmark_seed_aging, 0u);
  size_t stored = o->items;
  uint64_t completed = 0, successes = 0;
  bcf_err_t operation_error = BCF_OK;
  double start = now();
  for (size_t i = 0; i < o->operations && stored != 0; i++) {
    size_t slot = i % stored;
    ++completed;
    const bcf_err_t delete_status = v->delete_one(f, live[slot]);
    if (delete_status != BCF_OK) {
      operation_error = delete_status;
      break;
    }
    successes++;
    uint64_t replacement = random64(&state);
    ++completed;
    const bcf_err_t insert_status = v->insert(f, replacement);
    if (insert_status != BCF_OK) {
      operation_error = insert_status;
      break;
    }
    successes++;
    live[slot] = replacement;
  }
  const double elapsed = now() - start;
  if (!v->validate(f))
    exit(2);
  const size_t final_stored = v->count(f);
  if (operation_error == BCF_OK && final_stored != o->items)
    exit(2);
  size_t normalization_capacity = v->normalization_capacity(f);
  result_t r = {.variant = v->name,
                .workload = "aging",
                .operation = "mixed",
                .threads = 1,
                .buckets = o->buckets,
                .items = stored,
                .operations = o->operations,
                .batch = 1,
                .seconds = elapsed,
                .load = ratio_size(final_stored, normalization_capacity),
                .completed = completed,
                .successes = successes,
                .operation_error = operation_error,
                .logical_bytes = v->logical_bytes(f),
                .allocated_bytes = v->allocated_bytes(f)};
  capture_final_info(v, f, &r);
  emit(o, &r);
  free(live);
  v->destroy(f);
}

static bool enumerate_count(uint64_t fingerprint, void *context) {
  (void)fingerprint;
  (*(uint64_t *)context)++;
  return true;
}

static void enumerate_workload(const variant_t *v, const options_t *o) {
  RUN_REPEATED(enumerate_workload(v, &one));
  uint64_t *a = population_keys(o->items, o);
  void *f = a == NULL ? NULL : create_populated(v, o, a, o->items);
  if (f == NULL)
    exit(2);
  uint64_t visited = 0;
  double start = now();
  bcf_err_t err = v->enumerate(f, enumerate_count, &visited);
  double elapsed = now() - start;
  if (err != BCF_OK || visited != v->count(f))
    exit(2);
  result_t r = {.variant = v->name,
                .workload = "enumerate",
                .operation = "enumerate",
                .threads = 1,
                .buckets = o->buckets,
                .items = o->items,
                .operations = visited,
                .batch = 1,
                .seconds = elapsed,
                .completed = visited,
                .successes = visited,
                .logical_bytes = v->logical_bytes(f),
                .allocated_bytes = v->allocated_bytes(f)};
  if (v->retained_x_histogram != NULL) {
    if (v->retained_x_histogram(f, r.retained_x) != BCF_OK ||
        r.retained_x[0] + r.retained_x[1] + r.retained_x[2] +
                r.retained_x[3] !=
            visited)
      exit(2);
    r.has_retained_x = true;
  }
  size_t normalization_capacity = v->normalization_capacity(f);
  r.load = ratio_size(v->count(f), normalization_capacity);
  capture_final_info(v, f, &r);
  emit(o, &r);
  v->destroy(f);
  free(a);
}

/* Geometry/info scans are outside each insertion interval. Event timings
 * include allocation, migration, drain/retries, adoption and reclamation. */
static void growth_workload(const variant_t *v, const options_t *o) {
  RUN_REPEATED(growth_workload(v, &one));
  uint64_t *initial = population_keys(o->items, o);
  uint64_t *accepted = array_malloc(o->operations, sizeof(*accepted));
  size_t accepted_count = 0u;
  void *filter = initial == NULL ? NULL : create_populated(v, o, initial, o->items);
  if (filter == NULL || accepted == NULL || !v->managed) exit(2);
  bcf_info_t before, after;
  if (v->get_info(filter, &before) != BCF_OK) exit(2);
  uint64_t state = benchmark_stream_seed(o->seed, benchmark_seed_growth, 0u);
  uint64_t operation_digest = UINT64_C(1469598103934665603);
  result_t result = {.variant = v->name, .workload = "growth",
      .operation = "insert", .threads = 1u, .buckets = o->buckets,
      .items = o->items, .operations = o->operations, .batch = 1u};
  for (size_t i = 0u; i < o->operations; ++i) {
    uint64_t key = random64(&state);
    operation_digest ^= key;
    operation_digest *= UINT64_C(1099511628211);
    v->growth_stats_reset();
    double begin = now();
    bcf_err_t error = v->insert(filter, key);
    double elapsed = now() - begin;
    result.seconds += elapsed;
    ++result.completed;
    result.successes += error == BCF_OK;
    if (error == BCF_OK) accepted[accepted_count++] = key;
    if (error != BCF_OK && error != BCF_ERR_FULL) exit(2);
    if (v->get_info(filter, &after) != BCF_OK) exit(2);
    if (after.count != before.count + (error == BCF_OK)) exit(2);
    if (after.level != before.level) {
      if (error != BCF_OK || after.level < before.level || !v->validate(filter))
        exit(2);
      bcf_growth_benchmark_stats_t components;
      v->growth_stats_read(&components);
      ++result.growth_events;
      printf("%s variant=%s seed=%" PRIu64 " insertion=%zu "
             "from_level=%u to_level=%u elapsed_us=%.3f "
             "source_records=%zu destination_records=%zu "
             "source_bytes=%zu destination_bytes=%zu owned_peak=%zuB\n",
             !strcmp(o->output, "kv") ? "bcf_growth_event schema=1" :
                                        "growth_event",
             v->name, o->seed, i, before.level, after.level, elapsed * 1e6,
             before.count, after.count, before.allocated_bytes,
             after.allocated_bytes, after.peak_allocated_bytes);
      if (components.candidate_count != 0u) {
        printf("%s writer_wait_us=%.3f allocation_us=%.3f "
               "drain_us=%.3f retry_us=%.3f migration_us=%.3f validation_us=%.3f "
               "pending_us=%.3f commit_reclaim_us=%.3f discard_us=%.3f "
               "candidates=%" PRIu64 " discarded=%" PRIu64
               " closed_admission_us=%.3f\n",
               !strcmp(o->output, "kv") ? "bcf_growth_components schema=1" :
                                          "          growth_components_us",
               (double)components.writer_wait_ns / 1e3,
               (double)components.allocation_ns / 1e3,
               (double)components.drain_ns / 1e3,
               (double)components.retry_ns / 1e3,
               (double)components.migration_ns / 1e3,
               (double)components.validation_ns / 1e3,
               (double)components.pending_insert_ns / 1e3,
               (double)components.commit_reclaim_ns / 1e3,
               (double)components.discard_ns / 1e3,
               components.candidate_count, components.discarded_candidate_count,
               (double)components.closed_admission_ns / 1e3);
      } else {
        puts("          growth_components=disabled "
             "(configure DRAUGR_BCF_GROWTH_BENCHMARK=ON)");
      }
      for (size_t j = 0u; j < o->items; ++j)
        if (!v->lookup(filter, initial[j])) exit(2);
      for (size_t j = 0u; j < accepted_count; ++j)
        if (!v->lookup(filter, accepted[j])) exit(2);
      if (v->retained_x_histogram != NULL) {
        uint64_t counts[4] = {0u, 0u, 0u, 0u};
        if (v->retained_x_histogram(filter, counts) != BCF_OK)
          exit(2);
        printf("%s x0=%" PRIu64 " x1=%" PRIu64
               " x2=%" PRIu64 " x3=%" PRIu64 "\n",
               !strcmp(o->output, "kv") ? "bcf_growth_x_state schema=1" :
                                          "          growth_x_state",
               counts[0], counts[1], counts[2], counts[3]);
      }
    }
    before = after;
  }
  if (!v->validate(filter)) exit(2);
  for (size_t j = 0u; j < accepted_count; ++j)
    if (!v->lookup(filter, accepted[j])) exit(2);
  result.load = ratio_size(after.count, after.capacity);
  result.logical_bytes = after.logical_bytes;
  result.allocated_bytes = after.allocated_bytes;
  result.population_digest = key_digest(initial, o->items);
  result.operation_digest = operation_digest;
  if (v->retained_x_histogram != NULL) {
    if (v->retained_x_histogram(filter, result.retained_x) != BCF_OK ||
        result.retained_x[0] + result.retained_x[1] +
                result.retained_x[2] + result.retained_x[3] !=
            after.count)
      exit(2);
    result.has_retained_x = true;
  }
  capture_final_info(v, filter, &result);
  emit(o, &result);
  v->destroy(filter);
  free(accepted);
  free(initial);
}

static void expand_workload(const variant_t *v, const options_t *o) {
  RUN_REPEATED(expand_workload(v, &one));
  uint64_t *a = population_keys(o->items, o);
  void *f = a == NULL ? NULL : create_populated(v, o, a, o->items);
  if (f == NULL)
    exit(2);
  bcf_err_t err = BCF_OK;
  double start = now();
  void *expanded = v->expand(f, &err);
  double elapsed = now() - start;
  if (expanded == NULL || err != BCF_OK || v->count(expanded) != v->count(f))
    exit(2);
  result_t r = {.variant = v->name,
                .workload = "expand",
                .operation = "expand",
                .threads = 1,
                .buckets = o->buckets,
                .items = o->items,
                .operations = o->items,
                .batch = 1,
                .seconds = elapsed,
                .completed = o->items,
                .successes = o->items,
                .logical_bytes = v->logical_bytes(expanded),
                .allocated_bytes = v->allocated_bytes(expanded)};
  size_t normalization_capacity = v->normalization_capacity(expanded);
  r.load = ratio_size(v->count(expanded), normalization_capacity);
  capture_final_info(v, expanded, &r);
  emit(o, &r);
  v->destroy(expanded);
  v->destroy(f);
  free(a);
}

static void *merge_selected(const variant_t *variant, const options_t *options,
                            const void *left, const void *right,
                            bcf_err_t *error) {
  if (!merge_mode_supported(variant, options->merge_mode)) {
    if (error != NULL)
      *error = BCF_ERR_INVALID_PARAM;
    return NULL;
  }
  if (!strcmp(options->merge_mode, "public"))
    return variant->merge(left, right, options, error);
  bcf_merge_mode_t mode = BCF_MERGE_REINSERT;
  if (!strcmp(options->merge_mode, "direct-ordered"))
    mode = BCF_MERGE_DIRECT_ORDERED;
  else if (!strcmp(options->merge_mode, "direct-shuffled"))
    mode = BCF_MERGE_DIRECT_SHUFFLED;
  return bcf_filter_merge_ex((const bcf_filter_t *)left,
                             (const bcf_filter_t *)right, mode, error);
}

static void merge_workload(const variant_t *v, const options_t *o) {
  if (!o->trial_seeded) {
    result_t *runs = array_calloc(o->trials, sizeof(*runs));
    if (runs == NULL)
      exit(2);
    result_t *const outer_capture = captured_result;
    for (size_t trial = 0u; trial < o->trials; ++trial) {
      options_t one = benchmark_trial_options(o, trial);
      captured_result = &runs[trial];
      merge_workload(v, &one);
      captured_result = outer_capture;
      runs[trial].trial = trial + 1u;
      runs[trial].seed = one.seed;
      runs[trial].master_seed = o->master_seed;
      runs[trial].trials = o->trials;
      runs[trial].statistic = "trial";
      if (outer_capture == NULL)
        emit(o, &runs[trial]);
    }

    if (outer_capture != NULL) {
      *outer_capture = runs[0];
      free(runs);
      return;
    }

    size_t successful = 0u;
    for (size_t trial = 0u; trial < o->trials; ++trial) {
      if (runs[trial].merge_error == BCF_OK)
        runs[successful++] = runs[trial];
    }
    const size_t full_failures = o->trials - successful;
    if (o->trials > 1u && successful != 0u) {
      emit_repeated_summary(o, runs, successful, o->trials, full_failures);
    } else if (o->trials > 1u) {
      result_t summary = runs[0];
      summary.trial = 0u;
      summary.trials = o->trials;
      summary.statistic = "summary";
      summary.merge_error = BCF_ERR_FULL;
      summary.merge_attempts = o->trials;
      summary.merge_successes = 0u;
      summary.merge_full_failures = full_failures;
      emit(o, &summary);
    }
    free(runs);
    return;
  }

  const bool self = !strcmp(o->merge_inputs, "self");
  const size_t divisor = merge_delta_divisor(o->merge_inputs);
  const size_t right_items = divisor ? o->items / divisor : o->items;
  uint64_t *left_keys, *right_keys = NULL;
  if (!strcmp(o->key_schedule, "permutation")) {
    /* Use consecutive, disjoint slices of one permutation. A self-merge
     * only needs the first slice, even in a bounded canonical domain. */
    left_keys = population_keys(o->items, o);
    if (!self) {
      options_t second = *o;
      second.initial_state = "populated";
      right_keys = insertion_schedule(right_items, &second);
    }
  } else {
    left_keys = keys(
        o->items, benchmark_stream_seed(o->seed, benchmark_seed_merge_left, 0u));
    if (!self)
      right_keys = keys(
          right_items, benchmark_stream_seed(o->seed, benchmark_seed_merge_right, 0u));
  }
  if (left_keys == NULL || (!self && right_keys == NULL)) {
    free(right_keys);
    free(left_keys);
    exit(2);
  }
  if (!strcmp(o->merge_inputs, "saturated")) {
    /* Force every source front to overflow while keeping the two children
     * equally populated. Each backyard serves at most 16 owners. Two
     * spills per owner (one for BCF36) fit even if all choose it. */
    const uint32_t M = strstr(v->name, "36") ? BCF36_M :
                       strstr(v->name, "53") ? BCF53_M : BCF52T_M;
    const size_t n = o->items / o->buckets;
    /* X variants report the number of supported levels in remainder_bits.
     * Their level-zero hashes use the same coordinates as fixed profiles. */
    const uint32_t width = (M == BCF36_M ? BCF36_REM_BITS : BCF53_REM_BITS) - 1;
    const uint64_t mask = (UINT64_C(1) << width) - 1;
    for (size_t i = 0; i < o->items; ++i) {
      const uint64_t ordinal = (uint64_t)(i / n) * (2 * M) + (i % n) * (2 * M) / n;
      left_keys[i] = (ordinal << width) | (left_keys[i] & mask);
      /* Mirror the second input so an odd count splits evenly in total. */
      const uint64_t mirror = (uint64_t)(i / n) * (2 * M) + 2 * M - 1 - (i % n) * (2 * M) / n;
      right_keys[i] = (mirror << width) | (right_keys[i] & mask);
    }
  }
  void *a = create_populated(v, o, left_keys, o->items);
  options_t right = *o;
  if (!strcmp(o->merge_inputs, "right-max"))
    right.dynamic_size = "max";
  void *b = self ? a : create_populated(v, &right, right_keys, right_items);
  if (a == NULL || b == NULL)
    exit(2);
  size_t left_count = v->count(a);
  size_t right_count = v->count(b);
  if (left_count > SIZE_MAX - right_count)
    exit(2);
  size_t inputs = left_count + right_count;
  const size_t left_bytes = v->allocated_bytes(a);
  const size_t right_bytes = self ? 0u : v->allocated_bytes(b);
  if (left_bytes > SIZE_MAX - right_bytes)
    exit(2);
  const size_t input_bytes = left_bytes + right_bytes;
  bcf_err_t merge_error = BCF_OK;
  bcf_merge_benchmark_stats_t merge_stats = {0};
  if (v->merge_stats_reset != NULL)
    v->merge_stats_reset();
  bcf_benchmark_pmu_t pmu;
  bcf_benchmark_pmu_result_t pmu_result;
  pmu_start(o, &pmu);
  double start = now();
  void *out = merge_selected(v, o, a, b, &merge_error);
  double elapsed = now() - start;
  pmu_stop(&pmu, &pmu_result);
  if (v->merge_stats_read != NULL)
    v->merge_stats_read(&merge_stats);
  bcf_info_t left_info = {.level = (uint32_t)o->expansion_level};
  bcf_info_t right_info = left_info;
  if (v->managed && (v->get_info(a, &left_info) != BCF_OK ||
                     v->get_info(b, &right_info) != BCF_OK))
    exit(2);
  if (merge_stats.peak_candidate_owned_bytes > SIZE_MAX - input_bytes)
    exit(2);
  if (out == NULL && merge_error != BCF_ERR_FULL) {
    fprintf(stderr, "merge failed with %s\n", bcf_error_name(merge_error));
    if (!self) v->destroy(b);
    v->destroy(a);
    free(right_keys);
    free(left_keys);
    exit(2);
  }

  if (out == NULL) {
    result_t failed = {.variant = v->name,
                       .workload = "merge",
                       .operation = "merge",
                       .merge_mode = o->merge_mode,
                       .threads = 1,
                       .buckets = o->buckets,
                       .items = inputs,
                       .operations = inputs,
                       .batch = 1,
                       .seconds = elapsed,
                       .pmu = pmu_result,
                       .merge_stats = merge_stats,
                       .merge_left_level = left_info.level,
                       .merge_right_level = right_info.level,
                       .merge_left_records = left_count,
                       .merge_right_records = right_count,
                       .merge_peak_total_bytes =
                           input_bytes + (size_t)merge_stats.peak_candidate_owned_bytes,
                       .population_digest = key_digest(left_keys, o->items),
                       .operation_digest = key_digest(self ? left_keys : right_keys, right_items),
                       .merge_error = BCF_ERR_FULL,
                       .merge_attempts = 1u,
                       .merge_full_failures = 1u};
    emit(o, &failed);
    if (!self) v->destroy(b);
    v->destroy(a);
    free(right_keys);
    free(left_keys);
    return;
  }

  size_t output = v->count(out);
  if (merge_error != BCF_OK || output != inputs || !v->validate(out)) {
    fprintf(stderr, "merge postcondition failed (status=%s, input=%zu, "
                    "output=%zu)\n",
            bcf_error_name(merge_error), inputs, output);
    v->destroy(out);
    if (!self) v->destroy(b);
    v->destroy(a);
    free(right_keys);
    free(left_keys);
    exit(2);
  }
  result_t r = {.variant = v->name,
                .workload = "merge",
                .operation = "merge",
                .merge_mode = o->merge_mode,
                .threads = 1,
                .buckets = o->buckets,
                .items = inputs,
                .operations = inputs,
                .batch = 1,
                .seconds = elapsed,
                .completed = output,
                .successes = output,
                .merge_error = BCF_OK,
                .merge_attempts = 1u,
                .merge_successes = 1u,
                .pmu = pmu_result,
                .merge_stats = merge_stats,
                .merge_left_level = left_info.level,
                .merge_right_level = right_info.level,
                .merge_left_records = left_count,
                .merge_right_records = right_count,
                .merge_peak_total_bytes =
                    input_bytes + (size_t)merge_stats.peak_candidate_owned_bytes,
                .population_digest = key_digest(left_keys, o->items),
                .operation_digest = key_digest(self ? left_keys : right_keys, right_items),
                .logical_bytes = out ? v->logical_bytes(out) : 0,
                .allocated_bytes = out ? v->allocated_bytes(out) : 0};
  size_t normalization_capacity =
      out == NULL ? 0u : v->normalization_capacity(out);
  r.normalization_capacity = normalization_capacity;
  r.load = ratio_size(output, normalization_capacity);
  capture_final_info(v, out, &r);
  emit(o, &r);
  if (out)
    v->destroy(out);
  if (!self) v->destroy(b);
  v->destroy(a);
  free(right_keys);
  free(left_keys);
}

/* Generate distinct canonical representatives for front bucket zero. This is
 * deliberately a contention fixture, not a statistical workload: the small
 * stable key set lets concurrent churn isolate bucket-lock behavior without
 * making random replacement keys escape the selected front. */
static bool hot_front_key(const variant_t *v, const options_t *o, void *filter,
                          size_t ordinal, uint64_t *key_out) {
  if (key_out == NULL)
    return false;
  if (!strcmp(v->name, "bcf52t")) {
    const bcf_filter_t *fixed = v->managed ? bcf52t_internal_core_const(filter) : filter;
    uint32_t mini = (uint32_t)(ordinal % BCF52T_M);
    uint32_t remainder =
        (uint32_t)(ordinal / BCF52T_M) & ((UINT32_C(1) << BCF52T_REM_BITS) - 1u);
    uint32_t front = UINT32_MAX, decoded_mini = 0u, decoded_remainder = 0u;
    return bcf_filter_encode_fingerprint(fixed, 0u, mini, remainder, key_out) &&
           bcf_filter_decode_fingerprint(fixed, *key_out, &front, &decoded_mini,
                                         &decoded_remainder) &&
           front == 0u;
  }
  if (!strcmp(v->name, "bcf52tx")) {
    uint32_t level;
    if (v->managed) {
      bcf_info_t info;
      if (bcf52tx_get_info(filter, &info) != BCF_OK) return false;
      level = info.level;
    } else {
      level = bcf_x_table_expansion_level(filter);
    }
    bcf_x_geometry_t geometry;
    if (!bcf_x_geometry(BCF_X_PROFILE_52T, &geometry) ||
        level > geometry.maximum_x ||
        level >= geometry.base_remainder_bits)
      return false;
    const uint32_t low_bits = geometry.base_remainder_bits - level;
    const uint64_t per_minibucket = UINT64_C(1) << low_bits;
    bcf_x_decoded_t record = {
        .front_bucket = 0u,
        .minibucket = (uint32_t)(ordinal % geometry.minibuckets),
        .low_remainder =
            (uint32_t)(ordinal / geometry.minibuckets) &
            (uint32_t)(per_minibucket - 1u),
        .extension = (uint32_t)(ordinal / geometry.minibuckets /
                                per_minibucket) &
                     ((UINT32_C(1) << level) - 1u),
        .length = level,
    };
    bcf_x_decoded_t decoded;
    return bcf_x_encode(&geometry, (uint32_t)o->buckets,
                        level, &record, key_out) &&
           bcf_x_decode(&geometry, (uint32_t)o->buckets,
                        level, record.length, *key_out,
                        &decoded) &&
           decoded.front_bucket == 0u;
  }
  return false;
}

static uint64_t *hot_front_keys(const variant_t *v, const options_t *o,
                                void *filter, size_t count) {
  uint64_t *out = array_malloc(count, sizeof(*out));
  if (out == NULL)
    return NULL;
  for (size_t i = 0u; i < count; ++i)
    if (!hot_front_key(v, o, filter, i, &out[i])) {
      free(out);
      return NULL;
    }
  return out;
}

static bool hot_front_selected(const options_t *o) {
  return !strcmp(o->front_skew, "hot");
}

typedef struct {
  const variant_t *v;
  void *filter;
  uint64_t *keys;
  bench_operation_t operation;
  uint64_t seed, completed, successes;
  size_t successful_deletes, successful_inserts;
  size_t operations, key_start, key_count;
  size_t latency_sample, latency_batch, latency_count, latency_capacity;
  uint64_t *latencies;
  const uint64_t *query_schedule;
  const uint64_t *insert_schedule;
  double operation_start, operation_end;
  bcf_lock_benchmark_stats_t fixed_lock_stats, x_lock_stats;
  bcf_benchmark_pmu_t pmu;
  bcf_benchmark_pmu_result_t pmu_result;
  const char *pmu_mode;
  int cpu;
  bool affinity_error;
  pthread_barrier_t *ready_barrier;
  pthread_barrier_t *run_barrier;
  atomic_uint *launch_state;
  atomic_bool *setup_failed;
  bool hot_front, absent_delete;
  bcf_err_t operation_error;
} worker_t;

enum {
  WORKERS_PENDING = 0u,
  WORKERS_SETUP = 1u,
  WORKERS_RUN = 2u,
  WORKERS_ABORT = 3u,
};

/* Store a per-operation average from a timed micro-batch. This amortizes the
 * two clock reads; emitted percentiles characterize these averages rather
 * than raw individual-operation latency. */
static void worker_record_microbatch(worker_t *w, double begin,
                                     size_t operation_count) {
  if (w->latencies == NULL || w->latency_count >= w->latency_capacity)
    return;
  double elapsed = now() - begin;
  w->latencies[w->latency_count++] = elapsed <= 0.0 || operation_count == 0u
                                      ? 0u
                                      : (uint64_t)(elapsed * 1e9 /
                                                   (double)operation_count);
}

static size_t latency_microbatch_count(size_t operations, size_t stride,
                                       size_t batch) {
  if (stride == 0u || batch == 0u || batch > operations)
    return 0u;
  return 1u + (operations - batch) / stride;
}

static void worker_lookup_once(worker_t *w, size_t index) {
  assert(w->query_schedule != NULL);
  ++w->completed;
  w->successes += w->v->lookup(w->filter, w->query_schedule[index]);
}

/* The concurrent pure-mutation loops use the same expected-rejection policy
 * as scalar and batch execution. A worker stops on an unexpected status; the
 * parent censors the aggregate trial after all admitted workers have joined. */
static bool worker_record_mutation_attempt(worker_t *w, bcf_err_t status) {
  assert(w != NULL);
  return benchmark_record_mutation_attempt(
      w->operation, w->absent_delete, status, &w->completed, &w->successes,
      &w->operation_error);
}

static bool worker_delete_live_key(worker_t *w, size_t pos) {
  const bcf_err_t status = w->v->delete_one(w->filter, w->keys[pos]);
  ++w->completed;
  if (status != BCF_OK) {
    w->operation_error = status;
    return false;
  }
  ++w->successes;
  ++w->successful_deletes;
  return true;
}

static bool worker_insert_replacement(worker_t *w, size_t pos,
                                      uint64_t replacement) {
  const bcf_err_t status = w->v->insert(w->filter, replacement);
  ++w->completed;
  if (status != BCF_OK) {
    w->operation_error = status;
    return false;
  }
  w->keys[pos] = replacement;
  ++w->successes;
  ++w->successful_inserts;
  return true;
}

/* One known-present deletion followed by one replacement insertion. A failed
 * stateful operation censors the trial before its stale live-key slot can be
 * revisited. */
static bool worker_churn_pair(worker_t *w, size_t pair_index) {
  size_t pos = w->key_start + pair_index % w->key_count;
  if (!worker_delete_live_key(w, pos))
    return false;
  uint64_t replacement =
      w->hot_front ? w->keys[pos]
                   : random64(&w->seed) & ~(UINT64_C(1) << 63);
  return worker_insert_replacement(w, pos, replacement);
}

static void *worker(void *arg) {
  worker_t *w = arg;
  unsigned launch;
  do {
    launch = atomic_load_explicit(w->launch_state, memory_order_acquire);
  } while (launch == WORKERS_PENDING);
  if (launch == WORKERS_ABORT)
    return NULL;
  if (launch != WORKERS_SETUP)
    return NULL;
#if defined(__linux__)
  if (w->cpu >= 0) {
    cpu_set_t set;
    const size_t cpu = (size_t)w->cpu;
    CPU_ZERO(&set);
    if (cpu >= CPU_SETSIZE) {
      w->affinity_error = true;
    } else {
      CPU_SET(cpu, &set);
      if (pthread_setaffinity_np(pthread_self(), sizeof(set), &set) != 0)
        w->affinity_error = true;
    }
  }
#else
  if (w->cpu >= 0) {
    w->affinity_error = true;
  }
#endif
  if (!bcf_benchmark_pmu_open(&w->pmu,
                              w->pmu_mode != NULL ? w->pmu_mode : "none"))
    w->affinity_error = true;
  if (w->affinity_error)
    atomic_store_explicit(w->setup_failed, true, memory_order_release);
  int barrier_result = pthread_barrier_wait(w->ready_barrier);
  if (barrier_result != 0 && barrier_result != PTHREAD_BARRIER_SERIAL_THREAD) {
    atomic_store_explicit(w->setup_failed, true, memory_order_release);
    return NULL;
  }
  barrier_result = pthread_barrier_wait(w->run_barrier);
  if (barrier_result != 0 && barrier_result != PTHREAD_BARRIER_SERIAL_THREAD)
    return NULL;
  if (atomic_load_explicit(w->launch_state, memory_order_acquire) !=
      WORKERS_RUN) {
    bcf_benchmark_pmu_close(&w->pmu);
    return NULL;
  }
#ifdef DRAUGR_BCF_LOCK_BENCHMARK
  bcf_fixed_lock_benchmark_reset();
  bcf_x_lock_benchmark_reset();
#endif
  /* Timestamp only assigned operations. The parent uses the earliest worker
   * start and latest worker end, excluding barrier release and collection
   * joins from concurrent throughput. */
  if (!bcf_benchmark_pmu_begin(&w->pmu)) {
    w->operation_error = BCF_ERR_INTEGRITY;
    bcf_benchmark_pmu_close(&w->pmu);
    return NULL;
  }
  w->operation_start = now();
  if (w->operation == BCF_BENCH_LOOKUP) {
    for (size_t i = 0u; i < w->operations;) {
      const bool sample =
          w->latency_sample != 0u && i % w->latency_sample == 0u &&
          w->latency_batch <= w->operations - i;
      if (sample) {
        double begin = now();
        const size_t end = i + w->latency_batch;
        for (; i < end; ++i)
          worker_lookup_once(w, i);
        worker_record_microbatch(w, begin, w->latency_batch);
      } else {
        worker_lookup_once(w, i);
        ++i;
      }
    }
  } else if (w->operation == BCF_BENCH_DELETE) {
    /* Concurrent present/absent delete schedules assign one unique key per
     * operation. Unlike mixed/churn, this workload must never wrap a worker's
     * key slice and turn a requested known-present deletion into a retry. */
    assert(w->operations <= w->key_count);
    for (size_t i = 0; i < w->operations; i++) {
      if (!worker_record_mutation_attempt(
              w, w->v->delete_one(w->filter, w->keys[w->key_start + i])))
        break;
    }
  } else if (w->operation == BCF_BENCH_MIXED) {
    size_t vacant[3] = {0, 0, 0};
    for (size_t i = 0; i < w->operations; i++) {
      const bool sample = w->latency_sample != 0u &&
                          i % w->latency_sample == 0u;
      const double sample_begin = sample ? now() : 0.0;
      size_t phase = i % 10u;
      if (phase < 3u) {
        size_t cycle = i / 10u;
        size_t pos = w->key_start + (cycle * 3u + phase) % w->key_count;
        vacant[phase] = pos;
        if (!worker_delete_live_key(w, pos))
          break;
      } else if (phase < 7u) {
        size_t pos = w->key_start + random64(&w->seed) % w->key_count;
        ++w->completed;
        w->successes += w->v->lookup(w->filter, w->keys[pos]);
      } else {
        size_t pos = vacant[phase - 7u];
        uint64_t key = random64(&w->seed);
        if (!worker_insert_replacement(w, pos, key))
          break;
      }
      if (sample)
        worker_record_microbatch(w, sample_begin, 1u);
    }
  } else if (w->operation == BCF_BENCH_CHURN) {
    /* Every pair is a known-present delete followed by a known-absent insert
     * in the same per-worker slot. This isolates successful cardinality
     * mutations while keeping the aggregate load stable. Timed batches always
     * contain complete pairs and are normalized by their logical operation
     * count. */
    bool censored = false;
    for (size_t i = 0u; i < w->operations && !censored;) {
      const bool sample =
          w->latency_sample != 0u && i % w->latency_sample == 0u &&
          w->latency_batch <= w->operations - i;
      if (sample) {
        double begin = now();
        const size_t end = i + w->latency_batch;
        for (; i < end; i += 2u)
          if (!worker_churn_pair(w, i / 2u)) {
            censored = true;
            break;
          }
        if (!censored)
          worker_record_microbatch(w, begin, w->latency_batch);
      } else {
        if (!worker_churn_pair(w, i / 2u))
          break;
        i += 2u;
      }
    }
  } else {
    assert(w->insert_schedule != NULL);
    for (size_t i = 0; i < w->operations; i++) {
      if (!worker_record_mutation_attempt(
              w, w->v->insert(w->filter, w->insert_schedule[i])))
        break;
    }
  }
  w->operation_end = now();
  if (!bcf_benchmark_pmu_end(&w->pmu, &w->pmu_result))
    w->operation_error = BCF_ERR_INTEGRITY;
  bcf_benchmark_pmu_close(&w->pmu);
#ifdef DRAUGR_BCF_LOCK_BENCHMARK
  bcf_fixed_lock_benchmark_read(&w->fixed_lock_stats);
  bcf_x_lock_benchmark_read(&w->x_lock_stats);
#endif
  return NULL;
}

static int uint64_compare(const void *lhs, const void *rhs) {
  const uint64_t a = *(const uint64_t *)lhs;
  const uint64_t b = *(const uint64_t *)rhs;
  return (a > b) - (a < b);
}

static double latency_percentile_us(const uint64_t *values, size_t count,
                                    unsigned percentile) {
  if (values == NULL || count == 0u)
    return 0.0;
  size_t rank = ((size_t)percentile * count + 99u) / 100u;
  if (rank != 0u)
    rank--;
  if (rank >= count)
    rank = count - 1u;
  return (double)values[rank] / 1e3;
}

static result_t concurrent_once(const variant_t *v, const options_t *o,
                                bench_operation_t operation) {
  if (!v->concurrent)
    exit(2);
  require_insertion_initial_state(o, operation, "concurrent");
  if (hot_front_selected(o) && operation != BCF_BENCH_LOOKUP &&
      operation != BCF_BENCH_CHURN) {
    fputs("hot front skew supports concurrent lookup and churn only\n", stderr);
    exit(2);
  }
  if (hot_front_selected(o) && !strcmp(o->query_set, "absent")) {
    fputs("hot front skew requires present keys\n", stderr);
    exit(2);
  }
  if (o->latency_sample != 0u && operation != BCF_BENCH_LOOKUP &&
      operation != BCF_BENCH_CHURN && operation != BCF_BENCH_MIXED) {
    fputs("latency samples support concurrent lookup, mixed, and churn only\n",
          stderr);
    exit(2);
  }
  if (o->latency_sample != 0u && operation == BCF_BENCH_MIXED &&
      o->latency_batch != 1u) {
    fputs("concurrent mixed latency requires --latency-batch 1\n", stderr);
    exit(2);
  }
  if (o->latency_sample != 0u && operation == BCF_BENCH_CHURN &&
      ((o->latency_sample | o->latency_batch) & 1u) != 0u) {
    fputs("concurrent churn latency stride and batch must be even\n", stderr);
    exit(2);
  }
  if (operation == BCF_BENCH_CHURN && (o->operations & 1u) != 0u) {
    fputs("concurrent churn requires an even operation count\n", stderr);
    exit(2);
  }
  if (operation == BCF_BENCH_DELETE && !strcmp(o->query_set, "present") &&
      o->operations > o->items) {
    fputs("concurrent delete requires operations <= items\n", stderr);
    exit(2);
  }
  void *f = NULL;
  uint64_t *lookup_keys = NULL;
  uint64_t *insert_keys = NULL;
  uint64_t *delete_schedule = NULL;
  uint64_t *query_schedule = NULL;
  pthread_t *t = array_calloc(o->threads, sizeof(*t));
  worker_t *w = array_calloc(o->threads, sizeof(*w));
  if (!t || !w)
    exit(2);
  int *compact_cpus = array_calloc(o->threads, sizeof(*compact_cpus));
  if (compact_cpus == NULL)
    exit(2);
  size_t compact_count = 0;
  if (o->cpu_list != NULL) {
    if (!parse_cpu_list(o->cpu_list, compact_cpus, o->threads,
                        &compact_count) || compact_count != o->threads) {
      fprintf(stderr, "--cpu-list requires exactly %u distinct CPU IDs\n",
              o->threads);
      exit(2);
    }
  } else if (o->compact_affinity) {
#if defined(__linux__)
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0) {
      perror("sched_getaffinity");
      exit(2);
    }
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu)
      if (CPU_ISSET((size_t)cpu, &allowed) && compact_count < o->threads)
        compact_cpus[compact_count++] = cpu;
    if (compact_count < o->threads) {
      fprintf(stderr,
              "compact affinity requires %u permitted CPUs, found %zu\n",
              o->threads, compact_count);
      exit(2);
    }
#else
    fputs("compact affinity is unavailable on this platform\n", stderr);
    exit(2);
#endif
  }
  if (operation != BCF_BENCH_INSERT) {
    const size_t key_count = o->items;
    if (hot_front_selected(o)) {
      f = create_at_level(v, o);
      if (f != NULL)
        lookup_keys = hot_front_keys(v, o, f, key_count);
      if (lookup_keys != NULL && fill(v, f, lookup_keys, o->items) != o->items) {
        v->destroy(f);
        f = NULL;
      }
    } else {
      lookup_keys = population_keys(key_count, o);
      if (lookup_keys != NULL)
        f = create_populated(v, o, lookup_keys, o->items);
    }
    if (f == NULL)
      exit(2);
    if (operation == BCF_BENCH_DELETE &&
        !strcmp(o->query_set, "absent")) {
      delete_schedule = negative_delete_schedule(
          v, f, o->operations,
          benchmark_stream_seed(o->seed, benchmark_seed_negative_delete_schedule,
                                0u));
      if (delete_schedule == NULL) {
        fputs("could not prepare a verified negative delete schedule\n", stderr);
        exit(2);
      }
    }
  } else {
    insert_keys = insertion_schedule(o->operations, o);
    if (initial_state_populated(o)) {
      lookup_keys = population_keys(o->items, o);
      f = lookup_keys == NULL ? NULL
                              : create_populated(v, o, lookup_keys, o->items);
    } else {
      f = create_at_level(v, o);
    }
    if (insert_keys == NULL)
      exit(2);
    if (f == NULL)
      exit(2);
  }
  result_t initial = {0};
  capture_initial_state(v, f, o, &initial);
  if (operation != BCF_BENCH_INSERT && o->items < o->threads)
    exit(2);
  if (operation == BCF_BENCH_MIXED && o->items / o->threads < 3u)
    exit(2);
  if (operation == BCF_BENCH_LOOKUP) {
    query_schedule = lookup_schedule(lookup_keys, o->items, o->operations,
                                     !strcmp(o->query_set, "absent"),
                                     benchmark_stream_seed(
                                         o->seed,
                                         benchmark_seed_lookup_schedule, 0u),
                                     o);
    if (query_schedule == NULL)
      exit(2);
  }
  pthread_barrier_t ready_barrier;
  pthread_barrier_t run_barrier;
  if (pthread_barrier_init(&ready_barrier, NULL, o->threads + 1u) != 0)
    exit(2);
  if (pthread_barrier_init(&run_barrier, NULL, o->threads + 1u) != 0) {
    pthread_barrier_destroy(&ready_barrier);
    exit(2);
  }
  atomic_uint launch_state = ATOMIC_VAR_INIT(WORKERS_PENDING);
  atomic_bool setup_failed = ATOMIC_VAR_INIT(false);
  unsigned started = 0;
  for (unsigned i = 0; i < o->threads; i++) {
    const bool delete_operation = operation == BCF_BENCH_DELETE;
    const bool absent_delete = delete_operation &&
                               !strcmp(o->query_set, "absent");
    size_t operation_start;
    size_t operation_end;
    if (operation == BCF_BENCH_CHURN) {
      size_t pair_start = partition_start(o->operations / 2u, i, o->threads);
      size_t pair_end =
          partition_start(o->operations / 2u, i + 1u, o->threads);
      operation_start = pair_start * 2u;
      operation_end = pair_end * 2u;
    } else {
      operation_start = partition_start(o->operations, i, o->threads);
      operation_end = partition_start(o->operations, i + 1u, o->threads);
    }
    size_t key_start;
    size_t key_end;
    if (delete_operation) {
      key_start = operation_start;
      key_end = operation_end;
    } else {
      key_start = partition_start(o->items, i, o->threads);
      key_end = partition_start(o->items, i + 1u, o->threads);
    }
    const size_t latency_capacity =
        latency_microbatch_count(operation_end - operation_start,
                                 o->latency_sample, o->latency_batch);
    w[i] = (worker_t){.v = v,
                      .filter = f,
                      .keys = absent_delete ? delete_schedule : lookup_keys,
                      .operation = operation,
                      .seed = benchmark_stream_seed(o->seed,
                                                    benchmark_seed_worker, i),
                      .operations = operation_end - operation_start,
                      .key_start = key_start,
                      .key_count = key_end - key_start,
                      .query_schedule = operation == BCF_BENCH_LOOKUP
                                            ? query_schedule + operation_start
                                            : NULL,
                      .insert_schedule = operation == BCF_BENCH_INSERT
                                             ? insert_keys + operation_start
                                             : NULL,
                      .latency_sample = o->latency_sample,
                      .latency_batch = o->latency_batch,
                      .latency_capacity = latency_capacity,
                      .cpu = (o->compact_affinity || o->cpu_list != NULL)
                                 ? compact_cpus[i]
                                 : -1,
                      .pmu_mode = o->pmu,
                      .ready_barrier = &ready_barrier,
                      .run_barrier = &run_barrier,
                      .launch_state = &launch_state,
                      .setup_failed = &setup_failed,
                      .hot_front = hot_front_selected(o),
                      .absent_delete = absent_delete};
    if (latency_capacity != 0u) {
      w[i].latencies = array_calloc(latency_capacity, sizeof(*w[i].latencies));
      if (w[i].latencies == NULL)
        exit(2);
    }
    int error = pthread_create(&t[i], NULL, worker, &w[i]);
    if (error) {
      fprintf(stderr, "pthread_create: %s\n", strerror(error));
      break;
    }
    started++;
  }
  if (started != o->threads) {
    atomic_store_explicit(&launch_state, WORKERS_ABORT, memory_order_release);
    for (unsigned i = 0; i < started; ++i)
      pthread_join(t[i], NULL);
    pthread_barrier_destroy(&run_barrier);
    pthread_barrier_destroy(&ready_barrier);
    free(query_schedule);
    free(delete_schedule);
    free(insert_keys);
    free(lookup_keys);
    free(compact_cpus);
    free(w);
    free(t);
    v->destroy(f);
    exit(2);
  }
  atomic_store_explicit(&launch_state, WORKERS_SETUP, memory_order_release);
  int barrier_result = pthread_barrier_wait(&ready_barrier);
  if (barrier_result != 0 && barrier_result != PTHREAD_BARRIER_SERIAL_THREAD)
    exit(2);
  if (atomic_load_explicit(&setup_failed, memory_order_acquire)) {
    atomic_store_explicit(&launch_state, WORKERS_ABORT, memory_order_release);
    (void)pthread_barrier_wait(&run_barrier);
    for (unsigned i = 0; i < started; ++i)
      pthread_join(t[i], NULL);
    pthread_barrier_destroy(&run_barrier);
    pthread_barrier_destroy(&ready_barrier);
    free(query_schedule);
    free(delete_schedule);
    free(insert_keys);
    free(lookup_keys);
    free(compact_cpus);
    free(w);
    free(t);
    v->destroy(f);
    fputs("worker setup failed (CPU affinity or PMU availability)\n", stderr);
    exit(2);
  }
  /* Worker setup and affinity placement are complete. Worker-local timing
   * starts after this release and ends before each worker returns. */
  atomic_store_explicit(&launch_state, WORKERS_RUN, memory_order_release);
  barrier_result = pthread_barrier_wait(&run_barrier);
  if (barrier_result != 0 && barrier_result != PTHREAD_BARRIER_SERIAL_THREAD)
    exit(2);
  uint64_t ok = 0, completed = 0;
  bcf_err_t operation_error = BCF_OK;
  size_t successful_deletes = 0u, successful_inserts = 0u;
  uint64_t lock_acquisitions = 0u, lock_failures = 0u;
  uint64_t lock_maximum_failures = 0u, latency_count = 0u;
  double operation_start = 0.0, operation_end = 0.0;
  for (unsigned i = 0; i < started; i++) {
    pthread_join(t[i], NULL);
    if (w[i].affinity_error) {
      fputs("pthread_setaffinity_np failed\n", stderr);
      exit(2);
    }
    ok += w[i].successes;
    completed += w[i].completed;
    if (w[i].successful_deletes > SIZE_MAX - successful_deletes ||
        w[i].successful_inserts > SIZE_MAX - successful_inserts)
      exit(2);
    successful_deletes += w[i].successful_deletes;
    successful_inserts += w[i].successful_inserts;
    if (operation_error == BCF_OK && w[i].operation_error != BCF_OK)
      operation_error = w[i].operation_error;
    lock_acquisitions += w[i].fixed_lock_stats.acquisitions +
                         w[i].x_lock_stats.acquisitions;
    lock_failures += w[i].fixed_lock_stats.failed_acquisitions +
                     w[i].x_lock_stats.failed_acquisitions;
    if (w[i].fixed_lock_stats.maximum_failures > lock_maximum_failures)
      lock_maximum_failures = w[i].fixed_lock_stats.maximum_failures;
    if (w[i].x_lock_stats.maximum_failures > lock_maximum_failures)
      lock_maximum_failures = w[i].x_lock_stats.maximum_failures;
    latency_count += w[i].latency_count;
    if (i == 0u || w[i].operation_start < operation_start)
      operation_start = w[i].operation_start;
    if (i == 0u || w[i].operation_end > operation_end)
      operation_end = w[i].operation_end;
  }
  const double elapsed = operation_end > operation_start
                             ? operation_end - operation_start
                             : 0.0;
  pthread_barrier_destroy(&run_barrier);
  pthread_barrier_destroy(&ready_barrier);
  if (operation == BCF_BENCH_MIXED || operation == BCF_BENCH_CHURN) {
    if (!v->validate(f))
      exit(2);
    if (operation_error == BCF_OK) {
      size_t expected_count;
      if (!expected_mutation_count(o->items, successful_deletes,
                                   successful_inserts, &expected_count) ||
          v->count(f) != expected_count)
        exit(2);
    }
  }
  const bool absent_delete =
      operation == BCF_BENCH_DELETE && !strcmp(o->query_set, "absent");
  if (absent_delete &&
      (operation_error != BCF_OK || completed != o->operations || ok != 0u ||
       !v->validate(f) || v->count(f) != o->items)) {
    fputs("verified negative deletion changed the populated filter\n", stderr);
    exit(2);
  }
  size_t normalization_capacity = v->normalization_capacity(f);
  result_t r = {.variant = v->name,
                .workload = "concurrent",
                .operation = bench_operation_name(operation),
                .threads = o->threads,
                .buckets = o->buckets,
                .items = o->items,
                .operations = o->operations,
                .batch = 1,
                .seconds = elapsed,
                .load = ratio_size(v->count(f), normalization_capacity),
                .completed = completed,
                .successes = ok,
                .operation_error = operation_error,
                .initial_state = initial.initial_state,
                .initial_stored = initial.initial_stored,
                .initial_normalization_capacity =
                    initial.initial_normalization_capacity,
                .initial_load = initial.initial_load,
                .lock_acquisitions = lock_acquisitions,
                .lock_failures = lock_failures,
                .lock_maximum_failures = lock_maximum_failures,
                .logical_bytes = v->logical_bytes(f),
                .allocated_bytes = v->allocated_bytes(f)};
  copy_initial_state(&r, &initial);
  if (operation_error == BCF_OK && latency_count != 0u) {
    uint64_t *latencies = array_malloc((size_t)latency_count, sizeof(*latencies));
    if (latencies == NULL)
      exit(2);
    size_t offset = 0u;
    for (unsigned i = 0; i < started; ++i) {
      memcpy(latencies + offset, w[i].latencies,
             w[i].latency_count * sizeof(*latencies));
      offset += w[i].latency_count;
    }
    qsort(latencies, (size_t)latency_count, sizeof(*latencies), uint64_compare);
    r.latency_samples = latency_count;
    r.latency_p50_us = latency_percentile_us(latencies, (size_t)latency_count, 50u);
    r.latency_p95_us = latency_percentile_us(latencies, (size_t)latency_count, 95u);
    r.latency_p99_us = latency_percentile_us(latencies, (size_t)latency_count, 99u);
    r.latency_max_us = (double)latencies[latency_count - 1u] / 1e3;
    free(latencies);
    enum { timer_samples = 1024 };
    uint64_t timer_pairs[timer_samples];
    for (size_t i = 0u; i < timer_samples; ++i) {
      const double begin = now();
      const double elapsed = now() - begin;
      timer_pairs[i] = elapsed <= 0.0 ? 0u : (uint64_t)(elapsed * 1e9);
    }
    qsort(timer_pairs, timer_samples, sizeof(*timer_pairs), uint64_compare);
    r.latency_timer_p50_us =
        latency_percentile_us(timer_pairs, timer_samples, 50u);
    r.latency_timer_p99_us =
        latency_percentile_us(timer_pairs, timer_samples, 99u);
  }
  if (operation_error == BCF_OK) {
    for (unsigned worker_index = 0u; worker_index < o->threads;
         ++worker_index) {
      const bcf_benchmark_pmu_result_t *worker_pmu = &w[worker_index].pmu_result;
      if (worker_pmu->count == 0u)
        continue;
      if (r.pmu.count == 0u) {
        r.pmu.count = worker_pmu->count;
        for (size_t event = 0u; event < worker_pmu->count; ++event)
          r.pmu.names[event] = worker_pmu->names[event];
      }
      if (r.pmu.count != worker_pmu->count)
        exit(2);
      for (size_t event = 0u; event < worker_pmu->count; ++event) {
        if (strcmp(r.pmu.names[event], worker_pmu->names[event]) != 0 ||
            UINT64_MAX - r.pmu.values[event] < worker_pmu->values[event])
          exit(2);
        r.pmu.values[event] += worker_pmu->values[event];
      }
    }
  }
  for (unsigned i = 0; i < started; ++i)
    free(w[i].latencies);
  free(query_schedule);
  free(delete_schedule);
  free(insert_keys);
  free(lookup_keys);
  free(compact_cpus);
  free(w);
  free(t);
  capture_final_info(v, f, &r);
  v->destroy(f);
  return r;
}

static void concurrent(const variant_t *v, const options_t *o,
                       bench_operation_t operation) {
  result_t *runs = array_calloc(o->trials, sizeof(*runs));
  if (runs == NULL)
    exit(2);
  size_t successful = 0u;
  for (size_t trial = 0; trial < o->trials; ++trial) {
    options_t one = benchmark_trial_options(o, trial);
    runs[trial] = concurrent_once(v, &one, operation);
    runs[trial].trials = 1;
    runs[trial].trial = trial + 1u;
    runs[trial].seed = one.seed;
    runs[trial].statistic = "trial";
    emit(o, &runs[trial]);
    if (runs[trial].operation_error == BCF_OK)
      runs[successful++] = runs[trial];
  }
  if (o->trials > 1u && successful != 0u) {
    emit_repeated_summary(o, runs, successful, o->trials,
                          o->trials - successful);
  } else if (o->trials > 1u) {
    result_t summary = runs[0];
    summary.trial = 0u;
    summary.trials = o->trials;
    summary.statistic = "summary";
    summary.censored_trials = o->trials;
    emit(o, &summary);
  }
  free(runs);
}
/* Inspect dispatch and instrumentation in the binary we will actually time. */
static void print_build_info(void) {
  printf("bcf_build dispatch=");
#if defined(BCF_AARCH64_SVE_DISPATCH)
  printf("neon sve_front_scan=%u", (unsigned)bcf_aarch64_sve_selected);
#elif defined(BCF_AARCH64_LE_NEON)
  printf("neon sve_front_scan=0");
#else
  const int selected = bcf_runtime_dispatch_get_selected_kernel();
  printf("%s", selected == 2 ? "avx512" : selected == 1 ? "avx2" : "scalar");
#endif
#ifdef DRAUGR_BCF_LOCK_BENCHMARK
  printf(" lock=1");
#else
  printf(" lock=0");
#endif
#ifdef DRAUGR_BCF_GROWTH_BENCHMARK
  printf(" growth=1");
#else
  printf(" growth=0");
#endif
#ifdef DRAUGR_BCF_MERGE_BENCHMARK
  puts(" merge=1");
#else
  puts(" merge=0");
#endif
}

int main(int argc, char **argv) {
  if ((argc == 2 || argc == 3) && !strcmp(argv[1], "--build-info")) {
    if (argc == 3) {
      const int kernel = !strcmp(argv[2], "avx2") ? 1 :
                         !strcmp(argv[2], "avx512") ? 2 : -1;
      if (kernel < 0 || !bcf_runtime_dispatch_select_for_benchmark(kernel)) {
        fprintf(stderr, "requested BCF kernel %s is unavailable\n", argv[2]);
        return 2;
      }
    }
    print_build_info();
    return 0;
  }
  options_t o;
  if (!options(argc, argv, &o)) {
    usage(argv[0]);
    return 2;
  }
  const int requested_kernel = !strcmp(o.kernel, "auto") ? -1 :
                               !strcmp(o.kernel, "scalar") ? 0 :
                               !strcmp(o.kernel, "avx2") ? 1 : 2;
  /* Set the non-atomic, quiescent dispatch seam before filters or workers
   * exist. In concurrent(), workers acquire WORKERS_SETUP from the parent's
   * release store before accessing BCF state, publishing this selection on
   * weakly ordered machines too. Do not reconfigure it with workers live. */
  if (!bcf_runtime_dispatch_select_for_benchmark(requested_kernel)) {
    fprintf(stderr, "requested BCF kernel %s is unavailable\n", o.kernel);
    return 2;
  }
  if (!validate_selected_merge_modes(&o))
    return 2;
  if (!strcmp(o.output, "human"))
    puts("variant workload   op     execution and result");
  const bench_operation_t ops[] = {BCF_BENCH_INSERT, BCF_BENCH_LOOKUP,
                                   BCF_BENCH_DELETE, BCF_BENCH_MIXED,
                                   BCF_BENCH_CHURN};
  const bench_operation_t concurrent_ops[] = {
      BCF_BENCH_INSERT, BCF_BENCH_LOOKUP, BCF_BENCH_DELETE, BCF_BENCH_MIXED,
      BCF_BENCH_CHURN};
  bool emitted = false;
  for (size_t vi = 0; vi < sizeof(variants) / sizeof(*variants); vi++) {
    const variant_t *v = !strcmp(o.interface, "dynamic")
                             ? &managed_variants[vi] : &variants[vi];
    if (!selected(o.variant, v->name))
      continue;
    if (selected(o.workload, "throughput"))
      for (size_t i = 0; i < sizeof(ops) / sizeof(*ops); i++)
        if (selected(o.operation, bench_operation_name(ops[i]))) {
          scalar(v, &o, ops[i]);
          emitted = true;
        }
    if (selected(o.workload, "batch"))
      for (size_t i = 0; i < 3; i++)
        if (selected(o.operation, bench_operation_name(ops[i]))) {
          batch(v, &o, ops[i]);
          emitted = true;
        }
    if (selected(o.workload, "load") &&
        (!strcmp(o.operation, "all") || !strcmp(o.operation, "insert"))) {
      load(v, &o);
      emitted = true;
    }
    if (selected(o.workload, "fpr") &&
        (!strcmp(o.operation, "all") || !strcmp(o.operation, "lookup"))) {
      fpr(v, &o);
      emitted = true;
    }
    if (selected(o.workload, "failure") &&
        (!strcmp(o.operation, "all") || !strcmp(o.operation, "insert"))) {
      failure(v, &o);
      emitted = true;
    }
    if (!v->managed && selected(o.workload, "aging") &&
        (!strcmp(o.operation, "all") || !strcmp(o.operation, "mixed"))) {
      aging(v, &o);
      emitted = true;
    }
    if (selected(o.workload, "enumerate")) {
      enumerate_workload(v, &o);
      emitted = true;
    }
    if (!v->managed && selected(o.workload, "expand")) {
      expand_workload(v, &o);
      emitted = true;
    }
    if (v->managed && !strcmp(o.workload, "growth")) {
      growth_workload(v, &o);
      emitted = true;
    }
    if (selected(o.workload, "merge")) {
      merge_workload(v, &o);
      emitted = true;
    }
    if (!strcmp(o.workload, "count")) {
      count_workload(v, &o);
      emitted = true;
    }
    if (selected(o.workload, "concurrent") && v->concurrent)
      for (size_t i = 0; i < sizeof(concurrent_ops) / sizeof(*concurrent_ops);
           i++)
        if (selected(o.operation, bench_operation_name(concurrent_ops[i]))) {
          concurrent(v, &o, concurrent_ops[i]);
          emitted = true;
        }
  }
  if (!emitted) {
    fputs(
        "No benchmark matches the selected workload, variant, and operation.\n",
        stderr);
    return 2;
  }
  return 0;
}
