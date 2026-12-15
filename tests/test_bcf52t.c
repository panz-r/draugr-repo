/*
 * pthread_barrier_t is a POSIX.1-2008 interface.  Request its declaration
 * before every system header when this C11/POSIX test is compiled without
 * GNU extensions.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

/* ============================================================================
 * BCF52T Bucket-Local Lock Tests — Config-Derived Fingerprints + Real pthreads
 * ===========================================================================
 *
 * Exercises:
 *   1. cfg-derived key construction (bit-level layout match)
 *   2. Bounded sequential tests (fixed iteration counts, no busy loops)
 *   3. pthread_barrier_t multi-thread start for real concurrency
 *   4. Per-thread stat tracking (insert_ok / insert_full / lookup_hit / ... )
 *   5. Disjoint-key multiset semantics (insert→barrier→lookup→barrier→delete)
 *   6. Front-bucket contention (shared NF_RANGE front buckets, varied m/r)
 *   7. Thread-count scaling {4} → {1,2,4,8} post-validation
 *
 * Time bounds: every loop has a fixed maximum; CTest supplies the outer
 * timeout for native, portable, sanitizer, and race-detector builds.
 * ===========================================================================
 */

#ifdef DRAUGR_BCF_PUBLIC_ONLY
#include "draugr/bcf_filter.h"
enum {
  BCF52T_M = 52,
  BCF52T_FRONT_CAPACITY = 51,
  BCF52T_REM_BITS = 8
};
#else
#include "draugr/bcf_internal.h"
#include "bcf_test_fixtures.h"
#endif
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef DRAUGR_BCF_PUBLIC_ONLY
#ifdef DRAUGR_BCF_TESTING
#error "the production concurrency test must not enable DRAUGR_BCF_TESTING"
#endif
typedef struct {
  const char *name;
  void *(*create)(size_t);
  void (*destroy)(void *);
  bcf_err_t (*insert)(void *, uint64_t);
  bool (*lookup)(void *, uint64_t);
  bcf_err_t (*delete_one)(void *, uint64_t);
  size_t (*batch_insert)(void *, const uint64_t *, size_t);
  uint64_t (*batch_query)(void *, const uint64_t *, size_t);
  size_t (*batch_delete)(void *, const uint64_t *, size_t);
  size_t (*count)(void *);
  bool (*validate)(void *);
  bcf_err_t (*enumerate)(const void *, bcf_fingerprint_fn, void *);
} public_concurrent_api_t;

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

#define DEFINE_X_ENUMERATE_FINGERPRINT_BRIDGE(prefix)                          \
  static bcf_err_t prefix##_enumerate_as_fingerprint(                          \
      const struct prefix##_t *filter, bcf_fingerprint_fn callback,            \
      void *context) {                                                          \
    if (callback == NULL)                                                       \
      return BCF_ERR_INVALID_PARAM;                                             \
    x_fingerprint_enumeration_adapter_t adapter = {.callback = callback,       \
                                                    .context = context};        \
    return prefix##_enumerate(filter, x_enumerate_as_fingerprint, &adapter);   \
  }

DEFINE_X_ENUMERATE_FINGERPRINT_BRIDGE(bcf53x)
DEFINE_X_ENUMERATE_FINGERPRINT_BRIDGE(bcf36x)
DEFINE_X_ENUMERATE_FINGERPRINT_BRIDGE(bcf52tx)
#undef DEFINE_X_ENUMERATE_FINGERPRINT_BRIDGE

/* Keep the public-test operation table uniform while exercising the actual
 * fixed and X insertion signatures. X observation is optional here. */
#define DEFINE_FIXED_PUBLIC_INSERT_ADAPTER(prefix)                            \
  static bcf_err_t prefix##_public_insert(void *p, uint64_t k) {              \
    return prefix##_insert((struct prefix##_t *)p, k);                         \
  }
#define DEFINE_X_PUBLIC_INSERT_ADAPTER(prefix)                                \
  static bcf_err_t prefix##_public_insert(void *p, uint64_t k) {              \
    return prefix##_insert((struct prefix##_t *)p, k, NULL);                   \
  }
DEFINE_FIXED_PUBLIC_INSERT_ADAPTER(bcf53)
DEFINE_FIXED_PUBLIC_INSERT_ADAPTER(bcf36)
DEFINE_FIXED_PUBLIC_INSERT_ADAPTER(bcf52t)
DEFINE_X_PUBLIC_INSERT_ADAPTER(bcf53x)
DEFINE_X_PUBLIC_INSERT_ADAPTER(bcf36x)
DEFINE_X_PUBLIC_INSERT_ADAPTER(bcf52tx)
#undef DEFINE_FIXED_PUBLIC_INSERT_ADAPTER
#undef DEFINE_X_PUBLIC_INSERT_ADAPTER

#define PUBLIC_CONCURRENT_ADAPTER(prefix, enumerate_)                          \
  static void *prefix##_public_create(size_t n) {                              \
    bcf_options_t options = BCF_OPTIONS_INIT(n, 0u);                           \
    return prefix##_create(&options, NULL);                                   \
  }                                                                          \
  static void prefix##_public_destroy(void *p) { prefix##_destroy(p); }        \
  static bool prefix##_public_lookup(void *p, uint64_t k) {                    \
    return prefix##_lookup(p, k);                                              \
  }                                                                            \
  static bcf_err_t prefix##_public_delete(void *p, uint64_t k) {               \
    return prefix##_delete(p, k);                                              \
  }                                                                            \
  static size_t prefix##_public_batch_insert(void *p, const uint64_t *k,       \
                                             size_t n) {                       \
    return prefix##_batch_insert(p, k, n).completed;                           \
  }                                                                            \
  static uint64_t prefix##_public_batch_query(void *p,                         \
                                              const uint64_t *k, size_t n) {   \
    return prefix##_batch_query(p, k, n);                                      \
  }                                                                            \
  static size_t prefix##_public_batch_delete(void *p, const uint64_t *k,       \
                                             size_t n) {                       \
    return prefix##_batch_delete(p, k, n).completed;                           \
  }                                                                            \
  static size_t prefix##_public_count(void *p) {                               \
    return prefix##_count(p);                                                  \
  }                                                                            \
  static bool prefix##_public_validate(void *p) {                              \
    return prefix##_validate(p);                                               \
  }                                                                            \
  static bcf_err_t prefix##_public_enumerate(const void *p,                    \
                                             bcf_fingerprint_fn fn, void *c) { \
    return enumerate_(p, fn, c);                                               \
  }

PUBLIC_CONCURRENT_ADAPTER(bcf53, bcf53_enumerate)
PUBLIC_CONCURRENT_ADAPTER(bcf36, bcf36_enumerate)
PUBLIC_CONCURRENT_ADAPTER(bcf52t, bcf52t_enumerate)
PUBLIC_CONCURRENT_ADAPTER(bcf53x, bcf53x_enumerate_as_fingerprint)
PUBLIC_CONCURRENT_ADAPTER(bcf36x, bcf36x_enumerate_as_fingerprint)
PUBLIC_CONCURRENT_ADAPTER(bcf52tx, bcf52tx_enumerate_as_fingerprint)

enum { PUBLIC_THREADS = 4, PUBLIC_KEYS_PER_THREAD = 32 };

typedef struct {
  const public_concurrent_api_t *api;
  void *filter;
  pthread_barrier_t *barrier;
  const uint64_t *keys;
  bool batch;
  int error;
} public_worker_t;

static void public_barrier(pthread_barrier_t *barrier) {
  int status = pthread_barrier_wait(barrier);
  assert(status == 0 || status == PTHREAD_BARRIER_SERIAL_THREAD);
}

static void *public_worker(void *opaque) {
  public_worker_t *worker = opaque;
  const size_t n = PUBLIC_KEYS_PER_THREAD;
  if (worker->batch) {
    if (worker->api->batch_insert(worker->filter, worker->keys, n) != n)
      worker->error = 1;
  } else {
    for (size_t i = 0u; i < n; ++i)
      if (worker->api->insert(worker->filter, worker->keys[i]) != BCF_OK)
        worker->error = 1;
  }
  public_barrier(worker->barrier);
  public_barrier(worker->barrier);

  if (worker->batch) {
    uint64_t expected = (UINT64_C(1) << n) - 1u;
    if (worker->api->batch_query(worker->filter, worker->keys, n) != expected)
      worker->error = 1;
  } else {
    for (size_t i = 0u; i < n; ++i)
      if (!worker->api->lookup(worker->filter, worker->keys[i]))
        worker->error = 1;
  }
  public_barrier(worker->barrier);
  public_barrier(worker->barrier);

  if (worker->batch) {
    if (worker->api->batch_delete(worker->filter, worker->keys, n) != n)
      worker->error = 1;
  } else {
    for (size_t i = 0u; i < n; ++i)
      if (worker->api->delete_one(worker->filter, worker->keys[i]) != BCF_OK)
        worker->error = 1;
  }
  public_barrier(worker->barrier);
  return NULL;
}

static bool public_count_record(uint64_t fingerprint, void *opaque) {
  (void)fingerprint;
  (*(size_t *)opaque)++;
  return true;
}

static uint64_t public_mix(uint64_t value) {
  value ^= value >> 30u;
  value *= UINT64_C(0xbf58476d1ce4e5b9);
  value ^= value >> 27u;
  value *= UINT64_C(0x94d049bb133111eb);
  return value ^ (value >> 31u);
}

static void run_public_concurrent(const public_concurrent_api_t *api,
                                  bool batch, bool contention) {
  uint64_t keys[PUBLIC_THREADS * PUBLIC_KEYS_PER_THREAD];
  void *filter = api->create(64u);
  assert(filter != NULL);
  for (size_t i = 0u; i < sizeof(keys) / sizeof(*keys); ++i) {
    if (contention) {
      uint64_t front = i % 4u;
      uint64_t mini = (i / 4u) % BCF52T_M;
      uint64_t remainder = (17u * i + 3u) & 255u;
      keys[i] = ((front * BCF52T_M + mini) << BCF52T_REM_BITS) | remainder;
    } else {
      keys[i] = public_mix(i + UINT64_C(0x9e3779b97f4a7c15));
    }
  }

  pthread_barrier_t barrier;
  assert(pthread_barrier_init(&barrier, NULL, PUBLIC_THREADS + 1u) == 0);
  pthread_t threads[PUBLIC_THREADS];
  public_worker_t workers[PUBLIC_THREADS];
  for (size_t thread = 0u; thread < PUBLIC_THREADS; ++thread) {
    workers[thread] =
        (public_worker_t){.api = api,
                          .filter = filter,
                          .barrier = &barrier,
                          .keys = keys + thread * PUBLIC_KEYS_PER_THREAD,
                          .batch = batch,
                          .error = 0};
    assert(pthread_create(&threads[thread], NULL, public_worker,
                          &workers[thread]) == 0);
  }

  public_barrier(&barrier);
  assert(api->count(filter) == sizeof(keys) / sizeof(*keys));
  assert(api->validate(filter));
  size_t enumerated = 0u;
  assert(api->enumerate(filter, public_count_record, &enumerated) == BCF_OK);
  assert(enumerated == sizeof(keys) / sizeof(*keys));
  public_barrier(&barrier);
  public_barrier(&barrier);
  for (size_t thread = 0u; thread < PUBLIC_THREADS; ++thread)
    assert(workers[thread].error == 0);
  public_barrier(&barrier);
  public_barrier(&barrier);
  for (size_t thread = 0u; thread < PUBLIC_THREADS; ++thread) {
    assert(pthread_join(threads[thread], NULL) == 0);
    assert(workers[thread].error == 0);
  }
  assert(api->count(filter) == 0u && api->validate(filter));
  assert(pthread_barrier_destroy(&barrier) == 0);
  api->destroy(filter);
}

typedef struct {
  const public_concurrent_api_t *api;
  pthread_barrier_t *barrier;
  size_t ordinal;
} constructor_worker_t;

static void *constructor_worker(void *opaque) {
  constructor_worker_t *worker = opaque;
  public_barrier(worker->barrier);
  void *filter = worker->api->create(32u);
  assert(filter != NULL);
  uint64_t key = public_mix(worker->ordinal + 1u);
  assert(worker->api->insert(filter, key) == BCF_OK);
  assert(worker->api->lookup(filter, key));
  assert(worker->api->delete_one(filter, key) == BCF_OK);
  assert(worker->api->count(filter) == 0u && worker->api->validate(filter));
  worker->api->destroy(filter);
  return NULL;
}

static void run_constructor_race(const public_concurrent_api_t *api) {
  enum { THREADS = 32 };
  pthread_barrier_t barrier;
  pthread_t threads[THREADS];
  constructor_worker_t workers[THREADS];
  assert(pthread_barrier_init(&barrier, NULL, THREADS + 1u) == 0);
  for (size_t i = 0u; i < THREADS; ++i) {
    workers[i] =
        (constructor_worker_t){.api = api, .barrier = &barrier, .ordinal = i};
    assert(pthread_create(&threads[i], NULL, constructor_worker, &workers[i]) ==
           0);
  }
  public_barrier(&barrier);
  for (size_t i = 0u; i < THREADS; ++i)
    assert(pthread_join(threads[i], NULL) == 0);
  assert(pthread_barrier_destroy(&barrier) == 0);
}

#include "bcf_public_concurrency.h"

int bcf_public_concurrency(const char *race_variant) {
  static const public_concurrent_api_t all_variants[] = {
      {"BCF53", bcf53_public_create, bcf53_public_destroy, bcf53_public_insert,
       bcf53_public_lookup, bcf53_public_delete, bcf53_public_batch_insert,
       bcf53_public_batch_query, bcf53_public_batch_delete, bcf53_public_count,
       bcf53_public_validate, bcf53_public_enumerate},
      {"BCF36", bcf36_public_create, bcf36_public_destroy, bcf36_public_insert,
       bcf36_public_lookup, bcf36_public_delete, bcf36_public_batch_insert,
       bcf36_public_batch_query, bcf36_public_batch_delete, bcf36_public_count,
       bcf36_public_validate, bcf36_public_enumerate},
      {"BCF52T", bcf52t_public_create, bcf52t_public_destroy,
       bcf52t_public_insert, bcf52t_public_lookup, bcf52t_public_delete,
       bcf52t_public_batch_insert, bcf52t_public_batch_query,
       bcf52t_public_batch_delete, bcf52t_public_count, bcf52t_public_validate,
       bcf52t_public_enumerate},
      {"BCF53X", bcf53x_public_create, bcf53x_public_destroy,
       bcf53x_public_insert, bcf53x_public_lookup, bcf53x_public_delete,
       bcf53x_public_batch_insert, bcf53x_public_batch_query,
       bcf53x_public_batch_delete, bcf53x_public_count, bcf53x_public_validate,
       bcf53x_public_enumerate},
      {"BCF36X", bcf36x_public_create, bcf36x_public_destroy,
       bcf36x_public_insert, bcf36x_public_lookup, bcf36x_public_delete,
       bcf36x_public_batch_insert, bcf36x_public_batch_query,
       bcf36x_public_batch_delete, bcf36x_public_count, bcf36x_public_validate,
       bcf36x_public_enumerate},
      {"BCF52TX", bcf52tx_public_create, bcf52tx_public_destroy,
       bcf52tx_public_insert, bcf52tx_public_lookup, bcf52tx_public_delete,
       bcf52tx_public_batch_insert, bcf52tx_public_batch_query,
       bcf52tx_public_batch_delete, bcf52tx_public_count,
       bcf52tx_public_validate, bcf52tx_public_enumerate}};
  if (race_variant) {
    for (size_t variant = 0u;
         variant < sizeof(all_variants) / sizeof(*all_variants); ++variant)
      if (strcmp(race_variant, all_variants[variant].name) == 0) {
        run_constructor_race(&all_variants[variant]);
        return 0;
      }
    fprintf(stderr, "unknown BCF constructor-race variant: %s\n", race_variant);
    return 2;
  }
  const size_t concurrent_variants[] = {2u, 5u};
  for (size_t selected = 0u;
       selected < sizeof(concurrent_variants) / sizeof(concurrent_variants[0]);
       ++selected) {
    size_t variant = concurrent_variants[selected];
    for (uint32_t batch = 0u; batch < 2u; ++batch)
      for (uint32_t contention = 0u; contention < 2u; ++contention)
        run_public_concurrent(&all_variants[variant], batch != 0u,
                              contention != 0u);
  }
  return 0;
}

#ifndef DRAUGR_BCF_PUBLIC_CONCURRENCY
int main(int argc, char **argv) {
  if (argc == 3 && !strcmp(argv[1], "--constructor-race"))
    return bcf_public_concurrency(argv[2]);
  if (argc == 1 || (argc == 2 && !strcmp(argv[1], "--sanitizer-concurrency")))
    return bcf_public_concurrency(NULL);
  return 2;
}
#endif

#else

/* ---- Compile-time constants ---- */
#define NB 256             /* number of front buckets (moderate) */
#define NKEYS_SEQ (NB * 4) /* total unique keys per batch (~1K) */
#define OPS_PER_SEQ 800    /* bounded ops per sequential phase */
#define CONTENTION_NF 8    /* small set of front buckets */
#define PTHREAD_N 4        /* initial pthread thread count */

/* ---- Test status counters ---- */
static int g_pass = 0, g_fail = 0;

#define TEST_ASSERT(expr, msg)                                                 \
  do {                                                                         \
    if (!(expr)) {                                                             \
      fprintf(stderr, "FAIL [%s] %s L%d\n", __func__, msg, __LINE__);          \
      g_fail++;                                                                \
    } else {                                                                   \
      g_pass++;                                                                \
    }                                                                          \
  } while (0)

#define PTHREAD_REQUIRE(call, msg)                                             \
  do {                                                                         \
    int pthread_status_ = (call);                                              \
    if (pthread_status_ != 0) {                                                \
      fprintf(stderr, "FATAL [%s] %s: pthread status=%d L%d\n", __func__, msg, \
              pthread_status_, __LINE__);                                      \
      abort();                                                                 \
    }                                                                          \
    g_pass++;                                                                  \
  } while (0)

static void barrier_wait_required(pthread_barrier_t *barrier) {
  int status = pthread_barrier_wait(barrier);
  if (status != 0 && status != PTHREAD_BARRIER_SERIAL_THREAD)
    abort();
}

/* ==========================================================================
 * Config-derived mixed-radix key construction helper
 * ==========================================================================
 * fingerprint = ((f * minibuckets + m) << rem_bits) | r
 * where f ∈ [0, num_front_buckets), m ∈ [0, M), r ∈ [0, 2^rem_bits)
 * ========================================================================== */

/* Build a valid fingerprint from its (f, m, r) components */
static inline uint64_t make_fp(uint32_t f, uint32_t m, uint32_t r,
                               const bcf_config_t *cfg) {
  return (((uint64_t)f * cfg->minibuckets + m) << cfg->rem_bits) | r;
}

/* Decompose a fingerprint back to (f, m, r) — guarantees exact round-trip */
/* These white-box fixtures retain a core pointer for geometry assertions, but
 * every core belongs to a real managed handle (including its admission gate).
 * Never use this conversion on a standalone configured core allocation. */
static struct bcf52t_t *fixture_owner(bcf_filter_t *core) {
  _Static_assert(offsetof(struct bcf52t_t, state) == 0u &&
                     offsetof(bcf_fixed_state_t, core) == 0u,
                 "fixture core is the first handle member");
  return (struct bcf52t_t *)(void *)core;
}

static inline uint32_t decomp_f(const bcf_filter_t *bf, uint64_t fp) {
  return (uint32_t)(((fp >> bf->cfg.rem_bits) / bf->cfg.minibuckets) %
                    bf->num_front_buckets);
}
static inline uint32_t decomp_m(const bcf_filter_t *bf, uint64_t fp) {
  return (uint32_t)((fp >> bf->cfg.rem_bits) % bf->cfg.minibuckets);
}
static inline uint32_t decomp_r(const bcf_filter_t *bf, uint64_t fp) {
  return (uint32_t)(fp & ((1ULL << bf->cfg.rem_bits) - 1));
}

static bool verify_roundtrip(const bcf_filter_t *bf, uint64_t fp,
                             uint32_t exp_f, uint32_t exp_m, uint32_t exp_r) {
  return decomp_f(bf, fp) == exp_f && decomp_m(bf, fp) == exp_m &&
         decomp_r(bf, fp) == exp_r;
}

static void test_fixed_query_scalar_equivalence(bcf_filter_t *bf) {
  static const uint32_t remainders[] = {0u, 1u, 63u, 127u, 254u, 255u};
  const uint32_t front = 7u;

  TEST_ASSERT(bcf_internal_configured_reset(bf) == BCF_OK,
              "reset before empty query equivalence");
  for (uint32_t m = 0; m < BCF52T_M; ++m) {
    for (size_t ri = 0; ri < sizeof(remainders) / sizeof(remainders[0]); ++ri) {
      uint64_t fp = make_fp(front, m, remainders[ri], &bf->cfg);
      TEST_ASSERT(bcf52t_lookup(fixture_owner(bf), fp) ==
                      bcf_test_bcf52t_lookup_scalar(bf, fp),
                  "empty optimized/scalar query equivalence");
    }
  }

  /* Fill one front bucket through every prefix boundary, then overflow its
   * largest mini-bucket so equivalence also covers both backyard choices. */
  for (uint32_t i = 0; i < BCF52T_FRONT_CAPACITY + 8u; ++i) {
    uint32_t m = i < BCF52T_FRONT_CAPACITY ? i : BCF52T_M - 1u;
    uint32_t r = (17u * i + 3u) & 255u;
    TEST_ASSERT(bcf52t_insert(fixture_owner(bf), make_fp(front, m, r, &bf->cfg)) ==
                    BCF_OK,
                "query equivalence fixture insertion");
  }
  for (uint32_t m = 0; m < BCF52T_M; ++m) {
    for (uint32_t r = 0; r < 256u; ++r) {
      uint64_t fp = make_fp(front, m, r, &bf->cfg);
      TEST_ASSERT(bcf52t_lookup(fixture_owner(bf), fp) ==
                      bcf_test_bcf52t_lookup_scalar(bf, fp),
                  "full optimized/scalar query equivalence");
    }
  }
  TEST_ASSERT(bcf_filter_validate(bf),
              "query equivalence fixture remains valid");
}

/* Generate nk distinct (f,m,r) triples spread across front & mini-buckets. */
static void gen_keys(uint64_t *k, size_t nk, const bcf_config_t *cfg) {
  uint32_t nb = (uint32_t)cfg->num_front_buckets;
  uint32_t rem_max = 1u << cfg->rem_bits;
  uint32_t M = cfg->minibuckets;

  for (size_t i = 0; i < nk; i++) {
    k[i] = make_fp((uint32_t)(i % nb), (uint32_t)(i / nb) % M,
                   (uint32_t)(i % rem_max), cfg);
  }
}

/* Contention keys: all threads target a small set of front buckets but
 * use different (m, r) pairs to exercise concurrent lock paths. */
static void gen_contention_keys(uint64_t *k, size_t nk, const bcf_config_t *cfg,
                                uint32_t nf_range) {
  uint32_t rem_max = 1u << cfg->rem_bits;
  uint32_t M = cfg->minibuckets;

  for (size_t i = 0; i < nk; i++) {
    k[i] = make_fp((uint32_t)(i % nf_range), (uint32_t)(i / nf_range) % M,
                   (uint32_t)(i % rem_max), cfg);
  }
}

/* ==========================================================================
 * Helpers
 * ========================================================================== */
static void
print_thread_summary(const char *label, int ins_ok, int insert_full,
                     int successful_hits,   /* hits among inserted keys */
                     int successful_misses, /* false negatives */
                     int delete_ok,         /* deleted successfully */
                     int unexpected_err) {
  printf("    %-32s ins=%d full=%d shits=%d smisses=%d del=%d err=%d\n", label,
         ins_ok, insert_full, successful_hits, successful_misses, delete_ok,
         unexpected_err);
}

typedef struct {
  struct bcf52t_t *bf;
  pthread_barrier_t *barrier;
  uint64_t key;
  size_t operations;
  bool deleting;
  size_t succeeded;
} alias_worker_ctx_t;

static void *alias_worker(void *arg) {
  alias_worker_ctx_t *ctx = arg;
  barrier_wait_required(ctx->barrier);
  for (size_t i = 0; i < ctx->operations; ++i) {
    bcf_err_t err = ctx->deleting ? bcf52t_delete(ctx->bf, ctx->key)
                                  : bcf52t_insert(ctx->bf, ctx->key);
    ctx->succeeded += err == BCF_OK;
  }
  return NULL;
}

static void test_bcf52t_aliased_back_pair(void) {
  enum { THREADS = 4, PER_THREAD = 16 };
  struct bcf52t_t *bf = bcf52t_fixture_create(1);
  TEST_ASSERT(bf != NULL, "create single-front alias topology");
  if (bf == NULL)
    return;

  const uint64_t key = make_fp(0, 0, 0x5a, &bcf52t_config);
  pthread_t threads[THREADS];
  alias_worker_ctx_t ctx[THREADS];
  pthread_barrier_t barrier;
  PTHREAD_REQUIRE(pthread_barrier_init(&barrier, NULL, THREADS),
                  "initialize alias insert barrier");
  for (size_t t = 0; t < THREADS; ++t) {
    ctx[t] = (alias_worker_ctx_t){bf, &barrier, key, PER_THREAD, false, 0};
    PTHREAD_REQUIRE(pthread_create(&threads[t], NULL, alias_worker, &ctx[t]),
                    "create alias insertion worker");
  }
  size_t inserted = 0;
  for (size_t t = 0; t < THREADS; ++t) {
    PTHREAD_REQUIRE(pthread_join(threads[t], NULL), "join alias insert worker");
    inserted += ctx[t].succeeded;
  }
  PTHREAD_REQUIRE(pthread_barrier_destroy(&barrier),
                  "destroy alias insert barrier");
  TEST_ASSERT(inserted == THREADS * PER_THREAD,
              "all aliased-pair duplicate inserts succeed");
  TEST_ASSERT(bcf52t_count(bf) == inserted, "aliased-pair multiplicity stored");
  TEST_ASSERT(bcf52t_lookup(bf, key), "aliased-pair duplicate lookup");

  PTHREAD_REQUIRE(pthread_barrier_init(&barrier, NULL, THREADS),
                  "initialize alias delete barrier");
  for (size_t t = 0; t < THREADS; ++t) {
    ctx[t] = (alias_worker_ctx_t){bf, &barrier, key, PER_THREAD, true, 0};
    PTHREAD_REQUIRE(pthread_create(&threads[t], NULL, alias_worker, &ctx[t]),
                    "create alias deletion worker");
  }
  size_t deleted = 0;
  for (size_t t = 0; t < THREADS; ++t) {
    PTHREAD_REQUIRE(pthread_join(threads[t], NULL), "join alias delete worker");
    deleted += ctx[t].succeeded;
  }
  PTHREAD_REQUIRE(pthread_barrier_destroy(&barrier),
                  "destroy alias delete barrier");
  TEST_ASSERT(deleted == inserted, "all aliased-pair duplicates deleted");
  TEST_ASSERT(bcf52t_count(bf) == 0, "aliased-pair filter returned empty");
  TEST_ASSERT(bcf52t_validate(bf), "aliased-pair final validation");
  bcf52t_destroy(bf);
}

typedef struct {
  void *filter;
  bool dynamic_x;
  pthread_barrier_t *barrier;
  const uint64_t *keys;
  size_t count;
  bool deleting;
  size_t succeeded;
} shared_back_worker_ctx_t;

static void *shared_back_worker(void *opaque) {
  shared_back_worker_ctx_t *context = opaque;
  barrier_wait_required(context->barrier);
  for (size_t i = 0u; i < context->count; ++i) {
    bcf_err_t status = context->deleting
                           ? (context->dynamic_x
                                  ? bcf52tx_delete(context->filter,
                                                  context->keys[i])
                                  : bcf52t_delete(context->filter,
                                                 context->keys[i]))
                           : (context->dynamic_x
                                  ? bcf52tx_insert(context->filter,
                                                  context->keys[i], NULL)
                                  : bcf52t_insert(context->filter,
                                                 context->keys[i]));
    context->succeeded += status == BCF_OK;
  }
  return NULL;
}

/* Two different front buckets whose candidate pairs overlap in opposite
 * orientations contend on one real backyard lock while retaining independent
 * front locks.  This is the topology most likely to expose inconsistent lock
 * ordering or accidentally front-scoped backyard synchronization. */
static void test_distinct_fronts_shared_backyard(void) {
  enum { FRONT_BUCKETS = 64, PER_FRONT = BCF52T_FRONT_CAPACITY + 8 };
  struct bcf52t_t *mapping_filter = bcf52t_fixture_create(FRONT_BUCKETS);
  TEST_ASSERT(mapping_filter != NULL, "create shared-backyard mapping filter");
  if (mapping_filter == NULL)
    return;
  const bcf_filter_t *core = bcf52t_internal_core_const(mapping_filter);
  uint32_t first = UINT32_MAX, second = UINT32_MAX;
  for (uint32_t f0 = 0u; f0 < FRONT_BUCKETS && first == UINT32_MAX; ++f0) {
    uint32_t a0, a1, ac0, ac1;
    bcf_frontyard_to_backyard_hash(&core->cfg, f0, core->scale, &a0, &a1,
                                   &ac0, &ac1);
    for (uint32_t f1 = f0 + 1u; f1 < FRONT_BUCKETS; ++f1) {
      uint32_t b0, b1, bc0, bc1;
      bcf_frontyard_to_backyard_hash(&core->cfg, f1, core->scale, &b0, &b1,
                                     &bc0, &bc1);
      if (a0 == b1 || a1 == b0) {
        first = f0;
        second = f1;
        break;
      }
    }
  }
  bcf52t_destroy(mapping_filter);
  TEST_ASSERT(first != UINT32_MAX,
              "find distinct fronts with cross-choice backyard overlap");
  if (first == UINT32_MAX)
    return;

  uint64_t keys[2][PER_FRONT];
  for (size_t side = 0u; side < 2u; ++side) {
    uint32_t front = side == 0u ? first : second;
    for (size_t i = 0u; i < PER_FRONT; ++i)
      keys[side][i] = make_fp(front, (uint32_t)(i % BCF52T_M),
                              (uint32_t)((i * 37u + side * 101u) & 255u),
                              &bcf52t_config);
  }

  for (uint32_t dynamic_x = 0u; dynamic_x <= 1u; ++dynamic_x) {
    void *filter = dynamic_x ? (void *)bcf52tx_fixture_create(FRONT_BUCKETS)
                             : (void *)bcf52t_fixture_create(FRONT_BUCKETS);
    TEST_ASSERT(filter != NULL, "create shared-backyard contention filter");
    if (filter == NULL)
      continue;
    pthread_barrier_t barrier;
    pthread_t threads[2];
    shared_back_worker_ctx_t workers[2];
    PTHREAD_REQUIRE(pthread_barrier_init(&barrier, NULL, 2u),
                    "initialize shared-backyard barrier");
    for (size_t side = 0u; side < 2u; ++side) {
      workers[side] = (shared_back_worker_ctx_t){
          .filter = filter,
          .dynamic_x = dynamic_x != 0u,
          .barrier = &barrier,
          .keys = keys[side],
          .count = PER_FRONT,
      };
      PTHREAD_REQUIRE(pthread_create(&threads[side], NULL, shared_back_worker,
                                     &workers[side]),
                      "start shared-backyard insert worker");
    }
    for (size_t side = 0u; side < 2u; ++side) {
      PTHREAD_REQUIRE(pthread_join(threads[side], NULL),
                      "join shared-backyard insert worker");
      TEST_ASSERT(workers[side].succeeded == PER_FRONT,
                  "shared-backyard insertions succeed");
      for (size_t i = 0u; i < PER_FRONT; ++i)
        TEST_ASSERT(dynamic_x ? bcf52tx_lookup(filter, keys[side][i])
                              : bcf52t_lookup(filter, keys[side][i]),
                    "shared-backyard inserted key remains visible");
    }
    TEST_ASSERT(dynamic_x ? bcf52tx_count(filter) == 2u * PER_FRONT
                          : bcf52t_count(filter) == 2u * PER_FRONT,
                "shared-backyard count after insertion");

    for (size_t side = 0u; side < 2u; ++side) {
      workers[side].deleting = true;
      workers[side].succeeded = 0u;
      PTHREAD_REQUIRE(pthread_create(&threads[side], NULL, shared_back_worker,
                                     &workers[side]),
                      "start shared-backyard delete worker");
    }
    for (size_t side = 0u; side < 2u; ++side) {
      PTHREAD_REQUIRE(pthread_join(threads[side], NULL),
                      "join shared-backyard delete worker");
      TEST_ASSERT(workers[side].succeeded == PER_FRONT,
                  "shared-backyard deletions succeed");
    }
    PTHREAD_REQUIRE(pthread_barrier_destroy(&barrier),
                    "destroy shared-backyard barrier");
    TEST_ASSERT(dynamic_x ? bcf52tx_count(filter) == 0u
                          : bcf52t_count(filter) == 0u,
                "shared-backyard filter returns empty");
    TEST_ASSERT(dynamic_x ? bcf52tx_validate(filter) : bcf52t_validate(filter),
                "shared-backyard final validation");
    if (dynamic_x)
      bcf52tx_destroy(filter);
    else
      bcf52t_destroy(filter);
  }
}

typedef struct {
  pthread_mutex_t mutex;
  pthread_cond_t condition;
  bool writer_stopped;
  bool release_writer;
  bool writer_held_backyards;
  bcf_test_schedule_operation_t operation;
} deterministic_gate_t;

static void deterministic_schedule_hook(
    bcf_test_schedule_operation_t operation, bcf_test_schedule_phase_t phase,
    bool dynamic_x, uint32_t front, uint32_t back_low, uint32_t back_high,
    uint32_t thread_tag, void *opaque) {
  (void)dynamic_x;
  (void)front;
  (void)back_low;
  (void)back_high;
  deterministic_gate_t *gate = opaque;
  if (thread_tag != 1u || operation != gate->operation ||
      phase != BCF_TEST_SCHEDULE_BEFORE_UNLOCK)
    return;
  assert(pthread_mutex_lock(&gate->mutex) == 0);
  gate->writer_stopped = true;
  gate->writer_held_backyards = back_low != UINT32_MAX;
  assert(pthread_cond_broadcast(&gate->condition) == 0);
  while (!gate->release_writer)
    assert(pthread_cond_wait(&gate->condition, &gate->mutex) == 0);
  assert(pthread_mutex_unlock(&gate->mutex) == 0);
}

typedef struct {
  void *filter;
  uint64_t key;
  bool dynamic_x;
  uint32_t tag;
  _Atomic bool started;
  _Atomic bool finished;
  int result;
} deterministic_call_t;

static void *deterministic_insert_worker(void *opaque) {
  deterministic_call_t *call = opaque;
  bcf_test_schedule_set_thread_tag(call->tag);
  atomic_store_explicit(&call->started, true, memory_order_release);
  call->result = (int)(call->dynamic_x
                            ? bcf52tx_insert(call->filter, call->key, NULL)
                            : bcf52t_insert(call->filter, call->key));
  atomic_store_explicit(&call->finished, true, memory_order_release);
  return NULL;
}

static void *deterministic_lookup_worker(void *opaque) {
  deterministic_call_t *call = opaque;
  bcf_test_schedule_set_thread_tag(call->tag);
  atomic_store_explicit(&call->started, true, memory_order_release);
  call->result = call->dynamic_x ? bcf52tx_lookup(call->filter, call->key)
                                : bcf52t_lookup(call->filter, call->key);
  atomic_store_explicit(&call->finished, true, memory_order_release);
  return NULL;
}

static void *deterministic_delete_worker(void *opaque) {
  deterministic_call_t *call = opaque;
  bcf_test_schedule_set_thread_tag(call->tag);
  atomic_store_explicit(&call->started, true, memory_order_release);
  call->result = (int)(call->dynamic_x
                            ? bcf52tx_delete(call->filter, call->key)
                            : bcf52t_delete(call->filter, call->key));
  atomic_store_explicit(&call->finished, true, memory_order_release);
  return NULL;
}

/* Stop an insertion after its payload commit but before releasing its bucket
 * locks.  A lookup started in that interval must not observe an intermediate
 * state and must see the committed record after acquiring the lock. */
static void test_deterministic_commit_visibility(void) {
  for (uint32_t dynamic_x = 0u; dynamic_x <= 1u; ++dynamic_x) {
    for (uint32_t pressured = 0u; pressured <= 1u; ++pressured) {
    void *filter = dynamic_x ? (void *)bcf52tx_fixture_create(8u)
                             : (void *)bcf52t_fixture_create(8u);
    TEST_ASSERT(filter != NULL, "create deterministic schedule filter");
    if (filter == NULL)
      continue;
    uint32_t front_capacity = BCF52T_FRONT_CAPACITY;
    if (dynamic_x) {
      bcf_x_test_layout_t layout;
      assert(bcf_x_test_layout(bcf_test_bcf52tx_table(filter), &layout));
      front_capacity = layout.front_capacity;
    }
    if (pressured)
      for (uint32_t i = 0u; i < front_capacity; ++i)
        assert((dynamic_x ? bcf52tx_insert(filter,
                                          make_fp(3u, i % BCF52T_M,
                                                  (i * 37u) & 255u,
                                                  &bcf52t_config), NULL)
                          : bcf52t_insert(filter,
                                         make_fp(3u, i % BCF52T_M,
                                                 (i * 37u) & 255u,
                                                 &bcf52t_config))) == BCF_OK);
    uint64_t key = make_fp(3u, front_capacity % BCF52T_M,
                           (front_capacity * 37u + 1u) & 255u,
                           &bcf52t_config);
    deterministic_gate_t gate = {.mutex = PTHREAD_MUTEX_INITIALIZER,
                                 .condition = PTHREAD_COND_INITIALIZER};
    deterministic_call_t writer = {.filter = filter,
                                   .key = key,
                                   .dynamic_x = dynamic_x != 0u,
                                   .tag = 1u};
    deterministic_call_t reader = {.filter = filter,
                                   .key = key,
                                   .dynamic_x = dynamic_x != 0u,
                                   .tag = 2u};
    pthread_t writer_thread, reader_thread;
    bcf_test_schedule_install(deterministic_schedule_hook, &gate);
    PTHREAD_REQUIRE(pthread_create(&writer_thread, NULL,
                                   deterministic_insert_worker, &writer),
                    "start scheduled writer");
    PTHREAD_REQUIRE(pthread_mutex_lock(&gate.mutex), "lock main schedule gate");
    while (!gate.writer_stopped)
      PTHREAD_REQUIRE(pthread_cond_wait(&gate.condition, &gate.mutex),
                      "wait for scheduled writer");
    PTHREAD_REQUIRE(pthread_mutex_unlock(&gate.mutex),
                    "unlock main schedule gate");

    PTHREAD_REQUIRE(pthread_create(&reader_thread, NULL,
                                   deterministic_lookup_worker, &reader),
                    "start scheduled reader");
    while (!atomic_load_explicit(&reader.started, memory_order_acquire))
      sched_yield();
    TEST_ASSERT(!atomic_load_explicit(&reader.finished, memory_order_acquire),
                "reader cannot pass a held front lock");

    PTHREAD_REQUIRE(pthread_mutex_lock(&gate.mutex), "lock writer release");
    gate.release_writer = true;
    PTHREAD_REQUIRE(pthread_cond_broadcast(&gate.condition),
                    "release scheduled writer");
    PTHREAD_REQUIRE(pthread_mutex_unlock(&gate.mutex), "unlock writer release");
    PTHREAD_REQUIRE(pthread_join(writer_thread, NULL), "join scheduled writer");
    PTHREAD_REQUIRE(pthread_join(reader_thread, NULL), "join scheduled reader");
    bcf_test_schedule_remove();
    TEST_ASSERT(writer.result == BCF_OK, "scheduled insertion succeeds");
    TEST_ASSERT(reader.result == 1, "reader observes committed insertion");
    TEST_ASSERT(gate.writer_held_backyards == (pressured != 0u),
                "scheduled pressure selects the expected lock set");
    TEST_ASSERT(dynamic_x ? bcf52tx_validate(filter) : bcf52t_validate(filter),
                "scheduled state validates");
    PTHREAD_REQUIRE(pthread_cond_destroy(&gate.condition),
                    "destroy schedule condition");
    PTHREAD_REQUIRE(pthread_mutex_destroy(&gate.mutex),
                    "destroy schedule mutex");
    if (dynamic_x)
      bcf52tx_destroy(filter);
    else
      bcf52t_destroy(filter);
    }
  }
}

/* A full front makes deletion lock both backyards because removing a front
 * record can promote the least backyard record.  Stop after that mutation and
 * prove a reader cannot observe the deleted record through an intermediate
 * front/back state. */
static void test_deterministic_delete_promotion(void) {
  for (uint32_t dynamic_x = 0u; dynamic_x <= 1u; ++dynamic_x) {
    void *filter = dynamic_x ? (void *)bcf52tx_fixture_create(8u)
                             : (void *)bcf52t_fixture_create(8u);
    assert(filter != NULL);
    uint32_t front_capacity = BCF52T_FRONT_CAPACITY;
    if (dynamic_x) {
      bcf_x_test_layout_t layout;
      assert(bcf_x_test_layout(bcf_test_bcf52tx_table(filter), &layout));
      front_capacity = layout.front_capacity;
    }
    uint64_t keys[BCF52T_FRONT_CAPACITY + 2u];
    assert(front_capacity + 1u <=
           sizeof(keys) / sizeof(keys[0]));
    for (uint32_t i = 0u; i <= front_capacity; ++i) {
      keys[i] = make_fp(3u, i % BCF52T_M, (i * 37u) & 255u,
                        &bcf52t_config);
      assert((dynamic_x ? bcf52tx_insert(filter, keys[i], NULL)
                        : bcf52t_insert(filter, keys[i])) == BCF_OK);
    }

    deterministic_gate_t gate = {
        .mutex = PTHREAD_MUTEX_INITIALIZER,
        .condition = PTHREAD_COND_INITIALIZER,
        .operation = BCF_TEST_SCHEDULE_DELETE};
    deterministic_call_t writer = {.filter = filter,
                                   .key = keys[0],
                                   .dynamic_x = dynamic_x != 0u,
                                   .tag = 1u};
    deterministic_call_t reader = {.filter = filter,
                                   .key = keys[0],
                                   .dynamic_x = dynamic_x != 0u,
                                   .tag = 2u};
    pthread_t writer_thread, reader_thread;
    bcf_test_schedule_install(deterministic_schedule_hook, &gate);
    assert(pthread_create(&writer_thread, NULL, deterministic_delete_worker,
                          &writer) == 0);
    assert(pthread_mutex_lock(&gate.mutex) == 0);
    while (!gate.writer_stopped)
      assert(pthread_cond_wait(&gate.condition, &gate.mutex) == 0);
    assert(pthread_mutex_unlock(&gate.mutex) == 0);
    assert(pthread_create(&reader_thread, NULL, deterministic_lookup_worker,
                          &reader) == 0);
    while (!atomic_load_explicit(&reader.started, memory_order_acquire))
      sched_yield();
    assert(!atomic_load_explicit(&reader.finished, memory_order_acquire));
    assert(pthread_mutex_lock(&gate.mutex) == 0);
    gate.release_writer = true;
    assert(pthread_cond_broadcast(&gate.condition) == 0);
    assert(pthread_mutex_unlock(&gate.mutex) == 0);
    assert(pthread_join(writer_thread, NULL) == 0);
    assert(pthread_join(reader_thread, NULL) == 0);
    bcf_test_schedule_remove();
    assert(writer.result == BCF_OK && reader.result == 0);
    assert(gate.writer_held_backyards);
    assert((dynamic_x ? bcf52tx_count(filter) : bcf52t_count(filter)) ==
           front_capacity);
    assert(dynamic_x ? bcf52tx_validate(filter) : bcf52t_validate(filter));
    assert(pthread_cond_destroy(&gate.condition) == 0);
    assert(pthread_mutex_destroy(&gate.mutex) == 0);
    if (dynamic_x)
      bcf52tx_destroy(filter);
    else
      bcf52t_destroy(filter);
  }
}

typedef enum {
  LOCK_TOPOLOGY_SAME_CHOICE,
  LOCK_TOPOLOGY_CROSS_CHOICE,
  LOCK_TOPOLOGY_REVERSED_PAIR,
  LOCK_TOPOLOGY_DISJOINT,
  LOCK_TOPOLOGY_COUNT,
} lock_topology_t;

typedef struct {
  uint32_t first, second;
  bool found;
} lock_topology_pair_t;

static unsigned shared_backyard_count(const uint32_t a[2],
                                      const uint32_t b[2]) {
  unsigned count = 0u;
  count += a[0] == b[0] || a[0] == b[1];
  count += a[1] != a[0] && (a[1] == b[0] || a[1] == b[1]);
  return count;
}

static void find_lock_topologies(const bcf_filter_t *filter,
                                 lock_topology_pair_t pairs[LOCK_TOPOLOGY_COUNT]) {
  memset(pairs, 0, sizeof(*pairs) * LOCK_TOPOLOGY_COUNT);
  for (uint32_t first = 0u; first < filter->num_front_buckets; ++first) {
    uint32_t a[2], crumbs[2];
    bcf_frontyard_to_backyard_hash(&filter->cfg, first, filter->scale, &a[0],
                                   &a[1], &crumbs[0], &crumbs[1]);
    for (uint32_t second = first + 1u; second < filter->num_front_buckets;
         ++second) {
      uint32_t b[2];
      bcf_frontyard_to_backyard_hash(&filter->cfg, second, filter->scale, &b[0],
                                     &b[1], &crumbs[0], &crumbs[1]);
      unsigned shared = shared_backyard_count(a, b);
      lock_topology_t kind = LOCK_TOPOLOGY_COUNT;
      if (a[0] != a[1] && a[0] == b[1] && a[1] == b[0])
        kind = LOCK_TOPOLOGY_REVERSED_PAIR;
      else if (shared == 0u)
        kind = LOCK_TOPOLOGY_DISJOINT;
      else if (shared == 1u && a[0] != a[1] && b[0] != b[1] &&
               (a[0] == b[0] || a[1] == b[1]))
        kind = LOCK_TOPOLOGY_SAME_CHOICE;
      else if (shared == 1u && a[0] != a[1] && b[0] != b[1] &&
               (a[0] == b[1] || a[1] == b[0]))
        kind = LOCK_TOPOLOGY_CROSS_CHOICE;
      if (kind != LOCK_TOPOLOGY_COUNT && !pairs[kind].found)
        pairs[kind] =
            (lock_topology_pair_t){.first = first, .second = second, .found = true};
    }
  }
}

static uint64_t topology_key(uint32_t front, uint32_t level, size_t ordinal,
                             uint32_t side) {
  uint32_t low_bits = BCF52T_REM_BITS - level;
  uint64_t low_mask = (UINT64_C(1) << low_bits) - 1u;
  uint64_t canonical =
      (((uint64_t)front * BCF52T_M + ordinal % BCF52T_M) << low_bits) |
      ((ordinal * 37u + side * 101u) & low_mask);
  uint64_t alias_period = ((uint64_t)64u * BCF52T_M) << BCF52T_REM_BITS;
  return canonical + alias_period * (ordinal / BCF52T_M + 1u);
}

static void test_lock_topology_matrix(void) {
  static const uint32_t fixed_levels[] = {0u, 3u, 7u};
  static const uint32_t x_levels[] = {0u, 2u, 3u};
  enum { PER_FRONT = BCF52T_FRONT_CAPACITY + 8 };
  for (uint32_t dynamic_x = 0u; dynamic_x <= 1u; ++dynamic_x) {
    const uint32_t *levels = dynamic_x ? x_levels : fixed_levels;
    size_t level_count = dynamic_x ? sizeof(x_levels) / sizeof(x_levels[0])
                                   : sizeof(fixed_levels) / sizeof(fixed_levels[0]);
    for (size_t level_index = 0u; level_index < level_count; ++level_index) {
      uint32_t level = levels[level_index];
      struct bcf52t_t *mapping = bcf52t_fixture_create(64u);
      TEST_ASSERT(mapping != NULL, "create lock-topology mapping filter");
      if (mapping == NULL)
        continue;
      for (uint32_t depth = 0u; depth < level; ++depth) {
        bcf_err_t error = BCF_ERR_INTEGRITY;
        struct bcf52t_t *next = bcf52t_fixture_expand(mapping, &error);
        TEST_ASSERT(next != NULL && error == BCF_OK,
                    "expand lock-topology mapping filter");
        bcf52t_destroy(mapping);
        mapping = next;
      }
      if (mapping == NULL)
        continue;
      lock_topology_pair_t pairs[LOCK_TOPOLOGY_COUNT];
      find_lock_topologies(bcf52t_internal_core_const(mapping), pairs);
      bcf52t_destroy(mapping);
      for (uint32_t topology = 0u; topology < LOCK_TOPOLOGY_COUNT; ++topology) {
        TEST_ASSERT(pairs[topology].found,
                    "required backyard lock topology is realizable");
        if (!pairs[topology].found)
          continue;
        void *filter = dynamic_x ? (void *)bcf52tx_fixture_create(64u)
                                 : (void *)bcf52t_fixture_create(64u);
        for (uint32_t depth = 0u; depth < level && filter != NULL; ++depth) {
          bcf_err_t error = BCF_ERR_INTEGRITY;
          void *next = dynamic_x ? (void *)bcf52tx_fixture_expand(filter, &error)
                                 : (void *)bcf52t_fixture_expand(filter, &error);
          TEST_ASSERT(next != NULL && error == BCF_OK,
                      "expand lock-topology concurrent filter");
          if (dynamic_x)
            bcf52tx_destroy(filter);
          else
            bcf52t_destroy(filter);
          filter = next;
        }
        TEST_ASSERT(filter != NULL, "create lock-topology concurrent filter");
        if (filter == NULL)
          continue;
        uint64_t keys[2][PER_FRONT];
        for (uint32_t side = 0u; side < 2u; ++side) {
          uint32_t front = side == 0u ? pairs[topology].first
                                      : pairs[topology].second;
          for (size_t i = 0u; i < PER_FRONT; ++i)
            keys[side][i] = topology_key(front, level, i, side);
        }
        pthread_barrier_t barrier;
        pthread_t threads[2];
        shared_back_worker_ctx_t workers[2];
        PTHREAD_REQUIRE(pthread_barrier_init(&barrier, NULL, 2u),
                        "initialize lock-topology barrier");
        for (uint32_t side = 0u; side < 2u; ++side) {
          workers[side] = (shared_back_worker_ctx_t){
              .filter = filter,
              .dynamic_x = dynamic_x != 0u,
              .barrier = &barrier,
              .keys = keys[side],
              .count = PER_FRONT,
          };
          PTHREAD_REQUIRE(pthread_create(&threads[side], NULL,
                                         shared_back_worker, &workers[side]),
                          "start lock-topology insert worker");
        }
        for (uint32_t side = 0u; side < 2u; ++side) {
          PTHREAD_REQUIRE(pthread_join(threads[side], NULL),
                          "join lock-topology insert worker");
          TEST_ASSERT(workers[side].succeeded == PER_FRONT,
                      "lock-topology insertions succeed");
        }
        TEST_ASSERT(dynamic_x ? bcf52tx_validate(filter) : bcf52t_validate(filter),
                    "lock-topology insertion validation");
        for (uint32_t side = 0u; side < 2u; ++side) {
          workers[side].deleting = true;
          workers[side].succeeded = 0u;
          PTHREAD_REQUIRE(pthread_create(&threads[side], NULL,
                                         shared_back_worker, &workers[side]),
                          "start lock-topology delete worker");
        }
        for (uint32_t side = 0u; side < 2u; ++side) {
          PTHREAD_REQUIRE(pthread_join(threads[side], NULL),
                          "join lock-topology delete worker");
          TEST_ASSERT(workers[side].succeeded == PER_FRONT,
                      "lock-topology deletions succeed");
        }
        PTHREAD_REQUIRE(pthread_barrier_destroy(&barrier),
                        "destroy lock-topology barrier");
        TEST_ASSERT(dynamic_x ? bcf52tx_count(filter) == 0u
                              : bcf52t_count(filter) == 0u,
                    "lock-topology filter returns empty");
        if (dynamic_x)
          bcf52tx_destroy(filter);
        else
          bcf52t_destroy(filter);
      }
    }
  }
}

typedef enum { HIST_INSERT, HIST_LOOKUP, HIST_DELETE } history_op_t;
typedef struct {
  bcf_err_t (*insert)(void *, uint64_t);
  bool (*lookup)(void *, uint64_t);
  bcf_err_t (*delete_one)(void *, uint64_t);
  size_t (*count)(void *);
} history_ops_t;
typedef struct {
  void *bf;
  const history_ops_t *ops;
  pthread_barrier_t *barrier;
  _Atomic unsigned *clock;
  uint64_t key;
  history_op_t operation;
  unsigned invocation, response;
  int result;
} history_ctx_t;

static void *history_worker(void *argument) {
  history_ctx_t *ctx = argument;
  barrier_wait_required(ctx->barrier);
  ctx->invocation =
      atomic_fetch_add_explicit(ctx->clock, 1, memory_order_relaxed);
  if (ctx->operation == HIST_INSERT)
    ctx->result = (int)ctx->ops->insert(ctx->bf, ctx->key);
  else if (ctx->operation == HIST_DELETE)
    ctx->result = (int)ctx->ops->delete_one(ctx->bf, ctx->key);
  else
    ctx->result = 100 + ctx->ops->lookup(ctx->bf, ctx->key);
  ctx->response =
      atomic_fetch_add_explicit(ctx->clock, 1, memory_order_relaxed);
  return NULL;
}

static int history_model_step(history_op_t operation, size_t *multiplicity) {
  if (operation == HIST_INSERT) {
    ++*multiplicity;
    return BCF_OK;
  }
  if (operation == HIST_DELETE) {
    if (*multiplicity == 0)
      return BCF_ERR_NOT_FOUND;
    --*multiplicity;
    return BCF_OK;
  }
  return 100 + (*multiplicity != 0);
}

static bool history_matches_order(const history_ctx_t history[2],
                                  size_t initial, unsigned first) {
  unsigned second = first ^ 1u;
  size_t multiplicity = initial;
  int first_result =
      history_model_step(history[first].operation, &multiplicity);
  int second_result =
      history_model_step(history[second].operation, &multiplicity);
  return history[first].result == first_result &&
         history[second].result == second_result &&
         history[0].ops->count(history[0].bf) == multiplicity;
}

static bcf_err_t history_bcf52t_insert(void *f, uint64_t k) {
  return bcf52t_insert(f, k);
}
static bool history_bcf52t_lookup(void *f, uint64_t k) {
  return bcf52t_lookup(f, k);
}
static bcf_err_t history_bcf52t_delete(void *f, uint64_t k) {
  return bcf52t_delete(f, k);
}
static size_t history_bcf52t_count(void *f) { return bcf52t_count(f); }
static bcf_err_t history_bcf52tx_insert(void *f, uint64_t k) {
  return bcf52tx_insert(f, k, NULL);
}
static bool history_bcf52tx_lookup(void *f, uint64_t k) {
  return bcf52tx_lookup(f, k);
}
static bcf_err_t history_bcf52tx_delete(void *f, uint64_t k) {
  return bcf52tx_delete(f, k);
}
static size_t history_bcf52tx_count(void *f) { return bcf52tx_count(f); }

static void *history_empty_at_level(bool dynamic_x, unsigned level) {
  void *filter =
      dynamic_x ? (void *)bcf52tx_fixture_create(1u) : (void *)bcf52t_fixture_create(1u);
  for (unsigned depth = 0u; depth < level && filter != NULL; ++depth) {
    bcf_err_t error = BCF_ERR_INTEGRITY;
    void *next = dynamic_x ? (void *)bcf52tx_fixture_expand(filter, &error)
                           : (void *)bcf52t_fixture_expand(filter, &error);
    TEST_ASSERT(next != NULL && error == BCF_OK,
                "expand short-history fixture");
    if (dynamic_x)
      bcf52tx_destroy(filter);
    else
      bcf52t_destroy(filter);
    filter = next;
  }
  return filter;
}

static void test_bcf52t_short_histories(bool dynamic_x) {
  static const struct {
    size_t initial;
    history_op_t first, second;
  } cases[] = {{0, HIST_INSERT, HIST_LOOKUP},
               {1, HIST_DELETE, HIST_LOOKUP},
               {1, HIST_DELETE, HIST_DELETE},
               {0, HIST_INSERT, HIST_DELETE},
               {2, HIST_DELETE, HIST_DELETE}};
  const uint64_t key = make_fp(0, 0, 0x6d, &bcf52t_config);
  static const history_ops_t fixed_ops = {
      history_bcf52t_insert, history_bcf52t_lookup, history_bcf52t_delete,
      history_bcf52t_count};
  static const history_ops_t x_ops = {
      history_bcf52tx_insert, history_bcf52tx_lookup, history_bcf52tx_delete,
      history_bcf52tx_count};
  const history_ops_t *ops = dynamic_x ? &x_ops : &fixed_ops;

  static const unsigned fixed_levels[] = {0u, 1u, 3u, 6u, 7u};
  static const unsigned x_levels[] = {0u, 1u, 2u, 3u};
  const unsigned *levels = dynamic_x ? x_levels : fixed_levels;
  const size_t level_count =
      dynamic_x ? sizeof(x_levels) / sizeof(x_levels[0])
                : sizeof(fixed_levels) / sizeof(fixed_levels[0]);

  for (size_t li = 0u; li < level_count; ++li) {
    for (size_t c = 0; c < sizeof(cases) / sizeof(*cases); ++c) {
      void *bf = history_empty_at_level(dynamic_x, levels[li]);
      TEST_ASSERT(bf != NULL, "short-history filter creation");
      if (bf == NULL)
        continue;
      for (size_t i = 0; i < cases[c].initial; ++i)
        TEST_ASSERT(ops->insert(bf, key) == BCF_OK,
                    "short-history initial insertion");

      pthread_barrier_t barrier;
      PTHREAD_REQUIRE(pthread_barrier_init(&barrier, NULL, 2),
                      "initialize short-history barrier");
      _Atomic unsigned clock = 0;
      history_ctx_t history[2] = {{.bf = bf,
                                   .ops = ops,
                                   .barrier = &barrier,
                                   .clock = &clock,
                                   .key = key,
                                   .operation = cases[c].first},
                                  {.bf = bf,
                                   .ops = ops,
                                   .barrier = &barrier,
                                   .clock = &clock,
                                   .key = key,
                                   .operation = cases[c].second}};
      pthread_t threads[2];
      PTHREAD_REQUIRE(
          pthread_create(&threads[0], NULL, history_worker, &history[0]),
          "short-history first worker");
      PTHREAD_REQUIRE(
          pthread_create(&threads[1], NULL, history_worker, &history[1]),
          "short-history second worker");
      PTHREAD_REQUIRE(pthread_join(threads[0], NULL),
                      "join short-history first worker");
      PTHREAD_REQUIRE(pthread_join(threads[1], NULL),
                      "join short-history second worker");
      PTHREAD_REQUIRE(pthread_barrier_destroy(&barrier),
                      "destroy short-history barrier");

      bool first_allowed = !(history[1].response < history[0].invocation);
      bool second_allowed = !(history[0].response < history[1].invocation);
      bool linearizable =
          (first_allowed &&
           history_matches_order(history, cases[c].initial, 0)) ||
          (second_allowed &&
           history_matches_order(history, cases[c].initial, 1));
      TEST_ASSERT(linearizable,
                  "two-operation history has a legal serialization");
      TEST_ASSERT(dynamic_x ? bcf52tx_validate(bf) : bcf52t_validate(bf),
                  "short-history structural validation");
      if (dynamic_x)
        bcf52tx_destroy(bf);
      else
        bcf52t_destroy(bf);
    }
  }
}

static bool history_precedes(const history_ctx_t history[3], unsigned a,
                             unsigned b) {
  return history[a].response < history[b].invocation;
}

static bool history3_matches_order(const history_ctx_t history[3],
                                   const unsigned order[3], size_t initial_a,
                                   size_t initial_b, size_t unrelated,
                                   uint64_t key_a, uint64_t key_b) {
  size_t multiplicities[2] = {initial_a, initial_b};
  for (unsigned position = 0u; position < 3u; ++position) {
    unsigned current = order[position];
    for (unsigned later = position + 1u; later < 3u; ++later)
      if (history_precedes(history, order[later], current))
        return false;
    unsigned key_index = history[current].key == key_a ? 0u : 1u;
    if (history[current].key != key_a && history[current].key != key_b)
      return false;
    int expected = history_model_step(history[current].operation,
                                      &multiplicities[key_index]);
    if (history[current].result != expected)
      return false;
  }
  return history[0].ops->count(history[0].bf) ==
         unrelated + multiplicities[0] + multiplicities[1];
}

static void *history_create_at_level(bool dynamic_x, unsigned level,
                                     const history_ops_t **ops,
                                     size_t *unrelated) {
  static const history_ops_t fixed_ops = {
      history_bcf52t_insert, history_bcf52t_lookup, history_bcf52t_delete,
      history_bcf52t_count};
  static const history_ops_t x_ops = {
      history_bcf52tx_insert, history_bcf52tx_lookup, history_bcf52tx_delete,
      history_bcf52tx_count};
  *ops = dynamic_x ? &x_ops : &fixed_ops;
  void *filter =
      dynamic_x ? (void *)bcf52tx_fixture_create(8u) : (void *)bcf52t_fixture_create(8u);
  *unrelated = 0u;
  for (unsigned depth = 0u; depth < level && filter != NULL; ++depth) {
    if (dynamic_x) {
      uint64_t epoch_key =
          make_fp(depth + 2u, depth + 3u, 0x20u + depth, &bcf52t_config);
      TEST_ASSERT((*ops)->insert(filter, epoch_key) == BCF_OK,
                  "mixed-epoch history fixture insertion");
      (*unrelated)++;
    }
    bcf_err_t error = BCF_ERR_INTEGRITY;
    void *next = dynamic_x ? (void *)bcf52tx_fixture_expand(filter, &error)
                           : (void *)bcf52t_fixture_expand(filter, &error);
    TEST_ASSERT(next != NULL && error == BCF_OK,
                "three-operation history expansion");
    if (dynamic_x)
      bcf52tx_destroy(filter);
    else
      bcf52t_destroy(filter);
    filter = next;
  }
  return filter;
}

static void test_bcf52t_three_operation_histories(bool dynamic_x) {
  static const struct {
    size_t initial_a, initial_b;
    history_op_t operations[3];
    unsigned keys[3];
  } cases[] = {
      {0u, 0u, {HIST_INSERT, HIST_LOOKUP, HIST_DELETE}, {0u, 0u, 0u}},
      {2u, 0u, {HIST_DELETE, HIST_LOOKUP, HIST_DELETE}, {0u, 0u, 0u}},
      {0u, 1u, {HIST_INSERT, HIST_DELETE, HIST_LOOKUP}, {0u, 1u, 1u}},
      {0u, 0u, {HIST_INSERT, HIST_INSERT, HIST_DELETE}, {0u, 1u, 0u}},
      {1u, 1u, {HIST_DELETE, HIST_INSERT, HIST_LOOKUP}, {0u, 1u, 0u}},
  };
  static const unsigned permutations[6][3] = {{0u, 1u, 2u}, {0u, 2u, 1u},
                                              {1u, 0u, 2u}, {1u, 2u, 0u},
                                              {2u, 0u, 1u}, {2u, 1u, 0u}};
#if defined(__SANITIZE_THREAD__)
  const unsigned repetitions = 64u;
#else
  const unsigned repetitions = 512u;
#endif
  for (unsigned repetition = 0u; repetition < repetitions; ++repetition) {
    for (size_t c = 0u; c < sizeof(cases) / sizeof(cases[0]); ++c) {
      const history_ops_t *ops;
      size_t unrelated;
      static const unsigned fixed_levels[] = {0u, 1u, 3u, 6u, 7u};
      static const unsigned x_levels[] = {0u, 1u, 2u, 3u};
      unsigned level =
          dynamic_x
              ? x_levels[repetition % (sizeof(x_levels) / sizeof(x_levels[0]))]
              : fixed_levels[repetition %
                             (sizeof(fixed_levels) / sizeof(fixed_levels[0]))];
      void *filter =
          history_create_at_level(dynamic_x, level, &ops, &unrelated);
      TEST_ASSERT(filter != NULL, "three-operation history creation");
      if (filter == NULL)
        continue;
      uint64_t key_a = make_fp(0u, 5u, 0x41u, &bcf52t_config);
      uint64_t key_b = make_fp(1u, 7u, 0x93u, &bcf52t_config);
      for (size_t i = 0u; i < cases[c].initial_a; ++i)
        TEST_ASSERT(ops->insert(filter, key_a) == BCF_OK,
                    "three-history initial A");
      for (size_t i = 0u; i < cases[c].initial_b; ++i)
        TEST_ASSERT(ops->insert(filter, key_b) == BCF_OK,
                    "three-history initial B");

      pthread_barrier_t barrier;
      PTHREAD_REQUIRE(pthread_barrier_init(&barrier, NULL, 3u),
                      "initialize three-history barrier");
      _Atomic unsigned clock = 0u;
      history_ctx_t history[3];
      pthread_t threads[3];
      for (unsigned i = 0u; i < 3u; ++i) {
        history[i] = (history_ctx_t){
            .bf = filter,
            .ops = ops,
            .barrier = &barrier,
            .clock = &clock,
            .key = cases[c].keys[i] == 0u ? key_a : key_b,
            .operation = cases[c].operations[i],
        };
        PTHREAD_REQUIRE(
            pthread_create(&threads[i], NULL, history_worker, &history[i]),
            "start three-operation history worker");
      }
      for (unsigned i = 0u; i < 3u; ++i)
        PTHREAD_REQUIRE(pthread_join(threads[i], NULL),
                        "join three-operation history worker");
      PTHREAD_REQUIRE(pthread_barrier_destroy(&barrier),
                      "destroy three-history barrier");

      bool linearizable = false;
      for (unsigned p = 0u; p < 6u && !linearizable; ++p)
        linearizable =
            history3_matches_order(history, permutations[p], cases[c].initial_a,
                                   cases[c].initial_b, unrelated, key_a, key_b);
      TEST_ASSERT(linearizable,
                  "three-operation history has a legal serialization");
      TEST_ASSERT(dynamic_x ? bcf52tx_validate(filter)
                            : bcf52t_validate(filter),
                  "three-operation history structural validation");
      if (dynamic_x)
        bcf52tx_destroy(filter);
      else
        bcf52t_destroy(filter);
    }
  }

  /* A full current front forces the delete to promote from a shared backyard
   * while the insertion spills a new maximum.  At X level three, m<=6 and
   * the high three remainder bits are zero, so all records still target
   * current front zero while retaining mixed-epoch records elsewhere. */
  const unsigned pressure_repetitions = repetitions / 4u;
  for (unsigned repetition = 0u; repetition < pressure_repetitions;
       ++repetition) {
    const history_ops_t *ops;
    size_t epoch_records;
    void *filter = history_create_at_level(dynamic_x, dynamic_x ? 3u : 0u, &ops,
                                           &epoch_records);
    TEST_ASSERT(filter != NULL, "promotion-history filter creation");
    if (filter == NULL)
      continue;
    uint64_t key_a = make_fp(0u, 0u, 0u, &bcf52t_config);
    uint64_t key_b = make_fp(0u, 6u, 31u, &bcf52t_config);
    TEST_ASSERT(ops->insert(filter, key_a) == BCF_OK,
                "promotion-history resident insertion");
    size_t inserted = 0u;
    for (uint32_t m = 0u; m <= 6u && inserted < 58u; ++m) {
      for (uint32_t r = 0u; r < 32u && inserted < 58u; ++r) {
        uint64_t key = make_fp(0u, m, r, &bcf52t_config);
        if (key == key_a || key == key_b)
          continue;
        TEST_ASSERT(ops->insert(filter, key) == BCF_OK,
                    "promotion-history pressure insertion");
        inserted++;
      }
    }
    TEST_ASSERT(inserted == 58u, "promotion-history pressure reached");
    size_t unrelated = ops->count(filter) - 1u;

    pthread_barrier_t barrier;
    PTHREAD_REQUIRE(pthread_barrier_init(&barrier, NULL, 3u),
                    "initialize promotion-history barrier");
    _Atomic unsigned clock = 0u;
    history_ctx_t history[3] = {
        {.bf = filter,
         .ops = ops,
         .barrier = &barrier,
         .clock = &clock,
         .key = key_a,
         .operation = HIST_DELETE},
        {.bf = filter,
         .ops = ops,
         .barrier = &barrier,
         .clock = &clock,
         .key = key_b,
         .operation = HIST_INSERT},
        {.bf = filter,
         .ops = ops,
         .barrier = &barrier,
         .clock = &clock,
         .key = key_b,
         .operation = HIST_LOOKUP},
    };
    pthread_t threads[3];
    for (unsigned i = 0u; i < 3u; ++i)
      PTHREAD_REQUIRE(
          pthread_create(&threads[i], NULL, history_worker, &history[i]),
          "start promotion-history worker");
    for (unsigned i = 0u; i < 3u; ++i)
      PTHREAD_REQUIRE(pthread_join(threads[i], NULL),
                      "join promotion-history worker");
    PTHREAD_REQUIRE(pthread_barrier_destroy(&barrier),
                    "destroy promotion-history barrier");
    bool linearizable = false;
    for (unsigned p = 0u; p < 6u && !linearizable; ++p)
      linearizable = history3_matches_order(history, permutations[p], 1u, 0u,
                                            unrelated, key_a, key_b);
    TEST_ASSERT(linearizable, "promotion history has a legal serialization");
    TEST_ASSERT(dynamic_x ? bcf52tx_validate(filter) : bcf52t_validate(filter),
                "promotion-history structural validation");
    if (dynamic_x)
      bcf52tx_destroy(filter);
    else
      bcf52t_destroy(filter);
    (void)epoch_records;
  }
}

/* Run the promotion/insert/lookup history over every pairwise backyard-lock
 * relationship, rather than only front zero.  This combines the topology
 * matrix's lock coverage with the short-history linearizability oracle. */
typedef struct {
  uint64_t values[2u * (BCF52T_FRONT_CAPACITY + 4u) + 1u];
  size_t count;
} mixed_topology_snapshot_t;

static bool collect_mixed_topology_fingerprint(uint64_t fingerprint,
                                               void *opaque) {
  mixed_topology_snapshot_t *snapshot = opaque;
  assert(snapshot->count <
         sizeof(snapshot->values) / sizeof(snapshot->values[0]));
  snapshot->values[snapshot->count++] = fingerprint;
  return true;
}

static bool collect_mixed_topology_x_fingerprint(uint64_t fingerprint,
                                                 uint32_t retained_x,
                                                 void *opaque) {
  (void)retained_x;
  return collect_mixed_topology_fingerprint(fingerprint, opaque);
}

static int compare_mixed_topology_fingerprint(const void *left,
                                              const void *right) {
  uint64_t a = *(const uint64_t *)left, b = *(const uint64_t *)right;
  return (a > b) - (a < b);
}

static bool mixed_topology_history_matches_replay(
    bool dynamic_x, uint32_t level, const lock_topology_pair_t *pair,
    unsigned repetition,
    const history_ctx_t history[3], const unsigned order[3]) {
  for (unsigned position = 0u; position < 3u; ++position)
    for (unsigned later = position + 1u; later < 3u; ++later)
      if (history_precedes(history, order[later], order[position]))
        return false;
  const history_ops_t *ops = history[0].ops;
  void *replay = dynamic_x ? (void *)bcf52tx_fixture_create(64u)
                           : (void *)bcf52t_fixture_create(64u);
  for (uint32_t depth = 0u; depth < level && replay != NULL; ++depth) {
    bcf_err_t error = BCF_ERR_INTEGRITY;
    void *next = dynamic_x ? (void *)bcf52tx_fixture_expand(replay, &error)
                           : (void *)bcf52t_fixture_expand(replay, &error);
    if (next == NULL || error != BCF_OK)
      return false;
    if (dynamic_x)
      bcf52tx_destroy(replay);
    else
      bcf52t_destroy(replay);
    replay = next;
  }
  if (replay == NULL)
    return false;
  enum { PRESSURE = BCF52T_FRONT_CAPACITY + 4 };
  bool matches = true;
  for (uint32_t side = 0u; side < 2u && matches; ++side) {
    uint32_t front = side == 0u ? pair->first : pair->second;
    for (size_t i = 0u; i < PRESSURE; ++i)
      matches &= ops->insert(replay, topology_key(
                                         front, level,
                                         i + repetition * PRESSURE, side)) ==
                 BCF_OK;
  }
  for (unsigned position = 0u; position < 3u && matches; ++position) {
    const history_ctx_t *observed = &history[order[position]];
    int result;
    if (observed->operation == HIST_INSERT)
      result = (int)ops->insert(replay, observed->key);
    else if (observed->operation == HIST_DELETE)
      result = (int)ops->delete_one(replay, observed->key);
    else
      result = 100 + ops->lookup(replay, observed->key);
    matches &= result == observed->result;
  }
  matches &= ops->count(replay) == ops->count(history[0].bf);
  matches &= dynamic_x ? bcf52tx_validate(replay) : bcf52t_validate(replay);
  mixed_topology_snapshot_t observed = {0}, expected = {0};
  bcf_err_t observed_status =
      dynamic_x ? bcf52tx_enumerate(history[0].bf,
                                    collect_mixed_topology_x_fingerprint,
                                    &observed)
                : bcf52t_enumerate(history[0].bf,
                                   collect_mixed_topology_fingerprint,
                                   &observed);
  bcf_err_t expected_status =
      dynamic_x ? bcf52tx_enumerate(replay,
                                    collect_mixed_topology_x_fingerprint,
                                    &expected)
                : bcf52t_enumerate(replay,
                                   collect_mixed_topology_fingerprint,
                                   &expected);
  qsort(observed.values, observed.count, sizeof(observed.values[0]),
        compare_mixed_topology_fingerprint);
  qsort(expected.values, expected.count, sizeof(expected.values[0]),
        compare_mixed_topology_fingerprint);
  matches &= observed_status == BCF_OK && expected_status == BCF_OK &&
             observed.count == expected.count &&
             memcmp(observed.values, expected.values,
                    observed.count * sizeof(observed.values[0])) == 0;
  if (dynamic_x)
    bcf52tx_destroy(replay);
  else
    bcf52t_destroy(replay);
  return matches;
}

static void test_lock_topology_mixed_histories(void) {
  static const unsigned permutations[6][3] = {{0u, 1u, 2u}, {0u, 2u, 1u},
                                              {1u, 0u, 2u}, {1u, 2u, 0u},
                                              {2u, 0u, 1u}, {2u, 1u, 0u}};
#if defined(__SANITIZE_THREAD__)
  const unsigned repetitions = 4u;
#else
  const unsigned repetitions = 16u;
#endif
  for (uint32_t dynamic_x = 0u; dynamic_x <= 1u; ++dynamic_x) {
    static const uint32_t fixed_levels[] = {0u, 3u, 7u};
    static const uint32_t x_levels[] = {0u, 2u, 3u};
    const uint32_t *levels = dynamic_x ? x_levels : fixed_levels;
    const size_t level_count =
        dynamic_x ? sizeof(x_levels) / sizeof(x_levels[0])
                  : sizeof(fixed_levels) / sizeof(fixed_levels[0]);
    for (size_t level_index = 0u; level_index < level_count; ++level_index) {
      const uint32_t level = levels[level_index];
      struct bcf52t_t *mapping = bcf52t_fixture_create(64u);
      TEST_ASSERT(mapping != NULL, "create mixed-topology mapping filter");
      if (mapping == NULL)
        continue;
      for (uint32_t depth = 0u; depth < level; ++depth) {
        bcf_err_t error = BCF_ERR_INTEGRITY;
        struct bcf52t_t *next = bcf52t_fixture_expand(mapping, &error);
        TEST_ASSERT(next != NULL && error == BCF_OK,
                    "expand mixed-topology mapping filter");
        bcf52t_destroy(mapping);
        mapping = next;
      }
      lock_topology_pair_t pairs[LOCK_TOPOLOGY_COUNT];
      find_lock_topologies(bcf52t_internal_core_const(mapping), pairs);
      bcf52t_destroy(mapping);

      static const history_ops_t fixed_ops = {
          history_bcf52t_insert, history_bcf52t_lookup, history_bcf52t_delete,
          history_bcf52t_count};
      static const history_ops_t x_ops = {
          history_bcf52tx_insert, history_bcf52tx_lookup,
          history_bcf52tx_delete, history_bcf52tx_count};
      const history_ops_t *ops = dynamic_x ? &x_ops : &fixed_ops;
      for (uint32_t topology = 0u; topology < LOCK_TOPOLOGY_COUNT; ++topology) {
        TEST_ASSERT(pairs[topology].found,
                    "mixed-history lock topology is realizable");
        if (!pairs[topology].found)
          continue;
        for (unsigned repetition = 0u; repetition < repetitions; ++repetition) {
          void *filter = dynamic_x ? (void *)bcf52tx_fixture_create(64u)
                                   : (void *)bcf52t_fixture_create(64u);
          for (uint32_t depth = 0u; depth < level && filter != NULL; ++depth) {
            bcf_err_t error = BCF_ERR_INTEGRITY;
            void *next = dynamic_x ? (void *)bcf52tx_fixture_expand(filter, &error)
                                   : (void *)bcf52t_fixture_expand(filter, &error);
            TEST_ASSERT(next != NULL && error == BCF_OK,
                        "expand mixed-topology history filter");
            if (dynamic_x)
              bcf52tx_destroy(filter);
            else
              bcf52t_destroy(filter);
            filter = next;
          }
          TEST_ASSERT(filter != NULL, "create mixed-topology history filter");
          if (filter == NULL)
            continue;
          enum { PRESSURE = BCF52T_FRONT_CAPACITY + 4 };
          uint64_t delete_key = 0u;
          for (uint32_t side = 0u; side < 2u; ++side) {
            uint32_t front =
                side == 0u ? pairs[topology].first : pairs[topology].second;
            for (size_t i = 0u; i < PRESSURE; ++i) {
              uint64_t key =
                  topology_key(front, level, i + repetition * PRESSURE, side);
              TEST_ASSERT(ops->insert(filter, key) == BCF_OK,
                          "mixed-topology pressure insertion");
              if (side == 0u && i == 0u)
                delete_key = key;
            }
          }
          size_t initial_count = ops->count(filter);
          uint64_t insert_key =
              topology_key(pairs[topology].second, level,
                           100000u + repetition + topology * repetitions, 1u);
          pthread_barrier_t barrier;
          PTHREAD_REQUIRE(pthread_barrier_init(&barrier, NULL, 3u),
                          "initialize mixed-topology history barrier");
          _Atomic unsigned clock = 0u;
          history_ctx_t history[3] = {
              {.bf = filter,
               .ops = ops,
               .barrier = &barrier,
               .clock = &clock,
               .key = delete_key,
               .operation = HIST_DELETE},
              {.bf = filter,
               .ops = ops,
               .barrier = &barrier,
               .clock = &clock,
               .key = insert_key,
               .operation = HIST_INSERT},
              {.bf = filter,
               .ops = ops,
               .barrier = &barrier,
               .clock = &clock,
               .key = insert_key,
               .operation = HIST_LOOKUP},
          };
          pthread_t threads[3];
          for (unsigned i = 0u; i < 3u; ++i)
            PTHREAD_REQUIRE(
                pthread_create(&threads[i], NULL, history_worker, &history[i]),
                "start mixed-topology history worker");
          for (unsigned i = 0u; i < 3u; ++i)
            PTHREAD_REQUIRE(pthread_join(threads[i], NULL),
                            "join mixed-topology history worker");
          PTHREAD_REQUIRE(pthread_barrier_destroy(&barrier),
                          "destroy mixed-topology history barrier");
          bool linearizable = false;
          for (unsigned p = 0u; p < 6u && !linearizable; ++p)
            linearizable = mixed_topology_history_matches_replay(
                dynamic_x != 0u, level, &pairs[topology], repetition, history,
                permutations[p]);
          TEST_ASSERT(linearizable,
                      "mixed-topology history has a legal serialization");
          TEST_ASSERT(history[0].result == BCF_OK,
                      "headroom history deletion must succeed");
          TEST_ASSERT(history[1].result == BCF_OK,
                      "headroom history insertion must succeed");
          TEST_ASSERT(ops->count(filter) ==
                          initial_count -
                              (history[1].result == BCF_ERR_FULL ? 1u : 0u),
                      "mixed-topology final count is exact");
          if (!dynamic_x) {
            mixed_topology_snapshot_t observed = {0}, independent = {0};
            assert(bcf52t_enumerate(filter, collect_mixed_topology_fingerprint,
                                    &observed) == BCF_OK);
            const uint64_t period = ((uint64_t)64u * BCF52T_M)
                                    << BCF52T_REM_BITS;
            for (uint32_t side = 0u; side < 2u; ++side) {
              uint32_t front =
                  side == 0u ? pairs[topology].first : pairs[topology].second;
              for (size_t i = 0u; i < PRESSURE; ++i) {
                uint64_t key =
                    topology_key(front, level, i + repetition * PRESSURE, side);
                if (key != delete_key)
                  independent.values[independent.count++] = key % period;
              }
            }
            independent.values[independent.count++] = insert_key % period;
            qsort(observed.values, observed.count, sizeof(observed.values[0]),
                  compare_mixed_topology_fingerprint);
            qsort(independent.values, independent.count,
                  sizeof(independent.values[0]),
                  compare_mixed_topology_fingerprint);
            TEST_ASSERT(
                observed.count == independent.count &&
                    memcmp(observed.values, independent.values,
                           observed.count * sizeof(observed.values[0])) == 0,
                "mixed-topology fixed result matches independent model");
          }
          TEST_ASSERT(dynamic_x ? bcf52tx_validate(filter)
                                : bcf52t_validate(filter),
                      "mixed-topology final validation");
          if (dynamic_x)
            bcf52tx_destroy(filter);
          else
            bcf52t_destroy(filter);
        }
      }
    }
  }
}

static void stepF_concurrent_disjoint(bcf_filter_t *bf, uint64_t *keys,
                                      size_t nkeys, int nth);

static void test_expanded_bcf52t_concurrency(const bcf_config_t *base_cfg) {
  struct bcf52t_t *level = bcf52t_fixture_create(NB);
  TEST_ASSERT(level != NULL, "public BCF52T creation for expansion");
  if (level == NULL)
    return;

  uint64_t keys[NKEYS_SEQ];
  gen_keys(keys, NKEYS_SEQ, base_cfg);
  for (size_t i = 0; i < NKEYS_SEQ / 2; ++i)
    TEST_ASSERT(bcf52t_insert(level, keys[i]) == BCF_OK,
                "pre-expansion public insert");

  for (unsigned depth = 1; depth <= 2; ++depth) {
    bcf_err_t err = BCF_OK;
    struct bcf52t_t *next = bcf52t_fixture_expand(level, &err);
    TEST_ASSERT(next != NULL && err == BCF_OK, "BCF52T expansion succeeds");
    if (next == NULL) {
      bcf52t_destroy(level);
      return;
    }
    bcf52t_destroy(level);
    level = next;

    const bcf_filter_t *core = bcf52t_internal_core_const(level);
    TEST_ASSERT(core->cfg.minibuckets == BCF52T_M &&
                    core->front_meta_bits == BCF52T_META_BITS &&
                    core->back_meta_bits == BCF52T_M + BCF52T_BACK_CAPACITY &&
                    (core->front_meta_bits & 7u) != 0 &&
                    (core->back_meta_bits & 7u) != 0 &&
                    core->front_data_bit_offset == 0 &&
                    core->back_data_bit_offset == 0,
                "expanded geometry retains padding-bit lock positions");
    for (size_t i = 0; i < NKEYS_SEQ / 2; ++i)
      TEST_ASSERT(bcf52t_lookup(level, keys[i]),
                  "expanded filter preserves inserted fingerprint");
    TEST_ASSERT(bcf52t_validate(level), "expanded public validation");
  }

  TEST_ASSERT(bcf52t_reset(level) == BCF_OK,
              "quiescent reset of expanded filter");
  stepF_concurrent_disjoint(bcf52t_internal_core(level), keys, NKEYS_SEQ, 4);
#if defined(DRAUGR_BCF_TESTING)
  TEST_ASSERT(bcf_filter_validate(bcf52t_internal_core_const(level)),
              "expanded concurrent deep validation");
#endif
  bcf52t_destroy(level);
}

/* ==========================================================================
 * Instruction 3a: Basic insert / lookup / delete (bounded sequential)
 * ========================================================================== */
static void test_bcf52t_lock_basic(void) {
  printf("test_bcf52t_lock_basic...\n");
  fflush(stdout);

  bcf_config_t cfg = bcf52t_config;
  cfg.num_front_buckets = NB;
  cfg.num_back_buckets = NB / 8;

  struct bcf52t_t *handle = bcf52t_fixture_create(NB);
  bcf_filter_t *bf = handle ? bcf52t_internal_core(handle) : NULL;
  assert(bf != NULL);

  /* --- Insert (bounded by OPS_PER_SEQ and NKEYS_SEQ) --- */
  size_t inserted = 0;
  for (size_t i = 0; i < OPS_PER_SEQ && i < NKEYS_SEQ; i++) {
    uint64_t key =
        make_fp((uint32_t)(i % NB), (uint32_t)(i / NB) % cfg.minibuckets,
                (uint32_t)(i % (1u << cfg.rem_bits)), &cfg);
    if (bcf52t_insert(fixture_owner(bf), key) == BCF_OK)
      inserted++;
  }
  TEST_ASSERT(inserted > 0, "at least some inserts succeeded");
  TEST_ASSERT(bcf_filter_validate(bf), "post-insert validation");

  /* --- Lookup every inserted key (bounded by same limits) --- */
  int hits = 0, misses = 0;
  for (size_t i = 0; i < inserted && i < OPS_PER_SEQ; i++) {
    uint64_t key =
        make_fp((uint32_t)(i % NB), (uint32_t)(i / NB) % cfg.minibuckets,
                (uint32_t)(i % (1u << cfg.rem_bits)), &cfg);
    if (bcf52t_lookup(fixture_owner(bf), key))
      hits++;
    else
      misses++;
  }
  TEST_ASSERT(hits == (int)inserted, "all inserted keys found");
  TEST_ASSERT(misses == 0, "no false negatives in lookup");

  /* --- Delete half the keys --- */
  size_t deleted = 0;
  for (size_t i = 0; i < inserted && i < OPS_PER_SEQ; i += 2) {
    uint64_t key =
        make_fp((uint32_t)(i % NB), (uint32_t)(i / NB) % cfg.minibuckets,
                (uint32_t)(i % (1u << cfg.rem_bits)), &cfg);
    if (bcf52t_delete(fixture_owner(bf), key) == BCF_OK)
      deleted++;
  }
  TEST_ASSERT(bcf_filter_validate(bf), "post-delete validation");

  /* --- Reset and verify clean state --- */
  bcf_internal_configured_reset(bf);
  TEST_ASSERT(bcf_filter_validate(bf), "post-reset validation");
  TEST_ASSERT(bcf_filter_count(bf) == 0, "filter empty after reset");

  bcf52t_destroy(handle);
  printf("    OK (inserted=%zu deleted=%zu)\n", inserted, deleted);
  fflush(stdout);
}

/* ==========================================================================
 * Instruction 3b: Metadata shifts (fill → trigger expansion → delete → verify)
 * ========================================================================== */
static void test_bcf52t_lock_metadata_shifts(void) {
  printf("test_bcf52t_lock_metadata_shifts...\n");
  fflush(stdout);

#if !DRAUGR_BCF_TESTING
  (void)NB;
  (void)NKEYS_SEQ;
  printf("    SKIPPED (no BCF_TESTING)\n");
  fflush(stdout);
  return;
#endif

  bcf_config_t cfg = bcf52t_config;
  cfg.num_front_buckets = NB;
  cfg.num_back_buckets = NB / 8;

  struct bcf52t_t *handle = bcf52t_fixture_create(NB);
  bcf_filter_t *bf = handle ? bcf52t_internal_core(handle) : NULL;
  assert(bf != NULL);

  /* Fill front buckets to trigger metadata shifts (bounded) */
  size_t capacity = bf->num_front_buckets;
  size_t inserted = 0;
  for (size_t i = 0; i < capacity * 2 && i < NKEYS_SEQ; i++) {
    uint64_t key =
        make_fp((uint32_t)(i % NB), (uint32_t)(i / NB) % cfg.minibuckets,
                (uint32_t)(i % (1u << cfg.rem_bits)), &cfg);
    if (bcf52t_insert(fixture_owner(bf), key) == BCF_OK)
      inserted++;
  }
  TEST_ASSERT(bcf_filter_validate(bf), "mid-fill validation");

  /* Delete all keys (bounded) */
  size_t deleted = 0;
  for (size_t i = 0; i < inserted && i < NKEYS_SEQ; i += 1) {
    uint64_t key =
        make_fp((uint32_t)(i % NB), (uint32_t)(i / NB) % cfg.minibuckets,
                (uint32_t)(i % (1u << cfg.rem_bits)), &cfg);
    if (bcf52t_delete(fixture_owner(bf), key) == BCF_OK)
      deleted++;
  }
  TEST_ASSERT(bcf_filter_validate(bf), "post-delete validation");
  TEST_ASSERT(bcf_filter_count(bf) == 0, "filter empty after delete-all");

  bcf52t_destroy(handle);
  printf("    OK (inserted=%zu deleted=%zu)\n", inserted, deleted);
  fflush(stdout);
}

/* ==========================================================================
 * Instruction 3c: Front lock / data separation micro-test
 * Mutate element under lock via bcf_test_write_front_element,
 * verify lock byte via __atomic_load_n.  The helper uses the same
 * bucket pointer resolution and data_bit_offset as production code.
 * ========================================================================== */
#if DRAUGR_BCF_TESTING
static void test_bcf52t_lock_front_separation(void) {
  printf("test_bcf52t_lock_front_separation...\n");
  fflush(stdout);

  struct bcf52t_t *handle = bcf52t_fixture_create(NB);
  bcf_filter_t *bf = handle ? bcf52t_internal_core(handle) : NULL;
  assert(bf != NULL);

  /* Lock front bucket 0, mutate slot 0 while locked. */
  bcf52t_lock_front_bucket(bf, 0);
  TEST_ASSERT(bcf_test_lock_byte(bf, 1, 0) == 1, "front lock byte set");

  (void)bcf_test_read_front_element(bf, 0, 0);
  bcf_test_write_front_element(bf, 0, 0, 0x42);

  /* Lock byte must remain set despite element mutation. */
  TEST_ASSERT(bcf_test_lock_byte(bf, 1, 0) == 1,
              "lock byte unchanged after element write");
  TEST_ASSERT(!bcf_filter_validate(bf),
              "validation rejects non-quiescent held front lock");

  bcf52t_unlock_front_bucket(bf, 0);
  TEST_ASSERT(bcf_test_lock_byte(bf, 1, 0) == 0, "front lock byte cleared");
  TEST_ASSERT(bcf_filter_validate(bf), "validate after unlock");

  uint32_t elem_after = bcf_test_read_front_element(bf, 0, 0);
  TEST_ASSERT(elem_after == 0x42, "element retained mutated value");

  bcf52t_destroy(handle);
  printf("    OK\n");
  fflush(stdout);
}
#else
static void test_bcf52t_lock_front_separation_skip(void) {
  printf("test_bcf52t_lock_front_separation... SKIPPED (no BCF_TESTING)\n");
  fflush(stdout);
}
#endif

/* ==========================================================================
 * Instruction 3d: Back lock / data separation micro-test
 * ========================================================================== */
#if DRAUGR_BCF_TESTING
static void test_bcf52t_lock_back_separation(void) {
  printf("test_bcf52t_lock_back_separation...\n");
  fflush(stdout);

  struct bcf52t_t *handle = bcf52t_fixture_create(NB);
  bcf_filter_t *bf = handle ? bcf52t_internal_core(handle) : NULL;
  assert(bf != NULL);

  bcf52t_lock_back_bucket(bf, 0);
  TEST_ASSERT(bcf_test_lock_byte(bf, 0, 0) == 1, "back lock byte set");

  bcf_test_write_back_element(bf, 0, 0, 0xabc);
  TEST_ASSERT(bcf_test_lock_byte(bf, 0, 0) == 1,
              "back lock byte unchanged after element write");
  TEST_ASSERT(bcf_test_read_back_element(bf, 0, 0) == 0xabc,
              "back element retained mutated value");
  TEST_ASSERT(!bcf_filter_validate(bf),
              "validation rejects non-quiescent held back lock");

  bcf52t_unlock_back_bucket(bf, 0);
  TEST_ASSERT(bcf_test_lock_byte(bf, 0, 0) == 0, "back lock byte cleared");
  TEST_ASSERT(bcf_filter_validate(bf), "validate after back unlock");

  bcf52t_destroy(handle);
  printf("    OK\n");
  fflush(stdout);
}
#else
static void test_bcf52t_lock_back_separation_skip(void) {
  printf("test_bcf52t_lock_back_separation... SKIPPED (no BCF_TESTING)\n");
  fflush(stdout);
}
#endif

/* ==========================================================================
 * Instruction 3e / 5: Sequential high-load stress (bounded)
 * Renamed from whatever fake-concurrency test existed previously.
 * ========================================================================== */
static void test_bcf52t_lock_sequential_stress(void) {
  printf("test_bcf52t_lock_sequential_stress...\n");
  fflush(stdout);

  bcf_config_t cfg = bcf52t_config;
  cfg.num_front_buckets = NB;
  cfg.num_back_buckets = NB / 8;

  struct bcf52t_t *handle = bcf52t_fixture_create(NB);
  bcf_filter_t *bf = handle ? bcf52t_internal_core(handle) : NULL;
  assert(bf != NULL);

  /* Generate keys once */
  uint64_t *kp = calloc(NKEYS_SEQ, sizeof(uint64_t));
  assert(kp != NULL);
  gen_keys(kp, NKEYS_SEQ, &cfg);

  /* Round-trip verification of every key */
  for (size_t i = 0; i < NKEYS_SEQ; i++) {
    TEST_ASSERT(verify_roundtrip(bf, kp[i], (uint32_t)(i % NB),
                                 (uint32_t)(i / NB) % cfg.minibuckets,
                                 (uint32_t)(i % (1u << cfg.rem_bits))),
                "key round-trip verified");
  }

  /* Bounded sequential insert */
  size_t inserted = 0;
  for (size_t i = 0; i < NKEYS_SEQ && i < OPS_PER_SEQ; i++) {
    bcf_err_t e = bcf52t_insert(fixture_owner(bf), kp[i]);
    if (e == BCF_OK)
      inserted++;
    else if (e != BCF_ERR_FULL)
      TEST_ASSERT(0, "unexpected insert error");
    if (i % 50 == 0 && i > 0)
      TEST_ASSERT(bcf_filter_validate(bf), "mid-insert");
  }
  TEST_ASSERT(inserted > 0, "at least some inserts succeeded");
  TEST_ASSERT(bcf_filter_validate(bf), "post-insert validation");

  /* Lookup every inserted key (bounded) */
  int hits = 0, misses = 0;
  for (size_t i = 0; i < inserted && i < OPS_PER_SEQ; i++) {
    if (bcf52t_lookup(fixture_owner(bf), kp[i]))
      hits++;
    else
      misses++;
  }
  TEST_ASSERT(hits == (int)inserted,
              "all inserted keys found via concurrent lookup");
  TEST_ASSERT(misses == 0, "no false negatives in concurrent lookup");

  /* Delete alternating keys (bounded) */
  size_t deleted = 0;
  for (size_t i = 0; i < inserted && i < OPS_PER_SEQ; i += 2) {
    if (bcf52t_delete(fixture_owner(bf), kp[i]) == BCF_OK)
      deleted++;
  }
  TEST_ASSERT(bcf_filter_validate(bf), "post-delete validation");

  /* Full stress: fill remaining slots to capacity */
  size_t full_inserted = 0;
  for (size_t i = 0; i < NKEYS_SEQ; i++) {
    if (bcf52t_insert(fixture_owner(bf), kp[i]) == BCF_OK)
      full_inserted++;
  }
  TEST_ASSERT(bcf_filter_validate(bf), "full-stress validation");
  TEST_ASSERT(full_inserted > 0, "high-load inserts produced results");

#if defined(DRAUGR_BCF_TESTING)
  TEST_ASSERT(bcf_filter_validate(bf), "full-stress validation");
#endif

  free(kp);
  bcf52t_destroy(handle);
  printf("    OK (inserted=%zu deleted=%zu)\n", inserted, deleted);
  fflush(stdout);
}

/* ==========================================================================
 * Instruction 7 / 8: Pthread worker context + per-thread stat tracking
 * ========================================================================== */
typedef struct {
  int tid;
  int n_threads;
  bcf_filter_t *bf;
  pthread_barrier_t *barrier;

  uint64_t *local_keys;
  size_t n_local_keys;

  /* Per-key insertion outcome bitmap (one byte per local key) */
  uint8_t *inserted_ok;

  /* --- Phase 1 (insert) --- */
  int insert_ok;
  int insert_full;
  int unexpected_error;

  /* --- Phase 2 (lookup) --- */
  int successful_key_hits;
  int successful_key_misses;
  int failed_insert_query_hits;
  int failed_insert_query_misses;

  /* --- Phase 3 (delete half) --- */
  int delete_attempted;
  int delete_ok;
  int delete_not_found;
  int delete_unexpected;

  /* --- Post-delete live-key model --- */
  int expected_live_after_delete;
} bcfthread_ctx_t;

typedef struct {
  uint64_t *values;
  size_t count, capacity;
} concurrent_exact_t;

static bool collect_concurrent_exact(uint64_t fingerprint, void *opaque) {
  concurrent_exact_t *model = opaque;
  if (model->count == model->capacity) {
    size_t next = model->capacity == 0u ? 256u : model->capacity * 2u;
    uint64_t *grown = realloc(model->values, next * sizeof(*grown));
    assert(grown != NULL);
    model->values = grown;
    model->capacity = next;
  }
  model->values[model->count++] = fingerprint;
  return true;
}

static uint64_t concurrent_canonical(const bcf_filter_t *filter, uint64_t key) {
  uint64_t mask = (UINT64_C(1) << filter->base_rem_bits) - 1u;
  uint64_t quotient = key >> filter->base_rem_bits;
  uint64_t mini = quotient % filter->cfg.minibuckets;
  uint64_t front =
      (quotient / filter->cfg.minibuckets) % filter->base_num_front_buckets;
  return ((front * filter->cfg.minibuckets + mini) << filter->base_rem_bits) |
         (key & mask);
}

static void concurrent_exact_add(concurrent_exact_t *model, uint64_t value) {
  (void)collect_concurrent_exact(value, model);
}

static void concurrent_exact_remove(concurrent_exact_t *model, uint64_t value) {
  size_t found = SIZE_MAX;
  for (size_t i = 0u; i < model->count; ++i)
    if (model->values[i] == value) {
      found = i;
      break;
    }
  assert(found != SIZE_MAX);
  model->values[found] = model->values[--model->count];
}

static int compare_concurrent_exact(const void *left, const void *right) {
  uint64_t a = *(const uint64_t *)left, b = *(const uint64_t *)right;
  return (a > b) - (a < b);
}

static void assert_concurrent_exact(const bcf_filter_t *filter,
                                    concurrent_exact_t *expected) {
  concurrent_exact_t actual = {0};
  assert(bcf_filter_enumerate(filter, collect_concurrent_exact,
                          &actual) == BCF_OK);
  qsort(actual.values, actual.count, sizeof(*actual.values),
        compare_concurrent_exact);
  qsort(expected->values, expected->count, sizeof(*expected->values),
        compare_concurrent_exact);
  assert(actual.count == expected->count);
  assert(actual.count == 0u ||
         memcmp(actual.values, expected->values,
                actual.count * sizeof(*actual.values)) == 0);
  free(actual.values);
}

/* Worker: Phase 1 = insert, Phase 2 = lookup, Phase 3 = delete half.
 *
 * Per-key tracking via inserted_ok[i]:
 *   1 => insert returned BCF_OK
 *   0 => insert returned BCF_ERR_FULL or error code
 *
 * Phase 2 classification on lookup:
 *   inserted_ok[i] && hit   → successful_key_hits++
 *   inserted_ok[i] && miss  → successful_key_misses++  (FALSE NEGATIVE)
 *   !inserted_ok[i] && hit  → failed_insert_query_hits++    (spurious hit)
 *   !inserted_ok[i] && miss → failed_insert_query_misses++  (expected miss)
 *
 * Phase 3: attempt deletion only on keys where inserted_ok[i]==1 at even
 * indices. Expected live keys = insert_ok - delete_ok.
 *
 * Barrier-wait before each phase ensures strict ordering + real concurrency. */
static void *bcfthread_worker(void *arg) {
  bcfthread_ctx_t *ctx = (bcfthread_ctx_t *)arg;
  size_t nk = ctx->n_local_keys;

  ctx->inserted_ok = (uint8_t *)calloc(nk, sizeof(uint8_t));
  assert(ctx->inserted_ok != NULL);

  ctx->insert_ok = 0;
  ctx->insert_full = 0;
  ctx->unexpected_error = 0;
  ctx->successful_key_hits = 0;
  ctx->successful_key_misses = 0;
  ctx->failed_insert_query_hits = 0;
  ctx->failed_insert_query_misses = 0;
  ctx->delete_attempted = 0;
  ctx->delete_ok = 0;
  ctx->delete_not_found = 0;
  ctx->delete_unexpected = 0;

  /* Coordinate start — real concurrency */
  if (ctx->barrier)
    barrier_wait_required(ctx->barrier);

  /* Phase 1: insert + record per-key outcome */
  for (size_t i = 0; i < nk; i++) {
    bcf_err_t e = bcf52t_insert(fixture_owner(ctx->bf), ctx->local_keys[i]);
    switch (e) {
    case BCF_OK:
      ctx->insert_ok++;
      ctx->inserted_ok[i] = 1;
      break;
    case BCF_ERR_FULL:
      ctx->insert_full++;
      ctx->inserted_ok[i] = 0;
      break;
    default:
      ctx->unexpected_error++;
      ctx->inserted_ok[i] = 0;
      break;
    }
  }

  if (ctx->barrier)
    barrier_wait_required(ctx->barrier);

  /* Phase 2: lookup with per-key classification */
  for (size_t i = 0; i < nk; i++) {
    int found = bcf52t_lookup(fixture_owner(ctx->bf), ctx->local_keys[i]);
    if (ctx->inserted_ok[i]) {
      if (found)
        ctx->successful_key_hits++;
      else
        ctx->successful_key_misses++;
    } else {
      if (found)
        ctx->failed_insert_query_hits++;
      else
        ctx->failed_insert_query_misses++;
    }
  }

  if (ctx->barrier)
    barrier_wait_required(ctx->barrier);

  /* Phase 3: delete even-indexed keys that were actually inserted */
  for (size_t i = 0; i < nk; i += 2) {
    if (!ctx->inserted_ok[i])
      continue;
    ctx->delete_attempted++;
    bcf_err_t e = bcf52t_delete(fixture_owner(ctx->bf), ctx->local_keys[i]);
    switch (e) {
    case BCF_OK:
      ctx->delete_ok++;
      break;
    case BCF_ERR_NOT_FOUND:
      ctx->delete_not_found++;
      break;
    default:
      ctx->delete_unexpected++;
      break;
    }
  }

  ctx->expected_live_after_delete = ctx->insert_ok - ctx->delete_ok;
  if (ctx->barrier)
    barrier_wait_required(ctx->barrier);
  return NULL;
}

/* ==========================================================================
 * Instruction 6: Concurrent test — disjoint key ranges, barrier-sync
 * Threads start simultaneously via pthread_barrier_t.
 * Keys assigned evenly: thread t gets keys[t..nk) with stride n_threads.
 * Initial count: PTHREAD_N (4). Extend to {1,2,4,8} in main() after passing.
 * ========================================================================== */
static void stepF_concurrent_disjoint(bcf_filter_t *bf, uint64_t *kp, size_t nk,
                                      int n_threads) {
  printf("test_F_concurrent_disjoint(n=%d)... ", n_threads);
  fflush(stdout);

  TEST_ASSERT(n_threads > 0 && n_threads <= 8, "thread count within bounds");
  if (n_threads <= 0 || n_threads > 8)
    return;
  TEST_ASSERT(nk >= (size_t)n_threads, "enough keys for all threads");
  if (nk < (size_t)n_threads)
    return;

  size_t per_thread = nk / (size_t)n_threads;

  bcfthread_ctx_t *threads = calloc((size_t)n_threads, sizeof(bcfthread_ctx_t));
  TEST_ASSERT(threads != NULL, "alloc thread contexts");
  const size_t initial_count = bcf_filter_count(bf);
  concurrent_exact_t exact = {0};
  assert(bcf_filter_enumerate(bf, collect_concurrent_exact,
                          &exact) == BCF_OK);
  pthread_barrier_t barrier;
  PTHREAD_REQUIRE(
      pthread_barrier_init(&barrier, NULL, (unsigned)n_threads + 1u),
      "initialize disjoint barrier");

  /* Assign each thread a disjoint slice */
  for (int t = 0; t < n_threads; t++) {
    threads[t].tid = t;
    threads[t].n_threads = n_threads;
    threads[t].bf = bf;
    threads[t].barrier = &barrier;
    threads[t].n_local_keys = per_thread;
    threads[t].local_keys = kp + (size_t)t * per_thread;
  }

  pthread_t *pth = malloc((size_t)n_threads * sizeof(pthread_t));
  TEST_ASSERT(pth != NULL, "alloc thread ids");

  for (int t = 0; t < n_threads; t++)
    PTHREAD_REQUIRE(
        pthread_create(&pth[t], NULL, bcfthread_worker, &threads[t]),
        "create disjoint worker");

  barrier_wait_required(&barrier); /* release insertion phase */
  barrier_wait_required(&barrier); /* insertion phase complete */
  for (int t = 0; t < n_threads; ++t)
    for (size_t i = 0u; i < threads[t].n_local_keys; ++i)
      if (threads[t].inserted_ok[i])
        concurrent_exact_add(
            &exact, concurrent_canonical(bf, threads[t].local_keys[i]));
  assert_concurrent_exact(bf, &exact);
  barrier_wait_required(&barrier); /* lookup phase complete */
  barrier_wait_required(&barrier); /* deletion phase complete */

  for (int t = 0; t < n_threads; t++)
    PTHREAD_REQUIRE(pthread_join(pth[t], NULL), "join disjoint worker");
  free(pth);

  /* Aggregate per-thread statistics with precise per-key accounting */
  int tot_ok = 0, tot_full = 0, tot_del = 0, tot_err = 0;
  int tot_successful_key_hits = 0;
  int tot_successful_key_misses = 0;
  int tot_failed_insert_query_hits = 0;
  int tot_failed_insert_query_misses = 0;
  int tot_expected_live_after_delete = 0;

  for (int t = 0; t < n_threads; t++) {
    tot_ok += threads[t].insert_ok;
    tot_full += threads[t].insert_full;
    tot_del += threads[t].delete_ok;
    tot_err += threads[t].unexpected_error;
    tot_successful_key_hits += threads[t].successful_key_hits;
    tot_successful_key_misses += threads[t].successful_key_misses;
    tot_failed_insert_query_hits += threads[t].failed_insert_query_hits;
    tot_failed_insert_query_misses += threads[t].failed_insert_query_misses;
    tot_expected_live_after_delete += threads[t].expected_live_after_delete;
  }

  /* Exact post-condition assertions (multiset semantics):
   *
   *  [err]   tot_err == 0            — no unexpected error codes
   *  [ok]    tot_ok > 0              — at least some inserts succeeded
   *  [deep]  exhaustive validation passes — metadata and elements agree
   *  [miss]  tot_successful_key_misses == 0
   *          Every key whose insert returned BCF_OK was found on lookup.
   *          A miss here is a confirmed false-negative (library bug).
   *          Keys whose insert returned BCF_ERR_FULL are NOT required to
   *          be absent on lookup (hash collisions can produce spurious hits),
   *          but those are tracked separately as failed_insert_query_* and
   *          do not invalidate correctness.
   *  [hit]   tot_successful_key_hits == tot_ok
   *          Hits among successfully-inserted keys equal the insert-ok count.
   *  [del]   tot_del == tot_ok / 2
   *          We delete every other inserted key; half should succeed.
   *  [live]  final filter count matches live-key model:
   *          expected_live = sum(insert_ok - delete_ok) across threads.
   *          For disjoint key spaces the library count must equal this value.
   */
  TEST_ASSERT(tot_err == 0, "disjoint: no unexpected errors");
  TEST_ASSERT(tot_ok > 0, "disjoint: at least some inserts");
  TEST_ASSERT(bcf_filter_validate(bf), "disjoint: post-validate");
  TEST_ASSERT(tot_successful_key_misses == 0,
              "disjoint: successful_key_misses == 0");
  TEST_ASSERT(tot_successful_key_hits == tot_ok, "disjoint: hits == insert_ok");
  int delete_attempted = 0;
  int delete_not_found = 0;
  int delete_unexpected = 0;
  for (int t = 0; t < n_threads; ++t) {
    delete_attempted += threads[t].delete_attempted;
    delete_not_found += threads[t].delete_not_found;
    delete_unexpected += threads[t].delete_unexpected;
  }
  TEST_ASSERT(delete_not_found == 0,
              "disjoint: every inserted deletion target remains present");
  TEST_ASSERT(delete_unexpected == 0,
              "disjoint: no unexpected deletion errors");
  TEST_ASSERT(tot_del == delete_attempted,
              "disjoint: every planned deletion succeeds");
  for (int t = 0; t < n_threads; ++t)
    for (size_t i = 0u; i < threads[t].n_local_keys; i += 2u)
      if (threads[t].inserted_ok[i])
        concurrent_exact_remove(
            &exact, concurrent_canonical(bf, threads[t].local_keys[i]));
  assert_concurrent_exact(bf, &exact);

  /* Final count against live-key model */
  size_t live_model = (size_t)tot_expected_live_after_delete;
  TEST_ASSERT(bcf_filter_count(bf) == initial_count + live_model,
              "disjoint: exact final multiset cardinality");
  TEST_ASSERT(tot_failed_insert_query_hits + tot_failed_insert_query_misses ==
                  tot_full,
              "disjoint: queries account for every failed insertion");

  /* Print detailed accounting */
  printf("                   ins=%d full=%d "
         "shits=%d smisses=%d "
         "fihits=%d fimisses=%d "
         "del=%d live_model=%zu\n",
         tot_ok, tot_full, tot_successful_key_hits, tot_successful_key_misses,
         tot_failed_insert_query_hits, tot_failed_insert_query_misses, tot_del,
         live_model);
  fflush(stdout);

  print_thread_summary("disjoint", tot_ok, tot_full, tot_successful_key_hits,
                       tot_successful_key_misses, tot_del, tot_err);
  printf("    OK\n");
  fflush(stdout);

  PTHREAD_REQUIRE(pthread_barrier_destroy(&barrier),
                  "destroy disjoint barrier");
  for (int t = 0; t < n_threads; ++t)
    free(threads[t].inserted_ok);
  free(exact.values);
  free(threads);
}

/* ==========================================================================
 * Instruction 10: Contented access — shared front buckets, varied (m,r)
 * All threads target a small subset of front buckets but use different
 * (m, r) pairs. Creates real eviction pressure and lock contention.
 * ========================================================================== */
static void stepG_contention(bcf_filter_t *bf, const bcf_config_t *cfg,
                             int n_threads) {
  printf("test_G_contention(n=%d)... ", n_threads);
  fflush(stdout);

  size_t keys_per_thread = 300;
  size_t nk = (size_t)n_threads * keys_per_thread;
  uint64_t *cp = malloc(nk * sizeof(uint64_t));
  TEST_ASSERT(cp != NULL, "alloc contention keys");

  gen_contention_keys(cp, nk, cfg, CONTENTION_NF);
  size_t per_thread = keys_per_thread;

  bcfthread_ctx_t *threads = calloc((size_t)n_threads, sizeof(bcfthread_ctx_t));
  TEST_ASSERT(threads != NULL, "alloc thread contexts");
  const size_t initial_count = bcf_filter_count(bf);
  concurrent_exact_t exact = {0};
  assert(bcf_filter_enumerate(bf, collect_concurrent_exact,
                          &exact) == BCF_OK);
  pthread_barrier_t barrier;
  PTHREAD_REQUIRE(
      pthread_barrier_init(&barrier, NULL, (unsigned)n_threads + 1u),
      "initialize contention barrier");

  for (int t = 0; t < n_threads; t++) {
    threads[t].tid = t;
    threads[t].n_threads = n_threads;
    threads[t].bf = bf;
    threads[t].barrier = &barrier;
    threads[t].n_local_keys = per_thread;
    threads[t].local_keys = cp + (size_t)t * per_thread;
  }

  pthread_t *pth = malloc((size_t)n_threads * sizeof(pthread_t));
  TEST_ASSERT(pth != NULL, "alloc thread ids");

  for (int t = 0; t < n_threads; t++)
    PTHREAD_REQUIRE(
        pthread_create(&pth[t], NULL, bcfthread_worker, &threads[t]),
        "create contention worker");

  barrier_wait_required(&barrier);
  barrier_wait_required(&barrier);
  for (int t = 0; t < n_threads; ++t)
    for (size_t i = 0u; i < threads[t].n_local_keys; ++i)
      if (threads[t].inserted_ok[i])
        concurrent_exact_add(
            &exact, concurrent_canonical(bf, threads[t].local_keys[i]));
  assert_concurrent_exact(bf, &exact);
  barrier_wait_required(&barrier);
  barrier_wait_required(&barrier);

  for (int t = 0; t < n_threads; t++)
    PTHREAD_REQUIRE(pthread_join(pth[t], NULL), "join contention worker");
  free(pth);

  /* Same precise three-phase accounting as the disjoint case, now with all
   * keys concentrated into a small set of contended front buckets. */
  int tot_ok = 0, tot_full = 0, tot_err = 0, tot_del = 0;
  int tot_delete_attempted = 0, tot_delete_not_found = 0;
  int tot_delete_unexpected = 0;
  int tot_successful_key_hits = 0;
  int tot_successful_key_misses = 0;
  int tot_failed_insert_query_hits = 0;
  int tot_failed_insert_query_misses = 0;

  for (int t = 0; t < n_threads; t++) {
    tot_ok += threads[t].insert_ok;
    tot_full += threads[t].insert_full;
    tot_err += threads[t].unexpected_error;
    tot_del += threads[t].delete_ok;
    tot_delete_attempted += threads[t].delete_attempted;
    tot_delete_not_found += threads[t].delete_not_found;
    tot_delete_unexpected += threads[t].delete_unexpected;
    tot_successful_key_hits += threads[t].successful_key_hits;
    tot_successful_key_misses += threads[t].successful_key_misses;
    tot_failed_insert_query_hits += threads[t].failed_insert_query_hits;
    tot_failed_insert_query_misses += threads[t].failed_insert_query_misses;
  }

  TEST_ASSERT(tot_err == 0, "contention: no unexpected errors");
  TEST_ASSERT(tot_ok > 0, "contention: at least some inserts");
  TEST_ASSERT(bcf_filter_validate(bf), "contention: post-validate");
  TEST_ASSERT(tot_successful_key_misses == 0,
              "contention: successful_key_misses == 0");
  TEST_ASSERT(tot_successful_key_hits == tot_ok,
              "contention: hits == insert_ok");
  TEST_ASSERT(tot_failed_insert_query_hits + tot_failed_insert_query_misses ==
                  tot_full,
              "contention: queries account for every failed insertion");
  TEST_ASSERT(tot_delete_not_found == 0,
              "contention: every inserted deletion target remains present");
  TEST_ASSERT(tot_delete_unexpected == 0,
              "contention: no unexpected deletion errors");
  TEST_ASSERT(tot_del == tot_delete_attempted,
              "contention: every planned deletion succeeds");
  for (int t = 0; t < n_threads; ++t)
    for (size_t i = 0u; i < threads[t].n_local_keys; i += 2u)
      if (threads[t].inserted_ok[i])
        concurrent_exact_remove(
            &exact, concurrent_canonical(bf, threads[t].local_keys[i]));
  assert_concurrent_exact(bf, &exact);
  TEST_ASSERT(bcf_filter_count(bf) ==
                  initial_count + (size_t)tot_ok - (size_t)tot_del,
              "contention: exact final multiset cardinality");

  print_thread_summary("contention", tot_ok, tot_full, tot_successful_key_hits,
                       tot_successful_key_misses, tot_del, tot_err);
  printf("    OK\n");
  fflush(stdout);

  PTHREAD_REQUIRE(pthread_barrier_destroy(&barrier),
                  "destroy contention barrier");
  for (int t = 0; t < n_threads; ++t)
    free(threads[t].inserted_ok);
  free(exact.values);
  free(threads);
  free(cp);
}

/* ==========================================================================
 * Main entry point
 * ========================================================================== */
typedef struct {
  bcf_x_table_t *table;
  struct bcf52tx_t *public_filter;
  pthread_barrier_t *barrier;
  uint32_t thread_index;
  atomic_uint *failures;
} dynamic_x_thread_context_t;

static bcf_err_t dynamic_x_context_insert(dynamic_x_thread_context_t *context,
                                          uint64_t key) {
  return context->public_filter != NULL
             ? bcf52tx_insert(context->public_filter, key, NULL)
             : bcf_x_table_insert(context->table, key, 3u);
}

static bool dynamic_x_context_lookup(dynamic_x_thread_context_t *context,
                                     uint64_t key) {
  return context->public_filter != NULL
             ? bcf52tx_lookup(context->public_filter, key)
             : bcf_x_table_lookup(context->table, key);
}

static bcf_err_t dynamic_x_context_delete(dynamic_x_thread_context_t *context,
                                          uint64_t key) {
  return context->public_filter != NULL
             ? bcf52tx_delete(context->public_filter, key)
             : bcf_x_table_delete(context->table, key);
}

static void *dynamic_x_thread_worker(void *opaque) {
  dynamic_x_thread_context_t *context = opaque;
  enum { OPERATIONS = 200 };
  uint64_t keys[OPERATIONS];
  for (uint32_t i = 0u; i < OPERATIONS; i++) {
    uint64_t ordinal = (uint64_t)context->thread_index * OPERATIONS + i + 1u;
    keys[i] = UINT64_C(0x9e3779b97f4a7c15) * ordinal;
    if (dynamic_x_context_insert(context, keys[i]) != BCF_OK)
      atomic_fetch_add_explicit(context->failures, 1u, memory_order_relaxed);
  }
  barrier_wait_required(context->barrier);
  for (uint32_t i = 0u; i < OPERATIONS; i++)
    if (!dynamic_x_context_lookup(context, keys[i]))
      atomic_fetch_add_explicit(context->failures, 1u, memory_order_relaxed);
  barrier_wait_required(context->barrier);
  for (uint32_t i = 0u; i < OPERATIONS; i++)
    if (dynamic_x_context_delete(context, keys[i]) != BCF_OK)
      atomic_fetch_add_explicit(context->failures, 1u, memory_order_relaxed);
  return NULL;
}

static void test_bcf52tx_dynamic_x_concurrency(void) {
  enum { THREADS = 4 };
  bcf_x_table_t *table = bcf_x_table_create(BCF_X_PROFILE_52T, 64u, 3u);
  pthread_barrier_t barrier;
  pthread_t threads[THREADS];
  dynamic_x_thread_context_t contexts[THREADS];
  atomic_uint failures = 0u;
  TEST_ASSERT(table != NULL, "create internal dynamic-X BCF52T table");
  if (table == NULL)
    return;
  PTHREAD_REQUIRE(pthread_barrier_init(&barrier, NULL, THREADS),
                  "initialize internal dynamic-X barrier");
  for (uint32_t i = 0u; i < THREADS; i++) {
    contexts[i] = (dynamic_x_thread_context_t){.table = table,
                                               .barrier = &barrier,
                                               .thread_index = i,
                                               .failures = &failures};
    PTHREAD_REQUIRE(pthread_create(&threads[i], NULL, dynamic_x_thread_worker,
                                   &contexts[i]),
                    "start dynamic-X BCF52T worker");
  }
  for (uint32_t i = 0u; i < THREADS; i++)
    PTHREAD_REQUIRE(pthread_join(threads[i], NULL),
                    "join dynamic-X BCF52T worker");
  PTHREAD_REQUIRE(pthread_barrier_destroy(&barrier),
                  "destroy internal dynamic-X barrier");
  TEST_ASSERT(atomic_load_explicit(&failures, memory_order_relaxed) == 0u,
              "concurrent dynamic-X BCF52T point operations");
  TEST_ASSERT(bcf_x_table_count(table) == 0u,
              "concurrent dynamic-X BCF52T final count");
  TEST_ASSERT(bcf_x_table_validate(table),
              "concurrent dynamic-X BCF52T final validation");
  bcf_x_table_destroy(table);

  struct bcf52tx_t *public_filter = bcf52tx_fixture_create(64u);
  failures = 0u;
  TEST_ASSERT(public_filter != NULL, "create public BCF52TX filter");
  if (public_filter == NULL)
    return;
  for (unsigned level = 0u; level < 3u; ++level) {
    bcf_err_t error = BCF_ERR_INTEGRITY;
    struct bcf52tx_t *next = bcf52tx_fixture_expand(public_filter, &error);
    TEST_ASSERT(next != NULL && error == BCF_OK,
                "expand public BCF52TX concurrent fixture");
    bcf52tx_destroy(public_filter);
    public_filter = next;
  }
  PTHREAD_REQUIRE(pthread_barrier_init(&barrier, NULL, THREADS),
                  "initialize public BCF52TX barrier");
  for (uint32_t i = 0u; i < THREADS; i++) {
    contexts[i] = (dynamic_x_thread_context_t){.table = NULL,
                                               .public_filter = public_filter,
                                               .barrier = &barrier,
                                               .thread_index = i,
                                               .failures = &failures};
    PTHREAD_REQUIRE(pthread_create(&threads[i], NULL, dynamic_x_thread_worker,
                                   &contexts[i]),
                    "start public BCF52TX worker");
  }
  for (uint32_t i = 0u; i < THREADS; i++)
    PTHREAD_REQUIRE(pthread_join(threads[i], NULL),
                    "join public BCF52TX worker");
  PTHREAD_REQUIRE(pthread_barrier_destroy(&barrier),
                  "destroy public BCF52TX barrier");
  TEST_ASSERT(atomic_load_explicit(&failures, memory_order_relaxed) == 0u,
              "concurrent public BCF52TX point operations");
  TEST_ASSERT(bcf52tx_count(public_filter) == 0u,
              "concurrent public BCF52TX final count");
  TEST_ASSERT(bcf52tx_validate(public_filter),
              "concurrent public BCF52TX final validation");
  bcf52tx_destroy(public_filter);
}

typedef struct {
  void *filter;
  pthread_barrier_t *barrier;
  size_t count;
  uint32_t thread_index;
  bool contended;
  size_t (*batch_insert)(void *, const uint64_t *, size_t);
  uint64_t (*batch_query)(void *, const uint64_t *, size_t);
  size_t (*batch_delete)(void *, const uint64_t *, size_t);
  bool (*lookup)(void *, uint64_t);
  atomic_uint *failures;
} batch_thread_context_t;

static void *batch_thread_worker(void *opaque) {
  batch_thread_context_t *context = opaque;
  uint64_t keys[65];
  for (size_t i = 0u; i < 65u; ++i) {
    uint64_t ordinal = (uint64_t)context->thread_index * 65u + i + 1u;
    keys[i] =
        context->contended
            ? make_fp((uint32_t)i & 7u,
                      (uint32_t)(i + context->thread_index * 7u) %
                          bcf52t_config.minibuckets,
                      (uint32_t)(i * 13u + context->thread_index * 29u) & 0xffu,
                      &bcf52t_config)
            : ordinal * UINT64_C(0x9e3779b97f4a7c15) ^
                  UINT64_C(0xd1b54a32d192ed03);
  }
  barrier_wait_required(context->barrier);
  if (context->batch_insert(context->filter, keys, context->count) !=
      context->count)
    atomic_fetch_add_explicit(context->failures, 1u, memory_order_relaxed);
  barrier_wait_required(context->barrier);
  uint64_t actual = context->batch_query(context->filter, keys, context->count);
  uint64_t expected = context->count == 64u ? UINT64_MAX
                      : context->count < 64u
                          ? ((UINT64_C(1) << context->count) - 1u)
                          : 0u;
  if (actual != expected)
    atomic_fetch_add_explicit(context->failures, 1u, memory_order_relaxed);
  if (context->count == 65u)
    for (size_t i = 0u; i < context->count; ++i)
      if (!context->lookup(context->filter, keys[i]))
        atomic_fetch_add_explicit(context->failures, 1u, memory_order_relaxed);
  barrier_wait_required(context->barrier);
  if (context->batch_delete(context->filter, keys, context->count) !=
      context->count)
    atomic_fetch_add_explicit(context->failures, 1u, memory_order_relaxed);
  return NULL;
}

static size_t batch_insert_52t(void *filter, const uint64_t *keys, size_t n) {
  return bcf52t_batch_insert(filter, keys, n).completed;
}
static uint64_t batch_query_52t(void *filter, const uint64_t *keys,
                                size_t n) {
  return bcf52t_batch_query(filter, keys, n);
}
static size_t batch_delete_52t(void *filter, const uint64_t *keys, size_t n) {
  return bcf52t_batch_delete(filter, keys, n).completed;
}
static bool lookup_52t(void *filter, uint64_t key) {
  return bcf52t_lookup(filter, key);
}
static size_t batch_insert_52tx(void *filter, const uint64_t *keys, size_t n) {
  return bcf52tx_batch_insert(filter, keys, n).completed;
}
static uint64_t batch_query_52tx(void *filter, const uint64_t *keys,
                                 size_t n) {
  return bcf52tx_batch_query(filter, keys, n);
}
static size_t batch_delete_52tx(void *filter, const uint64_t *keys, size_t n) {
  return bcf52tx_batch_delete(filter, keys, n).completed;
}
static bool lookup_52tx(void *filter, uint64_t key) {
  return bcf52tx_lookup(filter, key);
}

static void test_concurrent_batches(void) {
  static const size_t sizes[] = {0u, 1u, 63u, 64u, 65u};
  static const unsigned fixed_levels[] = {0u, 1u, 3u, 6u, 7u};
  static const unsigned x_levels[] = {0u, 1u, 2u, 3u};
  enum { THREADS = 4 };
  for (unsigned dynamic_x = 0u; dynamic_x <= 1u; ++dynamic_x) {
    const unsigned *levels = dynamic_x ? x_levels : fixed_levels;
    size_t level_count = dynamic_x
                             ? sizeof(x_levels) / sizeof(x_levels[0])
                             : sizeof(fixed_levels) / sizeof(fixed_levels[0]);
    for (size_t li = 0u; li < level_count; ++li) {
      for (unsigned contended = 0u; contended <= 1u; ++contended) {
        for (size_t s = 0u; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
          void *filter = dynamic_x ? (void *)bcf52tx_fixture_create(128u)
                                   : (void *)bcf52t_fixture_create(128u);
          TEST_ASSERT(filter != NULL, "create concurrent batch filter");
          if (filter == NULL)
            continue;
          for (unsigned level = 0u; level < levels[li]; ++level) {
            bcf_err_t error = BCF_ERR_INTEGRITY;
            void *next = dynamic_x ? (void *)bcf52tx_fixture_expand(filter, &error)
                                   : (void *)bcf52t_fixture_expand(filter, &error);
            TEST_ASSERT(next != NULL && error == BCF_OK,
                        "expand concurrent batch fixture");
            if (dynamic_x)
              bcf52tx_destroy(filter);
            else
              bcf52t_destroy(filter);
            filter = next;
          }
          pthread_barrier_t barrier;
          PTHREAD_REQUIRE(pthread_barrier_init(&barrier, NULL, THREADS),
                          "initialize concurrent batch barrier");
          pthread_t threads[THREADS];
          batch_thread_context_t contexts[THREADS];
          atomic_uint failures = 0u;
          for (uint32_t thread = 0u; thread < THREADS; ++thread) {
            contexts[thread] = (batch_thread_context_t){
                .filter = filter,
                .barrier = &barrier,
                .count = sizes[s],
                .thread_index = thread,
                .contended = contended != 0u,
                .batch_insert =
                    dynamic_x ? batch_insert_52tx : batch_insert_52t,
                .batch_query = dynamic_x ? batch_query_52tx : batch_query_52t,
                .batch_delete =
                    dynamic_x ? batch_delete_52tx : batch_delete_52t,
                .lookup = dynamic_x ? lookup_52tx : lookup_52t,
                .failures = &failures,
            };
            PTHREAD_REQUIRE(pthread_create(&threads[thread], NULL,
                                           batch_thread_worker,
                                           &contexts[thread]),
                            "create concurrent batch worker");
          }
          for (uint32_t thread = 0u; thread < THREADS; ++thread)
            PTHREAD_REQUIRE(pthread_join(threads[thread], NULL),
                            "join concurrent batch worker");
          PTHREAD_REQUIRE(pthread_barrier_destroy(&barrier),
                          "destroy concurrent batch barrier");
          TEST_ASSERT(atomic_load_explicit(&failures, memory_order_relaxed) ==
                          0u,
                      "concurrent batch operations preserve input semantics");
          TEST_ASSERT(dynamic_x ? bcf52tx_count(filter) == 0u
                                : bcf52t_count(filter) == 0u,
                      "concurrent batch final count");
          TEST_ASSERT(dynamic_x ? bcf52tx_validate(filter)
                                : bcf52t_validate(filter),
                      "concurrent batch final validation");
          if (dynamic_x)
            bcf52tx_destroy(filter);
          else
            bcf52t_destroy(filter);
        }
      }
    }
  }
}

typedef struct {
  void *filter;
  pthread_barrier_t *barrier;
  const uint64_t *batch_add;
  const uint64_t *batch_remove;
  const uint64_t *scalar_add;
  const uint64_t *stable;
  bool dynamic_x;
  uint32_t role;
  uint32_t schedule_seed;
  atomic_uint *failures;
  bcf_x_test_events_t events;
} mixed_thread_context_t;

static bcf_err_t mixed_insert(void *filter, bool dynamic_x, uint64_t key) {
  return dynamic_x ? bcf52tx_insert(filter, key, NULL) : bcf52t_insert(filter, key);
}

static bcf_err_t mixed_delete(void *filter, bool dynamic_x, uint64_t key) {
  return dynamic_x ? bcf52tx_delete(filter, key) : bcf52t_delete(filter, key);
}

static bool mixed_lookup(void *filter, bool dynamic_x, uint64_t key) {
  return dynamic_x ? bcf52tx_lookup(filter, key) : bcf52t_lookup(filter, key);
}

typedef struct {
  uint64_t fingerprint;
  uint32_t length;
} mixed_record_t;

typedef struct {
  mixed_record_t records[512];
  size_t count;
} mixed_records_t;

static bool collect_mixed_fixed(uint64_t fingerprint, void *opaque) {
  mixed_records_t *records = opaque;
  TEST_ASSERT(records->count < 512u, "mixed enumeration capacity");
  records->records[records->count++].fingerprint = fingerprint;
  return true;
}

static bool collect_mixed_x(uint64_t fingerprint, uint32_t retained_x,
                            void *opaque) {
  mixed_records_t *records = opaque;
  TEST_ASSERT(records->count < 512u, "mixed enumeration capacity");
  records->records[records->count++] =
      (mixed_record_t){.fingerprint = fingerprint, .length = retained_x};
  return true;
}

static int compare_mixed_record(const void *left, const void *right) {
  const mixed_record_t *a = left, *b = right;
  if (a->fingerprint != b->fingerprint)
    return a->fingerprint < b->fingerprint ? -1 : 1;
  return (a->length > b->length) - (a->length < b->length);
}

static void mixed_records_add_events(mixed_records_t *records,
                                     const bcf_x_test_events_t *events) {
  TEST_ASSERT(!events->event_log_overflow,
              "mixed X event log did not overflow");
  TEST_ASSERT(events->inserted_event_count <= BCF_X_TEST_EVENT_LOG_CAPACITY,
              "mixed X insertion event count");
  for (uint32_t i = 0u; i < events->inserted_event_count; ++i) {
    TEST_ASSERT(records->count < 512u, "mixed expected insertion capacity");
    records->records[records->count++] = (mixed_record_t){
        events->inserted_fingerprints[i], events->inserted_lengths[i]};
  }
}

static void mixed_records_remove_events(mixed_records_t *records,
                                        const bcf_x_test_events_t *events) {
  TEST_ASSERT(!events->event_log_overflow,
              "mixed X event log did not overflow");
  TEST_ASSERT(events->deleted_event_count <= BCF_X_TEST_EVENT_LOG_CAPACITY,
              "mixed X deletion event count");
  for (uint32_t i = 0u; i < events->deleted_event_count; ++i) {
    size_t found = SIZE_MAX;
    for (size_t j = 0u; j < records->count; ++j)
      if (records->records[j].fingerprint == events->deleted_fingerprints[i] &&
          records->records[j].length == events->deleted_lengths[i]) {
        found = j;
        break;
      }
    TEST_ASSERT(found != SIZE_MAX, "mixed X deletion names a live record");
    if (found != SIZE_MAX)
      records->records[found] = records->records[--records->count];
  }
}

static void assert_mixed_exact(void *filter, bool dynamic_x,
                               const uint64_t expected[163],
                               const mixed_records_t *expected_x) {
  mixed_records_t actual = {0};
  if (!dynamic_x) {
    TEST_ASSERT(bcf52t_enumerate(filter, collect_mixed_fixed, &actual) ==
                    BCF_OK,
                "enumerate mixed BCF52T state");
    bool used[163] = {0};
    for (size_t i = 0u; i < actual.count; ++i) {
      bool found = false;
      for (size_t j = 0u; j < 163u; ++j)
        if (!used[j] && actual.records[i].fingerprint == expected[j]) {
          used[j] = true;
          found = true;
          break;
        }
      TEST_ASSERT(found, "mixed BCF52T exact multiset member");
    }
    TEST_ASSERT(actual.count == 163u, "mixed BCF52T exact multiset size");
    return;
  }

  TEST_ASSERT(bcf52tx_enumerate(filter, collect_mixed_x, &actual) ==
                  BCF_OK,
              "enumerate mixed BCF52TX records");
  mixed_records_t sorted_expected = *expected_x;
  qsort(actual.records, actual.count, sizeof(actual.records[0]),
        compare_mixed_record);
  qsort(sorted_expected.records, sorted_expected.count,
        sizeof(sorted_expected.records[0]), compare_mixed_record);
  TEST_ASSERT(actual.count == 163u, "mixed BCF52TX exact multiset size");
  TEST_ASSERT(actual.count == sorted_expected.count,
              "mixed BCF52TX expected multiset size");
  TEST_ASSERT(actual.count == 0u ||
                  memcmp(actual.records, sorted_expected.records,
                         actual.count * sizeof(actual.records[0])) == 0,
              "mixed BCF52TX canonical fingerprint multiset");
}

static void capacity_snapshot(void *filter, bool dynamic_x,
                              mixed_records_t *records) {
  *records = (mixed_records_t){0};
  bcf_err_t status =
      dynamic_x ? bcf52tx_enumerate(filter, collect_mixed_x, records)
                : bcf52t_enumerate(filter, collect_mixed_fixed, records);
  TEST_ASSERT(status == BCF_OK, "capacity-history enumeration");
  qsort(records->records, records->count, sizeof(records->records[0]),
        compare_mixed_record);
}

static bool capacity_snapshots_equal(const mixed_records_t *left,
                                     const mixed_records_t *right) {
  return left->count == right->count &&
         (left->count == 0u ||
          memcmp(left->records, right->records,
                 left->count * sizeof(left->records[0])) == 0);
}

/* Construct a reachable state in which current front one and both of its
 * distinct backyard choices are full. The returned candidate is the first
 * transactional FULL insertion; deleting resident subsequently creates the
 * promotion/insert race used below. */
static void *capacity_history_fixture(bool dynamic_x, uint32_t level,
                                      uint64_t *candidate, uint64_t *resident) {
  enum { BASE_FRONTS = 8 };
  void *filter = dynamic_x ? (void *)bcf52tx_fixture_create(BASE_FRONTS)
                           : (void *)bcf52t_fixture_create(BASE_FRONTS);
  TEST_ASSERT(filter != NULL, "capacity-history filter creation");
  if (filter == NULL)
    return NULL;

  /* Insert one future-front record in each epoch. At the final level these
   * records coexist with newly selected widths and make the X fixture a
   * genuine mixed-lifetime state. */
  for (uint32_t depth = 0u; depth < level; ++depth) {
    uint32_t final_low_bits = BCF52T_REM_BITS - level;
    uint64_t epoch =
        (((uint64_t)BCF52T_M + (BCF52T_M - 1u - depth)) << final_low_bits) |
        ((UINT64_C(1) << final_low_bits) - 1u);
    TEST_ASSERT((dynamic_x ? bcf52tx_insert(filter, epoch, NULL)
                           : bcf52t_insert(filter, epoch)) == BCF_OK,
                "capacity-history epoch insertion");
    bcf_err_t error = BCF_ERR_INTEGRITY;
    void *next = dynamic_x ? (void *)bcf52tx_fixture_expand(filter, &error)
                           : (void *)bcf52t_fixture_expand(filter, &error);
    TEST_ASSERT(next != NULL && error == BCF_OK, "capacity-history expansion");
    if (dynamic_x)
      bcf52tx_destroy(filter);
    else
      bcf52t_destroy(filter);
    filter = next;
    if (filter == NULL)
      return NULL;
  }

  uint32_t low_bits = BCF52T_REM_BITS - level;
  uint32_t remainder_values = UINT32_C(1) << low_bits;
  uint64_t alias_period = ((uint64_t)BASE_FRONTS * BCF52T_M) << BCF52T_REM_BITS;
  *resident = 0u;
  *candidate = 0u;
  for (uint64_t ordinal = 0u; ordinal < 4096u; ++ordinal) {
    uint64_t pair = ordinal % ((uint64_t)BCF52T_M * remainder_values);
    uint32_t minibucket = (uint32_t)(pair / remainder_values);
    uint32_t remainder = (uint32_t)(pair % remainder_values);
    uint64_t extension = ordinal / ((uint64_t)BCF52T_M * remainder_values);
    uint64_t key = (((uint64_t)BCF52T_M + minibucket) << low_bits) | remainder;
    key += alias_period * extension;
    if (ordinal == 0u)
      *resident = key;
    if (dynamic_x)
      bcf_x_test_events_reset();
    else
      bcf_test_operation_events_reset();
    bcf_err_t status =
        dynamic_x ? bcf52tx_insert(filter, key, NULL) : bcf52t_insert(filter, key);
    if (status == BCF_ERR_FULL) {
      *candidate = key;
      if (dynamic_x) {
        bcf_x_test_events_t events = bcf_x_test_events_get();
        for (uint32_t length = 0u; length <= level; ++length)
          TEST_ASSERT(events.length_attempts[length] != 0u ||
                          events.length_preflight_skipped[length] != 0u,
                      "FULL X insertion classified every legal width");
      } else {
        bcf_test_operation_events_t events = bcf_test_operation_events_get();
        /* A managed threaded insert retries after obtaining writer ownership.
         * This frozen-level fixture has no candidate to build, so both the
         * admitted attempt and the serialized retry observe the full pair. */
        TEST_ASSERT(events.both_choices_full == 2u,
                    "FULL fixed insertion and managed retry observed full choices");
      }
      break;
    }
    TEST_ASSERT(status == BCF_OK, "capacity-history pressure insertion");
  }
  TEST_ASSERT(*resident != 0u && *candidate != 0u,
              "capacity-history reached exact placement boundary");
  TEST_ASSERT(dynamic_x ? bcf52tx_validate(filter) : bcf52t_validate(filter),
              "capacity-history fixture validation");
  return filter;
}

static int capacity_history_step(void *filter, bool dynamic_x,
                                 history_op_t operation, uint64_t key) {
  if (operation == HIST_INSERT)
    return dynamic_x ? (int)bcf52tx_insert(filter, key, NULL)
                     : (int)bcf52t_insert(filter, key);
  if (operation == HIST_DELETE)
    return dynamic_x ? (int)bcf52tx_delete(filter, key)
                     : (int)bcf52t_delete(filter, key);
  return 100 +
         (dynamic_x ? bcf52tx_lookup(filter, key) : bcf52t_lookup(filter, key));
}

static bool capacity_history_matches_order(const history_ctx_t history[3],
                                           const unsigned order[3],
                                           bool dynamic_x, uint32_t level,
                                           const mixed_records_t *actual) {
  for (unsigned position = 0u; position < 3u; ++position)
    for (unsigned later = position + 1u; later < 3u; ++later)
      if (history_precedes(history, order[later], order[position]))
        return false;
  uint64_t candidate, resident;
  void *sequential =
      capacity_history_fixture(dynamic_x, level, &candidate, &resident);
  if (sequential == NULL)
    return false;
  bool matches = candidate == history[0].key && resident == history[1].key;
  for (unsigned position = 0u; position < 3u && matches; ++position) {
    unsigned operation = order[position];
    int result = capacity_history_step(sequential, dynamic_x,
                                       history[operation].operation,
                                       history[operation].key);
    matches = result == history[operation].result;
  }
  mixed_records_t expected;
  capacity_snapshot(sequential, dynamic_x, &expected);
  matches &= capacity_snapshots_equal(&expected, actual);
  if (dynamic_x)
    bcf52tx_destroy(sequential);
  else
    bcf52t_destroy(sequential);
  return matches;
}

static void test_capacity_boundary_histories(void) {
  static const unsigned permutations[6][3] = {{0u, 1u, 2u}, {0u, 2u, 1u},
                                              {1u, 0u, 2u}, {1u, 2u, 0u},
                                              {2u, 0u, 1u}, {2u, 1u, 0u}};
  static const uint32_t fixed_levels[] = {0u, 3u, 7u};
  static const uint32_t x_levels[] = {0u, 1u, 2u, 3u};
#if defined(__SANITIZE_THREAD__)
  const unsigned repetitions = 8u;
#else
  const unsigned repetitions = 64u;
#endif
  for (bool dynamic_x = false;; dynamic_x = true) {
    const uint32_t *levels = dynamic_x ? x_levels : fixed_levels;
    size_t level_count = dynamic_x
                             ? sizeof(x_levels) / sizeof(x_levels[0])
                             : sizeof(fixed_levels) / sizeof(fixed_levels[0]);
    static const history_ops_t fixed_ops = {
        history_bcf52t_insert, history_bcf52t_lookup, history_bcf52t_delete,
        history_bcf52t_count};
    static const history_ops_t x_ops = {
        history_bcf52tx_insert, history_bcf52tx_lookup, history_bcf52tx_delete,
        history_bcf52tx_count};
    const history_ops_t *ops = dynamic_x ? &x_ops : &fixed_ops;
    for (size_t li = 0u; li < level_count; ++li) {
      for (unsigned repetition = 0u; repetition < repetitions; ++repetition) {
        uint64_t candidate, resident;
        void *filter = capacity_history_fixture(dynamic_x, levels[li],
                                                &candidate, &resident);
        if (filter == NULL)
          continue;
        pthread_barrier_t barrier;
        PTHREAD_REQUIRE(pthread_barrier_init(&barrier, NULL, 3u),
                        "initialize capacity-history barrier");
        _Atomic unsigned clock = 0u;
        history_ctx_t history[3] = {
            {.bf = filter,
             .ops = ops,
             .barrier = &barrier,
             .clock = &clock,
             .key = candidate,
             .operation = HIST_INSERT},
            {.bf = filter,
             .ops = ops,
             .barrier = &barrier,
             .clock = &clock,
             .key = resident,
             .operation = HIST_DELETE},
            {.bf = filter,
             .ops = ops,
             .barrier = &barrier,
             .clock = &clock,
             .key = candidate,
             .operation = HIST_LOOKUP},
        };
        pthread_t threads[3];
        for (unsigned i = 0u; i < 3u; ++i)
          PTHREAD_REQUIRE(
              pthread_create(&threads[i], NULL, history_worker, &history[i]),
              "start capacity-history worker");
        for (unsigned i = 0u; i < 3u; ++i)
          PTHREAD_REQUIRE(pthread_join(threads[i], NULL),
                          "join capacity-history worker");
        PTHREAD_REQUIRE(pthread_barrier_destroy(&barrier),
                        "destroy capacity-history barrier");
        mixed_records_t actual;
        capacity_snapshot(filter, dynamic_x, &actual);
        bool linearizable = false;
        for (unsigned p = 0u; p < 6u && !linearizable; ++p)
          linearizable = capacity_history_matches_order(
              history, permutations[p], dynamic_x, levels[li], &actual);
        TEST_ASSERT(linearizable,
                    "capacity-boundary history has an exact serialization");
        TEST_ASSERT(dynamic_x ? bcf52tx_validate(filter)
                              : bcf52t_validate(filter),
                    "capacity-boundary final validation");
        if (dynamic_x)
          bcf52tx_destroy(filter);
        else
          bcf52t_destroy(filter);
      }
    }
    if (dynamic_x)
      break;
  }
}

typedef enum {
  BATCH_FIXTURE_SIMPLE,
  BATCH_FIXTURE_ALIAS,
  BATCH_FIXTURE_CAPACITY,
} batch_fixture_t;

typedef enum {
  BATCH_KEY_PRIMARY,
  BATCH_KEY_ALIAS,
  BATCH_KEY_RESIDENT,
  BATCH_KEY_CANDIDATE,
  BATCH_KEY_SECONDARY,
  BATCH_KEY_TERTIARY,
  BATCH_KEY_QUATERNARY,
  BATCH_KEY_COUNT,
} batch_key_t;

typedef struct {
  batch_fixture_t fixture;
  size_t initial;
  history_op_t operation[2];
  uint32_t element_count[2];
  batch_key_t key[2][4];
} batch_history_case_t;

typedef struct {
  void *filter;
  bool dynamic_x;
  pthread_barrier_t *barrier;
  _Atomic unsigned *clock;
  history_op_t operation;
  uint64_t keys[BATCH_KEY_COUNT];
  uint32_t element_count;
  uint32_t yields;
  unsigned invocation, response;
  uint64_t result;
  bcf_err_t batch_error;
} batch_history_call_t;

typedef struct {
  void *filter;
  uint64_t keys[BATCH_KEY_COUNT];
} batch_history_fixture_t;

static bcf_err_t batch_history_insert(void *filter, bool dynamic_x,
                                      uint64_t key) {
  return dynamic_x ? bcf52tx_insert(filter, key, NULL) : bcf52t_insert(filter, key);
}

static bcf_err_t batch_history_delete(void *filter, bool dynamic_x,
                                      uint64_t key) {
  return dynamic_x ? bcf52tx_delete(filter, key) : bcf52t_delete(filter, key);
}

static bool batch_history_lookup(void *filter, bool dynamic_x,
                                 uint64_t key) {
  return dynamic_x ? bcf52tx_lookup(filter, key) : bcf52t_lookup(filter, key);
}

static int batch_history_point_step(void *filter, bool dynamic_x,
                                    history_op_t operation, uint64_t key) {
  if (operation == HIST_INSERT)
    return (int)batch_history_insert(filter, dynamic_x, key);
  if (operation == HIST_DELETE)
    return (int)batch_history_delete(filter, dynamic_x, key);
  return 100 + batch_history_lookup(filter, dynamic_x, key);
}

static void *batch_history_worker(void *opaque) {
  batch_history_call_t *call = opaque;
  barrier_wait_required(call->barrier);
  for (uint32_t i = 0u; i < call->yields; ++i)
    sched_yield();
  call->invocation =
      atomic_fetch_add_explicit(call->clock, 1u, memory_order_relaxed);
  if (call->element_count == 1u) {
    call->result = (uint64_t)batch_history_point_step(
        call->filter, call->dynamic_x, call->operation, call->keys[0]);
  } else if (call->operation == HIST_INSERT) {
    bcf_batch_result_t result = call->dynamic_x
                       ? bcf52tx_batch_insert(call->filter, call->keys,
                                              call->element_count)
                       : bcf52t_batch_insert(call->filter, call->keys,
                                             call->element_count);
    call->result = result.completed;
    call->batch_error = result.error;
  } else if (call->operation == HIST_DELETE) {
    bcf_batch_result_t result = call->dynamic_x
                       ? bcf52tx_batch_delete(call->filter, call->keys,
                                              call->element_count)
                       : bcf52t_batch_delete(call->filter, call->keys,
                                             call->element_count);
    call->result = result.completed;
    call->batch_error = result.error;
  } else {
    call->result = call->dynamic_x
                       ? bcf52tx_batch_query(call->filter, call->keys,
                                             call->element_count)
                       : bcf52t_batch_query(call->filter, call->keys,
                                            call->element_count);
  }
  call->response =
      atomic_fetch_add_explicit(call->clock, 1u, memory_order_relaxed);
  return NULL;
}

static void batch_history_destroy_fixture(batch_history_fixture_t *fixture,
                                          bool dynamic_x) {
  if (dynamic_x)
    bcf52tx_destroy(fixture->filter);
  else
    bcf52t_destroy(fixture->filter);
  fixture->filter = NULL;
}

static batch_history_fixture_t
batch_history_build_fixture(batch_fixture_t kind, bool dynamic_x,
                            uint32_t level, size_t initial) {
  batch_history_fixture_t fixture = {0};
  if (kind == BATCH_FIXTURE_CAPACITY) {
    fixture.filter = capacity_history_fixture(
        dynamic_x, level, &fixture.keys[BATCH_KEY_CANDIDATE],
        &fixture.keys[BATCH_KEY_RESIDENT]);
    return fixture;
  }

  fixture.filter = history_empty_at_level(dynamic_x, level);
  if (fixture.filter == NULL)
    return fixture;
  uint32_t low_bits = BCF52T_REM_BITS - level;
  uint64_t low_mask = (UINT64_C(1) << low_bits) - 1u;
#define BATCH_LEVEL_KEY(front_, mini_, remainder_)                             \
  ((((uint64_t)(front_) * BCF52T_M + (mini_)) << low_bits) |                  \
   ((remainder_) & low_mask))
  fixture.keys[BATCH_KEY_PRIMARY] = BATCH_LEVEL_KEY(0u, 3u, 0x6du);
  fixture.keys[BATCH_KEY_ALIAS] = fixture.keys[BATCH_KEY_PRIMARY];
  fixture.keys[BATCH_KEY_SECONDARY] =
      BATCH_LEVEL_KEY(level != 0u ? 1u : 0u, 7u, 0x91u);
  fixture.keys[BATCH_KEY_TERTIARY] =
      BATCH_LEVEL_KEY(level > 1u ? 2u : 0u, 11u, 0xb7u);
  fixture.keys[BATCH_KEY_QUATERNARY] =
      BATCH_LEVEL_KEY(level > 1u ? 3u : 0u, 17u, 0xd3u);
#undef BATCH_LEVEL_KEY

  if (kind == BATCH_FIXTURE_ALIAS && dynamic_x) {
    bcf_x_geometry_t geometry;
    bcf_x_decoded_t stored = {.front_bucket = 0u,
                              .minibucket = 3u,
                              .low_remainder = 5u,
                              .extension = 0u,
                              .length = 0u};
    bcf_x_decoded_t alias = stored;
    alias.length = level;
    alias.extension = (UINT32_C(1) << level) - 1u;
    TEST_ASSERT(level != 0u && bcf_x_geometry(BCF_X_PROFILE_52T, &geometry),
                "construct X prefix-alias geometry");
    TEST_ASSERT(bcf_x_encode(&geometry, 1u, level, &stored,
                             &fixture.keys[BATCH_KEY_PRIMARY]),
                "encode X prefix resident");
    TEST_ASSERT(bcf_x_encode(&geometry, 1u, level, &alias,
                             &fixture.keys[BATCH_KEY_ALIAS]),
                "encode X prefix alias");
    bcf_x_table_t *table = bcf_test_bcf52tx_table(fixture.filter);
    for (size_t i = 0u; i < initial; ++i)
      TEST_ASSERT(bcf_x_table_insert(table,
                                     fixture.keys[BATCH_KEY_PRIMARY], 0u) ==
                      BCF_OK,
                  "insert exact X0 prefix resident");
    return fixture;
  }

  if (kind == BATCH_FIXTURE_ALIAS)
    fixture.keys[BATCH_KEY_ALIAS] +=
        ((uint64_t)BCF52T_M << BCF52T_REM_BITS);
  for (size_t i = 0u; i < initial; ++i)
    TEST_ASSERT(batch_history_insert(fixture.filter, dynamic_x,
                                     fixture.keys[BATCH_KEY_PRIMARY]) == BCF_OK,
                "insert batch-history resident");
  return fixture;
}

static bool batch_history_order_obeys_calls(
    const batch_history_call_t calls[2], const uint8_t order[8], size_t count) {
  if (calls[0].response < calls[1].invocation) {
    bool seen_second = false;
    for (size_t i = 0u; i < count; ++i) {
      seen_second |= order[i] == 1u;
      if (seen_second && order[i] == 0u)
        return false;
    }
  }
  if (calls[1].response < calls[0].invocation) {
    bool seen_first = false;
    for (size_t i = 0u; i < count; ++i) {
      seen_first |= order[i] == 0u;
      if (seen_first && order[i] == 1u)
        return false;
    }
  }
  return true;
}

static bool batch_history_replay(const batch_history_case_t *test_case,
                                 bool dynamic_x, uint32_t level,
                                 const batch_history_call_t actual[2],
                                 const mixed_records_t *actual_records,
                                 const uint8_t order[8], size_t order_count) {
  if (!batch_history_order_obeys_calls(actual, order, order_count))
    return false;
  batch_history_fixture_t replay = batch_history_build_fixture(
      test_case->fixture, dynamic_x, level, test_case->initial);
  if (replay.filter == NULL)
    return false;

  uint32_t next_element[2] = {0u, 0u};
  uint64_t expected[2] = {0u, 0u};
  bcf_err_t expected_error[2] = {BCF_OK, BCF_OK};
  for (size_t position = 0u; position < order_count; ++position) {
    uint32_t call = order[position];
    uint32_t element = next_element[call]++;
    /* A failed mutation ends this call; suffix slots in the interleaving
     * enumeration are no-ops rather than attempted filter operations. */
    if (expected_error[call] != BCF_OK)
      continue;
    uint64_t key = replay.keys[test_case->key[call][element]];
    int point = batch_history_point_step(replay.filter, dynamic_x,
                                         test_case->operation[call], key);
    if (test_case->element_count[call] == 1u) {
      expected[call] = (uint64_t)point;
    } else if (test_case->operation[call] == HIST_LOOKUP) {
      if (point == 101)
        expected[call] |= UINT64_C(1) << element;
    } else if (point == BCF_OK) {
      expected[call]++;
    } else {
      expected_error[call] = (bcf_err_t)point;
    }
  }

  mixed_records_t expected_records;
  capacity_snapshot(replay.filter, dynamic_x, &expected_records);
  bool matches = expected[0] == actual[0].result &&
                 expected[1] == actual[1].result &&
                 expected_error[0] == actual[0].batch_error &&
                 expected_error[1] == actual[1].batch_error &&
                 capacity_snapshots_equal(&expected_records, actual_records);
  batch_history_destroy_fixture(&replay, dynamic_x);
  return matches;
}

static bool batch_history_find_serialization(
    const batch_history_case_t *test_case, bool dynamic_x, uint32_t level,
    const batch_history_call_t actual[2],
    const mixed_records_t *actual_records, uint8_t order[8], size_t position,
    uint32_t used[2]) {
  size_t total = test_case->element_count[0] + test_case->element_count[1];
  if (position == total)
    return batch_history_replay(test_case, dynamic_x, level, actual,
                                actual_records, order, total);
  for (uint32_t call = 0u; call < 2u; ++call) {
    if (used[call] == test_case->element_count[call])
      continue;
    order[position] = (uint8_t)call;
    used[call]++;
    if (batch_history_find_serialization(test_case, dynamic_x, level, actual,
                                         actual_records, order, position + 1u,
                                         used))
      return true;
    used[call]--;
  }
  return false;
}

static void test_overlapping_batch_histories(void) {
#define REPEATED_BATCH_KEYS(first_, second_)                                   \
  {{(first_), (first_), (first_), (first_)},                                  \
   {(second_), (second_), (second_), (second_)}}
#define MIXED_BATCH_KEYS                                                       \
  {{BATCH_KEY_PRIMARY, BATCH_KEY_SECONDARY, BATCH_KEY_TERTIARY,                \
    BATCH_KEY_QUATERNARY},                                                     \
   {BATCH_KEY_SECONDARY, BATCH_KEY_PRIMARY, BATCH_KEY_QUATERNARY,              \
    BATCH_KEY_TERTIARY}}
  static const batch_history_case_t cases[] = {
      {BATCH_FIXTURE_SIMPLE,
       0u,
       {HIST_INSERT, HIST_DELETE},
       {2u, 1u},
       REPEATED_BATCH_KEYS(BATCH_KEY_PRIMARY, BATCH_KEY_PRIMARY)},
      {BATCH_FIXTURE_SIMPLE,
       1u,
       {HIST_DELETE, HIST_INSERT},
       {2u, 1u},
       REPEATED_BATCH_KEYS(BATCH_KEY_PRIMARY, BATCH_KEY_PRIMARY)},
      {BATCH_FIXTURE_SIMPLE,
       2u,
       {HIST_DELETE, HIST_DELETE},
       {2u, 1u},
       REPEATED_BATCH_KEYS(BATCH_KEY_PRIMARY, BATCH_KEY_PRIMARY)},
      {BATCH_FIXTURE_SIMPLE,
       0u,
       {HIST_LOOKUP, HIST_INSERT},
       {2u, 1u},
       REPEATED_BATCH_KEYS(BATCH_KEY_PRIMARY, BATCH_KEY_PRIMARY)},
      {BATCH_FIXTURE_SIMPLE,
       1u,
       {HIST_LOOKUP, HIST_DELETE},
       {2u, 1u},
       REPEATED_BATCH_KEYS(BATCH_KEY_PRIMARY, BATCH_KEY_PRIMARY)},
      {BATCH_FIXTURE_SIMPLE,
       0u,
       {HIST_INSERT, HIST_DELETE},
       {2u, 2u},
       REPEATED_BATCH_KEYS(BATCH_KEY_PRIMARY, BATCH_KEY_PRIMARY)},
      {BATCH_FIXTURE_SIMPLE,
       2u,
       {HIST_DELETE, HIST_INSERT},
       {2u, 2u},
       REPEATED_BATCH_KEYS(BATCH_KEY_PRIMARY, BATCH_KEY_PRIMARY)},
      {BATCH_FIXTURE_SIMPLE,
       2u,
       {HIST_DELETE, HIST_INSERT},
       {3u, 3u},
       REPEATED_BATCH_KEYS(BATCH_KEY_PRIMARY, BATCH_KEY_PRIMARY)},
      {BATCH_FIXTURE_SIMPLE,
       4u,
       {HIST_DELETE, HIST_LOOKUP},
       {4u, 4u},
       REPEATED_BATCH_KEYS(BATCH_KEY_PRIMARY, BATCH_KEY_PRIMARY)},
      {BATCH_FIXTURE_ALIAS,
       1u,
       {HIST_LOOKUP, HIST_DELETE},
       {2u, 1u},
       REPEATED_BATCH_KEYS(BATCH_KEY_ALIAS, BATCH_KEY_PRIMARY)},
      {BATCH_FIXTURE_ALIAS,
       2u,
       {HIST_DELETE, HIST_INSERT},
       {2u, 1u},
       REPEATED_BATCH_KEYS(BATCH_KEY_ALIAS, BATCH_KEY_PRIMARY)},
      {BATCH_FIXTURE_CAPACITY,
       0u,
       {HIST_INSERT, HIST_DELETE},
       {2u, 1u},
       REPEATED_BATCH_KEYS(BATCH_KEY_CANDIDATE, BATCH_KEY_RESIDENT)},
      {BATCH_FIXTURE_CAPACITY,
       0u,
       {HIST_INSERT, HIST_DELETE},
       {2u, 2u},
       REPEATED_BATCH_KEYS(BATCH_KEY_CANDIDATE, BATCH_KEY_RESIDENT)},
      {BATCH_FIXTURE_SIMPLE,
       0u,
       {HIST_INSERT, HIST_DELETE},
       {4u, 4u},
       MIXED_BATCH_KEYS},
      {BATCH_FIXTURE_SIMPLE,
       1u,
       {HIST_LOOKUP, HIST_INSERT},
       {4u, 4u},
       MIXED_BATCH_KEYS},
      {BATCH_FIXTURE_SIMPLE,
       1u,
       {HIST_DELETE, HIST_LOOKUP},
       {3u, 4u},
       MIXED_BATCH_KEYS},
  };
  static const uint32_t fixed_levels[] = {0u, 3u, 7u};
  static const uint32_t x_levels[] = {0u, 2u, 3u};
#if defined(__SANITIZE_THREAD__)
  const unsigned regular_repetitions = 4u;
  const unsigned capacity_repetitions = 1u;
#else
  const unsigned regular_repetitions = 16u;
  const unsigned capacity_repetitions = 4u;
#endif

  for (uint32_t dynamic_x = 0u; dynamic_x <= 1u; ++dynamic_x) {
    const uint32_t *levels = dynamic_x ? x_levels : fixed_levels;
    size_t level_count = dynamic_x ? sizeof(x_levels) / sizeof(x_levels[0])
                                   : sizeof(fixed_levels) / sizeof(fixed_levels[0]);
    for (size_t li = 0u; li < level_count; ++li) {
      for (size_t c = 0u; c < sizeof(cases) / sizeof(cases[0]); ++c) {
        if (dynamic_x && cases[c].fixture == BATCH_FIXTURE_ALIAS &&
            levels[li] == 0u)
          continue;
        unsigned repetitions = cases[c].fixture == BATCH_FIXTURE_CAPACITY
                                   ? capacity_repetitions
                                   : regular_repetitions;
        for (uint32_t schedule = 0u; schedule < 3u; ++schedule) {
          for (unsigned repetition = 0u; repetition < repetitions;
               ++repetition) {
            batch_history_fixture_t fixture = batch_history_build_fixture(
                cases[c].fixture, dynamic_x != 0u, levels[li], cases[c].initial);
            TEST_ASSERT(fixture.filter != NULL,
                        "create overlapping batch-history fixture");
            if (fixture.filter == NULL)
              continue;
            pthread_barrier_t barrier;
            PTHREAD_REQUIRE(pthread_barrier_init(&barrier, NULL, 2u),
                            "initialize overlapping batch barrier");
            _Atomic unsigned clock = 0u;
            batch_history_call_t calls[2] = {0};
            for (uint32_t call = 0u; call < 2u; ++call) {
              calls[call] = (batch_history_call_t){
                  .filter = fixture.filter,
                  .dynamic_x = dynamic_x != 0u,
                  .barrier = &barrier,
                  .clock = &clock,
                  .operation = cases[c].operation[call],
                  .element_count = cases[c].element_count[call],
                  .yields = schedule == call + 1u ? 1u : 0u,
              };
              for (uint32_t element = 0u;
                   element < cases[c].element_count[call]; ++element)
                calls[call].keys[element] =
                    fixture.keys[cases[c].key[call][element]];
            }
            pthread_t threads[2];
            for (uint32_t call = 0u; call < 2u; ++call)
              PTHREAD_REQUIRE(pthread_create(&threads[call], NULL,
                                             batch_history_worker, &calls[call]),
                              "start overlapping batch worker");
            for (uint32_t call = 0u; call < 2u; ++call)
              PTHREAD_REQUIRE(pthread_join(threads[call], NULL),
                              "join overlapping batch worker");
            PTHREAD_REQUIRE(pthread_barrier_destroy(&barrier),
                            "destroy overlapping batch barrier");

            mixed_records_t actual_records;
            capacity_snapshot(fixture.filter, dynamic_x != 0u, &actual_records);
            uint8_t order[8] = {0};
            uint32_t used[2] = {0u, 0u};
            bool linearizable = batch_history_find_serialization(
                &cases[c], dynamic_x != 0u, levels[li], calls,
                &actual_records, order, 0u, used);
            if (!linearizable)
              fprintf(stderr,
                      "batch history mismatch: variant=%s level=%u fixture=%u "
                      "case=%zu schedule=%u repetition=%u results=%llu,%llu\n",
                      dynamic_x ? "BCF52TX" : "BCF52T", levels[li],
                      (unsigned)cases[c].fixture, c, schedule, repetition,
                      (unsigned long long)calls[0].result,
                      (unsigned long long)calls[1].result);
            TEST_ASSERT(linearizable,
                        "overlapping batch history has an exact serialization");
            TEST_ASSERT(dynamic_x ? bcf52tx_validate(fixture.filter)
                                  : bcf52t_validate(fixture.filter),
                        "overlapping batch-history validation");
            batch_history_destroy_fixture(&fixture, dynamic_x != 0u);
          }
        }
      }
    }
  }
#undef MIXED_BATCH_KEYS
#undef REPEATED_BATCH_KEYS
}

static void *mixed_thread_worker(void *opaque) {
  mixed_thread_context_t *context = opaque;
  if (context->dynamic_x)
    bcf_x_test_events_reset();
  barrier_wait_required(context->barrier);
  if (((context->role + context->schedule_seed) & 1u) != 0u)
    sched_yield();
  switch (context->role) {
  case 0:
    if ((context->dynamic_x
             ? bcf52tx_batch_insert(context->filter, context->batch_add, 65u).completed
             : bcf52t_batch_insert(context->filter, context->batch_add, 65u).completed) !=
        65u)
      atomic_fetch_add_explicit(context->failures, 1u, memory_order_relaxed);
    break;
  case 1:
    if ((context->dynamic_x
             ? bcf52tx_batch_delete(context->filter, context->batch_remove, 65u).completed
             : bcf52t_batch_delete(context->filter, context->batch_remove,
                                   65u).completed) != 65u)
      atomic_fetch_add_explicit(context->failures, 1u, memory_order_relaxed);
    break;
  case 2:
    for (size_t i = 0u; i < 65u; ++i) {
      if (mixed_insert(context->filter, context->dynamic_x,
                       context->scalar_add[i]) != BCF_OK)
        atomic_fetch_add_explicit(context->failures, 1u, memory_order_relaxed);
      if (((i + context->schedule_seed) & 7u) == 0u)
        sched_yield();
    }
    for (size_t i = 0u; i < 32u; ++i)
      if (mixed_delete(context->filter, context->dynamic_x,
                       context->scalar_add[i]) != BCF_OK)
        atomic_fetch_add_explicit(context->failures, 1u, memory_order_relaxed);
    break;
  default:
    for (size_t pass = 0u; pass < 16u; ++pass)
      for (size_t i = 0u; i < 65u; ++i)
        if (!mixed_lookup(context->filter, context->dynamic_x,
                          context->stable[i]))
          atomic_fetch_add_explicit(context->failures, 1u,
                                    memory_order_relaxed);
    break;
  }
  if (context->dynamic_x)
    context->events = bcf_x_test_events_get();
  return NULL;
}

static uint64_t mixed_key(uint32_t group, uint32_t ordinal, uint32_t seed,
                          bool contended) {
  uint32_t front = contended ? ordinal & 7u : group * 16u + (ordinal & 7u);
  uint32_t mini = (group * 65u + ordinal) % BCF52T_M;
  uint32_t remainder = (seed * 37u + group * 67u + ordinal * 13u) & 0xffu;
  return make_fp(front, mini, remainder, &bcf52t_config);
}

static void test_mixed_concurrent_operations(uint32_t iterations,
                                             uint32_t schedule_seeds) {
  enum { THREADS = 4, KEYS = 65 };
  static const uint32_t fixed_levels[] = {0u, 1u, 3u, 6u, 7u};
  static const uint32_t x_levels[] = {0u, 1u, 2u, 3u};
  for (bool dynamic_x = false;; dynamic_x = true) {
    const uint32_t *levels = dynamic_x ? x_levels : fixed_levels;
    size_t level_count = dynamic_x
                             ? sizeof(x_levels) / sizeof(x_levels[0])
                             : sizeof(fixed_levels) / sizeof(fixed_levels[0]);
    for (size_t li = 0u; li < level_count; ++li) {
      uint32_t level = levels[li];
      for (bool contended = false;; contended = true) {
        for (uint32_t seed = 0u; seed < schedule_seeds; ++seed) {
          for (uint32_t iteration = 0u; iteration < iterations; ++iteration) {
            void *filter = dynamic_x ? (void *)bcf52tx_fixture_create(256u)
                                     : (void *)bcf52t_fixture_create(256u);
            TEST_ASSERT(filter != NULL, "create mixed concurrency filter");
            if (filter == NULL)
              continue;
            for (uint32_t depth = 0u; depth < level; ++depth) {
              bcf_err_t error = BCF_ERR_INTEGRITY;
              void *next = dynamic_x ? (void *)bcf52tx_fixture_expand(filter, &error)
                                     : (void *)bcf52t_fixture_expand(filter, &error);
              TEST_ASSERT(next != NULL && error == BCF_OK,
                          "expand mixed concurrency filter");
              if (dynamic_x)
                bcf52tx_destroy(filter);
              else
                bcf52t_destroy(filter);
              filter = next;
            }
            uint64_t batch_add[KEYS], batch_remove[KEYS], scalar_add[KEYS],
                stable[KEYS];
            mixed_records_t expected_x = {0};
            for (uint32_t i = 0u; i < KEYS; ++i) {
              batch_add[i] = mixed_key(0u, i, seed + iteration, contended);
              batch_remove[i] = mixed_key(1u, i, seed + iteration, contended);
              scalar_add[i] = mixed_key(2u, i, seed + iteration, contended);
              stable[i] = mixed_key(3u, i, seed + iteration, contended);
              if (dynamic_x)
                bcf_x_test_events_reset();
              TEST_ASSERT(mixed_insert(filter, dynamic_x, batch_remove[i]) ==
                              BCF_OK,
                          "preload mixed batch deletion key");
              if (dynamic_x) {
                bcf_x_test_events_t events = bcf_x_test_events_get();
                mixed_records_add_events(&expected_x, &events);
              }
              if (dynamic_x)
                bcf_x_test_events_reset();
              TEST_ASSERT(mixed_insert(filter, dynamic_x, stable[i]) == BCF_OK,
                          "preload mixed stable key");
              if (dynamic_x) {
                bcf_x_test_events_t events = bcf_x_test_events_get();
                mixed_records_add_events(&expected_x, &events);
              }
            }

            pthread_barrier_t barrier;
            PTHREAD_REQUIRE(pthread_barrier_init(&barrier, NULL, THREADS),
                            "initialize mixed concurrency barrier");
            pthread_t threads[THREADS];
            mixed_thread_context_t contexts[THREADS];
            atomic_uint failures = 0u;
            for (uint32_t role = 0u; role < THREADS; ++role) {
              contexts[role] = (mixed_thread_context_t){
                  .filter = filter,
                  .barrier = &barrier,
                  .batch_add = batch_add,
                  .batch_remove = batch_remove,
                  .scalar_add = scalar_add,
                  .stable = stable,
                  .dynamic_x = dynamic_x,
                  .role = role,
                  .schedule_seed = seed + iteration,
                  .failures = &failures,
              };
              PTHREAD_REQUIRE(pthread_create(&threads[role], NULL,
                                             mixed_thread_worker,
                                             &contexts[role]),
                              "create mixed concurrency worker");
            }
            for (uint32_t role = 0u; role < THREADS; ++role)
              PTHREAD_REQUIRE(pthread_join(threads[role], NULL),
                              "join mixed concurrency worker");
            PTHREAD_REQUIRE(pthread_barrier_destroy(&barrier),
                            "destroy mixed concurrency barrier");
            TEST_ASSERT(atomic_load_explicit(&failures, memory_order_relaxed) ==
                            0u,
                        "mixed operations preserve per-call semantics");
            if (dynamic_x) {
              for (uint32_t role = 0u; role < THREADS; ++role)
                mixed_records_add_events(&expected_x, &contexts[role].events);
              for (uint32_t role = 0u; role < THREADS; ++role)
                mixed_records_remove_events(&expected_x,
                                            &contexts[role].events);
            }
            TEST_ASSERT(dynamic_x ? bcf52tx_count(filter) == 163u
                                  : bcf52t_count(filter) == 163u,
                        "mixed operations exact quiescent count");
            for (size_t i = 0u; i < KEYS; ++i) {
              TEST_ASSERT(mixed_lookup(filter, dynamic_x, batch_add[i]),
                          "mixed batch insertion retained");
              TEST_ASSERT(mixed_lookup(filter, dynamic_x, stable[i]),
                          "mixed stable key retained");
              if (i >= 32u)
                TEST_ASSERT(mixed_lookup(filter, dynamic_x, scalar_add[i]),
                            "mixed scalar insertion retained");
            }
            uint64_t expected[163];
            size_t expected_count = 0u;
            for (size_t i = 0u; i < KEYS; ++i)
              expected[expected_count++] = batch_add[i];
            for (size_t i = 0u; i < KEYS; ++i)
              expected[expected_count++] = stable[i];
            for (size_t i = 32u; i < KEYS; ++i)
              expected[expected_count++] = scalar_add[i];
            TEST_ASSERT(expected_count == 163u, "mixed expected set size");
            TEST_ASSERT(dynamic_x ? bcf52tx_validate(filter)
                                  : bcf52t_validate(filter),
                        "mixed operations final validation");
            assert_mixed_exact(filter, dynamic_x, expected,
                               dynamic_x ? &expected_x : NULL);
            if (dynamic_x)
              bcf52tx_destroy(filter);
            else
              bcf52t_destroy(filter);
          }
        }
        if (contended)
          break;
      }
    }
    if (dynamic_x)
      break;
  }
}

#if defined(DRAUGR_BCF_RUNTIME_DISPATCH)
typedef struct {
  const char *name;
  void *(*create)(size_t);
  void (*destroy)(void *);
  bcf_err_t (*insert)(void *, uint64_t);
  bool (*lookup)(void *, uint64_t);
  bcf_err_t (*delete_one)(void *, uint64_t);
} dispatch_api_t;

#define DISPATCH_ADAPTER(prefix)                                              \
  static void *prefix##_dispatch_create(size_t n) {                            \
    bcf_options_t options = BCF_OPTIONS_INIT(n, 0u);                           \
    return prefix##_create(&options, NULL);                                   \
  }                                                                          \
  static void prefix##_dispatch_destroy(void *p) { prefix##_destroy(p); }     \
  static bcf_err_t prefix##_dispatch_insert(void *p, uint64_t k) {            \
    return prefix##_insert(p, k);                                             \
  }                                                                            \
  static bool prefix##_dispatch_lookup(void *p, uint64_t k) {                 \
    return prefix##_lookup(p, k);                                             \
  }                                                                            \
  static bcf_err_t prefix##_dispatch_delete(void *p, uint64_t k) {            \
    return prefix##_delete(p, k);                                             \
  }
DISPATCH_ADAPTER(bcf53)
DISPATCH_ADAPTER(bcf36)
DISPATCH_ADAPTER(bcf52t)
#undef DISPATCH_ADAPTER

static const dispatch_api_t dispatch_apis[] = {
    {"BCF53", bcf53_dispatch_create, bcf53_dispatch_destroy,
     bcf53_dispatch_insert, bcf53_dispatch_lookup, bcf53_dispatch_delete},
    {"BCF36", bcf36_dispatch_create, bcf36_dispatch_destroy,
     bcf36_dispatch_insert, bcf36_dispatch_lookup, bcf36_dispatch_delete},
    {"BCF52T", bcf52t_dispatch_create, bcf52t_dispatch_destroy,
     bcf52t_dispatch_insert, bcf52t_dispatch_lookup, bcf52t_dispatch_delete}};

typedef struct {
  pthread_barrier_t *barrier;
  const dispatch_api_t *api;
  uint32_t ordinal;
} dispatch_race_worker_t;

static void *dispatch_race_worker(void *opaque) {
  dispatch_race_worker_t *worker = opaque;
  barrier_wait_required(worker->barrier);
  void *filter = worker->api->create(16u);
  assert(filter != NULL);
  uint64_t key = UINT64_C(0x9e3779b97f4a7c15) * (worker->ordinal + 1u);
  assert(worker->api->insert(filter, key) == BCF_OK);
  assert(worker->api->lookup(filter, key));
  assert(worker->api->delete_one(filter, key) == BCF_OK);
  worker->api->destroy(filter);
  return NULL;
}

static void exercise_dispatch_ready_path(const dispatch_api_t *api,
                                         uint64_t key) {
  void *filter = api->create(16u);
  assert(filter != NULL);
  assert(api->insert(filter, key) == BCF_OK);
  assert(api->lookup(filter, key));
  assert(api->delete_one(filter, key) == BCF_OK);
  api->destroy(filter);
}

static void test_dispatch_initialization_race(const dispatch_api_t *api) {
  enum { THREADS = 16, WAIT_LIMIT = 2000 };
  pthread_barrier_t barrier;
  pthread_t threads[THREADS];
  dispatch_race_worker_t workers[THREADS];
  bcf_internal_test_dispatch_spurious_once();
  exercise_dispatch_ready_path(api, UINT64_C(0x243f6a8885a308d3));
  int spurious_kernel = bcf_runtime_dispatch_get_selected_kernel();
  assert(spurious_kernel >= 0 && spurious_kernel <= 2);

  bcf_internal_test_dispatch_race_arm();
  assert(pthread_barrier_init(&barrier, NULL, THREADS + 1u) == 0);
  for (uint32_t i = 0u; i < THREADS; ++i) {
    workers[i] = (dispatch_race_worker_t){
        .barrier = &barrier, .api = api, .ordinal = i};
    assert(pthread_create(&threads[i], NULL, dispatch_race_worker,
                          &workers[i]) == 0);
  }
  barrier_wait_required(&barrier);
  struct timespec delay = {.tv_sec = 0, .tv_nsec = 1000000};
  uint32_t attempts = 0u;
  while ((!bcf_internal_test_dispatch_race_claimed() ||
          bcf_internal_test_dispatch_race_waiters() != THREADS - 1u) &&
         attempts++ < WAIT_LIMIT)
    nanosleep(&delay, NULL);
  assert(bcf_internal_test_dispatch_race_claimed());
  assert(bcf_internal_test_dispatch_race_waiters() == THREADS - 1u);
  bcf_internal_test_dispatch_race_release();
  for (uint32_t i = 0u; i < THREADS; ++i)
    assert(pthread_join(threads[i], NULL) == 0);
  assert(pthread_barrier_destroy(&barrier) == 0);
  int kernel = bcf_runtime_dispatch_get_selected_kernel();
  assert(kernel >= 0 && kernel <= 2);
  exercise_dispatch_ready_path(api, UINT64_C(0x13198a2e03707344));
}
#endif

int main(int argc, char **argv) {
  if (argc == 3 && strcmp(argv[1], "--dispatch-init-race") == 0) {
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH)
    for (size_t i = 0u; i < sizeof(dispatch_apis) / sizeof(dispatch_apis[0]);
         ++i)
      if (strcmp(argv[2], dispatch_apis[i].name) == 0) {
        test_dispatch_initialization_race(&dispatch_apis[i]);
        return 0;
      }
    fprintf(stderr, "unknown dispatch-race variant: %s\n", argv[2]);
    return 2;
#else
    return 77;
#endif
  }
  bool sanitizer_concurrency =
      argc == 2 && strcmp(argv[1], "--sanitizer-concurrency") == 0;
  uint32_t mixed_iterations = sanitizer_concurrency ? 2u : 1u;
  uint32_t mixed_seeds = sanitizer_concurrency ? 2u : 1u;
  if (argc != 1 && !sanitizer_concurrency) {
    const bool mixed_only = argc == 4 && !strcmp(argv[1], "--mixed-only");
    if (!mixed_only && (argc != 4 || strcmp(argv[1], "--stress") != 0)) {
      fprintf(stderr, "Usage: %s [--stress|--mixed-only iterations seeds]\n", argv[0]);
      return 2;
    }
    char *end_iterations = NULL, *end_seeds = NULL;
    unsigned long parsed_iterations = strtoul(argv[2], &end_iterations, 10);
    unsigned long parsed_seeds = strtoul(argv[3], &end_seeds, 10);
    if (*argv[2] == '\0' || *argv[3] == '\0' || *end_iterations != '\0' ||
        *end_seeds != '\0' || parsed_iterations == 0u ||
        parsed_iterations > 128u || parsed_seeds == 0u || parsed_seeds > 16u) {
      fprintf(stderr, "Usage: %s [--stress|--mixed-only iterations seeds]\n", argv[0]);
      return 2;
    }
    mixed_iterations = (uint32_t)parsed_iterations;
    mixed_seeds = (uint32_t)parsed_seeds;
    if (mixed_only) {
      test_mixed_concurrent_operations(mixed_iterations, mixed_seeds);
      return g_fail != 0;
    }
  }
  printf("\n=== BCF52T Bucket-Local Lock Tests ===\n");
  fflush(stdout);

  /* Build config with runtime overrides */
  bcf_config_t cfg = bcf52t_config;
  cfg.num_front_buckets = NB;
  cfg.num_back_buckets = NB / 8;

  struct bcf52t_t *handle = bcf52t_fixture_create(NB);
  bcf_filter_t *bf = handle ? bcf52t_internal_core(handle) : NULL;
  TEST_ASSERT(bf != NULL, "filter creation");
  if (!bf)
    return 1;

  /* Allocate key buffer and fill it */
  uint64_t *kp = calloc(NKEYS_SEQ, sizeof(uint64_t));
  TEST_ASSERT(kp != NULL, "alloc key buffer");
  gen_keys(kp, NKEYS_SEQ, &cfg);

  /* Round-trip verification: every generated key decomposes back correctly */
  for (size_t i = 0; i < NKEYS_SEQ; i++) {
    TEST_ASSERT(verify_roundtrip(bf, kp[i], (uint32_t)(i % NB),
                                 (uint32_t)(i / NB) % cfg.minibuckets,
                                 (uint32_t)(i % (1u << cfg.rem_bits))),
                "key round-trip verified");
  }

  /* --- Sequential setup tests --- */
  bcf_internal_configured_reset(bf);
  TEST_ASSERT(bcf_filter_validate(bf), "reset before basic");
  test_fixed_query_scalar_equivalence(bf);

  bcf_internal_configured_reset(bf);
  TEST_ASSERT(bcf_filter_validate(bf), "reset after query equivalence");
  test_bcf52t_lock_basic();

  bcf_internal_configured_reset(bf);
  TEST_ASSERT(bcf_filter_validate(bf), "reset before metadata");
  test_bcf52t_lock_metadata_shifts();

  if (sanitizer_concurrency) {
    bcf_internal_configured_reset(bf);
#if defined(DRAUGR_BCF_TESTING) && defined(DRAUGR_BCF_RUNTIME_DISPATCH)
    /* Exercise each supported front kernel while lock waiters access the
     * shared metadata byte. Auto dispatch alone tests only the widest ISA. */
    for (int kernel = 0; kernel <= 2; ++kernel) {
      if (!bcf_test_runtime_dispatch_select(kernel))
        continue;
      bcf_internal_configured_reset(bf);
      stepG_contention(bf, &cfg, 4);
    }
    TEST_ASSERT(bcf_test_runtime_dispatch_select(-1), "restore auto dispatch");
#endif
#if DRAUGR_BCF_TESTING
    test_bcf52t_lock_front_separation();
    test_bcf52t_lock_back_separation();
#endif
    const int sanitizer_thread_counts[] = {2, 4};
    for (size_t i = 0u;
         i < sizeof(sanitizer_thread_counts) /
                 sizeof(sanitizer_thread_counts[0]);
         ++i) {
      bcf_internal_configured_reset(bf);
      TEST_ASSERT(bcf_filter_validate(bf),
                  "reset before sanitizer concurrency");
      stepF_concurrent_disjoint(bf, kp, NKEYS_SEQ,
                                sanitizer_thread_counts[i]);
      stepG_contention(bf, &cfg, sanitizer_thread_counts[i]);
    }
    test_bcf52t_aliased_back_pair();
    test_distinct_fronts_shared_backyard();
    test_deterministic_commit_visibility();
    test_deterministic_delete_promotion();
    test_expanded_bcf52t_concurrency(&cfg);
    test_bcf52tx_dynamic_x_concurrency();
    test_concurrent_batches();
    test_mixed_concurrent_operations(mixed_iterations, mixed_seeds);
  } else {

  bcf_internal_configured_reset(bf);
  TEST_ASSERT(bcf_filter_validate(bf), "reset before front separation");
#if DRAUGR_BCF_TESTING
  test_bcf52t_lock_front_separation();
#else
  test_bcf52t_lock_front_separation_skip();
#endif

  bcf_internal_configured_reset(bf);
  TEST_ASSERT(bcf_filter_validate(bf), "reset before back separation");
#if DRAUGR_BCF_TESTING
  test_bcf52t_lock_back_separation();
#else
  test_bcf52t_lock_back_separation_skip();
#endif

  bcf_internal_configured_reset(bf);
  TEST_ASSERT(bcf_filter_validate(bf), "reset before stress");
  test_bcf52t_lock_sequential_stress();

  /* Cover the sequential boundary and progressively wider contention. */
  int thread_counts[] = {1, 2, 4, 8};
  int n_tc = (int)(sizeof(thread_counts) / sizeof(thread_counts[0]));

  for (int tc = 0; tc < n_tc; tc++) {
    bcf_internal_configured_reset(bf);
    TEST_ASSERT(bcf_filter_validate(bf), "reset before concurrent test");

    stepF_concurrent_disjoint(bf, kp, NKEYS_SEQ, thread_counts[tc]);
    stepG_contention(bf, &cfg, thread_counts[tc]);
  }

  test_bcf52t_aliased_back_pair();
  test_distinct_fronts_shared_backyard();
  test_deterministic_commit_visibility();
  test_deterministic_delete_promotion();
  test_lock_topology_matrix();
  test_bcf52t_short_histories(false);
  test_bcf52t_short_histories(true);
  test_bcf52t_three_operation_histories(false);
  test_bcf52t_three_operation_histories(true);
  test_lock_topology_mixed_histories();
  test_capacity_boundary_histories();
  test_overlapping_batch_histories();
  test_expanded_bcf52t_concurrency(&cfg);
  test_bcf52tx_dynamic_x_concurrency();
  test_concurrent_batches();
  test_mixed_concurrent_operations(mixed_iterations, mixed_seeds);
  }

  /* Final deep validation */
  TEST_ASSERT(bcf_filter_validate(bf), "final structural validation");
#if defined(DRAUGR_BCF_TESTING)
  TEST_ASSERT(bcf_filter_validate(bf), "final validation");
#endif

  free(kp);
  bcf52t_destroy(handle);

  printf("\n--- Results ---\n");
  printf("PASS: %d  FAIL: %d\n", g_pass, g_fail);
  if (g_fail == 0)
    printf("=== BCF52T Bucket-Local Lock Tests PASSED ===\n");
  else
    printf("=== BCF52T Bucket-Local Lock Tests FAILED ===\n");

  return g_fail > 0 ? 1 : 0;
}

#endif /* DRAUGR_BCF_PUBLIC_ONLY */
