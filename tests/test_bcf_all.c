/**
 * test_bcf_all.c — Tests shared by all six BCF variants.
 *
 * Modeled on tests/test_rsqf_cqf_compare.c (parallel RSQF+CQF on an
 * identical fingerprint stream): one seeded operation stream drives
 * BCF53, BCF36, BCF52T, BCF53X, BCF36X, and BCF52TX filters simultaneously;
 * at every checkpoint each filter must match its exact canonical-multiset
 * reference model. Live raw keys must remain present in all six backends;
 * absent-key verdicts may legitimately differ because the published layouts
 * have different canonical fingerprints and false-positive rates.
 *
 * Cross-backend agreement is the point: any encoding divergence between
 * the published configs (different M/R/rem layouts) shows up as one
 * backend disagreeing with the model or its siblings.
 *
 * Verified invariants:
 *   P1  Each backend's canonical multiset == its exact ref model.
 *   P2  Every successfully inserted live raw key is found by every backend.
 *   P3  Delete outcomes match each backend's canonical multiset.
 *   P4  bcf_filter_count matches the exact per-backend model after mutation.
 *   P5  A fourth, deliberately simple linear-multiset implementation agrees
 *       with every variant's count, live-key lookup, and mutation outcomes.
 *
 * Usage:
 *   test_bcf_all [n_ops] [seed]
 *   test_bcf_all --differential-fast | --differential-large
 *   test_bcf_all --seed-oracles seed
 *   test_bcf_all --portable-extended
 *   test_bcf_all --statistics-suite | --boundary-churn | --transform-suite
 *   test_bcf_all --solver
 *   test_bcf_all --statistics [queries] [fill-seeds]
 *   test_bcf_all --dense-statistics [queries] [fill-seeds]
 *   test_bcf_all --boundary-statistics [queries] [fill-seeds]
 *   test_bcf_all --dense-transforms
 *   test_bcf_all --deep-fixed
 *   test_bcf_all --churn [slot-cycles] [seeds] [base-fronts] [first-seed]
 *   test_bcf_all --sanitizer-core
 *   test_bcf_all --sanitizer-transforms
 *   test_bcf_all --sanitizer-layout
 *   test_bcf_all --sanitizer-differential [operations] [seed]
 *   test_bcf_all --fault-alloc
 *   test_bcf_all --transform-properties
 */

#include "draugr/bcf_internal.h"
#include "bcf_ref_model.h"
#include "bcf_test_fixtures.h"
#include <assert.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__x86_64__) && defined(__GNUC__) && !defined(BCF_NO_BMI2) && \
    !defined(__CBMC__)
#include "../src/bcf_fixed_select.h"
#define BCF_TEST_FIXED_SAME_WORD_RUN 1
#endif

/* Defined with the named mutation controls near main. */
static void mutation_property_require(const char *property, bool condition);

#ifdef DRAUGR_BCF_FAULT_ALLOC
void *__real_malloc(size_t size);
void *__real_calloc(size_t count, size_t size);
void *__real_realloc(void *pointer, size_t size);
void *__real_aligned_alloc(size_t alignment, size_t size);
void __real_free(void *pointer);

static _Thread_local bool g_fault_alloc_armed;
static _Thread_local bool g_fault_alloc_injecting;
static _Thread_local size_t g_fault_alloc_call;
static _Thread_local size_t g_fault_alloc_fail_at;
static _Thread_local bool g_fault_alloc_triggered;
enum { FAULT_LEDGER_CAPACITY = 256 };
static _Thread_local void *g_fault_alloc_ledger[FAULT_LEDGER_CAPACITY];
static _Thread_local size_t g_fault_alloc_outstanding;

static void fault_track_add(void *pointer) {
  if (!g_fault_alloc_armed || pointer == NULL)
    return;
  assert(g_fault_alloc_outstanding < FAULT_LEDGER_CAPACITY);
  g_fault_alloc_ledger[g_fault_alloc_outstanding++] = pointer;
}

static void fault_track_remove(void *pointer) {
  if (!g_fault_alloc_armed || pointer == NULL)
    return;
  for (size_t i = 0u; i < g_fault_alloc_outstanding; ++i) {
    if (g_fault_alloc_ledger[i] == pointer) {
      g_fault_alloc_ledger[i] =
          g_fault_alloc_ledger[--g_fault_alloc_outstanding];
      return;
    }
  }
}

static bool fault_this_allocation(void) {
  if (!g_fault_alloc_armed || !g_fault_alloc_injecting)
    return false;
  g_fault_alloc_call++;
  if (g_fault_alloc_call != g_fault_alloc_fail_at)
    return false;
  g_fault_alloc_triggered = true;
  return true;
}

void *__wrap_malloc(size_t size) {
  void *result = fault_this_allocation() ? NULL : __real_malloc(size);
  fault_track_add(result);
  return result;
}
void *__wrap_calloc(size_t count, size_t size) {
  void *result = fault_this_allocation() ? NULL : __real_calloc(count, size);
  fault_track_add(result);
  return result;
}
void *__wrap_realloc(void *pointer, size_t size) {
  if (fault_this_allocation())
    return NULL;
  void *result = __real_realloc(pointer, size);
  if (result != NULL) {
    fault_track_remove(pointer);
    fault_track_add(result);
  } else if (size == 0u) {
    fault_track_remove(pointer);
  }
  return result;
}
void *__wrap_aligned_alloc(size_t alignment, size_t size) {
  void *result =
      fault_this_allocation() ? NULL : __real_aligned_alloc(alignment, size);
  fault_track_add(result);
  return result;
}
void __wrap_free(void *pointer) {
  fault_track_remove(pointer);
  __real_free(pointer);
}

static void fault_alloc_begin(size_t fail_at) {
  g_fault_alloc_call = 0u;
  g_fault_alloc_fail_at = fail_at;
  g_fault_alloc_triggered = false;
  g_fault_alloc_outstanding = 0u;
  g_fault_alloc_armed = true;
  g_fault_alloc_injecting = true;
}

static size_t fault_alloc_pause(void) {
  g_fault_alloc_injecting = false;
  return g_fault_alloc_call;
}

static void fault_alloc_end(void) {
  g_fault_alloc_injecting = false;
  g_fault_alloc_armed = false;
}

static void fault_assert_no_leaks(void) {
  assert(g_fault_alloc_outstanding == 0u);
}
#endif

/* ─── Deterministic RNG (splitmix64) ───────────────────────── */
static uint64_t g_rng;
static inline uint64_t rnd(void) {
  g_rng += 0x9E3779B97F4A7C15ULL;
  uint64_t z = g_rng;
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}
static inline uint32_t rnd_below(uint32_t n) { return (uint32_t)(rnd() % n); }

/* Independent fourth implementation. This intentionally uses a linear array,
 * no hashing, no BCF encoding, and no helpers from the implementation. */
typedef struct {
  uint64_t key;
  uint64_t count;
} oracle_entry_t;

typedef struct {
  oracle_entry_t *entries;
  size_t used, capacity;
  uint64_t total;
} oracle_t;

static void oracle_init(oracle_t *o) { memset(o, 0, sizeof(*o)); }

static void oracle_destroy(oracle_t *o) {
  free(o->entries);
  memset(o, 0, sizeof(*o));
}

static size_t oracle_find(const oracle_t *o, uint64_t key) {
  for (size_t i = 0; i < o->used; i++)
    if (o->entries[i].key == key)
      return i;
  return SIZE_MAX;
}

static uint64_t oracle_count_key(const oracle_t *o, uint64_t key) {
  size_t i = oracle_find(o, key);
  return i == SIZE_MAX ? 0 : o->entries[i].count;
}

static void oracle_insert(oracle_t *o, uint64_t key) {
  size_t i = oracle_find(o, key);
  if (i != SIZE_MAX) {
    o->entries[i].count++;
  } else {
    if (o->used == o->capacity) {
      o->capacity = o->capacity ? o->capacity * 2 : 64;
      o->entries = realloc(o->entries, o->capacity * sizeof(*o->entries));
      assert(o->entries != NULL);
    }
    o->entries[o->used++] = (oracle_entry_t){key, 1};
  }
  o->total++;
}

static bool oracle_delete(oracle_t *o, uint64_t key) {
  size_t i = oracle_find(o, key);
  if (i == SIZE_MAX)
    return false;
  o->entries[i].count--;
  o->total--;
  if (o->entries[i].count == 0)
    o->entries[i] = o->entries[--o->used];
  return true;
}

static bool oracle_pick_live(const oracle_t *o, uint64_t *key) {
  if (o->used == 0)
    return false;
  *key = o->entries[rnd_below((uint32_t)o->used)].key;
  return true;
}

/* The hashed reference model is itself infrastructure, so verify it against
 * the deliberately simple linear multiset before using it as an oracle for
 * the filters.  The first phase constructs a probe cluster which wraps the
 * end of the initial table; the second phase exercises growth and holes. */
static void test_reference_model_against_linear_oracle(void) {
  bcf_ref_model_t model;
  oracle_t linear;
  uint64_t cluster[12];
  size_t found = 0u;
  bcrm_init(&model, 1u);
  oracle_init(&linear);

  for (uint64_t value = 0u; found < 12u; ++value)
    if ((bcrm_hash(value) & 15u) == 15u)
      cluster[found++] = value;
  for (size_t pass = 0u; pass < 3u; ++pass)
    for (size_t i = 0u; i < 12u; ++i) {
      bcrm_insert(&model, cluster[i]);
      oracle_insert(&linear, cluster[i]);
    }
  for (size_t i = 1u; i < 12u; i += 2u)
    for (size_t pass = 0u; pass < 3u; ++pass) {
      assert(bcrm_delete(&model, cluster[i]));
      assert(oracle_delete(&linear, cluster[i]));
    }

  uint64_t state = UINT64_C(0x243f6a8885a308d3);
  for (size_t operation = 0u; operation < 10000u; ++operation) {
    state += UINT64_C(0x9e3779b97f4a7c15);
    uint64_t z = state;
    z = (z ^ (z >> 30u)) * UINT64_C(0xbf58476d1ce4e5b9);
    z = (z ^ (z >> 27u)) * UINT64_C(0x94d049bb133111eb);
    uint64_t key = (z ^ (z >> 31u)) & 255u;
    if ((operation % 5u) < 3u) {
      bcrm_insert(&model, key);
      oracle_insert(&linear, key);
    } else {
      assert(bcrm_delete(&model, key) == oracle_delete(&linear, key));
    }
    assert(model.total == linear.total);
    if ((operation & 63u) == 63u)
      for (uint64_t candidate = 0u; candidate < 256u; ++candidate)
        assert(bcrm_count(&model, candidate) ==
               oracle_count_key(&linear, candidate));
  }
  for (size_t i = 0u; i < linear.used; ++i)
    assert(bcrm_count(&model, linear.entries[i].key) ==
           linear.entries[i].count);
  bcrm_reset(&model);
  assert(model.total == 0u && model.used == 0u);
  for (uint64_t candidate = 0u; candidate < 256u; ++candidate)
    assert(!bcrm_contains(&model, candidate));
  bcrm_destroy(&model);
  oracle_destroy(&linear);
}

static bool parse_u64(const char *text, uint64_t *value) {
  char *end = NULL;
  errno = 0;
  unsigned long long parsed = strtoull(text, &end, 0);
  if (errno != 0 || end == text || *end != '\0' || text[0] == '-')
    return false;
  *value = (uint64_t)parsed;
  return true;
}

#define NUM_BACKENDS 6
static double g_statistical_fpr[4][NUM_BACKENDS];

typedef struct {
  const char *name;
  bcf_config_t cfg;
  uint32_t nf;
  uint32_t maximum_expansion;
  bool dynamic_x;
  void *bf;
  void *(*create)(size_t);
  bcf_err_t (*insert)(void *, uint64_t);
  bool (*lookup)(void *, uint64_t);
  bcf_err_t (*delete_one)(void *, uint64_t);
  bcf_err_t (*reset)(void *);
  bcf_batch_result_t (*batch_insert)(void *, const uint64_t *, size_t);
  uint64_t (*batch_query)(void *, const uint64_t *, size_t);
  bcf_batch_result_t (*batch_delete)(void *, const uint64_t *, size_t);
  size_t (*count)(void *);
  size_t (*slot_capacity)(void *);
  double (*load_factor)(void *);
  size_t (*allocated_bytes)(void *);
  size_t (*logical_bytes)(void *);
  bool (*validate)(void *);
  bcf_err_t (*enumerate)(const void *, bcf_fingerprint_fn, void *);
  void *(*expand)(const void *, bcf_err_t *);
  void *(*merge)(const void *, const void *, bcf_err_t *);
  void (*destroy)(void *);
} backend_t;

static backend_t g_backends[NUM_BACKENDS];

static bcf_filter_t *fixture_fixed_core(int backend, void *handle) {
  switch (backend) {
  case 0: return bcf53_internal_core(handle);
  case 1: return bcf36_internal_core(handle);
  case 2: return bcf52t_internal_core(handle);
  default: abort();
  }
}

static void *fixture_wrap_fixed(int backend, bcf_filter_t *core) {
  const bcf_fixed_descriptor_t *descriptors[] = {
      &bcf53_fixture_descriptor, &bcf36_fixture_descriptor,
      &bcf52t_fixture_descriptor};
  assert(backend >= 0 && backend < 3);
  return bcf_fixture_wrap_fixed(descriptors[backend], core, NULL);
}

typedef struct {
  uint64_t fingerprint;
  uint32_t length;
  uint32_t reserved;
} x_snapshot_record_t;

typedef struct {
  x_snapshot_record_t *records;
  size_t count, capacity;
} x_snapshot_t;

static void assert_independent_public_x_state(int backend_index, void *filter);
static void take_x_snapshot(const bcf_x_table_t *table, x_snapshot_t *snapshot);
static bool take_independent_x_snapshot(const bcf_x_table_t *table,
                                        x_snapshot_t *snapshot);
static void destroy_x_snapshot(x_snapshot_t *snapshot);
static void sort_x_snapshot(x_snapshot_t *snapshot);
static bool equal_x_snapshots(const x_snapshot_t *left,
                              const x_snapshot_t *right);
static bcf_x_table_t *public_x_table(int backend_index, void *filter);
static bool oracle_x_canonical_key(const bcf_x_test_layout_t *layout,
                                   uint64_t key, uint32_t length,
                                   uint64_t *canonical);
static bool oracle_x_decode_key(const bcf_x_test_layout_t *layout, uint64_t key,
                                uint32_t length, uint32_t *front,
                                bcf_x_record_t *record);
static bool oracle_x_predict_insert(const bcf_x_table_t *table, uint64_t key,
                                    uint32_t *selected_length);
static bool oracle_x_predict_delete(const bcf_x_table_t *table, uint64_t key,
                                    uint64_t *canonical,
                                    uint32_t *removed_length);
static void x_expected_add_selected(int backend, void *filter, uint64_t key,
                                    const bcf_x_test_events_t *events,
                                    uint32_t selected,
                                    x_snapshot_t *expected);
static void x_expected_remove_key(int backend, void *filter, uint64_t key,
                                  const bcf_x_test_events_t *events,
                                  uint64_t removed_fingerprint,
                                  uint32_t removed_length,
                                  x_snapshot_t *expected);
static void assert_exact_expected(int backend, void *filter,
                                  const bcf_ref_model_t *fixed,
                                  const x_snapshot_t *x_expected);
static void *create_at_level(int backend, uint32_t base_fronts, uint32_t level);
static size_t backyard_record_count(int backend, void *filter);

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

static bcf_err_t bcf53x_insert_without_info(struct bcf53x_t *filter,
                                             uint64_t key) {
  return bcf53x_insert(filter, key, NULL);
}

static bcf_err_t bcf36x_insert_without_info(struct bcf36x_t *filter,
                                             uint64_t key) {
  return bcf36x_insert(filter, key, NULL);
}

static bcf_err_t bcf52tx_insert_without_info(struct bcf52tx_t *filter,
                                              uint64_t key) {
  return bcf52tx_insert(filter, key, NULL);
}

#define FIXTURE_ADAPTERS(prefix, insert_, capacity_fn, enumerate_)              \
  static void *prefix##_create_a(size_t n) { return prefix##_fixture_create(n); }      \
  static bcf_err_t prefix##_insert_a(void *p, uint64_t k) {                    \
    return insert_(p, k);                                                       \
  }                                                                            \
  static bool prefix##_lookup_a(void *p, uint64_t k) {                         \
    return prefix##_lookup(p, k);                                              \
  }                                                                            \
  static bcf_err_t prefix##_delete_a(void *p, uint64_t k) {                    \
    return prefix##_delete(p, k);                                              \
  }                                                                            \
  static bcf_err_t prefix##_reset_a(void *p) { return prefix##_reset(p); }     \
  static bcf_batch_result_t prefix##_batch_insert_a(void *p, const uint64_t *k,            \
                                        size_t n) {                            \
    return prefix##_batch_insert(p, k, n);                                     \
  }                                                                            \
  static uint64_t prefix##_batch_query_a(void *p, const uint64_t *k,           \
                                         size_t n) {                           \
    return prefix##_batch_query(p, k, n);                                      \
  }                                                                            \
  static bcf_batch_result_t prefix##_batch_delete_a(void *p, const uint64_t *k,            \
                                        size_t n) {                            \
    return prefix##_batch_delete(p, k, n);                                     \
  }                                                                            \
  static size_t prefix##_count_a(void *p) { return prefix##_count(p); }  \
  static size_t prefix##_normalization_capacity_a(void *p) {             \
    return capacity_fn(p);                                                      \
  }                                                                            \
  static double prefix##_load_factor_a(void *p) {                        \
    return prefix##_load_factor(p);                                            \
  }                                                                            \
  static size_t prefix##_allocated_bytes_a(void *p) {                    \
    return prefix##_allocated_bytes(p);                                        \
  }                                                                            \
  static size_t prefix##_logical_bytes_a(void *p) {                      \
    return prefix##_logical_bytes(p);                                          \
  }                                                                            \
  static bool prefix##_validate_a(void *p) {                             \
    return prefix##_validate(p);                                               \
  }                                                                            \
  static bcf_err_t prefix##_enumerate_a(const void *p, bcf_fingerprint_fn fn,  \
                                        void *ctx) {                           \
    return enumerate_(p, fn, ctx);                                             \
  }                                                                            \
  static void *prefix##_expand_a(const void *p, bcf_err_t *err) {              \
    return prefix##_fixture_expand(p, err);                                            \
  }                                                                            \
  static void *prefix##_merge_a(const void *a, const void *b, bcf_err_t *err) { \
    return prefix##_fixture_merge(a, b, err);                                          \
  }                                                                            \
  static void prefix##_destroy_a(void *p) { prefix##_destroy(p); }
FIXTURE_ADAPTERS(bcf53, bcf53_insert, bcf53_slot_capacity, bcf53_enumerate)
FIXTURE_ADAPTERS(bcf36, bcf36_insert, bcf36_slot_capacity, bcf36_enumerate)
FIXTURE_ADAPTERS(bcf52t, bcf52t_insert, bcf52t_slot_capacity, bcf52t_enumerate)
FIXTURE_ADAPTERS(bcf53x, bcf53x_insert_without_info, bcf53x_max_x_slot_capacity,
                bcf53x_enumerate_as_fingerprint)
FIXTURE_ADAPTERS(bcf36x, bcf36x_insert_without_info, bcf36x_max_x_slot_capacity,
                bcf36x_enumerate_as_fingerprint)
FIXTURE_ADAPTERS(bcf52tx, bcf52tx_insert_without_info, bcf52tx_max_x_slot_capacity,
                bcf52tx_enumerate_as_fingerprint)

static void init_backends(void) {
  g_backends[0] = (backend_t){"BCF53",
                              bcf53_config,
                              128u,
                              BCF53_REM_BITS - 1u,
                              false,
                              bcf53_fixture_create(128u),
                              bcf53_create_a,
                              bcf53_insert_a,
                              bcf53_lookup_a,
                              bcf53_delete_a,
                              bcf53_reset_a,
                              bcf53_batch_insert_a,
                              bcf53_batch_query_a,
                              bcf53_batch_delete_a,
                              bcf53_count_a,
                              bcf53_normalization_capacity_a,
                              bcf53_load_factor_a,
                              bcf53_allocated_bytes_a,
                              bcf53_logical_bytes_a,
                              bcf53_validate_a,
                              bcf53_enumerate_a,
                              bcf53_expand_a,
                              bcf53_merge_a,
                              bcf53_destroy_a};
  g_backends[1] = (backend_t){"BCF36",
                              bcf36_config,
                              128u,
                              BCF36_REM_BITS - 1u,
                              false,
                              bcf36_fixture_create(128u),
                              bcf36_create_a,
                              bcf36_insert_a,
                              bcf36_lookup_a,
                              bcf36_delete_a,
                              bcf36_reset_a,
                              bcf36_batch_insert_a,
                              bcf36_batch_query_a,
                              bcf36_batch_delete_a,
                              bcf36_count_a,
                              bcf36_normalization_capacity_a,
                              bcf36_load_factor_a,
                              bcf36_allocated_bytes_a,
                              bcf36_logical_bytes_a,
                              bcf36_validate_a,
                              bcf36_enumerate_a,
                              bcf36_expand_a,
                              bcf36_merge_a,
                              bcf36_destroy_a};
  g_backends[2] = (backend_t){"BCF52T",
                              bcf52t_config,
                              128u,
                              BCF52T_REM_BITS - 1u,
                              false,
                              bcf52t_fixture_create(128u),
                              bcf52t_create_a,
                              bcf52t_insert_a,
                              bcf52t_lookup_a,
                              bcf52t_delete_a,
                              bcf52t_reset_a,
                              bcf52t_batch_insert_a,
                              bcf52t_batch_query_a,
                              bcf52t_batch_delete_a,
                              bcf52t_count_a,
                              bcf52t_normalization_capacity_a,
                              bcf52t_load_factor_a,
                              bcf52t_allocated_bytes_a,
                              bcf52t_logical_bytes_a,
                              bcf52t_validate_a,
                              bcf52t_enumerate_a,
                              bcf52t_expand_a,
                              bcf52t_merge_a,
                              bcf52t_destroy_a};
  g_backends[3] = (backend_t){"BCF53X",
                              bcf53_config,
                              128u,
                              3u,
                              true,
                              bcf53x_fixture_create(128u),
                              bcf53x_create_a,
                              bcf53x_insert_a,
                              bcf53x_lookup_a,
                              bcf53x_delete_a,
                              bcf53x_reset_a,
                              bcf53x_batch_insert_a,
                              bcf53x_batch_query_a,
                              bcf53x_batch_delete_a,
                              bcf53x_count_a,
                              bcf53x_normalization_capacity_a,
                              bcf53x_load_factor_a,
                              bcf53x_allocated_bytes_a,
                              bcf53x_logical_bytes_a,
                              bcf53x_validate_a,
                              bcf53x_enumerate_a,
                              bcf53x_expand_a,
                              bcf53x_merge_a,
                              bcf53x_destroy_a};
  g_backends[4] = (backend_t){"BCF36X",
                              bcf36_config,
                              128u,
                              3u,
                              true,
                              bcf36x_fixture_create(128u),
                              bcf36x_create_a,
                              bcf36x_insert_a,
                              bcf36x_lookup_a,
                              bcf36x_delete_a,
                              bcf36x_reset_a,
                              bcf36x_batch_insert_a,
                              bcf36x_batch_query_a,
                              bcf36x_batch_delete_a,
                              bcf36x_count_a,
                              bcf36x_normalization_capacity_a,
                              bcf36x_load_factor_a,
                              bcf36x_allocated_bytes_a,
                              bcf36x_logical_bytes_a,
                              bcf36x_validate_a,
                              bcf36x_enumerate_a,
                              bcf36x_expand_a,
                              bcf36x_merge_a,
                              bcf36x_destroy_a};
  g_backends[5] = (backend_t){"BCF52TX",
                              bcf52t_config,
                              128u,
                              3u,
                              true,
                              bcf52tx_fixture_create(128u),
                              bcf52tx_create_a,
                              bcf52tx_insert_a,
                              bcf52tx_lookup_a,
                              bcf52tx_delete_a,
                              bcf52tx_reset_a,
                              bcf52tx_batch_insert_a,
                              bcf52tx_batch_query_a,
                              bcf52tx_batch_delete_a,
                              bcf52tx_count_a,
                              bcf52tx_normalization_capacity_a,
                              bcf52tx_load_factor_a,
                              bcf52tx_allocated_bytes_a,
                              bcf52tx_logical_bytes_a,
                              bcf52tx_validate_a,
                              bcf52tx_enumerate_a,
                              bcf52tx_expand_a,
                              bcf52tx_merge_a,
                              bcf52tx_destroy_a};
}

static bool test_delete_promotion_coverage(const backend_t *backend) {
  enum { NF = 64, MAX_KEYS = 4096 };
  uint64_t keys[MAX_KEYS];
  size_t inserted = 0;
  void *bf = backend->create(NF);
  if (bf == NULL)
    return false;
  /* T retries placement under writer ownership before returning FULL. */
  const uint64_t full_attempts = backend->cfg.minibuckets == BCF52T_M ? 2u : 1u;

  uint64_t saved_rng = g_rng;
  g_rng = UINT64_C(0x8f3f73b5cf1c9ade);
  bcf_test_operation_events_t total = {0};
  bcf_test_operation_events_reset();
  if (backend->lookup(bf, UINT64_C(0xa0761d6478bd642f))) {
    backend->destroy(bf);
    g_rng = saved_rng;
    return false;
  }
  total.query_pruned_absent +=
      bcf_test_operation_events_get().query_pruned_absent;
  while (inserted < MAX_KEYS) {
    uint64_t key = rnd();
    size_t count_before = backend->count(bf);
    bcf_test_operation_events_reset();
    bcf_err_t err = backend->insert(bf, key);
    bcf_test_operation_events_t event = bcf_test_operation_events_get();
    total.direct_overflow += event.direct_overflow;
    total.eviction += event.eviction;
    total.choose_b0 += event.choose_b0;
    total.choose_b1 += event.choose_b1;
    total.one_choice_full += event.one_choice_full;
    total.both_choices_full += event.both_choices_full;
    if (err == BCF_ERR_FULL) {
      if (event.both_choices_full != full_attempts || backend->count(bf) != count_before ||
          !backend->validate(bf) ||
          !bcf_filter_validate((const bcf_filter_t *)bf)) {
        backend->destroy(bf);
        g_rng = saved_rng;
        return false;
      }
      break;
    }
    if (err != BCF_OK) {
      backend->destroy(bf);
      g_rng = saved_rng;
      return false;
    }
    keys[inserted++] = key;
  }

  for (size_t i = 0u; i < inserted; ++i) {
    bcf_test_operation_events_reset();
    if (!backend->lookup(bf, keys[i])) {
      backend->destroy(bf);
      g_rng = saved_rng;
      return false;
    }
    bcf_test_operation_events_t event = bcf_test_operation_events_get();
    total.query_front_hit += event.query_front_hit;
    total.query_back_probe_b0 += event.query_back_probe_b0;
    total.query_back_probe_b1 += event.query_back_probe_b1;
    total.query_back_hit_b0 += event.query_back_hit_b0;
    total.query_back_hit_b1 += event.query_back_hit_b1;
  }

  for (size_t i = inserted; i > 0; --i) {
    bcf_test_operation_events_reset();
    if (backend->delete_one(bf, keys[i - 1u]) != BCF_OK) {
      backend->destroy(bf);
      g_rng = saved_rng;
      return false;
    }
    bcf_test_operation_events_t event = bcf_test_operation_events_get();
    total.promotion_b0 += event.promotion_b0;
    total.promotion_b1 += event.promotion_b1;
    total.backyard_delete_b0 += event.backyard_delete_b0;
    total.backyard_delete_b1 += event.backyard_delete_b1;
  }

  bool covered = inserted != MAX_KEYS && total.direct_overflow != 0 &&
                 total.eviction != 0 && total.choose_b0 != 0 &&
                 total.choose_b1 != 0 && total.both_choices_full == full_attempts &&
                 total.promotion_b0 != 0 && total.promotion_b1 != 0 &&
                 total.backyard_delete_b0 != 0 &&
                 total.backyard_delete_b1 != 0 &&
                 total.query_front_hit != 0 &&
                 total.query_pruned_absent != 0 &&
                 total.query_back_probe_b0 != 0 &&
                 total.query_back_probe_b1 != 0 &&
                 total.query_back_hit_b0 != 0 &&
                 total.query_back_hit_b1 != 0 &&
                 backend->count(bf) == 0 && backend->validate(bf) &&
                 bcf_filter_validate((const bcf_filter_t *)bf);
  if (!covered) {
    fprintf(stderr,
            "[DELETE-COVERAGE] %s n=%zu direct=%llu evict=%llu "
            "choose=(%llu,%llu) onefull=%llu bothfull=%llu "
            "promote=(%llu,%llu) "
            "backdel=(%llu,%llu)\n",
            backend->name, inserted, (unsigned long long)total.direct_overflow,
            (unsigned long long)total.eviction,
            (unsigned long long)total.choose_b0,
            (unsigned long long)total.choose_b1,
            (unsigned long long)total.one_choice_full,
            (unsigned long long)total.both_choices_full,
            (unsigned long long)total.promotion_b0,
            (unsigned long long)total.promotion_b1,
            (unsigned long long)total.backyard_delete_b0,
            (unsigned long long)total.backyard_delete_b1);
  }
  backend->destroy(bf);
  g_rng = saved_rng;
  return covered;
}

/* ─── Enumeration multiset comparison (per backend vs model) ── */
typedef struct {
  uint64_t *buf;
  size_t n, cap;
} ectx_t;
static bool enum_cb(uint64_t fp, void *arg) {
  ectx_t *c = (ectx_t *)arg;
  if (c->n == c->cap) {
    c->cap = c->cap ? c->cap * 2 : 256;
    c->buf = (uint64_t *)realloc(c->buf, c->cap * sizeof(uint64_t));
    assert(c->buf);
  }
  c->buf[c->n++] = fp;
  return true;
}
static int cmp_u64(const void *a, const void *b) {
  uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
  return (x > y) - (x < y);
}

/* Canonical hash per config — each backend has its own (f,m,r) split,
 * so the shared model cannot be canonical across backends. Instead we
 * keep ONE independent model per backend and drive them in lockstep
 * from the same op stream. P1 then checks every backend against its
 * own model; the operation checks compare raw verdicts across backends. */
static bcf_ref_model_t g_models[NUM_BACKENDS];

/* Canonical h(x) = (f,m,r) exactly as this config derives it — the only
 * thing enumerate can emit, so the per-backend model tracks these.     */
static uint64_t canonical_of(const bcf_config_t *cfg, uint32_t nf,
                             uint64_t key) {
  uint64_t q = key >> cfg->rem_bits;
  uint32_t m = (uint32_t)(q % cfg->minibuckets);
  uint32_t f = (uint32_t)((q / cfg->minibuckets) % nf);
  uint32_t r = (uint32_t)(key & ((1ULL << cfg->rem_bits) - 1));
  return (((uint64_t)f * cfg->minibuckets + m) << cfg->rem_bits) | r;
}

/* Clean-room CRUMB oracle for Algorithm 1, parameterized by the mapping scale.
 * For arbitrary front counts, callers supply Draugr's ceiling-padded scale.
 * Deliberately use division and remainder rather than the production
 * shift/mask implementation, so a shared bit-arithmetic defect cannot make
 * the test self-consistent. */
static void crumb_mapping_oracle(const bcf_config_t *cfg, uint32_t front,
                                 uint32_t scale, uint32_t *b0, uint32_t *b1,
                                 uint32_t *c0, uint32_t *c1) {
  uint32_t first = front / cfg->front_back_ratio;
  uint32_t last_digit = front % cfg->front_back_ratio;
  *b0 = first;
  *b1 = first / cfg->front_back_ratio + last_digit * (scale + 1u);
  *c0 = last_digit * 2u;
  *c1 = (first % cfg->front_back_ratio) * 2u + 1u;
}

static void assert_crumb_mapping(const bcf_filter_t *fixed) {
  for (uint32_t front = 0u; front < fixed->num_front_buckets; ++front) {
    uint32_t expected_b0, expected_b1, expected_c0, expected_c1;
    uint32_t actual_b0, actual_b1, actual_c0, actual_c1, recovered;
    crumb_mapping_oracle(&fixed->cfg, front, fixed->scale, &expected_b0,
                         &expected_b1, &expected_c0, &expected_c1);
    bcf_frontyard_to_backyard_hash(&fixed->cfg, front, fixed->scale, &actual_b0,
                                   &actual_b1, &actual_c0, &actual_c1);
    assert(actual_b0 == expected_b0 && actual_b1 == expected_b1);
    assert(actual_c0 == expected_c0 && actual_c1 == expected_c1);
    assert(actual_b0 < fixed->num_back_buckets &&
           actual_b1 < fixed->num_back_buckets);
    assert(
        bcf_backyard_to_front_bucket(fixed, actual_b0, actual_c0, &recovered) &&
        recovered == front);
    assert(
        bcf_backyard_to_front_bucket(fixed, actual_b1, actual_c1, &recovered) &&
        recovered == front);
  }
}

static void test_crumb_mapping(void) {
  static const uint32_t base_fronts[] = {1u, 7u, 8u, 9u, 65u};
  for (int backend = 0; backend < 3; ++backend) {
    for (size_t geometry = 0u;
         geometry < sizeof(base_fronts) / sizeof(*base_fronts); ++geometry) {
      void *filter = g_backends[backend].create(base_fronts[geometry]);
      assert(filter != NULL);
      uint32_t last_level = base_fronts[geometry] == 1u
                                ? g_backends[backend].maximum_expansion
                                : 3u;
      if (last_level > g_backends[backend].maximum_expansion)
        last_level = g_backends[backend].maximum_expansion;
      for (uint32_t level = 0u; level <= last_level; ++level) {
        assert_crumb_mapping((const bcf_filter_t *)filter);
        if (level != last_level) {
          bcf_err_t error = BCF_ERR_INTEGRITY;
          void *next = g_backends[backend].expand(filter, &error);
          assert(next != NULL && error == BCF_OK);
          g_backends[backend].destroy(filter);
          filter = next;
        }
      }
      g_backends[backend].destroy(filter);
    }
  }
}

/* Independent image calculation for Algorithm 1 with Draugr's ceiling-padded
 * arbitrary-front extension. It deliberately enumerates fronts and records
 * buckets rather than using the production closed-form geometry helper. The
 * largest tested legacy allocation is small enough to keep this oracle
 * stack-resident. */
static void assert_crumb_geometry_image(const bcf_config_t *cfg,
                                        uint32_t front_count) {
  enum { MAX_ORACLE_BACK_BUCKETS = 2048 };
  assert(cfg != NULL && cfg->front_back_ratio != 0u && front_count != 0u);
  const size_t ratio = cfg->front_back_ratio;
  const size_t nominal_back = (front_count + ratio - 1u) / ratio;
  const size_t legacy_bound = nominal_back + ratio - 1u;
  assert(legacy_bound <= MAX_ORACLE_BACK_BUCKETS);
  bool seen[MAX_ORACLE_BACK_BUCKETS] = {false};
  size_t distinct = 0u, highest = 0u;
  const uint32_t scale = (uint32_t)(nominal_back / ratio);
  for (uint32_t front = 0u; front < front_count; ++front) {
    uint32_t b0, b1, c0, c1;
    crumb_mapping_oracle(cfg, front, scale, &b0, &b1, &c0, &c1);
    (void)c0;
    (void)c1;
    assert(b0 < legacy_bound && b1 < legacy_bound);
    const uint32_t choices[2] = {b0, b1};
    for (size_t choice = 0u; choice < 2u; ++choice) {
      const uint32_t bucket = choices[choice];
      if (!seen[bucket]) {
        seen[bucket] = true;
        ++distinct;
      }
      if (bucket > highest)
        highest = bucket;
    }
  }

  bcf_crumb_geometry_t actual;
  assert(bcf_crumb_geometry_for_front_count(cfg->front_back_ratio,
                                             front_count, &actual));
  assert(actual.nominal_back_buckets == nominal_back);
  assert(actual.back_scale == scale);
  assert(actual.allocated_back_buckets == highest + 1u);
  assert(actual.addressable_back_buckets == distinct);
}

static void test_crumb_geometry_accounting(void) {
  const bcf_config_t *profiles[] = {
      &bcf53_config, &bcf36_config, &bcf52t_config};
  for (size_t profile = 0u; profile < sizeof(profiles) / sizeof(*profiles);
       ++profile)
    for (uint32_t fronts = 1u; fronts <= 1024u; ++fronts)
      assert_crumb_geometry_image(profiles[profile], fronts);

  /* Keep the shared helper generic: independently check several smaller and
   * larger power-of-two ratios in addition to the shipped C=8 layouts. */
  bcf_config_t ratio_two = bcf53_config;
  const uint32_t ratios[] = {2u, 4u, 8u, 16u, 32u};
  for (size_t ratio_index = 0u;
       ratio_index < sizeof(ratios) / sizeof(*ratios); ++ratio_index) {
    const uint32_t ratio = ratios[ratio_index];
    ratio_two.front_back_ratio = (uint8_t)ratio;
    ratio_two.crumb_bits = (uint8_t)(1u + bcf_config_log2_ratio(&ratio_two));
    for (uint32_t fronts = 1u; fronts <= 256u; ++fronts)
      assert_crumb_geometry_image(&ratio_two, fronts);
  }

  /* Divisibility by C alone does not make both CRUMB choices uniformly
   * distributed. This concrete integer-construction case has a complete
   * final C-group but choice 1 still has eight preimages for bucket 0 and one
   * for bucket 1. The mapping remains recoverable; do not turn this into a
   * uniformity requirement when changing geometry code or documentation. */
  enum { FRONT_COUNT = 72u, RATIO = 8u, ALLOCATED_BACKS = 16u };
  uint32_t choice1_preimages[ALLOCATED_BACKS] = {0u};
  const uint32_t nominal_back = (FRONT_COUNT + RATIO - 1u) / RATIO;
  const uint32_t scale = nominal_back / RATIO;
  assert(nominal_back == 9u && scale == 1u);
  for (uint32_t front = 0u; front < FRONT_COUNT; ++front) {
    uint32_t b0, b1, c0, c1;
    crumb_mapping_oracle(&bcf53_config, front, scale, &b0, &b1, &c0, &c1);
    (void)b0;
    (void)c0;
    (void)c1;
    assert(b1 < ALLOCATED_BACKS);
    ++choice1_preimages[b1];
  }
  assert(choice1_preimages[0] == 8u);
  assert(choice1_preimages[1] == 1u);
  assert_crumb_geometry_image(&bcf53_config, FRONT_COUNT);
}

static void test_one_front_addressable_capacity(void) {
  const bcf_config_t *fixed_profiles[] = {
      &bcf53_config, &bcf36_config, &bcf52t_config};
  for (size_t profile = 0u;
       profile < sizeof(fixed_profiles) / sizeof(*fixed_profiles); ++profile) {
    const bcf_config_t *cfg = fixed_profiles[profile];
    const size_t expected = (size_t)cfg->front_capacity + cfg->back_capacity;
    bcf_filter_t *filter = bcf_internal_configured_create(cfg, 1u);
    assert(filter != NULL);
    assert(filter->num_back_buckets == 1u);
    assert(bcf_filter_logical_bytes(filter) == 128u);
    assert(bcf_filter_slot_capacity(filter) == expected);
    for (uint32_t r = 0u; r < expected; ++r) {
      assert(bcf_internal_insert_decoded(filter, 0u, cfg->minibuckets - 1u,
                                         r) == BCF_OK);
      assert(bcf_internal_lookup_decoded(filter, 0u, cfg->minibuckets - 1u,
                                         r));
    }
    assert(bcf_internal_insert_decoded(filter, 0u, cfg->minibuckets - 1u,
                                       (uint32_t)expected) == BCF_ERR_FULL);
    assert(bcf_filter_count(filter) == expected && bcf_filter_validate(filter));
    bcf_internal_configured_destroy(filter);
  }

  for (unsigned profile = BCF_X_PROFILE_53;
       profile <= BCF_X_PROFILE_52T; ++profile) {
    bcf_x_geometry_t geometry;
    assert(bcf_x_geometry((bcf_x_profile_t)profile, &geometry));
    bcf_x_table_t *table =
        bcf_x_table_create((bcf_x_profile_t)profile, 1u, 0u);
    assert(table != NULL);
    const size_t expected =
        (size_t)table->front_capacity + table->back_capacity;
    assert(table->back_count == 1u);
    assert(bcf_x_table_logical_bytes(table) == 128u);
    assert(bcf_x_table_max_x_slot_capacity(table) == expected);
    for (uint32_t r = 0u; r < expected; ++r) {
      const uint64_t canonical =
          ((uint64_t)(geometry.minibuckets - 1u)
           << geometry.base_remainder_bits) |
          r;
      assert(bcf_x_table_replay(table, canonical, 0u) == BCF_OK);
      mutation_property_require("x_second_backyard_lookup",
                                bcf_x_table_lookup(table, canonical));
    }
    const uint64_t overflow =
        ((uint64_t)(geometry.minibuckets - 1u)
         << geometry.base_remainder_bits) |
        expected;
    assert(bcf_x_table_replay(table, overflow, 0u) == BCF_ERR_FULL);
    assert(bcf_x_table_count(table) == expected && bcf_x_table_validate(table));
    bcf_x_table_destroy(table);
  }
}

static void test_arbitrary_front_bucket_reduction(void) {
  static const uint32_t bucket_counts[] = {1u,   3u,   7u,    31u,   63u,
                                           64u,  65u,  127u,  257u,  511u,
                                           512u, 513u, 4095u, 4096u, 4097u};
  static const uint64_t keys[] = {0,
                                  1,
                                  UINT64_C(0xffff),
                                  UINT64_C(0x123456789abcdef0),
                                  UINT64_C(0xffffffffffffffff),
                                  UINT64_C(0x8000000000000000)};
  for (size_t b = 0; b < NUM_BACKENDS; ++b) {
    for (size_t n = 0; n < sizeof(bucket_counts) / sizeof(bucket_counts[0]);
         ++n) {
      void *filter = g_backends[b].create(bucket_counts[n]);
      assert(filter != NULL);
      if (b < 3) {
        const bcf_filter_t *fixed = filter;
        assert_crumb_mapping(fixed);
      }
      for (size_t k = 0; k < sizeof(keys) / sizeof(keys[0]); ++k) {
        assert(g_backends[b].reset(filter) == BCF_OK);
        assert(g_backends[b].insert(filter, keys[k]) == BCF_OK);
        ectx_t actual = {0};
        assert(g_backends[b].enumerate(filter, enum_cb, &actual) == BCF_OK);
        assert(actual.n == 1);
        assert(actual.buf[0] ==
               canonical_of(&g_backends[b].cfg, bucket_counts[n], keys[k]));
        free(actual.buf);
      }
      g_backends[b].destroy(filter);
    }
  }
}

static void test_metadata_view_exhaustive(void) {
  enum { M = 4, CAP = 4, META = M + CAP };
  for (uint32_t a = 0; a <= CAP; ++a)
    for (uint32_t b = 0; b + a <= CAP; ++b)
      for (uint32_t c = 0; c + b + a <= CAP; ++c)
        for (uint32_t d = 0; d + c + b + a <= CAP; ++d) {
          uint32_t sizes[M] = {a, b, c, d};
          uint8_t metadata[1] = {0};
          uint32_t pos = 0, expected_count = a + b + c + d;
          uint32_t zeros[M];
          for (uint32_t m = 0; m < M; ++m) {
            for (uint32_t i = 0; i < sizes[m]; ++i, ++pos)
              metadata[0] |= (uint8_t)(1u << pos);
            zeros[m] = pos++;
          }
          for (uint32_t k = 0; k < M; ++k) {
            uint32_t count = UINT32_MAX, zero = UINT32_MAX;
            assert(bcf_test_metadata_view(metadata, META, k, &count, &zero));
            assert(count == expected_count);
            assert(zero == zeros[k]);
          }
        }
}

/* This oracle scans individual bits; it never calls a production selector.
 * Malformed images retain the old width-sentinel arithmetic, while valid
 * fixtures cover every occupancy, concentrated runs, and both word halves. */
static void test_two_word_lookup_ranges(void) {
  uint64_t state = UINT64_C(0x8196975129327134);
  for (uint32_t bits = BCF52T_META_BITS; bits <= BCF53_META_BITS; ++bits) {
    const uint32_t minis = bits == BCF52T_META_BITS ? BCF52T_M : BCF53_M;
    uint32_t cases[3] = {0u};
    for (uint32_t sample = 0u; sample < 8192u; ++sample) {
      uint8_t metadata[16], original[16];
      for (size_t byte = 0u; byte < sizeof(metadata); ++byte) {
        state = state * UINT64_C(6364136223846793005) + 1u;
        metadata[byte] = (uint8_t)(state >> 32u);
      }
      if (sample < minis * (BCF53_FRONT_CAPACITY + 1u)) {
        memset(metadata, 0, 13u);
        const uint32_t run = sample / minis, owner = sample % minis;
        for (uint32_t i = 0u; i < run; ++i) {
          const uint32_t bit = owner + i;
          metadata[bit >> 3u] |= (uint8_t)(1u << (bit & 7u));
        }
      } else if ((sample & 31u) == 0u) {
        memset(metadata, UINT8_MAX, 13u); /* Missing separators. */
      }
      if (bits == BCF52T_META_BITS && (sample & 1u) != 0u)
        metadata[12] |= UINT8_C(0x80); /* Held lock is not a separator. */
      memcpy(original, metadata, sizeof(original));
      uint32_t positions[BCF53_META_BITS], zeros = 0u, population = 0u;
      for (uint32_t bit = 0u; bit < bits; ++bit) {
        if (((metadata[bit >> 3u] >> (bit & 7u)) & 1u) == 0u)
          positions[zeros++] = bit;
        else
          ++population;
      }
      for (uint32_t q = 0u; q <= minis + 2u; ++q) {
        const uint32_t m = q == minis + 2u ? UINT32_MAX : q;
        const uint32_t previous = m != 0u && m < minis
            ? (m - 1u < zeros ? positions[m - 1u] : bits) : 0u;
        const uint32_t current = m < zeros ? positions[m] : bits;
        const uint32_t expected_start = m == 0u ? 0u
            : m >= minis ? population : previous - (m - 1u);
        const uint32_t expected_end = m >= minis - 1u
            ? population : current - m;
        uint32_t start = UINT32_MAX, length = UINT32_MAX;
        assert(bcf_test_two_word_lookup_range(metadata, bits, m,
                                              &start, &length));
        if (start != expected_start || length != expected_end - expected_start)
          fprintf(stderr, "two-word range: bits=%u sample=%u m=%u zeros=%u "
                  "got=%u/%u expected=%u/%u\n", bits, sample, m, zeros,
                  start, length, expected_start, expected_end - expected_start);
        assert(start == expected_start &&
               length == expected_end - expected_start);
        assert(memcmp(metadata, original, sizeof(original)) == 0);
        if (m != 0u && m < minis - 1u && current < bits)
          ++cases[previous < 64u ? (current < 64u ? 0u : 1u) : 2u];
      }
    }
    assert(cases[0] != 0u && cases[1] != 0u && cases[2] != 0u);
  }
}

static void test_two_word_front_delete_images(void) {
  for (uint32_t minis = BCF52T_M; minis <= BCF53_M; ++minis) {
    const uint32_t bits = minis + BCF53_FRONT_CAPACITY;
    for (uint32_t count = 0u; count <= BCF53_FRONT_CAPACITY; ++count) {
      for (uint32_t shape = 0u; shape < minis + 2u; ++shape) {
        uint8_t original[64];
        memset(original, 0xa5, sizeof(original));
        memset(original, 0, 13u);
        uint32_t sizes[BCF53_M] = {0u};
        for (uint32_t i = 0u; i < count; ++i)
          ++sizes[shape < minis ? shape : shape == minis ? i % minis
                                                          : (i * 17u) % minis];
        uint32_t bit = 0u;
        for (uint32_t m = 0u; m < minis; ++m) {
          for (uint32_t i = 0u; i < sizes[m]; ++i, ++bit)
            original[bit / 8u] |= (uint8_t)(1u << (bit % 8u));
          ++bit;
        }
        if (minis == BCF52T_M && ((count + shape) & 1u))
          original[12] |= UINT8_C(0x80);
        for (uint32_t i = 0u; i < count; ++i)
          original[13u + i] = (uint8_t)((i + shape) % 3u);
        uint32_t start = 0u;
        for (uint32_t m = 0u; m < minis; ++m) {
          for (uint32_t query = 0u; query < 4u; ++query) {
            uint8_t actual[64], expected[64];
            memcpy(actual, original, sizeof(actual));
            memcpy(expected, original, sizeof(expected));
            uint32_t found = start;
            while (found < start + sizes[m] && original[13u + found] != query)
              ++found;
            const bool present = found < start + sizes[m];
            if (minis == BCF52T_M)
              assert(bcf_test_find_bcf52t_front_match(original, m, query) ==
                     (present ? found : UINT32_MAX));
            if (present) {
              for (uint32_t i = found; i + 1u < count; ++i)
                expected[13u + i] = original[14u + i];
              /* Delete the run's final unary one, independent of selectors. */
              const uint32_t removed = start + sizes[m] + m - 1u;
              for (uint32_t dst = removed; dst < bits; ++dst) {
                const uint32_t value = dst + 1u < bits
                    ? (original[(dst + 1u) / 8u] >> ((dst + 1u) % 8u)) & 1u
                    : 0u;
                expected[dst / 8u] = (uint8_t)(
                    (expected[dst / 8u] & ~(1u << (dst % 8u))) |
                    (value << (dst % 8u)));
              }
            }
            assert(bcf_test_delete_two_word_front(actual, minis, m, query) ==
                   present);
            assert(memcmp(actual, expected, sizeof(actual)) == 0);
          }
          start += sizes[m];
        }
      }
    }
  }
}

static void test_published_metadata_descriptors(void) {
  test_two_word_lookup_ranges();
  test_two_word_front_delete_images();
  static const struct {
    uint32_t mini_buckets, capacity;
  } geometries[] = {
      {36u, 28u}, {36u, 22u}, {53u, 35u}, {52u, 51u}, {53u, 51u}};
  uint64_t state = UINT64_C(0x6a09e667f3bcc909);
  for (size_t g = 0; g < sizeof(geometries) / sizeof(geometries[0]); ++g) {
    uint32_t M = geometries[g].mini_buckets;
    uint32_t capacity = geometries[g].capacity;
    uint32_t meta_bits = M + capacity;
    for (uint32_t trial = 0; trial < 256u; ++trial) {
      uint32_t sizes[BCF53_M] = {0};
      uint8_t metadata[16] = {0};
      state = state * UINT64_C(6364136223846793005) + 1u;
      uint32_t total = trial < 3u ? trial : (uint32_t)(state % (capacity + 1u));
      for (uint32_t i = 0; i < total; ++i) {
        state = state * UINT64_C(6364136223846793005) + 1u;
        sizes[(uint32_t)(state % M)]++;
      }
      uint32_t bit = 0, expected_max = UINT32_MAX;
      for (uint32_t m = 0; m < M; ++m) {
        for (uint32_t i = 0; i < sizes[m]; ++i, ++bit)
          metadata[bit >> 3] |= (uint8_t)(1u << (bit & 7u));
        if (sizes[m] != 0)
          expected_max = m;
        ++bit;
      }
      assert(bit <= meta_bits);

      if (M == BCF36_M && capacity == BCF36_FRONT_CAPACITY && total != 0u) {
        uint32_t actual_m, start, length, zero;
        assert(bcf_test_bcf36_metadata_terminal(metadata, total, &actual_m,
                                               &start, &length, &zero));
        assert(actual_m == expected_max);
        assert(length == sizes[expected_max]);
        assert(start == total - sizes[expected_max]);
        assert(zero == total + expected_max);
      }

      uint32_t expected_start = 0;
      for (uint32_t m = 0; m < M; ++m) {
        uint32_t actual_count, actual_start, actual_length, actual_max;
        assert(bcf_test_metadata_descriptor(metadata, meta_bits, M, m,
                                            &actual_count, &actual_start,
                                            &actual_length, &actual_max));
        assert(actual_count == total);
        assert(actual_start == expected_start);
        assert(actual_length == sizes[m]);
        assert(actual_max == expected_max);
        if (M == BCF36_M) {
          uint32_t zero, start, length;
          assert(bcf_test_bcf36_metadata_selection(metadata, m, &zero,
                                                  &start, &length));
          assert(start == expected_start);
          assert(length == sizes[m]);
          assert(zero == expected_start + sizes[m] + m);
          assert(bcf_test_bcf36_lookup_range(metadata, m, &start, &length));
          assert(start == expected_start && length == sizes[m]);
        }
        expected_start += sizes[m];
      }
    }
  }
}

/* Every occupancy and single-run position tests empty neighbours, first/last
 * separators, full metadata, and ordinals on either side of byte boundaries.
 * The mixed-run descriptor fixtures above exercise the same selectors too. */
static void test_bcf36_residual_pairs_and_delete_images(void) {
  uint64_t state = UINT64_C(0x8993656972345612);
  for (uint32_t bits = 58u; bits <= BCF36_META_BITS; bits += 6u) {
    for (uint32_t sample = 0u; sample < 4096u; ++sample) {
      uint8_t metadata[8];
      for (size_t byte = 0u; byte < sizeof(metadata); ++byte) {
        state = state * UINT64_C(6364136223846793005) + 1u;
        metadata[byte] = (uint8_t)(state >> 32u);
      }
      if ((sample & 31u) == 0u)
        memset(metadata, UINT8_MAX, sizeof(metadata));
      uint32_t positions[64], zeros = 0u;
      for (uint32_t bit = 0u; bit < bits; ++bit)
        if (((metadata[bit >> 3u] >> (bit & 7u)) & 1u) == 0u)
          positions[zeros++] = bit;
      for (uint32_t q = 0u; q <= BCF36_M; ++q) {
        const uint32_t rank = q == BCF36_M ? UINT32_MAX : q;
        uint32_t previous = 123u, current = 234u;
        const bool expected = q != BCF36_M && q + 1u < zeros;
        assert(bcf_test_bcf36_residual_pair(metadata, bits, rank,
                                            &previous, &current) == expected);
        if (expected)
          assert(previous == positions[q] && current == positions[q + 1u]);
        else
          assert(previous == 123u && current == 234u);
      }
    }
  }

  /* Compare the actual ARM partial-deletion consumer's complete image. Each
   * run includes duplicates; inactive bytes are deliberately nonzero. */
  for (uint32_t count = 0u; count <= BCF36_FRONT_CAPACITY; ++count) {
    for (uint32_t shape = 0u; shape < BCF36_M + 2u; ++shape) {
      uint8_t original[64];
      for (size_t byte = 0u; byte < sizeof(original); ++byte) {
        state = state * UINT64_C(6364136223846793005) + 1u;
        original[byte] = (uint8_t)(state >> 32u);
      }
      memset(original, 0, 8u);
      uint32_t runs[BCF36_M] = {0u}, bit = 0u;
      for (uint32_t i = 0u; i < count; ++i) {
        state = state * UINT64_C(6364136223846793005) + 1u;
        ++runs[shape < BCF36_M ? shape
            : shape == BCF36_M ? i % BCF36_M : (uint32_t)(state % BCF36_M)];
      }
      for (uint32_t m = 0u; m < BCF36_M; ++m) {
        for (uint32_t i = 0u; i < runs[m]; ++i, ++bit)
          original[bit >> 3u] |= (uint8_t)(1u << (bit & 7u));
        ++bit;
      }
      for (uint32_t i = 0u; i < count; ++i) {
        original[8u + i * 2u] = (uint8_t)(i % 3u);
        original[9u + i * 2u] = 0u;
      }
      uint32_t start = 0u;
      for (uint32_t m = 0u; m < BCF36_M; ++m) {
        for (uint32_t query = 0u; query < 4u; ++query) {
          uint8_t actual[64], expected[64];
          memcpy(actual, original, sizeof(actual));
          memcpy(expected, original, sizeof(expected));
          uint32_t found = start;
          while (found < start + runs[m] && original[8u + found * 2u] != query)
            ++found;
          const bool present = found < start + runs[m];
          if (present) {
            for (uint32_t i = found; i + 1u < count; ++i) {
              expected[8u + i * 2u] = original[8u + (i + 1u) * 2u];
              expected[9u + i * 2u] = original[9u + (i + 1u) * 2u];
            }
            /* Unary counts remove the one before this run's separator. */
            const uint32_t removed_bit = start + runs[m] + m - 1u;
            for (uint32_t dst = removed_bit; dst < 64u; ++dst) {
              const uint32_t value = dst + 1u < 64u
                  ? (original[(dst + 1u) >> 3u] >> ((dst + 1u) & 7u)) & 1u
                  : 0u;
              expected[dst >> 3u] = (uint8_t)(
                  (expected[dst >> 3u] & ~(1u << (dst & 7u))) |
                  (value << (dst & 7u)));
            }
          }
          assert(mini_filter_delete_bcf36_front_scalar(
                     actual, m, query, sizeof(actual), 0u) == present);
          assert(memcmp(actual, expected, sizeof(actual)) == 0);
        }
        start += runs[m];
      }
    }
  }
  uint8_t empty_back[64] = {0};
  empty_back[7] = UINT8_C(0xfc); /* Every nonmetadata padding bit is set. */
  const uint32_t invalid_minis[] = {BCF36_M, BCF36_M + 1u, UINT32_MAX};
  for (size_t i = 0u; i < sizeof(invalid_minis) / sizeof(*invalid_minis); ++i)
    assert(mini_filter_query_bcf36_back_scalar(
               empty_back, invalid_minis[i], 0u, sizeof(empty_back)) ==
           BCF_ABSENT);
}

static void test_bcf36_fixed_metadata_selection(void) {
  test_bcf36_residual_pairs_and_delete_images();
  for (uint32_t count = 0u; count <= BCF36_FRONT_CAPACITY; ++count) {
    for (uint32_t resident_m = 0u; resident_m < BCF36_M; ++resident_m) {
      uint8_t metadata[8] = {0};
      for (uint32_t i = 0u; i < count; ++i) {
        const uint32_t bit = resident_m + i;
        metadata[bit / 8u] |= (uint8_t)(1u << (bit & 7u));
      }
      uint32_t terminal_m, terminal_start, terminal_length, terminal_zero;
      if (count == 0u) {
        assert(!bcf_test_bcf36_metadata_terminal(
            metadata, count, &terminal_m, &terminal_start, &terminal_length,
            &terminal_zero));
      } else {
        assert(bcf_test_bcf36_metadata_terminal(
            metadata, count, &terminal_m, &terminal_start, &terminal_length,
            &terminal_zero));
        assert(terminal_m == resident_m);
        assert(terminal_start == 0u && terminal_length == count);
        assert(terminal_zero == resident_m + count);
      }
      for (uint32_t m = 0u; m < BCF36_M; ++m) {
        uint32_t zero, start, length;
        const uint32_t expected_start = m > resident_m ? count : 0u;
        const uint32_t expected_length = m == resident_m ? count : 0u;
        assert(bcf_test_bcf36_metadata_selection(metadata, m, &zero,
                                                &start, &length));
        assert(start == expected_start);
        assert(length == expected_length);
        assert(zero == expected_start + expected_length + m);
        assert(bcf_test_bcf36_lookup_range(metadata, m, &start, &length));
        assert(start == expected_start && length == expected_length);
      }
    }
  }
}

/* Public validation is a semantic contract, not a geometry smoke test.  Build
 * the same one-overflow state for every variant and corrupt one invariant at a
 * time while retaining byte-exact restoration between cases. */
static void test_public_validation_rejects_corruption(void) {
  for (int i = 0; i < NUM_BACKENDS; ++i) {
    backend_t *backend = &g_backends[i];
    if (backend->dynamic_x)
      continue;
    void *object = backend->create(8);
    assert(object != NULL);
    bcf_filter_t *bf = (bcf_filter_t *)object;
    const uint32_t source_m = bf->cfg.minibuckets / 2u;
    for (uint32_t n = 0; n < bf->cfg.front_capacity; ++n)
      assert(bcf_internal_insert_decoded(bf, 0, source_m, 1) == BCF_OK);
    assert(bcf_internal_insert_decoded(bf, 0, bf->cfg.minibuckets - 1u, 2) ==
           BCF_OK);
    assert(backend->validate(object));

    uint32_t back_index = UINT32_MAX;
    for (uint32_t b = 0; b < bf->num_back_buckets; ++b) {
      uint8_t *bucket = bf->back_buckets + (size_t)b * bf->back_bucket_bytes;
      if (bits_get(bucket, 0, bf->back_meta_bits, bf->back_meta_bits) != 0) {
        back_index = b;
        break;
      }
    }
    assert(back_index != UINT32_MAX);
    uint8_t *back =
        bf->back_buckets + (size_t)back_index * bf->back_bucket_bytes;
    uint8_t saved_back[BCF53_BUCKET_BYTES];
    memcpy(saved_back, back, bf->back_bucket_bytes);

    /* A representable crumb/back-bucket pair that cannot invert to this
     * finite front-yard geometry must be rejected. */
    const uint32_t back_meta_bytes = (bf->back_meta_bits + 7u) / 8u;
    uint8_t *payload = back + back_meta_bytes;
    uint32_t payload_bits = (bf->back_bucket_bytes - back_meta_bytes) * 8u;
    uint32_t bad_crumb = UINT32_MAX;
    for (uint32_t crumb = 0; crumb < (1u << bf->cfg.crumb_bits); ++crumb) {
      uint32_t recovered;
      if (!bcf_backyard_to_front_bucket(bf, back_index, crumb, &recovered)) {
        bad_crumb = crumb;
        break;
      }
    }
    assert(bad_crumb != UINT32_MAX);
    uint32_t bad_combined = (bad_crumb << bf->cfg.rem_bits) | UINT32_C(2);
    bits_set(payload, 0, bf->back_element_bits, bad_combined, payload_bits);
    assert(!backend->validate(object));
    memcpy(back, saved_back, bf->back_bucket_bytes);

    /* Reassign the tail record to mini-bucket zero: it is now smaller than
     * the retained front maximum and violates the prefix property. */
    memset(back, 0, back_meta_bytes);
    bits_set(back, 0, 1, 1, bf->back_meta_bits);
    assert(!backend->validate(object));
    memcpy(back, saved_back, bf->back_bucket_bytes);

    /* Remove directly from a full front without promotion. The leftover
     * backyard record then reconstructs to a non-full front. */
    uint8_t saved_front[BCF53_BUCKET_BYTES];
    uint8_t *front = bf->front_buckets;
    memcpy(saved_front, front, bf->front_bucket_bytes);
    assert(mini_filter_delete(
        front, bf->front_meta_bits, bf->cfg.minibuckets, bf->cfg.front_capacity,
        bf->front_element_bits, bf->cfg.rem_bits, source_m, 1,
        bf->front_bucket_bytes, bf->front_data_bit_offset));
    assert(!backend->validate(object));
    memcpy(front, saved_front, bf->front_bucket_bytes);
    assert(backend->validate(object));
    backend->destroy(object);
  }
}

static bool absent_from_every_canonical_model(uint64_t key) {
  for (int i = 0; i < NUM_BACKENDS; i++) {
    uint64_t canonical =
        canonical_of(&g_backends[i].cfg, g_backends[i].nf, key);
    if (bcrm_contains(&g_models[i], canonical))
      return false;
  }
  return true;
}

static bool multiset_matches(const backend_t *backend, const bcf_ref_model_t *m,
                             size_t *out_n) {
  ectx_t c = {NULL, 0, 0};
  if (backend->enumerate(backend->bf, enum_cb, &c) != BCF_OK) {
    free(c.buf);
    return false;
  }
  if (c.n != (size_t)m->total) {
    free(c.buf);
    return false;
  }
  if (c.n > 1)
    qsort(c.buf, c.n, sizeof(uint64_t), cmp_u64);

  uint64_t *ref = (uint64_t *)malloc(((size_t)m->total + 1) * sizeof(uint64_t));
  size_t rn = 0;
  for (size_t i = 0; i < m->cap; i++) {
    if (!m->slots[i].occupied)
      continue;
    for (uint64_t k = 0; k < m->slots[i].count; k++)
      ref[rn++] = m->slots[i].key;
  }
  if (rn > 1)
    qsort(ref, rn, sizeof(uint64_t), cmp_u64);
  bool eq = (rn == c.n) &&
            (rn == 0 || memcmp(ref, c.buf, rn * sizeof(uint64_t)) == 0);
  if (out_n)
    *out_n = c.n;
  free(ref);
  free(c.buf);
  return eq;
}

typedef bcf_err_t (*decoded_mutation_fn)(bcf_filter_t *, uint32_t, uint32_t,
                                         uint32_t);

static bool same_filter_bytes(const bcf_filter_t *a, const bcf_filter_t *b) {
  return a->num_front_buckets == b->num_front_buckets &&
         a->num_back_buckets == b->num_back_buckets &&
         a->front_bucket_bytes == b->front_bucket_bytes &&
         a->back_bucket_bytes == b->back_bucket_bytes &&
         a->front_allocation_bytes == b->front_allocation_bytes &&
         a->back_allocation_bytes == b->back_allocation_bytes &&
         memcmp(a->front_buckets, b->front_buckets,
                a->front_allocation_bytes) == 0 &&
         memcmp(a->back_buckets, b->back_buckets, a->back_allocation_bytes) ==
             0;
}

static void sort_structural_pairs(uint16_t *pairs, size_t count) {
  for (size_t i = 1u; i < count; ++i) {
    uint16_t value = pairs[i];
    size_t j = i;
    while (j != 0u && pairs[j - 1u] > value) {
      pairs[j] = pairs[j - 1u];
      --j;
    }
    pairs[j] = value;
  }
}

/* Exercise every terminal mini-bucket, including highest occupied bits on
 * either side of the 64-bit split. The independent oracle sorts numeric
 * (mini-bucket,remainder) pairs, not production metadata or rank helpers. */
static void test_fixed_full_front_insert(bool threaded) {
  enum { N = BCF53_FRONT_CAPACITY };
  _Static_assert(BCF53_FRONT_CAPACITY == BCF52T_FRONT_CAPACITY,
                 "both full-front fixtures have 51 resident records");
  const uint32_t minis = threaded ? BCF52T_M : BCF53_M;
  const uint32_t meta_bits = minis + N;
  for (uint32_t terminal = 0u; terminal < minis; ++terminal) {
    for (uint32_t shape = 0u; shape < 4u; ++shape) {
      uint16_t resident[N];
      for (uint32_t i = 0u; i < N; ++i) {
        uint32_t mini = shape == 0u || i + 1u == N ? terminal
            : shape == 1u ? (i * 17u + i / 3u) % (terminal + 1u)
            : 0u;
        uint32_t rem = shape == 0u ? 0u
            : shape == 2u ? 255u - i
            : (i * 29u + i / 5u) & 255u;
        resident[i] = (uint16_t)((mini << 8u) | rem);
      }
      /* Stable mini-bucket-only order leaves runs intentionally unsorted. */
      for (uint32_t i = 1u; i < N; ++i) {
        uint16_t value = resident[i];
        uint32_t j = i;
        while (j != 0u && (resident[j - 1u] >> 8u) > (value >> 8u)) {
          resident[j] = resident[j - 1u];
          --j;
        }
        resident[j] = value;
      }
      uint8_t original[BCF52T_BUCKET_BYTES] = {0};
      uint16_t maximum = 0u;
      for (uint32_t i = 0u; i < N; ++i) {
        uint32_t bit = i + (resident[i] >> 8u);
        original[bit >> 3u] |= (uint8_t)(1u << (bit & 7u));
        original[13u + i] = (uint8_t)resident[i];
        if (resident[i] > maximum)
          maximum = resident[i];
      }
      if (threaded)
        original[12] |= UINT8_C(0x80); /* Caller holds the front lock. */
      else {
        uint32_t mini, start, length, zero;
        assert(bcf_test_bcf53_metadata_terminal(
            original, &mini, &start, &length, &zero));
        uint32_t expected_start = 0u;
        while ((resident[expected_start] >> 8u) < terminal)
          ++expected_start;
        assert(mini == terminal && start == expected_start &&
               length == N - expected_start && zero == N + terminal);
      }
      const uint32_t queries[] = {
          0u, terminal, terminal + 1u < minis ? terminal + 1u : terminal};
      const uint32_t remainders[] = {
          0u, 1u, 255u, maximum & 255u,
          (maximum & 255u) == 0u ? 0u : (maximum & 255u) - 1u};
      for (size_t q = 0u; q < sizeof(queries) / sizeof(*queries); ++q) {
        for (size_t r = 0u; r < sizeof(remainders) / sizeof(*remainders); ++r) {
          uint8_t actual[BCF52T_BUCKET_BYTES], generic[BCF52T_BUCKET_BYTES];
          memcpy(actual, original, sizeof(actual));
          memcpy(generic, original, sizeof(generic));
          mini_insert_result_t result = threaded
              ? bcf_test_insert_bcf52t_front_scalar(
                    actual, queries[q], remainders[r], N)
              : mini_filter_insert_bcf53_front_scalar(
                    actual, queries[q], remainders[r], N, sizeof(actual), 0u);
          mini_insert_result_t reference = mini_filter_insert(
              generic, meta_bits, minis, N, BCF52T_REM_BITS,
              BCF52T_REM_BITS, queries[q], remainders[r], BCF52T_BUCKET_BYTES,
              N, 0u);
          assert(result.evict_m == reference.evict_m &&
                 result.evict_r == reference.evict_r);
          assert(memcmp(actual, generic, sizeof(actual)) == 0);
          if (threaded)
            assert((actual[12] & UINT8_C(0x80)) != 0u);

          /* Independently remove the last physical maximum, then insert at
           * the start of the incoming mini-bucket. Equal semantic copies do
           * not excuse changing the survivor order or selected occurrence. */
          uint16_t ordered[N];
          memcpy(ordered, resident, sizeof(ordered));
          const uint16_t incoming =
              (uint16_t)((queries[q] << 8u) | remainders[r]);
          if (incoming <= maximum) {
            size_t victim = 0u;
            for (size_t i = 0u; i < N; ++i)
              if (resident[i] == maximum)
                victim = i;
            memmove(ordered + victim, ordered + victim + 1u,
                    (N - victim - 1u) * sizeof(*ordered));
            size_t position = 0u;
            while (position < N - 1u &&
                   (ordered[position] >> 8u) < queries[q])
              ++position;
            memmove(ordered + position + 1u, ordered + position,
                    (N - position - 1u) * sizeof(*ordered));
            ordered[position] = incoming;
          }
          uint8_t independent[BCF53_BUCKET_BYTES] = {0};
          for (uint32_t i = 0u; i < N; ++i) {
            const uint32_t bit = i + (ordered[i] >> 8u);
            independent[bit >> 3u] |= (uint8_t)(1u << (bit & 7u));
            independent[13u + i] = (uint8_t)ordered[i];
          }
          if (threaded)
            independent[12] |= UINT8_C(0x80);
          assert(memcmp(actual, independent, sizeof(actual)) == 0);

          uint16_t expected[N + 1u], decoded[N];
          memcpy(expected, resident, sizeof(resident));
          expected[N] = (uint16_t)((queries[q] << 8u) | remainders[r]);
          sort_structural_pairs(expected, N + 1u);
          assert(result.evict_m == (int)(expected[N] >> 8u) &&
                 result.evict_r == (expected[N] & 255u));
          uint32_t count = 0u;
          for (uint32_t bit = 0u; bit < meta_bits; ++bit) {
            if (((actual[bit >> 3u] >> (bit & 7u)) & 1u) != 0u) {
              assert(count < N && bit >= count && bit - count < minis);
              decoded[count] = (uint16_t)(((bit - count) << 8u) |
                                         actual[13u + count]);
              ++count;
            }
          }
          assert(count == N);
          sort_structural_pairs(decoded, N);
          assert(memcmp(decoded, expected, sizeof(decoded)) == 0);
        }
      }
    }
  }
}

static void test_bcf53_backyard_metadata_selection(void) {
  for (uint32_t count = 0u; count <= BCF53_BACK_CAPACITY; ++count) {
    for (uint32_t shape = 0u; shape < 4u; ++shape) {
      uint8_t metadata[11] = {0}, before[11];
      uint32_t frequencies[BCF53_M] = {0};
      for (uint32_t i = 0u; i < count; ++i) {
        const uint32_t mini = shape == 0u ? 0u
            : shape == 1u ? BCF53_M - 1u
            : shape == 2u ? (i * 17u + i / 3u) % BCF53_M
            : (i * 13u + 19u) % BCF53_M;
        ++frequencies[mini];
      }
      uint32_t occupied = 0u;
      for (uint32_t mini = 0u; mini < BCF53_M; ++mini) {
        for (uint32_t i = 0u; i < frequencies[mini]; ++i) {
          const uint32_t bit = occupied++ + mini;
          metadata[bit >> 3u] |= (uint8_t)(1u << (bit & 7u));
        }
      }
      memcpy(before, metadata, sizeof(before));
      uint32_t prefix = 0u;
      for (uint32_t mini = 0u; mini < BCF53_M; ++mini) {
        uint32_t zero, start;
        assert(bcf_test_bcf53_back_metadata_selection(
            metadata, mini, &zero, &start));
        assert(start == prefix && zero == mini + prefix + frequencies[mini]);
        prefix += frequencies[mini];
        assert(memcmp(before, metadata, sizeof(before)) == 0);
      }
    }
  }
}

/* Focused semantic mutation oracle. A full terminal run containing 1..C must
 * retain 0..C-1 after inserting zero and overflow C. Build both byte images
 * independently of production packing/select helpers. Do not run the broader
 * implementation-equivalence fixtures before this designated property: an
 * incidental earlier assertion must not masquerade as its mutation kill. */
static void test_fixed_prefix_mutation_contract(const bcf_config_t *cfg,
                                                bool generic,
                                                const char *property) {
  uint8_t bucket[64] = {0}, expected[64];
  const uint32_t mini = cfg->minibuckets - 1u;
  const uint32_t capacity = cfg->front_capacity;
  const uint32_t metadata_bits = cfg->minibuckets + capacity;
  const uint32_t payload_start = (metadata_bits + 7u) / 8u;
  const uint32_t record_bytes = cfg->rem_bits / 8u;
  assert(record_bytes == 1u || record_bytes == 2u);
  for (uint32_t i = 0u; i < capacity; ++i) {
    const uint32_t bit = mini + i;
    bucket[bit / 8u] |= (uint8_t)(1u << (bit % 8u));
    bucket[payload_start + i * record_bytes] = (uint8_t)(i + 1u);
  }
  memcpy(expected, bucket, sizeof(expected));
  for (uint32_t i = 0u; i < capacity; ++i)
    expected[payload_start + i * record_bytes] = (uint8_t)i;
  mini_insert_result_t result;
  if (generic) {
    result = mini_filter_insert(bucket, metadata_bits, cfg->minibuckets,
        capacity, cfg->rem_bits, cfg->rem_bits, mini, 0u, 64u, capacity, 0u);
  } else if (cfg == &bcf53_config) {
    result = mini_filter_insert_bcf53_front_scalar(
        bucket, mini, 0u, capacity, 64u, 0u);
  } else {
    assert(cfg == &bcf36_config);
    /* The retained diagnostic scalar helper is not the optimized production
     * with-view helper targeted by this mutation. Reach that helper through
     * its real base-layout controller, without a second implementation as
     * the oracle. Allocation failures here remain unmarked setup failures. */
    bcf_filter_t *filter = bcf_internal_configured_create(cfg, 1u);
    assert(filter != NULL);
    memcpy(filter->front_buckets, bucket, sizeof(bucket));
    const bcf_err_t status = bcf_test_insert_bcf36_base(filter, 0u, mini, 0u);
    mutation_property_require(property,
        status == BCF_OK &&
        memcmp(filter->front_buckets, expected, sizeof(expected)) == 0 &&
        bcf_filter_count(filter) == (size_t)capacity + 1u &&
        bcf_internal_lookup_decoded(filter, 0u, mini, 0u) &&
        bcf_internal_lookup_decoded(filter, 0u, mini, capacity));
    bcf_internal_configured_destroy(filter);
    return;
  }
  mutation_property_require(property,
      result.evict_m == (int)mini && result.evict_r == capacity &&
      memcmp(bucket, expected, sizeof(bucket)) == 0);
}

static void test_fixed_orchestration_equivalence(void) {
  test_fixed_prefix_mutation_contract(&bcf53_config, true, "fixed_prefix_generic");
  test_fixed_prefix_mutation_contract(&bcf36_config, true, "fixed_prefix_generic");
  test_fixed_prefix_mutation_contract(&bcf53_config, false, "fixed_prefix_bcf53");
  test_fixed_prefix_mutation_contract(&bcf36_config, false, "fixed_prefix_bcf36");
  test_fixed_full_front_insert(false);
  test_fixed_full_front_insert(true);
  test_bcf53_backyard_metadata_selection();
  struct fixed_case {
    const bcf_config_t *cfg;
    decoded_mutation_fn insert_fixed;
    decoded_mutation_fn delete_fixed;
  } cases[] = {
      {&bcf53_config, bcf_test_insert_bcf53_base, bcf_test_delete_bcf53_base},
      {&bcf36_config, bcf_test_insert_bcf36_base, bcf_test_delete_bcf36_base},
      {&bcf52t_config, bcf_test_insert_bcf52t_base,
       bcf_test_delete_bcf52t_base},
  };
  static const size_t front_counts[] = {1u, 7u, 8u, 9u, 63u, 64u, 65u};

  for (size_t c = 0; c < sizeof(cases) / sizeof(*cases); c++) {
    const bcf_config_t *cfg = cases[c].cfg;
    const size_t attempts = cfg->front_capacity + 2u * cfg->back_capacity + 8u;
    for (size_t n = 0; n < sizeof(front_counts) / sizeof(*front_counts); n++) {
      bcf_filter_t *fixed =
          bcf_internal_configured_create(cfg, front_counts[n]);
      bcf_filter_t *generic =
          bcf_internal_configured_create(cfg, front_counts[n]);
      assert(fixed != NULL && generic != NULL);
      for (size_t i = 0; i < attempts; i++) {
        uint32_t m = (uint32_t)((i * 17u + i / 3u) % cfg->minibuckets);
        uint32_t r = (uint32_t)((i * 29u + i / 5u) &
                                ((UINT32_C(1) << cfg->rem_bits) - UINT32_C(1)));
        bcf_err_t a = cases[c].insert_fixed(fixed, 0, m, r);
        bcf_err_t b = bcf_internal_insert_decoded(generic, 0, m, r);
        assert(a == b);
        mutation_property_require("fixed_equal_load_layout",
                                  same_filter_bytes(fixed, generic));
        if (a == BCF_ERR_FULL)
          break;
      }
      for (size_t i = attempts; i > 0; i--) {
        size_t k = i - 1u;
        uint32_t m = (uint32_t)((k * 17u + k / 3u) % cfg->minibuckets);
        uint32_t r = (uint32_t)((k * 29u + k / 5u) &
                                ((UINT32_C(1) << cfg->rem_bits) - UINT32_C(1)));
        bcf_err_t a = cases[c].delete_fixed(fixed, 0, m, r);
        bcf_err_t b = bcf_internal_delete_decoded(generic, 0, m, r);
        assert(a == b);
        assert(same_filter_bytes(fixed, generic));
      }
      assert(bcf_filter_validate(fixed));
      assert(bcf_filter_validate(generic));
      bcf_internal_configured_destroy(fixed);
      bcf_internal_configured_destroy(generic);
    }

    /* The equal-mini-bucket, smaller-remainder case must evict the current
     * frontier rather than overflow the incoming record.  Besides checking
     * the front-prefix invariant directly, the lookup catches an especially
     * harmful regression: placing this record in the backyard makes it
     * unreachable because the refined front boundary prunes it. */
    bcf_filter_t *prefix = bcf_internal_configured_create(cfg, 1u);
    assert(prefix != NULL);
    const uint32_t m = cfg->minibuckets - 1u;
    for (uint32_t r = 1u; r <= cfg->front_capacity; r++)
      assert(cases[c].insert_fixed(prefix, 0u, m, r) == BCF_OK);
    assert(!bcf_internal_lookup_decoded(prefix, 0u, m, 0u));
    assert(cases[c].insert_fixed(prefix, 0u, m, 0u) == BCF_OK);
    const bool prefix_minimum_reachable =
        bcf_internal_lookup_decoded(prefix, 0u, m, 0u);
    mutation_property_require("fixed_prefix_generic", prefix_minimum_reachable);
    mutation_property_require("fixed_prefix_bcf53", prefix_minimum_reachable);
    mutation_property_require("fixed_prefix_bcf36", prefix_minimum_reachable);
    assert(bcf_internal_lookup_decoded(prefix, 0u, m,
                                       cfg->front_capacity));
    assert(bcf_filter_count(prefix) == (size_t)cfg->front_capacity + 1u);
    assert(bcf_filter_validate(prefix));
    bcf_internal_configured_destroy(prefix);

    /* Promotion is the inverse of overflow: after deleting the front minimum,
     * it must restore the smallest CRUMB-owned (m, r) pair. Three tails make
     * this observable whether the two back choices coincide or balance across
     * distinct buckets. Promoting a larger tail leaves the smallest overflowed
     * pair behind the new front frontier, where lookup would prune it. */
    bcf_filter_t *promotion = bcf_internal_configured_create(cfg, 1u);
    assert(promotion != NULL);
    const uint32_t promotion_m = cfg->minibuckets - 1u;
    const uint32_t first_front_r = 100u;
    for (uint32_t i = 0u; i < cfg->front_capacity; ++i)
      assert(cases[c].insert_fixed(promotion, 0u, promotion_m,
                                   first_front_r + i) == BCF_OK);
    assert(cases[c].insert_fixed(promotion, 0u, promotion_m, 99u) == BCF_OK);
    assert(cases[c].insert_fixed(promotion, 0u, promotion_m, 98u) == BCF_OK);
    assert(cases[c].insert_fixed(promotion, 0u, promotion_m, 97u) == BCF_OK);
    assert(cases[c].delete_fixed(promotion, 0u, promotion_m, 97u) == BCF_OK);
    mutation_property_require(
        "fixed_promotion_minimum",
        bcf_internal_lookup_decoded(promotion, 0u, promotion_m,
                                    first_front_r + cfg->front_capacity - 3u));
    assert(bcf_filter_validate(promotion));
    bcf_internal_configured_destroy(promotion);
  }
}

static bool trace_matches_lookup(const backend_t *backend, uint64_t key) {
  bool lookup = backend->lookup(backend->bf, key);
  if (backend->dynamic_x)
    return true;
  bcf_lookup_trace_t trace =
      bcf_internal_trace_lookup((const bcf_filter_t *)backend->bf, key);
  return trace.found == lookup && trace.front_bucket_probes == 1u &&
         trace.backyard_queries <= 2u &&
         trace.distinct_backyard_buckets <= 2u &&
         trace.distinct_backyard_buckets <= trace.backyard_queries &&
         (trace.backyard_queries == 0u ? trace.distinct_backyard_buckets == 0u
                                       : trace.distinct_backyard_buckets >= 1u);
}

static void assert_fixed_lookup_trace(const bcf_filter_t *filter, uint64_t key,
                                      bool found, uint8_t queries,
                                      uint8_t distinct) {
  bcf_lookup_trace_t trace = bcf_internal_trace_lookup(filter, key);
  assert(trace.found == found);
  assert(trace.front_bucket_probes == 1u);
  if (trace.backyard_queries != queries ||
      trace.distinct_backyard_buckets != distinct) {
    fprintf(stderr,
            "fixed trace mismatch: key=%016llx queries=%u/%u distinct=%u/%u\n",
            (unsigned long long)key, trace.backyard_queries, queries,
            trace.distinct_backyard_buckets, distinct);
    assert(0);
  }
  assert(trace.distinct_backyard_buckets <= trace.backyard_queries);
}

/* Trace accounting follows physical backyard reads, not the number of CRUMB
 * candidates. Exercise each fixed profile both before and after expansion:
 * equal candidate loads place the first overflow in b1, then the next in b0.
 */
static void test_fixed_lookup_trace_accounting(void) {
  static const uint32_t levels[] = {0u, 1u};
  for (int backend = 0; backend < 3; ++backend) {
    for (size_t li = 0u; li < sizeof(levels) / sizeof(*levels); ++li) {
      void *object = create_at_level(backend, 64u, levels[li]);
      bcf_filter_t *filter = fixture_fixed_core(backend, object);
      uint32_t front = 0u, b0 = 0u, b1 = 0u, c0 = 0u, c1 = 0u;
      bool distinct_candidates = false;
      for (uint32_t candidate = 0u; candidate < filter->num_front_buckets;
           ++candidate) {
        bcf_frontyard_to_backyard_hash(&filter->cfg, candidate, filter->scale,
                                       &b0, &b1, &c0, &c1);
        if (b0 != b1) {
          front = candidate;
          distinct_candidates = true;
          break;
        }
      }
      assert(distinct_candidates);
      const uint32_t front_remainder = filter->cfg.front_capacity + 10u;
      for (uint32_t i = 0u; i < filter->cfg.front_capacity; ++i)
        assert(bcf_internal_insert_decoded(filter, front, 0u,
                                           front_remainder + i) == BCF_OK);

      uint64_t front_hit = 0u, front_pruned = 0u;
      uint64_t second_hit = 0u, first_hit = 0u, back_miss = 0u;
      assert(bcf_filter_encode_fingerprint(filter, front, 0u,
                                           front_remainder, &front_hit));
      assert(bcf_filter_encode_fingerprint(filter, front, 0u, 0u,
                                           &front_pruned));
      assert(bcf_filter_encode_fingerprint(filter, front, 1u, 1u,
                                           &second_hit));
      assert(bcf_filter_encode_fingerprint(filter, front, 2u, 2u,
                                           &first_hit));
      assert(bcf_filter_encode_fingerprint(filter, front, 3u, 3u,
                                           &back_miss));
      assert(bcf_internal_insert_decoded(filter, front, 1u, 1u) == BCF_OK);
      assert(bcf_internal_insert_decoded(filter, front, 2u, 2u) == BCF_OK);
      assert(bcf_filter_validate(filter));

      assert_fixed_lookup_trace(filter, front_hit, true, 0u, 0u);
      assert_fixed_lookup_trace(filter, front_pruned, false, 0u, 0u);
      assert_fixed_lookup_trace(filter, first_hit, true, 1u, 1u);
      assert_fixed_lookup_trace(filter, second_hit, true, 2u, 2u);
      assert_fixed_lookup_trace(filter, back_miss, false, 2u, 2u);
      g_backends[backend].destroy(object);
    }

    /* The fixed lookup issues both candidate queries for an aliasing mapping,
     * but they are reads of one physical backyard bucket. */
    void *object = create_at_level(backend, 1u, 0u);
    bcf_filter_t *filter = fixture_fixed_core(backend, object);
    uint32_t b0, b1, c0, c1;
    bcf_frontyard_to_backyard_hash(&filter->cfg, 0u, filter->scale, &b0, &b1,
                                   &c0, &c1);
    assert(b0 == b1);
    const uint32_t front_remainder = filter->cfg.front_capacity + 10u;
    for (uint32_t i = 0u; i < filter->cfg.front_capacity; ++i)
      assert(bcf_internal_insert_decoded(filter, 0u, 0u,
                                         front_remainder + i) == BCF_OK);
    uint64_t alias_hit = 0u, alias_miss = 0u;
    assert(bcf_filter_encode_fingerprint(filter, 0u, 1u, 1u, &alias_hit));
    assert(bcf_filter_encode_fingerprint(filter, 0u, 2u, 2u, &alias_miss));
    assert(bcf_internal_insert_decoded(filter, 0u, 1u, 1u) == BCF_OK);
    assert(bcf_filter_validate(filter));
    assert_fixed_lookup_trace(filter, alias_hit, true, 2u, 1u);
    assert_fixed_lookup_trace(filter, alias_miss, false, 2u, 1u);
    g_backends[backend].destroy(object);

    if (backend == 2) {
      /* The expanded BCF52T alias path scans one locked physical bucket while
       * retaining the observable two-CRUMB probe sequence. */
      object = create_at_level(backend, 1u, 1u);
      filter = fixture_fixed_core(backend, object);
      bcf_frontyard_to_backyard_hash(&filter->cfg, 0u, filter->scale, &b0,
                                     &b1, &c0, &c1);
      assert(b0 == b1 && c0 != c1);
      for (uint32_t i = 0u; i < filter->cfg.front_capacity; ++i)
        assert(bcf_internal_insert_decoded(filter, 0u, 0u,
                                           front_remainder + i) == BCF_OK);
      assert(bcf_filter_encode_fingerprint(filter, 0u, 1u, 1u, &alias_hit));
      assert(bcf_internal_insert_decoded(filter, 0u, 1u, 1u) == BCF_OK);
      assert(bcf_filter_validate(filter));
      bcf_test_operation_events_reset();
      assert(g_backends[backend].lookup(object, alias_hit));
      bcf_test_operation_events_t events = bcf_test_operation_events_get();
      assert(events.query_back_probe_b0 == 1u);
      assert(events.query_back_probe_b1 == 1u);
      assert(events.query_back_hit_b0 == 0u);
      assert(events.query_back_hit_b1 == 1u);
      g_backends[backend].destroy(object);
    }
  }
}

/* A one-front-bucket geometry aliases the two CRUMB choices. Deleting a full
 * front must still promote the least owned backyard pair, while scanning that
 * physical backyard only once for both owners. Exercise the generic and the
 * profile-specialized delete paths at the base and first expanded level. */
static void test_fixed_aliased_promotion(void) {
  static const uint32_t levels[] = {0u, 1u};
  for (int backend = 0; backend < 3; ++backend) {
    for (size_t li = 0u; li < sizeof(levels) / sizeof(*levels); ++li) {
      void *object = create_at_level(backend, 1u, levels[li]);
      bcf_filter_t *filter = fixture_fixed_core(backend, object);
      uint32_t b0, b1, c0, c1;
      bcf_frontyard_to_backyard_hash(&filter->cfg, 0u, filter->scale, &b0,
                                     &b1, &c0, &c1);
      assert(b0 == b1 && c0 != c1);
      for (uint32_t i = 0u; i < filter->cfg.front_capacity; ++i)
        assert(bcf_internal_insert_decoded(filter, 0u, 0u, 0u) == BCF_OK);
      for (uint32_t i = 0u; i < filter->cfg.back_capacity; ++i)
        assert(bcf_internal_insert_decoded(filter, 0u, 1u, 1u) == BCF_OK);
      assert(bcf_filter_validate(filter));
      uint64_t deleted;
      assert(bcf_filter_encode_fingerprint(filter, 0u, 0u, 0u, &deleted));
      const size_t before = g_backends[backend].count(object);
      bcf_test_operation_events_reset();
      assert(g_backends[backend].delete_one(object, deleted) == BCF_OK);
      const bcf_test_operation_events_t events =
          bcf_test_operation_events_get();
      assert(events.promotion_b0 + events.promotion_b1 == 1u);
      assert(g_backends[backend].count(object) == before - 1u);
      assert(g_backends[backend].validate(object));
      assert(bcf_filter_validate_reachability(filter));
      g_backends[backend].destroy(object);
    }
  }
}

static bool backend_deep_valid(const backend_t *backend, void *filter) {
  if (!backend->validate(filter))
    return false;
  if (!backend->dynamic_x)
    return bcf_filter_validate_reachability((const bcf_filter_t *)filter);
  x_snapshot_t records = {0};
  int backend_index = (int)(backend - g_backends);
  if (!take_independent_x_snapshot(
          public_x_table(backend_index, (void *)filter), &records))
    return false;
  bool reachable = true;
  for (size_t i = 0u; i < records.count; ++i)
    if (!backend->lookup(filter, records.records[i].fingerprint)) {
      reachable = false;
      break;
    }
  destroy_x_snapshot(&records);
  return reachable;
}

static uint64_t direct_decode_test_mask(uint32_t bits) {
  return bits == 0u ? 0u : (UINT64_C(1) << bits) - UINT64_C(1);
}

static void assert_direct_decode_identity(uint64_t fingerprint, uint32_t base,
                                          uint32_t minibuckets,
                                          uint32_t base_remainder_bits,
                                          uint32_t level,
                                          uint32_t retained_length) {
  const uint32_t low_bits = base_remainder_bits - level;
  const uint64_t domain =
      (uint64_t)base * minibuckets * (UINT64_C(1) << base_remainder_bits);
  const uint64_t canonical = fingerprint % domain;
  const uint64_t extension_source = fingerprint / domain;
  const uint64_t reference_q = canonical >> low_bits;
  const uint64_t reference_front = reference_q / minibuckets;
  const uint64_t reference_mini = reference_q % minibuckets;
  const uint64_t reference_remainder =
      canonical & direct_decode_test_mask(low_bits);

  const uint64_t q = fingerprint >> low_bits;
  const uint64_t a = q / minibuckets;
  const uint64_t direct_mini = q % minibuckets;
  const uint64_t front_low = a & direct_decode_test_mask(level);
  const uint64_t high = a >> level;
  const uint64_t direct_extension_source = high / base;
  const uint64_t front_high = high % base;
  const uint64_t direct_front = (front_high << level) | front_low;
  const uint64_t direct_remainder =
      fingerprint & direct_decode_test_mask(low_bits);

  assert(direct_front == reference_front);
  assert(direct_mini == reference_mini);
  assert(direct_remainder == reference_remainder);
  assert((direct_extension_source & direct_decode_test_mask(retained_length)) ==
         (extension_source & direct_decode_test_mask(retained_length)));
  assert(direct_front < (uint64_t)base * (UINT64_C(1) << level));
}

static void test_direct_decode_toy_domain(void) {
  static const uint32_t minibuckets[] = {3u, 5u, 36u, 52u, 53u};
  for (uint32_t base = 1u; base <= 9u; ++base)
    for (size_t mi = 0u; mi < sizeof(minibuckets) / sizeof(*minibuckets); ++mi)
      for (uint32_t remainder_bits = 2u; remainder_bits <= 6u;
           ++remainder_bits)
        for (uint32_t level = 0u; level < remainder_bits; ++level)
          for (uint32_t length = 0u; length <= level; ++length)
            for (uint64_t fingerprint = 0u; fingerprint < UINT64_C(1) << 12u;
                 ++fingerprint)
              assert_direct_decode_identity(fingerprint, base,
                                            minibuckets[mi], remainder_bits,
                                            level, length);
}

static void direct_decode_add_boundaries(uint64_t values[24], size_t *count,
                                         uint64_t domain,
                                         uint32_t low_bits,
                                         uint32_t minibuckets,
                                         uint32_t base) {
  values[(*count)++] = 0u;
  values[(*count)++] = 1u;
  values[(*count)++] = UINT64_MAX;
  const uint64_t boundaries[] = {
      domain, domain <= UINT64_MAX / 2u ? domain * 2u : domain,
      UINT64_C(1) << low_bits,
      (uint64_t)minibuckets * (UINT64_C(1) << low_bits),
      (uint64_t)base * minibuckets * (UINT64_C(1) << low_bits)};
  for (size_t i = 0u; i < sizeof(boundaries) / sizeof(*boundaries); ++i) {
    uint64_t boundary = boundaries[i];
    if (boundary != 0u)
      values[(*count)++] = boundary - 1u;
    values[(*count)++] = boundary;
    if (boundary != UINT64_MAX)
      values[(*count)++] = boundary + 1u;
  }
  uint64_t last = (UINT64_MAX / domain) * domain;
  if (last != 0u)
    values[(*count)++] = last - 1u;
  values[(*count)++] = last;
  if (last != UINT64_MAX)
    values[(*count)++] = last + 1u;
}

#ifdef BCF_TEST_FIXED_SAME_WORD_RUN
static __attribute__((target("bmi2"))) void
test_fixed_same_word_coordinates(void) {
  uint64_t random = UINT64_C(0x34453b52);
  size_t checked = 0u;
  for (unsigned minis = 52u; minis <= 53u; ++minis)
    for (unsigned count = 0u; count <= 51u; ++count)
      for (unsigned shape = 0u; shape < 128u; ++shape) {
        unsigned counts[53] = {0u};
        for (unsigned i = 0u; i < count; ++i) {
          random ^= random << 13u;
          random ^= random >> 7u;
          random ^= random << 17u;
          ++counts[shape < minis ? shape : random % minis];
        }
        /* Build unary words directly from the mathematical run counts. */
        uint64_t words[2] = {0u, 0u};
        unsigned bit = 0u;
        for (unsigned m = 0u; m < minis; ++m) {
          for (unsigned i = 0u; i < counts[m]; ++i, ++bit)
            words[bit / 64u] |= UINT64_C(1) << (bit % 64u);
          ++bit;
        }
        unsigned low_zeros = 0u;
        for (unsigned i = 0u; i < 64u; ++i)
          low_zeros += ((words[0] >> i) & 1u) == 0u;
        unsigned start = 0u;
        for (unsigned m = 0u; m < minis; ++m) {
          const unsigned end = start + counts[m];
          if (m != 0u && m != low_zeros) {
            const bcf_fixed_run_mask_t run = bcf_fixed_same_word_run(
                ~words[0], ~words[1] & ((UINT64_C(1) << (minis+51u-64u))-1u),
                low_zeros, m);
            assert(run.upper == (UINT64_C(1) << end));
            assert(run.mask == (UINT64_C(1) << end) - (UINT64_C(1) << start));
            ++checked;
          }
          start = end;
        }
      }
  printf("[fixed selector] PASS: %zu independent payload-coordinate cases\n", checked);
}

static __attribute__((target("bmi2"))) void
test_fixed_word_coordinates(void) {
  uint64_t random = UINT64_C(0x41236);
  size_t checked = 0u;
  for (unsigned count = 0u; count <= 28u; ++count)
    for (unsigned shape = 0u; shape < 128u; ++shape) {
      unsigned counts[36] = {0u};
      for (unsigned i = 0u; i < count; ++i) {
        random ^= random << 13u;
        random ^= random >> 7u;
        random ^= random << 17u;
        ++counts[shape < 36u ? shape : random % 36u];
      }
      uint64_t metadata = 0u;
      unsigned bit = 0u;
      for (unsigned m = 0u; m < 36u; ++m) {
        for (unsigned i = 0u; i < counts[m]; ++i)
          metadata |= UINT64_C(1) << bit++;
        ++bit;
      }
      unsigned start = 0u;
      for (unsigned m = 0u; m < 36u; ++m) {
        const unsigned end = start + counts[m];
        uint64_t expected = 0u;
        /* Independent lane enumeration, not either endpoint formula. */
        for (unsigned i = start; i < end; ++i)
          expected |= UINT64_C(1) << (4u + i);
        const bcf36_physical_front_run_t run =
            bcf36_front_physical_run(metadata, m);
        assert(run.range == expected);
        assert(run.ending == (UINT64_C(1) << (m + end)));
        assert(((run.ending >> m) < (UINT64_C(1) << 28u)) == (end < 28u));
        start = end;
        ++checked;
      }
    }
  printf("[fixed selector] PASS: %zu independent physical-word cases\n", checked);
}
#endif

static void test_fixed_front_reducer_boundaries(void) {
  const bcf_config_t *profiles[] = {&bcf53_config, &bcf36_config, &bcf52t_config};
  const uint32_t divisors[] = {1u, 2u, 3u, 7u, 8u, 9u, 65u, 127u, 128u,
      129u, 4093u, 8191u, 8192u, 8193u, 18276u, 33289u,
      65535u, 65536u, 65537u, (1u << 20u) - 1u, 1u << 20u,
      (1u << 20u) + 1u, (1u << 29u) - 1u, 1u << 29u,
      (1u << 29u) + 1u, (1u << 30u) - 1u, 1u << 30u};
  uint64_t state = UINT64_C(0x6a09e667f3bcc909);
  size_t checked = 0u;
  for (size_t p = 0u; p < sizeof(profiles) / sizeof(*profiles); ++p) {
    const bcf_config_t *cfg = profiles[p];
    const uint64_t maximum = (UINT64_MAX >> cfg->rem_bits) / cfg->minibuckets;
    for (size_t i = 0u; i < sizeof(divisors) / sizeof(*divisors); ++i) {
      bcf_filter_t filter;
      /* Plan even the largest geometry without allocating its buckets. */
      assert(bcf_internal_configured_plan(cfg, divisors[i], &filter) == BCF_OK);
      const uint64_t d = divisors[i];
      const uint64_t quotients[] = {0u, 1u, 2u, 63u, 65535u,
          maximum / d / 2u, maximum / d};
      uint64_t boundary[24] = {0u, maximum, maximum - 1u};
      size_t boundaries = 3u;
      for (size_t q = 0u; q < sizeof(quotients) / sizeof(*quotients); ++q) {
        if (quotients[q] > maximum / d)
          continue;
        const uint64_t value = quotients[q] * d;
        if (value != 0u)
          boundary[boundaries++] = value - 1u;
        boundary[boundaries++] = value;
        if (value != maximum)
          boundary[boundaries++] = value + 1u;
      }
      assert(boundaries <= sizeof(boundary) / sizeof(*boundary));
      for (size_t j = 0u; j < boundaries + 10000u; ++j) {
        state ^= state << 13u;
        state ^= state >> 7u;
        state ^= state << 17u;
        const uint64_t value = j < boundaries ? boundary[j]
            : state % (maximum + 1u);
        const uint64_t observed = (d & (d - 1u)) == 0u
            ? value & (d - 1u)
            : bcf_fixed_reduce_front_nonpower2(&filter, value);
        assert(observed == value % d);
        /* Independently check the pre-M ordinal consumer, including the
         * maximum uint64 hash. It must agree with two ordinary divisions,
         * not merely with another reciprocal-based production decoder. */
        const uint64_t ordinal = j == 0u ? UINT64_MAX >> cfg->rem_bits
            : j < boundaries ? value * cfg->minibuckets
            : state >> cfg->rem_bits;
        const uint64_t quotient = ordinal / cfg->minibuckets;
        assert(bcf_fixed_reduce_ordinal(&filter, ordinal, quotient) ==
               quotient % d);
        ++checked;
      }
    }
  }
  printf("[fixed decoder] PASS: %zu independent reducer boundary/random cases\n",
         checked);
}

static void test_fixed_52t_lookup_base_quotient(void) {
  static const uint32_t bases[] = {1u, 3u, 65u, 4093u, 8192u, 8193u};
  uint64_t state = UINT64_C(0x879761359ab);
  for (size_t i = 0u; i < sizeof(bases) / sizeof(*bases); ++i) {
    bcf_filter_t core;
    assert(bcf_internal_configured_plan(&bcf52t_config, bases[i], &core) == BCF_OK);
    const uint64_t domain = (uint64_t)bases[i] * BCF52T_M << BCF52T_REM_BITS;
    for (uint32_t sample = 0u; sample < 2000u; ++sample) {
      state ^= state << 13u; state ^= state >> 7u; state ^= state << 17u;
      const uint64_t maximum = UINT64_MAX >> BCF52T_REM_BITS;
      const uint64_t q = (maximum / BCF52T_M - 1u) * BCF52T_M +
          sample % BCF52T_M;
      const uint64_t key = sample == 0u ? UINT64_MAX : sample == 1u ? 0u
          : sample == 2u ? domain - 1u : sample == 3u ? domain
          : sample == 4u ? domain + 1u : sample < 5u + 3u * BCF52T_M
          ? (q << BCF52T_REM_BITS) | (sample % 3u == 0u ? 255u : sample % 3u)
          : state;
      uint32_t got[3];
      assert(bcf_test_fixed_lookup_base_52t(&core, key, got));
      const uint64_t canonical = key % domain;
      const uint64_t ordinal = canonical >> BCF52T_REM_BITS;
      assert(got[0] == ordinal / BCF52T_M);
      assert(got[1] == ordinal % BCF52T_M);
      assert(got[2] == (canonical & UINT64_C(255)));
    }
  }
}

static void test_direct_fixed_decode_differential(void) {
  typedef struct {
    bcf_profile_id_t profile;
    uint32_t minibuckets;
    uint32_t remainder_bits;
    uint32_t maximum_level;
  } decode_case_t;
  static const decode_case_t cases[] = {
      {BCF_PROFILE_53, BCF53_M, BCF53_REM_BITS, 7u},
      {BCF_PROFILE_36, BCF36_M, BCF36_REM_BITS, 15u},
      {BCF_PROFILE_52T, BCF52T_M, BCF52T_REM_BITS, 7u},
  };
  static const uint32_t bases[] = {1u, 3u, 7u, 8u, 9u, 65u,
                                   127u, 128u, 129u, 1000u, 4093u,
                                   8191u, 8192u, 8193u, 18276u, 33289u,
                                   65535u, 65536u, 65537u,
                                   (1u << 29u) - 1u, 1u << 29u};
  uint64_t random = UINT64_C(0x243f6a8885a308d3);
  for (size_t ci = 0u; ci < sizeof(cases) / sizeof(*cases); ++ci) {
    const decode_case_t *test = &cases[ci];
    for (size_t bi = 0u; bi < sizeof(bases) / sizeof(*bases); ++bi) {
      const uint32_t base = bases[bi];
      for (uint32_t level = 1u; level <= test->maximum_level; ++level) {
        if (base > BCF_MAX_FRONT_BUCKETS >> level)
          continue;
        bcf_filter_t filter = {0};
        filter.cfg.minibuckets = test->minibuckets;
        filter.cfg.rem_bits = (uint8_t)(test->remainder_bits - level);
        filter.base_num_front_buckets = base;
        const bcf_config_t base_cfg = {.minibuckets = test->minibuckets,
                                       .rem_bits = (uint8_t)test->remainder_bits};
        uint8_t reciprocal_shift;
        filter.base_front_reciprocal = bcf_fixed_front_reciprocal_plan(
            &base_cfg, base, &reciprocal_shift);
#if defined(__x86_64__)
        filter.base_front_reciprocal_shift = reciprocal_shift;
#endif
        filter.base_rem_bits = (uint8_t)test->remainder_bits;
        filter.expansion_level = (uint8_t)level;
        filter.num_front_buckets = (uint64_t)base << level;
        uint64_t domain = (uint64_t)base * test->minibuckets *
                          (UINT64_C(1) << test->remainder_bits);
        uint64_t boundary[24];
        size_t boundary_count = 0u;
        direct_decode_add_boundaries(boundary, &boundary_count, domain,
                                     test->remainder_bits - level,
                                     test->minibuckets, base);
        for (size_t i = 0u; i < boundary_count + 256u; ++i) {
          uint64_t fingerprint;
          if (i < boundary_count) {
            fingerprint = boundary[i];
          } else {
            random ^= random << 13u;
            random ^= random >> 7u;
            random ^= random << 17u;
            fingerprint = random;
          }
          uint32_t reference[3], direct[3];
          assert(bcf_test_fixed_decode_pair(test->profile, &filter,
                                            fingerprint, reference, direct));
          assert(memcmp(reference, direct, sizeof(reference)) == 0);
          /* Both production routes share the reducer: compare them to an
           * independent modulo-based canonical tuple, not just each other. */
          const uint64_t canonical =
              (((fingerprint >> test->remainder_bits) %
                ((uint64_t)base * test->minibuckets)) << test->remainder_bits) |
              (fingerprint & direct_decode_test_mask(test->remainder_bits));
          const uint32_t low_bits = test->remainder_bits - level;
          const uint64_t ordinal = canonical >> low_bits;
          const uint32_t expected[] = {
              (uint32_t)(ordinal / test->minibuckets),
              (uint32_t)(ordinal % test->minibuckets),
              (uint32_t)(canonical & direct_decode_test_mask(low_bits))};
          assert(memcmp(reference, expected, sizeof(expected)) == 0);
        }
      }
    }
  }
}

static void test_direct_x_decode_differential(void) {
  static const bcf_x_profile_t profiles[] = {BCF_X_PROFILE_53, BCF_X_PROFILE_36,
                                             BCF_X_PROFILE_52T};
  static const uint32_t bases[] = {1u, 7u, 8u, 9u, 65u, 128u, 129u, 4093u};
  uint64_t random = UINT64_C(0x13198a2e03707344);
  for (size_t pi = 0u; pi < sizeof(profiles) / sizeof(*profiles); ++pi) {
    bcf_x_geometry_t geometry;
    assert(bcf_x_geometry(profiles[pi], &geometry));
    for (size_t bi = 0u; bi < sizeof(bases) / sizeof(*bases); ++bi)
      for (uint32_t level = 0u; level <= geometry.maximum_x; ++level) {
        bcf_x_table_t *table =
            bcf_x_table_create(profiles[pi], bases[bi], level);
        assert(table != NULL);
        uint64_t domain = (uint64_t)bases[bi] * geometry.minibuckets *
                          (UINT64_C(1) << geometry.base_remainder_bits);
        uint64_t boundary[24];
        size_t boundary_count = 0u;
        direct_decode_add_boundaries(boundary, &boundary_count, domain,
                                     geometry.base_remainder_bits - level,
                                     geometry.minibuckets, bases[bi]);
        for (uint32_t length = 0u; length <= level; ++length)
          for (size_t i = 0u; i < boundary_count + 256u; ++i) {
            uint64_t fingerprint;
            if (i < boundary_count) {
              fingerprint = boundary[i];
            } else {
              random ^= random << 13u;
              random ^= random >> 7u;
              random ^= random << 17u;
              fingerprint = random;
            }
            bcf_x_decoded_t reference, direct;
            assert(bcf_x_decode(&geometry, bases[bi], level, length,
                                fingerprint, &reference));
            assert(bcf_x_test_decode_direct(table, fingerprint, length,
                                            &direct));
            assert(reference.front_bucket == direct.front_bucket);
            assert(reference.minibucket == direct.minibucket);
            assert(reference.low_remainder == direct.low_remainder);
            assert(reference.extension == direct.extension);
            assert(reference.length == direct.length);
          }
        bcf_x_table_destroy(table);
      }
  }
}

static void test_direct_decode_equivalence(void) {
#ifdef BCF_TEST_FIXED_SAME_WORD_RUN
  if (__builtin_cpu_supports("bmi2")) {
    test_fixed_same_word_coordinates();
    test_fixed_word_coordinates();
  }
#endif
  test_fixed_front_reducer_boundaries();
  test_direct_decode_toy_domain();
  test_fixed_52t_lookup_base_quotient();
  test_direct_fixed_decode_differential();
  test_direct_x_decode_differential();
}

static void test_variable_x_foundation(void) {
  static const bcf_x_profile_t profiles[] = {BCF_X_PROFILE_53, BCF_X_PROFILE_36,
                                             BCF_X_PROFILE_52T};
  static const uint32_t expected_capacity[3][4][2] = {
      {{51u, 35u}, {45u, 32u}, {41u, 30u}, {41u, 30u}},
      {{28u, 22u}, {26u, 21u}, {25u, 20u}, {25u, 20u}},
      {{51u, 35u}, {45u, 32u}, {41u, 30u}, {41u, 30u}},
  };
  static const uint32_t fronts[] = {1u, 7u, 8u, 9u};
  for (size_t p = 0; p < sizeof(profiles) / sizeof(*profiles); p++) {
    static const uint32_t invalid_levels[] = {4u, 63u, 64u, 65u, UINT32_MAX};
    for (size_t i = 0u; i < sizeof(invalid_levels) / sizeof(*invalid_levels); ++i)
      assert(bcf_x_table_create(profiles[p], 1u, invalid_levels[i]) == NULL);
    bcf_x_geometry_t geometry;
    assert(bcf_x_geometry(profiles[p], &geometry));
    /* Rejected raw mutation arguments must not reach the geometry decoder,
     * nor modify either bucket bytes or the caller's removed-record output. */
    for (unsigned rebuild = 0u; rebuild < 2u; ++rebuild) {
      bcf_x_test_force_rebuild_mutation(rebuild != 0u);
      for (unsigned backyard = 0u; backyard < 2u; ++backyard) {
        for (unsigned missing = 1u; missing < 8u; ++missing) {
          uint8_t bucket[64] = {0}, before[64];
          bcf_x_record_t record = {.low_remainder = 7u};
          assert(bcf_vx_bucket_insert(bucket, &geometry, backyard != 0u,
                                      0u, &record).inserted);
          memcpy(before, bucket, sizeof(before));
          uint8_t *bucket_arg = (missing & 1u) ? NULL : bucket;
          const bcf_x_geometry_t *geometry_arg =
              (missing & 2u) ? NULL : &geometry;
          const bcf_x_record_t *record_arg = (missing & 4u) ? NULL : &record;
          bcf_x_insert_result_t inserted = bcf_vx_bucket_insert(
              bucket_arg, geometry_arg, backyard != 0u, 0u, record_arg);
          assert(!inserted.inserted && !inserted.evicted);
          bcf_x_record_t removed;
          memset(&removed, 0xa5, sizeof(removed));
          unsigned char removed_before[sizeof(removed)];
          memcpy(removed_before, &removed, sizeof(removed));
          assert(!bcf_vx_bucket_delete(bucket_arg, geometry_arg,
                                       backyard != 0u, 0u, record_arg,
                                       &removed));
          assert(memcmp(bucket, before, sizeof(bucket)) == 0);
          /* Same object's byte snapshot: detects any write, not semantic
           * equality between separately constructed padded structs. */
          assert(memcmp(&removed, removed_before, sizeof(removed)) == 0);
        }
      }
    }
    bcf_x_test_force_rebuild_mutation(false);
    uint32_t usable = geometry.concurrent ? 511u : 512u;
    assert(geometry.minibuckets +
               geometry.front_capacity *
                   (1u + geometry.length_bits + geometry.base_remainder_bits) <=
           usable);
    assert(geometry.minibuckets +
               geometry.back_capacity * (1u + geometry.length_bits +
                                         geometry.base_remainder_bits + 4u) <=
           usable);
    for (size_t n = 0; n < sizeof(fronts) / sizeof(*fronts); n++) {
      for (uint32_t level = 0; level < 3u; level++) {
        for (uint32_t length = 0; length <= level; length++) {
          for (uint64_t i = 0; i < 512u; i++) {
            uint64_t key = UINT64_C(0x9e3779b97f4a7c15) * (i + 1u) ^
                           ((uint64_t)level << 61u) ^ ((uint64_t)length << 57u);
            bcf_x_decoded_t current, migrated, direct;
            assert(bcf_x_decode(&geometry, fronts[n], level, length, key,
                                &current));
            uint64_t canonical;
            bcf_x_decoded_t roundtrip;
            assert(bcf_x_encode(&geometry, fronts[n], level, &current,
                                &canonical));
            assert(bcf_x_decode(&geometry, fronts[n], level, length, canonical,
                                &roundtrip));
            assert(memcmp(&current, &roundtrip, sizeof(current)) == 0);
            assert(
                bcf_x_migrate_one_level(&geometry, level, &current, &migrated));
            assert(bcf_x_decode(&geometry, fronts[n], level + 1u, length, key,
                                &direct));
            assert(memcmp(&migrated, &direct, sizeof(direct)) == 0);
            assert(bcf_x_encode(&geometry, fronts[n], level + 1u, &migrated,
                                &canonical));
            assert(bcf_x_decode(&geometry, fronts[n], level + 1u, length,
                                canonical, &roundtrip));
            assert(memcmp(&migrated, &roundtrip, sizeof(migrated)) == 0);
          }
        }
      }
    }
    bcf_x_geometry_t invalid = geometry;
    bcf_x_decoded_t decoded;
    invalid.minibuckets = 0u;
    assert(!bcf_x_decode(&invalid, 8u, 0u, 0u, UINT64_C(1), &decoded));
    static const uint32_t invalid_widths[] = {0u, 33u, 63u, 64u, 65u, UINT32_MAX};
    for (size_t i = 0u; i < sizeof(invalid_widths) / sizeof(*invalid_widths); ++i) {
      invalid = geometry;
      invalid.base_remainder_bits = invalid_widths[i];
      bcf_x_decoded_t record = {.low_remainder = 1u};
      uint64_t fingerprint = UINT64_MAX;
      assert(!bcf_x_decode(&invalid, 1u, 0u, 0u, 1u, &decoded));
      assert(!bcf_x_encode(&invalid, 1u, 0u, &record, &fingerprint));
      assert(!bcf_x_migrate_one_level(&invalid, 0u, &record, &decoded));
      assert(fingerprint == UINT64_MAX);
    }
    /* The uint32_t boundary itself remains supported by the tuple helpers. */
    invalid = geometry;
    invalid.base_remainder_bits = 32u;
    bcf_x_decoded_t wide = {.low_remainder = UINT32_MAX}, moved, roundtrip;
    uint64_t wide_key, moved_key;
    assert(bcf_x_encode(&invalid, 1u, 0u, &wide, &wide_key));
    assert(bcf_x_decode(&invalid, 1u, 0u, 0u, wide_key, &roundtrip));
    assert(roundtrip.low_remainder == UINT32_MAX);
    assert(bcf_x_migrate_one_level(&invalid, 0u, &wide, &moved));
    assert(bcf_x_encode(&invalid, 1u, 1u, &moved, &moved_key));
    assert(moved_key == wide_key);
    for (uint32_t level = 0u; level <= geometry.maximum_x; ++level) {
      bcf_x_table_t *table = bcf_x_table_create(profiles[p], 1u, level);
      bcf_x_test_layout_t layout;
      assert(table != NULL && bcf_x_test_layout(table, &layout));
      assert(layout.front_capacity == expected_capacity[p][level][0]);
      assert(layout.back_capacity == expected_capacity[p][level][1]);
      bcf_crumb_geometry_t crumb_geometry;
      assert(bcf_crumb_geometry_for_front_count(8u, layout.front_count,
                                                 &crumb_geometry));
      assert(bcf_x_table_max_x_slot_capacity(table) ==
             (size_t)layout.front_count * layout.front_capacity +
                 crumb_geometry.addressable_back_buckets *
                     layout.back_capacity);
      bcf_x_table_destroy(table);
    }
  }
  for (uint32_t length = 0; length <= 3u; length++)
    for (uint32_t stored = 0; stored < 8u; stored++)
      for (uint32_t query = 0; query < 8u; query++) {
        uint32_t mask = length == 0u ? 0u : (1u << length) - 1u;
        mutation_property_require(
            "x_extension_matching",
            bcf_x_extension_matches(stored, length, query) ==
                (((stored ^ query) & mask) == 0u));
      }
}

static bool x_record_equal(const bcf_x_record_t *a, const bcf_x_record_t *b) {
  return a->minibucket == b->minibucket &&
         a->low_remainder == b->low_remainder && a->extension == b->extension &&
         a->length == b->length && a->crumb == b->crumb;
}

/* bcf_x_insert_result_t has padding after its bool members. Compare its
 * logical result, not indeterminate padding bytes. */
static bool x_insert_result_equal(const bcf_x_insert_result_t *a,
                                  const bcf_x_insert_result_t *b) {
  return a->inserted == b->inserted && a->evicted == b->evicted &&
         a->previous_count == b->previous_count &&
         x_record_equal(&a->record, &b->record);
}

/* Independent, deliberately bit-at-a-time specification for the two-word
 * unary metadata extent parser.  The production parser uses word popcounts
 * and rank-select; this reference shares neither mechanism. */
static bool x_metadata_extent_reference(const uint8_t bucket[64],
                                        uint32_t minibuckets,
                                        uint32_t *lengths,
                                        uint32_t *count) {
  *lengths = 0u;
  *count = 0u;
  uint32_t zeros = 0u;
  for (uint32_t bit = 0u; bit < 128u; ++bit) {
    if (((bucket[bit >> 3u] >> (bit & 7u)) & 1u) != 0u)
      continue;
    if (++zeros != minibuckets)
      continue;
    *lengths = bit + 1u;
    *count = *lengths - minibuckets;
    if (*count <= 64u)
      return true;
    *lengths = 0u;
    *count = 0u;
    return false;
  }
  return false;
}

static void test_variable_x_metadata_extent_differential(void) {
  static const bcf_x_profile_t profiles[] = {BCF_X_PROFILE_53,
                                             BCF_X_PROFILE_36,
                                             BCF_X_PROFILE_52T};
  for (size_t p = 0u; p < sizeof(profiles) / sizeof(*profiles); ++p) {
    bcf_x_geometry_t geometry;
    assert(bcf_x_geometry(profiles[p], &geometry));
    uint64_t state = UINT64_C(0x6a09e667f3bcc909) + p;
    for (uint32_t sample = 0u; sample < 4096u; ++sample) {
      uint8_t bucket[64];
      for (uint32_t byte = 0u; byte < 16u; ++byte) {
        state += UINT64_C(0x9e3779b97f4a7c15);
        uint64_t mixed = state;
        mixed = (mixed ^ (mixed >> 30u)) * UINT64_C(0xbf58476d1ce4e5b9);
        mixed = (mixed ^ (mixed >> 27u)) * UINT64_C(0x94d049bb133111eb);
        bucket[byte] = (uint8_t)(mixed ^ (mixed >> 31u));
      }
      memset(bucket + 16u, 0xa5, 48u);
      uint8_t before[64];
      memcpy(before, bucket, sizeof(before));
      uint32_t expected_lengths = 0u, expected_count = 0u;
      uint32_t actual_lengths = 0u, actual_count = 0u;
      bool expected = x_metadata_extent_reference(
          bucket, geometry.minibuckets, &expected_lengths, &expected_count);
      bool actual = bcf_x_test_metadata_extent(
          bucket, geometry.minibuckets, &actual_lengths, &actual_count);
      assert(actual == expected);
      assert(actual_lengths == expected_lengths);
      assert(actual_count == expected_count);
      assert(memcmp(bucket, before, sizeof(bucket)) == 0);
    }

    uint8_t no_delimiter[64];
    memset(no_delimiter, 0xff, sizeof(no_delimiter));
    uint32_t lengths = UINT32_MAX, count = UINT32_MAX;
    assert(!bcf_x_test_metadata_extent(no_delimiter, geometry.minibuckets,
                                       &lengths, &count));
    assert(lengths == 0u && count == 0u);
  }
}

static uint32_t fill_variable_width_bucket(bcf_x_profile_t profile,
                                           bool backyard, uint32_t length) {
  bcf_x_geometry_t geometry;
  uint8_t bucket[64] = {0};
  assert(bcf_x_geometry(profile, &geometry));
  if (geometry.concurrent)
    bucket[63] = UINT8_C(0x80);
  for (uint32_t i = 0u; i < 64u; i++) {
    bcf_x_record_t record = {
        .minibucket = i / 32u,
        .low_remainder = i % 32u,
        .extension = i & ((1u << length) - 1u),
        .length = length,
        .crumb = backyard ? i & 15u : 0u,
    };
    bcf_x_insert_result_t result =
        bcf_vx_bucket_insert(bucket, &geometry, backyard, 3u, &record);
    assert(result.inserted);
    if (result.evicted) {
      assert(x_record_equal(&result.record, &record));
      bcf_x_record_t decoded[64];
      uint32_t count;
      assert(bcf_vx_bucket_enumerate(bucket, &geometry, backyard, 3u, decoded,
                                     64u, &count));
      if (geometry.concurrent)
        assert((bucket[63] & UINT8_C(0x80)) != 0u);
      return count;
    }
  }
  assert(false);
  return 0u;
}

static void test_variable_width_x_buckets(void) {
  static const bcf_x_profile_t profiles[] = {BCF_X_PROFILE_53, BCF_X_PROFILE_36,
                                             BCF_X_PROFILE_52T};
  for (size_t p = 0u; p < sizeof(profiles) / sizeof(*profiles); p++) {
    for (unsigned backyard = 0u; backyard <= 1u; backyard++) {
      uint32_t x0 = fill_variable_width_bucket(profiles[p], backyard != 0u, 0u);
      uint32_t x1 = fill_variable_width_bucket(profiles[p], backyard != 0u, 1u);
      uint32_t x2 = fill_variable_width_bucket(profiles[p], backyard != 0u, 2u);
      uint32_t x3 = fill_variable_width_bucket(profiles[p], backyard != 0u, 3u);
      assert(x0 >= x1 && x1 >= x2 && x2 >= x3 && x0 > x3);

      bcf_x_geometry_t geometry;
      uint8_t bucket[64] = {0};
      assert(bcf_x_geometry(profiles[p], &geometry));
      /* Profile capacity guarantees room for maximum-width X3 records.
       * The greater X0 count proves it is not an admission limit. */
      assert(x3 == (backyard ? geometry.back_capacity : geometry.front_capacity));
      assert(x0 > (backyard ? geometry.back_capacity : geometry.front_capacity));
      if (geometry.concurrent)
        bucket[63] = UINT8_C(0x80);
      const uint32_t query_extension = 5u;
      for (uint32_t length = 0u; length <= 3u; length++) {
        bcf_x_record_t record = {
            .minibucket = 7u,
            .low_remainder = 11u,
            .extension = query_extension & ((1u << length) - 1u),
            .length = length,
            .crumb = backyard ? 9u : 0u,
        };
        assert(
            bcf_vx_bucket_insert(bucket, &geometry, backyard != 0u, 3u, &record)
                .inserted);
      }
      bcf_x_record_t query = {.minibucket = 7u,
                              .low_remainder = 11u,
                              .extension = query_extension,
                              .length = 3u,
                              .crumb = backyard ? 9u : 0u};
      assert(
          bcf_vx_bucket_lookup(bucket, &geometry, backyard != 0u, 3u, &query));
      for (uint32_t expected = 3u;; expected--) {
        bcf_x_record_t removed;
        assert(bcf_vx_bucket_delete(bucket, &geometry, backyard != 0u, 3u,
                                    &query, &removed));
        assert(removed.length == expected);
        if (expected == 0u)
          break;
      }
      bcf_x_record_t decoded[64];
      uint32_t count;
      assert(bcf_vx_bucket_enumerate(bucket, &geometry, backyard != 0u, 3u,
                                     decoded, 64u, &count));
      assert(count == 0u);
      if (geometry.concurrent)
        assert((bucket[63] & UINT8_C(0x80)) != 0u);
    }
  }
}

/* Exercise the clearing primitive independently of packed record movement.
 * A heap object places byte 64 in an ASan redzone. The incremental one-bit
 * oracle preserves dirty inactive data, both boundary fragments, and bit 511
 * whenever end is 511 rather than 512. */
static void test_variable_x_private_clear_ranges(void) {
  uint8_t *image = malloc(64u);
  assert(image != NULL);
  for (uint32_t pattern = 0u; pattern < 16u; ++pattern) {
    uint8_t original[64];
    for (uint32_t byte = 0u; byte < 64u; ++byte)
      original[byte] = (uint8_t)(pattern == 0u ? 0u : pattern == 1u ? 255u
                                           : byte * 37u + pattern * 71u);
    for (uint32_t first = 0u; first <= 512u; ++first) {
      uint8_t expected[64];
      memcpy(expected, original, sizeof(expected));
      for (uint32_t end = first; end <= 512u; ++end) {
        if (end != first) {
          const uint32_t bit = end - 1u;
          expected[bit / 8u] &= (uint8_t)~(1u << (bit % 8u));
        }
        memcpy(image, original, sizeof(original));
        bcf_x_test_clear_private_bits(image, first, end);
        assert(memcmp(image, expected, sizeof(expected)) == 0);
      }
    }
  }
  free(image);
}

/* The front consumer masks each logical field, not the whole packed window.
 * Compare against bit-by-bit extraction with dirty neighbors and both TX lock
 * states. A 64-byte heap object puts the first forbidden byte in an ASan
 * redzone; no production bit reader is used by the oracle. */
static void test_variable_x_front_record_windows(void) {
  uint8_t *image = malloc(64u);
  assert(image != NULL);
  uint64_t state = UINT64_C(0x81425743838);
  for (uint32_t trial = 0u; trial < 64u; ++trial) {
    for (uint32_t byte = 0u; byte < 64u; ++byte) {
      state ^= state << 13u;
      state ^= state >> 7u;
      state ^= state << 17u;
      image[byte] = trial % 5u == 0u ? 255u : trial % 5u == 1u ? 0u
          : trial % 5u == 2u ? 0x55u : trial % 5u == 3u ? 0xaau
          : (uint8_t)state;
    }
    const uint32_t usable = trial % 2u == 0u ? 511u : 512u;
    if (usable == 511u)
      image[63] = (uint8_t)((image[63] & 127u) | (trial % 4u ? 128u : 0u));
    for (uint32_t width = 1u; width <= 20u; ++width) {
      for (uint32_t bit = 0u; bit + width <= usable; ++bit) {
        uint32_t expected = 0u, window = UINT32_MAX;
        for (uint32_t offset = 0u; offset < width; ++offset)
          expected |= ((image[(bit + offset) / 8u] >>
                         ((bit + offset) % 8u)) & 1u) << offset;
        assert(bcf_x_test_front_record_window(image, bit, width, usable,
                                               &window));
        for (uint32_t length = 0u; length <= 3u && length < width; ++length) {
          const uint32_t low = width - length;
          const uint32_t low_mask = (UINT32_C(1) << low) - 1u;
          const uint32_t extension_mask = (UINT32_C(1) << length) - 1u;
          assert((window & low_mask) == (expected & low_mask));
          assert(((window >> low) & extension_mask) ==
                 ((expected >> low) & extension_mask));
        }
      }
    }
  }
  uint32_t window = UINT32_MAX;
  assert(bcf_x_test_front_record_window(image, 512u, 0u, 512u, &window));
  assert(window == 0u);
  window = UINT32_MAX;
  assert(!bcf_x_test_front_record_window(image, 511u, 1u, 511u, &window));
  assert(!bcf_x_test_front_record_window(image, 512u, 1u, 512u, &window));
  assert(!bcf_x_test_front_record_window(image, 0u, 21u, 512u, &window));
  assert(!bcf_x_test_front_record_window(image, UINT32_MAX, 1u, 512u,
                                        &window));
  assert(!bcf_x_test_front_record_window(image, 0u, 1u, 510u, &window));
  assert(!bcf_x_test_front_record_window(NULL, 0u, 1u, 511u, &window));
  assert(!bcf_x_test_front_record_window(image, 0u, 1u, 511u, NULL));
  assert(window == UINT32_MAX);
  free(image);
}

/* Independent bit-by-bit movement from an immutable source. The heap image
 * puts byte 64 in an ASan redzone; complete-image comparisons also check
 * dirty inactive bits and TX's reserved bit 511 whenever the edit ends there. */
static void test_variable_x_delete_splice_ranges(void) {
  uint8_t *image = malloc(64u);
  assert(image != NULL);
  uint64_t state = UINT64_C(0x91387478347);
  for (uint32_t trial = 0u; trial < 100000u; ++trial) {
    uint8_t original[64], expected[64];
    for (uint32_t byte = 0u; byte < 64u; ++byte) {
      state ^= state << 13u;
      state ^= state >> 7u;
      state ^= state << 17u;
      original[byte] = trial % 5u == 0u ? 0u : trial % 5u == 1u ? 255u
          : trial % 5u == 2u ? 0x55u : trial % 5u == 3u ? 0xaau
          : (uint8_t)state;
    }
    const uint32_t usable = trial % 2u ? 511u : 512u;
    const uint32_t tag_width = trial % 3u;
    const uint32_t width = trial % 20u + 1u;
    const uint32_t used = trial % 9u == 0u ? usable
        : (uint32_t)(state % (usable - tag_width - width - 1u)) +
            tag_width + width + 2u;
    state ^= state << 13u;
    const uint32_t payload =
        (uint32_t)(state % (used - width - tag_width - 1u)) + tag_width + 2u;
    state ^= state >> 7u;
    const uint32_t tag = (uint32_t)(state % (payload - tag_width - 1u)) + 1u;
    state ^= state << 17u;
    const uint32_t one = (uint32_t)(state % tag);
    memcpy(expected, original, sizeof(expected));
    uint32_t destination = 0u;
    for (uint32_t bit = 0u; bit < used; ++bit) {
      if (bit == one || (bit >= tag && bit < tag + tag_width) ||
          (bit >= payload && bit < payload + width))
        continue;
      const uint8_t mask = (uint8_t)(1u << (destination % 8u));
      const uint32_t value = (original[bit / 8u] >> (bit % 8u)) & 1u;
      expected[destination / 8u] = (uint8_t)(
          (expected[destination / 8u] & (uint8_t)~mask) |
          (value << (destination % 8u)));
      ++destination;
    }
    assert(destination == used - 1u - tag_width - width);
    for (uint32_t bit = destination; bit < usable; ++bit)
      expected[bit / 8u] &= (uint8_t)~(1u << (bit % 8u));
    memcpy(image, original, sizeof(original));
    assert(bcf_x_test_delete_splice_private(image, one, tag, tag_width,
                                           payload, width, used, usable));
    assert(memcmp(image, expected, sizeof(expected)) == 0);
  }
  free(image);
}

static void test_variable_x_private_move_ranges(void) {
  static const uint32_t spans[] = {0u, 1u, 7u, 8u, 19u, 20u, 21u, 31u, 32u,
                                  33u, 63u, 64u, 65u, 127u, 128u, 255u, 511u};
  uint8_t *image = malloc(64u);
  assert(image != NULL);
  uint64_t state = UINT64_C(0x57abcd1299754);
  for (uint32_t direction = 0u; direction < 2u; ++direction) {
    for (uint32_t pattern = 0u; pattern < 5u; ++pattern) {
      for (uint32_t distance = 0u; distance <= 20u; ++distance) {
        for (uint32_t first = 0u; first <= 512u; ++first) {
          if (direction == 0u && first < distance)
            continue;
          for (size_t s = 0u; s < sizeof(spans) / sizeof(*spans); ++s) {
            const uint32_t end = first + spans[s];
            if (end > 512u || (direction != 0u && end + distance > 512u))
              continue;
            uint8_t original[64], expected[64];
            for (uint32_t byte = 0u; byte < 64u; ++byte) {
              state ^= state << 13u;
              state ^= state >> 7u;
              state ^= state << 17u;
              original[byte] = pattern == 0u ? 0u : pattern == 1u ? 255u
                  : pattern == 2u ? 0x55u : pattern == 3u ? 0xaau
                  : (uint8_t)state;
            }
            memcpy(expected, original, sizeof(expected));
            for (uint32_t bit = first; bit < end; ++bit) {
              const uint32_t target = direction != 0u
                  ? bit + distance : bit - distance;
              const uint8_t mask = (uint8_t)(1u << (target % 8u));
              const uint32_t value =
                  (original[bit / 8u] >> (bit % 8u)) & 1u;
              expected[target / 8u] = (uint8_t)(
                  (expected[target / 8u] & (uint8_t)~mask) |
                  (value << (target % 8u)));
            }
            const uint32_t clear_begin = direction != 0u
                ? first : end - distance;
            for (uint32_t bit = clear_begin; bit < clear_begin + distance;
                 ++bit)
              expected[bit / 8u] &= (uint8_t)~(1u << (bit % 8u));
            memcpy(image, original, sizeof(original));
            bcf_x_test_shift_private_bits(image, first, end, distance,
                                         direction != 0u);
            assert(memcmp(image, expected, sizeof(expected)) == 0);
          }
        }
      }
    }
  }
  free(image);
}

static void test_variable_x_promotion_private_minimum(void);

/* The staged mutation path preserves the exact canonical image produced by
 * the older decode/edit/re-encode path.  Run both against identical compact
 * front and backyard buckets at every legal X level; this catches a bitstream
 * boundary error even when both images would happen to answer the same lookup
 * queries. */
static void test_variable_x_staged_mutation_equivalence(void) {
  test_variable_x_front_record_windows();
  test_variable_x_private_clear_ranges();
  test_variable_x_private_move_ranges();
  test_variable_x_delete_splice_ranges();
  test_variable_x_promotion_private_minimum();
  static const bcf_x_profile_t profiles[] = {BCF_X_PROFILE_53,
                                             BCF_X_PROFILE_36,
                                             BCF_X_PROFILE_52T};
  for (size_t p = 0u; p < sizeof(profiles) / sizeof(*profiles); ++p) {
    bcf_x_geometry_t geometry;
    assert(bcf_x_geometry(profiles[p], &geometry));
    for (uint32_t backyard = 0u; backyard <= 1u; ++backyard) {
      for (uint32_t level = 0u; level <= geometry.maximum_x; ++level) {
        uint8_t base[64] = {0};
        if (geometry.concurrent)
          base[63] = UINT8_C(0x80);
        const uint32_t extension_mask = level == 0u ? 0u : (1u << level) - 1u;

        /* Equal fingerprints with every legal retained length exercise both
         * mixed-width payload offsets and longest-match deletion. */
        for (uint32_t length = 0u; length <= level; ++length) {
          bcf_x_record_t record = {
              .minibucket = 3u,
              .low_remainder = 11u,
              .extension = 5u & (length == 0u ? 0u : (1u << length) - 1u),
              .length = length,
              .crumb = backyard != 0u ? 9u : 0u,
          };
          assert(bcf_vx_bucket_insert(base, &geometry, backyard != 0u, level,
                                      &record)
                     .inserted);
        }
        const bcf_x_record_t boundary[] = {
            {.minibucket = 0u,
             .low_remainder = 1u,
             .extension = 0u,
             .length = 0u,
             .crumb = backyard != 0u ? 2u : 0u},
            {.minibucket = geometry.minibuckets - 1u,
             .low_remainder = 2u,
             .extension = 3u & extension_mask,
             .length = level,
             .crumb = backyard != 0u ? 4u : 0u},
        };
        for (size_t i = 0u; i < sizeof(boundary) / sizeof(*boundary); ++i)
          assert(bcf_vx_bucket_insert(base, &geometry, backyard != 0u, level,
                                      &boundary[i])
                     .inserted);
        /* Cross the 64-bit unary-word boundary for the M=53/M=52 profiles
         * while staying below every yard's guaranteed admission capacity. */
        for (uint32_t i = 0u; i < 7u; ++i) {
          uint32_t length = i % (level + 1u);
          bcf_x_record_t record = {
              .minibucket = (7u + i * 5u) % geometry.minibuckets,
              .low_remainder = 17u + i,
              .extension = (3u + i) &
                           (length == 0u ? 0u : (1u << length) - 1u),
              .length = length,
              .crumb = backyard != 0u ? (i + 1u) & 15u : 0u,
          };
          assert(bcf_vx_bucket_insert(base, &geometry, backyard != 0u, level,
                                      &record)
                     .inserted);
        }

        uint8_t fast[64], rebuild[64];
        memcpy(fast, base, sizeof(fast));
        memcpy(rebuild, base, sizeof(rebuild));
        bcf_x_record_t inserted = {
            .minibucket = geometry.minibuckets / 2u,
            .low_remainder = 13u,
            .extension = 6u & extension_mask,
            .length = level,
            .crumb = backyard != 0u ? 6u : 0u,
        };

        bcf_x_test_events_reset();
        bcf_x_test_force_rebuild_mutation(false);
        bcf_x_insert_result_t fast_result = bcf_vx_bucket_insert(
            fast, &geometry, backyard != 0u, level, &inserted);
        bcf_x_test_events_t fast_events = bcf_x_test_events_get();
        assert(fast_result.inserted && !fast_result.evicted);
        assert(fast_events.fast_insert == 1u &&
               fast_events.rebuild_insert == 0u);

        bcf_x_test_events_reset();
        bcf_x_test_force_rebuild_mutation(true);
        bcf_x_insert_result_t rebuild_result = bcf_vx_bucket_insert(
            rebuild, &geometry, backyard != 0u, level, &inserted);
        bcf_x_test_force_rebuild_mutation(false);
        bcf_x_test_events_t rebuild_events = bcf_x_test_events_get();
        assert(x_insert_result_equal(&fast_result, &rebuild_result));
        assert(rebuild_events.fast_insert == 0u &&
               rebuild_events.rebuild_insert == 1u);
        assert(memcmp(fast, rebuild, sizeof(fast)) == 0);

        const bcf_x_record_t query = {
            .minibucket = 3u,
            .low_remainder = 11u,
            .extension = 5u & extension_mask,
            .length = level,
            .crumb = backyard != 0u ? 9u : 0u,
        };
        bcf_x_record_t fast_removed = {0}, rebuild_removed = {0};
        bcf_x_test_events_reset();
        assert(bcf_vx_bucket_delete(fast, &geometry, backyard != 0u, level,
                                    &query, &fast_removed));
        fast_events = bcf_x_test_events_get();
        assert(fast_events.fast_delete == 1u &&
               fast_events.rebuild_delete == 0u);

        bcf_x_test_events_reset();
        bcf_x_test_force_rebuild_mutation(true);
        assert(bcf_vx_bucket_delete(rebuild, &geometry, backyard != 0u, level,
                                    &query, &rebuild_removed));
        bcf_x_test_force_rebuild_mutation(false);
        rebuild_events = bcf_x_test_events_get();
        assert(x_record_equal(&fast_removed, &rebuild_removed));
        assert(rebuild_events.fast_delete == 0u &&
               rebuild_events.rebuild_delete == 1u);
        assert(memcmp(fast, rebuild, sizeof(fast)) == 0);
        if (geometry.concurrent)
          assert((fast[63] & UINT8_C(0x80)) != 0u);
      }
    }
  }
}

static void set_bucket_bits(uint8_t bucket[64], uint32_t bit, uint32_t width,
                            uint32_t value) {
  for (uint32_t i = 0u; i < width; ++i) {
    uint8_t mask = (uint8_t)(1u << ((bit + i) & 7u));
    if (((value >> i) & 1u) != 0u)
      bucket[(bit + i) >> 3u] |= mask;
    else
      bucket[(bit + i) >> 3u] &= (uint8_t)~mask;
  }
}

static void test_variable_x_packed_prefix_validation(void) {
  static const bcf_x_profile_t profiles[] = {BCF_X_PROFILE_53, BCF_X_PROFILE_36,
                                             BCF_X_PROFILE_52T};
  for (size_t p = 0u; p < sizeof(profiles) / sizeof(*profiles); ++p) {
    bcf_x_geometry_t geometry;
    assert(bcf_x_geometry(profiles[p], &geometry));
    for (uint32_t backyard = 0u; backyard <= 1u; ++backyard) {
      for (uint32_t level = 2u; level < 3u; ++level) {
        uint8_t bucket[64] = {0};
        if (geometry.concurrent)
          bucket[63] = UINT8_C(0x80);
        uint32_t extension_mask = (1u << level) - 1u;
        bcf_x_record_t prefix = {.minibucket = 0u,
                                 .low_remainder = 1u,
                                 .extension = 1u & extension_mask,
                                 .length = level,
                                 .crumb = backyard != 0u ? 3u : 0u};
        bcf_x_record_t target = {
            .minibucket = geometry.minibuckets - 1u,
            .low_remainder = 2u,
            .extension = 2u & extension_mask,
            .length = level,
            .crumb = backyard != 0u ? 5u : 0u,
        };
        assert(bcf_vx_bucket_insert(bucket, &geometry, backyard != 0u, level,
                                    &prefix)
                   .inserted);
        assert(bcf_vx_bucket_insert(bucket, &geometry, backyard != 0u, level,
                                    &target)
                   .inserted);
        assert(bcf_vx_bucket_lookup(bucket, &geometry, backyard != 0u, level,
                                    &target));
        assert(!bcf_vx_bucket_lookup(bucket, &geometry, backyard != 0u, 4u,
                                     &target));

        /* Two records make the length stream start at M + 2. Corrupt the
         * preceding level-dependent code to the first forbidden value; a
         * target lookup must validate the packed prefix before using it. */
        set_bucket_bits(bucket, geometry.minibuckets + 2u, 2u,
                        level + 1u);
        assert(!bcf_vx_bucket_lookup(bucket, &geometry, backyard != 0u, level,
                                     &target));
      }
    }
  }
}

/* Mirror the mixed-X CBMC fixture natively, including the complete bounded
 * query domain. The model is deliberately independent of the packed lookup
 * path: a record represents exactly the extensions sharing its retained
 * prefix at the same (mini-bucket, low-remainder) pair. */
typedef struct {
  bcf_x_record_t record;
  bool active;
} x_mixed_tiny_model_record_t;

enum {
  X_MIXED_TINY_OWNER_FRONT = 1u,
  X_MIXED_TINY_QUERY_MINIBUCKETS = 6u,
  X_MIXED_TINY_QUERY_LOW_REMAINDERS = 8u,
  X_MIXED_TINY_QUERY_EXTENSIONS = 8u,
  X_MIXED_TINY_RECORDS = 5u,
};

static uint64_t x_mixed_tiny_encode(const bcf_x_geometry_t *geometry,
                                    const bcf_x_record_t *record) {
  bcf_x_decoded_t decoded = {.front_bucket = X_MIXED_TINY_OWNER_FRONT,
                             .minibucket = record->minibucket,
                             .low_remainder = record->low_remainder,
                             .extension = record->extension,
                             .length = record->length};
  uint64_t fingerprint = 0u;
  assert(bcf_x_encode(geometry, 1u, 3u, &decoded, &fingerprint));
  return fingerprint;
}

static uint64_t x_tied_width_tiny_encode(const bcf_x_geometry_t *geometry,
                                         uint32_t front_bucket,
                                         const bcf_x_record_t *record) {
  bcf_x_decoded_t decoded = {.front_bucket = front_bucket,
                             .minibucket = record->minibucket,
                             .low_remainder = record->low_remainder,
                             .extension = record->extension,
                             .length = record->length};
  uint64_t fingerprint = 0u;
  assert(bcf_x_encode(geometry, 1u, 3u, &decoded, &fingerprint));
  return fingerprint;
}

typedef struct {
  uint32_t count;
  uint32_t lengths[4];
} x_tied_width_inventory_t;

static bool x_tied_width_collect(uint64_t canonical, uint32_t retained_x,
                                 void *opaque) {
  (void)canonical;
  x_tied_width_inventory_t *inventory = opaque;
  assert(retained_x < 4u);
  ++inventory->count;
  ++inventory->lengths[retained_x];
  return true;
}

/* A local placement decision must consider every width-distinct record tied
 * at the structural maximum. The backyard below has room for the tied X0
 * resident but not the tied X1 resident or the incoming X3 record. Reversing
 * the two front records therefore must not change the retained incoming tag.
 * The same fixture also exercises exact replay through this placement path. */
static void test_variable_x_tied_width_placement(void) {
  static const bcf_x_profile_t profiles[] = {BCF_X_PROFILE_53,
                                             BCF_X_PROFILE_36,
                                             BCF_X_PROFILE_52T};
  for (size_t p = 0u; p < sizeof(profiles) / sizeof(*profiles); ++p) {
    bcf_x_geometry_t geometry;
    assert(bcf_x_geometry(profiles[p], &geometry));
    const bcf_x_record_t x0 = {.minibucket = 2u,
                               .low_remainder = 2u,
                               .extension = 0u,
                               .length = 0u};
    const bcf_x_record_t x1 = {.minibucket = 2u,
                               .low_remainder = 2u,
                               .extension = 1u,
                               .length = 1u};
    const bcf_x_record_t incoming = {.minibucket = 2u,
                                     .low_remainder = 2u,
                                     .extension = 7u,
                                     .length = 3u};
    const bcf_x_record_t back_fill = {.minibucket = 3u,
                                      .low_remainder = 3u,
                                      .extension = 0u,
                                      .length = 0u,
                                      .crumb = 0u};
    const uint64_t fingerprint =
        x_tied_width_tiny_encode(&geometry, 0u, &incoming);

    for (uint32_t order = 0u; order < 2u; ++order) {
      const bcf_x_record_t front[2] = {order == 0u ? x0 : x1,
                                       order == 0u ? x1 : x0};
      uint8_t encoded_front[64];
      assert(bcf_x_test_tiny_encode_bucket(profiles[p], false, 3u, front, 2u,
                                           encoded_front));
      if (order == 1u) {
        const bcf_x_record_t reverse[2] = {x0, x1};
        uint8_t reverse_front[64];
        assert(bcf_x_test_tiny_encode_bucket(profiles[p], false, 3u, reverse,
                                             2u, reverse_front));
        assert(memcmp(encoded_front, reverse_front, sizeof(encoded_front)) !=
               0);
      }

      for (uint32_t exact = 0u; exact < 2u; ++exact) {
        bcf_x_test_tiny_table_t fixture = {
            .count = 3u,
            .front_capacity = 2u,
            .usable_bits = geometry.minibuckets +
                           2u * (geometry.base_remainder_bits + 4u),
            .level = 3u,
        };
        memcpy(fixture.front[0], encoded_front, sizeof(encoded_front));
        assert(bcf_x_test_tiny_encode_bucket(profiles[p], true, 3u,
                                             &back_fill, 1u,
                                             fixture.back[0]));
        assert(bcf_x_test_tiny_validate(profiles[p], &fixture));

        bcf_x_test_events_reset();
        const bcf_err_t status =
            exact != 0u
                ? bcf_x_test_tiny_replay(profiles[p], &fixture, fingerprint,
                                         3u)
                : bcf_x_test_tiny_insert(profiles[p], &fixture, fingerprint);
        assert(status == BCF_OK);
        if (exact == 0u)
          assert(bcf_x_test_events_get().length_selected[3u] == 1u);
        assert(fixture.count == 4u);
        assert(bcf_x_test_tiny_validate(profiles[p], &fixture));

        x_tied_width_inventory_t inventory = {0};
        assert(bcf_x_test_tiny_enumerate(profiles[p], &fixture,
                                         x_tied_width_collect,
                                         &inventory) == BCF_OK);
        assert(inventory.count == 4u);
        assert(inventory.lengths[0] == 2u);
        assert(inventory.lengths[1] == 1u);
        assert(inventory.lengths[2] == 0u);
        assert(inventory.lengths[3] == 1u);
      }
    }

    /* Front one has distinct CRUMB destinations. Back zero has room only for
     * X0, while back one is already at the chosen bit boundary. The planner
     * must find the sole feasible destination without depending on front
     * record order. */
    const bcf_x_record_t back0_fill = {.minibucket = 3u,
                                       .low_remainder = 3u,
                                       .length = 0u,
                                       .crumb = 2u};
    const bcf_x_record_t back1_fill[2] = {
        {.minibucket = 3u,
         .low_remainder = 3u,
         .length = 0u,
         .crumb = 1u},
        {.minibucket = 4u,
         .low_remainder = 4u,
         .length = 0u,
         .crumb = 1u},
    };
    const uint64_t distinct_fingerprint =
        x_tied_width_tiny_encode(&geometry, 1u, &incoming);
    for (uint32_t order = 0u; order < 2u; ++order) {
      const bcf_x_record_t front[2] = {order == 0u ? x0 : x1,
                                       order == 0u ? x1 : x0};
      bcf_x_test_tiny_table_t fixture = {
          .count = 5u,
          .front_capacity = 2u,
          .usable_bits = geometry.minibuckets +
                         2u * (geometry.base_remainder_bits + 4u),
          .level = 3u,
      };
      assert(bcf_x_test_tiny_encode_bucket(profiles[p], false, 3u, front, 2u,
                                           fixture.front[1]));
      assert(bcf_x_test_tiny_encode_bucket(profiles[p], true, 3u, &back0_fill,
                                           1u, fixture.back[0]));
      assert(bcf_x_test_tiny_encode_bucket(profiles[p], true, 3u, back1_fill,
                                           2u, fixture.back[1]));
      assert(bcf_x_test_tiny_validate(profiles[p], &fixture));
      bcf_x_test_events_reset();
      assert(bcf_x_test_tiny_insert(profiles[p], &fixture,
                                    distinct_fingerprint) == BCF_OK);
      const bcf_x_test_events_t events = bcf_x_test_events_get();
      assert(events.length_selected[3u] == 1u);
      assert(events.backyard_insert[0u] == 1u);
      assert(events.backyard_insert[1u] == 0u);
      assert(fixture.count == 6u);
      assert(bcf_x_test_tiny_validate(profiles[p], &fixture));
    }

    /* An earlier occupied run must not hide width-distinct maxima in the
     * final run. Its larger remainder is still structurally below mini two.
     * Back storage has room for X0 only. A strictly higher incoming mini
     * must not evict either resident maximum to keep its X3 tag. */
    for (uint32_t order = 0u; order < 2u; ++order) {
      for (uint32_t higher = 0u; higher < 2u; ++higher) {
        for (uint32_t exact = 0u; exact < 2u; ++exact) {
          const bcf_x_record_t prefix = {
              .minibucket = 0u,
              .low_remainder =
                  (UINT32_C(1) << (geometry.base_remainder_bits - 3u)) - 1u,
              .extension = 5u,
              .length = 3u};
          const bcf_x_record_t front[3] = {
              prefix, order == 0u ? x0 : x1, order == 0u ? x1 : x0};
          const bcf_x_record_t back[2] = {
              {.minibucket = 5u, .low_remainder = 3u, .crumb = 0u},
              {.minibucket = 5u, .low_remainder = 3u, .crumb = 0u}};
          bcf_x_record_t query = incoming;
          if (higher != 0u)
            query.minibucket = 4u;
          const uint64_t key =
              x_tied_width_tiny_encode(&geometry, 0u, &query);
          bcf_x_test_tiny_table_t fixture = {
              .count = 5u,
              .front_capacity = 3u,
              .usable_bits = geometry.minibuckets +
                             3u * geometry.base_remainder_bits + 12u,
              .level = 3u};
          assert(bcf_x_test_tiny_encode_bucket(profiles[p], false, 3u, front,
                                               3u, fixture.front[0]));
          assert(bcf_x_test_tiny_encode_bucket(profiles[p], true, 3u, back,
                                               2u, fixture.back[0]));
          assert(bcf_x_test_tiny_validate(profiles[p], &fixture));
          const bcf_x_test_tiny_table_t before = fixture;
          bcf_x_test_events_reset();
          const bcf_err_t status = exact != 0u
                                      ? bcf_x_test_tiny_replay(
                                            profiles[p], &fixture, key, 3u)
                                      : bcf_x_test_tiny_insert(
                                            profiles[p], &fixture, key);
          if (higher != 0u && exact != 0u) {
            assert(status == BCF_ERR_FULL);
            assert(fixture.count == before.count);
            assert(memcmp(fixture.front, before.front,
                          sizeof(fixture.front)) == 0);
            assert(memcmp(fixture.back, before.back,
                          sizeof(fixture.back)) == 0);
          } else {
            assert(status == BCF_OK);
            assert(fixture.count == 6u);
            const uint32_t selected = higher != 0u ? 0u : 3u;
            if (exact == 0u)
              assert(bcf_x_test_events_get().length_selected[selected] == 1u);
            x_tied_width_inventory_t inventory = {0};
            assert(bcf_x_test_tiny_enumerate(profiles[p], &fixture,
                                             x_tied_width_collect,
                                             &inventory) == BCF_OK);
            assert(inventory.count == 6u);
            assert(inventory.lengths[0u] == (higher != 0u ? 4u : 3u));
            assert(inventory.lengths[1u] == 1u);
            assert(inventory.lengths[2u] == 0u);
            assert(inventory.lengths[3u] == (higher != 0u ? 1u : 2u));
          }
          assert(bcf_x_test_tiny_validate(profiles[p], &fixture));
        }
      }
    }
  }
}

/* Tie completeness also applies to normalization. The new X3 record fits in
 * the front, but makes a tied backyard minimum eligible for promotion. Only
 * removing the X1 copy releases enough backyard space for the displaced X3;
 * choosing the X0 copy would cause an unjustified width fallback. */
static void test_variable_x_tied_width_normalization(void) {
  static const bcf_x_profile_t profiles[] = {BCF_X_PROFILE_53,
                                             BCF_X_PROFILE_36,
                                             BCF_X_PROFILE_52T};
  for (size_t p = 0u; p < sizeof(profiles) / sizeof(*profiles); ++p) {
    bcf_x_geometry_t geometry;
    assert(bcf_x_geometry(profiles[p], &geometry));
    const uint32_t front_records =
        geometry.base_remainder_bits == 8u ? 2u : 1u;
    bcf_x_record_t front[2] = {
        {.minibucket = front_records == 2u ? 1u : 2u,
         .low_remainder = front_records == 2u ? 1u : 2u,
         .length = 0u},
        {.minibucket = 2u, .low_remainder = 2u, .length = 0u},
    };
    const bcf_x_record_t x0 = {.minibucket = 2u,
                               .low_remainder = 2u,
                               .extension = 0u,
                               .length = 0u,
                               .crumb = 0u};
    const bcf_x_record_t x1 = {.minibucket = 2u,
                               .low_remainder = 2u,
                               .extension = 1u,
                               .length = 1u,
                               .crumb = 0u};
    const bcf_x_record_t incoming = {.minibucket = 3u,
                                     .low_remainder = 3u,
                                     .extension = 7u,
                                     .length = 3u};
    const uint64_t fingerprint =
        x_tied_width_tiny_encode(&geometry, 0u, &incoming);

    for (uint32_t order = 0u; order < 2u; ++order) {
      const bcf_x_record_t back[2] = {order == 0u ? x0 : x1,
                                      order == 0u ? x1 : x0};
      bcf_x_test_tiny_table_t fixture = {
          .count = front_records + 2u,
          .front_capacity = front_records,
          .usable_bits = geometry.minibuckets +
                         2u * geometry.base_remainder_bits + 11u,
          .level = 3u,
      };
      assert(bcf_x_test_tiny_encode_bucket(profiles[p], false, 3u, front,
                                           front_records, fixture.front[0]));
      assert(bcf_x_test_tiny_encode_bucket(profiles[p], true, 3u, back, 2u,
                                           fixture.back[0]));
      assert(bcf_x_test_tiny_validate(profiles[p], &fixture));

      bcf_x_test_events_reset();
      assert(bcf_x_test_tiny_insert(profiles[p], &fixture, fingerprint) ==
             BCF_OK);
      const bcf_x_test_events_t events = bcf_x_test_events_get();
      assert(events.length_selected[3u] == 1u);
      assert(events.normalization_swap[0u] +
                 events.normalization_swap[1u] ==
             1u);
      assert(fixture.count == front_records + 3u);
      assert(bcf_x_test_tiny_validate(profiles[p], &fixture));

      x_tied_width_inventory_t inventory = {0};
      assert(bcf_x_test_tiny_enumerate(profiles[p], &fixture,
                                       x_tied_width_collect,
                                       &inventory) == BCF_OK);
      assert(inventory.count == front_records + 3u);
      assert(inventory.lengths[0] == front_records + 1u);
      assert(inventory.lengths[1] == 1u);
      assert(inventory.lengths[2] == 0u);
      assert(inventory.lengths[3] == 1u);
    }
  }
}

static bool x_mixed_tiny_prefix_matches(uint32_t stored_extension,
                                        uint32_t stored_length,
                                        uint32_t query_extension) {
  const uint32_t mask =
      stored_length == 0u ? 0u : (UINT32_C(1) << stored_length) - UINT32_C(1);
  return ((stored_extension ^ query_extension) & mask) == 0u;
}

static bool x_mixed_tiny_model_lookup(
    const x_mixed_tiny_model_record_t records[X_MIXED_TINY_RECORDS],
    uint32_t minibucket, uint32_t low_remainder, uint32_t extension) {
  for (uint32_t i = 0u; i < X_MIXED_TINY_RECORDS; ++i)
    if (records[i].active && records[i].record.minibucket == minibucket &&
        records[i].record.low_remainder == low_remainder &&
        x_mixed_tiny_prefix_matches(records[i].record.extension,
                                    records[i].record.length, extension))
      return true;
  return false;
}

static size_t x_mixed_tiny_model_count(
    const x_mixed_tiny_model_record_t records[X_MIXED_TINY_RECORDS]) {
  size_t count = 0u;
  for (uint32_t i = 0u; i < X_MIXED_TINY_RECORDS; ++i)
    count += records[i].active;
  return count;
}

static void x_mixed_tiny_check(
    const bcf_x_geometry_t *geometry, bcf_x_profile_t profile,
    bcf_x_test_tiny_table_t *fixture,
    const x_mixed_tiny_model_record_t records[X_MIXED_TINY_RECORDS]) {
  for (uint32_t minibucket = 0u;
       minibucket < X_MIXED_TINY_QUERY_MINIBUCKETS; ++minibucket)
    for (uint32_t low_remainder = 0u;
         low_remainder < X_MIXED_TINY_QUERY_LOW_REMAINDERS; ++low_remainder)
      for (uint32_t extension = 0u;
           extension < X_MIXED_TINY_QUERY_EXTENSIONS; ++extension) {
        const bcf_x_record_t query = {
            .minibucket = minibucket,
            .low_remainder = low_remainder,
            .extension = extension,
            .length = 3u,
        };
        const uint64_t fingerprint = x_mixed_tiny_encode(geometry, &query);
        assert(bcf_x_test_tiny_lookup(profile, fixture, fingerprint) ==
               x_mixed_tiny_model_lookup(records, minibucket, low_remainder,
                                         extension));
      }
  assert(fixture->count == x_mixed_tiny_model_count(records));
  assert(bcf_x_test_tiny_validate(profile, fixture));
}

static void test_variable_x_mixed_tiny_refinement(void) {
  static const bcf_x_profile_t profiles[] = {BCF_X_PROFILE_53,
                                             BCF_X_PROFILE_36,
                                             BCF_X_PROFILE_52T};
  for (size_t p = 0u; p < sizeof(profiles) / sizeof(*profiles); ++p) {
    bcf_x_geometry_t geometry;
    assert(bcf_x_geometry(profiles[p], &geometry));
    x_mixed_tiny_model_record_t records[X_MIXED_TINY_RECORDS] = {
        {.record = {.minibucket = 1u,
                    .low_remainder = 1u,
                    .extension = 0u,
                    .length = 0u},
         .active = true},
        {.record = {.minibucket = 2u,
                    .low_remainder = 2u,
                    .extension = 1u,
                    .length = 1u},
         .active = true},
        {.record = {.minibucket = 3u,
                    .low_remainder = 3u,
                    .extension = 2u,
                    .length = 2u,
                    .crumb = 2u},
         .active = true},
        {.record = {.minibucket = 4u,
                    .low_remainder = 4u,
                    .extension = 5u,
                    .length = 3u,
                    .crumb = 1u},
         .active = true},
        {.record = {.minibucket = 0u,
                    .low_remainder = 0u,
                    .extension = 7u,
                    .length = 3u},
         .active = false},
    };
    bcf_x_test_tiny_table_t fixture = {0};
    fixture.front_capacity = 2u;
    fixture.usable_bits = 96u;
    fixture.level = 3u;
    /* The tiny adapter must populate the capacity used by production point
     * operations. A zero operation capacity wrongly sends an empty front to
     * the full-front planner and rejects an otherwise guaranteed-fit insert.
     * Exercise both a newly empty table and a table emptied by reset. */
    const uint64_t empty_insert =
        x_mixed_tiny_encode(&geometry, &records[4].record);
    for (unsigned round = 0u; round < 2u; ++round) {
      assert(bcf_x_test_tiny_insert(profiles[p], &fixture, empty_insert) ==
             BCF_OK);
      assert(fixture.count == 1u);
      assert(bcf_x_test_tiny_lookup(profiles[p], &fixture, empty_insert));
      assert(bcf_x_test_tiny_validate(profiles[p], &fixture));
      assert(bcf_x_test_tiny_reset(profiles[p], &fixture) == BCF_OK);
      assert(fixture.count == 0u);
    }
    fixture.count = 4u;
    const bcf_x_record_t front_records[2] = {records[0].record,
                                             records[1].record};
    assert(bcf_x_test_tiny_encode_bucket(profiles[p], false, 3u,
                                         front_records, 2u,
                                         fixture.front[X_MIXED_TINY_OWNER_FRONT]));
    assert(bcf_x_test_tiny_encode_bucket(profiles[p], true, 3u,
                                         &records[2].record, 1u,
                                         fixture.back[0]));
    assert(bcf_x_test_tiny_encode_bucket(profiles[p], true, 3u,
                                         &records[3].record, 1u,
                                         fixture.back[1]));
    x_mixed_tiny_check(&geometry, profiles[p], &fixture, records);

    const uint64_t old_x3 = x_mixed_tiny_encode(&geometry, &records[3].record);
    assert(bcf_x_test_tiny_delete(profiles[p], &fixture, old_x3) == BCF_OK);
    records[3].active = false;
    x_mixed_tiny_check(&geometry, profiles[p], &fixture, records);

    const uint64_t inserted =
        x_mixed_tiny_encode(&geometry, &records[4].record);
    bcf_x_test_events_reset();
    assert(bcf_x_test_tiny_insert(profiles[p], &fixture, inserted) == BCF_OK);
    assert(bcf_x_test_events_get().length_selected[3u] == 1u);
    records[4].active = true;
    x_mixed_tiny_check(&geometry, profiles[p], &fixture, records);

    bcf_x_test_events_reset();
    assert(bcf_x_test_tiny_delete(profiles[p], &fixture, inserted) == BCF_OK);
    const bcf_x_test_events_t events = bcf_x_test_events_get();
    assert(events.promotion[0u] + events.promotion[1u] == 1u);
    records[4].active = false;
    x_mixed_tiny_check(&geometry, profiles[p], &fixture, records);
  }
}

static void test_variable_x_whole_filter(void) {
  static const bcf_x_profile_t profiles[] = {BCF_X_PROFILE_53, BCF_X_PROFILE_36,
                                             BCF_X_PROFILE_52T};
  for (size_t p = 0u; p < sizeof(profiles) / sizeof(*profiles); p++) {
    bcf_x_geometry_t geometry;
    assert(bcf_x_geometry(profiles[p], &geometry));
    for (uint32_t level = 0u; level <= 3u; level++) {
      bcf_x_table_t *table = bcf_x_table_create(profiles[p], 1u, level);
      assert(table != NULL && bcf_x_table_validate(table));
      uint64_t keys[40];
      for (uint32_t i = 0u; i < 40u; i++) {
        bcf_x_decoded_t record = {
            .front_bucket = 0u,
            .minibucket = i % geometry.minibuckets,
            .low_remainder = i / geometry.minibuckets,
            .extension = i & ((1u << level) - 1u),
            .length = level,
        };
        assert(bcf_x_encode(&geometry, 1u, level, &record, &keys[i]));
        assert(bcf_x_table_insert(table, keys[i], level) == BCF_OK);
        assert(bcf_x_table_count(table) == i + 1u);
        assert(bcf_x_table_validate(table));
        /* This deliberately tiny whole-table fixture validates every
         * transition with a clean-room packed decoder as well as production
         * validation. Larger X churn tests retain periodic checkpoints. */
        x_snapshot_t decoded = {0};
        assert(take_independent_x_snapshot(table, &decoded));
        destroy_x_snapshot(&decoded);
        for (uint32_t j = 0u; j <= i; j++)
          assert(bcf_x_table_lookup(table, keys[j]));
      }
      for (uint32_t parity = 0u; parity < 2u; parity++)
        for (uint32_t i = parity; i < 40u; i += 2u) {
          assert(bcf_x_table_delete(table, keys[i]) == BCF_OK);
          assert(bcf_x_table_validate(table));
          x_snapshot_t decoded = {0};
          assert(take_independent_x_snapshot(table, &decoded));
          destroy_x_snapshot(&decoded);
        }
      assert(bcf_x_table_count(table) == 0u);
      bcf_x_table_destroy(table);
    }
  }
}

static void test_variable_x_non_power_front_lookup(void) {
  static const bcf_x_profile_t profiles[] = {BCF_X_PROFILE_53, BCF_X_PROFILE_36,
                                             BCF_X_PROFILE_52T};
  static const uint32_t base_fronts[] = {7u, 9u};
  for (size_t p = 0u; p < sizeof(profiles) / sizeof(*profiles); ++p) {
    bcf_x_geometry_t geometry;
    assert(bcf_x_geometry(profiles[p], &geometry));
    for (size_t f = 0u; f < sizeof(base_fronts) / sizeof(*base_fronts); ++f) {
      for (uint32_t level = 0u; level <= 3u; ++level) {
        bcf_x_table_t *table =
            bcf_x_table_create(profiles[p], base_fronts[f], level);
        uint64_t keys[12];
        assert(table != NULL);
        for (uint32_t i = 0u; i < 12u; ++i) {
          bcf_x_decoded_t record = {
              .front_bucket = (i * 5u) % (base_fronts[f] * (1u << level)),
              .minibucket = (i * 7u) % geometry.minibuckets,
              .low_remainder = i,
              .extension = i & ((1u << level) - 1u),
              .length = level,
          };
          assert(bcf_x_encode(&geometry, base_fronts[f], level, &record,
                              &keys[i]));
          assert(bcf_x_table_insert(table, keys[i], level) == BCF_OK);
        }
        assert(bcf_x_table_validate(table));
        for (uint32_t i = 0u; i < 12u; ++i)
          assert(bcf_x_table_lookup(table, keys[i]));
        for (uint32_t i = 0u; i < 12u; ++i)
          assert(bcf_x_table_delete(table, keys[i]) == BCF_OK);
        assert(bcf_x_table_count(table) == 0u && bcf_x_table_validate(table));
        bcf_x_table_destroy(table);
      }
    }
  }
}

static void test_variable_x_repeated_expansion(void) {
  static const bcf_x_profile_t profiles[] = {BCF_X_PROFILE_53, BCF_X_PROFILE_36,
                                             BCF_X_PROFILE_52T};
  for (size_t p = 0u; p < sizeof(profiles) / sizeof(*profiles); p++) {
    bcf_x_table_t *table = bcf_x_table_create(profiles[p], 1u, 0u);
    uint64_t keys[128];
    uint32_t used = 0u;
    assert(table != NULL);
    for (uint32_t level = 0u; level <= 3u; level++) {
      uint32_t epoch_count = level == 0u ? 40u : 12u;
      for (uint32_t i = 0u; i < epoch_count; i++) {
        uint64_t ordinal = (uint64_t)p * 1000u + level * 40u + i + 1u;
        keys[used] = UINT64_C(0x9e3779b97f4a7c15) * ordinal;
        assert(bcf_x_table_insert(table, keys[used], level) == BCF_OK);
        used++;
      }
      assert(bcf_x_table_count(table) == used);
      mutation_property_require("x_shift_preservation",
                                bcf_x_table_validate(table));
      for (uint32_t i = 0u; i < used; i++)
        assert(bcf_x_table_lookup(table, keys[i]));
      if (level != 3u) {
        bcf_err_t error = BCF_ERR_INVALID_PARAM;
        bcf_x_table_t *expanded = bcf_x_table_expand(table, &error);
        assert(expanded != NULL && error == BCF_OK);
        assert(bcf_x_table_count(expanded) == used);
        mutation_property_require("x_crumb_choice",
                                  bcf_x_table_validate(expanded));
        for (uint32_t i = 0u; i < used; i++)
          assert(bcf_x_table_lookup(expanded, keys[i]));
        bcf_x_table_destroy(table);
        table = expanded;
      }
    }
    for (uint32_t i = 0u; i < used; i++)
      assert(bcf_x_table_delete(table, keys[i]) == BCF_OK);
    assert(bcf_x_table_count(table) == 0u && bcf_x_table_validate(table));
    bcf_x_table_destroy(table);
  }
}

/* Inserting an earlier record into a non-full bucket must shift its existing
 * record image rather than overwrite it. Keep this deliberately small: it
 * isolates the record-array shift from full-bucket packing and expansion. */
static void test_variable_x_shift_preservation(void) {
  static const bcf_x_profile_t profiles[] = {BCF_X_PROFILE_53,
                                             BCF_X_PROFILE_36,
                                             BCF_X_PROFILE_52T};
  for (size_t p = 0u; p < sizeof(profiles) / sizeof(*profiles); ++p) {
    bcf_x_geometry_t geometry;
    assert(bcf_x_geometry(profiles[p], &geometry));
    bcf_x_table_t *table = bcf_x_table_create(profiles[p], 1u, 0u);
    assert(table != NULL);
    bcf_x_test_force_rebuild_mutation(true);
    const bcf_x_decoded_t later = {
        .front_bucket = 0u, .minibucket = 3u, .low_remainder = 8u,
        .extension = 0u, .length = 0u};
    const bcf_x_decoded_t earlier = {
        .front_bucket = 0u, .minibucket = 1u, .low_remainder = 1u,
        .extension = 0u, .length = 0u};
    uint64_t later_key = 0u, earlier_key = 0u;
    assert(bcf_x_encode(&geometry, 1u, 0u, &later, &later_key));
    assert(bcf_x_encode(&geometry, 1u, 0u, &earlier, &earlier_key));
    assert(bcf_x_table_insert(table, later_key, 0u) == BCF_OK);
    assert(bcf_x_table_insert(table, earlier_key, 0u) == BCF_OK);
    mutation_property_require("x_shift_preservation",
                              bcf_x_table_lookup(table, later_key));
    assert(bcf_x_table_lookup(table, earlier_key));
    assert(bcf_x_table_count(table) == 2u && bcf_x_table_validate(table));
    bcf_x_table_destroy(table);
  }
  bcf_x_test_force_rebuild_mutation(false);
}

static uint32_t x_occupied_backyard_buckets(const bcf_x_table_t *table) {
  bcf_x_test_layout_t layout;
  bcf_x_record_t records[64];
  uint32_t occupied = 0u;
  assert(table != NULL && bcf_x_test_layout(table, &layout));
  for (uint32_t back = 0u; back < layout.back_count; ++back) {
    uint8_t bucket[64];
    uint32_t count = 0u;
    assert(bcf_x_test_copy_bucket(table, true, back, bucket));
    assert(bcf_vx_bucket_enumerate(bucket, &layout.geometry, true,
                                   layout.expansion_level, records, 64u,
                                   &count));
    occupied += count != 0u;
  }
  return occupied;
}

/* Expansion must preserve exact records when several front owners share
 * physical backyard buckets. This exercises the physical-bucket traversal
 * used by the expansion path rather than a front-owner-only fixture. */
static void test_variable_x_physical_backyard_expansion(void) {
  static const bcf_x_profile_t profiles[] = {BCF_X_PROFILE_53,
                                             BCF_X_PROFILE_36,
                                             BCF_X_PROFILE_52T};
  enum {
    BASE_FRONTS = 8u,
    OWNERS = 8u,
    MAX_KEYS = OWNERS * (BCF_MAX_FRONT_CAPACITY + 1u),
  };
  for (size_t profile = 0u; profile < sizeof(profiles) / sizeof(*profiles);
       ++profile) {
    bcf_x_geometry_t geometry;
    assert(bcf_x_geometry(profiles[profile], &geometry));
    for (uint32_t level = 0u; level < 3u; ++level) {
      bcf_x_table_t *source =
          bcf_x_table_create(profiles[profile], BASE_FRONTS, level);
      bcf_x_test_layout_t layout;
      uint64_t keys[MAX_KEYS];
      size_t key_count = 0u;
      assert(source != NULL && bcf_x_test_layout(source, &layout));
      for (uint32_t front = 0u; front < OWNERS; ++front) {
        for (uint32_t ordinal = 0u;
             ordinal <= layout.front_capacity; ++ordinal) {
          bcf_x_decoded_t record = {
              .front_bucket = front,
              .minibucket = ordinal % geometry.minibuckets,
              .low_remainder = ordinal / geometry.minibuckets,
              .extension = level == 0u ? 0u
                                       : ordinal & ((UINT32_C(1) << level) - 1u),
              .length = level,
          };
          assert(key_count < MAX_KEYS &&
                 bcf_x_encode(&geometry, BASE_FRONTS, level, &record,
                              &keys[key_count]));
          assert(bcf_x_table_insert(source, keys[key_count], level) == BCF_OK);
          ++key_count;
        }
      }
      assert(bcf_x_table_count(source) == key_count);
      assert(x_occupied_backyard_buckets(source) >= 2u);
      assert(bcf_x_table_validate(source));

      x_snapshot_t before = {0}, source_after = {0}, expanded_records = {0};
      take_x_snapshot(source, &before);
      bcf_err_t error = BCF_ERR_INTEGRITY;
      bcf_x_table_t *expanded = bcf_x_table_expand(source, &error);
      assert(expanded != NULL && error == BCF_OK);
      assert(bcf_x_table_count(expanded) == key_count);
      assert(bcf_x_table_validate(expanded));
      for (size_t key = 0u; key < key_count; ++key)
        assert(bcf_x_table_lookup(expanded, keys[key]));
      take_x_snapshot(source, &source_after);
      take_x_snapshot(expanded, &expanded_records);
      assert(equal_x_snapshots(&before, &source_after));
      assert(equal_x_snapshots(&before, &expanded_records));
      destroy_x_snapshot(&expanded_records);
      destroy_x_snapshot(&source_after);
      destroy_x_snapshot(&before);
      bcf_x_table_destroy(expanded);
      bcf_x_table_destroy(source);
    }
  }
}

typedef struct {
  uint32_t count;
  uint32_t lengths[4];
} x_enumeration_counts_t;

static bool count_x_record(uint64_t fingerprint, uint32_t record_length,
                           void *opaque) {
  x_enumeration_counts_t *counts = opaque;
  (void)fingerprint;
  assert(counts != NULL);
  assert(record_length <= 3u);
  counts->count++;
  counts->lengths[record_length]++;
  return true;
}

static void test_variable_x_dynamic_whole_filter(void) {
  static const bcf_x_profile_t profiles[] = {BCF_X_PROFILE_53, BCF_X_PROFILE_36,
                                             BCF_X_PROFILE_52T};
  bool observed_x3 = false;
  for (size_t p = 0u; p < sizeof(profiles) / sizeof(*profiles); p++) {
    bcf_x_geometry_t geometry;
    assert(bcf_x_geometry(profiles[p], &geometry));
    bcf_x_table_t *table = bcf_x_table_create(profiles[p], 1u, 3u);
    uint64_t keys[160];
    uint32_t inserted = 0u;
    assert(table != NULL);
    for (uint32_t ordinal = 0u; ordinal < 160u; ordinal++) {
      bcf_x_decoded_t decoded = {
          .front_bucket = 0u,
          .minibucket = ordinal / 5u,
          .low_remainder = ordinal % 5u,
          .extension = ordinal & 7u,
          .length = 3u,
      };
      assert(bcf_x_encode(&geometry, 1u, 3u, &decoded, &keys[inserted]));
      uint32_t seed_count = profiles[p] == BCF_X_PROFILE_36 ? 0u : 131u;
      uint32_t exact_length = ordinal == 129u ? 1u : 0u;
      bcf_err_t status =
          ordinal < seed_count
              ? bcf_x_table_insert(table, keys[inserted], exact_length)
              : bcf_x_table_insert_dynamic(table, keys[inserted]);
      if (status == BCF_ERR_FULL)
        break;
      assert(status == BCF_OK);
      inserted++;
    }
    assert(inserted > geometry.front_capacity);
    x_enumeration_counts_t counts = {0};
    assert(bcf_x_table_enumerate(table, count_x_record, &counts) == BCF_OK);
    assert(counts.count == inserted);
    observed_x3 |= counts.lengths[3] != 0u;
    assert(bcf_x_table_validate(table));
    for (uint32_t i = 0u; i < inserted; i++)
      assert(bcf_x_table_lookup(table, keys[i]));
    bcf_x_table_destroy(table);
  }
  assert(observed_x3);
}

static void test_variable_x_enumeration_and_merge(void) {
  static const bcf_x_profile_t profiles[] = {BCF_X_PROFILE_53, BCF_X_PROFILE_36,
                                             BCF_X_PROFILE_52T};
  for (size_t p = 0u; p < sizeof(profiles) / sizeof(*profiles); p++) {
    bcf_x_geometry_t geometry;
    assert(bcf_x_geometry(profiles[p], &geometry));
    bcf_x_table_t *left = bcf_x_table_create(profiles[p], 1u, 2u);
    bcf_x_table_t *right = bcf_x_table_create(profiles[p], 1u, 2u);
    uint64_t keys[40];
    uint32_t expected_lengths[4] = {0};
    assert(left != NULL && right != NULL);
    for (uint32_t i = 0u; i < 40u; i++) {
      uint32_t length = i % 3u;
      bcf_x_decoded_t record = {
          .front_bucket = 0u,
          .minibucket = i % geometry.minibuckets,
          .low_remainder = i / geometry.minibuckets,
          .extension = i & ((1u << length) - 1u),
          .length = length,
      };
      assert(bcf_x_encode(&geometry, 1u, 2u, &record, &keys[i]));
      assert(bcf_x_table_insert(i < 20u ? left : right, keys[i], length) ==
             BCF_OK);
      expected_lengths[length]++;
    }
    x_enumeration_counts_t counts = {0};
    assert(bcf_x_table_enumerate(left, count_x_record, &counts) == BCF_OK);
    assert(bcf_x_table_enumerate(right, count_x_record, &counts) == BCF_OK);
    assert(counts.count == 40u);
    assert(memcmp(counts.lengths, expected_lengths, sizeof(expected_lengths)) ==
           0);
    bcf_err_t error = BCF_ERR_INVALID_PARAM;
    bcf_x_table_t *merged = bcf_x_table_merge(left, right, &error);
    assert(merged != NULL && error == BCF_OK);
    assert(bcf_x_table_count(merged) == 40u && bcf_x_table_validate(merged));
    assert(bcf_x_table_expansion_level(merged) == 3u);
    assert(bcf_x_table_max_x_slot_capacity(merged) >= 40u);
    assert(bcf_x_table_logical_bytes(merged) == 16u * 64u);
    assert(bcf_x_table_allocated_bytes(merged) >
           bcf_x_table_logical_bytes(merged));
    for (uint32_t i = 0u; i < 40u; i++)
      assert(bcf_x_table_lookup(merged, keys[i]));
    counts = (x_enumeration_counts_t){0};
    assert(bcf_x_table_enumerate(merged, count_x_record, &counts) == BCF_OK);
    assert(memcmp(counts.lengths, expected_lengths, sizeof(expected_lengths)) ==
           0);
    assert(bcf_x_table_reset(merged) == BCF_OK);
    assert(bcf_x_table_count(merged) == 0u && bcf_x_table_validate(merged));
    bcf_x_table_destroy(merged);
    bcf_x_table_destroy(left);
    bcf_x_table_destroy(right);
  }
}

#define TEST_PUBLIC_X_VARIANT(prefix)                                          \
  do {                                                                         \
    struct prefix##_t *base = prefix##_fixture_create(8u);                                    \
    assert(base != NULL);                                                      \
    uint64_t expansion_keys[24];                                               \
    for (size_t i = 0u; i < 24u; i++) {                                        \
      expansion_keys[i] = UINT64_C(0xa0761d6478bd642f) * (i + 37u);            \
      assert(prefix##_insert(base, expansion_keys[i], NULL) == BCF_OK);        \
    }                                                                          \
    struct prefix##_t *current = base;                                                \
    for (uint32_t level = 1u; level <= 3u; level++) {                          \
      bcf_err_t error = BCF_ERR_INVALID_PARAM;                                 \
      struct prefix##_t *expanded = prefix##_fixture_expand(current, &error);                 \
      assert(expanded != NULL && error == BCF_OK);                             \
      for (size_t i = 0u; i < 24u; i++)                                        \
        assert(prefix##_lookup(expanded, expansion_keys[i]));                  \
      if (current != base)                                                     \
        prefix##_destroy(current);                                             \
      current = expanded;                                                      \
    }                                                                          \
    struct prefix##_t *other = prefix##_fixture_create(8u);                                   \
    bcf_err_t merge_error = BCF_ERR_INTEGRITY;                                  \
    struct prefix##_t *merged = prefix##_fixture_merge(base, other, &merge_error);     \
    assert(merged != NULL && merge_error == BCF_OK &&                           \
           prefix##_count(merged) == 24u);                                     \
    assert(prefix##_validate(merged));                                         \
    prefix##_destroy(merged);                                                  \
    prefix##_destroy(other);                                                   \
    prefix##_destroy(current);                                                 \
    prefix##_destroy(base);                                                    \
  } while (0)

static void test_public_variable_x_variants(void) {
  TEST_PUBLIC_X_VARIANT(bcf53x);
  TEST_PUBLIC_X_VARIANT(bcf36x);
  TEST_PUBLIC_X_VARIANT(bcf52tx);
}
#undef TEST_PUBLIC_X_VARIANT

/* Exercise the same raw-key history through every public implementation while
 * records from all four expansion epochs coexist.  This specifically covers
 * mutation after expansion, which a level-zero random stream and a pure
 * expansion-preservation test cannot cover between them. */
static void test_shared_mixed_expansion_epochs(void) {
  enum { KEYS_PER_EPOCH = 24, EPOCHS = 4 };
  void *filters[NUM_BACKENDS] = {0};
  uint64_t keys[KEYS_PER_EPOCH * EPOCHS];
  oracle_t live;
  bcf_ref_model_t fixed[3];
  x_snapshot_t x_expected[3] = {0};
  oracle_init(&live);
  for (int b = 0; b < 3; ++b)
    bcrm_init(&fixed[b], 256u);

  for (int b = 0; b < NUM_BACKENDS; ++b) {
    filters[b] = g_backends[b].create(16u);
    assert(filters[b] != NULL);
  }

  size_t used = 0u;
  for (unsigned epoch = 0u; epoch < EPOCHS; ++epoch) {
    for (unsigned i = 0u; i < KEYS_PER_EPOCH; ++i) {
      uint64_t ordinal = (uint64_t)epoch * KEYS_PER_EPOCH + i + 1u;
      uint64_t key = UINT64_C(0xd6e8feb86659fd93) * ordinal ^
                     (UINT64_C(0xa0761d6478bd642f) * (epoch + 1u));
      keys[used++] = key;
      unsigned copies = i % 7u == 0u ? 2u : 1u;
      for (unsigned copy = 0u; copy < copies; ++copy) {
        for (int b = 0; b < NUM_BACKENDS; ++b) {
          uint32_t predicted_length = 0u;
          if (b >= 3)
            assert(oracle_x_predict_insert(public_x_table(b, filters[b]), key,
                                           &predicted_length));
          if (b >= 3)
            bcf_x_test_events_reset();
          assert(g_backends[b].insert(filters[b], key) == BCF_OK);
          if (b < 3)
            bcrm_insert(&fixed[b], canonical_of(&g_backends[b].cfg, 16u, key));
          else {
            bcf_x_test_events_t events = bcf_x_test_events_get();
            x_expected_add_selected(b, filters[b], key, &events,
                                    predicted_length,
                                    &x_expected[b - 3]);
          }
        }
        oracle_insert(&live, key);
      }
    }

    /* Delete across epoch boundaries, including one copy of duplicates. */
    for (size_t k = epoch; k < used; k += 17u) {
      uint64_t key = keys[k];
      if (oracle_count_key(&live, key) == 0u)
        continue;
      for (int b = 0; b < NUM_BACKENDS; ++b) {
        bcf_x_test_events_t delete_events = {0};
        uint64_t removed_fingerprint = 0u;
        uint32_t removed_length = 0u;
        if (b >= 3) {
          assert(oracle_x_predict_delete(public_x_table(b, filters[b]), key,
                                         &removed_fingerprint,
                                         &removed_length));
          bcf_x_test_events_reset();
        }
        assert(g_backends[b].delete_one(filters[b], key) == BCF_OK);
        if (b >= 3)
          delete_events = bcf_x_test_events_get();
        if (b < 3)
          assert(bcrm_delete(&fixed[b],
                             canonical_of(&g_backends[b].cfg, 16u, key)));
        else
          x_expected_remove_key(b, filters[b], key, &delete_events,
                                removed_fingerprint, removed_length,
                                &x_expected[b - 3]);
      }
      assert(oracle_delete(&live, key));
    }

    for (int b = 0; b < NUM_BACKENDS; ++b) {
      ectx_t enumeration = {0};
      assert(g_backends[b].count(filters[b]) == live.total);
      assert(backend_deep_valid(&g_backends[b], filters[b]));
      assert(g_backends[b].enumerate(filters[b], enum_cb, &enumeration) ==
             BCF_OK);
      assert(enumeration.n == live.total);
      free(enumeration.buf);
      if (g_backends[b].dynamic_x)
        assert_independent_public_x_state(b, filters[b]);
      assert_exact_expected(b, filters[b], b < 3 ? &fixed[b] : NULL,
                            b >= 3 ? &x_expected[b - 3] : NULL);
      for (size_t k = 0u; k < live.used; ++k)
        assert(g_backends[b].lookup(filters[b], live.entries[k].key));
    }

    if (epoch + 1u < EPOCHS) {
      for (int b = 0; b < NUM_BACKENDS; ++b) {
        bcf_err_t error = BCF_ERR_INTEGRITY;
        void *expanded = g_backends[b].expand(filters[b], &error);
        assert(expanded != NULL && error == BCF_OK);
        assert(g_backends[b].count(expanded) == live.total);
        assert(backend_deep_valid(&g_backends[b], expanded));
        if (g_backends[b].dynamic_x)
          assert_independent_public_x_state(b, expanded);
        assert_exact_expected(b, expanded, b < 3 ? &fixed[b] : NULL,
                              b >= 3 ? &x_expected[b - 3] : NULL);
        g_backends[b].destroy(filters[b]);
        filters[b] = expanded;
      }
    }
  }

  /* Drain the exact multiset in reverse insertion order.  Every successful
   * delete must remove exactly one record despite mixed retained lengths. */
  while (live.used != 0u) {
    uint64_t key = live.entries[live.used - 1u].key;
    for (int b = 0; b < NUM_BACKENDS; ++b) {
      size_t before = g_backends[b].count(filters[b]);
      bcf_x_test_events_t delete_events = {0};
      uint64_t removed_fingerprint = 0u;
      uint32_t removed_length = 0u;
      if (b >= 3) {
        assert(oracle_x_predict_delete(public_x_table(b, filters[b]), key,
                                       &removed_fingerprint,
                                       &removed_length));
        bcf_x_test_events_reset();
      }
      assert(g_backends[b].delete_one(filters[b], key) == BCF_OK);
      if (b >= 3)
        delete_events = bcf_x_test_events_get();
      assert(g_backends[b].count(filters[b]) + 1u == before);
      if (b < 3)
        assert(
            bcrm_delete(&fixed[b], canonical_of(&g_backends[b].cfg, 16u, key)));
      else
        x_expected_remove_key(b, filters[b], key, &delete_events,
                              removed_fingerprint, removed_length,
                              &x_expected[b - 3]);
    }
    assert(oracle_delete(&live, key));
  }
  for (int b = 0; b < NUM_BACKENDS; ++b) {
    assert(g_backends[b].count(filters[b]) == 0u);
    assert(backend_deep_valid(&g_backends[b], filters[b]));
    assert_exact_expected(b, filters[b], b < 3 ? &fixed[b] : NULL,
                          b >= 3 ? &x_expected[b - 3] : NULL);
    g_backends[b].destroy(filters[b]);
  }
  for (int b = 0; b < 3; ++b) {
    bcrm_destroy(&fixed[b]);
    destroy_x_snapshot(&x_expected[b]);
  }
  oracle_destroy(&live);
}

static bool snapshot_x_record(uint64_t fingerprint, uint32_t length,
                              void *opaque) {
  x_snapshot_t *snapshot = opaque;
  if (snapshot->count == snapshot->capacity) {
    size_t next = snapshot->capacity ? snapshot->capacity * 2u : 64u;
    assert(next <= SIZE_MAX / sizeof(*snapshot->records));
    snapshot->records =
        realloc(snapshot->records, next * sizeof(*snapshot->records));
    assert(snapshot->records != NULL);
    snapshot->capacity = next;
  }
  snapshot->records[snapshot->count++] =
      (x_snapshot_record_t){fingerprint, length, 0u};
  return true;
}

static bool count_public_x_fingerprint(uint64_t fingerprint, void *opaque) {
  (void)fingerprint;
  (*(size_t *)opaque)++;
  return true;
}

/* Mixed-width matches must be selected across buckets, and promotion must
 * move the exact selected record, not a more specific overlapping record. */
static void test_x_cross_bucket_deletion(void) {
  for (unsigned rebuild = 0u; rebuild < 2u; ++rebuild) {
    bcf_x_test_force_rebuild_mutation(rebuild != 0u);
    for (int backend = 3; backend < NUM_BACKENDS; ++backend) {
      const uint32_t m = backend == 4 ? 36u : backend == 5 ? 52u : 53u;
      const uint32_t rem = backend == 4 ? 16u : 8u;
      const uint32_t fill = backend == 4 ? 25u : 45u;
      const uint64_t old_key = ((uint64_t)m << rem) + 100u;
      void *source = g_backends[backend].create(1u);
      assert(source != NULL);
      assert(g_backends[backend].insert(source, old_key) == BCF_OK);
      bcf_err_t error;
      void *filter = g_backends[backend].expand(source, &error);
      assert(filter != NULL && error == BCF_OK);
      g_backends[backend].destroy(source);
      for (uint32_t i = 0u; i < fill; ++i)
        assert(g_backends[backend].insert(filter, i) == BCF_OK);
      assert(g_backends[backend].insert(filter, 100u) == BCF_OK);
      assert(g_backends[backend].lookup(filter, old_key));
      assert(g_backends[backend].delete_one(filter, 100u) == BCF_OK);
      assert(g_backends[backend].lookup(filter, old_key));
      for (uint32_t i = 0u; i < fill; ++i)
        assert(g_backends[backend].lookup(filter, i));
      assert(g_backends[backend].count(filter) == fill + 1u);
      assert(g_backends[backend].validate(filter));
      g_backends[backend].destroy(filter);

      filter = create_at_level(backend, 1u, 1u);
      assert(filter != NULL);
      bcf_x_table_t *table = public_x_table(backend, filter);
      assert(table != NULL);
      const uint32_t promotion_fill = backend == 4 ? 26u : 45u;
      for (uint32_t i = 0u; i < promotion_fill; ++i)
        assert(g_backends[backend].insert(filter, i) == BCF_OK);
      assert(bcf_x_table_insert(table, 100u, 0u) == BCF_OK);
      if (backend != 4) {
        assert(bcf_x_table_insert(table, 46u, 0u) == BCF_OK);
      }
      assert(g_backends[backend].insert(filter, 100u) == BCF_OK);
      x_snapshot_t before = {0}, after = {0};
      take_x_snapshot(table, &before);
      assert(g_backends[backend].delete_one(filter, 0u) == BCF_OK);
      take_x_snapshot(table, &after);
      assert(before.count == after.count + 1u && after.count < 128u);
      bool matched[128] = {false};
      size_t deleted = 0u;
      for (size_t i = 0u; i < before.count; ++i) {
        const x_snapshot_record_t *record = &before.records[i];
        if (record->fingerprint == 0u) {
          ++deleted;
          continue;
        }
        size_t j;
        for (j = 0u; j < after.count; ++j) {
          const x_snapshot_record_t *other = &after.records[j];
          if (!matched[j] && record->fingerprint == other->fingerprint &&
              record->length == other->length) {
            matched[j] = true;
            break;
          }
        }
        assert(j < after.count);
      }
      assert(deleted == 1u);
      assert(g_backends[backend].validate(filter));
      free(before.records);
      free(after.records);
      g_backends[backend].destroy(filter);

      /* Neither backyard's traversal order may override specificity. */
      for (unsigned narrow_first = 0u; narrow_first < 2u; ++narrow_first) {
        filter = create_at_level(backend, 1u, 1u);
        assert(filter != NULL);
        table = public_x_table(backend, filter);
        assert(table != NULL);
        for (uint32_t i = 0u; i < promotion_fill; ++i)
          assert(g_backends[backend].insert(filter, i) == BCF_OK);
        if (backend != 4) {
          assert(bcf_x_table_insert(table, 46u, 0u) == BCF_OK);
        }
        if (narrow_first)
          assert(g_backends[backend].insert(filter, 100u) == BCF_OK);
        assert(bcf_x_table_insert(table, 100u, 0u) == BCF_OK);
        if (!narrow_first)
          assert(g_backends[backend].insert(filter, 100u) == BCF_OK);
        assert(g_backends[backend].delete_one(filter, 100u) == BCF_OK);
        assert(g_backends[backend].lookup(filter, old_key));
        x_snapshot_t remaining = {0};
        take_x_snapshot(table, &remaining);
        size_t short_matches = 0u;
        for (size_t i = 0u; i < remaining.count; ++i) {
          if (remaining.records[i].fingerprint == 100u) {
            assert(remaining.records[i].length == 0u);
            ++short_matches;
          }
        }
        assert(short_matches == 1u);
        assert(g_backends[backend].validate(filter));
        free(remaining.records);
        g_backends[backend].destroy(filter);
      }
    }
  }
  bcf_x_test_force_rebuild_mutation(false);
}

static int compare_x_snapshot_record(const void *left, const void *right) {
  const x_snapshot_record_t *a = left;
  const x_snapshot_record_t *b = right;
  if (a->fingerprint != b->fingerprint)
    return (a->fingerprint > b->fingerprint) -
           (a->fingerprint < b->fingerprint);
  return (a->length > b->length) - (a->length < b->length);
}

static void take_x_snapshot(const bcf_x_table_t *table,
                            x_snapshot_t *snapshot) {
  *snapshot = (x_snapshot_t){0};
  assert(bcf_x_table_enumerate(table, snapshot_x_record, snapshot) == BCF_OK);
  if (snapshot->count > 1u)
    qsort(snapshot->records, snapshot->count, sizeof(snapshot->records[0]),
          compare_x_snapshot_record);
}

static void destroy_x_snapshot(x_snapshot_t *snapshot) {
  free(snapshot->records);
  *snapshot = (x_snapshot_t){0};
}

static uint32_t oracle_bits_get(const uint8_t bucket[64], uint32_t bit,
                                uint32_t width) {
  uint32_t value = 0u;
  assert(width <= 32u && bit + width <= 512u);
  for (uint32_t i = 0u; i < width; ++i)
    value |= (uint32_t)((bucket[(bit + i) >> 3u] >> ((bit + i) & 7u)) & 1u)
             << i;
  return value;
}

static void oracle_bits_set(uint8_t bucket[64], uint32_t bit, uint32_t width,
                            uint32_t value) {
  assert(width <= 32u && bit + width <= 512u);
  for (uint32_t i = 0u; i < width; ++i) {
    uint8_t mask = (uint8_t)(1u << ((bit + i) & 7u));
    if ((value & (UINT32_C(1) << i)) != 0u)
      bucket[(bit + i) >> 3u] |= mask;
    else
      bucket[(bit + i) >> 3u] &= (uint8_t)~mask;
  }
}

typedef struct {
  uint8_t minibuckets[BCF_MAX_FRONT_CAPACITY];
  uint32_t values[BCF_MAX_FRONT_CAPACITY];
  uint32_t count;
} oracle_fixed_bucket_t;

/* Decode a published fixed bucket directly from its byte representation.
 * This intentionally shares no metadata or packed-element helper with the
 * implementation under test. */
static bool oracle_fixed_parse_bucket(const bcf_filter_t *filter,
                                      const uint8_t bucket[64], bool backyard,
                                      oracle_fixed_bucket_t *decoded) {
  const uint32_t minibuckets = filter->cfg.minibuckets;
  const uint32_t capacity = backyard ? filter->cfg.back_capacity
                                     : filter->cfg.front_capacity;
  const uint32_t meta_bits =
      backyard ? filter->back_meta_bits : filter->front_meta_bits;
  const uint32_t element_bits =
      backyard ? filter->back_element_bits : filter->front_element_bits;
  uint32_t separators = 0u;
  *decoded = (oracle_fixed_bucket_t){0};

  if (filter->cfg.minibuckets == BCF52T_M &&
      oracle_bits_get(bucket, meta_bits, 1u) != 0u)
    return false;
  for (uint32_t bit = 0u; bit < meta_bits; ++bit) {
    if (oracle_bits_get(bucket, bit, 1u) == 0u) {
      separators++;
      continue;
    }
    if (separators >= minibuckets || decoded->count >= capacity)
      return false;
    decoded->minibuckets[decoded->count++] = (uint8_t)separators;
  }
  if (separators < minibuckets)
    return false;

  const uint32_t payload = (meta_bits + 7u) & ~UINT32_C(7);
  if (payload + decoded->count * element_bits > 512u)
    return false;
  for (uint32_t i = 0u; i < decoded->count; ++i)
    decoded->values[i] =
        oracle_bits_get(bucket, payload + i * element_bits, element_bits);
  return true;
}

static bool oracle_fixed_owner(const bcf_filter_t *filter, uint32_t back,
                               uint32_t crumb, uint32_t *owner) {
  uint32_t matches = 0u;
  uint32_t candidate = 0u;
  for (uint32_t front = 0u; front < filter->num_front_buckets; ++front) {
    uint32_t b0, b1, c0, c1;
    crumb_mapping_oracle(&filter->cfg, front, filter->scale, &b0, &b1, &c0,
                         &c1);
    if (b0 == back && c0 == crumb) {
      candidate = front;
      matches++;
    }
    if (b1 == back && c1 == crumb) {
      candidate = front;
      matches++;
    }
  }
  if (matches != 1u)
    return false;
  *owner = candidate;
  return true;
}

static bool oracle_fixed_table_valid(const bcf_filter_t *filter) {
  typedef struct {
    uint32_t count;
    uint32_t max_m;
    uint32_t max_r;
  } front_summary_t;
  front_summary_t *fronts =
      calloc((size_t)filter->num_front_buckets, sizeof(*fronts));
  if (fronts == NULL)
    return false;

  for (uint32_t front = 0u; front < filter->num_front_buckets; ++front) {
    oracle_fixed_bucket_t decoded;
    const uint8_t *bucket =
        filter->front_buckets + (size_t)front * filter->front_bucket_bytes;
    if (!oracle_fixed_parse_bucket(filter, bucket, false, &decoded)) {
      free(fronts);
      return false;
    }
    fronts[front].count = decoded.count;
    if (decoded.count != 0u) {
      fronts[front].max_m = decoded.minibuckets[decoded.count - 1u];
      for (uint32_t i = 0u; i < decoded.count; ++i)
        if (decoded.minibuckets[i] == fronts[front].max_m &&
            decoded.values[i] > fronts[front].max_r)
          fronts[front].max_r = decoded.values[i];
    }
  }

  for (uint32_t back = 0u; back < filter->num_back_buckets; ++back) {
    oracle_fixed_bucket_t decoded;
    const uint8_t *bucket =
        filter->back_buckets + (size_t)back * filter->back_bucket_bytes;
    if (!oracle_fixed_parse_bucket(filter, bucket, true, &decoded)) {
      free(fronts);
      return false;
    }
    for (uint32_t i = 0u; i < decoded.count; ++i) {
      uint32_t owner;
      uint32_t crumb = decoded.values[i] >> filter->cfg.rem_bits;
      uint32_t remainder =
          decoded.values[i] & ((UINT32_C(1) << filter->cfg.rem_bits) - 1u);
      if (!oracle_fixed_owner(filter, back, crumb, &owner) ||
          fronts[owner].count != filter->cfg.front_capacity ||
          decoded.minibuckets[i] < fronts[owner].max_m ||
          (decoded.minibuckets[i] == fronts[owner].max_m &&
           remainder < fronts[owner].max_r)) {
        free(fronts);
        return false;
      }
    }
  }
  free(fronts);
  return true;
}

/* Exercise the second promotion scan's inclusive mini-bucket bound using
 * independently written/decoded production-size buckets. Foreign records,
 * odd pair boundaries, equal pairs and a missing first candidate must not
 * change the physical victim or the actual occupancy used for removal. */
static void test_fixed_bounded_promotion_profile(
    const bcf_config_t *cfg,
    bcf_err_t (*delete_one)(bcf_filter_t *, uint32_t, uint32_t, uint32_t)) {
  bcf_filter_t *filter = bcf_internal_configured_create(cfg, 64u);
  assert(filter != NULL);
  const uint32_t payload_bit =
      ((cfg->minibuckets + cfg->back_capacity + 7u) / 8u) * 8u;
  const uint32_t owner = 1u;
  uint32_t back[2], crumb[2];
  crumb_mapping_oracle(&filter->cfg, owner, filter->scale, &back[0], &back[1],
                       &crumb[0], &crumb[1]);
  assert(back[0] != back[1]);
  const bool threaded = cfg->minibuckets == BCF52T_M;
  uint8_t *locks[3] = {NULL, NULL, NULL};
  if (threaded) {
    assert((filter->front_meta_bits & 7u) == 7u &&
           (filter->back_meta_bits & 7u) == 7u);
    locks[0] = filter->front_buckets + (size_t)owner * 64u +
               (filter->front_meta_bits >> 3u);
    for (uint32_t choice = 0u; choice < 2u; ++choice)
      locks[choice + 1u] = filter->back_buckets + (size_t)back[choice] * 64u +
                           (filter->back_meta_bits >> 3u);
  }
  uint8_t full_front[64] = {0};
  bool saw_tie = false, saw_later_second = false, saw_missing_first = false;
  for (uint32_t i = 0u; i < cfg->front_capacity; ++i)
    oracle_bits_set(full_front, i, 1u, 1u);
  for (uint32_t bound = 0u; bound < cfg->minibuckets; ++bound) {
    for (uint32_t shape = 0u; shape < 8u; ++shape) {
      for (uint32_t front = 0u; front < filter->num_front_buckets; ++front)
        memcpy(filter->front_buckets + (size_t)front * 64u, full_front, 64u);
      memset(filter->back_buckets, 0, filter->back_allocation_bytes);
      oracle_fixed_bucket_t before[2] = {0};
      uint32_t chosen_back = UINT32_MAX, chosen_index = UINT32_MAX;
      uint32_t best_m = UINT32_MAX, best_r = UINT32_MAX;
      uint32_t first_m = UINT32_MAX, first_r = UINT32_MAX;
      for (uint32_t choice = 0u; choice < 2u; ++choice) {
        /* Both lower and higher CRUMBs can have smaller remainders. Neither
         * may displace the selected owner's first minimum. */
        for (uint32_t difference = 2u; difference <= 4u; difference += 2u) {
          uint32_t foreign_owner;
          assert(oracle_fixed_owner(filter, back[choice],
                                     crumb[choice] ^ difference,
                                     &foreign_owner));
          assert(foreign_owner != owner);
        }
        const uint32_t count =
            choice == 0u ? (shape == 0u ? 0u : 3u)
                         : (shape == 1u ? 0u
                                        : cfg->back_capacity - (shape & 1u));
        uint8_t *image = filter->back_buckets + (size_t)back[choice] * 64u;
        before[choice].count = count;
        uint32_t local_index = UINT32_MAX, local_m = UINT32_MAX;
        uint32_t local_r = UINT32_MAX;
        for (uint32_t i = 0u; i < count; ++i) {
          uint32_t mini = bound;
          if (choice == 1u) {
            if (i < shape && bound != 0u)
              mini = bound - 1u;
            else if (i >= shape + 3u && bound + 1u < cfg->minibuckets)
              mini = bound + 1u;
          }
          bool owned = shape != 7u && (i + shape) % 3u != 0u;
          if ((choice == 0u && shape == 5u) ||
              (choice == 1u &&
               ((shape == 2u && i < shape + 3u) ||
                (shape == 3u && i < shape + 2u) || shape == 4u ||
                (shape == 6u && i < shape))))
            owned = false;
          const uint32_t small_r = (i * 7u + choice) % 11u;
          const uint32_t maximum_r = (UINT32_C(1) << cfg->rem_bits) - 1u;
          const uint32_t r = shape == 6u ? 0u
              : shape == 4u ? maximum_r
              : shape == 5u ? maximum_r - small_r : small_r;
          const uint32_t foreign = crumb[choice] ^ ((i & 1u) ? 4u : 2u);
          const uint32_t value =
              ((owned ? crumb[choice] : foreign) << cfg->rem_bits) | r;
          before[choice].minibuckets[i] = (uint8_t)mini;
          before[choice].values[i] = value;
          oracle_bits_set(image, mini + i, 1u, 1u);
          oracle_bits_set(image, payload_bit + i * (cfg->rem_bits + 4u),
                          cfg->rem_bits + 4u, value);
          if (owned && (mini < local_m || (mini == local_m && r < local_r))) {
            local_index = i;
            local_m = mini;
            local_r = r;
          }
        }
        /* A physical duplicate stays first within its bucket; an exact pair
         * tie between buckets selects the second choice. */
        if (choice == 0u) {
          first_m = local_m;
          first_r = local_r;
        } else if (local_index != UINT32_MAX) {
          saw_missing_first |= first_m == UINT32_MAX;
          saw_tie |= first_m == local_m && first_r == local_r;
          saw_later_second |= first_m < local_m;
        }
        if (local_index != UINT32_MAX &&
            (local_m < best_m || (local_m == best_m && local_r <= best_r))) {
          chosen_back = choice;
          chosen_index = local_index;
          best_m = local_m;
          best_r = local_r;
        }
      }
      assert(oracle_fixed_table_valid(filter));
      if (threaded) {
        /* The private decoded kernel requires its caller to own these locks.
         * This fixture is quiescent; check that edits preserve each held bit. */
        for (size_t lock = 0u; lock < 3u; ++lock) {
          assert((__atomic_load_n(locks[lock], __ATOMIC_RELAXED) & 0x80u) == 0u);
          (void)__atomic_fetch_or(locks[lock], UINT8_C(0x80), __ATOMIC_RELAXED);
        }
      }
      assert(delete_one(filter, owner, 0u, 0u) == BCF_OK);
      if (threaded) {
        for (size_t lock = 0u; lock < 3u; ++lock) {
          assert((__atomic_load_n(locks[lock], __ATOMIC_RELAXED) & 0x80u) != 0u);
          (void)__atomic_fetch_and(locks[lock], UINT8_C(0x7f), __ATOMIC_RELAXED);
        }
      }
      assert(oracle_fixed_table_valid(filter));
      for (uint32_t choice = 0u; choice < 2u; ++choice) {
        oracle_fixed_bucket_t after;
        assert(oracle_fixed_parse_bucket(
            filter, filter->back_buckets + (size_t)back[choice] * 64u,
            true, &after));
        assert(after.count == before[choice].count - (chosen_back == choice));
        for (uint32_t i = 0u, j = 0u; i < before[choice].count; ++i) {
          if (choice == chosen_back && i == chosen_index)
            continue;
          assert(after.minibuckets[j] == before[choice].minibuckets[i]);
          assert(after.values[j] == before[choice].values[i]);
          ++j;
        }
      }
      for (uint32_t front = 0u; front < filter->num_front_buckets; ++front) {
        const uint8_t *image = filter->front_buckets + (size_t)front * 64u;
        if (front != owner) {
          assert(memcmp(image, full_front, 64u) == 0);
          continue;
        }
        oracle_fixed_bucket_t after;
        assert(oracle_fixed_parse_bucket(filter, image, false, &after));
        assert(after.count ==
               cfg->front_capacity - (chosen_back == UINT32_MAX));
        uint32_t zero_copies = 0u, promoted_copies = 0u;
        for (uint32_t i = 0u; i < after.count; ++i) {
          if (chosen_back != UINT32_MAX && after.minibuckets[i] == best_m &&
              after.values[i] == best_r && promoted_copies == 0u) {
            ++promoted_copies;
          } else {
            assert(after.minibuckets[i] == 0u && after.values[i] == 0u);
            ++zero_copies;
          }
        }
        assert(zero_copies == cfg->front_capacity - 1u);
        assert(promoted_copies == (chosen_back != UINT32_MAX));
      }
    }
  }
  assert(saw_tie && saw_later_second && saw_missing_first);
  bcf_internal_configured_destroy(filter);
}

static void test_bcf53_owned_slot_bitmap(void) {
  const int saved_kernel = bcf_runtime_dispatch_get_selected_kernel();
  if (!bcf_runtime_dispatch_select_for_benchmark(2))
    return;
  uint8_t frame[66], snapshot[64];
  uint8_t *bucket = frame + 1u; /* Also exercise unaligned loads. */
  uint64_t actual = UINT64_MAX;
  memset(frame, 0xa5, sizeof(frame));
  if (!bcf_test_bcf53_owned_slots(bucket, 0u, 0u, &actual)) {
    assert(bcf_runtime_dispatch_select_for_benchmark(saved_kernel));
    return;
  }
  assert(actual == 0u);
  actual = UINT64_MAX;
  assert(!bcf_test_bcf53_owned_slots(NULL, 0u, 0u, &actual));
  assert(!bcf_test_bcf53_owned_slots(bucket, 16u, 0u, &actual));
  assert(!bcf_test_bcf53_owned_slots(bucket, 0u, 36u, &actual));
  assert(!bcf_test_bcf53_owned_slots(bucket, 0u, 0u, NULL));
  assert(actual == UINT64_MAX);
  size_t cases = 0u;
  for (uint32_t count = 0u; count <= BCF53_BACK_CAPACITY; ++count) {
    for (uint32_t crumb = 0u; crumb < 16u; ++crumb) {
      for (uint32_t position = 0u; position < BCF53_BACK_CAPACITY; ++position) {
        for (uint32_t shape = 0u; shape < 4u; ++shape) {
          memset(frame, 0xa5, sizeof(frame));
          uint64_t expected = 0u;
          for (uint32_t i = 0u; i < BCF53_BACK_CAPACITY; ++i) {
            const uint32_t owner = shape == 0u ? 0u : shape == 1u ? 15u
                : (i * 7u + position + shape) & 15u;
            const uint32_t remainder = shape == 0u ? 0u : shape == 1u ? 255u
                : (i * 31u + position * 17u + shape) & 255u;
            const uint32_t value =
                ((i == position ? crumb : owner) << 8u) | remainder;
            /* Independent packed-bit writer, not the production codec or
             * the ownership projection's byte-coordinate formula. */
            oracle_bits_set(bucket, 88u + i * 12u, 12u, value);
            if (i < count && (value >> 8u) == crumb)
              expected |= UINT64_C(1) << i;
          }
          memcpy(snapshot, bucket, sizeof(snapshot));
          assert(bcf_test_bcf53_owned_slots(bucket, crumb, count, &actual));
          mutation_property_require("fixed-owned-slot-bitmap", actual == expected);
          assert(memcmp(snapshot, bucket, sizeof(snapshot)) == 0);
          assert(frame[0] == 0xa5u && frame[65] == 0xa5u);
          ++cases;
        }
      }
    }
  }
  assert(bcf_runtime_dispatch_select_for_benchmark(saved_kernel));
  printf("[BCF53 bitmap] PASS: %zu independent live-slot/CRUMB cases\n", cases);
}

static void test_fixed_bounded_promotion(void) {
  test_bcf53_owned_slot_bitmap();
  const int saved_kernel = bcf_runtime_dispatch_get_selected_kernel();
  for (int kernel = 0; kernel <= 2; ++kernel) {
    if (!bcf_runtime_dispatch_select_for_benchmark(kernel))
      continue;
    test_fixed_bounded_promotion_profile(&bcf53_config, bcf_test_delete_bcf53_base);
    test_fixed_bounded_promotion_profile(&bcf36_config, bcf_test_delete_bcf36_base);
    test_fixed_bounded_promotion_profile(&bcf52t_config, bcf_test_delete_bcf52t_base);
  }
  assert(bcf_runtime_dispatch_select_for_benchmark(saved_kernel));
}

/* A promoted pair is no smaller than the old front maximum. For a full fixed
 * front, its original separator therefore follows every resident record.
 * Check the complete replacement bytes, not just that resulting queries hit.
 * Both the input and expected unary images are written without rank helpers. */
static void test_fixed_promotion_destination_separator(void) {
  const struct {
    const bcf_config_t *cfg;
    decoded_mutation_fn delete_one;
  } cases[] = {
      {&bcf53_config, bcf_test_delete_bcf53_base},
      {&bcf36_config, bcf_test_delete_bcf36_base},
      {&bcf52t_config, bcf_test_delete_bcf52t_base},
  };
  for (size_t c = 0u; c < sizeof(cases) / sizeof(cases[0]); ++c) {
    bcf_filter_t *filter = bcf_internal_configured_create(cases[c].cfg, 1u);
    assert(filter != NULL);
    const uint32_t count = filter->cfg.front_capacity;
    const uint32_t minis = filter->cfg.minibuckets;
    const uint32_t bits = filter->cfg.rem_bits;
    const bool threaded = minis == BCF52T_M;
    const uint32_t mask = (UINT32_C(1) << bits) - 1u;
    const uint32_t front_payload = (filter->front_meta_bits + 7u) & ~7u;
    const uint32_t back_payload = (filter->back_meta_bits + 7u) & ~7u;
    uint32_t backs[2], crumbs[2];
    crumb_mapping_oracle(&filter->cfg, 0u, filter->scale, &backs[0], &backs[1],
                         &crumbs[0], &crumbs[1]);
    assert(backs[0] == backs[1] && crumbs[0] != crumbs[1]);
    const uint32_t positions[] = {0u, count / 2u, count - 1u};
    for (uint32_t terminal = 0u; terminal < minis; ++terminal) {
      for (uint32_t shape = 0u; shape < 2u; ++shape) {
        oracle_fixed_bucket_t resident = {.count = count};
        for (uint32_t i = 0u; i < count; ++i) {
          resident.minibuckets[i] = (uint8_t)(
              shape == 0u || i + 1u == count ? terminal
                  : (i * 7u + terminal / 2u) % (terminal + 1u));
          resident.values[i] = (17u * i + 9u) & mask;
        }
        /* Stable order by mini-bucket leaves each run's values unsorted. */
        for (uint32_t i = 1u; i < count; ++i) {
          const uint8_t mini = resident.minibuckets[i];
          const uint32_t value = resident.values[i];
          uint32_t j = i;
          while (j != 0u && resident.minibuckets[j - 1u] > mini) {
            resident.minibuckets[j] = resident.minibuckets[j - 1u];
            resident.values[j] = resident.values[j - 1u];
            --j;
          }
          resident.minibuckets[j] = mini;
          resident.values[j] = value;
        }
        uint8_t original[64] = {0};
        for (uint32_t i = 0u; i < count; ++i) {
          oracle_bits_set(original, resident.minibuckets[i] + i, 1u, 1u);
          oracle_bits_set(original, front_payload + i * bits, bits,
                           resident.values[i]);
        }
        for (uint32_t promoted = terminal; promoted < minis; ++promoted) {
          /* Independently count the preceding bits at the separator. */
          uint32_t separators = 0u, preceding = 0u;
          while (separators != promoted) {
            if (oracle_bits_get(original, preceding, 1u) == 0u)
              ++separators;
            ++preceding;
          }
          while (oracle_bits_get(original, preceding, 1u) != 0u)
            ++preceding;
          assert(preceding == count + promoted);
          for (size_t p = 0u; p < sizeof(positions) / sizeof(positions[0]); ++p) {
            const uint32_t removed = positions[p];
            const uint32_t removed_m = resident.minibuckets[removed];
            uint32_t insert = 0u;
            while (insert < count && resident.minibuckets[insert] < promoted)
              ++insert;
            if (removed_m < promoted)
              --insert;
            assert(insert < count);
            oracle_fixed_bucket_t expected_records = {.count = count};
            for (uint32_t i = 0u, j = 0u; i < count; ++i) {
              if (i == removed)
                continue;
              if (j == insert)
                ++j;
              expected_records.minibuckets[j] = resident.minibuckets[i];
              expected_records.values[j++] = resident.values[i];
            }
            expected_records.minibuckets[insert] = (uint8_t)promoted;
            expected_records.values[insert] = mask;
            uint8_t expected[64] = {0};
            for (uint32_t i = 0u; i < count; ++i) {
              oracle_bits_set(expected, expected_records.minibuckets[i] + i,
                               1u, 1u);
              oracle_bits_set(expected, front_payload + i * bits, bits,
                               expected_records.values[i]);
            }
            memcpy(filter->front_buckets, original, sizeof(original));
            memset(filter->back_buckets, 0, filter->back_allocation_bytes);
            uint8_t *back = filter->back_buckets + (size_t)backs[0] * 64u;
            oracle_bits_set(back, promoted, 1u, 1u);
            oracle_bits_set(back, back_payload, filter->back_element_bits,
                             (crumbs[0] << bits) | mask);
            assert(oracle_fixed_table_valid(filter));
            if (threaded) {
              /* This private decoded kernel expects its caller's locks. */
              assert((filter->front_meta_bits & 7u) == 7u &&
                     (filter->back_meta_bits & 7u) == 7u);
              filter->front_buckets[filter->front_meta_bits >> 3u] |= 0x80u;
              expected[filter->front_meta_bits >> 3u] |= 0x80u;
              back[filter->back_meta_bits >> 3u] |= 0x80u;
            }
            assert(cases[c].delete_one(filter, 0u, removed_m,
                                       resident.values[removed]) == BCF_OK);
            assert(memcmp(filter->front_buckets, expected, sizeof(expected)) ==
                   0);
            if (threaded) {
              assert((back[filter->back_meta_bits >> 3u] & 0x80u) != 0u);
              filter->front_buckets[filter->front_meta_bits >> 3u] &= 0x7fu;
              back[filter->back_meta_bits >> 3u] &= 0x7fu;
            }
            oracle_fixed_bucket_t after_back;
            assert(oracle_fixed_parse_bucket(filter, back, true, &after_back));
            assert(after_back.count == 0u);
            assert(bcf_filter_count(filter) == count);
            assert(oracle_fixed_table_valid(filter));
          }
        }
      }
    }
    bcf_internal_configured_destroy(filter);
  }
}

static void test_fixed_bucket_bit_mutations(int backend, void *object,
                                            bool backyard,
                                            uint32_t bucket_index) {
  bcf_filter_t *filter = object;
  uint8_t *bucket = (backyard ? filter->back_buckets : filter->front_buckets) +
                    (size_t)bucket_index *
                        (backyard ? filter->back_bucket_bytes
                                  : filter->front_bucket_bytes);
  uint8_t saved[64], changed[64];
  size_t accepted = 0u, rejected = 0u;
  memcpy(saved, bucket, sizeof(saved));
  for (uint32_t bit = 0u; bit < 512u; ++bit) {
    memcpy(changed, saved, sizeof(changed));
    changed[bit >> 3u] ^= (uint8_t)(1u << (bit & 7u));
    memcpy(bucket, changed, sizeof(changed));
    bool expected = oracle_fixed_table_valid(filter);
    bool actual = g_backends[backend].validate(object);
    assert(actual == expected);
    accepted += expected;
    rejected += !expected;
  }
  assert(accepted != 0u && rejected != 0u);
  memcpy(bucket, saved, sizeof(saved));
  assert(oracle_fixed_table_valid(filter));
  assert(g_backends[backend].validate(object));
}

static void test_fixed_independent_mutation_oracle(void) {
  static const uint32_t levels[] = {0u, 1u, 3u};
  for (int backend = 0; backend < 3; ++backend) {
    for (size_t li = 0u; li < sizeof(levels) / sizeof(levels[0]); ++li) {
      void *object = create_at_level(backend, 9u, levels[li]);
      bcf_filter_t *filter = object;
      uint32_t targets[2] = {0u, (uint32_t)filter->num_front_buckets - 1u};
      assert(object != NULL);
      for (size_t ti = 0u; ti < 2u; ++ti) {
        uint32_t front = targets[ti];
        for (uint32_t i = 0u; i < filter->cfg.front_capacity; ++i)
          assert(bcf_internal_insert_decoded(filter, front, 0u, i & 3u) ==
                 BCF_OK);
        for (uint32_t i = 0u; i <= filter->cfg.back_capacity; ++i) {
          bcf_err_t status = bcf_internal_insert_decoded(
              filter, front, filter->cfg.minibuckets - 1u,
              i & ((UINT32_C(1) << filter->cfg.rem_bits) - 1u));
          assert(status == BCF_OK || status == BCF_ERR_FULL);
        }
      }
      assert(oracle_fixed_table_valid(filter));
      assert(g_backends[backend].validate(object));
      test_fixed_bucket_bit_mutations(backend, object, false, targets[0]);
      test_fixed_bucket_bit_mutations(backend, object, false, targets[1]);
      uint32_t mutated_back = 0u;
      for (uint32_t back = 0u; back < filter->num_back_buckets; ++back) {
        oracle_fixed_bucket_t decoded;
        const uint8_t *bucket = filter->back_buckets +
                                (size_t)back * filter->back_bucket_bytes;
        assert(oracle_fixed_parse_bucket(filter, bucket, true, &decoded));
        if (decoded.count != 0u &&
            (mutated_back == 0u || back + 1u == filter->num_back_buckets)) {
          test_fixed_bucket_bit_mutations(backend, object, true, back);
          mutated_back++;
        }
      }
      assert(mutated_back != 0u);
      g_backends[backend].destroy(object);
    }
  }
}

typedef bcf_query_result_t (*fixed_back_query_fn)(const uint8_t *, uint32_t,
                                                  uint32_t, uint32_t);

static void test_fixed_backyard_terminal_queries(void) {
  typedef struct {
    uint32_t minibuckets;
    uint32_t capacity;
    uint32_t element_bits;
    fixed_back_query_fn query;
  } case_t;
  static const case_t cases[] = {
      {BCF53_M, BCF53_BACK_CAPACITY, BCF53_BACK_ELEMENT_BITS,
       mini_filter_query_bcf53_back_scalar},
      {BCF36_M, BCF36_BACK_CAPACITY, BCF36_BACK_ELEMENT_BITS,
       mini_filter_query_bcf36_back_scalar},
      {BCF52T_M, BCF52T_BACK_CAPACITY,
       BCF52T_REM_BITS + BCF52T_CRUMB_BITS,
       mini_filter_query_bcf52t_back_scalar},
  };
  for (size_t ci = 0u; ci < sizeof(cases) / sizeof(cases[0]); ++ci) {
    uint32_t counts[] = {0u, 1u, cases[ci].capacity - 1u,
                         cases[ci].capacity};
    uint32_t minis[] = {0u, cases[ci].minibuckets - 1u};
    for (size_t mi = 0u; mi < 2u; ++mi) {
      for (size_t ni = 0u; ni < 4u; ++ni) {
        uint8_t *bucket = calloc(1u, 64u);
        uint32_t count = counts[ni];
        uint32_t meta_bits = cases[ci].minibuckets + cases[ci].capacity;
        uint32_t payload = (meta_bits + 7u) & ~UINT32_C(7);
        assert(bucket != NULL);
        for (uint32_t i = 0u; i < count; ++i) {
          oracle_bits_set(bucket, minis[mi] + i, 1u, 1u);
          oracle_bits_set(bucket, payload + i * cases[ci].element_bits,
                          cases[ci].element_bits, i * 2u + 1u);
        }
        assert(cases[ci].query(bucket, minis[mi], 0u, 64u) == BCF_ABSENT);
        if (count != 0u) {
          assert(cases[ci].query(bucket, minis[mi], 1u, 64u) == BCF_PRESENT);
          assert(cases[ci].query(bucket, minis[mi], (count - 1u) * 2u + 1u,
                                 64u) == BCF_PRESENT);
          assert(cases[ci].query(bucket,
                                 minis[mi] == 0u ? 1u : minis[mi] - 1u, 1u,
                                 64u) == BCF_ABSENT);
        }
        free(bucket);
      }
    }
    /* Isolate each physical slot in its own mini-bucket. The oracle writes
     * bits individually, independently of the packed readers' byte windows.
     * Exact-size, unaligned allocations expose terminal overreads to ASan;
     * nonzero neighbors and padding must not enter the selected record. */
    const uint32_t meta_bits = cases[ci].minibuckets + cases[ci].capacity;
    const uint32_t payload = (meta_bits + 7u) & ~UINT32_C(7);
    const uint32_t width = cases[ci].element_bits;
    const uint32_t mask = (UINT32_C(1) << width) - 1u;
    for (uint32_t alignment = 0u; alignment < 8u; ++alignment) {
      uint8_t *allocation = malloc(64u + alignment);
      assert(allocation != NULL);
      uint8_t *bucket = allocation + alignment;
      for (uint32_t selected = 0u; selected < cases[ci].capacity; ++selected) {
        for (uint32_t pattern = 0u; pattern < 64u; ++pattern) {
          memset(allocation, (int)(pattern * 13u + 0xa5u), 64u + alignment);
          memset(bucket, 0, payload / 8u);
          for (uint32_t i = 0u; i < cases[ci].capacity; ++i) {
            const uint32_t mini = i < selected ? 0u : (i == selected ? 1u : 2u);
            oracle_bits_set(bucket, mini + i, 1u, 1u);
            uint32_t value =
                (pattern * UINT32_C(0x9e3779b9) + i * UINT32_C(0x85ebca6b)) &
                mask;
            if (pattern < width) value = UINT32_C(1) << pattern;
            if (pattern == width) value = 0u;
            if (pattern == width + 1u) value = mask;
            oracle_bits_set(bucket, payload + i * width, width, value);
          }
          const uint32_t expected =
              oracle_bits_get(bucket, payload + selected * width, width);
          uint8_t original[64];
          memcpy(original, bucket, sizeof(original));
          assert(cases[ci].query(bucket, 1u, expected, 64u) == BCF_PRESENT);
          assert(cases[ci].query(bucket, 1u, expected ^ 1u, 64u) == BCF_ABSENT);
          assert(memcmp(bucket, original, sizeof(original)) == 0);
        }
      }
      free(allocation);
    }
  }
}

/* Owner zero aliases its choices and breaks equal loads in favor of
 * CRUMB 1. Force a direct spill between two runs at every legal slot.
 * Poison unused payload bits so a rounded-up store cannot go unnoticed. */
static void test_fixed_backyard_insertion(void) {
  const bcf_config_t *configs[] = {&bcf53_config, &bcf36_config, &bcf52t_config};
  decoded_mutation_fn insert[] = {bcf_test_insert_bcf53_base,
                                  bcf_test_insert_bcf36_base,
                                  bcf_test_insert_bcf52t_base};
  for (unsigned c = 0; c < 3; ++c) {
    const bcf_config_t *cfg = configs[c];
    bcf_filter_t *bf = bcf_internal_configured_create(cfg, 1u);
    assert(bf);
    const unsigned width = cfg->rem_bits + 4u;
    const unsigned first = (bf->back_meta_bits + 7u) & ~7u;
    uint8_t front[64] = {0};
    for (unsigned j = 0; j < cfg->front_capacity; ++j)
      oracle_bits_set(front, j, 1u, 1u);
    if (c == 2)
      front[12] |= 0x80u;
    memcpy(bf->front_buckets, front, 64);
    for (unsigned n = 0; n <= cfg->back_capacity; ++n) {
      for (unsigned pos = 0; pos <= n; ++pos) {
        uint8_t *back = bf->back_buckets;
        memset(back, 0, first / 8u);
        memset(back + first / 8u, 0xa5, 64u - first / 8u);
        if (c == 2)
          back[10] |= 0x80u;
        for (unsigned j = 0; j < n; ++j) {
          oracle_bits_set(back, j + (j < pos ? 1u : 3u), 1u, 1u);
          oracle_bits_set(back, first + j * width, width,
                          (j * 179u + n) & ((1u << cfg->rem_bits) - 1u));
        }
        uint8_t expected[64];
        memcpy(expected, back, 64);
        const bool full = n == cfg->back_capacity;
        if (!full) {
          for (unsigned j = 0; j < bf->back_meta_bits; ++j)
            oracle_bits_set(expected, j, 1u, 0u);
          for (unsigned j = 0; j <= n; ++j) {
            unsigned mini = j < pos ? 1u : j == pos ? 2u : 3u;
            oracle_bits_set(expected, j + mini, 1u, 1u);
            unsigned value = j == pos ? (1u << cfg->rem_bits) | 217u :
                oracle_bits_get(back, first + (j - (j > pos)) * width, width);
            oracle_bits_set(expected, first + j * width, width, value);
          }
        }
        assert(insert[c](bf, 0, 2, 217) == (full ? BCF_ERR_FULL : BCF_OK));
        assert(memcmp(back, expected, 64) == 0);
        assert(memcmp(bf->front_buckets, front, 64) == 0);
      }
    }
    bcf_internal_configured_destroy(bf);
  }
}

static void test_fixed_packed_backyard_kernel(int kernel) {
  const int saved_kernel = bcf_runtime_dispatch_get_selected_kernel();
  if (!bcf_runtime_dispatch_select_for_benchmark(kernel))
    return;
  size_t checks = 0u;
  for (unsigned wide = 0u; wide < 2u; ++wide) {
    const uint32_t width = wide ? 20u : 12u;
    const uint32_t capacity = wide ? 22u : 35u;
    const uint32_t payload = wide ? 64u : 88u;
    const uint32_t mask = (UINT32_C(1) << width) - 1u;
    for (uint32_t offset = 0u; offset < 4u; ++offset) {
      uint8_t *allocation = malloc(64u + offset);
      assert(allocation != NULL);
      uint8_t *bucket = allocation + offset;
      uint64_t actual = UINT64_MAX;
      memset(bucket, 0xa5, 64u);
      if (!bcf_test_fixed_backyard_matches(bucket, wide != 0u, 0u, &actual)) {
        free(allocation);
        assert(bcf_runtime_dispatch_select_for_benchmark(saved_kernel));
        return;
      }
      for (uint32_t slot = 0u; slot < capacity; ++slot) {
        for (uint32_t pattern = 0u; pattern < width + 3u; ++pattern) {
          memset(bucket, 0xa5, 64u);
          const uint32_t target = pattern < width ? UINT32_C(1) << pattern
              : pattern == width ? 0u : pattern == width + 1u ? mask : 0xa5u;
          oracle_bits_set(bucket, payload + slot * width, width, target);
          /* All one-bit corruptions must change exactly the relevant full
           * predicate; the neighbor sharing a nibble is decoded independently. */
          for (uint32_t flip = 0u; flip <= width; ++flip) {
            oracle_bits_set(bucket, payload + slot * width, width,
                            target ^ (flip < width ? UINT32_C(1) << flip : 0u));
            uint64_t expected = 0u;
            for (uint32_t i = 0u; i < capacity; ++i)
              if (oracle_bits_get(bucket, payload + i * width, width) == target)
                expected |= UINT64_C(1) << i;
            uint8_t before[64];
            memcpy(before, bucket, sizeof(before));
            assert(bcf_test_fixed_backyard_matches(bucket, wide != 0u,
                                                   target, &actual));
            mutation_property_require("fixed-packed-backyard-matches", actual == expected);
            assert(memcmp(bucket, before, sizeof(before)) == 0);
            ++checks;
          }
        }
      }
      const uint32_t M = wide ? BCF36_M : BCF53_M;
      for (uint32_t count = 0u; count <= capacity; ++count) {
        for (uint32_t m = 0u; m < M; ++m) {
          for (uint32_t crumb = 0u; crumb < 16u; ++crumb) {
            memset(bucket, 0, 64u);
            const uint32_t target = (crumb << (width - 4u)) | (mask >> 4u);
            for (uint32_t i = 0u; i < capacity; ++i) {
              if (i < count) oracle_bits_set(bucket, m + i, 1u, 1u);
              /* Inactive records deliberately match the query exactly. */
              oracle_bits_set(bucket, payload + i * width, width, target);
            }
            uint8_t before[64];
            memcpy(before, bucket, sizeof(before));
            for (uint32_t query_m = 0u; query_m < M; ++query_m) {
              bcf_query_result_t result;
              assert(bcf_test_fixed_backyard_query(bucket, wide != 0u,
                                                    query_m, target, &result));
              mutation_property_require("fixed-packed-backyard-matches",
                  result == (count && query_m == m ? BCF_PRESENT : BCF_ABSENT));
              ++checks;
            }
            if (m && count > 1u) {
              /* A complete earlier-mini match must not hide a later hit. */
              memset(bucket, 0, payload / 8u);
              oracle_bits_set(bucket, m - 1u, 1u, 1u);
              for (uint32_t i = 1u; i < count; ++i)
                oracle_bits_set(bucket, m + i, 1u, 1u);
              bcf_query_result_t result;
              assert(bcf_test_fixed_backyard_query(bucket, wide != 0u, m,
                                                    target, &result));
              mutation_property_require("fixed-packed-backyard-matches",
                                        result == BCF_PRESENT);
              memcpy(before, bucket, sizeof(before));
              ++checks;
            }
            assert(memcmp(bucket, before, sizeof(before)) == 0);
          }
        }
      }
      free(allocation);
    }
  }
  assert(bcf_runtime_dispatch_select_for_benchmark(saved_kernel));
  printf("[Fixed packed bitmap, kernel %d] PASS: %zu independent fragment/frame cases\n",
         kernel, checks);
}

static void test_fixed_packed_backyard_match_bitmap(void) {
  test_fixed_packed_backyard_kernel(1);
  test_fixed_packed_backyard_kernel(2);
}

#if defined(DRAUGR_BCF_AVX512) && !defined(BCF_NO_BMI2) &&                   \
    defined(__x86_64__) && defined(__GNUC__) &&                            \
    !defined(DRAUGR_BCF_TEST_SCALAR_ONLY)
static void oracle_remove_packed_record(uint8_t image[64], uint32_t first_bit,
                                        uint32_t count, uint32_t width,
                                        uint32_t removed) {
  uint8_t original[64];
  memcpy(original, image, sizeof(original));
  const uint32_t destination = first_bit + removed * width;
  const uint32_t new_end = first_bit + (count - 1u) * width;
  for (uint32_t bit = destination; bit < new_end; ++bit)
    oracle_bits_set(image, bit, 1u,
                    oracle_bits_get(original, bit + width, 1u));
  for (uint32_t bit = new_end; bit < new_end + width; ++bit)
    oracle_bits_set(image, bit, 1u, 0u);
}

static void test_fixed_avx512_selected_backyard_shift(void) {
  __builtin_cpu_init();
  if (!__builtin_cpu_supports("avx512f") ||
      !__builtin_cpu_supports("avx512bw"))
    return;
  typedef void (*remove_fn)(bcf_filter_t *, uint32_t, uint32_t);
  typedef struct {
    const bcf_config_t *config;
    uint32_t first_bit;
    uint32_t width;
    uint32_t capacity;
    remove_fn remove;
  } case_t;
  static const case_t cases[] = {
      {&bcf53_config, BCF53_M + BCF53_BACK_CAPACITY,
       BCF53_REM_BITS + BCF53_CRUMB_BITS, BCF53_BACK_CAPACITY,
       bcf53_back_remove_payload_avx512},
      {&bcf36_config, 64u, BCF36_COMBINED_REM_BITS, BCF36_BACK_CAPACITY,
       bcf36_back_remove_payload_avx512},
  };
  for (size_t ci = 0u; ci < sizeof(cases) / sizeof(cases[0]); ++ci) {
    bcf_filter_t *filter =
        bcf_internal_configured_create(cases[ci].config, 8u);
    assert(filter != NULL && filter->num_back_buckets != 0u);
    for (uint32_t count = 1u; count <= cases[ci].capacity; ++count) {
      for (uint32_t removed = 0u; removed < count; ++removed) {
        uint8_t expected[64] = {0};
        for (uint32_t bit = 0u; bit < cases[ci].first_bit; ++bit)
          oracle_bits_set(expected, bit, 1u,
                          (bit * 13u + count * 7u + removed) & 1u);
        for (uint32_t i = 0u; i < count; ++i) {
          const uint32_t mask =
              (UINT32_C(1) << cases[ci].width) - UINT32_C(1);
          oracle_bits_set(expected, cases[ci].first_bit + i * cases[ci].width,
                          cases[ci].width,
                          (i * UINT32_C(0x9e37) + count * 31u + 1u) & mask);
        }
        memcpy(filter->back_buckets, expected, sizeof(expected));
        oracle_remove_packed_record(expected, cases[ci].first_bit, count,
                                    cases[ci].width, removed);
        cases[ci].remove(filter, 0u, removed);
        assert(memcmp(filter->back_buckets, expected, sizeof(expected)) == 0);

        /* The selected vector leaf shifts the entire line suffix. Its exact
         * frame must also hold when inactive payload and padding are nonzero. */
        for (uint32_t pattern = 0u; pattern < 3u; ++pattern) {
          uint8_t original[64];
          for (uint32_t byte = 0u; byte < 64u; ++byte)
            original[byte] = pattern == 0u ? UINT8_MAX
                : pattern == 1u ? (uint8_t)(byte & 1u ? 0x55u : 0xaau)
                : (uint8_t)(byte * 73u + count * 29u + removed * 11u);
          memcpy(expected, original, sizeof(expected));
          const uint32_t destination =
              cases[ci].first_bit + removed * cases[ci].width;
          for (uint32_t bit = destination; bit < 512u; ++bit)
            oracle_bits_set(expected, bit, 1u,
                bit + cases[ci].width < 512u
                    ? oracle_bits_get(original, bit + cases[ci].width, 1u)
                    : 0u);
          memcpy(filter->back_buckets, original, sizeof(original));
          cases[ci].remove(filter, 0u, removed);
          assert(memcmp(filter->back_buckets, expected, sizeof(expected)) == 0);
        }
      }
    }
    bcf_internal_generation_destroy(filter);
  }
}

static void test_fixed_vector_partial_payload_selection(void) {
  __builtin_cpu_init();
  if (!__builtin_cpu_supports("bmi2"))
    return;
  typedef struct {
    const bcf_config_t *config;
    bcf_fixed_base_delete_key_fn remove;
    uint32_t payload_bytes;
    int kernel;
  } case_t;
  const case_t cases[] = {
      {&bcf36_config, bcf36_base_delete_key_avx512, 2u, 2},
      {&bcf53_config, bcf53_base_delete_key_avx512, 1u, 2},
      {&bcf36_config, bcf36_internal_delete_static, 2u, 1},
      {&bcf53_config, bcf53_internal_delete_static, 1u, 1},
  };
  const int saved_kernel = bcf_runtime_dispatch_get_selected_kernel();
  for (size_t ci = 0u; ci < sizeof(cases) / sizeof(cases[0]); ++ci) {
    if (cases[ci].kernel == 2 &&
        (!__builtin_cpu_supports("avx512f") ||
         !__builtin_cpu_supports("avx512bw") ||
         (cases[ci].config == &bcf53_config &&
          !__builtin_cpu_supports("avx512vbmi"))))
      continue;
    if (cases[ci].kernel == 1 && !__builtin_cpu_supports("avx2"))
      continue;
    /* The adapters use the actually linked dispatch table, not ISA defines
     * inherited by this test translation unit. Reject unavailable kernels. */
    if (!bcf_runtime_dispatch_select_for_benchmark(cases[ci].kernel))
      continue;
    const bcf_config_t *cfg = cases[ci].config;
    const uint32_t width = cases[ci].payload_bytes;
    const uint32_t first = (cfg->minibuckets + cfg->front_capacity + 7u) / 8u;
    bcf_filter_t *filter = bcf_internal_configured_create(cfg, 8u);
    assert(filter != NULL);
    const uint32_t queries[] = {0u, 1u, 2u, 3u, 4u, 5u,
                               UINT32_C(1) << (cfg->rem_bits - 1u),
                               (UINT32_C(1) << cfg->rem_bits) - 1u};
    uint32_t checked = 0u;
    for (uint32_t count = 0u; count < cfg->front_capacity; ++count) {
      /* Concentrated, even and uneven runs exercise every owner and
       * ineligible earlier matches. Uneven runs also use the highest-bit
       * and maximum remainders. Unused slots contain nonzero data. */
      for (uint32_t shape = 0u; shape <= cfg->minibuckets + 3u; ++shape) {
        uint8_t before[64] = {0};
        uint32_t minis[BCF53_FRONT_CAPACITY];
        uint32_t values[BCF53_FRONT_CAPACITY];
        for (uint32_t i = first; i < 64u; ++i)
          before[i] = (uint8_t)(i * 37u + count * 13u + shape * 71u);
        for (uint32_t i = 0u; i < count; ++i) {
          minis[i] = shape < cfg->minibuckets ? shape :
                     count <= 1u ? 0u :
                     i * (cfg->minibuckets - 1u) / (count - 1u);
          values[i] = (i * 7u + count + shape) & 3u;
          if (shape > cfg->minibuckets && count > 1u) {
            const uint32_t span = count - 1u;
            minis[i] = shape == cfg->minibuckets + 1u
                ? i * i * (cfg->minibuckets - 1u) / (span * span)
                : cfg->minibuckets - 1u -
                      (span - i) * (span - i) * (cfg->minibuckets - 1u) /
                          (span * span);
            values[i] = queries[(i + count) % 2u + 6u];
          }
          /* A unique-valued final run lets every payload index be the first
           * match at the highest separator, including the last live slot.
           * This checks known-bit metadata removal independently of which
           * logical copy is removed from that unary run. */
          if (shape == cfg->minibuckets + 3u) {
            minis[i] = cfg->minibuckets - 1u;
            values[i] = i + 16u;
          }
          oracle_bits_set(before, i + minis[i], 1u, 1u);
          oracle_bits_set(before, first * 8u + i * width * 8u,
                          width * 8u, values[i]);
        }
        /* An exact unused-slot match must not enter selection, even when
         * the front is empty or has only one unused lane left. */
        oracle_bits_set(before, first * 8u + count * width * 8u,
                        width * 8u, 4u);
        for (uint32_t mini = 0u; mini < cfg->minibuckets; ++mini) {
          const size_t ordinary_queries = sizeof(queries) / sizeof(queries[0]);
          const size_t query_count = ordinary_queries +
              (shape == cfg->minibuckets + 3u ? count : 0u);
          for (size_t qi = 0u; qi < query_count; ++qi) {
            const uint32_t r = qi < ordinary_queries ? queries[qi] :
                values[qi - ordinary_queries];
            uint32_t removed = count;
            for (uint32_t i = 0u; i < count; ++i)
              if (minis[i] == mini && values[i] == r) {
                removed = i;
                break;
              }
            uint8_t expected[64];
            memcpy(expected, before, sizeof(expected));
            if (removed < count) {
              /* Both movers shift the complete suffix. AVX-512 wraps its
               * final inactive lane; AVX2 zero-fills it. Test each frame. */
              for (uint32_t i = first / width + removed;
                   i < 64u / width; ++i) {
                const uint32_t source = (i + 1u) % (64u / width);
                if (cases[ci].kernel == 1 && source == 0u)
                  memset(expected + i * width, 0, width);
                else
                  memcpy(expected + i * width, before + source * width, width);
              }
              memset(expected, 0, first);
              for (uint32_t i = 0u, j = 0u; i < count; ++i) {
                if (i == removed)
                  continue;
                oracle_bits_set(expected, minis[i] + j++, 1u, 1u);
              }
            }
            memcpy(filter->front_buckets, before, sizeof(before));
            const uint64_t key = ((uint64_t)mini << cfg->rem_bits) | r;
            assert(cases[ci].remove(filter, key) ==
                   (removed < count ? BCF_OK : BCF_ERR_NOT_FOUND));
            assert(memcmp(filter->front_buckets, expected, sizeof(expected)) == 0);
            ++checked;
          }
        }
      }
    }
    bcf_internal_generation_destroy(filter);
    printf("[BCF%u %s] PASS: %u partial-delete byte-oracle cases\n",
           cfg->minibuckets, cases[ci].kernel == 1 ? "AVX2" : "AVX-512", checked);
  }
  assert(bcf_runtime_dispatch_select_for_benchmark(saved_kernel));
}

static void test_fixed_partial_insert_bytes(void) {
  __builtin_cpu_init();
  if (!__builtin_cpu_supports("bmi2"))
    return;
  /* Bind the actual instruction helper to an independent per-bit oracle,
   * including arbitrary/noncanonical words and the highest insertion bit. */
  for (uint32_t position = 0u; position < 64u; ++position) {
    for (uint32_t sample = 0u; sample < 128u; ++sample) {
      const uint64_t original = sample == 0u ? 0u
          : sample == 1u ? UINT64_MAX
          : UINT64_C(0x9e3779b97f4a7c15) * sample ^
                (UINT64_C(0xd6e8feb86659fd93) >> (sample % 64u));
      uint64_t expected = 0u;
      for (uint32_t bit = 0u; bit < 64u; ++bit) {
        const uint64_t value = bit < position ? (original >> bit) & 1u
            : bit == position ? 1u : (original >> (bit - 1u)) & 1u;
        expected |= value << bit;
      }
      assert(bcf_test_fixed_insert_metadata_pdep64(original, position) ==
             expected);
    }
  }
  const struct {
    const bcf_config_t *config;
    bcf_fixed_base_insert_key_fn insert;
    uint32_t width;
    const char *isa;
    int kernel;
    bool append;
  } cases[] = {
      {&bcf36_config, bcf36_base_insert_key_avx512, 2u, "AVX-512 run-end", 2, true},
      {&bcf53_config, bcf53_base_insert_key_avx512, 1u, "AVX-512 run-end", 2, true},
      {&bcf36_config, bcf36_internal_insert_static, 2u, "AVX2 run-end", 1, true},
      {&bcf53_config, bcf53_internal_insert_static, 1u, "AVX2", 1, false},
      {&bcf53_config, bcf_test_bcf53_insert_start_avx512, 1u,
       "AVX-512 run-start", 2, false},
  };
  const int saved_kernel = bcf_runtime_dispatch_get_selected_kernel();
  for (size_t ci = 0u; ci < sizeof(cases) / sizeof(cases[0]); ++ci) {
    if (cases[ci].kernel == 2 &&
        (!__builtin_cpu_supports("avx512f") ||
         !__builtin_cpu_supports("avx512bw")))
      continue;
    if (cases[ci].kernel == 2 && cases[ci].config == &bcf53_config &&
        !__builtin_cpu_supports("avx512vbmi"))
      continue;
    if (cases[ci].kernel == 1 && !__builtin_cpu_supports("avx2"))
      continue;
    if (!bcf_runtime_dispatch_select_for_benchmark(cases[ci].kernel))
      continue;
    const bcf_config_t *cfg = cases[ci].config;
    const uint32_t width = cases[ci].width;
    const uint32_t first = (cfg->minibuckets + cfg->front_capacity + 7u) / 8u;
    bcf_filter_t *filter = bcf_internal_configured_create(cfg, 8u);
    assert(filter != NULL);
    const uint32_t queries[] = {0u, 1u,
                               UINT32_C(1) << (cfg->rem_bits - 1u),
                               (UINT32_C(1) << cfg->rem_bits) - 1u};
    uint32_t checked = 0u;
    for (uint32_t count = 0u; count < cfg->front_capacity; ++count) {
      for (uint32_t shape = 0u; shape <= cfg->minibuckets + 2u; ++shape) {
        uint8_t before[64] = {0};
        uint32_t minis[BCF53_FRONT_CAPACITY];
        for (uint32_t byte = first; byte < 64u; ++byte)
          before[byte] = (uint8_t)(byte * 37u + count * 13u + shape * 71u);
        for (uint32_t i = 0u; i < count; ++i) {
          const uint32_t span = count > 1u ? count - 1u : 1u;
          minis[i] = shape < cfg->minibuckets ? shape
              : shape == cfg->minibuckets
                  ? i * (cfg->minibuckets - 1u) / span
              : shape == cfg->minibuckets + 1u
                  ? i * i * (cfg->minibuckets - 1u) / (span * span)
                  : cfg->minibuckets - 1u -
                        (span - i) * (span - i) * (cfg->minibuckets - 1u) /
                            (span * span);
          oracle_bits_set(before, i + minis[i], 1u, 1u);
          oracle_bits_set(before, first * 8u + i * width * 8u,
                          width * 8u, queries[(i + shape) % 4u]);
        }
        for (uint32_t mini = 0u; mini < cfg->minibuckets; ++mini) {
          uint32_t start = 0u;
          while (start < count && minis[start] < mini)
            ++start;
          if (cases[ci].append)
            while (start < count && minis[start] == mini)
              ++start;
          for (size_t qi = 0u; qi < sizeof(queries) / sizeof(queries[0]); ++qi) {
            uint8_t expected[64];
            memcpy(expected, before, sizeof(expected));
            /* Match the existing full-line permutation's inactive suffix;
             * the oracle derives the new unary groups from logical owners. */
            const uint32_t destination = first + start * width;
            memmove(expected + destination + width, before + destination,
                    64u - destination - width);
            oracle_bits_set(expected, destination * 8u, width * 8u, queries[qi]);
            memset(expected, 0, first);
            for (uint32_t i = 0u; i < count; ++i)
              oracle_bits_set(expected, minis[i] + i + (i >= start), 1u, 1u);
            oracle_bits_set(expected, mini + start, 1u, 1u);
            memcpy(filter->front_buckets, before, sizeof(before));
            const uint64_t key = ((uint64_t)mini << cfg->rem_bits) | queries[qi];
            assert(cases[ci].insert(filter, key) == BCF_OK);
            assert(memcmp(filter->front_buckets, expected, sizeof(expected)) == 0);
            ++checked;
          }
        }
      }
    }
    bcf_internal_generation_destroy(filter);
    printf("[BCF%u %s] PASS: %u partial-insert byte-oracle cases\n",
           cfg->minibuckets, cases[ci].isa, checked);
  }
  assert(bcf_runtime_dispatch_select_for_benchmark(saved_kernel));
}

static void test_fixed_avx512_front_replacement_bytes(void) {
  __builtin_cpu_init();
  if (!__builtin_cpu_supports("avx512f") ||
      !__builtin_cpu_supports("avx512bw"))
    return;
  const bcf_config_t *configs[] = {&bcf36_config, &bcf53_config};
  for (size_t c = 0u; c < sizeof(configs) / sizeof(configs[0]); ++c) {
    if (c == 1u && !__builtin_cpu_supports("avx512vbmi"))
      continue;
    bcf_filter_t *filter = bcf_internal_configured_create(configs[c], 8u);
    assert(filter != NULL);
    const uint32_t width = c == 0u ? 2u : 1u;
    const uint32_t first = c == 0u ? 8u : 13u;
    const uint32_t capacity = configs[c]->front_capacity;
    const uint32_t values[] = {0u, 1u, c == 0u ? 32768u : 128u,
                              c == 0u ? 65535u : 255u};
    uint32_t checked = 0u;
    for (uint32_t removed = 0u; removed < capacity; ++removed)
      for (uint32_t inserted = 0u; inserted < capacity; ++inserted)
        for (uint32_t pattern = 0u; pattern < 8u; ++pattern)
          for (size_t v = 0u; v < sizeof(values) / sizeof(values[0]); ++v) {
            uint8_t before[64], expected[64];
            /* Arbitrary metadata/payload bytes test the entire image frame,
             * independently of legal unary shapes tested by orchestration.
             * Every removal/insertion order, including equality, is covered. */
            for (uint32_t b = 0u; b < sizeof(before); ++b)
              before[b] = (uint8_t)(37u * b + 71u * pattern + removed);
            memcpy(expected, before, sizeof(expected));
            const uint32_t from = first + removed * width;
            memmove(expected + from, expected + from + width,
                    sizeof(expected) - from - width);
            const uint32_t to = first + inserted * width;
            memmove(expected + to + width, expected + to,
                    sizeof(expected) - to - width);
            expected[to] = (uint8_t)values[v];
            if (width == 2u)
              expected[to + 1u] = (uint8_t)(values[v] >> 8u);
            memcpy(filter->front_buckets, before, sizeof(before));
            if (c == 0u)
              bcf36_front_replace_payload_avx512(filter, 0u, removed,
                                                  inserted, values[v]);
            else
              bcf53_front_replace_payload_avx512(filter, 0u, removed,
                                                  inserted, values[v]);
            assert(memcmp(filter->front_buckets, expected, sizeof(expected)) ==
                   0);
            if (inserted <= removed) {
              memcpy(filter->front_buckets, before, sizeof(before));
              if (c == 0u)
                bcf36_replace_insert_avx512(filter->front_buckets, inserted,
                                            removed, values[v]);
              else
                bcf53_replace_insert_avx512(filter->front_buckets, inserted,
                                            removed, values[v]);
              assert(memcmp(filter->front_buckets, expected, sizeof(expected)) == 0);
              ++checked;
            }
            ++checked;
          }
    bcf_internal_generation_destroy(filter);
    printf("[BCF%u AVX-512] PASS: %u front-replacement byte-oracle cases\n",
           configs[c]->minibuckets, checked);
  }
}

static void test_bcf53_avx512bw_without_vbmi_promotion(void) {
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH)
  if (!bcf_test_runtime_dispatch_select_without_avx512vbmi(2))
    return;
  assert(!bcf_runtime_dispatch_has_avx512vbmi());
  bcf_options_t options = BCF_OPTIONS_INIT(8u, 0u);
  struct bcf53_t *filter = bcf53_create(&options, NULL);
  assert(filter != NULL);
  for (uint64_t remainder = 0u; remainder < 60u; ++remainder)
    assert(bcf53_insert(filter, remainder) == BCF_OK);
  assert(bcf53_count(filter) == 60u && bcf53_validate(filter));
  bcf_test_bcf53_vbmi_promotion_calls_reset();
  assert(bcf53_delete(filter, 0u) == BCF_OK);
  assert(bcf53_count(filter) == 59u && bcf53_validate(filter));
  assert(bcf_test_bcf53_vbmi_promotion_calls_get() == 0u);
  bcf53_destroy(filter);
  assert(bcf_test_runtime_dispatch_select(-1));
#endif
}

static void test_bcf52t_partial_payload_selection(void) {
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH)
  static const uint32_t values_to_store[] = {0u, 1u, 128u, 255u};
  static const uint32_t queries[] = {0u, 1u, 128u, 255u, 4u, 127u};
  __builtin_cpu_init();
  if (!__builtin_cpu_supports("avx512f") ||
      !__builtin_cpu_supports("avx512bw") ||
      !__builtin_cpu_supports("bmi2"))
    return;
  for (int kernel = 0; kernel <= 2; ++kernel) {
    if (kernel == 1 && !__builtin_cpu_supports("avx2"))
      continue;
    assert(bcf_test_runtime_dispatch_select(kernel));
    uint32_t checked = 0u;
    for (uint32_t held = 0u; held < 2u; ++held)
      for (uint32_t count = 0u; count < BCF52T_FRONT_CAPACITY; ++count)
        for (uint32_t shape = 0u; shape <= BCF52T_M; ++shape) {
          _Alignas(64) uint8_t before[64] = {0};
          uint32_t minis[BCF52T_FRONT_CAPACITY];
          uint32_t values[BCF52T_FRONT_CAPACITY];
          for (uint32_t byte = 13u; byte < 64u; ++byte)
            before[byte] = (uint8_t)(byte * 37u + count * 13u + shape * 71u);
          for (uint32_t i = 0u; i < count; ++i) {
            minis[i] = shape < BCF52T_M ? shape :
                       count <= 1u ? 0u : i * (BCF52T_M - 1u) / (count - 1u);
            values[i] = values_to_store[(i * 7u + count + shape) & 3u];
            oracle_bits_set(before, i + minis[i], 1u, 1u);
            before[13u + i] = (uint8_t)values[i];
          }
          before[13u + count] = 4u; /* Exact match outside occupancy. */
          before[12u] |= held != 0u ? UINT8_C(0x80) : 0u;
          for (uint32_t mini = 0u; mini < BCF52T_M; ++mini)
            for (size_t q = 0u; q < sizeof(queries) / sizeof(*queries); ++q) {
              const uint32_t r = queries[q];
              uint32_t removed = count;
              for (uint32_t i = 0u; i < count; ++i)
                if (minis[i] == mini && values[i] == r) {
                  removed = i;
                  break;
                }
              uint8_t expected[64];
              _Alignas(64) uint8_t actual[64];
              memcpy(expected, before, sizeof(expected));
              if (removed < count) {
                /* Exact live-suffix semantics also checks the masked T
                 * vector mover across 16-byte lanes, including an empty
                 * suffix; inactive bytes and the held lock must survive. */
                memmove(expected + 13u + removed, before + 14u + removed,
                        count - removed - 1u);
                memset(expected, 0, 13u);
                for (uint32_t i = 0u, j = 0u; i < count; ++i) {
                  if (i != removed)
                    oracle_bits_set(expected, minis[i] + j++, 1u, 1u);
                }
                expected[12u] |= held != 0u ? UINT8_C(0x80) : 0u;
              }
              memcpy(actual, before, sizeof(actual));
              assert(bcf_test_delete_bcf52t_front_selected(actual, mini, r) ==
                     (removed < count));
              assert(memcmp(actual, expected, sizeof(actual)) == 0);
              ++checked;
            }
        }
    printf("[BCF52T kernel=%d] PASS: %u partial-delete/lock byte-oracle cases\n",
           kernel, checked);
  }
  assert(bcf_test_runtime_dispatch_select(-1));
#endif
}
#else
static void test_fixed_avx512_selected_backyard_shift(void) {}
static void test_fixed_vector_partial_payload_selection(void) {}
static void test_fixed_partial_insert_bytes(void) {}
static void test_fixed_avx512_front_replacement_bytes(void) {}
static void test_bcf53_avx512bw_without_vbmi_promotion(void) {}
static void test_bcf52t_partial_payload_selection(void) {}
#endif

static void test_bcf52t_partial_insert_bytes(void) {
  /* Bind the exact two-word writer independently, including noncanonical
   * words, the bit-63 carry and all bits outside its 103-bit field. Native
   * BMI2 qualification must compile the production source for that ISA. */
  uint32_t word_cases = 0u;
  for (uint32_t held = 0u; held < 2u; ++held)
    for (uint32_t position = 0u; position < BCF52T_META_BITS; ++position)
      for (uint32_t sample = 0u; sample < 128u; ++sample) {
        uint8_t original[64], actual[64], expected[64];
        for (uint32_t byte = 0u; byte < sizeof(original); ++byte)
          original[byte] = sample == 0u ? 0u : sample == 1u ? UINT8_MAX
              : (uint8_t)(byte * 73u + sample * 29u + position * 11u);
        original[12u] = (uint8_t)((original[12u] & UINT8_C(0x7f)) |
                                  (held != 0u ? UINT8_C(0x80) : 0u));
        memcpy(actual, original, sizeof(actual));
        memcpy(expected, original, sizeof(expected));
        for (uint32_t bit = position; bit < BCF52T_META_BITS; ++bit)
          oracle_bits_set(expected, bit, 1u, bit == position ? 1u
              : oracle_bits_get(original, bit - 1u, 1u));
        bcf_test_metadata_insert_threaded(actual, BCF52T_META_BITS, position);
        assert(memcmp(actual, expected, sizeof(actual)) == 0);
        ++word_cases;
      }
  printf("[BCF52T] PASS: %u metadata/lock-frame byte-oracle cases\n",
         word_cases);
  const uint32_t remainders[] = {0u, 1u, 128u, 255u};
  uint32_t checked = 0u;
  for (uint32_t held = 0u; held < 2u; ++held)
    for (uint32_t count = 0u; count < BCF52T_FRONT_CAPACITY; ++count)
      for (uint32_t shape = 0u; shape <= BCF52T_M + 2u; ++shape) {
        _Alignas(64) uint8_t before[64] = {0};
        uint32_t minis[BCF52T_FRONT_CAPACITY];
        const uint32_t span = count > 1u ? count - 1u : 1u;
        for (uint32_t byte = 13u; byte < 64u; ++byte)
          before[byte] = (uint8_t)(byte * 37u + count * 13u + shape * 71u);
        for (uint32_t i = 0u; i < count; ++i) {
          minis[i] = shape < BCF52T_M ? shape
              : shape == BCF52T_M ? i * (BCF52T_M - 1u) / span
              : shape == BCF52T_M + 1u
                  ? i * i * (BCF52T_M - 1u) / (span * span)
                  : BCF52T_M - 1u - (span - i) * (span - i) *
                        (BCF52T_M - 1u) / (span * span);
          oracle_bits_set(before, minis[i] + i, 1u, 1u);
        }
        before[12] |= held != 0u ? UINT8_C(0x80) : 0u;
        for (uint32_t mini = 0u; mini < BCF52T_M; ++mini) {
          uint32_t start = 0u;
          while (start < count && minis[start] < mini)
            ++start;
          for (size_t r = 0u; r < sizeof(remainders) / sizeof(*remainders); ++r) {
            uint8_t expected[64];
            _Alignas(64) uint8_t actual[64];
            memcpy(expected, before, sizeof(expected));
            memmove(expected + 14u + start, before + 13u + start,
                    count - start);
            expected[13u + start] = (uint8_t)remainders[r];
            memset(expected, 0, 13u);
            for (uint32_t i = 0u; i < count; ++i)
              oracle_bits_set(expected, minis[i] + i + (i >= start), 1u, 1u);
            oracle_bits_set(expected, mini + start, 1u, 1u);
            expected[12] |= held != 0u ? UINT8_C(0x80) : 0u;
            memcpy(actual, before, sizeof(actual));
            const mini_insert_result_t result =
                bcf_test_insert_bcf52t_front_scalar(actual, mini,
                                                    remainders[r], count);
            assert(result.evict_m == -1);
            assert(memcmp(actual, expected, sizeof(actual)) == 0);
            ++checked;
          }
        }
      }
  printf("[BCF52T] PASS: %u partial-insert/lock byte-oracle cases\n", checked);
}

static uint32_t oracle_x_length_bits(uint32_t expansion_level) {
  return expansion_level < 2u ? expansion_level : 2u;
}

static bool oracle_x_metadata_extent(const bcf_x_test_layout_t *layout,
                                     const uint8_t bucket[64],
                                     uint32_t *lengths, uint32_t *count) {
  uint32_t usable = layout->geometry.concurrent ? 511u : 512u;
  uint32_t zeros = 0u, ones = 0u, bit = 0u;
  while (bit < usable && zeros < layout->geometry.minibuckets) {
    if (oracle_bits_get(bucket, bit, 1u) != 0u)
      ones++;
    else
      zeros++;
    bit++;
  }
  if (zeros != layout->geometry.minibuckets || ones > 64u)
    return false;
  *lengths = bit;
  *count = ones;
  return true;
}

static bool oracle_x_owner(const bcf_x_test_layout_t *layout, uint32_t back,
                           uint32_t crumb, uint32_t *owner) {
  uint32_t found = 0u, candidate = 0u;
  for (uint32_t front = 0u; front < layout->front_count; ++front) {
    uint32_t q = front >> 3u;
    uint32_t digit = front & 7u;
    uint32_t buckets[2] = {q, (q >> 3u) + digit * (layout->back_scale + 1u)};
    uint32_t crumbs[2] = {digit << 1u, ((q & 7u) << 1u) | 1u};
    for (uint32_t choice = 0u; choice < 2u; ++choice)
      if (buckets[choice] == back && crumbs[choice] == crumb) {
        candidate = front;
        found++;
      }
  }
  if (found != 1u)
    return false;
  *owner = candidate;
  return true;
}

static bool oracle_x_encode(const bcf_x_test_layout_t *layout, uint32_t front,
                            const bcf_x_record_t *record,
                            uint64_t *fingerprint) {
  const uint32_t level = layout->expansion_level;
  const uint32_t remainder_bits = layout->geometry.base_remainder_bits;
  if (front >= layout->front_count ||
      record->minibucket >= layout->geometry.minibuckets ||
      record->length > level || level >= remainder_bits)
    return false;
  uint64_t transformed =
      (uint64_t)front * layout->geometry.minibuckets + record->minibucket;
  uint64_t level_mask = level == 0u ? 0u : (UINT64_C(1) << level) - 1u;
  uint64_t borrowed = transformed & level_mask;
  uint64_t base_ordinal = transformed >> level;
  uint64_t base_front = base_ordinal / layout->geometry.minibuckets;
  uint64_t base_minibucket = base_ordinal % layout->geometry.minibuckets;
  if (base_front >= layout->base_front_count ||
      record->extension >= (UINT32_C(1) << record->length))
    return false;
  uint64_t front_quotient =
      base_front + (uint64_t)layout->base_front_count * record->extension;
  uint64_t quotient =
      front_quotient * layout->geometry.minibuckets + base_minibucket;
  uint32_t low_bits = remainder_bits - level;
  if (record->low_remainder >= (UINT32_C(1) << low_bits) ||
      quotient > (UINT64_MAX >> remainder_bits))
    return false;
  *fingerprint = (quotient << remainder_bits) | (borrowed << low_bits) |
                 record->low_remainder;
  return true;
}

typedef struct {
  bcf_x_record_t records[64];
  uint64_t canonical[64];
  uint32_t count;
} oracle_x_bucket_t;

static bool oracle_x_pair_less(const bcf_x_record_t *left,
                               const bcf_x_record_t *right) {
  return left->minibucket < right->minibucket ||
         (left->minibucket == right->minibucket &&
          left->low_remainder < right->low_remainder);
}

/* Clean-room encoder for test fixtures. It follows unary quotient metadata,
 * the level-dependent retained-X length codes, and packed payloads; it
 * deliberately calls none of the production bucket writers. */
static bool oracle_x_encode_bucket(const bcf_x_test_layout_t *layout,
                                   bool backyard,
                                   const bcf_x_record_t *input,
                                   uint32_t count, uint8_t bucket[64]) {
  if (count > 64u)
    return false;
  bcf_x_record_t records[64];
  memcpy(records, input, count * sizeof(*records));
  for (uint32_t i = 1u; i < count; ++i) {
    bcf_x_record_t value = records[i];
    uint32_t position = i;
    while (position != 0u &&
           oracle_x_pair_less(&value, &records[position - 1u])) {
      records[position] = records[position - 1u];
      --position;
    }
    records[position] = value;
  }
  const uint32_t usable = layout->geometry.concurrent ? 511u : 512u;
  const uint32_t length_bits =
      oracle_x_length_bits(layout->expansion_level);
  const uint32_t low_bits =
      layout->geometry.base_remainder_bits - layout->expansion_level;
  uint32_t payload =
      layout->geometry.minibuckets + count + length_bits * count;
  for (uint32_t i = 0u; i < count; ++i) {
    uint32_t width = low_bits + records[i].length + (backyard ? 4u : 0u);
    if (records[i].minibucket >= layout->geometry.minibuckets ||
        records[i].length > layout->expansion_level ||
        records[i].low_remainder >= (UINT32_C(1) << low_bits) ||
        records[i].extension >= (UINT32_C(1) << records[i].length) ||
        (backyard && records[i].crumb >= 16u) || payload + width > usable)
      return false;
    payload += width;
  }
  memset(bucket, 0, 64u);
  const uint32_t lengths = layout->geometry.minibuckets + count;
  payload = lengths + length_bits * count;
  for (uint32_t i = 0u; i < count; ++i) {
    oracle_bits_set(bucket, records[i].minibucket + i, 1u, 1u);
    if (length_bits != 0u)
      oracle_bits_set(bucket, lengths + length_bits * i, length_bits,
                      records[i].length);
    uint32_t packed = records[i].low_remainder |
                      (records[i].extension << low_bits);
    if (backyard)
      packed |= records[i].crumb << (low_bits + records[i].length);
    uint32_t width =
        low_bits + records[i].length + (backyard ? 4u : 0u);
    oracle_bits_set(bucket, payload, width, packed);
    payload += width;
  }
  return true;
}

/* The clean-room encoder above is stable for equal structural pairs. Pick
 * the first eligible pair minimum independently from its input records;
 * retained length/extension identity must not replace that precedence. */
static void test_variable_x_promotion_private_minimum(void) {
  uint64_t state = UINT64_C(0xda985791);
  for (uint32_t profile = 0u; profile < 3u; ++profile) {
    bcf_x_test_layout_t layout = {0};
    assert(bcf_x_geometry((bcf_x_profile_t)profile, &layout.geometry));
    for (uint32_t level = 0u; level <= 3u; ++level) {
      layout.expansion_level = level;
      for (uint32_t fixture = 0u; fixture < 260u; ++fixture) {
        const uint32_t count = fixture % 65u;
        const uint32_t length_bits = oracle_x_length_bits(level);
        uint32_t used = layout.geometry.minibuckets + count + count * length_bits;
        bcf_x_record_t records[64];
        for (uint32_t i = 0u; i < count; ++i) {
          state ^= state << 13u;
          state ^= state >> 7u;
          state ^= state << 17u;
          const uint32_t length = fixture % 4u == 0u ? 0u
              : fixture % 4u == 1u ? level : (uint32_t)(state % (level + 1u));
          records[i] = (bcf_x_record_t){
              .minibucket = fixture % 5u == 0u ? 0u
                  : fixture % 5u == 1u ? layout.geometry.minibuckets - 1u
                  : i * layout.geometry.minibuckets / (count == 0u ? 1u : count),
              .low_remainder = (uint32_t)((state >> 8u) % 7u),
              .extension = (uint32_t)(state >> 16u) & ((1u << length) - 1u),
              .length = length,
              .crumb = (uint32_t)(state >> 24u) & 15u,
          };
          used += layout.geometry.base_remainder_bits - level + length + 4u;
        }
        if (used > (layout.geometry.concurrent ? 511u : 512u))
          continue;
        uint8_t image[64], original[64];
        assert(oracle_x_encode_bucket(&layout, true, records, count, image));
        for (uint32_t bit = used; bit < 512u; ++bit)
          oracle_bits_set(image, bit, 1u, (bit + fixture) & 1u);
        memcpy(original, image, sizeof(original));
        for (uint32_t crumb = 0u; crumb < 16u; ++crumb) {
          for (uint32_t bound_case = 0u; bound_case < 3u; ++bound_case) {
            const uint32_t upper = bound_case == 0u ? 0u
                : bound_case == 1u ? layout.geometry.minibuckets / 2u
                : layout.geometry.minibuckets - 1u;
            bcf_x_record_t expected, actual;
            memset(&expected, 0xa5, sizeof(expected));
            actual = expected;
            bool found = false;
            for (uint32_t i = 0u; i < count; ++i) {
              if (records[i].crumb == crumb && records[i].minibucket <= upper &&
                  (!found || oracle_x_pair_less(&records[i], &expected))) {
                expected = records[i];
                found = true;
              }
            }
            assert(bcf_x_test_promotion_minimum_private(
                       image, &layout.geometry, level, crumb, upper, &actual) ==
                   found);
            assert(memcmp(&actual, &expected, sizeof(actual)) == 0);
            assert(memcmp(image, original, sizeof(original)) == 0);
          }
        }
      }
      uint8_t invalid[64];
      memset(invalid, 255, sizeof(invalid));
      bcf_x_record_t sentinel, actual;
      memset(&sentinel, 0xa5, sizeof(sentinel));
      actual = sentinel;
      assert(!bcf_x_test_promotion_minimum_private(
          invalid, &layout.geometry, level, 0u, 0u, &actual));
      assert(memcmp(&actual, &sentinel, sizeof(actual)) == 0);
    }
  }
}

static bool oracle_x_parse_bucket(const bcf_x_test_layout_t *layout,
                                  bool backyard, uint32_t bucket_index,
                                  const uint8_t bucket[64],
                                  oracle_x_bucket_t *decoded) {
  const uint32_t usable = layout->geometry.concurrent ? 511u : 512u;
  const uint32_t length_bits =
      oracle_x_length_bits(layout->expansion_level);
  uint8_t minibuckets[64];
  uint32_t count = 0u, lengths = 0u;
  *decoded = (oracle_x_bucket_t){0};
  if (layout->geometry.concurrent && (bucket[63] & UINT8_C(0x80)) != 0u)
    return false;
  if (!oracle_x_metadata_extent(layout, bucket, &lengths, &count))
    return false;
  uint32_t record_count = 0u, minibucket = 0u;
  for (uint32_t bit = 0u; bit < lengths; ++bit) {
    if (oracle_bits_get(bucket, bit, 1u) != 0u)
      minibuckets[record_count++] = (uint8_t)minibucket;
    else
      minibucket++;
  }
  assert(record_count == count);
  uint32_t payload = lengths + count * length_bits;
  if (payload > usable)
    return false;
  const uint32_t low_bits =
      layout->geometry.base_remainder_bits - layout->expansion_level;
  for (uint32_t i = 0u; i < count; ++i) {
    uint32_t length = length_bits == 0u
                          ? 0u
                          : oracle_bits_get(bucket, lengths + i * length_bits,
                                            length_bits);
    uint32_t width = low_bits + length + (backyard ? 4u : 0u);
    if (length > layout->expansion_level || payload + width > usable)
      return false;
    uint32_t packed = oracle_bits_get(bucket, payload, width);
    bcf_x_record_t parsed_record = {
        .minibucket = minibuckets[i],
        .low_remainder = packed & ((UINT32_C(1) << low_bits) - 1u),
        .extension = (packed >> low_bits) & ((UINT32_C(1) << length) - 1u),
        .length = length,
        .crumb = backyard ? packed >> (low_bits + length) : 0u,
    };
    uint32_t front = bucket_index;
    if (backyard &&
        !oracle_x_owner(layout, bucket_index, parsed_record.crumb, &front))
      return false;
    uint64_t canonical;
    if (!oracle_x_encode(layout, front, &parsed_record, &canonical))
      return false;
    decoded->records[i] = parsed_record;
    decoded->canonical[i] = canonical;
    payload += width;
  }
  decoded->count = count;
  return true;
}

typedef struct {
  bcf_x_record_t records[65];
  uint32_t count;
} oracle_x_records_t;

static bool oracle_x_match(const bcf_x_record_t *record,
                           const bcf_x_record_t *query, bool backyard) {
  uint32_t mask = record->length == 0u
                      ? 0u
                      : (UINT32_C(1) << record->length) - 1u;
  return record->minibucket == query->minibucket &&
         record->low_remainder == query->low_remainder &&
         (!backyard || record->crumb == query->crumb) &&
         record->extension == (query->extension & mask);
}

static bool oracle_x_load_records(const bcf_x_table_t *table,
                                  const bcf_x_test_layout_t *layout,
                                  bool backyard, uint32_t index,
                                  oracle_x_records_t *records) {
  uint8_t image[64];
  oracle_x_bucket_t decoded;
  if (!bcf_x_test_copy_bucket(table, backyard, index, image) ||
      !oracle_x_parse_bucket(layout, backyard, index, image, &decoded))
    return false;
  records->count = decoded.count;
  memcpy(records->records, decoded.records,
         decoded.count * sizeof(decoded.records[0]));
  return true;
}

static void oracle_x_map_back(const bcf_x_test_layout_t *layout,
                              uint32_t front, uint32_t buckets[2],
                              uint32_t crumbs[2]) {
  uint32_t q = front >> 3u;
  uint32_t digit = front & 7u;
  buckets[0] = q;
  buckets[1] = (q >> 3u) + digit * (layout->back_scale + 1u);
  crumbs[0] = digit << 1u;
  crumbs[1] = ((q & 7u) << 1u) | 1u;
  assert(buckets[0] < layout->back_count &&
         buckets[1] < layout->back_count);
}

static void test_x_backyard_inverse(void) {
  static const bcf_x_profile_t profiles[] = {BCF_X_PROFILE_53,
                                             BCF_X_PROFILE_36,
                                             BCF_X_PROFILE_52T};
  static const uint32_t base_fronts[] = {1u, 7u, 8u, 9u, 63u, 64u, 65u};
  for (size_t p = 0u; p < sizeof(profiles) / sizeof(profiles[0]); ++p) {
    bcf_x_geometry_t geometry;
    assert(bcf_x_geometry(profiles[p], &geometry));
    for (size_t n = 0u; n < sizeof(base_fronts) / sizeof(base_fronts[0]); ++n) {
      for (uint32_t level = 0u; level <= geometry.maximum_x; ++level) {
        bcf_x_table_t *table = bcf_x_table_create(profiles[p], base_fronts[n],
                                                   level);
        bcf_x_test_layout_t layout;
        assert(table != NULL && bcf_x_test_layout(table, &layout));
        for (uint32_t front = 0u; front < layout.front_count; ++front) {
          uint32_t buckets[2], crumbs[2];
          oracle_x_map_back(&layout, front, buckets, crumbs);
          for (uint32_t choice = 0u; choice < 2u; ++choice) {
            uint32_t recovered = UINT32_MAX;
            assert(bcf_x_test_backyard_to_front(table, buckets[choice],
                                                crumbs[choice], &recovered));
            assert(recovered == front);
          }
        }
        uint32_t unused = 0u;
        assert(!bcf_x_test_backyard_to_front(table, layout.back_count, 0u,
                                             &unused));
        assert(!bcf_x_test_backyard_to_front(table, 0u, 16u, &unused));
        bcf_x_table_destroy(table);
      }
    }
  }
}

/* Independent record-array counterpart of compact bucket insertion. It uses
 * the clean-room encoder above solely as a physical-fit predicate. */
static bool oracle_x_insert_record(const bcf_x_test_layout_t *layout,
                                   bool backyard,
                                   oracle_x_records_t *records,
                                   const bcf_x_record_t *incoming,
                                   bool *evicted,
                                   bcf_x_record_t *evicted_record) {
  if (records->count == 64u)
    return false;
  records->records[records->count++] = *incoming;
  uint8_t image[64];
  if (oracle_x_encode_bucket(layout, backyard, records->records,
                             records->count, image)) {
    *evicted = false;
    return true;
  }

  uint32_t maximum = 0u;
  for (uint32_t i = 1u; i < records->count; ++i)
    if (oracle_x_pair_less(&records->records[maximum], &records->records[i]))
      maximum = i;
  *evicted_record = records->records[maximum];
  memmove(&records->records[maximum], &records->records[maximum + 1u],
          (records->count - maximum - 1u) * sizeof(records->records[0]));
  --records->count;
  *evicted = true;
  return oracle_x_encode_bucket(layout, backyard, records->records,
                                records->count, image);
}

static bool oracle_x_pair_equal(const bcf_x_record_t *left,
                                const bcf_x_record_t *right) {
  return !oracle_x_pair_less(left, right) &&
         !oracle_x_pair_less(right, left);
}

static void oracle_x_remove_index(oracle_x_records_t *records,
                                  uint32_t index) {
  assert(records != NULL && index < records->count);
  memmove(&records->records[index], &records->records[index + 1u],
          (size_t)(records->count - index - 1u) *
              sizeof(records->records[0]));
  --records->count;
}

static bool oracle_x_append(oracle_x_records_t *records,
                            const bcf_x_record_t *record) {
  if (records->count == 64u)
    return false;
  records->records[records->count++] = *record;
  return true;
}

static bool oracle_x_records_fit(const bcf_x_test_layout_t *layout,
                                 bool backyard,
                                 const oracle_x_records_t *records) {
  uint8_t encoded[64];
  return oracle_x_encode_bucket(layout, backyard, records->records,
                                records->count, encoded);
}

/* Normalize independently from the production planner.  Tied records with
 * the same structural pair can have different retained widths, so a physical
 * first match is not a placement rule.  Stage every width-distinct promotion
 * and eviction alternative with the clean-room encoder as the sole bit-budget
 * predicate.  Aliased choices share one staged image throughout the search. */
static bool oracle_x_normalize(const bcf_x_test_layout_t *layout,
                               oracle_x_records_t *front,
                               oracle_x_records_t backs[2], bool aliased,
                               const uint32_t crumbs[2]) {
  const uint32_t image_for_choice[2] = {0u, aliased ? 0u : 1u};
  const uint32_t total = front->count + backs[0].count +
                         (aliased ? 0u : backs[1].count);
  /* A promotion decreases backyard occupancy or an exchange decreases the
   * finite front/back inversion relation. This bound is deliberately much
   * larger than the local record population, but keeps a broken oracle from
   * turning randomized tests into an unbounded loop. */
  const uint32_t max_steps = total * total + total + 1u;

  for (uint32_t step = 0u; step < max_steps; ++step) {
    if (front->count == 0u)
      return true;

    uint32_t maximum_index = 0u;
    for (uint32_t i = 1u; i < front->count; ++i)
      if (oracle_x_pair_less(&front->records[maximum_index],
                             &front->records[i]))
        maximum_index = i;
    const bcf_x_record_t maximum = front->records[maximum_index];

    bool found_minimum = false;
    bcf_x_record_t minimum = {0};
    for (uint32_t choice = 0u; choice < 2u; ++choice) {
      const oracle_x_records_t *back = &backs[image_for_choice[choice]];
      for (uint32_t i = 0u; i < back->count; ++i) {
        const bcf_x_record_t *record = &back->records[i];
        if (record->crumb == crumbs[choice] &&
            (!found_minimum || oracle_x_pair_less(record, &minimum))) {
          minimum = *record;
          found_minimum = true;
        }
      }
    }
    if (!found_minimum || !oracle_x_pair_less(&minimum, &maximum))
      return true;

    bool transitioned = false;

    /* A one-way promotion needs no destination backyard. Prefer the longest
     * feasible tied minimum, then the first logical CRUMB choice, matching
     * the documented policy without using production selection helpers. */
    for (uint32_t reverse = layout->expansion_level + 1u;
         reverse != 0u && !transitioned; --reverse) {
      const uint32_t length = reverse - 1u;
      for (uint32_t source = 0u; source < 2u && !transitioned; ++source) {
        const uint32_t source_image = image_for_choice[source];
        for (uint32_t index = 0u;
             index < backs[source_image].count && !transitioned; ++index) {
          const bcf_x_record_t promotion = backs[source_image].records[index];
          if (promotion.crumb != crumbs[source] || promotion.length != length ||
              !oracle_x_pair_equal(&promotion, &minimum))
            continue;
          oracle_x_records_t front_trial = *front;
          oracle_x_records_t back_trial[2] = {backs[0], backs[1]};
          oracle_x_remove_index(&back_trial[source_image], index);
          bcf_x_record_t front_record = promotion;
          front_record.crumb = 0u;
          if (!oracle_x_append(&front_trial, &front_record) ||
              !oracle_x_records_fit(layout, false, &front_trial))
            continue;
          *front = front_trial;
          backs[0] = back_trial[0];
          backs[1] = back_trial[1];
          transitioned = true;
        }
      }
    }
    if (transitioned)
      continue;

    /* No one-way promotion fits. Try every width-distinct tied promotion and
     * maximum victim. The displaced victim may return to the source only
     * after its promoted record has released that source's staged budget. */
    for (uint32_t promoted_reverse = layout->expansion_level + 1u;
         promoted_reverse != 0u && !transitioned; --promoted_reverse) {
      const uint32_t promoted_length = promoted_reverse - 1u;
      for (uint32_t source = 0u; source < 2u && !transitioned; ++source) {
        const uint32_t source_image = image_for_choice[source];
        for (uint32_t promoted_index = 0u;
             promoted_index < backs[source_image].count && !transitioned;
             ++promoted_index) {
          const bcf_x_record_t promotion =
              backs[source_image].records[promoted_index];
          if (promotion.crumb != crumbs[source] ||
              promotion.length != promoted_length ||
              !oracle_x_pair_equal(&promotion, &minimum))
            continue;

          oracle_x_records_t source_removed[2] = {backs[0], backs[1]};
          oracle_x_remove_index(&source_removed[source_image], promoted_index);
          for (uint32_t victim_length = 0u;
               victim_length <= layout->expansion_level && !transitioned;
               ++victim_length) {
            for (uint32_t victim_index = 0u;
                 victim_index < front->count && !transitioned; ++victim_index) {
              const bcf_x_record_t victim = front->records[victim_index];
              if (victim.length != victim_length ||
                  !oracle_x_pair_equal(&victim, &maximum))
                continue;
              oracle_x_records_t front_trial = *front;
              oracle_x_records_t back_trial[2] = {source_removed[0],
                                                  source_removed[1]};
              oracle_x_remove_index(&front_trial, victim_index);
              bcf_x_record_t front_record = promotion;
              front_record.crumb = 0u;
              if (!oracle_x_append(&front_trial, &front_record) ||
                  !oracle_x_records_fit(layout, false, &front_trial))
                continue;
              for (uint32_t attempt = 0u; attempt < 2u && !transitioned;
                   ++attempt) {
                const uint32_t destination =
                    attempt == 0u ? source : source ^ 1u;
                const uint32_t destination_image =
                    image_for_choice[destination];
                oracle_x_records_t destination_trial[2] = {
                    back_trial[0], back_trial[1]};
                bcf_x_record_t overflow = victim;
                overflow.crumb = crumbs[destination];
                if (!oracle_x_append(&destination_trial[destination_image],
                                     &overflow) ||
                    !oracle_x_records_fit(layout, true,
                                          &destination_trial[destination_image]))
                  continue;
                *front = front_trial;
                backs[0] = destination_trial[0];
                backs[1] = destination_trial[1];
                transitioned = true;
              }
            }
          }
        }
      }
    }
    if (!transitioned)
      return false;
  }
  return false;
}

static bool oracle_x_try_insert_length(const bcf_x_table_t *table,
                                       const bcf_x_test_layout_t *layout,
                                       uint64_t key, uint32_t length) {
  uint32_t front_index;
  bcf_x_record_t incoming;
  if (!oracle_x_decode_key(layout, key, length, &front_index, &incoming))
    return false;
  oracle_x_records_t front;
  if (!oracle_x_load_records(table, layout, false, front_index, &front))
    return false;
  if (front.count < layout->geometry.front_capacity) {
    bool evicted = false;
    bcf_x_record_t ignored;
    return oracle_x_insert_record(layout, false, &front, &incoming, &evicted,
                                  &ignored) &&
           !evicted;
  }

  uint32_t buckets[2], crumbs[2];
  oracle_x_map_back(layout, front_index, buckets, crumbs);
  oracle_x_records_t backs[2] = {0};
  const bool aliased = buckets[0] == buckets[1];
  if (!oracle_x_load_records(table, layout, true, buckets[0], &backs[0]) ||
      (!aliased &&
       !oracle_x_load_records(table, layout, true, buckets[1], &backs[1])))
    return false;
  if (aliased)
    backs[1] = backs[0];

  /* Decide the full-front overflow independently of the production bucket
   * helper. A physical representative of the maximum pair is not unique:
   * every tied resident and the incoming copy are eligible. Placement is
   * feasible when any such victim leaves an encodable front and fits either
   * of its CRUMB destinations. */
  oracle_x_records_t combined = front;
  if (combined.count == 64u)
    return false;
  combined.records[combined.count++] = incoming;
  uint8_t encoded[64];
  bool front_evicted =
      !oracle_x_encode_bucket(layout, false, combined.records, combined.count,
                              encoded);
  bcf_x_record_t overflow = {0};
  if (!front_evicted) {
    front = combined;
  } else {
    uint32_t maximum = 0u;
    for (uint32_t i = 1u; i < combined.count; ++i)
      if (oracle_x_pair_less(&combined.records[maximum],
                             &combined.records[i]))
        maximum = i;
    const uint32_t first = backs[0].count < backs[1].count ? 0u : 1u;
    for (uint32_t victim = 0u; victim < combined.count; ++victim) {
      if (oracle_x_pair_less(&combined.records[victim],
                             &combined.records[maximum]) ||
          oracle_x_pair_less(&combined.records[maximum],
                             &combined.records[victim]))
        continue;
      oracle_x_records_t front_trial = combined;
      overflow = front_trial.records[victim];
      memmove(&front_trial.records[victim], &front_trial.records[victim + 1u],
              (front_trial.count - victim - 1u) *
                  sizeof(front_trial.records[0]));
      --front_trial.count;
      if (!oracle_x_encode_bucket(layout, false, front_trial.records,
                                  front_trial.count, encoded))
        continue;
      for (uint32_t attempt = 0u; attempt < 2u; ++attempt) {
        const uint32_t choice = attempt == 0u ? first : first ^ 1u;
        oracle_x_records_t trial = backs[choice];
        if (trial.count == 64u)
          continue;
        bcf_x_record_t backyard_record = overflow;
        backyard_record.crumb = crumbs[choice];
        trial.records[trial.count++] = backyard_record;
        if (oracle_x_encode_bucket(layout, true, trial.records, trial.count,
                                   encoded))
          return true;
      }
    }
    return false;
  }

  return !front_evicted &&
         oracle_x_normalize(layout, &front, backs, aliased, crumbs);
}

static bool oracle_x_predict_insert(const bcf_x_table_t *table, uint64_t key,
                                    uint32_t *selected_length) {
  bcf_x_test_layout_t layout;
  if (!bcf_x_test_layout(table, &layout))
    return false;
  for (uint32_t length = layout.expansion_level;; --length) {
    if (oracle_x_try_insert_length(table, &layout, key, length)) {
      *selected_length = length;
      return true;
    }
    if (length == 0u)
      return false;
  }
}

static bool oracle_x_predict_delete(const bcf_x_table_t *table, uint64_t key,
                                    uint64_t *canonical,
                                    uint32_t *removed_length) {
  bcf_x_test_layout_t layout;
  uint32_t front_index;
  bcf_x_record_t query;
  if (!bcf_x_test_layout(table, &layout) ||
      !oracle_x_decode_key(&layout, key, layout.expansion_level, &front_index,
                           &query))
    return false;
  uint32_t buckets[2] = {front_index, 0u}, crumbs[2] = {0u, 0u};
  oracle_x_map_back(&layout, front_index, buckets, crumbs);
  bool found = false;
  bcf_x_record_t best = {0};
  for (uint32_t location = 0u; location < 3u; ++location) {
    bool backyard = location != 0u;
    uint32_t choice = location - (backyard ? 1u : 0u);
    oracle_x_records_t records;
    if (!oracle_x_load_records(table, &layout, backyard,
                               backyard ? buckets[choice] : front_index,
                               &records))
      return false;
    if (backyard)
      query.crumb = crumbs[choice];
    uint32_t selected = UINT32_MAX;
    for (uint32_t i = 0u; i < records.count; ++i)
      if (oracle_x_match(&records.records[i], &query, backyard) &&
          (selected == UINT32_MAX ||
           records.records[i].length > records.records[selected].length))
        selected = i;
    if (selected != UINT32_MAX &&
        (!found || records.records[selected].length > best.length)) {
      best = records.records[selected];
      found = true;
    }
  }
  if (!found || !oracle_x_encode(&layout, front_index, &best, canonical))
    return false;
  *removed_length = best.length;
  return true;
}

static bool take_independent_x_snapshot(const bcf_x_table_t *table,
                                        x_snapshot_t *snapshot) {
  bcf_x_test_layout_t layout;
  typedef struct {
    uint32_t count;
    bool has_maximum;
    bcf_x_record_t maximum;
  } front_summary_t;
  front_summary_t *fronts = NULL;
  *snapshot = (x_snapshot_t){0};
  if (!bcf_x_test_layout(table, &layout))
    return false;
  fronts = calloc(layout.front_count, sizeof(*fronts));
  if (fronts == NULL)
    return false;

  for (uint32_t index = 0u; index < layout.front_count; ++index) {
    uint8_t bucket[64];
    oracle_x_bucket_t decoded;
    if (!bcf_x_test_copy_bucket(table, false, index, bucket) ||
        !oracle_x_parse_bucket(&layout, false, index, bucket, &decoded))
      goto invalid;
    fronts[index].count = decoded.count;
    for (uint32_t record = 0u; record < decoded.count; ++record) {
      if (!fronts[index].has_maximum ||
          oracle_x_pair_less(&fronts[index].maximum,
                             &decoded.records[record])) {
        fronts[index].maximum = decoded.records[record];
        fronts[index].has_maximum = true;
      }
      if (!snapshot_x_record(decoded.canonical[record],
                             decoded.records[record].length, snapshot))
        goto invalid;
    }
  }

  for (uint32_t index = 0u; index < layout.back_count; ++index) {
    uint8_t bucket[64];
    oracle_x_bucket_t decoded;
    if (!bcf_x_test_copy_bucket(table, true, index, bucket) ||
        !oracle_x_parse_bucket(&layout, true, index, bucket, &decoded))
      goto invalid;
    for (uint32_t record = 0u; record < decoded.count; ++record) {
      uint32_t owner;
      if (!oracle_x_owner(&layout, index, decoded.records[record].crumb,
                          &owner) ||
          owner >= layout.front_count ||
          fronts[owner].count < layout.front_capacity ||
          !fronts[owner].has_maximum ||
          oracle_x_pair_less(&decoded.records[record],
                             &fronts[owner].maximum) ||
          !snapshot_x_record(decoded.canonical[record],
                             decoded.records[record].length, snapshot))
        goto invalid;
    }
  }
  free(fronts);
  if (snapshot->count > 1u)
    qsort(snapshot->records, snapshot->count, sizeof(snapshot->records[0]),
          compare_x_snapshot_record);
  return snapshot->count == layout.count;

invalid:
  free(fronts);
  destroy_x_snapshot(snapshot);
  return false;
}

static bcf_x_table_t *public_x_table(int backend_index, void *filter) {
  if (backend_index == 3)
    return bcf_test_bcf53x_table(filter);
  if (backend_index == 4)
    return bcf_test_bcf36x_table(filter);
  if (backend_index == 5)
    return bcf_test_bcf52tx_table(filter);
  return NULL;
}

static void test_public_alias_multiplicity(void) {
  enum { BASE_FRONTS = 7 };
  for (int backend = 0; backend < 3; ++backend) {
    for (uint32_t level = 0u; level <= 3u; ++level) {
      void *filter = g_backends[backend].create(BASE_FRONTS);
      assert(filter != NULL);
      for (uint32_t depth = 0u; depth < level; ++depth) {
        bcf_err_t error = BCF_ERR_INTEGRITY;
        void *next = g_backends[backend].expand(filter, &error);
        assert(next != NULL && error == BCF_OK);
        g_backends[backend].destroy(filter);
        filter = next;
      }
      const uint64_t period =
          ((uint64_t)BASE_FRONTS * g_backends[backend].cfg.minibuckets)
          << g_backends[backend].cfg.rem_bits;
      const uint64_t base = UINT64_C(0x35a);
      size_t aliases = g_backends[backend].cfg.front_capacity + 4u;
      for (size_t i = 0u; i < aliases; ++i) {
        uint64_t key = base + period * (i + 1u);
        assert(g_backends[backend].insert(filter, key) == BCF_OK);
        assert(g_backends[backend].lookup(filter, base));
        assert(g_backends[backend].count(filter) == i + 1u);
      }
      ectx_t contents = {0};
      assert(g_backends[backend].enumerate(filter, enum_cb, &contents) ==
             BCF_OK);
      assert(contents.n == aliases);
      uint64_t canonical =
          canonical_of(&g_backends[backend].cfg, BASE_FRONTS, base);
      for (size_t i = 0u; i < contents.n; ++i)
        assert(contents.buf[i] == canonical);
      free(contents.buf);
      for (size_t i = 0u; i < aliases; ++i) {
        uint64_t representative = base + period * (aliases - i);
        assert(g_backends[backend].delete_one(filter, representative) ==
               BCF_OK);
        assert(g_backends[backend].count(filter) == aliases - i - 1u);
        if (i + 1u != aliases)
          assert(g_backends[backend].lookup(filter, base));
      }
      assert(!g_backends[backend].lookup(filter, base));
      assert(backend_deep_valid(&g_backends[backend], filter));
      g_backends[backend].destroy(filter);
    }
  }

  /* Exercise prefix ambiguity through the public whole-table operations. */
  for (int backend = 3; backend < NUM_BACKENDS; ++backend) {
    void *filter = g_backends[backend].create(1u);
    assert(filter != NULL);
    for (uint32_t depth = 0u; depth < 3u; ++depth) {
      bcf_err_t error = BCF_ERR_INTEGRITY;
      void *next = g_backends[backend].expand(filter, &error);
      assert(next != NULL && error == BCF_OK);
      g_backends[backend].destroy(filter);
      filter = next;
    }
    bcf_x_table_t *table = public_x_table(backend, filter);
    bcf_x_test_layout_t layout;
    assert(table != NULL && bcf_x_test_layout(table, &layout));
    const uint32_t extension = 5u;
    uint64_t query = 0u;
    for (uint32_t length = 0u; length <= 3u; ++length) {
      bcf_x_decoded_t decoded = {
          .front_bucket = 0u,
          .minibucket = 7u,
          .low_remainder = 3u,
          .extension = extension & ((1u << length) - 1u),
          .length = length,
      };
      uint64_t key;
      assert(bcf_x_encode(&layout.geometry, 1u, 3u, &decoded, &key));
      assert(bcf_x_table_insert(table, key, length) == BCF_OK);
      if (length == 3u)
        query = key;
    }
    assert(g_backends[backend].lookup(filter, query));
    for (int expected = 3; expected >= 0; --expected) {
      assert(g_backends[backend].delete_one(filter, query) == BCF_OK);
      x_snapshot_t snapshot = {0};
      take_x_snapshot(public_x_table(backend, filter), &snapshot);
      assert(snapshot.count == (size_t)expected);
      for (size_t i = 0u; i < snapshot.count; ++i)
        assert(snapshot.records[i].length < (uint32_t)expected);
      destroy_x_snapshot(&snapshot);
    }
    assert(!g_backends[backend].lookup(filter, query));
    assert(g_backends[backend].count(filter) == 0u);
    assert(backend_deep_valid(&g_backends[backend], filter));

    assert(g_backends[backend].reset(filter) == BCF_OK);
    size_t aliases = 0u;
    bcf_x_test_events_reset();
    for (; aliases < 256u; ++aliases) {
      size_t i = aliases;
      uint32_t length = (uint32_t)i & 3u;
      bcf_x_decoded_t decoded = {
          .front_bucket = 0u,
          .minibucket = 7u,
          .low_remainder = 3u,
          .extension = extension & ((1u << length) - 1u),
          .length = length,
      };
      uint64_t key;
      assert(bcf_x_encode(&layout.geometry, 1u, 3u, &decoded, &key));
      assert(bcf_x_table_insert(table, key, length) == BCF_OK);
      bcf_x_test_events_t observed = bcf_x_test_events_get();
      if (observed.backyard_insert[0] + observed.backyard_insert[1] != 0u) {
        ++aliases;
        break;
      }
    }
    assert(aliases < 256u);
    for (size_t extra = 0u; extra < 4u; ++extra, ++aliases) {
      uint32_t length = (uint32_t)aliases & 3u;
      bcf_x_decoded_t decoded = {
          .front_bucket = 0u,
          .minibucket = 7u,
          .low_remainder = 3u,
          .extension = extension & ((1u << length) - 1u),
          .length = length,
      };
      uint64_t key;
      assert(bcf_x_encode(&layout.geometry, 1u, 3u, &decoded, &key));
      assert(bcf_x_table_insert(table, key, length) == BCF_OK);
    }
    bcf_x_test_events_t events = bcf_x_test_events_get();
    assert(events.backyard_insert[0] + events.backyard_insert[1] != 0u);
    assert(g_backends[backend].count(filter) == aliases);
    assert(g_backends[backend].lookup(filter, query));
    for (size_t i = 0u; i < aliases; ++i) {
      assert(g_backends[backend].delete_one(filter, query) == BCF_OK);
      assert(g_backends[backend].count(filter) == aliases - i - 1u);
      if (i + 1u != aliases)
        assert(g_backends[backend].lookup(filter, query));
    }
    events = bcf_x_test_events_get();
    assert(events.promotion[0] + events.promotion[1] != 0u);
    assert(!g_backends[backend].lookup(filter, query));
    assert(backend_deep_valid(&g_backends[backend], filter));
    g_backends[backend].destroy(filter);
  }
}

static bool equal_x_snapshots(const x_snapshot_t *left,
                              const x_snapshot_t *right) {
  return left->count == right->count &&
         (left->count == 0u ||
          memcmp(left->records, right->records,
                 left->count * sizeof(*left->records)) == 0);
}

static void sort_x_snapshot(x_snapshot_t *snapshot) {
  if (snapshot->count > 1u)
    qsort(snapshot->records, snapshot->count, sizeof(snapshot->records[0]),
          compare_x_snapshot_record);
}

typedef struct {
  bcf_x_profile_t profile;
  uint32_t front_records;
  uint32_t front_length_sum;
  uint32_t front_bits;
  uint32_t back_records;
  uint32_t back_length_sum;
  uint32_t back_bits;
} x_full_budget_tie_case_t;

static void x_full_budget_fill(bcf_x_record_t *records, uint32_t count,
                               uint32_t length_sum, uint32_t minibucket,
                               uint32_t crumb) {
  assert(length_sum <= 3u * count);
  for (uint32_t i = 0u; i < count; ++i) {
    const uint32_t length = length_sum < 3u ? length_sum : 3u;
    records[i] = (bcf_x_record_t){
        .minibucket = minibucket,
        .low_remainder = 0u,
        .extension = length == 0u ? 0u : (UINT32_C(1) << length) - 1u,
        .length = length,
        .crumb = crumb,
    };
    length_sum -= length;
  }
  assert(length_sum == 0u);
}

static uint32_t x_full_budget_used_bits(const bcf_x_test_layout_t *layout,
                                        bool backyard,
                                        const bcf_x_record_t *records,
                                        uint32_t count) {
  uint32_t used = layout->geometry.minibuckets;
  const uint32_t length_bits = oracle_x_length_bits(layout->expansion_level);
  const uint32_t low_bits =
      layout->geometry.base_remainder_bits - layout->expansion_level;
  for (uint32_t i = 0u; i < count; ++i) {
    assert(records[i].length <= layout->expansion_level);
    used += 1u + length_bits + low_bits + records[i].length +
            (backyard ? 4u : 0u);
  }
  return used;
}

static void x_full_budget_seed_count(bcf_x_table_t *table,
                                    const bcf_x_test_layout_t *layout,
                                    uint32_t count) {
  const uint32_t low_mask =
      (UINT32_C(1) <<
       (layout->geometry.base_remainder_bits - layout->expansion_level)) -
      1u;
  for (uint32_t i = 0u; i < count; ++i) {
    bcf_x_decoded_t decoded = {
        .front_bucket = i % layout->front_count,
        .minibucket = (i / layout->front_count) % layout->geometry.minibuckets,
        .low_remainder = i & low_mask,
        .extension = 0u,
        .length = 0u,
    };
    uint64_t key = 0u;
    assert(bcf_x_encode(&layout->geometry, layout->base_front_count,
                        layout->expansion_level, &decoded, &key));
    assert(bcf_x_table_insert(table, key, 0u) == BCF_OK);
  }
}

static uint32_t x_full_budget_target_front(const bcf_x_test_layout_t *layout,
                                            bool aliased,
                                            uint32_t buckets[2],
                                            uint32_t crumbs[2]) {
  for (uint32_t front = 0u; front < layout->front_count; ++front) {
    oracle_x_map_back(layout, front, buckets, crumbs);
    if ((buckets[0] == buckets[1]) == aliased)
      return front;
  }
  assert(false && "requested CRUMB topology is unavailable");
  return 0u;
}

/* Exercise physical fit above the guaranteed front count, then the first
 * nonfit, using independent encoding and placement oracles. */
static void test_variable_x_prepared_physical_fit(void) {
  static const bcf_x_profile_t profiles[] = {
      BCF_X_PROFILE_53, BCF_X_PROFILE_36, BCF_X_PROFILE_52T};
  typedef bcf_err_t (*insert_fn)(bcf_x_table_t *, uint64_t, uint32_t *);
  static const insert_fn insertions[] = {
      bcf_x_table_insert_dynamic_53_with_info,
      bcf_x_table_insert_dynamic_36_with_info,
      bcf_x_table_insert_dynamic_52t_with_info};
  for (size_t p = 0u; p < sizeof(profiles) / sizeof(profiles[0]); ++p) {
    for (uint32_t level = 1u; level <= 3u; ++level) {
      for (uint32_t topology = 0u; topology < 2u; ++topology) {
        bcf_x_table_t *table = bcf_x_table_create(
            profiles[p], topology == 0u ? 1u : 7u, level);
        bcf_x_test_layout_t layout;
        assert(table != NULL && bcf_x_test_layout(table, &layout));
        uint32_t buckets[2], crumbs[2];
        const uint32_t owner = x_full_budget_target_front(
            &layout, topology == 0u, buckets, crumbs);
        x_full_budget_seed_count(table, &layout, layout.front_capacity);
        uint8_t empty[64] = {0}, image[64];
        for (uint32_t i = 0u; i < layout.front_count; ++i)
          assert(bcf_x_test_replace_bucket(table, false, i, empty));
        for (uint32_t i = 0u; i < layout.back_count; ++i)
          assert(bcf_x_test_replace_bucket(table, true, i, empty));

        /* X0 records leave room above the maximum-width guaranteed count.
         * The independent encoder decides where physical fit actually ends. */
        bcf_x_record_t records[64] = {{0}};
        uint32_t count = layout.front_capacity;
        assert(oracle_x_encode_bucket(&layout, false, records, count, image));
        assert(bcf_x_test_replace_bucket(table, false, owner, image));
        assert(bcf_x_table_validate(table));
        const bcf_x_record_t incoming = {
            .minibucket = layout.geometry.minibuckets - 1u,
            .low_remainder = 0u,
            .extension = (UINT32_C(1) << level) - 1u,
            .length = level};
        uint64_t key = 0u;
        assert(oracle_x_encode(&layout, owner, &incoming, &key));
        uint32_t fits = 0u;
        while (count < 64u) {
          records[count] = incoming;
          if (!oracle_x_encode_bucket(&layout, false, records, count + 1u,
                                       image))
            break;
          uint32_t predicted = UINT32_MAX, selected = UINT32_MAX;
          assert(oracle_x_predict_insert(table, key, &predicted));
          assert(predicted == level);
          assert(insertions[p](table, key, &selected) == BCF_OK);
          assert(selected == level);
          ++count;
          ++fits;
          uint8_t actual[64];
          assert(bcf_x_test_copy_bucket(table, false, owner, actual));
          assert(memcmp(actual, image, sizeof(image)) == 0);
          for (uint32_t i = 0u; i < layout.back_count; ++i) {
            assert(bcf_x_test_copy_bucket(table, true, i, actual));
            assert(memcmp(actual, empty, sizeof(empty)) == 0);
          }
          assert(bcf_x_table_count(table) == count);
          assert(bcf_x_table_validate(table));
        }
        assert(fits != 0u);

        /* The next maximum-width record does not fit the front. Ordinary
         * overflow/width planning must resume without losing an occurrence. */
        uint32_t predicted = UINT32_MAX, selected = UINT32_MAX;
        assert(oracle_x_predict_insert(table, key, &predicted));
        assert(insertions[p](table, key, &selected) == BCF_OK);
        assert(selected == predicted);
        assert(bcf_x_table_count(table) == count + 1u);
        assert(bcf_x_table_validate(table));
        x_snapshot_t snapshot = {0};
        assert(take_independent_x_snapshot(table, &snapshot));
        assert(snapshot.count == count + 1u);
        destroy_x_snapshot(&snapshot);
        bcf_x_table_destroy(table);
      }
    }
  }
}

/* Full production-bucket regression for the former physical-order-dependent
 * normalization oracle. The front admits an X3 record, but only exchanging
 * the tied X1 backyard minimum (not its X0 peer) leaves enough space to
 * return the displaced X3. Each profile runs both an aliased and a distinct
 * CRUMB topology. BCF36X preserves the reported 485/510-bit fixture. */
static void test_variable_x_full_budget_tied_normalization_oracle(void) {
  static const x_full_budget_tie_case_t cases[] = {
      {BCF_X_PROFILE_53, 41u, 120u, 501u, 37u, 13u, 510u},
      {BCF_X_PROFILE_36, 25u, 49u, 485u, 22u, 34u, 510u},
      {BCF_X_PROFILE_52T, 41u, 120u, 500u, 37u, 13u, 509u},
  };

  for (size_t ci = 0u; ci < sizeof(cases) / sizeof(cases[0]); ++ci) {
    for (uint32_t topology = 0u; topology < 2u; ++topology) {
      const bool aliased = topology == 0u;
      const uint32_t base_fronts = aliased ? 1u : 7u;
      bcf_x_table_t *table =
          bcf_x_table_create(cases[ci].profile, base_fronts, 3u);
      bcf_x_test_layout_t layout;
      assert(table != NULL && bcf_x_test_layout(table, &layout));
      assert(layout.front_capacity == cases[ci].front_records);

      uint32_t buckets[2], crumbs[2];
      const uint32_t front_index = x_full_budget_target_front(
          &layout, aliased, buckets, crumbs);
      const uint32_t initial_count =
          cases[ci].front_records +
          cases[ci].back_records * (aliased ? 1u : 2u);
      x_full_budget_seed_count(table, &layout, initial_count);

      uint8_t empty[64] = {0};
      for (uint32_t i = 0u; i < layout.front_count; ++i)
        assert(bcf_x_test_replace_bucket(table, false, i, empty));
      for (uint32_t i = 0u; i < layout.back_count; ++i)
        assert(bcf_x_test_replace_bucket(table, true, i, empty));

      bcf_x_record_t front[64] = {{0}};
      bcf_x_record_t back0[64] = {{0}};
      bcf_x_record_t back1[64] = {{0}};
      x_full_budget_fill(front, cases[ci].front_records,
                         cases[ci].front_length_sum, 1u, 0u);
      if (aliased) {
        back0[0] = (bcf_x_record_t){.minibucket = 2u,
                                    .low_remainder = 0u,
                                    .extension = 0u,
                                    .length = 0u,
                                    .crumb = crumbs[0]};
        back0[1] = (bcf_x_record_t){.minibucket = 2u,
                                    .low_remainder = 0u,
                                    .extension = 1u,
                                    .length = 1u,
                                    .crumb = crumbs[1]};
        x_full_budget_fill(back0 + 2u, cases[ci].back_records - 2u,
                           cases[ci].back_length_sum - 1u, 4u, crumbs[0]);
      } else {
        back0[0] = (bcf_x_record_t){.minibucket = 2u,
                                    .low_remainder = 0u,
                                    .extension = 0u,
                                    .length = 0u,
                                    .crumb = crumbs[0]};
        x_full_budget_fill(back0 + 1u, cases[ci].back_records - 1u,
                           cases[ci].back_length_sum, 4u, crumbs[0]);
        back1[0] = (bcf_x_record_t){.minibucket = 2u,
                                    .low_remainder = 0u,
                                    .extension = 1u,
                                    .length = 1u,
                                    .crumb = crumbs[1]};
        x_full_budget_fill(back1 + 1u, cases[ci].back_records - 1u,
                           cases[ci].back_length_sum - 1u, 4u, crumbs[1]);
      }

      assert(x_full_budget_used_bits(&layout, false, front,
                                     cases[ci].front_records) ==
             cases[ci].front_bits);
      assert(x_full_budget_used_bits(&layout, true, back0,
                                     cases[ci].back_records) ==
             cases[ci].back_bits);
      if (!aliased)
        assert(x_full_budget_used_bits(&layout, true, back1,
                                       cases[ci].back_records) ==
               cases[ci].back_bits);

      uint8_t image[64];
      assert(oracle_x_encode_bucket(&layout, false, front,
                                    cases[ci].front_records, image));
      assert(bcf_x_test_replace_bucket(table, false, front_index, image));
      assert(oracle_x_encode_bucket(&layout, true, back0,
                                    cases[ci].back_records, image));
      assert(bcf_x_test_replace_bucket(table, true, buckets[0], image));
      if (!aliased) {
        assert(oracle_x_encode_bucket(&layout, true, back1,
                                      cases[ci].back_records, image));
        assert(bcf_x_test_replace_bucket(table, true, buckets[1], image));
      }
      assert(bcf_x_table_count(table) == initial_count);
      assert(bcf_x_table_validate(table));

      const bcf_x_record_t incoming = {.minibucket = 3u,
                                       .low_remainder = 0u,
                                       .extension = 7u,
                                       .length = 3u};
      uint64_t incoming_key = 0u;
      assert(oracle_x_encode(&layout, front_index, &incoming, &incoming_key));

      x_snapshot_t expected = {0};
      assert(take_independent_x_snapshot(table, &expected));
      uint64_t incoming_canonical = 0u;
      assert(oracle_x_canonical_key(&layout, incoming_key, 3u,
                                    &incoming_canonical));
      assert(snapshot_x_record(incoming_canonical, 3u, &expected));
      sort_x_snapshot(&expected);

      uint32_t oracle_length = UINT32_MAX;
      assert(oracle_x_predict_insert(table, incoming_key, &oracle_length));
      assert(oracle_length == 3u);
      bcf_x_test_events_reset();
      assert(bcf_x_table_insert_dynamic(table, incoming_key) == BCF_OK);
      const bcf_x_test_events_t events = bcf_x_test_events_get();
      assert(events.length_selected[3u] == 1u);
      assert(bcf_x_table_count(table) == initial_count + 1u);
      assert(bcf_x_table_validate(table));

      x_snapshot_t actual = {0};
      assert(take_independent_x_snapshot(table, &actual));
      assert(equal_x_snapshots(&expected, &actual));
      destroy_x_snapshot(&actual);
      destroy_x_snapshot(&expected);
      bcf_x_table_destroy(table);
    }
  }
}

static bool oracle_x_decode_key(const bcf_x_test_layout_t *layout, uint64_t key,
                                uint32_t length, uint32_t *front,
                                bcf_x_record_t *record) {
  const uint32_t r0 = layout->geometry.base_remainder_bits;
  const uint32_t level = layout->expansion_level;
  if (length > level || level >= r0)
    return false;
  uint64_t base_remainder = key & ((UINT64_C(1) << r0) - 1u);
  uint64_t quotient = key >> r0;
  uint64_t front_quotient = quotient / layout->geometry.minibuckets;
  uint64_t base_minibucket = quotient % layout->geometry.minibuckets;
  uint64_t extension_source = front_quotient / layout->base_front_count;
  uint64_t base_front = front_quotient % layout->base_front_count;
  uint64_t transformed =
      ((base_front * layout->geometry.minibuckets + base_minibucket) << level) |
      (base_remainder >> (r0 - level));
  *front = (uint32_t)(transformed / layout->geometry.minibuckets);
  *record = (bcf_x_record_t){
      .minibucket = (uint32_t)(transformed % layout->geometry.minibuckets),
      .low_remainder =
          (uint32_t)(base_remainder & ((UINT64_C(1) << (r0 - level)) - 1u)),
      .extension =
          (uint32_t)(extension_source & ((UINT64_C(1) << length) - 1u)),
      .length = length,
      .crumb = 0u,
  };
  return *front < layout->front_count;
}

static bool oracle_x_canonical_key(const bcf_x_test_layout_t *layout,
                                   uint64_t key, uint32_t length,
                                   uint64_t *canonical) {
  uint32_t front;
  bcf_x_record_t record;
  return oracle_x_decode_key(layout, key, length, &front, &record) &&
         oracle_x_encode(layout, front, &record, canonical);
}

static void x_expected_add_selected(int backend, void *filter, uint64_t key,
                                    const bcf_x_test_events_t *events,
                                    uint32_t selected,
                                    x_snapshot_t *expected) {
  bcf_x_test_layout_t layout;
  assert(bcf_x_test_layout(public_x_table(backend, filter), &layout));
  assert(selected <= layout.expansion_level);
  uint32_t event_selected = UINT32_MAX;
  for (uint32_t length = 0u; length <= 3u; ++length)
    if (events->length_selected[length] != 0u) {
      assert(events->length_selected[length] == 1u &&
             event_selected == UINT32_MAX);
      event_selected = length;
    }
  assert(event_selected == selected);
  uint64_t canonical;
  assert(oracle_x_canonical_key(&layout, key, selected, &canonical));
  assert(snapshot_x_record(canonical, selected, expected));
}

static void x_expected_remove_key(int backend, void *filter, uint64_t key,
                                  const bcf_x_test_events_t *events,
                                  uint64_t removed_fingerprint,
                                  uint32_t removed_length,
                                  x_snapshot_t *expected) {
  bcf_x_test_layout_t layout;
  assert(bcf_x_test_layout(public_x_table(backend, filter), &layout));
  assert(events->delete_events == 1u);
  size_t match = SIZE_MAX;
  for (size_t i = 0u; i < expected->count; ++i) {
    uint64_t canonical;
    assert(oracle_x_canonical_key(&layout, key, expected->records[i].length,
                                  &canonical));
    if (canonical != expected->records[i].fingerprint)
      continue;
    if (expected->records[i].fingerprint == removed_fingerprint &&
        expected->records[i].length == removed_length && match == SIZE_MAX)
      match = i;
  }
  assert(match != SIZE_MAX);
  assert(expected->records[match].fingerprint == events->deleted_fingerprint &&
         expected->records[match].length == events->deleted_length);
  expected->records[match] = expected->records[--expected->count];
}

static bool oracle_x_records_match_query(const bcf_x_record_t *records,
                                         uint32_t count,
                                         const bcf_x_record_t *query) {
  for (uint32_t i = 0u; i < count; ++i)
    if (oracle_x_match(&records[i], query, false))
      return true;
  return false;
}

/* A batch is checked against predicates of accepted raw hashes, not against
 * point lookup or the production CRUMB/tag/decomposition helpers. Varying
 * base geometry, levels and tags couples the batch producer to its consumers.
 * Dispatch changes are quiescent: each table is destroyed before reselection. */
static void test_variable_x_batch_predicates(void) {
  static const uint32_t fronts[] = {1u, 8u, 65u, 257u};
  const int saved_kernel = bcf_runtime_dispatch_get_selected_kernel();
  uint64_t state = UINT64_C(0x798dfa326512);
  for (int kernel = 0; kernel <= 2; ++kernel) {
    if (!bcf_runtime_dispatch_select_for_benchmark(kernel))
      continue;
    for (uint32_t profile = 0u; profile < 3u; ++profile) {
      const uint32_t mini = profile == 0u ? 53u : profile == 1u ? 36u : 52u;
      const uint32_t bits = profile == 1u ? 16u : 8u;
      for (size_t g = 0u; g < sizeof(fronts) / sizeof(*fronts); ++g) {
        const uint64_t domain =
            (uint64_t)fronts[g] * mini * (UINT64_C(1) << bits);
        for (uint32_t level = 0u; level <= 3u; ++level) {
          bcf_x_table_t *table = bcf_x_table_create(
              (bcf_x_profile_t)profile, fronts[g], level);
          assert(table != NULL);
          struct { uint64_t hash; uint32_t tag; } records[192];
          size_t stored = 0u;
          for (uint32_t i = 0u; i < 192u; ++i) {
            state ^= state << 13u;
            state ^= state >> 7u;
            state ^= state << 17u;
            const uint64_t key = i == 0u ? 0u : i == 1u ? UINT64_MAX : state;
            const uint32_t tag = i % (level + 1u);
            const bcf_err_t status = bcf_x_table_insert(table, key, tag);
            assert(status == BCF_OK || status == BCF_ERR_FULL);
            if (status == BCF_OK) {
              records[stored].hash = key;
              records[stored++].tag = tag;
            }
          }
          assert(stored != 0u && bcf_x_table_validate(table));
          bcf_x_test_layout_t layout;
          assert(bcf_x_test_layout(table, &layout));
          const size_t bucket_count = (size_t)layout.front_count + layout.back_count;
          uint8_t *before = malloc(bucket_count * 64u);
          assert(before != NULL);
          for (size_t b = 0u; b < bucket_count; ++b) {
            const bool back = b >= layout.front_count;
            const uint32_t index = (uint32_t)(back ? b - layout.front_count : b);
            assert(bcf_x_test_copy_bucket(table, back, index, before + b * 64u));
          }
          for (size_t n = 1u; n <= 64u; ++n) {
            for (uint32_t shape = 0u; shape < 3u; ++shape) {
              uint64_t keys[64], expected = 0u;
              for (size_t i = 0u; i < n; ++i) {
                state ^= state << 13u;
                state ^= state >> 7u;
                state ^= state << 17u;
                keys[i] = shape == 0u || (shape == 2u && i % 2u == 0u)
                    ? records[(i + shape) % stored].hash
                    : i == 0u ? 0u : i == 1u ? UINT64_MAX : state;
                bool found = false;
                for (size_t r = 0u; r < stored; ++r) {
                  const uint64_t mask = (UINT64_C(1) << records[r].tag) - 1u;
                  found |= keys[i] % domain == records[r].hash % domain &&
                      (((keys[i] / domain) ^ (records[r].hash / domain)) & mask) == 0u;
                }
                if (found)
                  expected |= UINT64_C(1) << i;
              }
              const uint64_t actual = profile == 2u
                  ? bcf_x_table_batch_lookup_52t(table, keys, n)
                  : bcf_x_table_batch_lookup_unlocked(table, keys, n);
              assert(actual == expected);
            }
          }
          assert(bcf_x_table_batch_lookup_unlocked(table, NULL, 0u) == 0u);
          assert(bcf_x_table_batch_lookup_unlocked(table, NULL, 1u) == 0u);
          assert(bcf_x_table_batch_lookup_52t(table, NULL, 0u) == 0u);
          assert(bcf_x_table_batch_lookup_52t(table, NULL, 1u) == 0u);
          uint64_t unused_key = 0u;
          assert(bcf_x_table_batch_lookup_unlocked(table, &unused_key, 0u) == 0u);
          assert(bcf_x_table_batch_lookup_52t(table, &unused_key, 0u) == 0u);
          assert(bcf_x_table_batch_lookup_unlocked(table, &unused_key, 65u) == 0u);
          assert(bcf_x_table_batch_lookup_52t(table, &unused_key, 65u) == 0u);
          for (size_t b = 0u; b < bucket_count; ++b) {
            const bool back = b >= layout.front_count;
            const uint32_t index = (uint32_t)(back ? b - layout.front_count : b);
            uint8_t after[64];
            assert(bcf_x_test_copy_bucket(table, back, index, after));
            assert(memcmp(before + b * 64u, after, sizeof(after)) == 0);
          }
          free(before);
          bcf_x_table_destroy(table);
        }
      }
    }
  }
  assert(bcf_runtime_dispatch_select_for_benchmark(saved_kernel));
}

/* Exhaust the complete level-three canonical query domain for one populated
 * front and its aliased pair of backyard choices.  This couples every
 * minibucket and low-remainder boundary with all extension prefixes instead
 * of testing those dimensions only in separate examples. */
static void test_variable_x_exhaustive_truth_table(void) {
  static const bcf_x_profile_t profiles[] = {BCF_X_PROFILE_53,
                                             BCF_X_PROFILE_36,
                                             BCF_X_PROFILE_52T};
  for (size_t profile = 0u;
       profile < sizeof(profiles) / sizeof(profiles[0]); ++profile) {
    bcf_x_table_t *table = bcf_x_table_create(profiles[profile], 1u, 3u);
    bcf_x_test_layout_t layout;
    assert(table != NULL && bcf_x_test_layout(table, &layout));
    uint32_t front_count = layout.front_capacity;
    bcf_x_record_t front[64], back[8];
    uint32_t low_bits = layout.geometry.base_remainder_bits - 3u;
    uint32_t low_max = (UINT32_C(1) << low_bits) - 1u;
    for (uint32_t i = 0u; i < front_count; ++i) {
      uint32_t length = i & 3u;
      front[i] = (bcf_x_record_t){
          .minibucket =
              (i * (layout.geometry.minibuckets - 3u)) / front_count,
          .low_remainder =
              (uint32_t[]){0u, 1u, low_max - 1u, low_max}[i & 3u],
          .extension = (i * 5u) & ((UINT32_C(1) << length) - 1u),
          .length = length,
      };
    }
    for (uint32_t i = 0u; i < 8u; ++i) {
      uint32_t length = i & 3u;
      back[i] = (bcf_x_record_t){
          .minibucket = layout.geometry.minibuckets - 2u + (i & 1u),
          .low_remainder =
              (uint32_t[]){0u, 1u, low_max - 1u, low_max}[i & 3u],
          .extension = (i * 3u) & ((UINT32_C(1) << length) - 1u),
          .length = length,
          .crumb = i & 1u,
      };
    }

    /* Establish the authoritative count through ordinary operations, then
     * replace every bucket with the independently encoded fixture. */
    bcf_x_decoded_t seed = {.front_bucket = 0u,
                            .minibucket = 0u,
                            .low_remainder = 0u,
                            .extension = 0u,
                            .length = 3u};
    uint64_t seed_key;
    assert(bcf_x_encode(&layout.geometry, 1u, 3u, &seed, &seed_key));
    for (uint32_t i = 0u; i < front_count + 8u; ++i)
      assert(bcf_x_table_insert(table, seed_key, 3u) == BCF_OK);
    uint8_t empty[64] = {0}, image[64];
    for (uint32_t i = 0u; i < layout.front_count; ++i)
      assert(bcf_x_test_replace_bucket(table, false, i, empty));
    for (uint32_t i = 0u; i < layout.back_count; ++i)
      assert(bcf_x_test_replace_bucket(table, true, i, empty));
    assert(oracle_x_encode_bucket(&layout, false, front, front_count, image));
    assert(bcf_x_test_replace_bucket(table, false, 0u, image));
    assert(oracle_x_encode_bucket(&layout, true, back, 8u, image));
    assert(bcf_x_test_replace_bucket(table, true, 0u, image));
    assert(bcf_x_table_validate(table));

    /* Both CRUMB choices map to this physical backyard. A matching second
     * choice still performs the logical first probe, while a matching first
     * choice stops there. Exercise every profile's one-copy alias path
     * without making physical record order part of the contract. */
    {
      uint64_t key;
      bcf_x_test_events_reset();
      assert(oracle_x_encode(&layout, 0u, &back[1], &key));
      const bool found_second =
          profiles[profile] == BCF_X_PROFILE_53
              ? bcf_x_table_lookup_53(table, key)
              : (profiles[profile] == BCF_X_PROFILE_36
                     ? bcf_x_table_lookup_36(table, key)
                     : bcf_x_table_lookup(table, key));
      assert(found_second);
      bcf_x_test_events_t events = bcf_x_test_events_get();
      assert(events.query_back_probe[0] == 1u);
      assert(events.query_back_probe[1] == 1u);
      assert(events.query_back_hit[0] == 0u);
      assert(events.query_back_hit[1] == 1u);
      bcf_lookup_trace_t trace = bcf_x_table_trace_lookup(table, key);
      assert(trace.found && trace.front_bucket_probes == 1u);
      assert(trace.backyard_queries == 2u);
      assert(trace.distinct_backyard_buckets == 1u);

      bcf_x_test_events_reset();
      assert(oracle_x_encode(&layout, 0u, &back[0], &key));
      const bool found_first =
          profiles[profile] == BCF_X_PROFILE_53
              ? bcf_x_table_lookup_53(table, key)
              : (profiles[profile] == BCF_X_PROFILE_36
                     ? bcf_x_table_lookup_36(table, key)
                     : bcf_x_table_lookup(table, key));
      assert(found_first);
      events = bcf_x_test_events_get();
      assert(events.query_back_probe[0] == 1u);
      assert(events.query_back_probe[1] == 0u);
      assert(events.query_back_hit[0] == 1u);
      assert(events.query_back_hit[1] == 0u);
      trace = bcf_x_table_trace_lookup(table, key);
      assert(trace.found && trace.front_bucket_probes == 1u);
      assert(trace.backyard_queries == 1u);
      assert(trace.distinct_backyard_buckets == 1u);
    }

    for (uint32_t minibucket = 0u;
         minibucket < layout.geometry.minibuckets; ++minibucket)
      for (uint32_t remainder = 0u; remainder <= low_max; ++remainder)
        for (uint32_t extension = 0u; extension < 8u; ++extension) {
          bcf_x_record_t query = {.minibucket = minibucket,
                                  .low_remainder = remainder,
                                  .extension = extension,
                                  .length = 3u};
          uint64_t key;
          assert(oracle_x_encode(&layout, 0u, &query, &key));
          bool expected =
              oracle_x_records_match_query(front, front_count, &query) ||
              oracle_x_records_match_query(back, 8u, &query);
          assert(bcf_x_table_lookup(table, key) == expected);
          uint64_t period =
              (uint64_t)layout.geometry.minibuckets
              << layout.geometry.base_remainder_bits;
          if (key <= UINT64_MAX - period * 8u)
            assert(bcf_x_table_lookup(table, key + period * 8u) == expected);
        }

    /* A second-CRUMB match in an aliased physical backyard must not require a
     * separate physical image. The longest-match delete rule still applies
     * before the selected packed record is committed. */
    {
      uint64_t key;
      assert(oracle_x_encode(&layout, 0u, &back[1], &key));
      bcf_x_test_events_reset();
      const bcf_err_t deleted =
          profiles[profile] == BCF_X_PROFILE_53
              ? bcf_x_table_delete_53(table, key)
              : (profiles[profile] == BCF_X_PROFILE_36
                     ? bcf_x_table_delete_36(table, key)
                     : bcf_x_table_delete_52t(table, key));
      assert(deleted == BCF_OK);
      const bcf_x_test_events_t events = bcf_x_test_events_get();
      assert(events.backyard_delete[0] == 0u);
      assert(events.backyard_delete[1] == 1u);
      assert(bcf_x_table_count(table) == (size_t)front_count + 7u);
      assert(bcf_x_table_validate(table));
    }

    /* Deleting from the full front must promote the least record owned by
     * either CRUMB. With one base bucket both choices alias the same physical
     * backyard, exercising the one-pass dual-owner promotion selector. */
    {
      uint64_t key;
      assert(oracle_x_encode(&layout, 0u, &front[0], &key));
      bcf_x_test_events_reset();
      const bcf_err_t deleted =
          profiles[profile] == BCF_X_PROFILE_53
              ? bcf_x_table_delete_53(table, key)
              : (profiles[profile] == BCF_X_PROFILE_36
                     ? bcf_x_table_delete_36(table, key)
                     : bcf_x_table_delete_52t(table, key));
      assert(deleted == BCF_OK);
      const bcf_x_test_events_t events = bcf_x_test_events_get();
      assert(events.promotion[0] + events.promotion[1] == 1u);
      assert(bcf_x_table_count(table) == (size_t)front_count + 6u);
      assert(bcf_x_table_validate(table));
    }
    bcf_x_table_destroy(table);
  }
}

static bool exact_expected_matches(int backend, void *filter,
                                   const bcf_ref_model_t *fixed,
                                   const x_snapshot_t *x_expected) {
  backend_t view = g_backends[backend];
  view.bf = filter;
  if (!view.dynamic_x)
    return fixed != NULL && multiset_matches(&view, fixed, NULL);
  x_snapshot_t actual = {0};
  x_snapshot_t sorted_expected = {0};
  if (x_expected == NULL ||
      !take_independent_x_snapshot(public_x_table(backend, filter), &actual))
    return false;
  sorted_expected.count = sorted_expected.capacity = x_expected->count;
  sorted_expected.records =
      malloc((x_expected->count ? x_expected->count : 1u) *
             sizeof(*sorted_expected.records));
  assert(sorted_expected.records != NULL);
  memcpy(sorted_expected.records, x_expected->records,
         x_expected->count * sizeof(*sorted_expected.records));
  sort_x_snapshot(&sorted_expected);
  bool equal = equal_x_snapshots(&actual, &sorted_expected);
  destroy_x_snapshot(&actual);
  destroy_x_snapshot(&sorted_expected);
  return equal;
}

static void assert_exact_expected(int backend, void *filter,
                                  const bcf_ref_model_t *fixed,
                                  const x_snapshot_t *x_expected) {
  assert(exact_expected_matches(backend, filter, fixed, x_expected));
}

static bool bcrm_equal(const bcf_ref_model_t *left,
                       const bcf_ref_model_t *right) {
  if (left->total != right->total || left->used != right->used)
    return false;
  for (size_t i = 0u; i < left->cap; ++i)
    if (left->slots[i].occupied &&
        bcrm_count(right, left->slots[i].key) != left->slots[i].count)
      return false;
  return true;
}

static void x_length_models_add(int backend, void *filter, uint64_t key,
                                const bcf_x_test_events_t *events,
                                bcf_ref_model_t models[4]) {
  uint32_t selected = UINT32_MAX;
  for (uint32_t length = 0u; length <= 3u; ++length)
    if (events->length_selected[length] != 0u) {
      assert(events->length_selected[length] == 1u && selected == UINT32_MAX);
      selected = length;
    }
  assert(selected != UINT32_MAX);
  bcf_x_test_layout_t layout;
  uint64_t canonical;
  assert(bcf_x_test_layout(public_x_table(backend, filter), &layout));
  assert(oracle_x_canonical_key(&layout, key, selected, &canonical));
  bcrm_insert(&models[selected], canonical);
}

static void x_length_models_delete(const bcf_x_test_events_t *events,
                                   bcf_ref_model_t models[4]) {
  assert(events->delete_events == 1u && events->deleted_length <= 3u);
  assert(bcrm_delete(&models[events->deleted_length],
                     events->deleted_fingerprint));
}

static void assert_x_length_models(int backend, void *filter,
                                   const bcf_ref_model_t expected[4]) {
  x_snapshot_t actual = {0};
  bcf_ref_model_t observed[4];
  assert(take_independent_x_snapshot(public_x_table(backend, filter), &actual));
  for (uint32_t length = 0u; length <= 3u; ++length)
    bcrm_init(&observed[length], expected[length].total + 1u);
  for (size_t i = 0u; i < actual.count; ++i)
    bcrm_insert(&observed[actual.records[i].length],
                actual.records[i].fingerprint);
  for (uint32_t length = 0u; length <= 3u; ++length) {
    assert(bcrm_equal(&observed[length], &expected[length]));
    bcrm_destroy(&observed[length]);
  }
  destroy_x_snapshot(&actual);
}

static void assert_independent_public_x_state(int backend_index, void *filter) {
  bcf_x_table_t *table = public_x_table(backend_index, filter);
  x_snapshot_t production = {0}, independent = {0};
  bcf_x_test_layout_t layout;
  assert(table != NULL);
  assert(bcf_x_test_layout(table, &layout));
  bcf_crumb_geometry_t crumb_geometry;
  assert(bcf_crumb_geometry_for_front_count(8u, layout.front_count,
                                             &crumb_geometry));
  assert(g_backends[backend_index].slot_capacity(filter) ==
         (size_t)layout.front_count * layout.front_capacity +
             crumb_geometry.addressable_back_buckets * layout.back_capacity);
  take_x_snapshot(table, &production);
  assert(take_independent_x_snapshot(table, &independent));
  assert(equal_x_snapshots(&production, &independent));
  destroy_x_snapshot(&production);
  destroy_x_snapshot(&independent);
}

/* Flip every bit in one front and one backyard bucket and require exact
 * agreement between the clean-room table oracle and public validation.
 * Unused trailing bits remain valid because neither format assigns them a
 * canonical value. */
static void test_x_bucket_bit_mutations(int backend, void *filter,
                                        bool backyard, uint32_t bucket_index) {
  bcf_x_table_t *table = public_x_table(backend, filter);
  bcf_x_test_layout_t layout;
  uint8_t saved[64], changed[64];
  size_t accepted_mutations = 0u, rejected_mutations = 0u;
  assert(table != NULL && bcf_x_test_layout(table, &layout));
  assert(bcf_x_test_copy_bucket(table, backyard, bucket_index, saved));
  for (uint32_t bit = 0u; bit < 512u; ++bit) {
    memcpy(changed, saved, sizeof(changed));
    changed[bit >> 3u] ^= (uint8_t)(1u << (bit & 7u));
    assert(bcf_x_test_replace_bucket(table, backyard, bucket_index, changed));
    x_snapshot_t decoded = {0};
    bool independently_valid = take_independent_x_snapshot(table, &decoded);
    destroy_x_snapshot(&decoded);
    bool production_valid = g_backends[backend].validate(filter);
    assert(production_valid == independently_valid);
    accepted_mutations += independently_valid;
    rejected_mutations += !independently_valid;
  }
  assert(accepted_mutations != 0u && rejected_mutations != 0u);
  assert(bcf_x_test_replace_bucket(table, backyard, bucket_index, saved));
  assert(g_backends[backend].validate(filter));
}

static void test_public_x_validation_rejects_corruption(void) {
  /* An orphan CRUMB must not disappear silently during expansion. In
   * particular, BCF52TX's unused cached count cannot guard this transition. */
  for (int backend = 3; backend < NUM_BACKENDS; ++backend) {
    void *filter = g_backends[backend].create(1u);
    assert(filter != NULL);
    assert(g_backends[backend].insert(filter, 1u) == BCF_OK);
    bcf_x_table_t *table = public_x_table(backend, filter);
    bcf_x_test_layout_t layout;
    assert(bcf_x_test_layout(table, &layout));
    uint8_t empty[64] = {0}, back[64] = {0};
    bcf_x_record_t orphan = {
        .minibucket = 0u, .low_remainder = 1u, .crumb = 14u};
    bcf_x_insert_result_t inserted =
        bcf_vx_bucket_insert(back, &layout.geometry, true, 0u, &orphan);
    assert(inserted.inserted && !inserted.evicted);
    assert(bcf_x_test_replace_bucket(table, false, 0u, empty));
    assert(bcf_x_test_replace_bucket(table, true, 0u, back));
    assert(!g_backends[backend].validate(filter));
    assert(g_backends[backend].count(filter) == 1u);
    bcf_err_t error = BCF_OK;
    void *expanded = g_backends[backend].expand(filter, &error);
    assert(expanded == NULL && error == BCF_ERR_INTEGRITY);
    size_t enumerated = 0u;
    assert(g_backends[backend].enumerate(filter, count_public_x_fingerprint,
                                         &enumerated) == BCF_ERR_INTEGRITY);
    assert(enumerated == 0u);
    void *other = g_backends[backend].create(1u);
    assert(other != NULL);
    assert(g_backends[backend].insert(other, 7u) == BCF_OK);
    assert(g_backends[backend].merge(filter, other, &error) == NULL);
    assert(error == BCF_ERR_INTEGRITY);
    error = BCF_OK;
    assert(g_backends[backend].merge(other, filter, &error) == NULL);
    assert(error == BCF_ERR_INTEGRITY);
    error = BCF_OK;
    assert(bcf_x_table_merge(table, public_x_table(backend, other), &error) == NULL);
    assert(error == BCF_ERR_INTEGRITY);
    assert(g_backends[backend].count(other) == 1u);
    assert(g_backends[backend].lookup(other, 7u));
    assert(g_backends[backend].validate(other));
    g_backends[backend].destroy(other);
    uint8_t after[64];
    assert(bcf_x_test_copy_bucket(table, false, 0u, after));
    assert(memcmp(after, empty, sizeof(after)) == 0);
    assert(bcf_x_test_copy_bucket(table, true, 0u, after));
    assert(memcmp(after, back, sizeof(after)) == 0);
    g_backends[backend].destroy(filter);
  }
  for (int backend = 3; backend < NUM_BACKENDS; ++backend) {
    void *filter = g_backends[backend].create(2u);
    assert(filter != NULL);
    for (uint32_t level = 0u; level < 2u; ++level) {
      bcf_err_t error = BCF_ERR_INTEGRITY;
      void *next = g_backends[backend].expand(filter, &error);
      assert(next != NULL && error == BCF_OK);
      g_backends[backend].destroy(filter);
      filter = next;
    }
    bcf_x_table_t *table = public_x_table(backend, filter);
    bcf_x_test_layout_t layout;
    assert(table != NULL && bcf_x_test_layout(table, &layout));
    for (uint64_t ordinal = 1u; ordinal < 4096u; ++ordinal) {
      bcf_x_decoded_t decoded = {
          .front_bucket = 0u,
          .minibucket = (uint32_t)(ordinal % layout.geometry.minibuckets),
          .low_remainder =
              (uint32_t)((ordinal / layout.geometry.minibuckets) &
                         ((UINT64_C(1) << layout.geometry.base_remainder_bits) -
                          1u)),
          .extension = 0u,
          .length = 0u,
      };
      uint64_t key;
      assert(bcf_x_encode(&layout.geometry, 2u, 0u, &decoded, &key));
      bcf_err_t status = g_backends[backend].insert(filter, key);
      assert(status == BCF_OK || status == BCF_ERR_FULL);
      if (status == BCF_ERR_FULL)
        break;
    }
    assert(g_backends[backend].validate(filter));

    uint32_t occupied_back = UINT32_MAX;
    uint8_t saved_back[64];
    for (uint32_t index = 0u; index < layout.back_count; ++index) {
      uint32_t back_lengths, back_count;
      assert(bcf_x_test_copy_bucket(table, true, index, saved_back));
      if (oracle_x_metadata_extent(&layout, saved_back, &back_lengths,
                                   &back_count) &&
          back_count != 0u) {
        occupied_back = index;
        break;
      }
    }
    assert(occupied_back != UINT32_MAX);

    uint8_t saved[64], corrupt[64];
    assert(bcf_x_test_copy_bucket(table, false, 0u, saved));
    uint32_t lengths, count;
    assert(oracle_x_metadata_extent(&layout, saved, &lengths, &count));
    assert(count != 0u);

    /* Level two permits X0..X2, so the 2-bit code 3 is malformed. */
    memcpy(corrupt, saved, sizeof(corrupt));
    oracle_bits_set(corrupt, lengths, 2u, 3u);
    assert(bcf_x_test_replace_bucket(table, false, 0u, corrupt));
    assert(!g_backends[backend].validate(filter));
    assert(bcf_x_test_replace_bucket(table, false, 0u, saved));
    assert(g_backends[backend].validate(filter));

    /* No final unary delimiter: a defensive parser must reject the bucket. */
    memcpy(corrupt, saved, sizeof(corrupt));
    memset(corrupt, 0xff, layout.geometry.concurrent ? 63u : 64u);
    uint32_t checked_lengths = UINT32_MAX, checked_count = UINT32_MAX;
    assert(!bcf_x_test_metadata_extent(corrupt, layout.geometry.minibuckets,
                                       &checked_lengths, &checked_count));
    assert(checked_lengths == 0u && checked_count == 0u);
    assert(bcf_x_test_replace_bucket(table, false, 0u, corrupt));
    assert(!g_backends[backend].validate(filter));
    /* Expansion must report malformed table-owned metadata as integrity, and
     * it must not modify the source while abandoning the destination. */
    bcf_err_t expand_error = BCF_OK;
    void *expanded = g_backends[backend].expand(filter, &expand_error);
    assert(expanded == NULL && expand_error == BCF_ERR_INTEGRITY);
    uint8_t after_expand[64];
    assert(bcf_x_test_copy_bucket(table, false, 0u, after_expand));
    assert(memcmp(after_expand, corrupt, sizeof(after_expand)) == 0);
    assert(bcf_x_test_replace_bucket(table, false, 0u, saved));
    assert(g_backends[backend].validate(filter));

    if (layout.geometry.concurrent) {
      memcpy(corrupt, saved, sizeof(corrupt));
      corrupt[63] |= UINT8_C(0x80);
      assert(bcf_x_test_replace_bucket(table, false, 0u, corrupt));
      assert(!g_backends[backend].validate(filter));
      assert(bcf_x_test_replace_bucket(table, false, 0u, saved));
      assert(g_backends[backend].validate(filter));
    }

    /* Backyard parsing is independently defensive as well. */
    memcpy(corrupt, saved_back, sizeof(corrupt));
    memset(corrupt, 0xff, layout.geometry.concurrent ? 63u : 64u);
    if (layout.geometry.concurrent)
      corrupt[63] = 0u;
    assert(bcf_x_test_replace_bucket(table, true, occupied_back, corrupt));
    assert(!g_backends[backend].validate(filter));
    assert(bcf_x_test_replace_bucket(table, true, occupied_back, saved_back));
    assert(g_backends[backend].validate(filter));

    if (layout.geometry.concurrent) {
      memcpy(corrupt, saved_back, sizeof(corrupt));
      corrupt[63] |= UINT8_C(0x80);
      assert(bcf_x_test_replace_bucket(table, true, occupied_back, corrupt));
      assert(!g_backends[backend].validate(filter));
      assert(bcf_x_test_replace_bucket(table, true, occupied_back, saved_back));
      assert(g_backends[backend].validate(filter));
    }

    /* Every backyard record in this fixture belongs to front zero. Move one
     * front record to front one, preserving the global record count while
     * making the backyard owner non-full. */
    uint8_t saved_owner[64], saved_other[64], moved_owner[64], moved_other[64];
    assert(bcf_x_test_copy_bucket(table, false, 0u, saved_owner));
    oracle_x_bucket_t owner_bucket;
    assert(oracle_x_parse_bucket(&layout, false, 0u, saved_owner,
                                 &owner_bucket));
    assert(owner_bucket.count != 0u);
    uint32_t other_index = UINT32_MAX;
    bool moved = false;
    /* Records have variable widths, so find an actually representable target
     * rather than assuming the next front has enough remaining bit budget. */
    for (uint32_t target = 1u; target < layout.front_count && !moved;
         ++target) {
      oracle_x_bucket_t other_bucket;
      assert(bcf_x_test_copy_bucket(table, false, target, saved_other));
      assert(oracle_x_parse_bucket(&layout, false, target, saved_other,
                                   &other_bucket));
      for (uint32_t source = 0u;
           source < owner_bucket.count && !moved; ++source) {
        oracle_x_bucket_t reduced_owner = owner_bucket;
        bcf_x_record_t removed_owner = reduced_owner.records[source];
        memmove(&reduced_owner.records[source],
                &reduced_owner.records[source + 1u],
                (reduced_owner.count - source - 1u) *
                    sizeof(reduced_owner.records[0]));
        --reduced_owner.count;
        removed_owner.crumb = 0u;
        oracle_x_bucket_t extended_other = other_bucket;
        extended_other.records[extended_other.count++] = removed_owner;
        if (!oracle_x_encode_bucket(&layout, false, reduced_owner.records,
                                    reduced_owner.count, moved_owner) ||
            !oracle_x_encode_bucket(&layout, false, extended_other.records,
                                    extended_other.count, moved_other))
          continue;
        other_index = target;
        moved = true;
      }
    }
    assert(moved && other_index != UINT32_MAX);
    assert(bcf_x_test_replace_bucket(table, false, 0u, moved_owner));
    assert(bcf_x_test_replace_bucket(table, false, other_index, moved_other));
    assert(!g_backends[backend].validate(filter));
    assert(bcf_x_test_replace_bucket(table, false, 0u, saved_owner));
    assert(bcf_x_test_replace_bucket(table, false, other_index, saved_other));
    assert(g_backends[backend].validate(filter));

    /* Re-encode an otherwise valid backyard with alternative CRUMBs. At
     * least one representable token cannot own this finite geometry. */
    bcf_x_record_t records[64];
    uint32_t record_count = 0u;
    assert(bcf_vx_bucket_enumerate(saved_back, &layout.geometry, true,
                                   layout.expansion_level, records, 64u,
                                   &record_count));
    assert(record_count != 0u);
    /* Preserve a completely well-formed backyard bucket and its count while
     * moving one record below its full owner's retained maximum. This paired
     * field mutation isolates the semantic prefix rule from parser errors. */
    bcf_x_record_t original_record = records[0];
    records[0].minibucket = 0u;
    records[0].low_remainder = 0u;
    assert(oracle_x_encode_bucket(&layout, true, records, record_count,
                                  corrupt));
    assert(bcf_x_test_replace_bucket(table, true, occupied_back, corrupt));
    x_snapshot_t prefix_snapshot = {0};
    assert(!take_independent_x_snapshot(table, &prefix_snapshot));
    destroy_x_snapshot(&prefix_snapshot);
    assert(!g_backends[backend].validate(filter));
    records[0] = original_record;
    assert(bcf_x_test_replace_bucket(table, true, occupied_back, saved_back));
    assert(g_backends[backend].validate(filter));

    bool rejected_owner = false;
    uint32_t original_crumb = records[0].crumb;
    for (uint32_t crumb = 0u; crumb < 16u && !rejected_owner; ++crumb) {
      if (crumb == original_crumb)
        continue;
      records[0].crumb = crumb;
      assert(oracle_x_encode_bucket(&layout, true, records, record_count,
                                    corrupt));
      assert(bcf_x_test_replace_bucket(table, true, occupied_back, corrupt));
      rejected_owner = !g_backends[backend].validate(filter);
    }
    records[0].crumb = original_crumb;
    assert(rejected_owner);
    assert(bcf_x_test_replace_bucket(table, true, occupied_back, saved_back));
    assert(g_backends[backend].validate(filter));
    test_x_bucket_bit_mutations(backend, filter, false, 0u);
    test_x_bucket_bit_mutations(backend, filter, true, occupied_back);
    g_backends[backend].destroy(filter);
  }
}

static void test_x_validation_level_matrix(void) {
  for (int backend = 3; backend < NUM_BACKENDS; ++backend) {
    for (uint32_t level = 0u; level <= 3u; ++level) {
      void *filter = create_at_level(backend, 2u, level);
      bcf_x_table_t *table = public_x_table(backend, filter);
      bcf_x_test_layout_t layout;
      assert(table != NULL && bcf_x_test_layout(table, &layout));

      /* An empty bucket distinguishes semantically ignored trailing bits from
       * metadata, count, and lock mutations. */
      test_x_bucket_bit_mutations(backend, filter, false, 0u);

      uint32_t occupied_back = UINT32_MAX;
      for (uint64_t ordinal = 0u;
           ordinal < 4096u && occupied_back == UINT32_MAX; ++ordinal) {
        uint32_t low_bits =
            layout.geometry.base_remainder_bits - layout.expansion_level;
        bcf_x_decoded_t decoded = {
            .front_bucket = 0u,
            .minibucket = (uint32_t)(ordinal % layout.geometry.minibuckets),
            .low_remainder =
                (uint32_t)((ordinal / layout.geometry.minibuckets) &
                           ((UINT64_C(1) << low_bits) - 1u)),
            .extension =
                level == 0u ? 0u : (uint32_t)(ordinal & ((1u << level) - 1u)),
            .length = level,
        };
        uint64_t key;
        assert(bcf_x_encode(&layout.geometry, layout.base_front_count, level,
                            &decoded, &key));
        bcf_err_t status = g_backends[backend].insert(filter, key);
        assert(status == BCF_OK || status == BCF_ERR_FULL);
        for (uint32_t back = 0u; back < layout.back_count; ++back) {
          uint8_t bytes[64];
          uint32_t lengths, count;
          assert(bcf_x_test_copy_bucket(table, true, back, bytes));
          if (oracle_x_metadata_extent(&layout, bytes, &lengths, &count) &&
              count != 0u) {
            occupied_back = back;
            break;
          }
        }
      }
      assert(occupied_back != UINT32_MAX);
      uint8_t back_bytes[64];
      oracle_x_bucket_t back_records;
      assert(bcf_x_test_copy_bucket(table, true, occupied_back, back_bytes));
      assert(oracle_x_parse_bucket(&layout, true, occupied_back, back_bytes,
                                   &back_records));
      assert(back_records.count != 0u);
      uint32_t owner;
      assert(oracle_x_owner(&layout, occupied_back,
                            back_records.records[0].crumb, &owner));
      assert(owner < layout.front_count);
      assert(g_backends[backend].validate(filter));
      assert_independent_public_x_state(backend, filter);
      test_x_bucket_bit_mutations(backend, filter, false, owner);
      test_x_bucket_bit_mutations(backend, filter, true, occupied_back);
      g_backends[backend].destroy(filter);
    }
  }
}

static bool x_key_is_unique_for_snapshot(const bcf_x_test_layout_t *layout,
                                         const x_snapshot_t *expected,
                                         uint64_t key) {
  for (size_t i = 0u; i < expected->count; ++i) {
    uint64_t canonical;
    if (!oracle_x_canonical_key(layout, key, expected->records[i].length,
                                &canonical) ||
        canonical == expected->records[i].fingerprint)
      return false;
  }
  return true;
}

/* Exact mutation oracle for variable-X filters.  Production enumeration is
 * checked against a separate raw-byte parser, while the expected multiset is
 * derived from input keys and the selected retained length. */
static void test_variable_x_independent_mutation_oracle(void) {
  static const uint32_t fronts[] = {1u, 7u, 8u, 9u, 63u, 64u, 65u};
  const uint64_t saved_rng = g_rng;
  for (int backend = 3; backend < NUM_BACKENDS; ++backend) {
    for (size_t f = 0u; f < sizeof(fronts) / sizeof(fronts[0]); ++f) {
      for (uint32_t level = 0u; level <= 3u; ++level) {
        void *filter = g_backends[backend].create(fronts[f]);
        assert(filter != NULL);
        for (uint32_t depth = 0u; depth < level; ++depth) {
          bcf_err_t error = BCF_ERR_INTEGRITY;
          void *next = g_backends[backend].expand(filter, &error);
          assert(next != NULL && error == BCF_OK);
          g_backends[backend].destroy(filter);
          filter = next;
        }
        bcf_x_table_t *table = public_x_table(backend, filter);
        bcf_x_test_layout_t layout;
        assert(bcf_x_test_layout(table, &layout));
        x_snapshot_t expected = {0};
        uint64_t live[96];
        size_t live_count = 0u;
        g_rng = saved_rng ^ ((uint64_t)backend << 56u) ^
                ((uint64_t)fronts[f] << 32u) ^ level;
        for (uint32_t operation = 0u; operation < 192u; ++operation) {
          if (live_count == 0u || (live_count < 80u && rnd_below(100u) < 60u)) {
            uint64_t key;
            do {
              key = rnd();
            } while (!x_key_is_unique_for_snapshot(&layout, &expected, key));
            uint32_t predicted_length = 0u;
            bool predicted_fit =
                oracle_x_predict_insert(table, key, &predicted_length);
            bcf_x_test_events_reset();
            bcf_err_t status = g_backends[backend].insert(filter, key);
            bcf_x_test_events_t events = bcf_x_test_events_get();
            if (status == BCF_OK) {
              assert(predicted_fit);
              x_expected_add_selected(backend, filter, key, &events,
                                      predicted_length,
                                      &expected);
              live[live_count++] = key;
            } else {
              assert(status == BCF_ERR_FULL && !predicted_fit);
            }
          } else {
            size_t victim = rnd_below((uint32_t)live_count);
            uint64_t key = live[victim];
            uint64_t removed_fingerprint;
            uint32_t removed_length;
            assert(oracle_x_predict_delete(table, key, &removed_fingerprint,
                                           &removed_length));
            bcf_x_test_events_reset();
            assert(g_backends[backend].delete_one(filter, key) == BCF_OK);
            bcf_x_test_events_t events = bcf_x_test_events_get();
            x_expected_remove_key(backend, filter, key, &events,
                                  removed_fingerprint, removed_length,
                                  &expected);
            live[victim] = live[--live_count];
          }
          sort_x_snapshot(&expected);
          x_snapshot_t actual = {0};
          assert(take_independent_x_snapshot(table, &actual));
          assert(equal_x_snapshots(&actual, &expected));
          assert(g_backends[backend].count(filter) == expected.count);
          assert(g_backends[backend].validate(filter));
          destroy_x_snapshot(&actual);
        }
        destroy_x_snapshot(&expected);
        g_backends[backend].destroy(filter);
      }
    }
  }
  g_rng = saved_rng;
}

static void test_variable_x_expected_state_sensitivity(void) {
  for (int backend = 3; backend < NUM_BACKENDS; ++backend) {
    void *filter = create_at_level(backend, 7u, 3u);
    x_snapshot_t expected = {0};
    uint64_t key = UINT64_C(0xd1b54a32d192ed03) ^ (uint64_t)backend;
    uint32_t predicted_length;
    assert(oracle_x_predict_insert(public_x_table(backend, filter), key,
                                   &predicted_length));
    bcf_x_test_events_reset();
    assert(g_backends[backend].insert(filter, key) == BCF_OK);
    bcf_x_test_events_t events = bcf_x_test_events_get();
    x_expected_add_selected(backend, filter, key, &events, predicted_length,
                            &expected);
    assert(exact_expected_matches(backend, filter, NULL, &expected));

    uint64_t saved_fingerprint = expected.records[0].fingerprint;
    expected.records[0].fingerprint ^= UINT64_C(1);
    assert(!exact_expected_matches(backend, filter, NULL, &expected));
    expected.records[0].fingerprint = saved_fingerprint;

    uint32_t saved_length = expected.records[0].length;
    expected.records[0].length = (saved_length + 1u) & 3u;
    assert(!exact_expected_matches(backend, filter, NULL, &expected));
    expected.records[0].length = saved_length;

    assert(snapshot_x_record(saved_fingerprint, saved_length, &expected));
    assert(!exact_expected_matches(backend, filter, NULL, &expected));
    --expected.count;
    assert(exact_expected_matches(backend, filter, NULL, &expected));

    expected.count = 0u;
    assert(!exact_expected_matches(backend, filter, NULL, &expected));
    destroy_x_snapshot(&expected);
    g_backends[backend].destroy(filter);
  }
}

/* Dynamic insertion tries multiple record widths.  A failed later attempt
 * must not leave an earlier attempt's eviction or partial bucket rewrite
 * behind.  Compare the complete (fingerprint,length) multiset before and
 * after the first rejected insertion for each profile. */
static void test_variable_x_full_is_transactional(void) {
  static const bcf_x_profile_t profiles[] = {BCF_X_PROFILE_53, BCF_X_PROFILE_36,
                                             BCF_X_PROFILE_52T};
  for (size_t p = 0u; p < sizeof(profiles) / sizeof(profiles[0]); ++p) {
    bcf_x_table_t *table = bcf_x_table_create(profiles[p], 1u, 3u);
    uint64_t accepted[1024];
    size_t accepted_count = 0u;
    bool observed_full = false;
    assert(table != NULL);

    for (uint64_t ordinal = 1u; ordinal <= 4096u; ++ordinal) {
      uint64_t key =
          UINT64_C(0x9e3779b97f4a7c15) * ordinal ^ UINT64_C(0x94d049bb133111eb);
      x_snapshot_t before = {0}, after = {0};
      take_x_snapshot(table, &before);
      bcf_err_t status = bcf_x_table_insert_dynamic(table, key);
      if (status == BCF_OK) {
        assert(accepted_count < sizeof(accepted) / sizeof(accepted[0]));
        accepted[accepted_count++] = key;
        destroy_x_snapshot(&before);
        continue;
      }
      assert(status == BCF_ERR_FULL);
      take_x_snapshot(table, &after);
      assert(after.count == before.count);
      assert(memcmp(after.records, before.records,
                    before.count * sizeof(before.records[0])) == 0);
      assert(bcf_x_table_count(table) == accepted_count);
      assert(bcf_x_table_validate(table));
      for (size_t i = 0u; i < accepted_count; ++i)
        assert(bcf_x_table_lookup(table, accepted[i]));
      observed_full = true;
      destroy_x_snapshot(&before);
      destroy_x_snapshot(&after);
      break;
    }
    assert(observed_full);
    bcf_x_table_destroy(table);
  }
}

static void copy_x_table_buckets(const bcf_x_table_t *table,
                                 const bcf_x_test_layout_t *layout,
                                 uint8_t *image) {
  for (uint32_t i = 0; i < layout->front_count; ++i, image += 64u)
    assert(bcf_x_test_copy_bucket(table, false, i, image));
  for (uint32_t i = 0; i < layout->back_count; ++i, image += 64u)
    assert(bcf_x_test_copy_bucket(table, true, i, image));
}

/* Compare the staged writer and terminal-run planner with full decoding
 * and rebuild after every insert, including unsuccessful placements. */
static void test_variable_x_insert_images(void) {
  const bcf_x_profile_t profiles[] = {BCF_X_PROFILE_53, BCF_X_PROFILE_36,
                                      BCF_X_PROFILE_52T};
  for (size_t p = 0; p < sizeof(profiles) / sizeof(*profiles); ++p) {
    bcf_x_geometry_t g;
    assert(bcf_x_geometry(profiles[p], &g));
    for (uint32_t level = 0; level <= 3; ++level) {
      for (uint32_t mode = 0; mode < 3; ++mode) {
        bcf_x_table_t *fast = bcf_x_table_create(profiles[p], 1u, level);
        bcf_x_table_t *slow = bcf_x_table_create(profiles[p], 1u, level);
        bcf_x_test_layout_t layout;
        assert(fast && slow && bcf_x_test_layout(fast, &layout));
        const size_t bytes = 64u * (layout.front_count + layout.back_count);
        uint8_t before[1024], actual[1024], expected[1024];
        assert(bytes <= sizeof(before));
        bool failed = false;
        for (uint32_t i = 0; i < 160; ++i) {
          /* One long terminal run, descending runs with gaps, then
           * duplicate structural pairs with different retained widths. */
          const bcf_x_decoded_t r = {
              .front_bucket = 0u,
              .minibucket = mode == 0 ? g.minibuckets - 1u :
                  mode == 1 ? g.minibuckets - 1u - (i * 3u) % g.minibuckets :
                              i % 3u,
              .low_remainder = mode == 2 ? i % 2u : (159u - i) % 32u,
              .extension = (i / 3u) & ((1u << level) - 1u),
              .length = level};
          uint64_t key;
          assert(bcf_x_encode(&g, 1u, level, &r, &key));
          const uint32_t length = (i + i / 5u) % (level + 1u);
          copy_x_table_buckets(fast, &layout, before);
          const bcf_err_t status = bcf_x_table_insert(fast, key, length);
          bcf_x_test_force_rebuild_mutation(true);
          const bcf_err_t control = bcf_x_table_insert(slow, key, length);
          bcf_x_test_force_rebuild_mutation(false);
          assert(status == control);
          copy_x_table_buckets(fast, &layout, actual);
          copy_x_table_buckets(slow, &layout, expected);
          assert(memcmp(actual, expected, bytes) == 0);
          if (status != BCF_OK) {
            assert(status == BCF_ERR_FULL);
            assert(memcmp(before, actual, bytes) == 0);
            failed = true;
          }
        }
        assert(failed && bcf_x_table_validate(fast));
        bcf_x_table_destroy(slow);
        bcf_x_table_destroy(fast);
      }
    }
  }
}

static void test_variable_x_dynamic_policy_and_promotion(void) {
  static const bcf_x_profile_t profiles[] = {BCF_X_PROFILE_53, BCF_X_PROFILE_36,
                                             BCF_X_PROFILE_52T};
  typedef bcf_err_t (*insert_fn)(bcf_x_table_t *, uint64_t);
  static const insert_fn insertions[] = {bcf_x_table_insert_dynamic_53,
                                         bcf_x_table_insert_dynamic_36,
                                         bcf_x_table_insert_dynamic_52t};
  for (size_t p = 0u; p < sizeof(profiles) / sizeof(profiles[0]); ++p) {
    bcf_x_geometry_t geometry;
    assert(bcf_x_geometry(profiles[p], &geometry));

    /* On identical constructed states, dynamic insertion must select the
     * longest record length whose exact-length insertion succeeds. */
    for (uint32_t seed_count = 0u; seed_count <= geometry.front_capacity + 8u;
         ++seed_count) {
      bcf_err_t exact[4] = {BCF_ERR_FULL, BCF_ERR_FULL, BCF_ERR_FULL,
                            BCF_ERR_FULL};
      bool usable_state = true;
      uint64_t target_key = 0u;
      for (uint32_t candidate = 0u; candidate <= 4u; ++candidate) {
        bcf_x_table_t *probe = bcf_x_table_create(profiles[p], 1u, 3u);
        assert(probe != NULL);
        for (uint32_t i = 0u; i <= seed_count; ++i) {
          bcf_x_decoded_t decoded = {
              .front_bucket = 0u,
              .minibucket = i % geometry.minibuckets,
              .low_remainder = (i / geometry.minibuckets) & 31u,
              .extension = (i * 5u + 3u) & 7u,
              .length = 3u,
          };
          uint64_t key;
          assert(bcf_x_encode(&geometry, 1u, 3u, &decoded, &key));
          if (i == seed_count) {
            target_key = key;
            break;
          }
          if (bcf_x_table_insert(probe, key, i & 3u) != BCF_OK) {
            usable_state = false;
            break;
          }
        }
        if (usable_state) {
          if (candidate < 4u) {
            exact[candidate] = bcf_x_table_insert(probe, target_key, candidate);
          } else {
            int expected = -1;
            for (int length = 3; length >= 0; --length)
              if (exact[length] == BCF_OK) {
                expected = length;
                break;
              }
            bcf_x_test_events_reset();
            bcf_err_t dynamic = insertions[p](probe, target_key);
            bcf_x_test_events_t choice = bcf_x_test_events_get();
            assert((dynamic == BCF_OK) == (expected >= 0));
            if (expected >= 0)
              assert(choice.length_selected[expected] == 1u);
          }
        }
        bcf_x_table_destroy(probe);
        if (!usable_state)
          break;
      }
    }

    bcf_x_table_t *table = bcf_x_table_create(profiles[p], 1u, 3u);
    uint64_t accepted[1024];
    size_t count = 0u;
    bcf_x_test_layout_t layout;
    assert(table != NULL && bcf_x_test_layout(table, &layout));
    const size_t bytes = ((size_t)layout.front_count + layout.back_count) * 64u;
    uint8_t *before = malloc(bytes), *after = malloc(bytes);
    assert(before != NULL && after != NULL);
    bool observed_full = false;
    bcf_x_test_events_reset();
    for (uint64_t ordinal = 1u; ordinal <= 8192u; ++ordinal) {
      uint64_t key = UINT64_C(0x9e3779b97f4a7c15) * ordinal ^
                     (UINT64_C(0xd6e8feb86659fd93) * (p + 1u));
      copy_x_table_buckets(table, &layout, before);
      bcf_err_t status = insertions[p](table, key);
      if (status != BCF_OK) {
        /* A failed edit can change a resident fingerprint while preserving
         * both the record count and the structural invariant. */
        copy_x_table_buckets(table, &layout, after);
        mutation_property_require("x_insert_rollback",
                                  memcmp(before, after, bytes) == 0 &&
                                      bcf_x_table_count(table) == count);
        assert(status == BCF_ERR_FULL);
        observed_full = true;
        break;
      }
      assert(count < sizeof(accepted) / sizeof(*accepted));
      accepted[count++] = key;
    }
    free(after);
    free(before);
    assert(observed_full);
    bcf_x_test_events_t events = bcf_x_test_events_get();
    assert(count != 0u);
    for (uint32_t length = 0u; length <= 3u; ++length)
      assert(events.length_attempts[length] != 0u ||
             events.length_preflight_skipped[length] != 0u);
    assert(events.backyard_insert[0] + events.backyard_insert[1] != 0u);
    assert(bcf_x_table_validate(table));
    for (size_t i = count; i != 0u; --i)
      assert(bcf_x_table_delete(table, accepted[i - 1u]) == BCF_OK);
    events = bcf_x_test_events_get();
    assert(events.promotion[0] + events.promotion[1] != 0u);
    assert(events.backyard_delete[0] + events.backyard_delete[1] != 0u);
    assert(bcf_x_table_count(table) == 0u && bcf_x_table_validate(table));
    bcf_x_table_destroy(table);
  }
}

/* Independent packed fixtures exercise inclusive promotion bounds: a later
 * physical record can win within the same run, and equal structural pairs
 * retain choice-zero precedence regardless of their tags. Foreign records
 * precede and follow the owner's runs; compare the complete tagged multiset
 * and the selected front record rather than only lookup answers. Exercise
 * both the generic scanned-count path and each profile's validated-count
 * path, including the real TX lock orchestration. */
static void test_variable_x_bounded_promotion(void) {
  static const bcf_x_profile_t profiles[] = {
      BCF_X_PROFILE_53, BCF_X_PROFILE_36, BCF_X_PROFILE_52T};
  static bcf_err_t (*const profile_delete[])(bcf_x_table_t *, uint64_t) = {
      bcf_x_table_delete_53, bcf_x_table_delete_36, bcf_x_table_delete_52t};
  const size_t profile_count = sizeof(profiles) / sizeof(*profiles);
  for (size_t variant = 0u; variant < 2u * profile_count; ++variant) {
    const size_t p = variant % profile_count;
    const bool known_count = variant >= profile_count;
    for (uint32_t level = 0u; level <= 3u; ++level) {
      for (uint32_t topology = 0u; topology < 2u; ++topology) {
        for (uint32_t shape = 0u; shape < 8u; ++shape) {
          bcf_x_table_t *table = bcf_x_table_create(profiles[p], 8u, level);
          bcf_x_test_layout_t layout;
          assert(table != NULL && bcf_x_test_layout(table, &layout));
          uint32_t buckets[2], crumbs[2];
          const uint32_t owner = x_full_budget_target_front(
              &layout, topology == 0u, buckets, crumbs);
          uint32_t foreign = UINT32_MAX, foreign_crumb = 0u;
          for (uint32_t f = 0u; f < layout.front_count; ++f) {
            uint32_t fb[2], fc[2];
            oracle_x_map_back(&layout, f, fb, fc);
            if (f != owner && fb[0] == buckets[0] && fc[0] != crumbs[0] &&
                (buckets[0] != buckets[1] || fc[0] != crumbs[1])) {
              foreign = f;
              foreign_crumb = fc[0];
              break;
            }
          }
          assert(foreign != UINT32_MAX);
          oracle_x_bucket_t back[2] = {0};
          bcf_x_record_t selected = {0};
          bool selected_found = false;
          uint32_t selected_choice = UINT32_MAX;
          for (uint32_t choice = 0u; choice < 2u; ++choice) {
            if ((shape == 4u && choice == 0u) ||
                (shape == 5u && choice == 1u) || shape == 6u)
              continue;
            const uint32_t m =
                shape == 0u ? 2u + choice :
                shape == 1u ? 3u - choice :
                shape == 7u ? layout.geometry.minibuckets - 1u : 2u;
            bcf_x_record_t minimum = {
                .minibucket = m,
                .low_remainder = shape == 2u && choice == 1u ? 1u : 2u,
                .extension = choice != 0u && level != 0u ? 1u : 0u,
                .length = choice != 0u ? level : 0u,
                .crumb = crumbs[choice]};
            oracle_x_bucket_t *destination =
                &back[buckets[0] == buckets[1] ? 0u : choice];
            /* Put the larger remainder first in the eligible run. */
            bcf_x_record_t earlier = minimum;
            earlier.low_remainder = 3u;
            destination->records[destination->count++] = earlier;
            destination->records[destination->count++] = minimum;
            destination->records[destination->count++] = minimum;
            bcf_x_record_t later = minimum;
            later.minibucket = layout.geometry.minibuckets - 1u;
            later.low_remainder = 4u;
            destination->records[destination->count++] = later;
            if (!selected_found || oracle_x_pair_less(&minimum, &selected)) {
              selected = minimum;
              selected_found = true;
              selected_choice = choice;
            }
          }
          for (uint32_t i = 0u; i < 2u; ++i) {
            back[0].records[back[0].count++] = (bcf_x_record_t){
                .minibucket = i == 0u ? 1u : layout.geometry.minibuckets - 1u,
                .low_remainder = 1u,
                .length = level,
                .extension = level == 0u ? 0u : 1u,
                .crumb = foreign_crumb};
          }
          const uint32_t initial_count =
              2u * layout.front_capacity + back[0].count + back[1].count;
          x_full_budget_seed_count(table, &layout, initial_count);
          uint8_t image[64] = {0};
          for (uint32_t f = 0u; f < layout.front_count; ++f)
            assert(bcf_x_test_replace_bucket(table, false, f, image));
          for (uint32_t b = 0u; b < layout.back_count; ++b)
            assert(bcf_x_test_replace_bucket(table, true, b, image));
          bcf_x_record_t front[64] = {{0}};
          for (uint32_t i = 0u; i < layout.front_capacity; ++i)
            front[i].length = i + 1u == layout.front_capacity && level != 0u
                                  ? level - 1u : level;
          assert(oracle_x_encode_bucket(&layout, false, front,
                                        layout.front_capacity, image));
          assert(bcf_x_test_replace_bucket(table, false, owner, image));
          assert(bcf_x_test_replace_bucket(table, false, foreign, image));
          uint8_t foreign_front[64];
          memcpy(foreign_front, image, sizeof(foreign_front));
          assert(oracle_x_encode_bucket(&layout, true, back[0].records,
                                        back[0].count, image));
          assert(bcf_x_test_replace_bucket(table, true, buckets[0], image));
          if (buckets[0] != buckets[1]) {
            assert(oracle_x_encode_bucket(&layout, true, back[1].records,
                                          back[1].count, image));
            assert(bcf_x_test_replace_bucket(table, true, buckets[1], image));
          }
          assert(bcf_x_table_validate(table));
          uint64_t deleted_key = 0u;
          assert(oracle_x_encode(&layout, owner, &front[0], &deleted_key));
          x_snapshot_t expected = {0}, actual = {0};
          assert(take_independent_x_snapshot(table, &expected));
          size_t removed = 0u;
          while (removed < expected.count &&
                 (expected.records[removed].fingerprint != deleted_key ||
                  expected.records[removed].length != level))
            ++removed;
          assert(removed < expected.count);
          expected.records[removed] = expected.records[--expected.count];
          sort_x_snapshot(&expected);
          bcf_x_test_events_reset();
          const bcf_err_t status = known_count
              ? profile_delete[p](table, deleted_key)
              : bcf_x_table_delete(table, deleted_key);
          assert(status == BCF_OK);
          const bcf_x_test_events_t events = bcf_x_test_events_get();
          assert(events.promotion[0] + events.promotion[1] ==
                 (uint64_t)selected_found);
          if (selected_found)
            assert(events.promotion[selected_choice] == 1u);
          assert(take_independent_x_snapshot(table, &actual));
          assert(equal_x_snapshots(&expected, &actual));
          oracle_x_bucket_t decoded;
          assert(bcf_x_test_copy_bucket(table, false, owner, image));
          assert(oracle_x_parse_bucket(&layout, false, owner, image, &decoded));
          assert(decoded.count == layout.front_capacity - !selected_found);
          if (selected_found) {
            selected.crumb = 0u;
            bool matched = false;
            for (uint32_t i = 0u; i < decoded.count; ++i) {
              const bcf_x_record_t *record = &decoded.records[i];
              matched |= record->minibucket == selected.minibucket &&
                         record->low_remainder == selected.low_remainder &&
                         record->length == selected.length &&
                         record->extension == selected.extension;
            }
            assert(matched);
          }
          assert(bcf_x_test_copy_bucket(table, false, foreign, image));
          assert(memcmp(image, foreign_front, sizeof(image)) == 0);
          assert(bcf_x_table_count(table) + 1u == initial_count);
          assert(bcf_x_table_validate(table));
          destroy_x_snapshot(&expected);
          destroy_x_snapshot(&actual);
          bcf_x_table_destroy(table);
        }
      }
    }
  }
}

/* A front at its maximum-width guarantee may contain shorter records. After
 * one resident is deleted, an X3-only backyard candidate must fit and be
 * promoted; a packing failure here is an integrity error, not a valid
 * mixed-width deferral. */
static void test_variable_x_guaranteed_width_promotion(void) {
  static const bcf_x_profile_t profiles[] = {BCF_X_PROFILE_53,
                                             BCF_X_PROFILE_36,
                                             BCF_X_PROFILE_52T};
  for (size_t p = 0u; p < sizeof(profiles) / sizeof(*profiles); ++p) {
    bcf_x_geometry_t geometry;
    assert(bcf_x_geometry(profiles[p], &geometry));
    bcf_x_table_t *table = bcf_x_table_create(profiles[p], 1u, 3u);
    assert(table != NULL);
    bcf_x_test_layout_t layout;
    assert(bcf_x_test_layout(table, &layout));
    const uint32_t front_capacity = layout.front_capacity;

    const uint32_t low_bits = geometry.base_remainder_bits - 3u;
    const uint32_t low_values = UINT32_C(1) << low_bits;
    uint64_t residents[64];
    assert(front_capacity <= sizeof(residents) / sizeof(*residents));
    for (uint32_t i = 0u; i < front_capacity; ++i) {
      /* One X2 resident makes this a mixed-width front, but the packed
       * maximum-X layout still has too little slack for another X3 record. */
      const uint32_t length = i == 0u ? 2u : 3u;
      const bcf_x_decoded_t decoded = {
          .front_bucket = 0u,
          .minibucket = i / low_values,
          .low_remainder = i % low_values,
          .extension = length == 0u ? 0u : i & ((UINT32_C(1) << length) - 1u),
          .length = length,
      };
      assert(bcf_x_encode(&geometry, 1u, 3u, &decoded, &residents[i]));
      assert(bcf_x_table_insert(table, residents[i], length) == BCF_OK);
    }

    const bcf_x_decoded_t widest = {
        .front_bucket = 0u,
        .minibucket = geometry.minibuckets - 1u,
        .low_remainder = low_values - 1u,
        .extension = 7u,
        .length = 3u,
    };
    uint64_t widest_key = 0u;
    assert(bcf_x_encode(&geometry, 1u, 3u, &widest, &widest_key));
    assert(bcf_x_table_insert(table, widest_key, widest.length) == BCF_OK);
    assert(bcf_x_table_count(table) == front_capacity + 1u);
    assert(bcf_x_table_validate(table));

    bcf_x_test_events_reset();
    assert(bcf_x_table_delete(table, residents[1]) == BCF_OK);
    const bcf_x_test_events_t events = bcf_x_test_events_get();
    assert(events.promotion[0u] + events.promotion[1u] == 1u);
    assert(bcf_x_table_count(table) == front_capacity);
    assert(bcf_x_table_lookup(table, widest_key));
    for (uint32_t i = 0u; i < front_capacity; ++i)
      if (i != 1u)
        assert(bcf_x_table_lookup(table, residents[i]));
    assert(bcf_x_table_validate(table));
    bcf_x_table_destroy(table);
  }
}

/* Force the variable-width normalization exchange.  A maximum-width record
 * first overflows a guaranteed-capacity front into a backyard.  Carefully
 * chosen shorter residents then leave just enough physical space for a new,
 * larger X0 record without eviction, so the older backyard minimum must be
 * exchanged with the new front maximum to restore the global partition. */
static void test_variable_x_repeated_normalization(void) {
  for (unsigned rebuild = 0u; rebuild < 2u; ++rebuild) {
    bcf_x_test_force_rebuild_mutation(rebuild != 0u);
    for (int backend = 3; backend < NUM_BACKENDS; ++backend) {
      for (unsigned distinct = 0u; distinct < 2u; ++distinct) {
        const uint32_t base = distinct ? 8u : 1u;
        const uint32_t m = backend == 4 ? 36u : backend == 5 ? 52u : 53u;
        const uint32_t rem = backend == 4 ? 16u : 8u;
        const uint64_t offset = distinct ? (uint64_t)m << rem : 0u;
        const uint32_t fill = backend == 4 ? 25u : 41u;
        for (unsigned restore = 0u; restore < 2u; ++restore) {
          void *filter = g_backends[backend].create(base);
          assert(filter != NULL);
          if (!restore)
            for (uint32_t i = 100u; i < 120u; ++i)
              assert(g_backends[backend].insert(filter, offset + i) == BCF_OK);
          for (unsigned level = 0u; level < 3u; ++level) {
            bcf_err_t error;
            void *next = g_backends[backend].expand(filter, &error);
            assert(next != NULL && error == BCF_OK);
            g_backends[backend].destroy(filter);
            filter = next;
          }
          bcf_x_table_t *table = public_x_table(backend, filter);
          assert(table != NULL);
          for (uint32_t i = 0u; i < fill; ++i)
            assert(g_backends[backend].insert(filter, offset + i) == BCF_OK);
          if (restore)
            for (uint32_t i = 100u; i < 120u; ++i) {
              assert(bcf_x_table_insert(table, offset + i, 0u) == BCF_OK);
            }
          mutation_property_require("x_promotion_minimum",
                                    g_backends[backend].validate(filter));
          const uint32_t deleted = (backend == 4 ? 11u : 6u) + !restore;
          for (uint32_t i = 0u; i < deleted; ++i) {
            assert(g_backends[backend].delete_one(filter, offset + i) == BCF_OK);
            mutation_property_require("x_promotion_minimum",
                                      g_backends[backend].validate(filter));
          }
          x_snapshot_t before = {0}, after = {0};
          take_x_snapshot(table, &before);
          const uint64_t inserted_fingerprint = offset + 200u;
          bcf_x_test_events_reset();
          assert((restore ? bcf_x_table_insert(table, inserted_fingerprint, 0u)
                          : g_backends[backend].insert(filter,
                                                       inserted_fingerprint))
                 == BCF_OK);
          if (restore) {
            bcf_x_test_events_t events = bcf_x_test_events_get();
            assert(events.normalization_swap[0] + events.normalization_swap[1] > 1u);
            if (distinct)
              assert(events.normalization_swap[0] != 0u &&
                     events.normalization_swap[1] != 0u);
          }
          mutation_property_require("x_promotion_minimum",
                                    g_backends[backend].validate(filter));
          assert(g_backends[backend].count(filter) == fill + 21u - deleted);
          for (uint32_t i = deleted; i < fill; ++i)
            assert(g_backends[backend].lookup(filter, offset + i));
          for (uint32_t i = 100u; i < 120u; ++i)
            assert(g_backends[backend].lookup(filter, offset + i));
          assert(g_backends[backend].lookup(filter, inserted_fingerprint));
          take_x_snapshot(table, &after);
          assert(after.count == before.count + 1u && after.count < 128u);
          bool matched[128] = {false};
          for (size_t i = 0u; i < before.count; ++i) {
            size_t j;
            for (j = 0u; j < after.count; ++j)
              if (!matched[j] &&
                  before.records[i].fingerprint == after.records[j].fingerprint &&
                  before.records[i].length == after.records[j].length) {
                matched[j] = true;
                break;
              }
            assert(j < after.count);
          }
          free(before.records);
          free(after.records);
          g_backends[backend].destroy(filter);
        }
      }
    }
  }
  bcf_x_test_force_rebuild_mutation(false);
}

static void test_variable_x_normalization_swap(void) {
  test_variable_x_repeated_normalization();
  static const bcf_x_profile_t profiles[] = {BCF_X_PROFILE_53,
                                             BCF_X_PROFILE_36,
                                             BCF_X_PROFILE_52T};
  static const uint32_t short_records[] = {0u, 5u, 3u};
  for (size_t p = 0u; p < sizeof(profiles) / sizeof(profiles[0]); ++p) {
    bcf_x_geometry_t geometry;
    assert(bcf_x_geometry(profiles[p], &geometry));
    bcf_x_table_t *table = bcf_x_table_create(profiles[p], 1u, 3u);
    assert(table != NULL);
    for (uint32_t i = 0u; i < geometry.front_capacity; ++i) {
      uint32_t length = 3u;
      bcf_x_decoded_t decoded = {.front_bucket = 0u,
                                 .minibucket = i,
                                 .low_remainder =
                                     i & ((UINT32_C(1)
                                           << (geometry.base_remainder_bits -
                                               3u)) -
                                          1u),
                                 .extension = length == 0u ? 0u : i & 7u,
                                 .length = length};
      uint64_t key;
      assert(bcf_x_encode(&geometry, 1u, 3u, &decoded, &key));
      assert(bcf_x_table_insert(table, key, length) == BCF_OK);
    }
    bcf_x_decoded_t overflow = {
        .front_bucket = 0u,
        .minibucket = geometry.front_capacity,
        .low_remainder =
            geometry.front_capacity &
            ((UINT32_C(1) << (geometry.base_remainder_bits - 3u)) - 1u),
        .extension = geometry.front_capacity & 7u,
        .length = 3u,
    };
    uint64_t overflow_key;
    assert(bcf_x_encode(&geometry, 1u, 3u, &overflow, &overflow_key));
    bcf_x_test_events_reset();
    assert(bcf_x_table_insert(table, overflow_key, 3u) == BCF_OK);
    bcf_x_test_events_t event = bcf_x_test_events_get();
    assert(event.backyard_insert[0] + event.backyard_insert[1] == 1u);

    uint32_t occupied_choice =
        event.backyard_insert[0] != 0u ? 0u : 1u;
    bcf_x_record_t front_records[64];
    for (uint32_t i = 0u; i < geometry.front_capacity; ++i) {
      uint32_t length = i < short_records[p] ? 0u : 3u;
      front_records[i] = (bcf_x_record_t){
          .minibucket = i,
          .low_remainder =
              i & ((UINT32_C(1) << (geometry.base_remainder_bits - 3u)) - 1u),
          .extension = length == 0u ? 0u : i & 7u,
          .length = length,
      };
    }
    bcf_x_record_t back_record = {
        .minibucket = geometry.front_capacity,
        .low_remainder =
            geometry.front_capacity &
            ((UINT32_C(1) << (geometry.base_remainder_bits - 3u)) - 1u),
        .extension = 0u,
        .length = 0u,
        .crumb = occupied_choice,
    };
    uint8_t front_bucket[64], back_bucket[64];
    bcf_x_test_layout_t layout;
    assert(bcf_x_test_layout(table, &layout));
    assert(oracle_x_encode_bucket(&layout, false, front_records,
                                  geometry.front_capacity, front_bucket));
    assert(oracle_x_encode_bucket(&layout, true, &back_record, 1u,
                                  back_bucket));
    assert(bcf_x_test_replace_bucket(table, false, 0u, front_bucket));
    assert(bcf_x_test_replace_bucket(table, true, 0u, back_bucket));
    assert(bcf_x_table_validate(table));

    bcf_x_decoded_t candidate = {
        .front_bucket = 0u,
        .minibucket = geometry.front_capacity + 1u,
        .low_remainder =
            (geometry.front_capacity + 1u) &
            ((UINT32_C(1) << (geometry.base_remainder_bits - 3u)) - 1u),
        .extension = 0u,
        .length = 0u,
    };
    uint64_t candidate_key;
    assert(bcf_x_encode(&geometry, 1u, 3u, &candidate, &candidate_key));
    bcf_x_test_events_reset();
    assert(bcf_x_table_insert(table, candidate_key, 0u) == BCF_OK);
    event = bcf_x_test_events_get();
    assert(event.normalization_swap[0] + event.normalization_swap[1] == 1u);
    assert(bcf_x_table_lookup(table, candidate_key));
    assert(bcf_x_table_count(table) == geometry.front_capacity + 2u);
    assert(bcf_x_table_validate(table));
    bcf_x_table_destroy(table);
  }
}

static void test_variable_x_normalization_topology_matrix(void) {
  static const bcf_x_profile_t profiles[] = {BCF_X_PROFILE_53,
                                             BCF_X_PROFILE_36,
                                             BCF_X_PROFILE_52T};
  static const uint32_t short_records[] = {0u, 5u, 3u};
  for (size_t p = 0u; p < sizeof(profiles) / sizeof(profiles[0]); ++p) {
    bcf_x_geometry_t geometry;
    assert(bcf_x_geometry(profiles[p], &geometry));
    for (uint32_t distinct = 0u; distinct <= 1u; ++distinct) {
      uint32_t base_fronts = distinct ? 7u : 1u;
      for (uint32_t selected_choice = 0u; selected_choice < 2u;
           ++selected_choice) {
        bcf_x_table_t *table =
            bcf_x_table_create(profiles[p], base_fronts, 3u);
        bcf_x_test_layout_t layout;
        assert(table != NULL && bcf_x_test_layout(table, &layout));
        uint32_t selected_front = UINT32_MAX, buckets[2] = {0u, 0u},
                 crumbs[2] = {0u, 0u};
        for (uint32_t front = 0u; front < layout.front_count; ++front) {
          uint32_t q = front / 8u, digit = front % 8u;
          uint32_t candidate[2] = {
              q, (q / 8u) + digit * (layout.back_scale + 1u)};
          if ((candidate[0] != candidate[1]) == (distinct != 0u)) {
            selected_front = front;
            buckets[0] = candidate[0];
            buckets[1] = candidate[1];
            crumbs[0] = digit * 2u;
            crumbs[1] = (q % 8u) * 2u + 1u;
            break;
          }
        }
        assert(selected_front != UINT32_MAX);

        for (uint32_t i = 0u; i <= geometry.front_capacity; ++i) {
          bcf_x_decoded_t decoded = {
              .front_bucket = selected_front,
              .minibucket = i,
              .low_remainder =
                  i & ((UINT32_C(1)
                        << (geometry.base_remainder_bits - 3u)) -
                       1u),
              .extension = i & 7u,
              .length = 3u,
          };
          uint64_t key;
          assert(bcf_x_encode(&geometry, base_fronts, 3u, &decoded, &key));
          assert(bcf_x_table_insert(table, key, 3u) == BCF_OK);
        }
        assert(bcf_x_table_count(table) == geometry.front_capacity + 1u);

        bcf_x_record_t front_records[64];
        for (uint32_t i = 0u; i < geometry.front_capacity; ++i) {
          uint32_t length = i < short_records[p] ? 0u : 3u;
          front_records[i] = (bcf_x_record_t){
              .minibucket = i,
              .low_remainder =
                  i & ((UINT32_C(1)
                        << (geometry.base_remainder_bits - 3u)) -
                       1u),
              .extension = length == 0u ? 0u : i & 7u,
              .length = length,
          };
        }
        bcf_x_record_t back_record = {
            .minibucket = geometry.front_capacity,
            .low_remainder =
                geometry.front_capacity &
                ((UINT32_C(1) << (geometry.base_remainder_bits - 3u)) - 1u),
            .length = 0u,
            .crumb = crumbs[selected_choice],
        };
        uint8_t front_bucket[64], back_bucket[64], empty_bucket[64] = {0};
        assert(oracle_x_encode_bucket(&layout, false, front_records,
                                      geometry.front_capacity, front_bucket));
        assert(oracle_x_encode_bucket(&layout, true, &back_record, 1u,
                                      back_bucket));
        assert(bcf_x_test_replace_bucket(table, false, selected_front,
                                         front_bucket));
        assert(bcf_x_test_replace_bucket(table, true, buckets[0],
                                         empty_bucket));
        if (buckets[1] != buckets[0])
          assert(bcf_x_test_replace_bucket(table, true, buckets[1],
                                           empty_bucket));
        assert(bcf_x_test_replace_bucket(table, true,
                                         buckets[selected_choice],
                                         back_bucket));
        assert(bcf_x_table_validate(table));

        /* The front is full and its terminal pair is below this absent
         * query. The lexicographic frontier must reject it before mapping or
         * reading either backyard. */
        bcf_x_decoded_t below_frontier = {
            .front_bucket = selected_front,
            .minibucket = 0u,
            .low_remainder = 1u,
            .extension = 0u,
            .length = 0u,
        };
        uint64_t below_frontier_key;
        assert(bcf_x_encode(&geometry, base_fronts, 3u, &below_frontier,
                            &below_frontier_key));
        bcf_x_test_events_reset();
        bool below_frontier_found =
            profiles[p] == BCF_X_PROFILE_52T
                ? bcf_x_table_lookup_52t(table, below_frontier_key)
                : bcf_x_table_lookup(table, below_frontier_key);
        assert(!below_frontier_found);
        bcf_x_test_events_t frontier_event = bcf_x_test_events_get();
        assert(frontier_event.query_pruned_frontier == 1u);
        assert(frontier_event.query_back_probe[0] == 0u);
        assert(frontier_event.query_back_probe[1] == 0u);
        bcf_lookup_trace_t frontier_trace =
            bcf_x_table_trace_lookup(table, below_frontier_key);
        assert(!frontier_trace.found);
        assert(frontier_trace.front_bucket_probes == 1u);
        assert(frontier_trace.backyard_queries == 0u);
        assert(frontier_trace.distinct_backyard_buckets == 0u);

        /* The exact terminal-overflow record remains reachable. In
         * particular, an equal-or-larger pair must not be pruned merely
         * because another front record shares its mini-bucket. */
        bcf_x_decoded_t back_query = {
            .front_bucket = selected_front,
            .minibucket = back_record.minibucket,
            .low_remainder = back_record.low_remainder,
            .extension = back_record.extension,
            .length = back_record.length,
        };
        uint64_t back_key;
        assert(bcf_x_encode(&geometry, base_fronts, 3u, &back_query,
                            &back_key));
        bcf_x_test_events_reset();
        bool back_found = profiles[p] == BCF_X_PROFILE_52T
                              ? bcf_x_table_lookup_52t(table, back_key)
                              : bcf_x_table_lookup(table, back_key);
        assert(back_found);
        bcf_x_test_events_t back_event = bcf_x_test_events_get();
        assert(back_event.query_pruned_frontier == 0u);
        assert(back_event.query_back_probe[selected_choice] == 1u);

        bcf_x_decoded_t candidate = {
            .front_bucket = selected_front,
            .minibucket = geometry.front_capacity + 1u,
            .low_remainder =
                (geometry.front_capacity + 1u) &
                ((UINT32_C(1) << (geometry.base_remainder_bits - 3u)) - 1u),
            .length = 0u,
        };
        uint64_t candidate_key;
        assert(bcf_x_encode(&geometry, base_fronts, 3u, &candidate,
                            &candidate_key));
        bcf_x_test_events_reset();
        assert(bcf_x_table_insert(table, candidate_key, 0u) == BCF_OK);
        bcf_x_test_events_t event = bcf_x_test_events_get();
        assert(event.normalization_swap[selected_choice] == 1u);
        assert(event.normalization_swap[selected_choice ^ 1u] == 0u);
        assert(bcf_x_table_lookup(table, candidate_key));
        assert(bcf_x_table_count(table) == geometry.front_capacity + 2u);
        assert(bcf_x_table_validate(table));
        bcf_x_table_destroy(table);
      }
    }
  }
}

/* The table-owned fused lookup must agree with the former two-stage path
 * before either path is allowed to decide whether backyard probing is needed.
 * Build ordinary checked table images at every X level, then inspect every
 * physical front through the test-only verdict seam.  This exercises both
 * metadata words, empty runs, variable prefix lengths, and query pairs above
 * and below the terminal frontier without making physical payload order an
 * oracle assumption. */
/* Independently encoded full/under-threshold fronts, including mixed tags,
 * unsorted duplicate remainders and empty runs on either side of the frontier.
 * The expected verdict is computed from logical tuples, not rank/select. */
static void test_variable_x_front_boundary_matrix(
    const bcf_x_geometry_t *geometry, const bcf_x_test_layout_t *layout,
    uint32_t level) {
  const uint32_t counts[] = {0u, layout->front_capacity - 1u,
                             layout->front_capacity, layout->front_capacity + 1u};
  const uint32_t low_max =
      (UINT32_C(1) << (geometry->base_remainder_bits - level)) - 1u;
  const uint32_t values[] = {0u, 1u, low_max / 2u, low_max - 1u, low_max};
  for (size_t c = 0u; c < 4u; ++c) {
    for (uint32_t pivot = 0u; pivot < geometry->minibuckets; ++pivot) {
      bcf_x_record_t records[64] = {{0}};
      const uint32_t count = counts[c];
      assert(count <= 64u);
      uint32_t max_m = 0u, max_r = 0u;
      for (uint32_t i = 0u; i < count; ++i) {
        records[i] = (bcf_x_record_t){
            .minibucket = i % 3u == 0u ? pivot / 2u : pivot,
            .low_remainder = values[(i * 3u) % 5u],
            .length = i % (level + 1u)};
        records[i].extension = i & ((1u << records[i].length) - 1u);
        if (records[i].minibucket > max_m ||
            (records[i].minibucket == max_m && records[i].low_remainder > max_r)) {
          max_m = records[i].minibucket;
          max_r = records[i].low_remainder;
        }
      }
      /* Stable grouping preserves unsorted remainder/tag order within runs. */
      bcf_x_record_t grouped[64];
      uint32_t n = 0u;
      for (uint32_t m = 0u; m < geometry->minibuckets; ++m)
        for (uint32_t i = 0u; i < count; ++i)
          if (records[i].minibucket == m) grouped[n++] = records[i];
      uint8_t image[64];
      if (!oracle_x_encode_bucket(layout, false, grouped, count, image)) {
        assert(count > layout->front_capacity);
        continue; /* Above-threshold mixed widths need not fit every level. */
      }
      /* The general oracle encoder sorts pairs. After its independent fit
       * check, encode our original grouped order instead. */
      memset(image, 0, sizeof(image));
      const uint32_t lengths = geometry->minibuckets + count;
      const uint32_t tag_bits = level < 2u ? level : 2u;
      const uint32_t low_bits = geometry->base_remainder_bits - level;
      uint32_t payload = lengths + tag_bits * count;
      for (uint32_t i = 0u; i < count; ++i) {
        oracle_bits_set(image, grouped[i].minibucket + i, 1u, 1u);
        if (tag_bits != 0u)
          oracle_bits_set(image, lengths + tag_bits * i, tag_bits, grouped[i].length);
        const uint32_t width = low_bits + grouped[i].length;
        oracle_bits_set(image, payload, width, grouped[i].low_remainder |
            (grouped[i].extension << low_bits));
        payload += width;
      }
      if (geometry->concurrent && (pivot & 1u)) image[63] |= 0x80u;
      uint8_t before[64];
      memcpy(before, image, sizeof(before));
      for (uint32_t m = 0u; m < geometry->minibuckets; ++m) {
        for (size_t v = 0u; v < 5u; ++v) {
          for (uint32_t extension = 0u; extension < (1u << level); ++extension) {
            const bcf_x_record_t query = {.minibucket = m,
                .low_remainder = values[v], .extension = extension, .length = level};
            bool found = false;
            for (uint32_t i = 0u; i < count; ++i)
              found |= records[i].minibucket == m &&
                  records[i].low_remainder == values[v] &&
                  ((records[i].extension ^ extension) &
                   ((1u << records[i].length) - 1u)) == 0u;
            bcf_x_test_front_verdict_t expected = found ? BCF_X_TEST_FRONT_HIT
                : count < layout->front_capacity || m < max_m ||
                  (m == max_m && values[v] < max_r)
                    ? BCF_X_TEST_FRONT_DEFINITIVE_MISS
                    : BCF_X_TEST_FRONT_REQUIRES_BACKYARD;
            if (level == 0u) {
              /* The two-stage X0 path uses the packed field comparison. */
              uint32_t observed = UINT32_MAX;
              assert(bcf_x_test_front_verdict_reference(image, geometry, level,
                  layout->front_capacity, &query, &observed) == expected);
              assert(observed == count);
            }
            for (unsigned packed = 0u; packed < 2u; ++packed) {
              uint32_t observed = UINT32_MAX;
              assert(bcf_x_test_front_verdict_fused(image, geometry, level,
                  layout->front_capacity, &query, packed != 0u, &observed) == expected);
              assert(observed == count);
            }
          }
        }
      }
      assert(memcmp(image, before, sizeof(image)) == 0);
    }
  }
}

/* Independent bit-by-bit construction: preserves occurrence order and does
 * not use the production shift, length-prefix or separator selectors. */
static uint32_t oracle_private_delete_image(
    uint8_t image[64], const bcf_x_geometry_t *geometry, uint32_t level,
    bool backyard, const bcf_x_record_t *records, uint32_t count,
    uint32_t skip) {
  const uint32_t remaining = count - (skip < count ? 1u : 0u);
  const uint32_t lengths = geometry->minibuckets + remaining;
  const uint32_t tag_bits = level < 2u ? level : 2u;
  const uint32_t low_bits = geometry->base_remainder_bits - level;
  uint32_t payload = lengths + remaining * tag_bits;
  memset(image, 0, 64u);
  for (uint32_t i = 0u, ordinal = 0u; i < count; ++i) {
    if (i == skip)
      continue;
    const bcf_x_record_t *record = &records[i];
    oracle_bits_set(image, record->minibucket + ordinal, 1u, 1u);
    oracle_bits_set(image, lengths + ordinal * tag_bits, tag_bits,
                    record->length);
    const uint32_t width = low_bits + record->length + (backyard ? 4u : 0u);
    oracle_bits_set(image, payload, width,
                    record->low_remainder | (record->extension << low_bits) |
                        (backyard ? record->crumb << (low_bits + record->length)
                                  : 0u));
    payload += width;
    ++ordinal;
  }
  return payload;
}

/* Encode the entire image independently, including inactive bytes. The fitted
 * production kernel must only receive independently representable fixtures. */
static void test_variable_x_private_fitted_encoding(void) {
  for (unsigned profile = 0u; profile < 3u; ++profile) {
    bcf_x_geometry_t geometry;
    assert(bcf_x_geometry((bcf_x_profile_t)profile, &geometry));
    const uint32_t usable = geometry.concurrent ? 511u : 512u;
    for (uint32_t level = 0u; level <= geometry.maximum_x; ++level) {
      for (unsigned back = 0u; back < 2u; ++back) {
        const uint32_t base_width = 1u + (level < 2u ? level : 2u) +
            geometry.base_remainder_bits - level + (back ? 4u : 0u);
        for (uint32_t count = 0u; count <= 64u; ++count) {
          for (unsigned pattern = 0u; pattern < 5u; ++pattern) {
            for (unsigned distribution = 0u; distribution < 3u; ++distribution) {
              bcf_x_record_t records[64] = {{0}}, saved[64];
              uint32_t bits = geometry.minibuckets + count * base_width;
              for (uint32_t i = 0u; i < count; ++i) {
                uint32_t length = pattern == 0u ? 0u : pattern == 1u ? level
                    : pattern == 2u ? i % (level + 1u)
                    : pattern == 3u ? ((i & 1u) ? 0u : level) : 0u;
                /* Exact terminal extents where the remaining fragment fits
                 * the last tag; L3/TX front reaches all seven byte63 bits. */
                if (pattern == 4u && i + 1u == count && bits <= usable &&
                    usable - bits <= level)
                  length = usable - bits;
                records[i] = (bcf_x_record_t){
                    .minibucket = distribution == 0u ? 0u
                        : distribution == 1u ? geometry.minibuckets - 1u
                        : (i * geometry.minibuckets) / (count ? count : 1u),
                    .low_remainder = (1u << (geometry.base_remainder_bits - level)) - 1u,
                    .extension = (1u << length) - 1u,
                    .length = length, .crumb = back ? i % 16u : 0u};
                bits += length;
              }
              if (bits > usable)
                continue;
              memcpy(saved, records, sizeof(saved));
              uint8_t expected[64];
              assert(oracle_private_delete_image(expected, &geometry, level,
                  back != 0u, records, count, UINT32_MAX) == bits);
              for (unsigned locked = 0u; locked < 2u; ++locked) {
                uint8_t reference[64], direct[64], wanted[64];
                memset(reference, 0xa5, sizeof(reference));
                if (geometry.concurrent)
                  reference[63] = (uint8_t)(0x7fu | (locked ? 0x80u : 0u));
                memcpy(direct, reference, sizeof(direct));
                memcpy(wanted, expected, sizeof(wanted));
                if (geometry.concurrent && locked)
                  wanted[63] |= UINT8_C(0x80);
                assert(bcf_x_test_encode_fitted_private(reference,
                    (bcf_x_profile_t)profile, back != 0u, level, records,
                    count, false));
                assert(bcf_x_test_encode_fitted_private(direct,
                    (bcf_x_profile_t)profile, back != 0u, level, records,
                    count, true));
                assert(memcmp(reference, wanted, sizeof(wanted)) == 0);
                assert(memcmp(direct, wanted, sizeof(wanted)) == 0);
                if (back == 0u) {
                  uint8_t seeded[64];
                  memset(seeded, 0xa5, sizeof(seeded));
                  if (geometry.concurrent)
                    seeded[63] = (uint8_t)(0x7fu | (locked ? 0x80u : 0u));
                  assert(bcf_x_test_seed_front_private(seeded,
                      (bcf_x_profile_t)profile, level, records, count));
                  assert(memcmp(seeded, wanted, sizeof(wanted)) == 0);
                }
                assert(memcmp(records, saved, sizeof(saved)) == 0);
              }
            }
          }
        }
        uint8_t image[64], before[64];
        memset(image, 0xa5, sizeof(image));
        memcpy(before, image, sizeof(before));
        bcf_x_record_t invalid[65] = {{0}};
        for (unsigned direct = 0u; direct < 2u; ++direct) {
          assert(!bcf_x_test_encode_fitted_private(image,
              (bcf_x_profile_t)profile, back != 0u, level, NULL, 1u, direct));
          assert(!bcf_x_test_encode_fitted_private(image,
              (bcf_x_profile_t)profile, back != 0u, level, invalid, 65u, direct));
          assert(!bcf_x_test_encode_fitted_private(image,
              (bcf_x_profile_t)profile, back != 0u, level, invalid, 64u, direct));
          assert(!bcf_x_test_encode_fitted_private(image,
              (bcf_x_profile_t)profile, back != 0u, 4u, invalid, 0u, direct));
          invalid[0].length = level + 1u;
          assert(!bcf_x_test_encode_fitted_private(image,
              (bcf_x_profile_t)profile, back != 0u, level, invalid, 1u, direct));
          invalid[0].length = 0u;
          invalid[0].minibucket = geometry.minibuckets;
          assert(!bcf_x_test_encode_fitted_private(image,
              (bcf_x_profile_t)profile, back != 0u, level, invalid, 1u, direct));
          invalid[0].minibucket = 0u;
          invalid[0].extension = 1u;
          assert(!bcf_x_test_encode_fitted_private(image,
              (bcf_x_profile_t)profile, back != 0u, level, invalid, 1u, direct));
          invalid[0].extension = 0u;
          invalid[0].low_remainder = 1u << (geometry.base_remainder_bits - level);
          assert(!bcf_x_test_encode_fitted_private(image,
              (bcf_x_profile_t)profile, back != 0u, level, invalid, 1u, direct));
          invalid[0].low_remainder = 0u;
          invalid[0].crumb = back ? 16u : 1u;
          assert(!bcf_x_test_encode_fitted_private(image,
              (bcf_x_profile_t)profile, back != 0u, level, invalid, 1u, direct));
          invalid[0].crumb = 0u;
          invalid[0].minibucket = 1u;
          assert(!bcf_x_test_encode_fitted_private(image,
              (bcf_x_profile_t)profile, back != 0u, level, invalid, 2u, direct));
          invalid[0].minibucket = 0u;
          assert(memcmp(image, before, sizeof(before)) == 0);
        }
      }
    }
  }
  uint8_t image[64], before[64];
  memset(image, 0xa5, sizeof(image));
  memcpy(before, image, sizeof(before));
  assert(!bcf_x_test_encode_fitted_private(image, (bcf_x_profile_t)99u,
      false, 0u, NULL, 0u, true));
  assert(!bcf_x_test_encode_fitted_private(NULL, BCF_X_PROFILE_52T,
      false, 0u, NULL, 0u, true));
  assert(memcmp(image, before, sizeof(image)) == 0);
}

static void test_variable_x_private_delete_image(void) {
  for (unsigned profile = 0u; profile < 3u; ++profile) {
    bcf_x_geometry_t geometry;
    assert(bcf_x_geometry((bcf_x_profile_t)profile, &geometry));
    const uint32_t usable = geometry.concurrent ? 511u : 512u;
    for (uint32_t level = 0u; level <= geometry.maximum_x; ++level) {
      for (unsigned backyard = 0u; backyard < 2u; ++backyard) {
        const bcf_x_record_t miss = {.minibucket = 0u, .length = level};
        /* Kind one is a valid empty image; the other fixtures are malformed. */
        for (unsigned kind = 0u; kind < 4u; ++kind) {
          uint8_t original[64] = {0}, direct[64], staged[64];
          if (kind == 0u)
            memset(original, 0xff, sizeof(original)); /* No separators. */
          else if (kind == 2u)
            memset(original, 0xff, 8u); /* Impossible payload extent. */
          else if (kind == 3u) {
            if (level != 2u)
              continue;
            /* One record, but level two cannot represent length tag three. */
            oracle_bits_set(original, 0u, 1u, 1u);
            oracle_bits_set(original, geometry.minibuckets + 1u, 2u, 3u);
          }
          memcpy(direct, original, 64u);
          memcpy(staged, original, 64u);
          bcf_x_record_t a, b, sentinel;
          memset(&sentinel, 0xa5, sizeof(sentinel));
          a = b = sentinel;
          assert(!bcf_vx_bucket_delete(staged, &geometry, backyard != 0u,
                                      level, &miss, &a));
          assert(bcf_x_test_delete_private_result(direct, &geometry,
              backyard != 0u, level, &miss, &b) == (kind == 1u ? 0 : -1));
          if (!backyard) {
            uint8_t known[64];
            memcpy(known, original, 64u);
            bcf_x_record_t c = sentinel;
            assert(bcf_x_test_delete_private_front_extent_result(
                known, &geometry, level, &miss, &c) == (kind == 1u ? 0 : -1));
            assert(memcmp(known, original, 64u) == 0);
            assert(memcmp(&c, &sentinel, sizeof(c)) == 0);
          }
          assert(memcmp(staged, original, 64u) == 0);
          assert(memcmp(direct, original, 64u) == 0);
          assert(memcmp(&a, &sentinel, sizeof(a)) == 0);
          assert(memcmp(&b, &sentinel, sizeof(b)) == 0);
        }
        if (level == 2u) {
          /* Empty target zero, with an illegal X3 tag in unrelated run one.
           * Metadata absence must not decode that tag or authorize an edit. */
          uint8_t original[64] = {0}, direct[64];
          oracle_bits_set(original, 1u, 1u, 1u);
          oracle_bits_set(original, geometry.minibuckets + 1u, 2u, 3u);
          if (geometry.concurrent)
            original[63] = UINT8_C(0xff);
          memcpy(direct, original, 64u);
          bcf_x_record_t removed, sentinel;
          memset(&sentinel, 0xa5, sizeof(sentinel));
          removed = sentinel;
          assert(bcf_x_test_delete_private_result(direct, &geometry,
              backyard != 0u, level, &miss, &removed) == 0);
          assert(memcmp(direct, original, 64u) == 0);
          assert(memcmp(&removed, &sentinel, sizeof(removed)) == 0);
          if (!backyard) {
            assert(bcf_x_test_delete_private_front_extent_result(
                direct, &geometry, level, &miss, &removed) == 0);
            assert(memcmp(direct, original, 64u) == 0);
            assert(memcmp(&removed, &sentinel, sizeof(removed)) == 0);
          }
        }
        /* Include unary metadata ends below, at and above the word boundary.
         * Oversized physical fixtures are excluded by independent arithmetic. */
        const uint32_t base_width = 1u + (level < 2u ? level : 2u) +
            geometry.base_remainder_bits - level + (backyard ? 4u : 0u);
        const uint32_t counts[] = {0u, 1u, 5u, geometry.front_capacity - 1u,
            geometry.front_capacity, geometry.front_capacity + 1u,
            64u - geometry.minibuckets, 65u - geometry.minibuckets,
            (usable - geometry.minibuckets) / base_width,
            (usable - geometry.minibuckets) / (base_width + level)};
        for (size_t c = 0u; c < sizeof(counts) / sizeof(counts[0]); ++c) {
          const uint32_t count = counts[c];
          for (unsigned pattern = 0u; pattern < 4u; ++pattern) {
            for (unsigned distribution = 0u; distribution < 3u; ++distribution) {
              bcf_x_record_t records[64] = {{0}};
              uint32_t bits = geometry.minibuckets + count *
                  (1u + (level < 2u ? level : 2u) +
                   geometry.base_remainder_bits - level + (backyard ? 4u : 0u));
              for (uint32_t i = 0u; i < count; ++i) {
                const uint32_t length = pattern == 0u ? 0u
                    : pattern == 1u ? level
                    : pattern == 2u ? i % (level + 1u)
                                    : (i & 1u) ? 0u : level;
                records[i] = (bcf_x_record_t){
                    .minibucket = distribution == 0u ? 0u
                        : distribution == 1u ? geometry.minibuckets - 1u
                                            : i * geometry.minibuckets / count,
                    .low_remainder = i / 3u,
                    .extension = (i * 3u) & ((1u << length) - 1u),
                    .length = length, .crumb = backyard ? i % 3u : 0u};
                bits += length;
              }
              if (bits > usable)
                continue;
              uint8_t original[64];
              assert(oracle_private_delete_image(original, &geometry, level,
                  backyard != 0u, records, count, UINT32_MAX) == bits);
              /* Dirty inactive bytes must be preserved on failure and cleared
               * on success. TX's lock bit is outside the logical image. */
              for (uint32_t bit = bits; bit < 512u; ++bit)
                oracle_bits_set(original, bit, 1u, (bit + pattern) & 1u);
              for (uint32_t mini = 0u; mini < geometry.minibuckets; ++mini) {
                for (unsigned probe = 0u; probe < 4u; ++probe) {
                  const bcf_x_record_t query = {.minibucket = mini,
                      .low_remainder = probe == 3u ? UINT32_MAX : probe,
                      .extension = probe & ((1u << level) - 1u), .length = level,
                      .crumb = backyard ? probe % 3u : 0u};
                  uint32_t selected = UINT32_MAX;
                  for (uint32_t i = 0u; i < count; ++i)
                    if (records[i].minibucket == query.minibucket &&
                        records[i].low_remainder == query.low_remainder &&
                        (!backyard || records[i].crumb == query.crumb) &&
                        (((records[i].extension ^ query.extension) &
                          ((1u << records[i].length) - 1u)) == 0u) &&
                        (selected == UINT32_MAX ||
                         records[i].length > records[selected].length))
                      selected = i;
                  uint8_t expected[64], staged[64], direct[64];
                  memcpy(expected, original, 64u);
                  if (selected != UINT32_MAX) {
                    (void)oracle_private_delete_image(expected, &geometry,
                        level, backyard != 0u, records, count, selected);
                    if (geometry.concurrent)
                      expected[63] |= original[63] & UINT8_C(0x80);
                  }
                  memcpy(staged, original, 64u);
                  memcpy(direct, original, 64u);
                  bcf_x_record_t a, b, sentinel;
                  memset(&sentinel, 0xa5, sizeof(sentinel));
                  a = b = sentinel;
                  const bool ra = bcf_vx_bucket_delete(staged, &geometry,
                      backyard != 0u, level, &query, &a);
                  const int private_result = bcf_x_test_delete_private_result(
                      direct, &geometry, backyard != 0u, level, &query, &b);
                  const bool rb = private_result == 1;
                  assert(private_result == (selected != UINT32_MAX ? 1 : 0));
                  if (!backyard) {
                    uint8_t known[64];
                    memcpy(known, original, 64u);
                    bcf_x_record_t c = sentinel;
                    assert(bcf_x_test_delete_private_front_extent_result(
                        known, &geometry, level, &query, &c) == private_result);
                    assert(memcmp(known, direct, 64u) == 0);
                    assert(memcmp(&c, &b, sizeof(c)) == 0);
                  }
                  assert(ra == rb && rb == (selected != UINT32_MAX));
                  assert(memcmp(expected, direct, 64u) == 0);
                  assert(memcmp(staged, direct, 64u) == 0);
                  if (rb) {
                    assert(a.minibucket == records[selected].minibucket &&
                           a.low_remainder == records[selected].low_remainder &&
                           a.extension == records[selected].extension &&
                           a.length == records[selected].length &&
                           a.crumb == records[selected].crumb);
                    assert(memcmp(&a, &b, sizeof(a)) == 0);
                  } else {
                    assert(memcmp(&a, &sentinel, sizeof(a)) == 0);
                    assert(memcmp(&b, &sentinel, sizeof(b)) == 0);
                  }
                }
              }
            }
          }
        }
      }
    }
  }
}

/* The front's bounded packets must select only their requested tag bits.
 * Use a bit-by-bit oracle across every alignment; bytes outside the selected
 * range remain dirty, including private-image terminal-byte data. */
static void test_variable_x_front_prefix_packets(void) {
  static const uint32_t counts[] = {0u, 1u, 15u, 16u, 17u, 31u, 32u, 33u,
                                    63u, 64u};
  for (uint32_t pattern = 0u; pattern < 4u; ++pattern) {
    uint8_t image[64], saved[64];
    for (uint32_t byte = 0u; byte < 64u; ++byte)
      image[byte] = pattern == 0u ? 0u : pattern == 1u ? UINT8_MAX
          : pattern == 2u ? UINT8_C(0x55)
                          : (uint8_t)(byte * 37u + 19u);
    memcpy(saved, image, sizeof(saved));
    for (uint32_t level = 1u; level <= 3u; ++level) {
      const uint32_t tag_bits = level == 1u ? 1u : 2u;
      for (uint32_t bit = 0u; bit <= 512u; ++bit) {
        for (size_t c = 0u; c < sizeof(counts) / sizeof(counts[0]); ++c) {
          const uint32_t count = counts[c];
          if (count * tag_bits > 512u - bit)
            continue;
          uint32_t expected = 0u;
          bool valid = true;
          for (uint32_t i = 0u; i < count; ++i) {
            const uint32_t tag = oracle_bits_get(image, bit + i * tag_bits,
                                                 tag_bits);
            expected += tag;
            valid = valid && tag <= level;
          }
          for (uint32_t packed = 0u; packed < 2u; ++packed) {
            uint32_t got = UINT32_C(0x12345678);
            assert(bcf_x_test_front_prefix_sum(image, bit, count, tag_bits,
                level, packed != 0u, &got) == valid);
            assert(got == (valid ? expected : UINT32_C(0x12345678)));
            assert(memcmp(image, saved, sizeof(image)) == 0);
          }
        }
      }
    }
  }

  /* A bad tag after a valid packet must leave the output untouched, while
   * the shorter prefix must ignore that adjacent tag. */
  for (uint32_t boundary = 16u; boundary <= 32u; boundary += 16u) {
    uint8_t image[64], saved[64];
    memset(image, 0x55, sizeof(image));
    oracle_bits_set(image, 63u + boundary * 2u, 2u, 3u);
    memcpy(saved, image, sizeof(saved));
    for (uint32_t packed = 0u; packed < 2u; ++packed) {
      uint32_t got = 0u;
      assert(bcf_x_test_front_prefix_sum(image, 63u, boundary, 2u, 2u,
                                         packed != 0u, &got));
      assert(got == boundary * 2u);
      got = UINT32_C(0x12345678);
      assert(!bcf_x_test_front_prefix_sum(image, 63u, boundary + 1u, 2u, 2u,
                                          packed != 0u, &got));
      assert(got == UINT32_C(0x12345678));
      assert(memcmp(image, saved, sizeof(image)) == 0);
    }
  }
}

static void test_variable_x_overflow_suffix(void) {
  const bcf_x_profile_t profiles[] = {
      BCF_X_PROFILE_53, BCF_X_PROFILE_36, BCF_X_PROFILE_52T};
  for (size_t p = 0u; p < sizeof(profiles) / sizeof(profiles[0]); ++p) {
    bcf_x_geometry_t geometry;
    assert(bcf_x_geometry(profiles[p], &geometry));
    for (uint32_t level = 0u; level <= geometry.maximum_x; ++level) {
      const uint32_t low = geometry.base_remainder_bits - level;
      const uint32_t tags = level < 2u ? level : 2u;
      const uint32_t usable = geometry.concurrent ? 511u : 512u;
      for (uint32_t shape = 0u; shape < 128u; ++shape) {
        bcf_x_record_t records[64], output[64], sentinel[64];
        uint32_t count = 0u, used = geometry.minibuckets;
        for (uint32_t i = 0u; i < shape % 65u; ++i) {
          const uint32_t length = (i + shape) % (level + 1u);
          const uint32_t bits = 1u + tags + low + length;
          if (bits > usable - used)
            break;
          records[count++] = (bcf_x_record_t){
              .minibucket = shape % 3u == 0u ? 0u
                  : shape % 3u == 1u ? geometry.minibuckets - 1u
                  : i * (geometry.minibuckets - 1u) / 64u,
              .low_remainder = (i * 37u + shape) &
                  ((UINT32_C(1) << low) - 1u),
              .extension = shape & ((UINT32_C(1) << length) - 1u),
              .length = length};
          used += bits;
        }
        uint8_t image[64], saved[64];
        oracle_private_delete_image(image, &geometry, level, false, records,
                                     count, UINT32_MAX);
        for (uint32_t bit = used; bit < 512u; ++bit)
          oracle_bits_set(image, bit, 1u, (bit + shape) & 1u);
        if (geometry.concurrent)
          image[63] |= UINT8_C(0x80);
        memcpy(saved, image, sizeof(saved));
        for (uint32_t mini = 0u; mini < geometry.minibuckets; ++mini) {
          for (uint32_t i = 0u; i < 64u; ++i)
            sentinel[i] = (bcf_x_record_t){.minibucket = UINT32_MAX};
          memcpy(output, sentinel, sizeof(output));
          const bcf_x_record_t query = {.minibucket = mini, .length = level};
          uint32_t begin = UINT32_MAX, n = UINT32_MAX, extent = UINT32_MAX;
          assert(bcf_x_test_overflow_suffix(image, &geometry, level, &query,
                                             output, &begin, &n, &extent));
          uint32_t expected = count;
          if (count != 0u && mini <= records[count - 1u].minibucket) {
            expected = count - 1u;
            while (expected != 0u && records[expected - 1u].minibucket ==
                       records[count - 1u].minibucket)
              --expected;
          }
          assert(begin == expected && n == count && extent == used);
          for (uint32_t i = 0u; i < begin; ++i)
            assert(memcmp(&output[i], &sentinel[i], sizeof(output[i])) == 0);
          for (uint32_t i = begin; i < count; ++i) {
            assert(output[i].minibucket == records[i].minibucket);
            assert(output[i].low_remainder == records[i].low_remainder);
            assert(output[i].extension == records[i].extension);
            assert(output[i].length == records[i].length);
            assert(output[i].crumb == 0u);
          }
          assert(memcmp(image, saved, sizeof(saved)) == 0);
        }
      }
      /* Bad metadata or an illegal L2 tag must not materialize a suffix. */
      uint8_t malformed[64], saved[64];
      bcf_x_record_t untouched[64], output[64];
      for (uint32_t i = 0u; i < 64u; ++i)
        untouched[i] = (bcf_x_record_t){.minibucket = UINT32_MAX};
      memset(malformed, 0xff, sizeof(malformed));
      memcpy(saved, malformed, sizeof(saved));
      memcpy(output, untouched, sizeof(output));
      const bcf_x_record_t query = {.minibucket = 0u, .length = level};
      uint32_t begin = UINT32_MAX, n = UINT32_MAX, extent = UINT32_MAX;
      assert(!bcf_x_test_overflow_suffix(malformed, &geometry, level,
          &query, output, &begin, &n, &extent));
      assert(begin == UINT32_MAX && n == UINT32_MAX && extent == UINT32_MAX);
      assert(memcmp(output, untouched, sizeof(output)) == 0);
      assert(memcmp(malformed, saved, sizeof(saved)) == 0);
      if (level == 2u) {
        memset(malformed, 0, sizeof(malformed));
        oracle_bits_set(malformed, 0u, 1u, 1u);
        oracle_bits_set(malformed, geometry.minibuckets + 1u, 2u, 3u);
        assert(!bcf_x_test_overflow_suffix(malformed, &geometry, level,
            &query, output, &begin, &n, &extent));
        assert(memcmp(output, untouched, sizeof(output)) == 0);
      }
    }
  }
}

static void test_variable_x_fused_front_verdict(void) {
  test_variable_x_overflow_suffix();
  test_variable_x_front_prefix_packets();
  static const bcf_x_profile_t profiles[] = {BCF_X_PROFILE_53,
                                             BCF_X_PROFILE_36,
                                             BCF_X_PROFILE_52T};
  for (size_t p = 0u; p < sizeof(profiles) / sizeof(profiles[0]); ++p) {
    bcf_x_geometry_t geometry;
    assert(bcf_x_geometry(profiles[p], &geometry));
    for (uint32_t level = 0u; level <= geometry.maximum_x; ++level) {
      const uint32_t base_fronts = 4u;
      bcf_x_table_t *table =
          bcf_x_table_create(profiles[p], base_fronts, level);
      bcf_x_test_layout_t layout;
      assert(table != NULL && bcf_x_test_layout(table, &layout));
      test_variable_x_front_boundary_matrix(&geometry, &layout, level);
      /* Exercise both tag orders and an unsorted terminal run. Use a
       * threshold of two to test strict pruning inside the fast window. */
      for (uint32_t a = 0u; a <= level; ++a) {
        for (uint32_t b = 0u; b <= level; ++b) {
          const bcf_x_record_t pair[2] = {
              {.low_remainder = 5u, .length = a},
              {.low_remainder = 3u, .length = b, .extension = (1u << b) - 1u}};
          uint8_t image[64];
          assert(oracle_x_encode_bucket(&layout, false, pair, 2u, image));
          for (uint32_t r = 2u; r <= 6u; ++r) {
            for (uint32_t x = 0u; x < (1u << level); ++x) {
              const bcf_x_record_t q = {
                  .low_remainder = r, .length = level, .extension = x};
              const bool hit = (r == 5u && (x & ((1u << a) - 1u)) == 0u) ||
                  (r == 3u && (x & pair[1].extension) == pair[1].extension);
              const bcf_x_test_front_verdict_t expected =
                  hit ? BCF_X_TEST_FRONT_HIT :
                  r < 5u ? BCF_X_TEST_FRONT_DEFINITIVE_MISS :
                           BCF_X_TEST_FRONT_REQUIRES_BACKYARD;
              assert(bcf_x_test_front_verdict_fused(
                  image, &geometry, level, 2u, &q, true, NULL) == expected);
            }
          }
        }
      }
      if (level == 2u) {
        /* Preparing the target's first tag must not bypass rejection of an
         * illegal preceding tag, or of that first target tag itself. */
        const bcf_x_record_t records[2] = {
            {.minibucket = 0u},
            {.minibucket = geometry.minibuckets - 1u}};
        const bcf_x_record_t query = {
            .minibucket = geometry.minibuckets - 1u, .length = level};
        for (uint32_t bad = 0u; bad < 2u; ++bad) {
          uint8_t image[64], saved[64];
          oracle_private_delete_image(image, &geometry, level, false, records,
                                       2u, UINT32_MAX);
          oracle_bits_set(image, geometry.minibuckets + 2u + bad * 2u, 2u, 3u);
          if (geometry.concurrent)
            image[63] |= UINT8_C(0x80);
          memcpy(saved, image, sizeof(saved));
          for (unsigned packed = 0u; packed < 2u; ++packed)
            assert(bcf_x_test_front_verdict_fused(image, &geometry, level,
                layout.front_capacity, &query, packed != 0u, NULL) ==
                BCF_X_TEST_FRONT_INVALID);
          assert(memcmp(image, saved, sizeof(image)) == 0);
        }
      }
      const uint32_t low_bits = geometry.base_remainder_bits - level;
      const uint32_t low_mask = (UINT32_C(1) << low_bits) - 1u;

      /* Spread distinct structural pairs over every front while retaining
       * every legal width at the current level. */
      for (uint32_t front = 0u; front < layout.front_count; ++front) {
        for (uint32_t ordinal = 0u; ordinal < 12u; ++ordinal) {
          const uint32_t length = level == 0u ? 0u : ordinal % (level + 1u);
          bcf_x_decoded_t decoded = {
              .front_bucket = front,
              .minibucket = (ordinal * 7u + front) % geometry.minibuckets,
              .low_remainder = (ordinal * 37u + front * 11u) & low_mask,
              .extension = length == 0u ? 0u
                                        : (ordinal * 3u) &
                                              ((UINT32_C(1) << length) - 1u),
              .length = length,
          };
          uint64_t key;
          assert(bcf_x_encode(&geometry, base_fronts, level, &decoded, &key));
          assert(bcf_x_table_insert(table, key, length) == BCF_OK);
        }
      }
      assert(bcf_x_table_validate(table));

      for (uint32_t front = 0u; front < layout.front_count; ++front) {
        uint8_t image[64];
        uint32_t lengths = 0u, count = 0u;
        assert(bcf_x_test_copy_bucket(table, false, front, image));
        assert(bcf_x_test_metadata_extent(image, geometry.minibuckets,
                                          &lengths, &count));
        for (uint32_t prefix = 0u; prefix <= count; ++prefix) {
          uint32_t scalar = UINT32_MAX, packed = UINT32_MAX;
          assert(bcf_x_test_front_prefix_sum(
              image, lengths, prefix,
              level < 2u ? level : 2u, level, false, &scalar));
          assert(bcf_x_test_front_prefix_sum(
              image, lengths, prefix,
              level < 2u ? level : 2u, level, true, &packed));
          assert(scalar == packed);
        }
        for (uint32_t minibucket = 0u;
             minibucket < geometry.minibuckets; ++minibucket) {
          for (uint32_t probe = 0u; probe < 4u; ++probe) {
            bcf_x_record_t query = {
                .minibucket = minibucket,
                .low_remainder =
                    (probe == 0u ? 0u
                                  : probe == 1u ? low_mask
                                                : (front * 29u +
                                                   minibucket * 13u + probe)) &
                        low_mask,
                .extension = probe * 3u,
                .length = level,
            };
            uint32_t reference_count = UINT32_MAX;
            uint32_t scalar_count = UINT32_MAX;
            uint32_t packed_count = UINT32_MAX;
            bcf_x_test_front_verdict_t reference =
                bcf_x_test_front_verdict_reference(
                    image, &geometry, level, layout.front_capacity, &query,
                    &reference_count);
            bcf_x_test_front_verdict_t scalar = bcf_x_test_front_verdict_fused(
                image, &geometry, level, layout.front_capacity, &query, false,
                &scalar_count);
            bcf_x_test_front_verdict_t packed = bcf_x_test_front_verdict_fused(
                image, &geometry, level, layout.front_capacity, &query, true,
                &packed_count);
            assert(reference == scalar && scalar == packed);
            assert(reference_count == scalar_count &&
                   scalar_count == packed_count);
          }
        }

        /* A malformed separator image has a defined private result rather
         * than being silently classified as a definitive miss. */
        if (front == 0u) {
          uint8_t malformed[64];
          memcpy(malformed, image, sizeof(malformed));
          memset(malformed, UINT8_C(0xff), 16u);
          const bcf_x_record_t query = {.minibucket = 0u};
          assert(bcf_x_test_front_verdict_fused(
                     malformed, &geometry, level, layout.front_capacity,
                     &query, true, NULL) ==
                 BCF_X_TEST_FRONT_INVALID);
        }
      }

      /* Structural equality after an extension-predicate miss remains a
       * backyard candidate once the front reaches its level-specific
       * guaranteed-fit threshold.  This direct, independently encoded image
       * makes that equality the terminal pair for every X profile/level. */
      if (level != 0u) {
        bcf_x_record_t equality_records[64] = {{0}};
        assert(layout.front_capacity <= 64u);
        for (uint32_t i = 0u; i < layout.front_capacity; ++i)
          equality_records[i] = (bcf_x_record_t){.minibucket = 0u,
                                                  .low_remainder = 0u,
                                                  .extension = 0u,
                                                  .length = level};
        uint8_t equality_image[64];
        assert(oracle_x_encode_bucket(&layout, false, equality_records,
                                      layout.front_capacity, equality_image));
        const bcf_x_record_t equality_query = {
            .minibucket = 0u, .low_remainder = 0u, .extension = 1u,
            .length = level};
        uint32_t reference_count = UINT32_MAX, scalar_count = UINT32_MAX,
                 packed_count = UINT32_MAX;
        assert(bcf_x_test_front_verdict_reference(
                   equality_image, &geometry, level, layout.front_capacity,
                   &equality_query, &reference_count) ==
               BCF_X_TEST_FRONT_REQUIRES_BACKYARD);
        assert(bcf_x_test_front_verdict_fused(
                   equality_image, &geometry, level, layout.front_capacity,
                   &equality_query, false, &scalar_count) ==
               BCF_X_TEST_FRONT_REQUIRES_BACKYARD);
        assert(bcf_x_test_front_verdict_fused(
                   equality_image, &geometry, level, layout.front_capacity,
                   &equality_query, true, &packed_count) ==
               BCF_X_TEST_FRONT_REQUIRES_BACKYARD);
        assert(reference_count == layout.front_capacity &&
               scalar_count == layout.front_capacity &&
               packed_count == layout.front_capacity);
      }
      bcf_x_table_destroy(table);
    }
  }
}

static void test_variable_x_independent_fit_policy(void) {
  static const bcf_x_profile_t profiles[] = {BCF_X_PROFILE_53,
                                             BCF_X_PROFILE_36,
                                             BCF_X_PROFILE_52T};
  for (size_t p = 0u; p < sizeof(profiles) / sizeof(profiles[0]); ++p) {
    bcf_x_geometry_t geometry;
    assert(bcf_x_geometry(profiles[p], &geometry));
    for (uint32_t level = 1u; level <= 3u; ++level) {
      const uint32_t low_bits = geometry.base_remainder_bits - level;
      const uint32_t usable = geometry.concurrent ? 511u : 512u;
      const uint32_t length_bits = oracle_x_length_bits(level);
      const uint32_t front_capacity =
          (usable - geometry.minibuckets) /
          (1u + length_bits + geometry.base_remainder_bits);
      const uint32_t base_maximum_bits =
          geometry.minibuckets +
          front_capacity *
              (1u + length_bits + low_bits + level);
      assert(base_maximum_bits <= usable);
      for (uint32_t expected_length = 0u; expected_length <= level;
           ++expected_length) {
        bcf_x_table_t *table =
            bcf_x_table_create(profiles[p], 1u, level);
        bcf_x_test_layout_t layout;
        assert(table != NULL && bcf_x_test_layout(table, &layout));
        assert(layout.front_capacity == front_capacity);
        bcf_x_decoded_t dummy = {.front_bucket = 0u,
                                 .minibucket = 0u,
                                 .low_remainder = 0u,
                                 .extension = 0u,
                                 .length = level};
        uint64_t dummy_key;
        assert(bcf_x_encode(&geometry, 1u, level, &dummy, &dummy_key));
        for (uint32_t i = 0u; i < front_capacity; ++i)
          assert(bcf_x_table_insert(table, dummy_key, level) == BCF_OK);

        /* One unary occupancy bit plus the active level's length code and
         * the packed remainder/extension payload is the exact extra space
         * required by this candidate. */
        uint32_t required =
            1u + length_bits + low_bits + expected_length;
        uint32_t free_bits = usable - base_maximum_bits;
        assert(required >= free_bits);
        uint32_t savings = required - free_bits;
        bcf_x_record_t records[64];
        for (uint32_t i = 0u; i < front_capacity; ++i) {
          uint32_t reduction = savings < level ? savings : level;
          uint32_t length = level - reduction;
          savings -= reduction;
          records[i] = (bcf_x_record_t){
              .minibucket = i,
              .low_remainder =
                  i & ((UINT32_C(1) << low_bits) - 1u),
              .extension = (UINT32_C(1) << length) - 1u,
              .length = length,
          };
        }
        assert(savings == 0u);
        bcf_x_record_t back_records[64];
        uint8_t initial[64], back_initial[64], back_probe[64];
        uint32_t back_count = 0u;
        while (back_count < 64u) {
          back_records[back_count] = (bcf_x_record_t){
              .minibucket = geometry.minibuckets - 1u,
              .low_remainder = (UINT32_C(1) << low_bits) - 1u,
              .extension = (UINT32_C(1) << level) - 1u,
              .length = level,
              .crumb = back_count & 1u,
          };
          if (!oracle_x_encode_bucket(&layout, true, back_records,
                                      back_count + 1u, back_probe))
            break;
          memcpy(back_initial, back_probe, sizeof(back_initial));
          ++back_count;
        }
        assert(back_count != 0u);
        for (uint32_t i = 0u; i < back_count; ++i)
          assert(bcf_x_table_insert(table, dummy_key, level) == BCF_OK);
        assert(oracle_x_encode_bucket(&layout, false, records,
                                      front_capacity, initial));
        assert(bcf_x_test_replace_bucket(table, false, 0u, initial));
        assert(bcf_x_test_replace_bucket(table, true, 0u, back_initial));
        assert(bcf_x_table_validate(table));

        bcf_x_decoded_t target = {
            .front_bucket = 0u,
            .minibucket = geometry.minibuckets - 1u,
            .low_remainder = (UINT32_C(1) << low_bits) - 1u,
            .extension = (UINT32_C(1) << level) - 1u,
            .length = level,
        };
        uint64_t target_key;
        assert(bcf_x_encode(&geometry, 1u, level, &target, &target_key));
        bcf_x_test_events_reset();
        assert(bcf_x_table_insert_dynamic(table, target_key) == BCF_OK);
        bcf_x_test_events_t event = bcf_x_test_events_get();
        if (event.length_selected[expected_length] != 1u)
          fprintf(stderr,
                  "independent X fit mismatch: profile=%zu level=%u "
                  "expected=%u selected=%llu/%llu/%llu/%llu\n",
                  p, level, expected_length,
                  (unsigned long long)event.length_selected[0],
                  (unsigned long long)event.length_selected[1],
                  (unsigned long long)event.length_selected[2],
                  (unsigned long long)event.length_selected[3]);
        assert(event.length_selected[expected_length] == 1u);
        for (uint32_t length = 0u; length <= level; ++length)
          if (length != expected_length)
            assert(event.length_selected[length] == 0u);

        target.length = expected_length;
        target.extension &= (UINT32_C(1) << expected_length) - 1u;
        records[front_capacity] = (bcf_x_record_t){
            .minibucket = target.minibucket,
            .low_remainder = target.low_remainder,
            .extension = target.extension,
            .length = target.length,
        };
        uint8_t expected[64], actual[64], back_after[64];
        assert(oracle_x_encode_bucket(&layout, false, records,
                                      front_capacity + 1u,
                                      expected));
        assert(bcf_x_test_copy_bucket(table, false, 0u, actual));
        assert(memcmp(actual, expected, sizeof(actual)) == 0);
        assert(bcf_x_test_copy_bucket(table, true, 0u, back_after));
        assert(memcmp(back_after, back_initial, sizeof(back_after)) == 0);
        assert(bcf_x_table_count(table) ==
               front_capacity + back_count + 1u);
        assert(bcf_x_table_validate(table));
        bcf_x_table_destroy(table);
      }
    }
  }
}

/* Cover the two asymmetric backyard choices independently.  Ordinary random
 * differential runs can exercise the backyard heavily while still missing a
 * choice-1 hit or deletion because choice 0 short-circuits the lookup. */
static void test_variable_x_choice_specific_coverage(void) {
  static const bcf_x_profile_t profiles[] = {BCF_X_PROFILE_53, BCF_X_PROFILE_36,
                                             BCF_X_PROFILE_52T};
  typedef bcf_err_t (*insert_fn)(bcf_x_table_t *, uint64_t);
  static const insert_fn insertions[] = {bcf_x_table_insert_dynamic_53,
                                         bcf_x_table_insert_dynamic_36,
                                         bcf_x_table_insert_dynamic_52t};
  static const uint32_t front_counts[] = {1u, 7u, 8u, 9u};

  for (size_t p = 0u; p < sizeof(profiles) / sizeof(profiles[0]); ++p) {
    bcf_x_test_events_t total = {0};
    for (size_t fc = 0u;
         fc < sizeof(front_counts) / sizeof(front_counts[0]); ++fc) {
      for (uint32_t seed = 0u; seed < 8u; ++seed) {
        bcf_x_table_t *table =
            bcf_x_table_create(profiles[p], front_counts[fc], 3u);
        assert(table != NULL);
        size_t limit = bcf_x_table_max_x_slot_capacity(table) * 2u + 1u;
        uint64_t *accepted = malloc(limit * sizeof(*accepted));
        assert(accepted != NULL);
        size_t count = 0u;

        bcf_x_test_events_reset();
        assert(!bcf_x_table_lookup(table,
                                   UINT64_C(0xa0761d6478bd642f) ^ seed));
        bcf_x_test_events_t event = bcf_x_test_events_get();
        total.query_pruned_absent += event.query_pruned_absent;

        for (size_t i = 0u; i < limit; ++i) {
          uint64_t ordinal = (uint64_t)i + 1u;
          uint64_t key = UINT64_C(0x9e3779b97f4a7c15) * ordinal ^
                         UINT64_C(0xd6e8feb86659fd93) * (seed + 1u) ^
                         UINT64_C(0x94d049bb133111eb) * (p + 1u);
          bcf_x_test_events_reset();
          bcf_err_t status = insertions[p](table, key);
          event = bcf_x_test_events_get();
          total.backyard_insert[0] += event.backyard_insert[0];
          total.backyard_insert[1] += event.backyard_insert[1];
          if (status == BCF_ERR_FULL)
            break;
          assert(status == BCF_OK);
          accepted[count++] = key;
        }
        assert(count != 0u);

        for (size_t i = 0u; i < count; ++i) {
          bcf_x_test_events_reset();
          assert(bcf_x_table_lookup(table, accepted[i]));
          event = bcf_x_test_events_get();
          total.query_front_hit += event.query_front_hit;
          for (uint32_t choice = 0u; choice < 2u; ++choice) {
            total.query_back_probe[choice] += event.query_back_probe[choice];
            total.query_back_hit[choice] += event.query_back_hit[choice];
          }
        }

        /* A deterministic shuffle changes which front deletions cause
         * promotion and which backyard records are removed directly. */
        uint64_t state = UINT64_C(0x243f6a8885a308d3) ^ seed ^ (p << 8u);
        for (size_t i = count; i > 1u; --i) {
          state = state * UINT64_C(6364136223846793005) + 1u;
          size_t j = (size_t)(state % i);
          uint64_t swap = accepted[i - 1u];
          accepted[i - 1u] = accepted[j];
          accepted[j] = swap;
        }
        for (size_t i = 0u; i < count; ++i) {
          bcf_x_test_events_reset();
          assert(bcf_x_table_delete(table, accepted[i]) == BCF_OK);
          event = bcf_x_test_events_get();
          for (uint32_t choice = 0u; choice < 2u; ++choice) {
            total.promotion[choice] += event.promotion[choice];
            total.backyard_delete[choice] += event.backyard_delete[choice];
            total.normalization_swap[choice] +=
                event.normalization_swap[choice];
          }
        }
        assert(bcf_x_table_count(table) == 0u);
        assert(bcf_x_table_validate(table));
        free(accepted);
        bcf_x_table_destroy(table);
      }
    }
    assert(total.query_front_hit != 0u && total.query_pruned_absent != 0u);
    for (uint32_t choice = 0u; choice < 2u; ++choice) {
      assert(total.backyard_insert[choice] != 0u);
      assert(total.query_back_probe[choice] != 0u);
      assert(total.query_back_hit[choice] != 0u);
      assert(total.promotion[choice] != 0u);
      assert(total.backyard_delete[choice] != 0u);
    }
  }
}

/* Verify the longest-fitting policy after a realistic table lifetime. Five
 * tables receive the same mixed-width fill, a rejected insertion, and the
 * same promotion-producing deletions. The independent record-array oracle
 * predicts the longest feasible width; four tables try one exact width each,
 * and the fifth dynamic insertion must match that prediction and the
 * corresponding exact result. */
static void test_variable_x_aged_policy_optimality(void) {
  static const bcf_x_profile_t profiles[] = {BCF_X_PROFILE_53, BCF_X_PROFILE_36,
                                             BCF_X_PROFILE_52T};
  static const uint32_t front_counts[] = {1u,  7u,  8u, 9u,
                                           63u, 64u, 65u};
  typedef bcf_err_t (*insert_fn)(bcf_x_table_t *, uint64_t);
  static const insert_fn dynamic_insert[] = {bcf_x_table_insert_dynamic_53,
                                              bcf_x_table_insert_dynamic_36,
                                              bcf_x_table_insert_dynamic_52t};
  for (size_t p = 0u; p < sizeof(profiles) / sizeof(profiles[0]); ++p) {
    for (uint32_t level = 1u; level <= 3u; ++level) {
      for (size_t fi = 0u; fi < sizeof(front_counts) / sizeof(front_counts[0]);
           ++fi) {
        bcf_x_table_t *tables[5];
        uint64_t accepted[32768];
        size_t accepted_count = 0u;
        for (size_t copy = 0u; copy < 5u; ++copy) {
          tables[copy] =
              bcf_x_table_create(profiles[p], front_counts[fi], level);
          assert(tables[copy] != NULL);
        }

        for (uint32_t i = 0u; i < 4u * (level + 1u); ++i) {
          uint64_t key = UINT64_C(0x243f6a8885a308d3) ^
                         ((uint64_t)(p + 1u) << 56u) ^
                         ((uint64_t)front_counts[fi] << 40u) ^
                         ((uint64_t)level << 32u) ^ i;
          uint32_t length = i % (level + 1u);
          bcf_err_t expected = bcf_x_table_insert(tables[0], key, length);
          for (size_t copy = 1u; copy < 5u; ++copy)
            assert(bcf_x_table_insert(tables[copy], key, length) == expected);
          if (expected == BCF_OK)
            accepted[accepted_count++] = key;
        }

        bool rejected = false;
        uint64_t ordinal;
        for (ordinal = 1u; ordinal <= 65536u; ++ordinal) {
          uint64_t key = UINT64_C(0x9e3779b97f4a7c15) * ordinal ^
                         ((uint64_t)(p + 11u) << 52u) ^
                         ((uint64_t)front_counts[fi] << 28u) ^
                         ((uint64_t)level << 20u);
          bcf_err_t expected = dynamic_insert[p](tables[0], key);
          for (size_t copy = 1u; copy < 5u; ++copy)
            assert(dynamic_insert[p](tables[copy], key) == expected);
          if (expected == BCF_ERR_FULL) {
            rejected = true;
            break;
          }
          assert(expected == BCF_OK &&
                 accepted_count < sizeof(accepted) / sizeof(accepted[0]));
          accepted[accepted_count++] = key;
        }
        assert(rejected);

        bool promoted = false;
        size_t deletions = 0u;
        for (size_t i = 0u; i < accepted_count && (!promoted || deletions < 8u);
             ++i) {
          bcf_x_test_events_reset();
          bcf_err_t expected = bcf_x_table_delete(tables[0], accepted[i]);
          bcf_x_test_events_t event = bcf_x_test_events_get();
          for (size_t copy = 1u; copy < 5u; ++copy)
            assert(bcf_x_table_delete(tables[copy], accepted[i]) == expected);
          assert(expected == BCF_OK);
          promoted |= event.promotion[0] + event.promotion[1] != 0u;
          deletions++;
        }
        assert(promoted && deletions >= 8u);
        for (size_t copy = 0u; copy < 5u; ++copy)
          assert(bcf_x_table_validate(tables[copy]));

        uint64_t target = UINT64_C(0xd1b54a32d192ed03) ^
                          ((uint64_t)p << 60u) ^
                          ((uint64_t)front_counts[fi] << 36u) ^
                          ((uint64_t)level << 24u) ^ ordinal;
        bcf_err_t exact[4] = {BCF_ERR_FULL, BCF_ERR_FULL, BCF_ERR_FULL,
                              BCF_ERR_FULL};
        x_snapshot_t before[5] = {{0}}, after[5] = {{0}};
        for (size_t copy = 0u; copy < 5u; ++copy)
          assert(take_independent_x_snapshot(tables[copy], &before[copy]));
        uint32_t oracle_length = 0u;
        const bool oracle_fit =
            oracle_x_predict_insert(tables[4], target, &oracle_length);
        for (uint32_t length = 0u; length <= level; ++length)
          exact[length] = bcf_x_table_insert(tables[length], target, length);
        int longest = -1;
        for (int length = (int)level; length >= 0; --length)
          if (exact[length] == BCF_OK) {
            longest = length;
            break;
          }
        assert(oracle_fit == (longest >= 0));
        if (oracle_fit)
          assert(oracle_length == (uint32_t)longest);
        bcf_x_test_events_reset();
        bcf_err_t dynamic = dynamic_insert[p](tables[4], target);
        bcf_x_test_events_t choice = bcf_x_test_events_get();
        assert((dynamic == BCF_OK) == (longest >= 0));
        if (longest >= 0)
          assert(choice.length_selected[longest] == 1u);
        for (size_t copy = 0u; copy < 5u; ++copy) {
          assert(take_independent_x_snapshot(tables[copy], &after[copy]));
          assert(bcf_x_table_validate(tables[copy]));
        }
        if (longest >= 0)
          assert(equal_x_snapshots(&after[longest], &after[4]));
        else
          assert(equal_x_snapshots(&before[4], &after[4]));

        for (size_t copy = 0u; copy < 5u; ++copy) {
          destroy_x_snapshot(&before[copy]);
          destroy_x_snapshot(&after[copy]);
          bcf_x_table_destroy(tables[copy]);
        }
      }
    }
  }
}

typedef struct {
  uint8_t *bytes;
  size_t size;
  size_t count;
  size_t slot_capacity;
  size_t logical_bytes;
  size_t allocated_bytes;
} raw_snapshot_t;

static raw_snapshot_t take_raw_snapshot(int backend, void *filter) {
  raw_snapshot_t snapshot = {0};
  snapshot.count = g_backends[backend].count(filter);
  snapshot.slot_capacity = g_backends[backend].slot_capacity(filter);
  snapshot.logical_bytes = g_backends[backend].logical_bytes(filter);
  snapshot.allocated_bytes = g_backends[backend].allocated_bytes(filter);
  if (g_backends[backend].dynamic_x) {
    bcf_x_table_t *table = public_x_table(backend, filter);
    bcf_x_test_layout_t layout;
    assert(bcf_x_test_layout(table, &layout));
    snapshot.size = (size_t)(layout.front_count + layout.back_count) * 64u;
    snapshot.bytes = malloc(snapshot.size ? snapshot.size : 1u);
    assert(snapshot.bytes != NULL);
    size_t offset = 0u;
    for (uint32_t yard = 0u; yard < 2u; ++yard) {
      uint32_t count = yard ? layout.back_count : layout.front_count;
      for (uint32_t index = 0u; index < count; ++index, offset += 64u)
        assert(bcf_x_test_copy_bucket(table, yard != 0u, index,
                                      snapshot.bytes + offset));
    }
    assert(offset == snapshot.size);
  } else {
    const bcf_filter_t *fixed = filter;
    snapshot.size =
        fixed->front_allocation_bytes + fixed->back_allocation_bytes;
    snapshot.bytes = malloc(snapshot.size ? snapshot.size : 1u);
    assert(snapshot.bytes != NULL);
    memcpy(snapshot.bytes, fixed->front_buckets, fixed->front_allocation_bytes);
    memcpy(snapshot.bytes + fixed->front_allocation_bytes, fixed->back_buckets,
           fixed->back_allocation_bytes);
  }
  return snapshot;
}

static void assert_raw_snapshot_unchanged(int backend, void *filter,
                                          raw_snapshot_t *before) {
  raw_snapshot_t after = take_raw_snapshot(backend, filter);
  assert(after.size == before->size);
  assert(after.count == before->count);
  assert(after.slot_capacity == before->slot_capacity);
  assert(after.logical_bytes == before->logical_bytes);
  assert(after.allocated_bytes == before->allocated_bytes);
  assert(memcmp(after.bytes, before->bytes, before->size) == 0);
  free(after.bytes);
  free(before->bytes);
  *before = (raw_snapshot_t){0};
}

static void require_churn_exact(int backend, void *filter,
                                const bcf_ref_model_t *fixed,
                                const x_snapshot_t *x_expected,
                                size_t front_count, unsigned level,
                                unsigned stream, unsigned operation,
                                const char *phase) {
  if (exact_expected_matches(backend, filter, fixed, x_expected))
    return;
  fprintf(stderr,
          "[EXPANDED-CHURN] %s front=%zu level=%u stream=%u op=%u "
          "phase=%s exact multiset mismatch\n",
          g_backends[backend].name, front_count, level, stream, operation,
          phase);
  abort();
}

static void test_expanded_random_churn(void) {
  static const size_t fronts[] = {1u, 7u, 8u, 9u, 63u, 64u, 65u};
  enum { STREAMS = 2, OPERATIONS = 512, LIVE_LIMIT = 256 };
  const uint64_t saved_rng = g_rng;
  for (int b = 0; b < NUM_BACKENDS; ++b) {
    for (size_t f = 0u; f < sizeof(fronts) / sizeof(fronts[0]); ++f) {
      for (unsigned level = 0u; level <= 3u; ++level) {
        for (unsigned stream = 0u; stream < STREAMS; ++stream) {
          void *filter = g_backends[b].create(fronts[f]);
          oracle_t live;
          bcf_ref_model_t fixed_expected = {0};
          x_snapshot_t x_expected = {0};
          oracle_init(&live);
          assert(filter != NULL);
          if (!g_backends[b].dynamic_x)
            bcrm_init(&fixed_expected, LIVE_LIMIT + 1u);
          for (unsigned depth = 0u; depth < level; ++depth) {
            bcf_err_t error = BCF_ERR_INTEGRITY;
            void *next = g_backends[b].expand(filter, &error);
            assert(next != NULL && error == BCF_OK);
            g_backends[b].destroy(filter);
            filter = next;
          }
          g_rng = saved_rng ^ ((uint64_t)b << 52u) ^
                  ((uint64_t)fronts[f] << 24u) ^
                  ((uint64_t)level << 8u) ^
                  ((uint64_t)stream * UINT64_C(0xd1b54a32d192ed03));
          for (unsigned operation = 0u; operation < OPERATIONS; ++operation) {
            uint32_t action = rnd_below(100u);
            if (live.total == 0u ||
                (action < 55u && live.total < LIVE_LIMIT)) {
              uint64_t key;
              if (live.total != 0u && action < 12u)
                assert(oracle_pick_live(&live, &key));
              else
                key = rnd();
              uint32_t predicted_length = 0u;
              bool predicted_fit = false;
              if (g_backends[b].dynamic_x) {
                predicted_fit = oracle_x_predict_insert(
                    public_x_table(b, filter), key, &predicted_length);
                bcf_x_test_events_reset();
              }
              bcf_err_t status = g_backends[b].insert(filter, key);
              assert(status == BCF_OK || status == BCF_ERR_FULL);
              if (status == BCF_OK) {
                oracle_insert(&live, key);
                if (g_backends[b].dynamic_x) {
                  assert(predicted_fit);
                  bcf_x_test_events_t events = bcf_x_test_events_get();
                  x_expected_add_selected(b, filter, key, &events,
                                          predicted_length,
                                          &x_expected);
                } else {
                  bcrm_insert(&fixed_expected,
                              canonical_of(&g_backends[b].cfg,
                                           (uint32_t)fronts[f], key));
                }
              } else {
                if (g_backends[b].dynamic_x)
                  assert(!predicted_fit);
                require_churn_exact(
                    b, filter,
                    g_backends[b].dynamic_x ? NULL : &fixed_expected,
                    g_backends[b].dynamic_x ? &x_expected : NULL, fronts[f],
                    level, stream, operation, "full-insert");
              }
            } else if (action < 80u || live.total >= LIVE_LIMIT) {
              uint64_t key;
              assert(oracle_pick_live(&live, &key));
              uint64_t removed_fingerprint = 0u;
              uint32_t removed_length = 0u;
              if (g_backends[b].dynamic_x) {
                assert(oracle_x_predict_delete(public_x_table(b, filter), key,
                                               &removed_fingerprint,
                                               &removed_length));
                bcf_x_test_events_reset();
              }
              assert(g_backends[b].delete_one(filter, key) == BCF_OK);
              assert(oracle_delete(&live, key));
              if (g_backends[b].dynamic_x) {
                bcf_x_test_events_t events = bcf_x_test_events_get();
                x_expected_remove_key(b, filter, key, &events,
                                      removed_fingerprint, removed_length,
                                      &x_expected);
              } else {
                assert(bcrm_delete(
                    &fixed_expected,
                    canonical_of(&g_backends[b].cfg,
                                 (uint32_t)fronts[f], key)));
              }
            } else {
              uint64_t key = 0u;
              bool found_absent = false;
              for (unsigned attempt = 0u; attempt < 1024u; ++attempt) {
                key = rnd();
                if (!g_backends[b].lookup(filter, key)) {
                  found_absent = true;
                  break;
                }
              }
              assert(found_absent);
              raw_snapshot_t before = take_raw_snapshot(b, filter);
              if (g_backends[b].dynamic_x)
                bcf_x_test_events_reset();
              assert(g_backends[b].delete_one(filter, key) ==
                     BCF_ERR_NOT_FOUND);
              if (g_backends[b].dynamic_x)
                assert(bcf_x_test_events_get().delete_events == 0u);
              assert_raw_snapshot_unchanged(b, filter, &before);
            }
            assert(g_backends[b].count(filter) == live.total);
            if ((operation & 31u) == 31u) {
              assert(backend_deep_valid(&g_backends[b], filter));
              require_churn_exact(
                  b, filter,
                  g_backends[b].dynamic_x ? NULL : &fixed_expected,
                  g_backends[b].dynamic_x ? &x_expected : NULL, fronts[f],
                  level, stream, operation, "checkpoint");
              for (size_t i = 0u; i < live.used; ++i)
                assert(g_backends[b].lookup(filter, live.entries[i].key));
            }
          }
          while (live.used != 0u) {
            uint64_t key = live.entries[live.used - 1u].key;
            uint64_t removed_fingerprint = 0u;
            uint32_t removed_length = 0u;
            if (g_backends[b].dynamic_x) {
              assert(oracle_x_predict_delete(public_x_table(b, filter), key,
                                             &removed_fingerprint,
                                             &removed_length));
              bcf_x_test_events_reset();
            }
            assert(g_backends[b].delete_one(filter, key) == BCF_OK);
            assert(oracle_delete(&live, key));
            if (g_backends[b].dynamic_x) {
              bcf_x_test_events_t events = bcf_x_test_events_get();
              x_expected_remove_key(b, filter, key, &events,
                                    removed_fingerprint, removed_length,
                                    &x_expected);
            } else {
              assert(bcrm_delete(
                  &fixed_expected,
                  canonical_of(&g_backends[b].cfg, (uint32_t)fronts[f], key)));
            }
          }
          assert(g_backends[b].count(filter) == 0u);
          assert(backend_deep_valid(&g_backends[b], filter));
          require_churn_exact(
              b, filter, g_backends[b].dynamic_x ? NULL : &fixed_expected,
              g_backends[b].dynamic_x ? &x_expected : NULL, fronts[f], level,
              stream, OPERATIONS, "drain");
          oracle_destroy(&live);
          if (g_backends[b].dynamic_x)
            destroy_x_snapshot(&x_expected);
          else
            bcrm_destroy(&fixed_expected);
          g_backends[b].destroy(filter);
        }
      }
    }
  }
  g_rng = saved_rng;
}

typedef struct {
  size_t calls;
  size_t stop_after;
} stopping_enumeration_t;

static bool stop_enumeration(uint64_t fingerprint, void *opaque) {
  stopping_enumeration_t *state = opaque;
  (void)fingerprint;
  state->calls++;
  return state->calls < state->stop_after;
}

static bool accept_with_null_context(uint64_t fingerprint, void *context) {
  (void)fingerprint;
  assert(context == NULL);
  return true;
}

#define TEST_FROZEN_CONTRACT(prefix, insert_, capacity_fn, enumerate_)         \
  do {                                                                         \
    const uint64_t key = UINT64_C(0x123456789abcdef0);                         \
    prefix##_destroy(NULL);                                                    \
    assert(prefix##_fixture_create(0u) == NULL);                                       \
    assert(prefix##_fixture_create(BCF_MAX_FRONT_BUCKETS + 1u) == NULL);               \
    assert(prefix##_fixture_create(SIZE_MAX) == NULL);                                 \
    assert(prefix##_reset(NULL) == BCF_ERR_INVALID_PARAM);                     \
    assert(insert_(NULL, key) == BCF_ERR_INVALID_PARAM);                       \
    assert(!prefix##_lookup(NULL, key));                                       \
    assert(prefix##_delete(NULL, key) == BCF_ERR_INVALID_PARAM);               \
    assert(prefix##_count(NULL) == 0u);                                        \
    assert(!prefix##_validate(NULL));                                          \
    assert(capacity_fn(NULL) == 0u);                                           \
    assert(prefix##_load_factor(NULL) == 0.0);                                 \
    assert(prefix##_logical_bytes(NULL) == 0u);                                \
    assert(prefix##_allocated_bytes(NULL) == 0u);                              \
    assert(prefix##_batch_insert(NULL, &key, 1u).completed == 0u);                       \
    assert(prefix##_batch_insert(NULL, NULL, 0u).completed == 0u);                       \
    assert(prefix##_batch_query(NULL, &key, 1u) == 0u);                        \
    assert(prefix##_batch_delete(NULL, &key, 1u).completed == 0u);                       \
    assert(enumerate_(NULL, accept_with_null_context, NULL) ==                 \
           BCF_ERR_INVALID_PARAM);                                             \
    bcf_err_t null_error = BCF_OK;                                             \
    assert(prefix##_fixture_expand(NULL, &null_error) == NULL);                        \
    assert(null_error == BCF_ERR_INVALID_PARAM);                               \
    assert(prefix##_fixture_expand(NULL, NULL) == NULL);                               \
    assert(prefix##_fixture_merge(NULL, NULL, &null_error) == NULL);                   \
    assert(null_error == BCF_ERR_INVALID_PARAM);                               \
    assert(prefix##_fixture_merge(NULL, NULL, NULL) == NULL);                          \
    struct prefix##_t *one = prefix##_fixture_create(7u);                                     \
    struct prefix##_t *other_geometry = prefix##_fixture_create(8u);                          \
    assert(one != NULL && other_geometry != NULL);                             \
    assert(prefix##_batch_insert(one, NULL, 0u).completed == 0u);                        \
    assert(prefix##_batch_insert(one, NULL, 1u).completed == 0u);                        \
    assert(prefix##_batch_query(one, NULL, 1u) == 0u);                         \
    assert(prefix##_batch_query(one, &key, 0u) == 0u);                         \
    assert(prefix##_batch_query(one, &key, 65u) == 0u);                        \
    assert(prefix##_batch_delete(one, NULL, 0u).completed == 0u);                        \
    assert(prefix##_batch_delete(one, NULL, 1u).completed == 0u);                        \
    assert(prefix##_count(one) == 0u && prefix##_validate(one));               \
    assert(enumerate_(one, NULL, NULL) == BCF_ERR_INVALID_PARAM);              \
    assert(insert_(one, key) == BCF_OK);                                       \
    assert(enumerate_(one, accept_with_null_context, NULL) == BCF_OK);         \
    null_error = BCF_OK;                                                       \
    assert(prefix##_fixture_merge(one, other_geometry, &null_error) == NULL);          \
    assert(null_error == BCF_ERR_INVALID_PARAM);                               \
    struct prefix##_t *self_merged = prefix##_fixture_merge(one, one, &null_error);    \
    assert(null_error == BCF_OK);                                              \
    assert(self_merged != NULL && prefix##_count(self_merged) == 2u);          \
    assert(prefix##_validate(self_merged));                                    \
    struct prefix##_t *expanded_without_error = prefix##_fixture_expand(one, NULL);           \
    assert(expanded_without_error != NULL);                                    \
    null_error = BCF_OK;                                                       \
    assert(prefix##_fixture_merge(one, expanded_without_error, &null_error) == NULL);  \
    assert(null_error == BCF_ERR_INVALID_PARAM);                               \
    prefix##_destroy(expanded_without_error);                                  \
    prefix##_destroy(self_merged);                                             \
    prefix##_destroy(other_geometry);                                          \
    prefix##_destroy(one);                                                     \
  } while (0)

static void test_public_contracts(void) {
  TEST_FROZEN_CONTRACT(bcf53, bcf53_insert, bcf53_slot_capacity, bcf53_enumerate);
  TEST_FROZEN_CONTRACT(bcf36, bcf36_insert, bcf36_slot_capacity, bcf36_enumerate);
  TEST_FROZEN_CONTRACT(bcf52t, bcf52t_insert, bcf52t_slot_capacity, bcf52t_enumerate);
  TEST_FROZEN_CONTRACT(bcf53x, bcf53x_insert_without_info, bcf53x_max_x_slot_capacity,
                       bcf53x_enumerate_as_fingerprint);
  TEST_FROZEN_CONTRACT(bcf36x, bcf36x_insert_without_info, bcf36x_max_x_slot_capacity,
                       bcf36x_enumerate_as_fingerprint);
  TEST_FROZEN_CONTRACT(bcf52tx, bcf52tx_insert_without_info, bcf52tx_max_x_slot_capacity,
                       bcf52tx_enumerate_as_fingerprint);
}
#undef TEST_FROZEN_CONTRACT

static void test_public_merge_error_propagation(void) {
  struct bcf53_t *fixed_left = bcf53_fixture_create(1u);
  struct bcf53_t *fixed_right = bcf53_fixture_create(1u);
  assert(fixed_left != NULL && fixed_right != NULL);
  assert(bcf53_insert(fixed_left, UINT64_C(0x1234)) == BCF_OK);
  assert(bcf53_insert(fixed_right, UINT64_C(0x5678)) == BCF_OK);
  for (size_t i = 0u; i < 2u; ++i) {
    const bcf_err_t injected =
        i == 0u ? BCF_ERR_FULL : BCF_ERR_INTEGRITY;
    bcf_test_force_merge_insert_error(injected);
    bcf_err_t error = BCF_OK;
    assert(bcf53_fixture_merge(fixed_left, fixed_right, &error) == NULL);
    assert(error == injected);
    assert(bcf53_count(fixed_left) == 1u && bcf53_count(fixed_right) == 1u);
    assert(bcf53_validate(fixed_left) && bcf53_validate(fixed_right));
  }
  bcf53_destroy(fixed_right);
  bcf53_destroy(fixed_left);

  for (int backend = 3; backend < NUM_BACKENDS; ++backend) {
    void *left = g_backends[backend].create(1u);
    void *right = g_backends[backend].create(1u);
    assert(left != NULL && right != NULL);
    assert(g_backends[backend].insert(left, UINT64_C(0x1234)) == BCF_OK);
    assert(g_backends[backend].insert(right, UINT64_C(0x5678)) == BCF_OK);
    for (size_t i = 0u; i < 2u; ++i) {
      const bcf_err_t injected =
          i == 0u ? BCF_ERR_FULL : BCF_ERR_INTEGRITY;
      bcf_x_test_force_merge_insert_error(injected);
      bcf_err_t error = BCF_OK;
      assert(g_backends[backend].merge(left, right, &error) == NULL);
      assert(error == injected);
      assert(g_backends[backend].count(left) == 1u &&
             g_backends[backend].count(right) == 1u);
      assert(g_backends[backend].validate(left) &&
             g_backends[backend].validate(right));
    }
    g_backends[backend].destroy(right);
    g_backends[backend].destroy(left);
  }
}

static void test_public_x_expand_error_propagation(void) {
  static const bcf_err_t injected_errors[] = {BCF_ERR_FULL, BCF_ERR_INTEGRITY,
                                              BCF_ERR_INVALID_PARAM};
  for (int backend = 3; backend < NUM_BACKENDS; ++backend) {
    void *source = g_backends[backend].create(1u);
    assert(source != NULL);
    assert(g_backends[backend].insert(source, UINT64_C(0x1234)) == BCF_OK);
    for (size_t i = 0u;
         i < sizeof(injected_errors) / sizeof(*injected_errors); ++i) {
      const bcf_err_t injected = injected_errors[i];
      const bcf_err_t expected =
          injected == BCF_ERR_INVALID_PARAM ? BCF_ERR_INTEGRITY : injected;
      bcf_x_test_force_expand_insert_error(injected);
      bcf_err_t error = BCF_OK;
      assert(g_backends[backend].expand(source, &error) == NULL);
      assert(error == expected);
      assert(g_backends[backend].count(source) == 1u);
      assert(g_backends[backend].lookup(source, UINT64_C(0x1234)));
      assert(g_backends[backend].validate(source));
    }
    g_backends[backend].destroy(source);
  }
}

static bool fixed_cores_have_equal_contents(const bcf_filter_t *left,
                                            const bcf_filter_t *right) {
  ectx_t a = {0}, b = {0};
  if (bcf_filter_enumerate(left, enum_cb, &a) != BCF_OK ||
      bcf_filter_enumerate(right, enum_cb, &b) != BCF_OK) {
    free(a.buf);
    free(b.buf);
    return false;
  }
  if (a.n > 1u)
    qsort(a.buf, a.n, sizeof(*a.buf), cmp_u64);
  if (b.n > 1u)
    qsort(b.buf, b.n, sizeof(*b.buf), cmp_u64);
  bool equal = a.n == b.n &&
               (a.n == 0u || memcmp(a.buf, b.buf, a.n * sizeof(*a.buf)) == 0);
  free(a.buf);
  free(b.buf);
  return equal;
}

static bool filters_have_equal_contents(int backend, void *left, void *right) {
  if (g_backends[backend].count(left) != g_backends[backend].count(right))
    return false;
  if (!g_backends[backend].dynamic_x)
    return fixed_cores_have_equal_contents(fixture_fixed_core(backend, left),
                                           fixture_fixed_core(backend, right));
  x_snapshot_t a = {0}, b = {0};
  bool ok = take_independent_x_snapshot(public_x_table(backend, left), &a) &&
            take_independent_x_snapshot(public_x_table(backend, right), &b) &&
            equal_x_snapshots(&a, &b);
  destroy_x_snapshot(&a);
  destroy_x_snapshot(&b);
  return ok;
}

/* A fixed-profile insertion can report FULL only when its front and both
 * theory-derived backyard choices have no slot.  Derive the indices here
 * rather than calling the production mapping helper, so an index/mapping bug
 * cannot justify its own rejection. */
static void assert_fixed_full_has_no_local_slot(const bcf_filter_t *filter,
                                                uint64_t key) {
  uint64_t base_mask = (UINT64_C(1) << filter->base_rem_bits) - 1u;
  uint64_t base_quotient = key >> filter->base_rem_bits;
  uint64_t minibucket = base_quotient % filter->cfg.minibuckets;
  uint64_t base_front =
      (base_quotient / filter->cfg.minibuckets) %
      filter->base_num_front_buckets;
  uint64_t canonical =
      ((base_front * filter->cfg.minibuckets + minibucket)
       << filter->base_rem_bits) |
      (key & base_mask);
  uint32_t front = (uint32_t)((canonical >> filter->cfg.rem_bits) /
                              filter->cfg.minibuckets);
  uint32_t d0 = front & 7u;
  uint32_t b0 = front >> 3u;
  uint32_t b1 = (b0 >> 3u) + d0 * (filter->scale + 1u);
  assert(front < filter->num_front_buckets);
  assert(b0 < filter->num_back_buckets && b1 < filter->num_back_buckets);
  assert(bcf_test_front_bucket_count(filter, front) >=
         filter->cfg.front_capacity);
  assert(bcf_test_back_bucket_count(filter, b0) >= filter->cfg.back_capacity);
  assert(bcf_test_back_bucket_count(filter, b1) >= filter->cfg.back_capacity);
}

/* A public insertion failure is transactional.  Exercise real, fully packed
 * filters rather than relying only on the reduced CBMC rollback fixture.  A
 * first failed candidate does not imply that every later candidate must fail,
 * so retain later successes and independently frame every observed failure. */
static void test_public_full_insert_is_transactional(void) {
  enum { KEY_LIMIT = 65536, REQUIRED_FAILURES = 8 };
  uint64_t *accepted = malloc(KEY_LIMIT * sizeof(*accepted));
  assert(accepted != NULL);
  for (int backend = 0; backend < NUM_BACKENDS; ++backend) {
    for (uint32_t level = 0u; level <= 3u; ++level) {
      void *filter = g_backends[backend].create(1u);
      assert(filter != NULL);
      for (uint32_t depth = 0u; depth < level; ++depth) {
        bcf_err_t error = BCF_ERR_INTEGRITY;
        void *next = g_backends[backend].expand(filter, &error);
        assert(next != NULL && error == BCF_OK);
        g_backends[backend].destroy(filter);
        filter = next;
      }

      size_t accepted_count = 0u;
      unsigned failures = 0u;
      for (uint64_t ordinal = 1u;
           ordinal <= KEY_LIMIT && failures < REQUIRED_FAILURES; ++ordinal) {
        uint64_t key = ordinal * UINT64_C(0x9e3779b97f4a7c15) ^
                       ((uint64_t)backend << 57u) ^ ((uint64_t)level << 49u);
        raw_snapshot_t before = take_raw_snapshot(backend, filter);
        uint32_t predicted_length = 0u;
        bool predicted_fit =
            backend >= 3
                ? oracle_x_predict_insert(public_x_table(backend, filter), key,
                                          &predicted_length)
                : false;
        bcf_err_t status = g_backends[backend].insert(filter, key);
        if (status == BCF_OK) {
          if (backend >= 3)
            assert(predicted_fit && predicted_length <= level);
          free(before.bytes);
          assert(accepted_count < KEY_LIMIT);
          accepted[accepted_count++] = key;
          continue;
        }
        assert(status == BCF_ERR_FULL);
        if (backend >= 3)
          assert(!predicted_fit);
        else
          assert_fixed_full_has_no_local_slot(filter, key);
        ++failures;
        assert_raw_snapshot_unchanged(backend, filter, &before);
        assert(backend_deep_valid(&g_backends[backend], filter));
        for (size_t i = 0u; i < accepted_count; ++i)
          assert(g_backends[backend].lookup(filter, accepted[i]));
      }
      assert(failures == REQUIRED_FAILURES);
      assert(g_backends[backend].count(filter) == accepted_count);
      g_backends[backend].destroy(filter);
    }
  }
  free(accepted);
}

#ifdef DRAUGR_BCF_FAULT_ALLOC
/* Discover a real placement boundary without growth, then replay that exact
 * source into a managed handle. Each candidate allocation must be independently
 * fallible without publishing a level or changing any stored bytes/tags. */
#define DEFINE_MANAGED_GROWTH_FAULT(prefix, insert_, backend_)                  \
  static void test_##prefix##_managed_growth_fault(void) {                     \
    uint64_t keys[1024];                                                       \
    void *frozen = g_backends[backend_].create(1u);                             \
    assert(frozen != NULL);                                                   \
    size_t count = 0u;                                                        \
    for (; count < 1024u; ++count) {                                         \
      keys[count] = (count + 1u) * UINT64_C(0xd6e8feb86659fd93);               \
      bcf_err_t status = g_backends[backend_].insert(frozen, keys[count]);      \
      if (status == BCF_ERR_FULL) break;                                      \
      assert(status == BCF_OK);                                              \
    }                                                                        \
    assert(count > 0u && count < 1024u);                                     \
    g_backends[backend_].destroy(frozen);                                     \
    bcf_options_t options = BCF_OPTIONS_INIT(1u, 3u);                        \
    size_t allocations = 0u;                                                 \
    for (size_t fail = 0u; fail <= allocations; ++fail) {                     \
      bcf_err_t error;                                                       \
      struct prefix##_t *filter = prefix##_create(&options, &error);          \
      assert(filter != NULL && error == BCF_OK);                             \
      for (size_t i = 0u; i < count; ++i)                                    \
        assert(insert_(filter, keys[i]) == BCF_OK);                           \
      bcf_info_t before_info, after_info;                                    \
      assert(prefix##_get_info(filter, &before_info) == BCF_OK);              \
      assert(before_info.level == 0u && before_info.count == count);          \
      raw_snapshot_t before = take_raw_snapshot(backend_, filter);           \
      fault_alloc_begin(fail == 0u ? SIZE_MAX : fail);                        \
      error = insert_(filter, keys[count]);                                   \
      size_t calls = fault_alloc_pause();                                   \
      if (fail == 0u) {                                                      \
        allocations = calls;                                                \
        assert(allocations != 0u && error == BCF_OK);                         \
        assert(prefix##_get_info(filter, &after_info) == BCF_OK);             \
        assert(after_info.level > 0u && after_info.count == count + 1u);      \
        assert(prefix##_validate(filter));                                  \
        for (size_t i = 0u; i <= count; ++i)                                 \
          assert(prefix##_lookup(filter, keys[i]));                           \
        free(before.bytes);                                                 \
        prefix##_destroy(filter);                                           \
        fault_assert_no_leaks();                                            \
        fault_alloc_end();                                                  \
        continue;                                                           \
      }                                                                      \
      assert(g_fault_alloc_triggered && calls >= fail);                       \
      assert(error == BCF_ERR_ALLOC);                                        \
      fault_assert_no_leaks();                                              \
      fault_alloc_end();                                                    \
      assert_raw_snapshot_unchanged(backend_, filter, &before);               \
      assert(prefix##_get_info(filter, &after_info) == BCF_OK);               \
      assert(after_info.level == before_info.level &&                        \
             after_info.base_front_buckets == before_info.base_front_buckets && \
             after_info.max_expansions == before_info.max_expansions);        \
      assert(prefix##_validate(filter));                                    \
      for (size_t i = 0u; i < count; ++i)                                    \
        assert(prefix##_lookup(filter, keys[i]));                             \
      /* FULL/ALLOC is not a latched state; the same insertion can retry. */  \
      assert(insert_(filter, keys[count]) == BCF_OK);                         \
      prefix##_destroy(filter);                                             \
    }                                                                        \
  }
DEFINE_MANAGED_GROWTH_FAULT(bcf53, bcf53_insert, 0)
DEFINE_MANAGED_GROWTH_FAULT(bcf36, bcf36_insert, 1)
DEFINE_MANAGED_GROWTH_FAULT(bcf52t, bcf52t_insert, 2)
DEFINE_MANAGED_GROWTH_FAULT(bcf53x, bcf53x_insert_without_info, 3)
DEFINE_MANAGED_GROWTH_FAULT(bcf36x, bcf36x_insert_without_info, 4)
DEFINE_MANAGED_GROWTH_FAULT(bcf52tx, bcf52tx_insert_without_info, 5)
#undef DEFINE_MANAGED_GROWTH_FAULT

static void test_allocation_failure_atomicity(void) {
  test_bcf53_managed_growth_fault();
  test_bcf36_managed_growth_fault();
  test_bcf52t_managed_growth_fault();
  test_bcf53x_managed_growth_fault();
  test_bcf36x_managed_growth_fault();
  test_bcf52tx_managed_growth_fault();
  {
    const size_t demand[3] = {2u, 1u, 2u};
    const uint32_t choice0[3] = {0u, 0u, 1u};
    const uint32_t choice1[3] = {1u, 2u, 2u};
    size_t take0[3];
    bcf_merge_assign_stats_t stats;
    fault_alloc_begin(SIZE_MAX);
    assert(bcf_solve_two_choice_assignment(3u, 3u, 2u, demand, choice0, choice1,
                                           take0,
                                           &stats) == BCF_MERGE_ASSIGN_OK);
    size_t solver_allocations = fault_alloc_pause();
    fault_alloc_end();
    assert(solver_allocations != 0u);
    for (size_t fail = 1u; fail <= solver_allocations; ++fail) {
      memset(take0, 0xa5, sizeof(take0));
      memset(&stats, 0xa5, sizeof(stats));
      fault_alloc_begin(fail);
      bcf_merge_assign_status_t status = bcf_solve_two_choice_assignment(
          3u, 3u, 2u, demand, choice0, choice1, take0, &stats);
      size_t calls = fault_alloc_pause();
      assert(g_fault_alloc_triggered && calls >= fail);
      assert(status == BCF_MERGE_ASSIGN_ALLOC);
      fault_assert_no_leaks();
      fault_alloc_end();
      for (size_t i = 0u; i < 3u; ++i)
        assert(take0[i] == 0u);
      const bcf_merge_assign_stats_t zero = {0};
      assert(memcmp(&stats, &zero, sizeof(stats)) == 0);
    }
  }
  for (int backend = 0; backend < NUM_BACKENDS; ++backend) {
    fault_alloc_begin(SIZE_MAX);
    assert(g_backends[backend].create(BCF_MAX_FRONT_BUCKETS + 1u) == NULL);
    assert(fault_alloc_pause() == 0u);
    fault_assert_no_leaks();
    fault_alloc_end();

    /* The exact documented maximum is accepted by arithmetic validation.
     * Fail its first allocation so the boundary is checked without attempting
     * a multi-gigabyte mapping or depending on host overcommit policy. */
    fault_alloc_begin(1u);
    assert(g_backends[backend].create(BCF_MAX_FRONT_BUCKETS) == NULL);
    assert(fault_alloc_pause() == 1u);
    assert(g_fault_alloc_triggered);
    fault_assert_no_leaks();
    fault_alloc_end();

    static const size_t create_fronts[] = {1u, 8u, 9u, 65u};
    for (size_t fixture = 0u;
         fixture < sizeof(create_fronts) / sizeof(create_fronts[0]);
         ++fixture) {
      fault_alloc_begin(SIZE_MAX);
      void *created =
          g_backends[backend].create(create_fronts[fixture]);
      size_t create_allocations = fault_alloc_pause();
      fault_alloc_end();
      assert(created != NULL && create_allocations != 0u);
      g_backends[backend].destroy(created);
      for (size_t fail = 1u; fail <= create_allocations; ++fail) {
        fault_alloc_begin(fail);
        created = g_backends[backend].create(create_fronts[fixture]);
        size_t failed_calls = fault_alloc_pause();
        assert(g_fault_alloc_triggered && failed_calls >= fail);
        assert(created == NULL);
        fault_assert_no_leaks();
        fault_alloc_end();
      }
    }

    void *created = g_backends[backend].create(64u);
    assert(created != NULL);
    const uint64_t allocation_free_key = UINT64_C(0x3141592653589793);
    fault_alloc_begin(1u);
    assert(g_backends[backend].insert(created, allocation_free_key) == BCF_OK);
    assert(g_backends[backend].lookup(created, allocation_free_key));
    assert(g_backends[backend].count(created) == 1u);
    assert(g_backends[backend].validate(created));
    assert(g_backends[backend].delete_one(created, allocation_free_key) ==
           BCF_OK);
    assert(g_backends[backend].reset(created) == BCF_OK);
    assert(fault_alloc_pause() == 0u);
    fault_alloc_end();
    g_backends[backend].destroy(created);

    /* Point and inspection APIs are allocation-free. Cover batch chunk
     * boundaries separately from expansion depth so the terminal BCF36
     * geometry remains small enough for the fault-injection tier. */
    created = g_backends[backend].create(64u);
    assert(created != NULL);
    uint64_t batch_keys[128];
    for (size_t i = 0u; i < sizeof(batch_keys) / sizeof(*batch_keys); ++i)
      batch_keys[i] =
          (i + 1u) * UINT64_C(0xd6e8feb86659fd93) ^ (uint64_t)backend;
    fault_alloc_begin(1u);
    assert(g_backends[backend].batch_insert(created, batch_keys, 128u).completed ==
           128u);
    assert(g_backends[backend].batch_query(created, batch_keys, 0u) == 0u);
    assert(g_backends[backend].batch_query(created, batch_keys, 1u) == 1u);
    assert(g_backends[backend].batch_query(created, batch_keys, 63u) ==
           (UINT64_MAX >> 1u));
    assert(g_backends[backend].batch_query(created, batch_keys, 64u) ==
           UINT64_MAX);
    assert(g_backends[backend].batch_query(created, batch_keys, 65u) == 0u);
    assert(g_backends[backend].count(created) == 128u);
    assert(g_backends[backend].slot_capacity(created) >= 128u);
    assert(g_backends[backend].load_factor(created) > 0.0);
    assert(g_backends[backend].logical_bytes(created) != 0u);
    assert(g_backends[backend].allocated_bytes(created) >=
           g_backends[backend].logical_bytes(created));
    assert(g_backends[backend].validate(created));
    assert(g_backends[backend].enumerate(created, accept_with_null_context,
                                         NULL) == BCF_OK);
    assert(g_backends[backend].batch_delete(created, batch_keys, 128u).completed ==
           128u);
    assert(g_backends[backend].reset(created) == BCF_OK);
    assert(fault_alloc_pause() == 0u);
    assert(!g_fault_alloc_triggered);
    fault_alloc_end();
    g_backends[backend].destroy(created);

    const uint32_t allocation_free_levels[] = {
        0u, 3u, g_backends[backend].maximum_expansion};
    for (size_t li = 0u;
         li < sizeof(allocation_free_levels) /
                  sizeof(allocation_free_levels[0]);
         ++li) {
      uint32_t level = allocation_free_levels[li];
      bool duplicate = false;
      for (size_t earlier = 0u; earlier < li; ++earlier)
        duplicate |= allocation_free_levels[earlier] == level;
      if (duplicate || level > g_backends[backend].maximum_expansion)
        continue;
      void *deep = create_at_level(backend, 1u, level);
      assert(deep != NULL);
      uint64_t key = UINT64_C(0x243f6a8885a308d3) ^
                     ((uint64_t)backend << 48u) ^ level;
      fault_alloc_begin(1u);
      assert(g_backends[backend].insert(deep, key) == BCF_OK);
      assert(g_backends[backend].lookup(deep, key));
      assert(g_backends[backend].batch_query(deep, &key, 1u) == 1u);
      assert(g_backends[backend].enumerate(deep, accept_with_null_context,
                                           NULL) == BCF_OK);
      assert(g_backends[backend].count(deep) == 1u);
      assert(g_backends[backend].validate(deep));
      assert(g_backends[backend].delete_one(deep, key) == BCF_OK);
      assert(g_backends[backend].reset(deep) == BCF_OK);
      assert(fault_alloc_pause() == 0u);
      assert(!g_fault_alloc_triggered);
      fault_alloc_end();
      g_backends[backend].destroy(deep);
    }

    void *source = g_backends[backend].create(8u);
    assert(source != NULL);
    size_t source_count = 0u;
    while (backyard_record_count(backend, source) < 1u) {
      assert(source_count < BCF_MAX_FRONT_CAPACITY + 8u);
      uint64_t key = source_count + 1u;
      assert(g_backends[backend].insert(source, key) == BCF_OK);
      source_count++;
    }
    fault_alloc_begin(SIZE_MAX);
    bcf_err_t error = BCF_ERR_INTEGRITY;
    void *expanded = g_backends[backend].expand(source, &error);
    size_t expand_allocations = fault_alloc_pause();
    fault_alloc_end();
    assert(expanded != NULL && error == BCF_OK && expand_allocations != 0u);
    void *expected_expansion = expanded;
    for (size_t fail = 1u; fail <= expand_allocations; ++fail) {
      raw_snapshot_t before = take_raw_snapshot(backend, source);
      fault_alloc_begin(fail);
      error = BCF_OK;
      expanded = g_backends[backend].expand(source, &error);
      size_t failed_calls = fault_alloc_pause();
      assert(g_fault_alloc_triggered && failed_calls >= fail);
      if (expanded == NULL) {
        assert(error == BCF_ERR_ALLOC);
        fault_assert_no_leaks();
      } else {
        assert(error == BCF_OK && g_backends[backend].validate(expanded));
        assert(
            filters_have_equal_contents(backend, expanded, expected_expansion));
        g_backends[backend].destroy(expanded);
        fault_assert_no_leaks();
      }
      fault_alloc_end();
      assert_raw_snapshot_unchanged(backend, source, &before);
      assert(g_backends[backend].validate(source));
    }
    g_backends[backend].destroy(expected_expansion);

    void *right = g_backends[backend].create(8u);
    assert(right != NULL);
    size_t right_count = 0u;
    uint64_t split = (uint64_t)((g_backends[backend].cfg.minibuckets + 1u) / 2u)
                     << g_backends[backend].cfg.rem_bits;
    while (backyard_record_count(backend, right) < 1u) {
      assert(right_count < BCF_MAX_FRONT_CAPACITY + 8u);
      uint64_t key = split + right_count + 1u;
      assert(g_backends[backend].insert(right, key) == BCF_OK);
      right_count++;
    }
    fault_alloc_begin(SIZE_MAX);
    bcf_err_t merge_error = BCF_ERR_INTEGRITY;
    void *merged = g_backends[backend].merge(source, right, &merge_error);
    size_t merge_allocations = fault_alloc_pause();
    fault_alloc_end();
    if (merged == NULL)
      fprintf(stderr, "fault-fixture merge failed for %s: left=%zu right=%zu\n",
              g_backends[backend].name, source_count, right_count);
    assert(merged != NULL && merge_error == BCF_OK && merge_allocations != 0u);
    void *expected_merge = merged;
    for (size_t fail = 1u; fail <= merge_allocations; ++fail) {
      raw_snapshot_t left_before = take_raw_snapshot(backend, source);
      raw_snapshot_t right_before = take_raw_snapshot(backend, right);
      fault_alloc_begin(fail);
      merge_error = BCF_ERR_INTEGRITY;
      merged = g_backends[backend].merge(source, right, &merge_error);
      size_t failed_calls = fault_alloc_pause();
      assert(g_fault_alloc_triggered && failed_calls >= fail);
      if (merged != NULL) {
        assert(merge_error == BCF_OK);
        assert(g_backends[backend].validate(merged));
        assert(filters_have_equal_contents(backend, merged, expected_merge));
        g_backends[backend].destroy(merged);
        fault_assert_no_leaks();
      } else {
        assert(merge_error == BCF_ERR_ALLOC);
        fault_assert_no_leaks();
      }
      fault_alloc_end();
      assert_raw_snapshot_unchanged(backend, source, &left_before);
      assert_raw_snapshot_unchanged(backend, right, &right_before);
      assert(g_backends[backend].validate(source));
      assert(g_backends[backend].validate(right));
    }
    g_backends[backend].destroy(expected_merge);
    g_backends[backend].destroy(right);
    g_backends[backend].destroy(source);
  }

  static const bcf_merge_mode_t modes[] = {
      BCF_MERGE_REINSERT, BCF_MERGE_DIRECT_ORDERED, BCF_MERGE_DIRECT_SHUFFLED};
  for (int backend = 0; backend < 3; ++backend) {
    void *left = g_backends[backend].create(8u);
    bcf_filter_t *left_core = fixture_fixed_core(backend, left);
    void *right = g_backends[backend].create(8u);
    bcf_filter_t *right_core = fixture_fixed_core(backend, right);
    assert(left != NULL && right != NULL);
    for (uint64_t i = 0u; i < 48u; ++i) {
      assert(g_backends[backend].insert(
                 left, i * UINT64_C(0x9e3779b97f4a7c15)) == BCF_OK);
      assert(g_backends[backend].insert(
                 right, (i + 71u) * UINT64_C(0xd6e8feb86659fd93)) == BCF_OK);
    }
    for (size_t mode = 0u; mode < sizeof(modes) / sizeof(modes[0]); ++mode) {
      fault_alloc_begin(SIZE_MAX);
      bcf_filter_t *merged =
          bcf_filter_merge_ex(left_core, right_core, modes[mode], NULL);
      size_t allocations = fault_alloc_pause();
      fault_alloc_end();
      assert(merged != NULL && allocations != 0u);
      bcf_filter_t *expected_merge = merged;
      for (size_t fail = 1u; fail <= allocations; ++fail) {
        raw_snapshot_t left_before = take_raw_snapshot(backend, left);
        raw_snapshot_t right_before = take_raw_snapshot(backend, right);
        fault_alloc_begin(fail);
        merged = bcf_filter_merge_ex(left_core, right_core, modes[mode], NULL);
        size_t failed_calls = fault_alloc_pause();
        assert(g_fault_alloc_triggered && failed_calls >= fail);
        if (merged != NULL) {
          assert(bcf_filter_validate(merged));
          assert(fixed_cores_have_equal_contents(merged, expected_merge));
          bcf_internal_configured_destroy(merged);
          fault_assert_no_leaks();
        } else {
          fault_assert_no_leaks();
        }
        fault_alloc_end();
        assert_raw_snapshot_unchanged(backend, left, &left_before);
        assert_raw_snapshot_unchanged(backend, right, &right_before);
      }
      bcf_internal_configured_destroy(expected_merge);
    }
    g_backends[backend].destroy(left);
    g_backends[backend].destroy(right);
  }
}
#endif

static uint64_t statistical_key(uint64_t ordinal, uint64_t salt);
static uint64_t scenario_salt(uint64_t domain, uint32_t backend, uint32_t level,
                              uint32_t seed);

static void assert_merge_is_exact(int backend, void *left, void *right,
                                  void *merged) {
  if (g_backends[backend].dynamic_x) {
    x_snapshot_t a = {0}, b = {0}, actual = {0}, expected = {0};
    assert(take_independent_x_snapshot(public_x_table(backend, left), &a));
    assert(take_independent_x_snapshot(public_x_table(backend, right), &b));
    assert(
        take_independent_x_snapshot(public_x_table(backend, merged), &actual));
    expected.count = expected.capacity = a.count + b.count;
    expected.records = malloc((expected.count ? expected.count : 1u) *
                              sizeof(*expected.records));
    assert(expected.records != NULL);
    memcpy(expected.records, a.records, a.count * sizeof(*a.records));
    memcpy(expected.records + a.count, b.records, b.count * sizeof(*b.records));
    sort_x_snapshot(&expected);
    assert(equal_x_snapshots(&expected, &actual));
    destroy_x_snapshot(&a);
    destroy_x_snapshot(&b);
    destroy_x_snapshot(&actual);
    destroy_x_snapshot(&expected);
    return;
  }

  ectx_t expected = {0}, actual = {0};
  assert(g_backends[backend].enumerate(left, enum_cb, &expected) == BCF_OK);
  assert(g_backends[backend].enumerate(right, enum_cb, &expected) == BCF_OK);
  assert(g_backends[backend].enumerate(merged, enum_cb, &actual) == BCF_OK);
  if (expected.n > 1u)
    qsort(expected.buf, expected.n, sizeof(*expected.buf), cmp_u64);
  if (actual.n > 1u)
    qsort(actual.buf, actual.n, sizeof(*actual.buf), cmp_u64);
  mutation_property_require("fixed_merge_multiplicity",
      expected.n == actual.n &&
      (expected.n == 0u || memcmp(expected.buf, actual.buf,
                                 expected.n * sizeof(*expected.buf)) == 0));
  free(expected.buf);
  free(actual.buf);
}

static void test_merge_across_levels_and_epochs(void) {
  for (int backend = 0; backend < NUM_BACKENDS; ++backend) {
    for (uint32_t target_level = 0u; target_level < 3u; ++target_level) {
      void *left = g_backends[backend].create(7u);
      void *right = g_backends[backend].create(7u);
      assert(left != NULL && right != NULL);
      for (uint32_t epoch = 0u; epoch <= target_level; ++epoch) {
        for (uint32_t i = 0u; i < 16u; ++i) {
          uint64_t shared = statistical_key((uint64_t)epoch * 32u + i,
                                            UINT64_C(0xbb67ae8584caa73b));
          uint64_t right_key =
              i < 6u ? shared
                     : statistical_key((uint64_t)epoch * 32u + i,
                                       UINT64_C(0x3c6ef372fe94f82b));
          assert(g_backends[backend].insert(left, shared) == BCF_OK);
          assert(g_backends[backend].insert(right, right_key) == BCF_OK);
        }
        if (epoch != target_level) {
          bcf_err_t left_error = BCF_ERR_INTEGRITY;
          bcf_err_t right_error = BCF_ERR_INTEGRITY;
          void *next_left = g_backends[backend].expand(left, &left_error);
          void *next_right = g_backends[backend].expand(right, &right_error);
          assert(next_left != NULL && next_right != NULL);
          assert(left_error == BCF_OK && right_error == BCF_OK);
          g_backends[backend].destroy(left);
          g_backends[backend].destroy(right);
          left = next_left;
          right = next_right;
        }
      }
      raw_snapshot_t left_before = take_raw_snapshot(backend, left);
      raw_snapshot_t right_before = take_raw_snapshot(backend, right);
      bcf_err_t merge_error = BCF_ERR_INTEGRITY;
      void *merged = g_backends[backend].merge(left, right, &merge_error);
      assert(merge_error == BCF_OK);
      merge_error = BCF_ERR_INTEGRITY;
      void *reverse = g_backends[backend].merge(right, left, &merge_error);
      assert(merge_error == BCF_OK);
      assert(merged != NULL);
      assert(reverse != NULL);
      assert(g_backends[backend].validate(merged));
      assert(g_backends[backend].validate(reverse));
      assert(g_backends[backend].count(merged) ==
             g_backends[backend].count(left) +
                 g_backends[backend].count(right));
      assert_merge_is_exact(backend, left, right, merged);
      assert_merge_is_exact(backend, right, left, reverse);
      assert(filters_have_equal_contents(backend, merged, reverse));
      assert_raw_snapshot_unchanged(backend, left, &left_before);
      assert_raw_snapshot_unchanged(backend, right, &right_before);
      g_backends[backend].destroy(reverse);
      g_backends[backend].destroy(merged);
      g_backends[backend].destroy(left);
      g_backends[backend].destroy(right);
    }

    void *left = g_backends[backend].create(7u);
    void *right = g_backends[backend].create(7u);
    assert(left != NULL && right != NULL);
    for (uint32_t level = 0u; level < g_backends[backend].maximum_expansion;
         ++level) {
      bcf_err_t left_error = BCF_ERR_INTEGRITY;
      bcf_err_t right_error = BCF_ERR_INTEGRITY;
      void *next_left = g_backends[backend].expand(left, &left_error);
      void *next_right = g_backends[backend].expand(right, &right_error);
      assert(next_left != NULL && next_right != NULL);
      assert(left_error == BCF_OK && right_error == BCF_OK);
      g_backends[backend].destroy(left);
      g_backends[backend].destroy(right);
      left = next_left;
      right = next_right;
    }
    assert(g_backends[backend].insert(left, UINT64_C(0x123456789)) == BCF_OK);
    assert(g_backends[backend].insert(right, UINT64_C(0xabcdef012)) == BCF_OK);
    raw_snapshot_t left_before = take_raw_snapshot(backend, left);
    raw_snapshot_t right_before = take_raw_snapshot(backend, right);
    bcf_err_t merge_error = BCF_OK;
    assert(g_backends[backend].merge(left, right, &merge_error) == NULL);
    assert(merge_error == BCF_ERR_INVALID_PARAM);
    assert_raw_snapshot_unchanged(backend, left, &left_before);
    assert_raw_snapshot_unchanged(backend, right, &right_before);
    assert(backend_deep_valid(&g_backends[backend], left));
    assert(backend_deep_valid(&g_backends[backend], right));
    g_backends[backend].destroy(left);
    g_backends[backend].destroy(right);
  }
}

/* Keep remainders equal within each run so stable sorting in the
 * independent encoder also predicts the physical append order. Interleave
 * exact short records with full-hash inserts up to the guaranteed fit limit. */
static void test_x_insert_front_images(void) {
  for (int b = 0; b < NUM_BACKENDS; ++b) {
    const backend_t *api = &g_backends[b];
    if (!api->dynamic_x)
      continue;
    for (uint32_t base = 7u; base <= 8u; ++base) {
      for (uint32_t level = 0u; level <= 3u; ++level) {
        void *filter = create_at_level(b, base, level);
        bcf_x_table_t *table = public_x_table(b, filter);
        bcf_x_test_layout_t layout;
        assert(bcf_x_test_layout(table, &layout));
        const uint32_t bits = layout.geometry.base_remainder_bits - level;
        const uint32_t m = layout.geometry.minibuckets;
        const uint64_t domain = (uint64_t)base * m << (bits + level);
        bcf_x_record_t records[64];
        uint32_t owner;
        assert(oracle_x_decode_key(&layout, UINT64_MAX, level, &owner, records));
        for (uint32_t i = 0u; i < layout.front_capacity; ++i) {
          const uint32_t mini = i % 4u ? (17u * i) % m : m - 1u;
          const uint64_t ordinal = (uint64_t)owner * m + mini;
          const uint64_t key = i == 0u ? UINT64_MAX :
              domain * (i % 8u) + ((ordinal + 1u) << bits) - 1u;
          const uint32_t length = i % 3u == 1u ? i % (level + 1u) : level;
          uint32_t actual_owner;
          assert(oracle_x_decode_key(&layout, key, length, &actual_owner,
                                     &records[i]));
          assert(actual_owner == owner);
          if (length == level)
            assert(api->insert(filter, key) == BCF_OK);
          else
            assert(bcf_x_table_insert(table, key, length) == BCF_OK);
          uint8_t expected[64], actual[64];
          assert(oracle_x_encode_bucket(&layout, false, records, i + 1u, expected));
          assert(bcf_x_test_copy_bucket(table, false, owner, actual));
          assert(memcmp(expected, actual, sizeof(actual)) == 0);
        }
        assert(api->validate(filter));
        api->destroy(filter);
      }
    }
  }
}

/* Grouped batches exercise direct packing, transition to ordinary
 * placement, and stopping at a failed element with a pending suffix. */
static void test_grouped_batch_insert(void) {
  for (int b = 0; b < NUM_BACKENDS; ++b) {
    const backend_t *api = &g_backends[b];
    for (uint32_t level = 0; level <= (api->dynamic_x ? 3u : 0u); ++level) {
      void *batch = create_at_level(b, 7u, level);
      void *scalar = create_at_level(b, 7u, level);
      const uint32_t m = api->cfg.minibuckets;
      const uint32_t bits = api->cfg.rem_bits;
      const uint64_t span = (uint64_t)m << (bits - level);
      const uint64_t domain = (uint64_t)(7u * m) << bits;
      for (uint32_t pass = 0; pass < 3u; ++pass) {
        uint64_t keys[160];
        size_t n = pass == 0u ? 32u : pass == 1u ? 16u : 160u;
        for (size_t i = 0; i < n; ++i) {
          const uint64_t owner = pass == 0u ? i / 16u : 0u;
          const uint64_t tag = level ? i % (1u << level) : 0u;
          keys[i] = tag * domain + owner * span +
                    ((i * 13u + pass) % m << (bits - level)) + i % 11u;
        }
        if (pass == 2u)
          keys[n - 1u] = 4u * span;
        bcf_batch_result_t expected = {0u, BCF_OK};
        while (expected.completed < n) {
          expected.error = api->insert(scalar, keys[expected.completed]);
          if (expected.error != BCF_OK)
            break;
          ++expected.completed;
        }
        const bcf_batch_result_t result = api->batch_insert(batch, keys, n);
        assert(result.completed == expected.completed);
        assert(result.error == expected.error);
        assert(api->validate(batch) && filters_have_equal_contents(b, batch, scalar));
        if (api->dynamic_x) {
          bcf_x_table_t *a = public_x_table(b, batch);
          bcf_x_table_t *s = public_x_table(b, scalar);
          bcf_x_test_layout_t layout;
          assert(bcf_x_test_layout(a, &layout));
          uint8_t x[64], y[64];
          for (uint32_t i = 0; i < layout.front_count; ++i) {
            assert(bcf_x_test_copy_bucket(a, false, i, x));
            assert(bcf_x_test_copy_bucket(s, false, i, y));
            assert(memcmp(x, y, sizeof(x)) == 0);
          }
        }
      }
      api->destroy(scalar);
      api->destroy(batch);
    }
  }
}

static void test_parameterized_batch_state_equivalence(void) {
  static const size_t sizes[] = {0u,  1u,  4u,  5u,  8u,  15u, 16u, 17u,
                                 31u, 32u, 33u, 63u, 64u, 65u, 80u};
  for (int backend = 0; backend < NUM_BACKENDS; ++backend) {
    for (uint32_t level = 0u; level <= 3u; ++level) {
      void *batch = g_backends[backend].create(7u);
      void *scalar = g_backends[backend].create(7u);
      assert(batch != NULL && scalar != NULL);
      for (uint32_t depth = 0u; depth < level; ++depth) {
        bcf_err_t ea = BCF_ERR_INTEGRITY, eb = BCF_ERR_INTEGRITY;
        void *next_batch = g_backends[backend].expand(batch, &ea);
        void *next_scalar = g_backends[backend].expand(scalar, &eb);
        assert(next_batch != NULL && next_scalar != NULL && ea == BCF_OK &&
               eb == BCF_OK);
        g_backends[backend].destroy(batch);
        g_backends[backend].destroy(scalar);
        batch = next_batch;
        scalar = next_scalar;
      }
      uint64_t keys[80];
      uint64_t alias_span = ((uint64_t)7u * g_backends[backend].cfg.minibuckets)
                            << g_backends[backend].cfg.rem_bits;
      for (size_t i = 0u; i < 80u; ++i) {
        uint64_t base = UINT64_C(0xd6e8feb86659fd93) * (i % 19u + 1u);
        keys[i] = base + ((i % 4u == 0u) ? alias_span : 0u);
      }
      for (size_t s = 0u; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
        size_t n = sizes[s];
        assert(g_backends[backend].reset(batch) == BCF_OK);
        assert(g_backends[backend].reset(scalar) == BCF_OK);
        bcf_batch_result_t expected_insert = {0u, BCF_OK};
        for (size_t i = 0u; i < n; ++i) {
          expected_insert.error = g_backends[backend].insert(scalar, keys[i]);
          if (expected_insert.error != BCF_OK)
            break;
          ++expected_insert.completed;
        }
        bcf_batch_result_t inserted =
            g_backends[backend].batch_insert(batch, keys, n);
        assert(inserted.completed == expected_insert.completed &&
               inserted.error == expected_insert.error);
        assert(filters_have_equal_contents(backend, batch, scalar));
        assert(g_backends[backend].validate(batch));

        if (n <= 64u) {
          uint64_t present_mask = 0u;
          for (size_t i = 0u; i < n; ++i)
            if (g_backends[backend].lookup(scalar, keys[n - i - 1u]))
              present_mask |= UINT64_C(1) << i;
          uint64_t reversed[64];
          for (size_t i = 0u; i < n; ++i)
            reversed[i] = keys[n - i - 1u];
          mutation_property_require(
              "x_batch_result_mask",
              g_backends[backend].batch_query(batch, reversed, n) ==
                  present_mask);

          /* AMQ false positives remain legal. Compare absent and mixed batch
           * results with scalar lookup at every expansion level instead of
           * assuming either mask is zero. */
          uint64_t absent[64], mixed[64];
          uint64_t absent_mask = 0u, mixed_mask = 0u;
          for (size_t i = 0u; i < n; ++i) {
            absent[i] = reversed[i] ^ UINT64_C(0x8000000000000000);
            mixed[i] = (i & 1u) == 0u ? reversed[i] : absent[i];
            if (g_backends[backend].lookup(scalar, absent[i]))
              absent_mask |= UINT64_C(1) << i;
            if (g_backends[backend].lookup(scalar, mixed[i]))
              mixed_mask |= UINT64_C(1) << i;
          }
          assert(g_backends[backend].batch_query(batch, absent, n) ==
                 absent_mask);
          assert(g_backends[backend].batch_query(batch, mixed, n) ==
                 mixed_mask);
        }

        bcf_batch_result_t expected_delete = {0u, BCF_OK};
        for (size_t i = 0u; i < n; ++i) {
          expected_delete.error = g_backends[backend].delete_one(scalar, keys[i]);
          if (expected_delete.error != BCF_OK)
            break;
          ++expected_delete.completed;
        }
        bcf_batch_result_t deleted =
            g_backends[backend].batch_delete(batch, keys, n);
        assert(deleted.completed == expected_delete.completed &&
               deleted.error == expected_delete.error);
        assert(filters_have_equal_contents(backend, batch, scalar));
        assert(g_backends[backend].validate(batch));
      }
      g_backends[backend].destroy(batch);
      g_backends[backend].destroy(scalar);
    }
  }
}

static void test_public_boundaries_batches_and_enumeration(void) {
  uint64_t boundary[68] = {0u, 1u, UINT64_MAX, UINT64_MAX - 1u};
  for (uint32_t bit = 0u; bit < 64u; ++bit)
    boundary[4u + bit] = UINT64_C(1) << bit;

  for (int b = 0; b < NUM_BACKENDS; ++b) {
    void *filter = g_backends[b].create(7u);
    assert(filter != NULL);
    for (size_t i = 0u; i < sizeof(boundary) / sizeof(boundary[0]); ++i) {
      assert(g_backends[b].insert(filter, boundary[i]) == BCF_OK);
      assert(g_backends[b].lookup(filter, boundary[i]));
      assert(g_backends[b].delete_one(filter, boundary[i]) == BCF_OK);
      assert(g_backends[b].count(filter) == 0u);
    }
    for (size_t i = 0u; i < 16u; ++i)
      assert(g_backends[b].insert(filter, boundary[i]) == BCF_OK);
    stopping_enumeration_t stop = {.stop_after = 5u};
    assert(g_backends[b].enumerate(filter, stop_enumeration, &stop) ==
           BCF_ERR_STOPPED);
    assert(stop.calls == stop.stop_after);
    assert(g_backends[b].count(filter) == 16u);
    g_backends[b].destroy(filter);

    void *batch = g_backends[b].create(1u);
    void *scalar = g_backends[b].create(1u);
    uint64_t keys[1024];
    bcf_ref_model_t expected;
    bcrm_init(&expected, 1024u);
    assert(batch != NULL && scalar != NULL);
    for (size_t i = 0u; i < 1024u; ++i)
      keys[i] = UINT64_C(0xa0761d6478bd642f) * (i + 1u);
    size_t scalar_success = 0u;
    for (size_t i = 0u; i < 1024u; ++i) {
      bcf_err_t status = g_backends[b].insert(scalar, keys[i]);
      assert(status == BCF_OK || status == BCF_ERR_FULL);
      if (status != BCF_OK)
        break;
      if (status == BCF_OK) {
        scalar_success++;
        bcrm_insert(&expected, canonical_of(&g_backends[b].cfg, 1u, keys[i]));
      }
    }
    bcf_batch_result_t inserted = g_backends[b].batch_insert(batch, keys, 1024u);
    assert(inserted.completed == scalar_success && inserted.error == BCF_ERR_FULL);
    backend_t view = g_backends[b];
    view.bf = batch;
    assert(multiset_matches(&view, &expected, NULL));
    assert(g_backends[b].count(batch) == g_backends[b].count(scalar));
    size_t scalar_deleted = 0u;
    bcf_err_t delete_error = BCF_OK;
    for (size_t i = 0u; i < 1024u; ++i) {
      delete_error = g_backends[b].delete_one(scalar, keys[i]);
      if (delete_error != BCF_OK)
        break;
      ++scalar_deleted;
    }
    bcf_batch_result_t deleted = g_backends[b].batch_delete(batch, keys, 1024u);
    assert(deleted.completed == scalar_deleted && deleted.error == delete_error);
    assert(g_backends[b].count(batch) == 0u &&
           g_backends[b].count(scalar) == 0u);
    assert(backend_deep_valid(&g_backends[b], batch));
    bcrm_destroy(&expected);
    g_backends[b].destroy(batch);
    g_backends[b].destroy(scalar);
  }
}

static void test_public_metrics(void) {
  static const uint32_t front_counts[] = {1u,   7u,    8u,    9u,   63u,
                                          64u,  65u,   128u,  511u, 512u,
                                          513u, 4095u, 4096u, 4097u};
  for (int backend = 0; backend < NUM_BACKENDS; ++backend) {
    for (size_t f = 0u; f < sizeof(front_counts) / sizeof(front_counts[0]);
         ++f) {
      void *filter = g_backends[backend].create(front_counts[f]);
      assert(filter != NULL);
      size_t overhead = g_backends[backend].allocated_bytes(filter) -
                        g_backends[backend].logical_bytes(filter);
      for (uint32_t level = 0u; level <= 3u; ++level) {
        uint64_t fronts = (uint64_t)front_counts[f] << level;
        bcf_crumb_geometry_t crumb_geometry;
        assert(bcf_crumb_geometry_for_front_count(8u, (size_t)fronts,
                                                   &crumb_geometry));
        uint64_t backs = crumb_geometry.allocated_back_buckets;
        size_t expected_logical = (size_t)(fronts + backs) * 64u;
        size_t expected_capacity;
        if (g_backends[backend].dynamic_x) {
          bcf_x_test_layout_t layout;
          assert(bcf_x_test_layout(public_x_table(backend, filter), &layout));
          expected_capacity =
              (size_t)fronts * layout.front_capacity +
              crumb_geometry.addressable_back_buckets * layout.back_capacity;
        } else {
          expected_capacity =
              (size_t)fronts * g_backends[backend].cfg.front_capacity +
              crumb_geometry.addressable_back_buckets *
                  g_backends[backend].cfg.back_capacity;
        }
        assert(g_backends[backend].slot_capacity(filter) == expected_capacity);
        assert(g_backends[backend].logical_bytes(filter) == expected_logical);
        assert(g_backends[backend].allocated_bytes(filter) ==
               expected_logical + overhead);
        assert(g_backends[backend].count(filter) == 0u);
        assert(g_backends[backend].load_factor(filter) == 0.0);
        assert(g_backends[backend].insert(filter, UINT64_C(0x123456789abcdef0) +
                                                      level) == BCF_OK);
        assert(g_backends[backend].count(filter) == 1u);
        assert(g_backends[backend].load_factor(filter) ==
               1.0 / (double)expected_capacity);
        assert(g_backends[backend].reset(filter) == BCF_OK);
        assert(g_backends[backend].logical_bytes(filter) == expected_logical);
        assert(g_backends[backend].allocated_bytes(filter) ==
               expected_logical + overhead);
        if (level != 3u) {
          bcf_err_t error = BCF_ERR_INTEGRITY;
          void *next = g_backends[backend].expand(filter, &error);
          assert(next != NULL && error == BCF_OK);
          g_backends[backend].destroy(filter);
          filter = next;
        }
      }
      g_backends[backend].destroy(filter);
    }
  }

  /* Small base geometry makes every representable level affordable, including
   * BCF36's level 15.  This catches late-level shift and size arithmetic which
   * the broad geometry matrix above deliberately caps at level three. */
  for (int backend = 0; backend < NUM_BACKENDS; ++backend) {
    void *filter = g_backends[backend].create(1u);
    assert(filter != NULL);
    size_t overhead = g_backends[backend].allocated_bytes(filter) -
                      g_backends[backend].logical_bytes(filter);
    for (uint32_t level = 0u; level <= g_backends[backend].maximum_expansion;
         ++level) {
      uint64_t fronts = UINT64_C(1) << level;
      bcf_crumb_geometry_t crumb_geometry;
      assert(bcf_crumb_geometry_for_front_count(8u, (size_t)fronts,
                                                 &crumb_geometry));
      uint64_t backs = crumb_geometry.allocated_back_buckets;
      size_t expected_logical = (size_t)(fronts + backs) * 64u;
      size_t expected_capacity;
      if (g_backends[backend].dynamic_x) {
        bcf_x_test_layout_t layout;
        assert(bcf_x_test_layout(public_x_table(backend, filter), &layout));
        expected_capacity =
            (size_t)fronts * layout.front_capacity +
            crumb_geometry.addressable_back_buckets * layout.back_capacity;
      } else {
        expected_capacity =
            (size_t)fronts * g_backends[backend].cfg.front_capacity +
            crumb_geometry.addressable_back_buckets *
                g_backends[backend].cfg.back_capacity;
      }
      assert(g_backends[backend].slot_capacity(filter) == expected_capacity);
      assert(g_backends[backend].logical_bytes(filter) == expected_logical);
      assert(g_backends[backend].allocated_bytes(filter) ==
             expected_logical + overhead);
      if (level != g_backends[backend].maximum_expansion) {
        bcf_err_t error = BCF_ERR_INTEGRITY;
        void *next = g_backends[backend].expand(filter, &error);
        assert(next != NULL && error == BCF_OK);
        g_backends[backend].destroy(filter);
        filter = next;
      }
    }
    g_backends[backend].destroy(filter);
  }

  size_t out = SIZE_MAX;
  assert(!bcf_slot_capacity_for_geometry(NULL, 1u, &out) && out == 0u);
  assert(!bcf_slot_capacity_for_geometry(&bcf53_config, 0u, &out) && out == 0u);
  assert(!bcf_slot_capacity_for_geometry(&bcf53_config, 1u, NULL));
  assert(!bcf_slot_capacity_for_geometry(&bcf53_config, SIZE_MAX, &out) &&
         out == 0u);
  /* At this boundary the rounded numerator fits, but adding ratio before
   * subtracting one would wrap. The ILP32 arithmetic proof detects that
   * intermediate overflow; both native profiles must still reject capacity.
   */
  out = SIZE_MAX;
  assert(!bcf_slot_capacity_for_geometry(&bcf53_config, SIZE_MAX - 7u, &out) &&
         out == 0u);
  out = SIZE_MAX;
  assert(!bcf_slot_capacity_for_geometry(&bcf36_config, SIZE_MAX - 7u, &out) &&
         out == 0u);
  assert(bcf_slot_capacity_for_geometry(&bcf53_config, BCF_MAX_FRONT_BUCKETS,
                                        &out));
  assert(out != 0u);
  bcf_config_t invalid = bcf53_config;
  invalid.front_back_ratio = 0u;
  assert(!bcf_slot_capacity_for_geometry(&invalid, 1u, &out) && out == 0u);

  for (int backend = 0; backend < 3; ++backend) {
    bcf_filter_t *filter = g_backends[backend].create(7u);
    assert(filter != NULL);
    assert(bcf_filter_front_bucket_count(filter) == 7u);
    assert(bcf_filter_logical_bits_per_item(NULL, 1u) == 0.0);
    assert(bcf_filter_allocated_bits_per_item(NULL, 1u) == 0.0);
    assert(bcf_filter_paper_space_efficiency(NULL, 1u, 0.01) == 0.0);
    assert(bcf_filter_logical_bits_per_item(filter, 0u) == 0.0);
    assert(bcf_filter_allocated_bits_per_item(filter, 0u) == 0.0);
    assert(bcf_filter_paper_space_efficiency(filter, 0u, 0.01) == 0.0);
    assert(bcf_filter_paper_space_efficiency(filter, 3u, 0.0) == 0.0);
    assert(bcf_filter_paper_space_efficiency(filter, 3u, 1.0) == 0.0);
    assert(bcf_filter_paper_space_efficiency(filter, 3u, -0.01) == 0.0);
    assert(bcf_filter_paper_space_efficiency(filter, 3u, 1.01) == 0.0);
    assert(bcf_filter_paper_space_efficiency(filter, 3u, NAN) == 0.0);
    assert(bcf_filter_logical_bits_per_item(filter, 3u) ==
           (double)bcf_filter_logical_bytes(filter) * 8.0 / 3.0);
    assert(bcf_filter_allocated_bits_per_item(filter, 3u) ==
           (double)bcf_filter_allocated_bytes(filter) * 8.0 / 3.0);
    double expected_efficiency =
        3.0 * log2(1.0 / 0.01) /
        ((double)bcf_filter_logical_bytes(filter) * 8.0);
    assert(fabs(bcf_filter_paper_space_efficiency(filter, 3u, 0.01) -
                expected_efficiency) < 1e-12);
    assert(bcf_slot_capacity_for_geometry(&filter->cfg,
                                          filter->num_front_buckets, &out));
    assert(out == bcf_filter_slot_capacity(filter));
    g_backends[backend].destroy(filter);
  }
}

static bool assignment_oracle_search(size_t index, size_t n_left,
                                     size_t right_capacity,
                                     const size_t *demand,
                                     const uint32_t *choice0,
                                     const uint32_t *choice1, size_t *loads) {
  if (index == n_left)
    return true;
  if (choice0[index] == choice1[index]) {
    uint32_t bucket = choice0[index];
    if (demand[index] > right_capacity - loads[bucket])
      return false;
    loads[bucket] += demand[index];
    bool feasible = assignment_oracle_search(index + 1u, n_left, right_capacity,
                                             demand, choice0, choice1, loads);
    loads[bucket] -= demand[index];
    return feasible;
  }
  for (size_t take0 = 0u; take0 <= demand[index]; ++take0) {
    size_t take1 = demand[index] - take0;
    uint32_t b0 = choice0[index], b1 = choice1[index];
    if (take0 > right_capacity - loads[b0] ||
        take1 > right_capacity - loads[b1])
      continue;
    loads[b0] += take0;
    loads[b1] += take1;
    bool feasible = assignment_oracle_search(index + 1u, n_left, right_capacity,
                                             demand, choice0, choice1, loads);
    loads[b0] -= take0;
    loads[b1] -= take1;
    if (feasible)
      return true;
  }
  return false;
}

static bool assignment_oracle(size_t n_left, size_t n_right,
                              size_t right_capacity, const size_t *demand,
                              const uint32_t *choice0,
                              const uint32_t *choice1) {
  size_t loads[8] = {0};
  assert(n_right <= sizeof(loads) / sizeof(*loads));
  for (size_t i = 0u; i < n_left; ++i)
    if (choice0[i] >= n_right || choice1[i] >= n_right)
      return false;
  return assignment_oracle_search(0u, n_left, right_capacity, demand, choice0,
                                  choice1, loads);
}

static size_t
assignment_oracle_max_flow(size_t index, size_t n_left, size_t right_capacity,
                           const size_t *demand, const uint32_t *choice0,
                           const uint32_t *choice1, size_t *loads) {
  if (index == n_left)
    return 0u;
  size_t best = 0u;
  if (choice0[index] == choice1[index]) {
    uint32_t bucket = choice0[index];
    size_t available = right_capacity - loads[bucket];
    size_t limit = demand[index] < available ? demand[index] : available;
    for (size_t placed = 0u; placed <= limit; ++placed) {
      loads[bucket] += placed;
      size_t total = placed + assignment_oracle_max_flow(
                                  index + 1u, n_left, right_capacity, demand,
                                  choice0, choice1, loads);
      loads[bucket] -= placed;
      if (total > best)
        best = total;
    }
    return best;
  }
  uint32_t b0 = choice0[index], b1 = choice1[index];
  for (size_t take0 = 0u; take0 <= demand[index]; ++take0) {
    if (take0 > right_capacity - loads[b0])
      continue;
    for (size_t take1 = 0u; take1 <= demand[index] - take0; ++take1) {
      if (take1 > right_capacity - loads[b1])
        continue;
      loads[b0] += take0;
      loads[b1] += take1;
      size_t total =
          take0 + take1 +
          assignment_oracle_max_flow(index + 1u, n_left, right_capacity, demand,
                                     choice0, choice1, loads);
      loads[b0] -= take0;
      loads[b1] -= take1;
      if (total > best)
        best = total;
    }
  }
  return best;
}

static void assert_assignment_case(size_t n_left, size_t n_right,
                                   size_t right_capacity, const size_t *demand,
                                   const uint32_t *choice0,
                                   const uint32_t *choice1,
                                   bool exact_infeasible_stats) {
  size_t take0[8];
  bcf_merge_assign_stats_t stats;
  memset(take0, 0xa5, sizeof(take0));
  memset(&stats, 0xa5, sizeof(stats));
  bool feasible = assignment_oracle(n_left, n_right, right_capacity, demand,
                                    choice0, choice1);
  size_t reduced[8], load[8] = {0};
  assert(bcf_test_merge_run_assignment(n_left, right_capacity, demand, choice0,
                                       choice1, reduced) ==
         (feasible ? BCF_OK : BCF_ERR_FULL));
  if (feasible) {
    for (size_t i = 0; i < n_left; ++i) {
      assert(reduced[i] <= demand[i]);
      load[choice0[i]] += reduced[i];
      load[choice1[i]] += demand[i] - reduced[i];
    }
    for (size_t i = 0; i < n_right; ++i)
      assert(load[i] <= right_capacity);
  }
  bcf_merge_assign_status_t status = bcf_solve_two_choice_assignment(
      n_left, n_right, right_capacity, demand, choice0, choice1, take0, &stats);
  assert(status ==
         (feasible ? BCF_MERGE_ASSIGN_OK : BCF_MERGE_ASSIGN_INFEASIBLE));
  if (!feasible) {
    for (size_t i = 0u; i < n_left; ++i)
      assert(take0[i] == 0u);
    size_t total = 0u;
    for (size_t i = 0u; i < n_left; ++i)
      total += demand[i];
    assert(stats.total_demand == total && stats.max_flow < total);
    if (exact_infeasible_stats) {
      size_t loads[8] = {0};
      assert(stats.max_flow ==
             assignment_oracle_max_flow(0u, n_left, right_capacity, demand,
                                        choice0, choice1, loads));
    }
    assert(stats.min_bucket_load <= stats.max_bucket_load);
    assert(stats.max_bucket_load <= right_capacity);
    assert(stats.full_bucket_count <= n_right &&
           stats.unused_bucket_count <= n_right);
    return;
  }

  size_t loads[8] = {0};
  size_t total = 0u;
  for (size_t i = 0u; i < n_left; ++i) {
    assert(take0[i] <= demand[i]);
    total += demand[i];
    loads[choice0[i]] += take0[i];
    loads[choice1[i]] += demand[i] - take0[i];
  }
  size_t minimum = n_right == 0u ? 0u : SIZE_MAX;
  size_t maximum = 0u, full = 0u, unused = 0u;
  for (size_t bucket = 0u; bucket < n_right; ++bucket) {
    assert(loads[bucket] <= right_capacity);
    if (loads[bucket] < minimum)
      minimum = loads[bucket];
    if (loads[bucket] > maximum)
      maximum = loads[bucket];
    full += loads[bucket] == right_capacity;
    unused += loads[bucket] == 0u;
  }
  assert(stats.total_demand == total && stats.max_flow == total);
  assert(stats.min_bucket_load == minimum && stats.max_bucket_load == maximum);
  assert(stats.full_bucket_count == full &&
         stats.unused_bucket_count == unused);
}

static void test_merge_assignment_solver(bool thorough) {
  size_t demand[8] = {0};
  uint32_t choice0[8] = {0}, choice1[8] = {0};
  for (unsigned missing = 1u; missing < 32u; ++missing) {
    size_t take0 = 99u;
    bcf_merge_assign_stats_t stats = {
        .total_demand = 99u, .max_flow = 99u, .min_bucket_load = 99u,
        .max_bucket_load = 99u, .full_bucket_count = 99u,
        .unused_bucket_count = 99u};
    assert(bcf_solve_two_choice_assignment(
               1u, 1u, 1u, (missing & 1u) ? NULL : demand,
               (missing & 2u) ? NULL : choice0,
               (missing & 4u) ? NULL : choice1,
               (missing & 8u) ? NULL : &take0,
               (missing & 16u) ? NULL : &stats) == BCF_MERGE_ASSIGN_INVALID);
    assert(take0 == ((missing & 8u) ? 99u : 0u));
    size_t expected = (missing & 16u) ? 99u : 0u;
    assert(stats.total_demand == expected && stats.max_flow == expected &&
           stats.min_bucket_load == expected && stats.max_bucket_load == expected &&
           stats.full_bucket_count == expected && stats.unused_bucket_count == expected);
  }

  for (size_t n_right = 0u; n_right <= 3u; ++n_right)
    for (size_t capacity = 0u; capacity <= 3u; ++capacity)
      assert_assignment_case(0u, n_right, capacity, NULL, NULL, NULL, true);

  size_t exhaustive_limit = thorough ? 3u : 1u;
  for (size_t n_left = 1u; n_left <= exhaustive_limit; ++n_left) {
    for (size_t n_right = 1u; n_right <= exhaustive_limit; ++n_right) {
      size_t radix = 4u * n_right * n_right;
      size_t cases = 1u;
      for (size_t i = 0u; i < n_left; ++i)
        cases *= radix;
      for (size_t encoded = 0u; encoded < cases; ++encoded) {
        size_t value = encoded;
        for (size_t i = 0u; i < n_left; ++i) {
          demand[i] = value % 4u;
          value /= 4u;
          choice0[i] = (uint32_t)(value % n_right);
          value /= n_right;
          choice1[i] = (uint32_t)(value % n_right);
          value /= n_right;
        }
        for (size_t capacity = 0u; capacity <= 3u; ++capacity)
          assert_assignment_case(n_left, n_right, capacity, demand, choice0,
                                 choice1, true);
      }
    }
  }

  /* A cyclic core with a forced alias, a peeled leaf, a reversed
   * parallel edge and an independent two-bucket component. */
  assert_assignment_case(7, 6, 4, (size_t[]){2, 2, 3, 1, 5, 2, 7},
                         (uint32_t[]){0, 1, 2, 0, 3, 1, 4},
                         (uint32_t[]){1, 2, 0, 0, 2, 0, 5}, false);

  uint64_t saved_rng = g_rng;
  g_rng = UINT64_C(0x6a09e667f3bcc909);
  size_t random_trials = thorough ? 5000u : 64u;
  for (size_t trial = 0u; trial < random_trials; ++trial) {
    size_t n_left = 1u + rnd_below(6u);
    size_t n_right = 1u + rnd_below(5u);
    size_t capacity = rnd_below(6u);
    for (size_t i = 0u; i < n_left; ++i) {
      demand[i] = rnd_below(6u);
      choice0[i] = rnd_below((uint32_t)n_right);
      choice1[i] = rnd_below((uint32_t)n_right);
    }
    assert_assignment_case(n_left, n_right, capacity, demand, choice0, choice1,
                           false);
  }
  g_rng = saved_rng;

  size_t take0[2] = {7u, 7u};
  bcf_merge_assign_stats_t stats;
  const size_t invalid_demand[2] = {1u, 1u};
  const uint32_t invalid_choice0[2] = {0u, 2u};
  const uint32_t invalid_choice1[2] = {1u, 0u};
  memset(&stats, 0, sizeof(stats));
  assert(bcf_solve_two_choice_assignment(
             2u, 2u, 1u, invalid_demand, invalid_choice0, invalid_choice1,
             take0, &stats) == BCF_MERGE_ASSIGN_INVALID);
  assert(take0[0] == 0u && take0[1] == 0u);
  assert(bcf_solve_two_choice_assignment(1u, 1u, 1u, NULL, invalid_choice0,
                                         invalid_choice1, take0,
                                         &stats) == BCF_MERGE_ASSIGN_INVALID);
  assert(bcf_solve_two_choice_assignment(
             1u, 1u, 1u, invalid_demand, invalid_choice0, invalid_choice1,
             take0, NULL) == BCF_MERGE_ASSIGN_INVALID);
}

static void test_expand_reinsert_error_propagation(void) {
  struct bcf53_t *source = bcf53_fixture_create(1u);
  const uint64_t key = UINT64_C(0x8f3f73b5cf1c9ade);
  assert(source != NULL && bcf53_insert(source, key) == BCF_OK);
  assert(bcf53_count(source) == 1u && bcf53_lookup(source, key));

  bcf_test_force_expand_insert_error(BCF_ERR_FULL);
  bcf_err_t error = BCF_OK;
  struct bcf53_t *expanded = bcf53_fixture_expand(source, &error);
  assert(expanded == NULL && error == BCF_ERR_FULL);
  assert(bcf53_count(source) == 1u && bcf53_lookup(source, key));
  assert(bcf53_validate(source));
  bcf53_destroy(source);
}

static void test_fixed_merge_modes_and_failures(void) {
  /* Exercise the production allocation preflight with a simulated 32-bit
   * size_t limit. Direct merge stores three uint32_t fields per tail record;
   * the first rejected product would otherwise wrap to an eight-byte malloc. */
  uint64_t bytes = UINT64_MAX;
  const uint32_t tail_record_bytes = 3u * (uint32_t)sizeof(uint32_t);
  const uint64_t max_records = UINT32_MAX / tail_record_bytes;
  assert(bcf_region_bytes_for_limit(max_records, tail_record_bytes,
                                    UINT32_MAX, &bytes));
  assert(bytes == UINT64_C(4294967292));
  assert(!bcf_region_bytes_for_limit(max_records + 1u, tail_record_bytes,
                                     UINT32_MAX, &bytes));
  assert(bytes == 0u);
  assert(bcf_region_bytes_for_limit(0u, tail_record_bytes, UINT32_MAX, &bytes));
  assert(bytes == 0u);
  static const bcf_merge_mode_t modes[] = {
      BCF_MERGE_REINSERT, BCF_MERGE_DIRECT_ORDERED, BCF_MERGE_DIRECT_SHUFFLED};
  struct bcf53_t *left = bcf53_fixture_create(8u);
  struct bcf53_t *right = bcf53_fixture_create(8u);
  bcf_ref_model_t expected;
  bcrm_init(&expected, 256u);
  assert(left != NULL && right != NULL);
  for (size_t i = 0u; i < 96u; ++i) {
    uint64_t key = UINT64_C(0x9e3779b97f4a7c15) * (i + 1u);
    assert(bcf53_insert(left, key) == BCF_OK);
    bcrm_insert(&expected, canonical_of(&bcf53_config, 8u, key));
  }
  for (size_t i = 64u; i < 144u; ++i) {
    uint64_t key = UINT64_C(0x9e3779b97f4a7c15) * (i + 1u);
    assert(bcf53_insert(right, key) == BCF_OK);
    bcrm_insert(&expected, canonical_of(&bcf53_config, 8u, key));
  }
  for (size_t m = 0u; m < sizeof(modes) / sizeof(modes[0]); ++m) {
    bcf_err_t merge_error = BCF_ERR_INTEGRITY;
    bcf_filter_t *merged =
        bcf_filter_merge_ex((const bcf_filter_t *)left,
                            (const bcf_filter_t *)right, modes[m],
                            &merge_error);
    backend_t view = g_backends[0];
    view.bf = merged;
    assert(merged != NULL && merge_error == BCF_OK &&
           bcf_filter_validate(merged));
    assert(multiset_matches(&view, &expected, NULL));
    bcf_internal_configured_destroy(merged);
  }
  bcf_err_t merge_error = BCF_OK;
  assert(bcf_filter_merge_ex((const bcf_filter_t *)left,
                             (const bcf_filter_t *)right,
                             (bcf_merge_mode_t)99, &merge_error) == NULL);
  assert(merge_error == BCF_ERR_INVALID_PARAM);
  bcf_err_t error = BCF_ERR_INTEGRITY;
  bcf_filter_t *public_merge =
      bcf_filter_merge((const bcf_filter_t *)left, (const bcf_filter_t *)right,
                       &error);
  backend_t public_view = g_backends[0];
  public_view.bf = public_merge;
  assert(public_merge != NULL && error == BCF_OK &&
         multiset_matches(&public_view, &expected, NULL));
  bcf_internal_configured_destroy(public_merge);

  struct bcf53_t *expanded = bcf53_fixture_expand(left, &error);
  assert(expanded != NULL && error == BCF_OK);
  error = BCF_OK;
  assert(bcf53_fixture_merge(expanded, right, &error) == NULL);
  assert(error == BCF_ERR_INVALID_PARAM);
  bcf53_destroy(expanded);
  bcf_ref_model_t left_model, right_model;
  bcrm_init(&left_model, 128u);
  bcrm_init(&right_model, 128u);
  for (size_t i = 0u; i < 96u; ++i)
    bcrm_insert(&left_model,
                canonical_of(&bcf53_config, 8u,
                             UINT64_C(0x9e3779b97f4a7c15) * (i + 1u)));
  for (size_t i = 64u; i < 144u; ++i)
    bcrm_insert(&right_model,
                canonical_of(&bcf53_config, 8u,
                             UINT64_C(0x9e3779b97f4a7c15) * (i + 1u)));

  struct bcf53_t *dense_left = bcf53_fixture_create(1u);
  struct bcf53_t *dense_right = bcf53_fixture_create(1u);
  assert(dense_left != NULL && dense_right != NULL);
  for (size_t i = 0u; i < 31u; ++i)
    assert(bcf53_insert(dense_left, UINT64_C(0x5a)) == BCF_OK);
  for (size_t i = 0u; i < 30u; ++i)
    assert(bcf53_insert(dense_right, UINT64_C(0x5a)) == BCF_OK);
  bcf_test_reset_merge_tail_trace();
  bcf_test_force_merge_exact_fallback(1);
  bcf_filter_t *fallback = bcf_filter_merge_direct_shuffled(
      (const bcf_filter_t *)dense_left, (const bcf_filter_t *)dense_right);
  bcf_test_force_merge_exact_fallback(0);
  mutation_property_require("fixed_merge_multiplicity",
                            fallback != NULL &&
                                bcf_filter_count(fallback) == 61u);
  bcf_merge_tail_trace_t fallback_trace;
  assert(bcf_test_get_merge_tail_trace(&fallback_trace));
  assert(fallback_trace.placement_attempts == 1u);
  assert(fallback_trace.staged_tail_records != 0u);
  assert(fallback_trace.placement_successes == 1u);
  bcf_internal_configured_destroy(fallback);

  bcf_filter_t left_before = *(bcf_filter_t *)dense_left;
  bcf_filter_t right_before = *(bcf_filter_t *)dense_right;
  uint8_t left_front[64], left_back[64], right_front[64], right_back[64];
  memcpy(left_front, left_before.front_buckets, 64u);
  memcpy(left_back, left_before.back_buckets, 64u);
  memcpy(right_front, right_before.front_buckets, 64u);
  memcpy(right_back, right_before.back_buckets, 64u);
  bcf_test_force_merge_tail_failure(1);
  assert(bcf_filter_merge_direct_shuffled((const bcf_filter_t *)dense_left,
                                          (const bcf_filter_t *)dense_right) ==
         NULL);
  /* The public path is enumeration/reinsertion, so a direct-tail test fault
   * cannot affect it. */
  error = BCF_ERR_INTEGRITY;
  bcf_filter_t *public_fallback = bcf_filter_merge(
      (const bcf_filter_t *)dense_left, (const bcf_filter_t *)dense_right,
      &error);
  assert(public_fallback != NULL && error == BCF_OK &&
         bcf_filter_count(public_fallback) == 61u);
  bcf_internal_configured_destroy(public_fallback);
  bcf_test_force_merge_tail_failure(0);
  assert(memcmp(left_front, ((bcf_filter_t *)dense_left)->front_buckets, 64u) ==
         0);
  assert(memcmp(left_back, ((bcf_filter_t *)dense_left)->back_buckets, 64u) ==
         0);
  assert(memcmp(right_front, ((bcf_filter_t *)dense_right)->front_buckets,
                64u) == 0);
  assert(memcmp(right_back, ((bcf_filter_t *)dense_right)->back_buckets, 64u) ==
         0);
  assert(bcf53_validate(dense_left) && bcf53_validate(dense_right));

  bcf53_destroy(dense_left);
  bcf53_destroy(dense_right);
  bcf53_destroy(left);
  bcf53_destroy(right);
  bcrm_destroy(&left_model);
  bcrm_destroy(&right_model);
  bcrm_destroy(&expected);
}

/* The parents of children 2, 8 and 10 each fit in two nonfull source
 * fronts. At F=12 those children exhaust the triangle {0,1},{0,2},{1,2}.
 * One extra occurrence is infeasible despite unused physical buckets. */
static void test_merge_run_triangle(int backend) {
  const bcf_config_t *cfg = &g_backends[backend].cfg;
  void *a = create_at_level(backend, 6, 0), *b = create_at_level(backend, 6, 0);
  assert(a && b);
  const uint32_t children[] = {2, 8, 10};
  for (unsigned i = 0; i < 3; ++i) {
    uint64_t key = (uint64_t)(children[i] / 2) * cfg->minibuckets << cfg->rem_bits;
    for (uint32_t j = 0; j < cfg->front_capacity + cfg->back_capacity; ++j)
      assert(g_backends[backend].insert(j % 2 ? a : b, key) == BCF_OK);
  }
  bcf_filter_t *left = fixture_fixed_core(backend, a);
  bcf_filter_t *right = fixture_fixed_core(backend, b);
  assert(!backyard_record_count(backend, a) && !backyard_record_count(backend, b));
  bcf_err_t err;
  bcf_filter_t *out = bcf_filter_merge_ex(left, right, BCF_MERGE_DIRECT_ORDERED, &err);
  assert(out && err == BCF_OK && bcf_filter_validate(out));
  for (uint32_t i = 0; i < 3; ++i)
    assert(bcf_test_back_bucket_count(out, i) == cfg->back_capacity);
  void *handle = fixture_wrap_fixed(backend, out);
  assert(handle);
  assert_merge_is_exact(backend, a, b, handle);
  g_backends[backend].destroy(handle);
#ifdef DRAUGR_BCF_FAULT_ALLOC
  if (backend == 0) {
    for (size_t fail = 1u;; ++fail) {
      fault_alloc_begin(fail);
      out = bcf_filter_merge_ex(left, right, BCF_MERGE_DIRECT_ORDERED, &err);
      size_t calls = fault_alloc_pause();
      if (out) {
        assert(calls < fail && err == BCF_OK);
        bcf_internal_configured_destroy(out);
      } else {
        assert(g_fault_alloc_triggered && err == BCF_ERR_ALLOC);
      }
      fault_assert_no_leaks();
      fault_alloc_end();
      if (calls < fail)
        break;
    }
  }
#endif
  assert(g_backends[backend].insert(a, (uint64_t)cfg->minibuckets <<
                                         cfg->rem_bits) == BCF_OK);
  raw_snapshot_t before_a = take_raw_snapshot(backend, a);
  raw_snapshot_t before_b = take_raw_snapshot(backend, b);
  assert(!bcf_filter_merge_ex(left, right, BCF_MERGE_DIRECT_ORDERED, &err));
  assert(err == BCF_ERR_FULL);
  assert_raw_snapshot_unchanged(backend, a, &before_a);
  assert_raw_snapshot_unchanged(backend, b, &before_b);
  g_backends[backend].destroy(a);
  g_backends[backend].destroy(b);
}

static void test_merge_run_boundaries(int backend) {
  const bcf_config_t *cfg = &g_backends[backend].cfg;
  for (uint32_t room = 1; room <= 2; ++room) {
    void *a = create_at_level(backend, 8, 0), *b = create_at_level(backend, 8, 0);
    assert(a && b);
    for (uint32_t i = 0; i < cfg->front_capacity - room; ++i)
      assert(g_backends[backend].insert(i % 2 ? a : b, 0) == BCF_OK);
    const uint32_t values[] = {5, 1, 1, 9};
    for (unsigned i = 0; i < 4; ++i)
      assert(g_backends[backend].insert(i < 2 ? a : b,
              (UINT64_C(1) << cfg->rem_bits) + values[i]) == BCF_OK);
    if (cfg->minibuckets == 53) {
      assert(g_backends[backend].insert(a, (26u << 8) | 127u) == BCF_OK);
      assert(g_backends[backend].insert(a, (26u << 8) | 128u) == BCF_OK);
    }
    bcf_filter_t *out = bcf_filter_merge_direct_ordered(
        fixture_fixed_core(backend, a), fixture_fixed_core(backend, b));
    assert(out && bcf_filter_validate(out));
    for (uint32_t i = 1; i <= room; ++i)
      assert(bcf_test_read_front_element(out, 0, cfg->front_capacity - i) == 1);
    if (cfg->minibuckets == 53) {
      assert(bcf_test_front_bucket_count(out, 1) == 1);
      assert(bcf_test_read_front_element(out, 1, 0) == 0);
    }
    void *handle = fixture_wrap_fixed(backend, out);
    assert(handle);
    assert_merge_is_exact(backend, a, b, handle);
    g_backends[backend].destroy(handle);
    g_backends[backend].destroy(a);
    g_backends[backend].destroy(b);
  }
}

/* Vary source recovery and destination pressure independently. All four
 * cases have identical total population. Parent 0 has aliased choices. */
static void test_merge_run_pressure(int backend) {
  const bcf_config_t *cfg = &g_backends[backend].cfg;
  const uint32_t k = cfg->front_capacity;
  for (unsigned source_tail = 0; source_tail <= 1; ++source_tail) {
    for (unsigned target_tail = 0; target_tail <= 1; ++target_tail) {
      void *a = create_at_level(backend, 8, 0), *b = create_at_level(backend, 8, 0);
      assert(a && b);
      for (uint32_t parent = 0; parent < 2; ++parent) {
        uint32_t in_a = source_tail ? (parent ? k - 3 : k + 1) : k - 1;
        uint32_t in_left = target_tail ? k + 1 : k - 1;
        for (uint32_t j = 0; j < 2 * k - 2; ++j) {
          uint32_t m = j < in_left ? 0 : cfg->minibuckets - 1;
          uint64_t key = ((uint64_t)(parent * cfg->minibuckets + m)
                          << cfg->rem_bits) | (j % 7);
          assert(g_backends[backend].insert(j < in_a ? a : b, key) == BCF_OK);
        }
      }
      assert(backyard_record_count(backend, a) == source_tail);
      assert(backyard_record_count(backend, b) == source_tail);
      bcf_filter_t *out = bcf_filter_merge_direct_ordered(
          fixture_fixed_core(backend, a), fixture_fixed_core(backend, b));
      assert(out && bcf_filter_validate(out));
      void *handle = fixture_wrap_fixed(backend, out);
      assert(handle && backyard_record_count(backend, handle) == 2 * target_tail);
      assert_merge_is_exact(backend, a, b, handle);
      g_backends[backend].destroy(handle);
      g_backends[backend].destroy(b);
      g_backends[backend].destroy(a);
    }
  }
}

/* Exercise every pair of child counts that fits in two nonfull source
 * fronts. Include the last payload slot, empty runs and both sides of
 * the odd middle run, with duplicate remainders in both inputs. */
static void test_merge_nonfull_fronts(int backend) {
  const bcf_config_t *cfg = &g_backends[backend].cfg;
  const uint32_t k = cfg->front_capacity, M = cfg->minibuckets;
  const uint32_t high = 1u << (cfg->rem_bits - 1);
  const uint32_t fronts = (k + 1) * (k + 1);
  void *a = create_at_level(backend, fronts, 0);
  void *b = create_at_level(backend, fronts, 0);
  assert(a && b);
  for (uint32_t l = 0; l <= k; ++l) {
    for (uint32_t r = 0; r <= k && l + r <= 2 * k - 2; ++r) {
      uint32_t parent = l * (k + 1) + r;
      for (uint32_t j = 0; j < l + r; ++j) {
        uint32_t side = j >= l;
        uint32_t ordinal = side ? M : M - 1;
        if (parent & 1u)
          ordinal = side * M + (j * 17u + parent) % M;
        uint32_t rem = (ordinal & 1u) * high + high - 1u - (j / 2u % 5u);
        uint64_t key = ((uint64_t)(parent * M + ordinal / 2u) << cfg->rem_bits) | rem;
        assert(g_backends[backend].insert((j & 1u) ? b : a, key) == BCF_OK);
      }
    }
  }
  bcf_filter_t *out = bcf_filter_merge_direct_ordered(
      fixture_fixed_core(backend, a), fixture_fixed_core(backend, b));
  assert(out && bcf_filter_validate(out));
  for (uint32_t l = 0; l <= k; ++l) {
    for (uint32_t r = 0; r <= k && l + r <= 2 * k - 2; ++r) {
      uint32_t child = 2 * (l * (k + 1) + r);
      assert(bcf_test_front_bucket_count(out, child) == l);
      assert(bcf_test_front_bucket_count(out, child + 1) == r);
    }
  }
  void *handle = fixture_wrap_fixed(backend, out);
  assert(handle && backyard_record_count(backend, handle) == 0);
  assert_merge_is_exact(backend, a, b, handle);
  g_backends[backend].destroy(handle);
  g_backends[backend].destroy(b);
  g_backends[backend].destroy(a);
}

/* All source fronts are full. Compute the union of physical addresses
 * independently for each 64-owner tile, including the last partial tile.
 * The two sources have identical duplicates but distinct storage. */
static void test_merge_source_tiles(int backend) {
  const bcf_config_t *cfg = &g_backends[backend].cfg;
  const uint32_t sizes[] = {1, 63, 64, 65, 127, 128, 129, 511, 513};
  for (size_t z = 0; z < sizeof(sizes) / sizeof(sizes[0]); ++z) {
    uint32_t n = sizes[z], scale = ((n + 7) / 8) / 8;
    void *a = create_at_level(backend, n, 0), *b = create_at_level(backend, n, 0);
    assert(a && b);
    size_t expected = 0;
    unsigned visits[128] = {0};
    for (uint32_t base = 0; base < n; base += 64) {
      bool seen[128] = {false};
      for (uint32_t f = base; f < n && f < base + 64; ++f) {
        uint32_t addresses[] = {f / 8, f / 64 + (f % 8) * (scale + 1)};
        for (unsigned j = 0; j < 2; ++j) {
          uint32_t bucket = addresses[j];
          assert(bucket < 128);
          if (!seen[bucket]) {
            seen[bucket] = true;
            ++expected;
            assert(++visits[bucket] <= 2);
          }
        }
        for (uint32_t j = 0; j < cfg->front_capacity + 1; ++j) {
          uint32_t m = j % 2 ? cfg->minibuckets - 1 : 0;
          uint64_t key = ((uint64_t)(f * cfg->minibuckets + m) << cfg->rem_bits) |
                         (f % 7);
          assert(g_backends[backend].insert(a, key) == BCF_OK);
          assert(g_backends[backend].insert(b, key) == BCF_OK);
        }
      }
    }
    for (unsigned self = 0; self <= 1; ++self) {
      void *right = self ? a : b;
      bcf_filter_t *out = bcf_filter_merge_direct_ordered(
          fixture_fixed_core(backend, a), fixture_fixed_core(backend, right));
      assert(out && bcf_filter_validate(out));
      assert(bcf_test_merge_source_scans() == expected * (self ? 1 : 2));
      void *handle = fixture_wrap_fixed(backend, out);
      assert(handle);
      assert_merge_is_exact(backend, a, right, handle);
      g_backends[backend].destroy(handle);
    }
    g_backends[backend].destroy(b);
    g_backends[backend].destroy(a);
  }
}

static void test_merge_block_table(void) {
  /* Enumerate all input lengths and all high-bit patterns. Route copies
   * independently by destination run, preserving order within each run. */
  unsigned cases = 0;
  for (unsigned key = 0; key < 2048; ++key) {
    unsigned src[12], n = 0, routes = key >> 8;
    for (unsigned run = 0; run < 4; ++run) {
      unsigned length = (key >> (2 * run)) & 3u;
      for (unsigned i = 0; i < length; ++i) {
        src[n] = 2 * (run % 2) + ((routes >> n) & 1);
        ++n;
      }
    }
    if (n > 3 || (routes >> n))
      continue;
    unsigned expected = 0, rank = 0;
    for (unsigned dest = 0; dest < 4; ++dest)
      for (unsigned i = 0; i < n; ++i)
        if (src[i] == dest) {
          expected |= (1u << (dest + rank)) | (i << (8 + 2 * rank));
          ++rank;
        }
    unsigned actual = bcf_test_merge_block_entry(key);
    if (actual == UINT32_MAX)
      return; /* No packed BMI2 path on this build. */
    assert(actual == expected);
    ++cases;
  }
  assert(cases == 209);
}

/* Each distinct split of one full front, with repeated minis and copies
 * across the word boundary. Compare the entire multiset in both orders. */
static void test_merge_delta_images(int backend) {
  const bcf_config_t *cfg = &g_backends[backend].cfg;
  const uint32_t k = cfg->front_capacity, M = cfg->minibuckets;
  void *a = create_at_level(backend, 2 * k, 0);
  void *b = create_at_level(backend, 2 * k, 0);
  assert(a && b);
  bcf_filter_t *left = fixture_fixed_core(backend, a);
  bcf_filter_t *right = fixture_fixed_core(backend, b);
  for (uint32_t f = 0; f < 2 * k; ++f) {
    for (uint32_t i = 0; i < k; ++i) {
      uint32_t m = f < k ? M - 1 : (i * 13 + f) % M;
      bcf_filter_t *dst = i < f % k ? left : right;
      assert(bcf_internal_insert_decoded(dst, f, m, i % 17) == BCF_OK);
    }
  }
  for (unsigned reverse = 0; reverse < 2; ++reverse) {
    void *out = create_at_level(backend, 2 * k, 0);
    assert(out);
    bcf_filter_t *target = fixture_fixed_core(backend, out);
    bcf_filter_t *delta = reverse ? left : right;
    assert(bcf_internal_generation_merge_delta(reverse ? right : left, delta,
                                               bcf_filter_count(delta), target) == BCF_OK);
    assert(bcf_filter_validate(target));
    assert_merge_is_exact(backend, a, b, out);
    g_backends[backend].destroy(out);
  }
  g_backends[backend].destroy(b);
  g_backends[backend].destroy(a);
}

/* The same owner-0 spill first requires a two-edge relocation and then
 * becomes impossible after saturating the last reachable bucket. */
static void test_merge_many_fixed(int backend) {
  const bcf_config_t *cfg = &g_backends[backend].cfg;
  bcf_err_t err;
  bcf_filter_t *src = bcf_internal_target_create(cfg, 65, 0, &err);
  bcf_filter_t *out = bcf_internal_target_create(cfg, 65, 4, &err);
  assert(src && out);
  const bcf_filter_t *inputs[16];
  ectx_t want = {0}, got = {0};
  /* Include an aliased source tail and repeated copies on both sides
   * of the destination cutoff. */
  for (unsigned i = 0; i < cfg->front_capacity + 2u; ++i) {
    unsigned u = (i % 16) * cfg->minibuckets;
    uint64_t key = ((uint64_t)u << (cfg->rem_bits - 4)) + i / 16;
    assert(bcf_internal_generation_replay(src, key) == BCF_OK);
    for (unsigned j = 0; j < 16; ++j)
      assert(enum_cb(key, &want));
  }
  for (unsigned i = 0; i < 16; ++i)
    inputs[i] = src;
  assert(bcf_internal_merge_many(inputs, 1, out) == BCF_ERR_INVALID_PARAM);
  assert(bcf_internal_merge_many(inputs, 17, out) == BCF_ERR_INVALID_PARAM);
  assert(bcf_internal_merge_many(inputs, 16, out) == BCF_OK);
  assert(bcf_filter_validate(out) && bcf_filter_validate(src));
  assert(bcf_filter_enumerate(out, enum_cb, &got) == BCF_OK);
  qsort(want.buf, want.n, sizeof(*want.buf), cmp_u64);
  qsort(got.buf, got.n, sizeof(*got.buf), cmp_u64);
  assert(got.n == want.n && !memcmp(got.buf, want.buf, got.n * sizeof(*got.buf)));
  assert(bcf_internal_merge_many(inputs, 2, out) == BCF_ERR_INVALID_PARAM);
  free(want.buf);
  free(got.buf);
  bcf_internal_generation_destroy(out);
  bcf_internal_generation_destroy(src);
}

static void test_merge_delta_cut(int backend) {
  const bcf_config_t *cfg = &g_backends[backend].cfg;
  const unsigned k = cfg->front_capacity, cap = cfg->back_capacity;
  void *a = create_at_level(backend, 12, 0);
  void *b = create_at_level(backend, 12, 0);
  assert(a && b);
  bcf_filter_t *base = fixture_fixed_core(backend, a);
  bcf_filter_t *delta = fixture_fixed_core(backend, b);
  /* 1 connects 0 and 1, 10 connects 1 and 2. Owners 0 and 9 alias.
   * The only movable record in bucket 0 must move to bucket 1. */
  const unsigned owners[] = {1, 10, 0, 9};
  const unsigned extra[] = {2, 3, cap - 1, cap - 2};
  for (unsigned j = 0; j < 4; ++j)
    for (unsigned i = 0; i < k + extra[j]; ++i)
      assert(bcf_internal_insert_decoded(base, owners[j], 0, i % 7) == BCF_OK);
  assert(bcf_test_back_bucket_count(base, 0) == cap);
  assert(bcf_test_back_bucket_count(base, 1) == cap);
  assert(bcf_internal_insert_decoded(delta, 0, 0, 0) == BCF_OK);
  for (unsigned pass = 0; pass < 2; ++pass) {
    if (pass) {
      for (unsigned i = 2; i < cap; ++i)
        assert(bcf_internal_insert_decoded(base, 10, 1, 1) == BCF_OK);
      assert(bcf_test_back_bucket_count(base, 2) == cap);
    }
    void *out = create_at_level(backend, 12, 0);
    assert(out);
    bcf_filter_t *target = fixture_fixed_core(backend, out);
    bcf_err_t status = bcf_internal_generation_merge_delta(base, delta, 1, target);
    if (!pass) {
      assert(status == BCF_OK && bcf_filter_validate(target));
      assert_merge_is_exact(backend, a, b, out);
    } else {
      assert(status == BCF_ERR_FULL);
    }
    assert(bcf_filter_validate(base) && bcf_filter_validate(delta));
    g_backends[backend].destroy(out);
  }
  g_backends[backend].destroy(b);
  g_backends[backend].destroy(a);
}

static void test_merge_delta(int backend) {
  const bcf_config_t *cfg = &g_backends[backend].cfg;
  for (unsigned level = 0; level <= 2; level += 2) {
    void *base = create_at_level(backend, 16, level);
    void *delta = create_at_level(backend, 16, level);
    assert(base && delta);
    bcf_filter_t *a = fixture_fixed_core(backend, base);
    bcf_filter_t *b = fixture_fixed_core(backend, delta);
    /* Owner 1 spills to both buckets. Fill bucket zero with forced copies
     * from owner 0. Its next spill requires moving an old owner-1 copy. */
    for (unsigned i = 0; i < cfg->front_capacity + 2u; ++i)
      assert(bcf_internal_insert_decoded(a, 1, 0, 0) == BCF_OK);
    assert(bcf_test_back_bucket_count(a, 0) == 1);
    for (unsigned i = 0; i < cfg->front_capacity + cfg->back_capacity - 1u; ++i)
      assert(bcf_internal_insert_decoded(a, 0, 0, 0) == BCF_OK);
    assert(bcf_test_back_bucket_count(a, 0) == cfg->back_capacity);
    /* Exercise bulk addition with and without incoming overflow before
     * forcing a relocation on the second pass. */
    for (unsigned i = 0; i <= cfg->front_capacity; ++i)
      assert(bcf_internal_insert_decoded(b, 9, 0, 3) == BCF_OK);
    for (unsigned pass = 0; pass < 2; ++pass) {
      assert(bcf_internal_insert_decoded(b, 5, cfg->minibuckets - 1, 1) == BCF_OK);
      for (unsigned i = 0; i < 10; ++i)
        assert(bcf_internal_insert_decoded(b, 6, i, 2) == BCF_OK);
      if (pass)
        assert(bcf_internal_insert_decoded(b, 0, 0, 0) == BCF_OK);
      void *out = create_at_level(backend, 16, level);
      assert(out);
      bcf_filter_t *target = fixture_fixed_core(backend, out);
      assert(bcf_internal_generation_merge_delta(a, b, bcf_filter_count(b), target) == BCF_OK);
      assert(bcf_filter_validate(target));
      assert_merge_is_exact(backend, base, delta, out);
      assert(bcf_test_back_bucket_count(a, 0) == cfg->back_capacity);
      g_backends[backend].destroy(out);
    }
    g_backends[backend].destroy(delta);
    g_backends[backend].destroy(base);
  }
}

/* Dense ordered reconstruction must cover complete owner groups, including an
 * empty source backyard. Spread minis across both next-level destinations;
 * clustering all records at mini zero would test infeasible placement instead.
 * Counts alone are insufficient: compare the complete duplicate multiset. */
static void test_fixed_dense_ordered_merge(void) {
  test_merge_block_table();
  /* Two triangles sharing an edge. Vary all five demands and one
   * forced reservation to exercise both certification and exact flow. */
  for (unsigned code = 0; code < 729; ++code) {
    unsigned rest = code;
    size_t demand[6];
    for (unsigned j = 0; j < 6; ++j) {
      demand[j] = rest % 3 + (j < 5);
      rest /= 3;
    }
    const uint32_t a[] = {0, 2, 0, 3, 1, 1};
    const uint32_t b[] = {1, 1, 2, 0, 3, 1};
    assert_assignment_case(6, 4, 3, demand, a, b, false);
  }
  /* Reversed edges plus alias reservations vary each residual capacity
   * independently. Compare closure and actual assignment with brute force. */
  for (unsigned code = 0; code < 729; ++code) {
    unsigned rest = code;
    size_t demand[6];
    for (unsigned j = 0; j < 6; ++j) {
      demand[j] = rest % 3 + (j < 3);
      rest /= 3;
    }
    const uint32_t first[] = {0, 2, 0, 0, 1, 2};
    const uint32_t second[] = {1, 1, 2, 0, 1, 2};
    assert_assignment_case(6, 3, 3, demand, first, second, false);
  }
  static const uint32_t fronts[] = {7u, 9u, 128u};
  for (int backend = 0; backend < 3; ++backend) {
    test_merge_run_triangle(backend);
    test_merge_run_boundaries(backend);
    test_merge_run_pressure(backend);
    test_merge_nonfull_fronts(backend);
    test_merge_source_tiles(backend);
    test_merge_delta(backend);
    test_merge_delta_images(backend);
    test_merge_delta_cut(backend);
    test_merge_many_fixed(backend);
    for (size_t geometry = 0u; geometry < 3u; ++geometry) {
      for (uint32_t level = 0u; level <= 3u; level += 3u) {
        for (uint32_t overflow = 0u; overflow <= 1u; ++overflow) {
          void *source = create_at_level(backend, fronts[geometry], level);
          bcf_filter_t *core = fixture_fixed_core(backend, source);
          const uint32_t per_owner = core->cfg.front_capacity + overflow;
          for (uint32_t f = 0u; f < core->num_front_buckets; ++f) {
            for (uint32_t i = 0u; i < per_owner; ++i) {
              const uint32_t m = i * core->cfg.minibuckets / per_owner;
              const uint32_t r = (i & 1u) << (core->cfg.rem_bits - 1u);
              const uint64_t key =
                  (((uint64_t)f * core->cfg.minibuckets + m) <<
                   core->cfg.rem_bits) | r;
              assert(g_backends[backend].insert(source, key) == BCF_OK);
            }
          }
          assert(g_backends[backend].validate(source));
          assert(backyard_record_count(backend, source) ==
                 (size_t)overflow * core->num_front_buckets);
          raw_snapshot_t before = take_raw_snapshot(backend, source);
          bcf_err_t error = BCF_ERR_INTEGRITY;
          bcf_filter_t *merged = bcf_filter_merge_ex(
              core, core, BCF_MERGE_DIRECT_ORDERED, &error);
          assert(merged != NULL && error == BCF_OK);
          assert(bcf_filter_validate(merged));
          void *handle = fixture_wrap_fixed(backend, merged);
          assert(handle != NULL);
          /* Wrapping adopts the storage and frees the original core header. */
          merged = fixture_fixed_core(backend, handle);
          assert_merge_is_exact(backend, source, source, handle);
          assert_raw_snapshot_unchanged(backend, source, &before);
#ifdef DRAUGR_BCF_FAULT_ALLOC
          if (geometry == 2u && level == 0u && overflow != 0u) {
            fault_alloc_begin(SIZE_MAX);
            bcf_filter_t *probe = bcf_filter_merge_ex(
                core, core, BCF_MERGE_DIRECT_ORDERED, &error);
            const size_t allocations = fault_alloc_pause();
            assert(probe != NULL && error == BCF_OK);
            bcf_internal_configured_destroy(probe);
            fault_assert_no_leaks();
            fault_alloc_end();
            for (size_t fail = 1u; fail <= allocations; ++fail) {
              raw_snapshot_t original = take_raw_snapshot(backend, source);
              fault_alloc_begin(fail);
              error = BCF_OK;
              probe = bcf_filter_merge_ex(
                  core, core, BCF_MERGE_DIRECT_ORDERED, &error);
              const size_t calls = fault_alloc_pause();
              assert(g_fault_alloc_triggered && calls >= fail);
              assert(probe == NULL && error == BCF_ERR_ALLOC);
              fault_assert_no_leaks();
              fault_alloc_end();
              assert_raw_snapshot_unchanged(backend, source, &original);
            }
            /* A failure never consumes source records or poisons a retry. */
            probe = bcf_filter_merge_ex(
                core, core, BCF_MERGE_DIRECT_ORDERED, &error);
            assert(probe != NULL && error == BCF_OK);
            assert(fixed_cores_have_equal_contents(probe, merged));
            bcf_internal_configured_destroy(probe);
          }
#endif
          g_backends[backend].destroy(handle);
          g_backends[backend].destroy(source);
        }
      }
    }
  }
}

static void test_parameterized_fixed_merge_modes(void) {
  test_fixed_dense_ordered_merge();
  static const uint32_t fronts[] = {1u, 7u, 9u};
  static const bcf_merge_mode_t modes[] = {
      BCF_MERGE_REINSERT, BCF_MERGE_DIRECT_ORDERED, BCF_MERGE_DIRECT_SHUFFLED};
  for (int backend = 0; backend < 3; ++backend) {
    for (size_t geometry = 0u; geometry < sizeof(fronts) / sizeof(fronts[0]);
         ++geometry) {
      for (uint32_t level = 0u; level <= 2u; ++level) {
        void *left = create_at_level(backend, fronts[geometry], level);
        void *right = create_at_level(backend, fronts[geometry], level);
        assert(left != NULL && right != NULL);
        bcf_filter_t *left_core = fixture_fixed_core(backend, left);
        bcf_filter_t *right_core = fixture_fixed_core(backend, right);
        bcf_filter_t *empty = bcf_internal_target_create(
            &g_backends[backend].cfg, fronts[geometry], level + 1u, NULL);
        assert(empty != NULL &&
               bcf_internal_generation_merge_direct_fronts(
                   left_core, right_core, empty) == BCF_OK &&
               bcf_filter_count(empty) == 0u && bcf_filter_validate(empty));
        bcf_internal_generation_destroy(empty);
        uint64_t items = (uint64_t)fronts[geometry] *
                         (g_backends[backend].cfg.front_capacity / 2u + 4u);
        for (uint64_t i = 0u; i < items; ++i) {
          assert(g_backends[backend].insert(
                     left, statistical_key(i, UINT64_C(0x510e527fade682d1))) ==
                 BCF_OK);
          assert(g_backends[backend].insert(
                     right,
                     statistical_key(i + 5u, UINT64_C(0x9b05688c2b3e6c1f))) ==
                 BCF_OK);
        }
        for (size_t mode = 0u; mode < sizeof(modes) / sizeof(modes[0]);
             ++mode) {
          raw_snapshot_t left_before = take_raw_snapshot(backend, left);
          raw_snapshot_t right_before = take_raw_snapshot(backend, right);
          bcf_filter_t *merged =
              bcf_filter_merge_ex(left_core, right_core, modes[mode], NULL);
          assert(merged != NULL && bcf_filter_validate(merged));
          assert(bcf_filter_count(merged) ==
                 bcf_filter_count(left_core) + bcf_filter_count(right_core));
          void *merged_handle = fixture_wrap_fixed(backend, merged);
          assert(merged_handle != NULL);
          assert_merge_is_exact(backend, left, right, merged_handle);
          assert_raw_snapshot_unchanged(backend, left, &left_before);
          assert_raw_snapshot_unchanged(backend, right, &right_before);
          g_backends[backend].destroy(merged_handle);
        }
        raw_snapshot_t left_before = take_raw_snapshot(backend, left);
        raw_snapshot_t right_before = take_raw_snapshot(backend, right);
        bcf_filter_t *front_only = bcf_internal_target_create(
            &g_backends[backend].cfg, fronts[geometry], level + 1u, NULL);
        assert(front_only != NULL &&
               bcf_internal_generation_merge_direct_fronts(
                   left_core, right_core, front_only) == BCF_OK &&
               bcf_filter_validate(front_only) &&
               bcf_filter_count(front_only) ==
                   bcf_filter_count(left_core) + bcf_filter_count(right_core));
        void *front_only_handle = fixture_wrap_fixed(backend, front_only);
        assert(front_only_handle != NULL);
        assert_merge_is_exact(backend, left, right, front_only_handle);
        assert_raw_snapshot_unchanged(backend, left, &left_before);
        assert_raw_snapshot_unchanged(backend, right, &right_before);
        g_backends[backend].destroy(front_only_handle);

        left_before = take_raw_snapshot(backend, left);
        bcf_filter_t *self = bcf_internal_target_create(
            &g_backends[backend].cfg, fronts[geometry], level + 1u, NULL);
        assert(self != NULL &&
               bcf_internal_generation_merge_direct_fronts(
                   left_core, left_core, self) == BCF_OK &&
               bcf_filter_validate(self) &&
               bcf_filter_count(self) == 2u * bcf_filter_count(left_core));
        void *self_handle = fixture_wrap_fixed(backend, self);
        assert(self_handle != NULL);
        assert_merge_is_exact(backend, left, left, self_handle);
        assert_raw_snapshot_unchanged(backend, left, &left_before);
        g_backends[backend].destroy(self_handle);
        g_backends[backend].destroy(left);
        g_backends[backend].destroy(right);
      }
    }
  }
}

static void test_managed_direct_front_replay_fallback(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(64u, 1u);
  bcf_err_t error;
  struct bcf53_t *left = bcf53_create(&options, &error);
  struct bcf53_t *right = bcf53_create(&options, &error);
  assert(left != NULL && right != NULL);
  bcf_filter_t *left_core = bcf53_internal_core(left);
  bcf_filter_t *right_core = bcf53_internal_core(right);
  const size_t wanted = bcf53_slot_capacity(left) * 85u / 100u;
  size_t left_count = 0u, right_count = 0u;
  for (uint64_t i = 0u; left_count < wanted; ++i) {
    bcf_err_t status = bcf53_internal_insert_static(
        left_core, statistical_key(i, UINT64_C(0x510e527fade682d1)));
    assert(status == BCF_OK || status == BCF_ERR_FULL);
    left_count += status == BCF_OK;
  }
  for (uint64_t i = 0u; right_count < wanted; ++i) {
    bcf_err_t status = bcf53_internal_insert_static(
        right_core, statistical_key(i, UINT64_C(0x9b05688c2b3e6c1f)));
    assert(status == BCF_OK || status == BCF_ERR_FULL);
    right_count += status == BCF_OK;
  }
  raw_snapshot_t left_before = take_raw_snapshot(0, left);
  raw_snapshot_t right_before = take_raw_snapshot(0, right);
  assert(bcf_test_exchange_direct_front_merge_error(BCF_ERR_FULL) == BCF_OK);
  struct bcf53_t *merged = bcf53_merge(left, right, &options, &error);
  assert(merged != NULL && error == BCF_OK);
  assert(bcf_test_exchange_direct_front_merge_error(BCF_OK) == BCF_OK);
  assert(bcf53_count(merged) == left_count + right_count &&
         bcf53_validate(merged));
  assert_raw_snapshot_unchanged(0, left, &left_before);
  assert_raw_snapshot_unchanged(0, right, &right_before);
  bcf53_destroy(merged);
  bcf53_destroy(right);
  bcf53_destroy(left);
}

static void *create_at_level(int backend, uint32_t base_fronts, uint32_t level);

static void current_bucket_capacities(int backend, uint32_t level,
                                      uint32_t *front, uint32_t *back) {
  if (!g_backends[backend].dynamic_x) {
    *front = g_backends[backend].cfg.front_capacity;
    *back = g_backends[backend].cfg.back_capacity;
    return;
  }
  uint32_t usable = backend == 5 ? 511u : 512u;
  uint32_t length_bits = oracle_x_length_bits(level);
  *front =
      (usable - g_backends[backend].cfg.minibuckets) /
      (1u + length_bits + g_backends[backend].cfg.rem_bits);
  *back = (usable - g_backends[backend].cfg.minibuckets) /
          (1u + length_bits + g_backends[backend].cfg.rem_bits + 4u);
}

static uint32_t decoded_front_at_level(int backend, uint32_t base_fronts,
                                       uint32_t level, uint64_t key) {
  const bcf_config_t *cfg = &g_backends[backend].cfg;
  uint64_t remainder = key & ((UINT64_C(1) << cfg->rem_bits) - 1u);
  uint64_t quotient = key >> cfg->rem_bits;
  uint64_t base_m = quotient % cfg->minibuckets;
  uint64_t base_f = (quotient / cfg->minibuckets) % base_fronts;
  uint64_t borrowed = level == 0u ? 0u : remainder >> (cfg->rem_bits - level);
  uint64_t transformed =
      ((base_f * cfg->minibuckets + base_m) << level) | borrowed;
  return (uint32_t)(transformed / cfg->minibuckets);
}

static void populate_source_with_backyard(int backend, void *filter,
                                          uint32_t base_fronts, uint32_t level,
                                          uint64_t salt, size_t count) {
  size_t inserted = 0u;
  for (uint64_t ordinal = 0u; inserted < count; ++ordinal) {
    uint64_t key = statistical_key(ordinal, salt);
    if (decoded_front_at_level(backend, base_fronts, level, key) != 0u ||
        decoded_front_at_level(backend, base_fronts, level + 1u, key) !=
            (uint32_t)(inserted & 1u))
      continue;
    assert(g_backends[backend].insert(filter, key) == BCF_OK);
    inserted++;
  }
}

static void test_adversarial_shared_backyard_merges(void) {
  static const uint32_t fronts[] = {1u, 7u, 9u};
  static const bcf_merge_mode_t modes[] = {
      BCF_MERGE_REINSERT, BCF_MERGE_DIRECT_ORDERED, BCF_MERGE_DIRECT_SHUFFLED};
  for (int backend = 0; backend < NUM_BACKENDS; ++backend) {
    for (size_t geometry = 0u; geometry < sizeof(fronts) / sizeof(fronts[0]);
         ++geometry) {
      uint32_t levels[] = {0u, 1u, 2u, 3u,
                           g_backends[backend].maximum_expansion - 1u};
      for (size_t level_index = 0u;
           level_index < sizeof(levels) / sizeof(*levels); ++level_index) {
        uint32_t level = levels[level_index];
        bool duplicate_level = false;
        for (size_t earlier = 0u; earlier < level_index; ++earlier)
          duplicate_level |= levels[earlier] == level;
        if (duplicate_level || level >= g_backends[backend].maximum_expansion ||
            (level > 3u && geometry != 0u))
          continue;
        uint32_t front_capacity, back_capacity;
        current_bucket_capacities(backend, level, &front_capacity,
                                  &back_capacity);
        size_t left_count = front_capacity + 4u;
        size_t right_count = front_capacity + 4u;
        assert(left_count <= front_capacity + back_capacity);
        void *left = create_at_level(backend, fronts[geometry], level);
        void *right = create_at_level(backend, fronts[geometry], level);
        populate_source_with_backyard(backend, left, fronts[geometry], level,
                                      UINT64_C(0x510e527fade682d1) ^
                                          ((uint64_t)backend << 32u),
                                      left_count);
        populate_source_with_backyard(backend, right, fronts[geometry], level,
                                      UINT64_C(0x9b05688c2b3e6c1f) ^
                                          ((uint64_t)backend << 32u),
                                      right_count);
        assert(g_backends[backend].count(left) > front_capacity);
        assert(g_backends[backend].count(right) > front_capacity);

        size_t mode_count = backend < 3 ? sizeof(modes) / sizeof(modes[0]) : 1u;
        for (size_t mode = 0u; mode < mode_count; ++mode) {
          raw_snapshot_t left_before = take_raw_snapshot(backend, left);
          raw_snapshot_t right_before = take_raw_snapshot(backend, right);
          void *ab = backend < 3
                         ? fixture_wrap_fixed(backend, bcf_filter_merge_ex(
                               fixture_fixed_core(backend, left),
                               fixture_fixed_core(backend, right), modes[mode], NULL))
                         : g_backends[backend].merge(left, right, NULL);
          void *ba = backend < 3
                         ? fixture_wrap_fixed(backend, bcf_filter_merge_ex(
                               fixture_fixed_core(backend, right),
                               fixture_fixed_core(backend, left), modes[mode], NULL))
                         : g_backends[backend].merge(right, left, NULL);
          assert(ab != NULL && ba != NULL);
          assert_merge_is_exact(backend, left, right, ab);
          assert_merge_is_exact(backend, right, left, ba);
          assert(filters_have_equal_contents(backend, ab, ba));
          assert_raw_snapshot_unchanged(backend, left, &left_before);
          assert_raw_snapshot_unchanged(backend, right, &right_before);
          g_backends[backend].destroy(ab);
          g_backends[backend].destroy(ba);
        }
        if (backend < 3) {
          raw_snapshot_t left_before = take_raw_snapshot(backend, left);
          raw_snapshot_t right_before = take_raw_snapshot(backend, right);
          bcf_filter_t *direct = bcf_internal_target_create(
              &g_backends[backend].cfg, fronts[geometry], level + 1u, NULL);
          assert(direct != NULL &&
                 bcf_internal_generation_merge_direct_fronts(
                     fixture_fixed_core(backend, left),
                     fixture_fixed_core(backend, right), direct) == BCF_OK &&
                 bcf_filter_validate(direct));
          void *direct_handle = fixture_wrap_fixed(backend, direct);
          assert(direct_handle != NULL);
          assert_merge_is_exact(backend, left, right, direct_handle);
          assert_raw_snapshot_unchanged(backend, left, &left_before);
          assert_raw_snapshot_unchanged(backend, right, &right_before);
          g_backends[backend].destroy(direct_handle);
        }
        g_backends[backend].destroy(left);
        g_backends[backend].destroy(right);
      }
    }
  }
}

static uint64_t statistical_key(uint64_t ordinal, uint64_t salt) {
  uint64_t z = ordinal + salt + UINT64_C(0x9e3779b97f4a7c15);
  z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
  z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
  return z ^ (z >> 31);
}

/* A deliberately independent counter mixer for alternating statistical
 * streams.  Keeping both constructions in the same run detects accidental
 * dependence on one generator's bit correlations without doubling runtime. */
static uint64_t statistical_key_alternate(uint64_t ordinal, uint64_t salt) {
  uint64_t z = ordinal ^ salt ^ UINT64_C(0xd6e8feb86659fd93);
  z ^= z >> 32u;
  z *= UINT64_C(0xd6e8feb86659fd93);
  z ^= z >> 32u;
  z *= UINT64_C(0xa5a3564e27f8862f);
  return z ^ (z >> 29u);
}

static uint64_t statistical_stream_key(size_t stream, uint64_t ordinal,
                                       uint64_t salt) {
  return (stream & 1u) == 0u ? statistical_key(ordinal, salt)
                             : statistical_key_alternate(ordinal, salt);
}

/* Domain separation must avalanche every scenario coordinate before the
 * ordinal is introduced.  In particular, seed N must not merely move seed
 * zero's SplitMix input window by N positions. */
static uint64_t scenario_salt(uint64_t domain, uint32_t backend, uint32_t level,
                              uint32_t seed) {
  uint64_t z =
      domain ^ ((uint64_t)backend << 48u) ^ ((uint64_t)level << 32u) ^ seed;
  z = statistical_key(z, UINT64_C(0x6a09e667f3bcc909));
  return statistical_key(z ^ ((uint64_t)seed << 17u),
                         UINT64_C(0xbb67ae8584caa73b));
}

static void test_scenario_stream_separation(void) {
  static const uint64_t domains[] = {
      UINT64_C(0x434855524e),     /* CHURN */
      UINT64_C(0x5354415446494c), /* STATFIL */
      UINT64_C(0x53544154504f50), /* STATPOP */
      UINT64_C(0x53544154515259), /* STATQRY */
      UINT64_C(0x44454e5345504f50),
      UINT64_C(0x44454e5345515259),
  };
  bcf_ref_model_t observed;
  bcrm_init(&observed, 32768u);
  for (size_t domain = 0u; domain < sizeof(domains) / sizeof(domains[0]);
       ++domain)
    for (uint32_t backend = 0u; backend < NUM_BACKENDS; ++backend)
      for (uint32_t level = 0u; level <= 3u; ++level)
        for (uint32_t seed = 0u; seed < 4u; ++seed) {
          uint64_t salt =
              scenario_salt(domains[domain], backend, level, seed);
        for (uint64_t ordinal = 0u; ordinal < 32u; ++ordinal) {
          uint64_t key = statistical_key(ordinal, salt);
          assert(!bcrm_contains(&observed, key));
          bcrm_insert(&observed, key);
        }
        if (seed != 0u) {
          uint64_t previous =
              scenario_salt(UINT64_C(0x434855524e), backend, level, seed - 1u);
          for (uint64_t ordinal = 0u; ordinal < 31u; ++ordinal)
            assert(statistical_key(ordinal, salt) !=
                   statistical_key(ordinal + 1u, previous));
        }
      }
  bcrm_destroy(&observed);
}

static void *create_at_level(int backend, uint32_t base_fronts,
                             uint32_t level) {
  void *filter = g_backends[backend].create(base_fronts);
  assert(filter != NULL);
  for (uint32_t depth = 0u; depth < level; ++depth) {
    bcf_err_t error = BCF_ERR_INTEGRITY;
    void *next = g_backends[backend].expand(filter, &error);
    assert(next != NULL && error == BCF_OK);
    g_backends[backend].destroy(filter);
    filter = next;
  }
  return filter;
}

static size_t backyard_record_count(int backend, void *filter) {
  if (backend < 3) {
    const bcf_filter_t *fixed = filter;
    size_t count = 0u;
    for (uint32_t bucket = 0u; bucket < fixed->num_back_buckets; ++bucket)
      count += bcf_test_back_bucket_count(fixed, bucket);
    return count;
  }

  bcf_x_table_t *table = public_x_table(backend, filter);
  bcf_x_test_layout_t layout;
  size_t total = 0u;
  assert(table != NULL && bcf_x_test_layout(table, &layout));
  for (uint32_t bucket = 0u; bucket < layout.back_count; ++bucket) {
    uint8_t bytes[64];
    uint32_t lengths, count;
    assert(bcf_x_test_copy_bucket(table, true, bucket, bytes));
    assert(oracle_x_metadata_extent(&layout, bytes, &lengths, &count));
    total += count;
  }
  return total;
}

static void assert_read_only_frame_unchanged(int backend, void *filter,
                                             raw_snapshot_t *before,
                                             uint32_t fronts, uint32_t level,
                                             const char *state,
                                             const char *operation) {
  raw_snapshot_t after = take_raw_snapshot(backend, filter);
  bool unchanged = after.size == before->size &&
                   after.count == before->count &&
                   after.slot_capacity == before->slot_capacity &&
                   after.logical_bytes == before->logical_bytes &&
                   after.allocated_bytes == before->allocated_bytes &&
                   memcmp(after.bytes, before->bytes, before->size) == 0;
  if (!unchanged)
    fprintf(stderr,
            "read-only frame mismatch: variant=%s fronts=%u level=%u "
            "state=%s operation=%s\n",
            g_backends[backend].name, fronts, level, state, operation);
  assert(unchanged);
  free(after.bytes);
  free(before->bytes);
  *before = (raw_snapshot_t){0};
}

static void exercise_read_only_frames(int backend, void *filter,
                                      uint32_t fronts, uint32_t level,
                                      const char *state, uint64_t present,
                                      bool has_present) {
  uint64_t absent = scenario_salt(UINT64_C(0x524541444652414d),
                                  (uint32_t)backend, level, fronts);
  bool found_absent = false;
  for (uint32_t attempt = 0u; attempt < 4096u; ++attempt) {
    absent += UINT64_C(0x9e3779b97f4a7c15);
    if (!g_backends[backend].lookup(filter, absent)) {
      found_absent = true;
      break;
    }
  }
  assert(found_absent);

#define CHECK_READ_ONLY_FRAME(operation_, statement_)                         \
  do {                                                                         \
    raw_snapshot_t before_ = take_raw_snapshot(backend, filter);               \
    statement_;                                                                \
    assert_read_only_frame_unchanged(backend, filter, &before_, fronts, level, \
                                     state, (operation_));                     \
  } while (0)

  CHECK_READ_ONLY_FRAME("lookup-absent",
                        assert(!g_backends[backend].lookup(filter, absent)));
  if (has_present)
    CHECK_READ_ONLY_FRAME("lookup-present",
                          assert(g_backends[backend].lookup(filter, present)));

  uint64_t queries[64];
  uint64_t expected_mask = 0u;
  for (uint32_t i = 0u; i < 64u; ++i) {
    queries[i] = has_present && (i % 3u != 1u) ? present : absent;
    if (g_backends[backend].lookup(filter, queries[i]))
      expected_mask |= UINT64_C(1) << i;
  }
  CHECK_READ_ONLY_FRAME(
      "batch-query-64",
      assert(g_backends[backend].batch_query(filter, queries, 64u) ==
             expected_mask));

  size_t expected_count = g_backends[backend].count(filter);
  size_t expected_capacity = g_backends[backend].slot_capacity(filter);
  double expected_load = g_backends[backend].load_factor(filter);
  size_t expected_logical = g_backends[backend].logical_bytes(filter);
  size_t expected_allocated = g_backends[backend].allocated_bytes(filter);
  CHECK_READ_ONLY_FRAME("count",
                        assert(g_backends[backend].count(filter) ==
                               expected_count));
  CHECK_READ_ONLY_FRAME("slot-capacity",
                        assert(g_backends[backend].slot_capacity(filter) ==
                               expected_capacity));
  CHECK_READ_ONLY_FRAME("load-factor",
                        assert(g_backends[backend].load_factor(filter) ==
                               expected_load));
  CHECK_READ_ONLY_FRAME("logical-bytes",
                        assert(g_backends[backend].logical_bytes(filter) ==
                               expected_logical));
  CHECK_READ_ONLY_FRAME("allocated-bytes",
                        assert(g_backends[backend].allocated_bytes(filter) ==
                               expected_allocated));
  CHECK_READ_ONLY_FRAME("validate",
                        assert(g_backends[backend].validate(filter)));

  stopping_enumeration_t complete = {.stop_after = SIZE_MAX};
  CHECK_READ_ONLY_FRAME(
      "enumerate-complete",
      assert(g_backends[backend].enumerate(filter, stop_enumeration,
                                           &complete) == BCF_OK));
  assert(complete.calls == expected_count);
  if (expected_count != 0u) {
    stopping_enumeration_t stopped = {
        .stop_after = expected_count < 5u ? expected_count : 5u};
    CHECK_READ_ONLY_FRAME(
        "enumerate-stopped",
        assert(g_backends[backend].enumerate(filter, stop_enumeration,
                                             &stopped) == BCF_ERR_STOPPED));
    assert(stopped.calls == stopped.stop_after);
  }
  assert(backend_deep_valid(&g_backends[backend], filter));
#undef CHECK_READ_ONLY_FRAME
}

static void test_read_only_api_frames(void) {
  static const uint32_t fronts[] = {1u, 8u, 9u, 64u, 65u};
  for (int backend = 0; backend < NUM_BACKENDS; ++backend) {
    for (size_t fi = 0u; fi < sizeof(fronts) / sizeof(fronts[0]); ++fi) {
      uint32_t levels[] = {
          0u, g_backends[backend].maximum_expansion < 3u
                  ? g_backends[backend].maximum_expansion
                  : 3u};
      for (size_t li = 0u; li < sizeof(levels) / sizeof(levels[0]); ++li) {
        if (li != 0u && levels[li] == levels[0])
          continue;
        void *filter = create_at_level(backend, fronts[fi], levels[li]);
        uint64_t key = scenario_salt(UINT64_C(0x4652414d4546524f),
                                     (uint32_t)backend, levels[li], fronts[fi]);
        exercise_read_only_frames(backend, filter, fronts[fi], levels[li],
                                  "empty", key, false);
        assert(g_backends[backend].insert(filter, key) == BCF_OK);
        exercise_read_only_frames(backend, filter, fronts[fi], levels[li],
                                  "front-resident", key, true);
        g_backends[backend].destroy(filter);
      }
    }

    uint32_t pressure_levels[] = {
        0u, g_backends[backend].maximum_expansion < 3u
                ? g_backends[backend].maximum_expansion
                : 3u,
        g_backends[backend].maximum_expansion};
    for (size_t li = 0u;
         li < sizeof(pressure_levels) / sizeof(pressure_levels[0]); ++li) {
      bool duplicate = false;
      for (size_t previous = 0u; previous < li; ++previous)
        duplicate |= pressure_levels[previous] == pressure_levels[li];
      if (duplicate)
        continue;
      uint32_t level = pressure_levels[li];
      void *filter = create_at_level(backend, 1u, level);
      uint64_t key = scenario_salt(UINT64_C(0x4652414d45505253),
                                   (uint32_t)backend, level, 1u);
      bool framed_spill = false, rejected = false;
      for (uint32_t attempt = 0u; attempt < 1024u; ++attempt) {
        bcf_err_t status = g_backends[backend].insert(filter, key);
        if (status == BCF_ERR_FULL) {
          rejected = true;
          break;
        }
        assert(status == BCF_OK);
        if (!framed_spill && backyard_record_count(backend, filter) != 0u) {
          exercise_read_only_frames(backend, filter, 1u, level, "spilled", key,
                                    true);
          framed_spill = true;
        }
      }
      assert(framed_spill && rejected);
      exercise_read_only_frames(backend, filter, 1u, level,
                                "insertion-rejected", key, true);
      g_backends[backend].destroy(filter);
    }
  }
}

static void test_exact_self_merge(void) {
  for (int backend = 0; backend < NUM_BACKENDS; ++backend) {
    uint32_t maximum = g_backends[backend].maximum_expansion;
    uint32_t successful_levels[] = {
        0u, maximum - 1u < 3u ? maximum - 1u : 3u, maximum - 1u};
    for (size_t li = 0u;
         li < sizeof(successful_levels) / sizeof(successful_levels[0]); ++li) {
      bool duplicate = false;
      for (size_t previous = 0u; previous < li; ++previous)
        duplicate |= successful_levels[previous] == successful_levels[li];
      if (duplicate)
        continue;
      uint32_t level = successful_levels[li];
      void *source = create_at_level(backend, 1u, level);
      uint32_t remaining_bits = g_backends[backend].cfg.rem_bits - level;
      assert(remaining_bits > 1u);
      uint32_t split_minibucket =
          (g_backends[backend].cfg.minibuckets - 1u) / 2u;
      uint64_t key = (uint64_t)split_minibucket << remaining_bits;
      uint64_t split_key =
          (uint64_t)(split_minibucket + 1u) << remaining_bits;
      for (uint32_t attempt = 0u; attempt < 1024u; ++attempt) {
        uint64_t selected = (attempt & 1u) == 0u ? key : split_key;
        assert(g_backends[backend].insert(source, selected) == BCF_OK);
        if (backyard_record_count(backend, source) != 0u)
          break;
      }
      assert(backyard_record_count(backend, source) != 0u);
      raw_snapshot_t before = take_raw_snapshot(backend, source);
      bcf_err_t merge_error = BCF_ERR_INTEGRITY;
      void *merged = g_backends[backend].merge(source, source, &merge_error);
      if (merged == NULL)
        fprintf(stderr, "self-merge failed: variant=%s level=%u count=%zu\n",
                g_backends[backend].name, level,
                g_backends[backend].count(source));
      assert(merged != NULL && merge_error == BCF_OK);
      assert(g_backends[backend].count(merged) ==
             2u * g_backends[backend].count(source));
      assert(g_backends[backend].validate(merged));
      assert_merge_is_exact(backend, source, source, merged);
      assert_raw_snapshot_unchanged(backend, source, &before);
      g_backends[backend].destroy(merged);
      g_backends[backend].destroy(source);
    }

    void *terminal = create_at_level(backend, 1u, maximum);
    uint64_t key = scenario_salt(UINT64_C(0x53454c465445524d),
                                 (uint32_t)backend, maximum, 1u);
    assert(g_backends[backend].insert(terminal, key) == BCF_OK);
    raw_snapshot_t before = take_raw_snapshot(backend, terminal);
    bcf_err_t merge_error = BCF_OK;
    assert(g_backends[backend].merge(terminal, terminal, &merge_error) == NULL);
    assert(merge_error == BCF_ERR_INVALID_PARAM);
    assert_raw_snapshot_unchanged(backend, terminal, &before);
    assert(backend_deep_valid(&g_backends[backend], terminal));
    g_backends[backend].destroy(terminal);
  }
}

/* For a one-front base geometry the canonical fingerprint is also a direct
 * encoding of the current (front, mini, remainder) tuple. */
static uint64_t fixed_key_at_level(int backend, uint32_t level, uint32_t front,
                                   uint32_t minibucket, uint32_t remainder) {
  const bcf_config_t *cfg = &g_backends[backend].cfg;
  uint32_t remainder_bits = cfg->rem_bits - level;
  assert(backend < 3 && level <= g_backends[backend].maximum_expansion);
  assert(front < (UINT32_C(1) << level));
  assert(minibucket < cfg->minibuckets);
  assert(remainder < (UINT32_C(1) << remainder_bits));
  return (((uint64_t)front * cfg->minibuckets + minibucket) << remainder_bits) |
         remainder;
}

/* A full front with one resident mini-bucket distinguishes the two pruning
 * boundaries: m below the maximum is metadata-only, while equal m must inspect
 * the maximum remainder before deciding whether a backyard can matter. */
static void test_fixed_full_front_pruning_boundary(void) {
  for (int backend = 0; backend < 3; ++backend) {
    const bcf_config_t *cfg = &g_backends[backend].cfg;
    void *filter = g_backends[backend].create(1u);
    assert(filter != NULL);
    for (uint32_t remainder = 0u; remainder < cfg->front_capacity; ++remainder)
      assert(g_backends[backend].insert(
                 filter, fixed_key_at_level(backend, 0u, 0u, 1u, remainder)) ==
             BCF_OK);

    bcf_test_operation_events_reset();
    assert(!g_backends[backend].lookup(
        filter, fixed_key_at_level(backend, 0u, 0u, 0u, 0u)));
    assert(bcf_test_operation_events_get().query_max_r_scan == 0u);

    bcf_test_operation_events_reset();
    assert(!g_backends[backend].lookup(
        filter, fixed_key_at_level(backend, 0u, 0u, 1u,
                                   cfg->front_capacity)));
    assert(bcf_test_operation_events_get().query_max_r_scan == 1u);
    assert(g_backends[backend].count(filter) == cfg->front_capacity);
    assert(g_backends[backend].validate(filter));

    /* Populate the aliased backyard, then exercise deletion below, at and
     * above the mini-bucket frontier. A failed deletion must change no byte. */
    const uint64_t equal_m_back = fixed_key_at_level(
        backend, 0u, 0u, 1u, cfg->front_capacity);
    const uint64_t higher_m_back =
        fixed_key_at_level(backend, 0u, 0u, 2u, 1u);
    assert(g_backends[backend].insert(filter, equal_m_back) == BCF_OK);
    assert(g_backends[backend].insert(filter, higher_m_back) == BCF_OK);
    raw_snapshot_t before = take_raw_snapshot(backend, filter);
    assert(g_backends[backend].delete_one(
               filter, fixed_key_at_level(backend, 0u, 0u, 0u, 0u)) ==
           BCF_ERR_NOT_FOUND);
    assert(g_backends[backend].delete_one(
               filter, fixed_key_at_level(backend, 0u, 0u, 1u,
                                          cfg->front_capacity + 1u)) ==
           BCF_ERR_NOT_FOUND);
    assert_raw_snapshot_unchanged(backend, filter, &before);
    assert(g_backends[backend].delete_one(filter, equal_m_back) == BCF_OK);
    assert(g_backends[backend].lookup(filter, higher_m_back));
    assert(g_backends[backend].count(filter) == cfg->front_capacity + 1u);
    assert(g_backends[backend].delete_one(filter, higher_m_back) == BCF_OK);
    assert(g_backends[backend].count(filter) == cfg->front_capacity);
    assert(g_backends[backend].validate(filter));
    g_backends[backend].destroy(filter);
  }
}

static void assert_fixed_query_matches_model(int backend, void *filter,
                                             const bcf_ref_model_t *expected,
                                             uint64_t key) {
  uint64_t canonical = canonical_of(&g_backends[backend].cfg, 1u, key);
  assert(g_backends[backend].lookup(filter, key) ==
         bcrm_contains(expected, canonical));
}

/* Late expansion levels have very short stored remainders and are where an
 * off-by-one mask can turn lookup into an almost-always-hit operation.  Fill
 * one front through its backyard, then classify every probe independently by
 * canonical membership. */
static void test_deep_fixed_query_semantics(void) {
  enum { RANDOM_QUERIES = 4096, ABSENT_DELETES = 64 };
  printf("=== BCF exact deep fixed-query semantics ===\n");
  for (int backend = 0; backend < 3; ++backend) {
    const bcf_config_t *cfg = &g_backends[backend].cfg;
    const uint64_t alias_period = (uint64_t)cfg->minibuckets << cfg->rem_bits;
    for (uint32_t level = 0u; level <= g_backends[backend].maximum_expansion;
         ++level) {
      void *filter = create_at_level(backend, 1u, level);
      bcf_ref_model_t expected, raw_population;
      bcrm_init(&expected, 128u);
      bcrm_init(&raw_population, 128u);
      uint32_t current_remainder_bits = cfg->rem_bits - level;
      uint32_t remainder_values = UINT32_C(1) << current_remainder_bits;
      size_t target = cfg->front_capacity +
                      (cfg->back_capacity < 8u ? cfg->back_capacity : 8u);
      uint64_t inserted[BCF_MAX_FRONT_CAPACITY + 8u];
      assert(target <= sizeof(inserted) / sizeof(*inserted));
      for (size_t i = 0u; i < target; ++i) {
        uint32_t minibucket = (uint32_t)i / remainder_values;
        uint32_t remainder = (uint32_t)i % remainder_values;
        assert(minibucket < cfg->minibuckets);
        inserted[i] =
            fixed_key_at_level(backend, level, 0u, minibucket, remainder);
        assert(g_backends[backend].insert(filter, inserted[i]) == BCF_OK);
        bcrm_insert(&expected, canonical_of(cfg, 1u, inserted[i]));
        bcrm_insert(&raw_population, inserted[i]);
      }
      assert(backyard_record_count(backend, filter) != 0u);
      assert_exact_expected(backend, filter, &expected, NULL);

      for (size_t i = 0u; i < target; ++i) {
        assert_fixed_query_matches_model(backend, filter, &expected,
                                         inserted[i]);
        for (uint32_t alias = 1u; alias <= 3u; ++alias)
          assert_fixed_query_matches_model(backend, filter, &expected,
                                           inserted[i] + alias_period * alias);
        for (uint32_t bit = 0u; bit < cfg->rem_bits + 7u; ++bit)
          assert_fixed_query_matches_model(backend, filter, &expected,
                                           inserted[i] ^ (UINT64_C(1) << bit));
      }

      uint32_t last_front = (UINT32_C(1) << level) - 1u;
      uint32_t last_remainder = remainder_values - 1u;
      uint64_t boundaries[] = {
          fixed_key_at_level(backend, level, 0u, 0u, 0u),
          fixed_key_at_level(backend, level, last_front, 0u, 0u),
          fixed_key_at_level(backend, level, last_front, cfg->minibuckets - 1u,
                             last_remainder),
      };
      for (size_t i = 0u; i < sizeof(boundaries) / sizeof(*boundaries); ++i)
        assert_fixed_query_matches_model(backend, filter, &expected,
                                         boundaries[i]);

      uint64_t salt = scenario_salt(UINT64_C(0x44454550515259),
                                    (uint32_t)backend, level, 0u);
      size_t raw_positives = 0u, canonical_collisions = 0u;
      uint64_t absent[ABSENT_DELETES];
      size_t absent_count = 0u;
      for (uint64_t ordinal = 0u, accepted = 0u; accepted < RANDOM_QUERIES;
           ++ordinal) {
        uint64_t key = statistical_key(ordinal, salt);
        if (bcrm_contains(&raw_population, key))
          continue;
        uint64_t canonical = canonical_of(cfg, 1u, key);
        bool predicted = bcrm_contains(&expected, canonical);
        bool actual = g_backends[backend].lookup(filter, key);
        assert(actual == predicted);
        raw_positives += actual;
        canonical_collisions += predicted;
        if (!predicted && absent_count < ABSENT_DELETES)
          absent[absent_count++] = key;
        accepted++;
      }
      assert(raw_positives == canonical_collisions);
      assert(absent_count == ABSENT_DELETES);
      raw_snapshot_t before = take_raw_snapshot(backend, filter);
      for (size_t i = 0u; i < absent_count; ++i)
        assert(g_backends[backend].delete_one(filter, absent[i]) ==
               BCF_ERR_NOT_FOUND);
      assert_raw_snapshot_unchanged(backend, filter, &before);
      assert_exact_expected(backend, filter, &expected, NULL);
      printf("  %-6s level=%u collisions=%zu/%u\n", g_backends[backend].name,
             level, raw_positives, RANDOM_QUERIES);
      g_backends[backend].destroy(filter);
      bcrm_destroy(&expected);
      bcrm_destroy(&raw_population);
    }
  }
}

static void assert_public_bucket_alignment(int backend, void *filter) {
  assert(filter != NULL);
  if (g_backends[backend].dynamic_x) {
    bcf_x_test_layout_t layout;
    assert(bcf_x_test_layout(public_x_table(backend, filter), &layout));
    assert((layout.front_address & (uintptr_t)63u) == 0u);
    assert((layout.back_address & (uintptr_t)63u) == 0u);
  } else {
    const bcf_filter_t *fixed = filter;
    assert(((uintptr_t)fixed->front_buckets & (uintptr_t)63u) == 0u);
    assert(((uintptr_t)fixed->back_buckets & (uintptr_t)63u) == 0u);
  }
}

static void populate_reset_fixture(int backend, void *filter, uint32_t level) {
  if (!g_backends[backend].dynamic_x) {
    const bcf_config_t *cfg = &g_backends[backend].cfg;
    uint32_t remainder_bits = cfg->rem_bits - level;
    uint32_t remainder_values = UINT32_C(1) << remainder_bits;
    size_t target = cfg->front_capacity + 2u;
    for (size_t i = 0u; i < target; ++i) {
      uint32_t minibucket = (uint32_t)(i / remainder_values);
      uint32_t remainder = (uint32_t)(i % remainder_values);
      assert(minibucket < cfg->minibuckets);
      assert(g_backends[backend].insert(
                 filter, fixed_key_at_level(backend, level, 0u, minibucket,
                                            remainder)) == BCF_OK);
    }
  } else {
    bcf_x_table_t *table = public_x_table(backend, filter);
    bcf_x_test_layout_t layout;
    assert(table != NULL && bcf_x_test_layout(table, &layout));
    bool reached_backyard = false;
    for (size_t i = 0u; i < BCF_MAX_FRONT_CAPACITY + 32u; ++i) {
      uint32_t length = (uint32_t)i % (level + 1u);
      uint32_t low_bits = layout.geometry.base_remainder_bits - level;
      uint32_t low_mask = (UINT32_C(1) << low_bits) - 1u;
      uint32_t extension_mask =
          length == 0u ? 0u : (UINT32_C(1) << length) - 1u;
      bcf_x_decoded_t decoded = {
          .front_bucket = 0u,
          .minibucket = (uint32_t)i % layout.geometry.minibuckets,
          .low_remainder =
              (uint32_t)(i / layout.geometry.minibuckets) & low_mask,
          .extension = (uint32_t)(i * 5u + 1u) & extension_mask,
          .length = length,
      };
      uint64_t key;
      assert(bcf_x_encode(&layout.geometry, layout.base_front_count, level,
                          &decoded, &key));
      assert(bcf_x_table_insert(table, key, length) == BCF_OK);
      if (backyard_record_count(backend, filter) != 0u) {
        reached_backyard = true;
        break;
      }
    }
    assert(reached_backyard);
  }
  assert(backyard_record_count(backend, filter) != 0u);
  assert(backend_deep_valid(&g_backends[backend], filter));
}

/* Reset has a canonical byte-level result, not merely empty semantics. */
static void test_exact_canonical_reset(void) {
  for (int backend = 0; backend < NUM_BACKENDS; ++backend) {
    uint32_t levels[] = {0u, 3u, g_backends[backend].maximum_expansion};
    for (size_t li = 0u; li < sizeof(levels) / sizeof(levels[0]); ++li) {
      uint32_t level = levels[li];
      bool duplicate = false;
      for (size_t earlier = 0u; earlier < li; ++earlier)
        duplicate |= levels[earlier] == level;
      if (duplicate || level > g_backends[backend].maximum_expansion)
        continue;
      void *filter = create_at_level(backend, 1u, level);
      void *fresh = create_at_level(backend, 1u, level);
      assert(filter != NULL && fresh != NULL);
      populate_reset_fixture(backend, filter, level);
      assert(g_backends[backend].reset(filter) == BCF_OK);
      assert(g_backends[backend].reset(filter) == BCF_OK);
      raw_snapshot_t actual = take_raw_snapshot(backend, filter);
      raw_snapshot_t expected = take_raw_snapshot(backend, fresh);
      assert(actual.size == expected.size);
      assert(actual.count == 0u && expected.count == 0u);
      assert(actual.slot_capacity == expected.slot_capacity);
      assert(actual.logical_bytes == expected.logical_bytes);
      assert(actual.allocated_bytes == expected.allocated_bytes);
      assert(memcmp(actual.bytes, expected.bytes, actual.size) == 0);
      assert(backend_deep_valid(&g_backends[backend], filter));
      assert(g_backends[backend].enumerate(filter, accept_with_null_context,
                                           NULL) == BCF_OK);
      free(actual.bytes);
      free(expected.bytes);
      g_backends[backend].destroy(fresh);
      g_backends[backend].destroy(filter);
    }
  }
}

static void test_bucket_region_alignment(void) {
  static const uint32_t fronts[] = {1u, 7u, 64u};
  for (int backend = 0; backend < NUM_BACKENDS; ++backend) {
    for (size_t fi = 0u; fi < sizeof(fronts) / sizeof(fronts[0]); ++fi) {
      uint32_t levels[] = {0u, g_backends[backend].maximum_expansion < 3u
                                   ? g_backends[backend].maximum_expansion
                                   : 3u};
      for (size_t li = 0u; li < sizeof(levels) / sizeof(levels[0]); ++li) {
        if (li != 0u && levels[li] == levels[0])
          continue;
        void *left = create_at_level(backend, fronts[fi], levels[li]);
        void *right = create_at_level(backend, fronts[fi], levels[li]);
        assert_public_bucket_alignment(backend, left);
        assert_public_bucket_alignment(backend, right);
        if (levels[li] < g_backends[backend].maximum_expansion) {
          bcf_err_t error = BCF_ERR_INTEGRITY;
          void *expanded = g_backends[backend].expand(left, &error);
          void *merged = g_backends[backend].merge(left, right, NULL);
          assert(expanded != NULL && error == BCF_OK && merged != NULL);
          assert_public_bucket_alignment(backend, expanded);
          assert_public_bucket_alignment(backend, merged);
          g_backends[backend].destroy(expanded);
          g_backends[backend].destroy(merged);
        }
        g_backends[backend].destroy(right);
        g_backends[backend].destroy(left);
      }
    }
  }
}

/* Independent byte-by-byte unary oracle: no production rank/select,
 * boundary, payload-reading, or query helpers. Compare the full tri-state,
 * since two incorrect pruning decisions can still give the same bool. */
static bcf_query_result_t fixed_front_linear_verdict(
    const uint8_t *bucket, const bcf_config_t *cfg, uint32_t width,
    uint32_t m, uint32_t r) {
  uint32_t bit = 0u, count = 0u, max_m = 0u, max_r = 0u;
  bool found = false;
  const uint32_t payload = cfg->rem_bits == 8u ? 13u : 8u;
  for (uint32_t mini = 0u; mini < cfg->minibuckets; ++mini) {
    while ((bucket[bit / 8u] >> (bit % 8u)) & 1u) {
      uint32_t value = 0u;
      for (uint32_t b = 0u; b < width; ++b) {
        const uint32_t position = payload * 8u + count * width + b;
        value |= (uint32_t)((bucket[position / 8u] >> (position % 8u)) & 1u)
                 << b;
      }
      found |= mini == m && value == r;
      if (count == 0u || mini > max_m || value > max_r) {
        max_m = mini;
        max_r = value;
      }
      ++count;
      ++bit;
    }
    ++bit;
  }
  if (found)
    return BCF_PRESENT;
  if (count < cfg->front_capacity || m < max_m ||
      (m == max_m && r < max_r))
    return BCF_ABSENT;
  return BCF_POTENTIAL_BACKYARD;
}

static void test_fixed_front_verdict_matrix(void) {
  const bcf_config_t *profiles[] = {&bcf53_config, &bcf36_config, &bcf52t_config};
#if defined(BCF_AARCH64_SVE_DISPATCH)
  const bool saved_sve = bcf_aarch64_sve_selected;
#endif
  for (size_t p = 0u; p < 3u; ++p) {
    const bcf_config_t *cfg = profiles[p];
    bcf_filter_t *bf = bcf_internal_configured_create(cfg, 1u);
    assert(bf != NULL);
    for (int mode = 0; mode <= 4; ++mode) {
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH)
      const bool selected = mode <= 2
          ? bcf_test_runtime_dispatch_select(mode)
          : bcf_test_runtime_dispatch_select_without_bmi2(mode - 2);
      if (!selected)
        continue;
#elif defined(BCF_AARCH64_SVE_DISPATCH)
      if (mode > 1)
        continue;
      /* Native ARM must qualify NEON even when automatic dispatch selects
       * SVE. The scalar leaf below provides a third independent consumer. */
      bcf_aarch64_sve_selected = mode == 0 ? saved_sve : false;
#else
      if (mode != 0)
        continue;
#endif
      for (uint32_t count = 0u; count <= cfg->front_capacity; ++count) {
        for (uint32_t pivot = 0u; pivot < cfg->minibuckets; ++pivot) {
          for (uint32_t shape = 0u; shape < 3u; ++shape) {
            uint8_t guarded[80];
            memset(guarded, 0xa5, sizeof(guarded));
            uint8_t *bucket = guarded + 8u;
            memset(bucket, 0, 64u);
            uint32_t sizes[53] = {0};
            for (uint32_t i = 0u; i < count; ++i) {
              uint32_t mini = shape == 0u ? pivot
                  : shape == 1u ? (pivot + i % 2u) % cfg->minibuckets
                                : (pivot + i * 17u) % cfg->minibuckets;
              ++sizes[mini];
            }
            uint32_t bit = 0u, slot = 0u;
            const uint32_t payload = cfg->rem_bits == 8u ? 13u : 8u;
            const uint32_t values[] = {
                0u, (UINT32_C(1) << cfg->rem_bits) - 1u,
                UINT32_C(1) << (cfg->rem_bits - 1u), 1u, 17u, 17u, 3u};
            for (uint32_t m = 0u; m < cfg->minibuckets; ++m) {
              for (uint32_t i = 0u; i < sizes[m]; ++i) {
                bucket[bit / 8u] |= (uint8_t)(1u << (bit % 8u));
                ++bit;
                uint32_t value = values[(slot + pivot) % 7u];
                bucket[payload + slot * (cfg->rem_bits / 8u)] =
                    (uint8_t)value;
                if (p == 1u)
                  bucket[payload + slot * 2u + 1u] = (uint8_t)(value >> 8u);
                ++slot;
              }
              ++bit;
            }
            /* Exact run masks must exclude matching inactive payload lanes,
             * including both halves of BCF36's compact AVX2 word mask. This
             * leaves the canonical unary image (and its top separator) intact. */
            for (uint32_t i = count; i < cfg->front_capacity; ++i) {
              const uint32_t value = values[(i + pivot + 3u) % 7u];
              bucket[payload + i * (cfg->rem_bits / 8u)] = (uint8_t)value;
              if (p == 1u)
                bucket[payload + i * 2u + 1u] = (uint8_t)(value >> 8u);
            }
            /* Isolated images need no locking. Exercise both values of the
             * shared lock bit without changing any logical metadata. */
            if (cfg->minibuckets == BCF52T_M && ((count + pivot + shape) & 1u))
              bucket[12] |= 0x80u;
            uint8_t before[80];
            memcpy(before, guarded, sizeof(before));
            uint8_t *saved_front = bf->front_buckets;
            bf->front_buckets = bucket; /* also exercise unaligned loads */
            for (uint32_t m = 0u; m < cfg->minibuckets; ++m) {
              for (size_t q = 0u; q < 7u; ++q) {
                for (uint32_t delta = 0u; delta <= 1u; ++delta) {
                  uint32_t r = (values[q] + delta) & values[1];
                  const bcf_query_result_t expected =
                      fixed_front_linear_verdict(bucket, cfg,
                                                 cfg->rem_bits, m, r);
                  assert(bcf_test_query_fixed_base(bf, m, r) == expected);
                  const bcf_query_result_t scalar = p == 0u
                      ? mini_filter_query_bcf53_front_scalar(bucket, m, r,
                                                             64u, 0u)
                      : p == 1u
                            ? mini_filter_query_bcf36_front_scalar(
                                  bucket, m, r, 64u, 0u)
                            : mini_filter_query_bcf52t_front_scalar(
                                  bucket, m, r, 64u);
                  assert(scalar == expected);
                }
              }
            }
            bf->front_buckets = saved_front;
            assert(memcmp(before, guarded, sizeof(before)) == 0);
          }
        }
      }
    }
    bcf_internal_configured_destroy(bf);
  }
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH)
  assert(bcf_test_runtime_dispatch_select(-1));
#endif
#if defined(BCF_AARCH64_SVE_DISPATCH)
  bcf_aarch64_sve_selected = saved_sve;
#endif
}

/* Expanded fronts retain unary geometry but pack each remainder at its
 * current width. Use independent bit writes/reads for every legal width;
 * compare hit, prune and backyard-required, including frontier equality. */
static void test_expanded_fixed_front_verdicts(void) {
  const bcf_config_t *profiles[] = {&bcf53_config, &bcf36_config, &bcf52t_config};
  for (size_t p = 0u; p < 3u; ++p) {
    const bcf_config_t *cfg = profiles[p];
    for (uint32_t level = 1u; level < cfg->rem_bits; ++level) {
      bcf_err_t error = BCF_ERR_INTEGRITY;
      bcf_filter_t *bf = bcf_internal_target_create(cfg, 1u, level, &error);
      assert(bf != NULL && error == BCF_OK);
      const uint32_t width = cfg->rem_bits - level;
      const uint32_t mask = (UINT32_C(1) << width) - 1u;
      const uint32_t values[] = {0u, mask, mask >> 1u, 1u, 3u & mask};
      const uint32_t occupancies[] = {0u, 1u, cfg->front_capacity - 1u,
                                      cfg->front_capacity};
      for (size_t c = 0u; c < 4u; ++c) {
        for (uint32_t shape = 0u; shape < cfg->minibuckets + 2u; ++shape) {
          uint8_t guarded[80], original[80];
          memset(guarded, 0xa5, sizeof(guarded));
          uint8_t *bucket = guarded + 8u;
          const uint32_t payload = cfg->rem_bits == 8u ? 13u : 8u;
          memset(bucket, 0, payload);
          uint32_t sizes[BCF53_M] = {0u};
          for (uint32_t i = 0u; i < occupancies[c]; ++i) {
            const uint32_t owner = shape < cfg->minibuckets ? shape
                : shape == cfg->minibuckets ? i % cfg->minibuckets
                                           : (i * 17u) % cfg->minibuckets;
            ++sizes[owner];
          }
          uint32_t bit = 0u, slot = 0u;
          for (uint32_t m = 0u; m < cfg->minibuckets; ++m) {
            for (uint32_t i = 0u; i < sizes[m]; ++i) {
              bucket[bit / 8u] |= (uint8_t)(1u << (bit % 8u));
              ++bit;
              const uint32_t value = values[(slot + shape) % 5u];
              for (uint32_t b = 0u; b < width; ++b) {
                const uint32_t position = payload * 8u + slot * width + b;
                const uint8_t flag = (uint8_t)(1u << (position % 8u));
                bucket[position / 8u] &= (uint8_t)~flag;
                if ((value >> b) & 1u)
                  bucket[position / 8u] |= flag;
              }
              ++slot;
            }
            ++bit;
          }
          if (cfg->minibuckets == BCF52T_M && ((shape + c) & 1u))
            bucket[12] |= UINT8_C(0x80);
          memcpy(original, guarded, sizeof(original));
          uint8_t *saved = bf->front_buckets;
          bf->front_buckets = bucket;
          for (uint32_t m = 0u; m < cfg->minibuckets; ++m)
            for (size_t q = 0u; q < 5u; ++q)
              for (uint32_t delta = 0u; delta <= 1u; ++delta) {
                const uint32_t r = (values[q] + delta) & mask;
                assert(bcf_test_query_fixed_expanded(bf, m, r) ==
                       fixed_front_linear_verdict(bucket, cfg, width, m, r));
              }
          bf->front_buckets = saved;
          assert(memcmp(original, guarded, sizeof(original)) == 0);
        }
      }
      bcf_internal_generation_destroy(bf);
    }
  }
}

#if defined(DRAUGR_BCF_RUNTIME_DISPATCH) &&                                    \
    (defined(__x86_64__) || defined(__i386__)) &&                              \
    !defined(DRAUGR_BCF_TEST_SCALAR_ONLY)
static void test_fixed_forced_query_dispatch(void) {
  test_fixed_front_verdict_matrix();
  test_expanded_fixed_front_verdicts();
  for (int backend = 0; backend < 3; ++backend) {
    const bcf_config_t *cfg = &g_backends[backend].cfg;
    uint32_t levels[] = {0u, 3u, g_backends[backend].maximum_expansion};
    for (size_t li = 0u; li < sizeof(levels) / sizeof(levels[0]); ++li) {
      uint32_t level = levels[li];
      bool duplicate_level = false;
      for (size_t earlier = 0u; earlier < li; ++earlier)
        duplicate_level |= levels[earlier] == level;
      if (duplicate_level || level > g_backends[backend].maximum_expansion)
        continue;
      size_t occupancies[] = {
          0u, 1u, cfg->front_capacity / 2u, cfg->front_capacity,
          cfg->front_capacity +
              (cfg->back_capacity < 8u ? cfg->back_capacity : 8u)};
      uint32_t remainder_bits = cfg->rem_bits - level;
      uint32_t remainder_values = UINT32_C(1) << remainder_bits;
      for (size_t oi = 0u; oi < sizeof(occupancies) / sizeof(occupancies[0]);
           ++oi) {
        void *filter = create_at_level(backend, 1u, level);
        uint64_t inserted[BCF_MAX_FRONT_CAPACITY + 8u];
        assert(occupancies[oi] <= sizeof(inserted) / sizeof(inserted[0]));
        for (size_t i = 0u; i < occupancies[oi]; ++i) {
          uint32_t minibucket = (uint32_t)(i / remainder_values);
          uint32_t remainder = (uint32_t)(i % remainder_values);
          inserted[i] =
              fixed_key_at_level(backend, level, 0u, minibucket, remainder);
          assert(g_backends[backend].insert(filter, inserted[i]) == BCF_OK);
        }
        if (occupancies[oi] > cfg->front_capacity)
          assert(backyard_record_count(backend, filter) != 0u);

        uint64_t queries[64];
        for (size_t i = 0u; i < 64u; ++i) {
          if (i < occupancies[oi]) {
            queries[i] = inserted[i];
          } else {
            uint32_t minibucket = (uint32_t)((i * 17u + 1u) % cfg->minibuckets);
            uint32_t remainder =
                (uint32_t)(i * 29u + 3u) & (remainder_values - 1u);
            queries[i] =
                fixed_key_at_level(backend, level, 0u, minibucket, remainder) +
                ((uint64_t)(i + 1u) * cfg->minibuckets << cfg->rem_bits);
          }
        }
        assert(bcf_test_runtime_dispatch_select(0));
        bcf_test_query_kernel_counts_reset();
        bool scalar[64];
        uint64_t scalar_mask = 0u;
        for (size_t i = 0u; i < 64u; ++i) {
          /* The mask oracle is canonical membership in the supplied records,
           * not agreement with another implementation of the query loop. */
          const uint64_t canonical = canonical_of(cfg, 1u, queries[i]);
          bool expected_match = false;
          for (size_t j = 0u; j < occupancies[oi]; ++j)
            expected_match |= canonical == canonical_of(cfg, 1u, inserted[j]);
          scalar[i] = g_backends[backend].lookup(filter, queries[i]);
          assert(scalar[i] == expected_match);
          if (scalar[i])
            scalar_mask |= UINT64_C(1) << i;
        }
        assert(g_backends[backend].batch_query(filter, queries, 64u) ==
               scalar_mask);
        bcf_test_query_kernel_counts_t scalar_counts =
            bcf_test_query_kernel_counts_get();
        assert(scalar_counts.calls[backend][BCF_TEST_QUERY_KERNEL_SCALAR] !=
               0u);
        assert(scalar_counts.calls[backend][BCF_TEST_QUERY_KERNEL_AVX2] == 0u);
        assert(scalar_counts.calls[backend][BCF_TEST_QUERY_KERNEL_AVX512] ==
               0u);
        for (int kernel = 1; kernel <= 2; ++kernel) {
          if (!bcf_test_runtime_dispatch_select(kernel))
            continue;
          bcf_test_query_kernel_counts_reset();
          raw_snapshot_t before = take_raw_snapshot(backend, filter);
          for (size_t i = 0u; i < 64u; ++i)
            assert(g_backends[backend].lookup(filter, queries[i]) == scalar[i]);
          /* Every tail, including the highest result bit, must agree with
           * the logical mask; zero-length and over-limit semantics stay fixed. */
          for (size_t n = 0u; n <= 64u; ++n) {
            const uint64_t mask = n == 64u ? UINT64_MAX
                                          : (UINT64_C(1) << n) - 1u;
            assert(g_backends[backend].batch_query(filter, queries, n) ==
                   (scalar_mask & mask));
          }
          assert(g_backends[backend].batch_query(filter, NULL, 64u) == 0u);
          assert(g_backends[backend].batch_query(filter, queries, 65u) == 0u);
          bcf_test_query_kernel_counts_t counts =
              bcf_test_query_kernel_counts_get();
          bcf_test_query_kernel_t expected =
              kernel == 2 ? BCF_TEST_QUERY_KERNEL_AVX512
                          : BCF_TEST_QUERY_KERNEL_AVX2;
          if (level == 0u) {
            assert(counts.calls[backend][expected] != 0u);
            assert(counts.calls[backend][BCF_TEST_QUERY_KERNEL_SCALAR] == 0u);
          } else {
            assert(counts.calls[backend][BCF_TEST_QUERY_KERNEL_SCALAR] != 0u);
            assert(counts.calls[backend][expected] == 0u);
          }
          assert_raw_snapshot_unchanged(backend, filter, &before);
        }
        assert(bcf_test_runtime_dispatch_select(-1));
        g_backends[backend].destroy(filter);
      }
    }
  }
}
#else
static void test_fixed_forced_query_dispatch(void) {
  test_fixed_front_verdict_matrix();
  test_expanded_fixed_front_verdicts();
}
#endif

static size_t probe_first_failure(int backend, uint32_t base_fronts,
                                  uint32_t level, uint64_t salt) {
  void *filter = create_at_level(backend, base_fronts, level);
  size_t limit = g_backends[backend].slot_capacity(filter) * 4u + 1u;
  size_t accepted = 0u;
  for (; accepted < limit; ++accepted) {
    bcf_err_t status = g_backends[backend].insert(
        filter, statistical_key((uint64_t)accepted, salt));
    if (status == BCF_ERR_FULL)
      break;
    assert(status == BCF_OK);
  }
  assert(accepted != 0u && accepted < limit);
  assert(g_backends[backend].count(filter) == accepted);
  assert(backend_deep_valid(&g_backends[backend], filter));
  g_backends[backend].destroy(filter);
  return accepted;
}

static void test_dense_expansion_transactions(void) {
  static const uint32_t base_fronts[] = {1u, 7u, 9u, 64u};
  for (int backend = 0; backend < NUM_BACKENDS; ++backend) {
    uint32_t candidate_levels[] = {0u, 1u, 3u,
                                   g_backends[backend].maximum_expansion - 1u};
    for (size_t geometry = 0u;
         geometry < sizeof(base_fronts) / sizeof(base_fronts[0]); ++geometry) {
      for (size_t li = 0u;
           li < sizeof(candidate_levels) / sizeof(candidate_levels[0]); ++li) {
        uint32_t level = candidate_levels[li];
        bool duplicate = false;
        for (size_t earlier = 0u; earlier < li; ++earlier)
          duplicate |= candidate_levels[earlier] == level;
        if (duplicate || level >= g_backends[backend].maximum_expansion ||
            (level > 3u && geometry != 0u))
          continue;
        uint64_t salt = UINT64_C(0x510e527fade682d1) ^
                        ((uint64_t)backend << 52u) ^ ((uint64_t)level << 44u) ^
                        base_fronts[geometry];
        size_t first_failure =
            probe_first_failure(backend, base_fronts[geometry], level, salt);
        size_t target = first_failure * 9u / 10u;
        if (target == 0u)
          target = 1u;
        void *source = create_at_level(backend, base_fronts[geometry], level);
        for (size_t i = 0u; i < target; ++i)
          assert(g_backends[backend].insert(
                     source, statistical_key((uint64_t)i, salt)) == BCF_OK);
        assert(g_backends[backend].count(source) == target);
        assert(backend_deep_valid(&g_backends[backend], source));
        raw_snapshot_t before = take_raw_snapshot(backend, source);
        bcf_err_t error = BCF_ERR_INTEGRITY;
        void *expanded = g_backends[backend].expand(source, &error);
        assert(expanded != NULL && error == BCF_OK);
        assert(g_backends[backend].count(expanded) == target);
        assert(backend_deep_valid(&g_backends[backend], expanded));
        assert(filters_have_equal_contents(backend, source, expanded));
        assert_raw_snapshot_unchanged(backend, source, &before);
        g_backends[backend].destroy(expanded);
        g_backends[backend].destroy(source);
      }
    }
  }
}

/* Two individually valid sources can contain more copies of one canonical
 * fingerprint than the corresponding next-level front and its two backyard
 * choices can hold.  This is a natural placement failure, not a testing hook.
 */
static void test_natural_infeasible_merges(void) {
  static const bcf_merge_mode_t modes[] = {
      BCF_MERGE_REINSERT, BCF_MERGE_DIRECT_ORDERED, BCF_MERGE_DIRECT_SHUFFLED};
  const uint64_t key = UINT64_C(0x2a);
  for (int backend = 0; backend < NUM_BACKENDS; ++backend) {
    void *left = g_backends[backend].create(1u);
    void *right = g_backends[backend].create(1u);
    assert(left != NULL && right != NULL);
    size_t left_count = 0u, right_count = 0u;
    while (g_backends[backend].insert(left, key) == BCF_OK)
      ++left_count;
    while (g_backends[backend].insert(right, key) == BCF_OK)
      ++right_count;
    assert(left_count != 0u && right_count == left_count);
    assert(backend_deep_valid(&g_backends[backend], left));
    assert(backend_deep_valid(&g_backends[backend], right));

    size_t mode_count = backend < 3 ? sizeof(modes) / sizeof(modes[0]) : 1u;
    for (size_t mode = 0u; mode < mode_count; ++mode) {
      raw_snapshot_t left_before = take_raw_snapshot(backend, left);
      raw_snapshot_t right_before = take_raw_snapshot(backend, right);
      bcf_err_t merge_error = BCF_OK;
      void *merged = backend < 3
                         ? (void *)bcf_filter_merge_ex(left, right, modes[mode],
                                                       &merge_error)
                         : g_backends[backend].merge(left, right, NULL);
      assert(merged == NULL);
      if (backend < 3)
        assert(merge_error == BCF_ERR_FULL);
      assert_raw_snapshot_unchanged(backend, left, &left_before);
      assert_raw_snapshot_unchanged(backend, right, &right_before);
    }
    g_backends[backend].destroy(right);
    g_backends[backend].destroy(left);
  }
}

static void assert_lifecycle_state(int backend, void *filter,
                                   const bcf_ref_model_t *fixed,
                                   const x_snapshot_t *x_expected) {
  assert(backend_deep_valid(&g_backends[backend], filter));
  assert_exact_expected(backend, filter, fixed, x_expected);
  assert(g_backends[backend].count(filter) ==
         (backend < 3 ? (size_t)fixed->total : x_expected->count));
}

/* Every representable expansion level gets real mutations, not merely an
 * expand/lookup smoke test.  The fixture stays deliberately small so BCF36's
 * level-15 representation remains practical under sanitizers. */
static void test_all_level_exact_lifecycle(void) {
  for (int backend = 0; backend < NUM_BACKENDS; ++backend) {
    void *filter = g_backends[backend].create(1u);
    bcf_ref_model_t fixed = {0};
    x_snapshot_t x_expected = {0};
    assert(filter != NULL);
    if (backend < 3)
      bcrm_init(&fixed, 64u);

    for (uint32_t level = 0u; level <= g_backends[backend].maximum_expansion;
         ++level) {
      uint64_t keys[2] = {statistical_key((uint64_t)level * 2u + 1u,
                                          UINT64_C(0x243f6a8885a308d3) ^
                                              ((uint64_t)backend << 48u)),
                          statistical_key((uint64_t)level * 2u + 2u,
                                          UINT64_C(0x13198a2e03707344) ^
                                              ((uint64_t)backend << 48u))};
      for (uint32_t copy = 0u; copy < 2u; ++copy) {
        uint32_t predicted_length = 0u;
        if (backend >= 3) {
          assert(oracle_x_predict_insert(public_x_table(backend, filter),
                                         keys[0], &predicted_length));
          bcf_x_test_events_reset();
        }
        assert(g_backends[backend].insert(filter, keys[0]) == BCF_OK);
        if (backend < 3)
          bcrm_insert(&fixed,
                      canonical_of(&g_backends[backend].cfg, 1u, keys[0]));
        else {
          bcf_x_test_events_t events = bcf_x_test_events_get();
          x_expected_add_selected(backend, filter, keys[0], &events,
                                  predicted_length,
                                  &x_expected);
        }
        assert_lifecycle_state(backend, filter, backend < 3 ? &fixed : NULL,
                               backend < 3 ? NULL : &x_expected);
      }

      uint32_t predicted_length = 0u;
      if (backend >= 3) {
        assert(oracle_x_predict_insert(public_x_table(backend, filter),
                                       keys[1], &predicted_length));
        bcf_x_test_events_reset();
      }
      assert(g_backends[backend].insert(filter, keys[1]) == BCF_OK);
      if (backend < 3)
        bcrm_insert(&fixed,
                    canonical_of(&g_backends[backend].cfg, 1u, keys[1]));
      else {
        bcf_x_test_events_t events = bcf_x_test_events_get();
        x_expected_add_selected(backend, filter, keys[1], &events,
                                predicted_length, &x_expected);
      }
      assert_lifecycle_state(backend, filter, backend < 3 ? &fixed : NULL,
                             backend < 3 ? NULL : &x_expected);

      for (uint32_t victim = 0u; victim < 2u; ++victim) {
        uint64_t removed_fingerprint = 0u;
        uint32_t removed_length = 0u;
        if (backend >= 3) {
          assert(oracle_x_predict_delete(public_x_table(backend, filter),
                                         keys[victim], &removed_fingerprint,
                                         &removed_length));
          bcf_x_test_events_reset();
        }
        assert(g_backends[backend].delete_one(filter, keys[victim]) == BCF_OK);
        if (backend < 3)
          assert(bcrm_delete(&fixed, canonical_of(&g_backends[backend].cfg, 1u,
                                                  keys[victim])));
        else {
          bcf_x_test_events_t events = bcf_x_test_events_get();
          x_expected_remove_key(backend, filter, keys[victim], &events,
                                removed_fingerprint, removed_length,
                                &x_expected);
        }
        assert_lifecycle_state(backend, filter, backend < 3 ? &fixed : NULL,
                               backend < 3 ? NULL : &x_expected);
      }

      if (level != g_backends[backend].maximum_expansion) {
        raw_snapshot_t before = take_raw_snapshot(backend, filter);
        bcf_err_t error = BCF_ERR_INTEGRITY;
        void *next = g_backends[backend].expand(filter, &error);
        assert(next != NULL && error == BCF_OK);
        assert_raw_snapshot_unchanged(backend, filter, &before);
        assert_lifecycle_state(backend, next, backend < 3 ? &fixed : NULL,
                               backend < 3 ? NULL : &x_expected);
        g_backends[backend].destroy(filter);
        filter = next;
      }
    }

    raw_snapshot_t terminal = take_raw_snapshot(backend, filter);
    bcf_err_t error = BCF_OK;
    void *rejected = g_backends[backend].expand(filter, &error);
    assert(rejected == NULL && error == BCF_ERR_INVALID_PARAM);
    assert_raw_snapshot_unchanged(backend, filter, &terminal);
    g_backends[backend].destroy(filter);
    if (backend < 3)
      bcrm_destroy(&fixed);
    else
      destroy_x_snapshot(&x_expected);
  }
}

static void test_fixed_exact_mutation_histories(void) {
  static const uint32_t fronts[] = {1u, 7u, 8u, 9u, 63u, 64u, 65u};
  const uint64_t saved_rng = g_rng;
  for (int backend = 0; backend < 3; ++backend) {
    uint32_t levels[] = {0u, 1u, 3u, g_backends[backend].maximum_expansion};
    for (size_t geometry = 0u; geometry < sizeof(fronts) / sizeof(*fronts);
         ++geometry) {
      for (size_t li = 0u; li < sizeof(levels) / sizeof(*levels); ++li) {
        uint32_t level = levels[li];
        bool duplicate_level = false;
        for (size_t earlier = 0u; earlier < li; ++earlier)
          duplicate_level |= levels[earlier] == level;
        if (duplicate_level)
          continue;
        if (level == g_backends[backend].maximum_expansion &&
            fronts[geometry] != 1u)
          continue;
        void *filter = create_at_level(backend, fronts[geometry], level);
        bcf_ref_model_t expected;
        uint64_t live[256];
        size_t live_count = 0u;
        bcrm_init(&expected, 256u);
        g_rng = saved_rng ^ ((uint64_t)backend << 56u) ^
                ((uint64_t)fronts[geometry] << 40u) ^ level;

        for (uint32_t operation = 0u; operation < 192u; ++operation) {
          bool insert = live_count == 0u || (rnd() & 3u) != 0u;
          if (insert) {
            uint64_t key =
                live_count != 0u && operation % 7u == 0u
                    ? live[rnd_below((uint32_t)live_count)]
                    : statistical_key(operation,
                                      g_rng ^ UINT64_C(0x9e3779b97f4a7c15));
            bcf_err_t status = g_backends[backend].insert(filter, key);
            assert(status == BCF_OK || status == BCF_ERR_FULL);
            if (status == BCF_OK) {
              assert(live_count < sizeof(live) / sizeof(*live));
              live[live_count++] = key;
              bcrm_insert(&expected, canonical_of(&g_backends[backend].cfg,
                                                  fronts[geometry], key));
            }
          } else {
            size_t victim = rnd_below((uint32_t)live_count);
            uint64_t key = live[victim];
            assert(g_backends[backend].delete_one(filter, key) == BCF_OK);
            assert(bcrm_delete(&expected, canonical_of(&g_backends[backend].cfg,
                                                       fronts[geometry], key)));
            live[victim] = live[--live_count];
          }
          assert_lifecycle_state(backend, filter, &expected, NULL);
          /* The full lifecycle oracle deliberately remains bounded to small
           * geometries and levels. It independently decodes unary metadata,
           * CRUMB ownership, and the exact front prefix after every mutator;
           * larger churn suites retain their periodic deep-validation cadence. */
          if (level <= 3u && fronts[geometry] <= 9u)
            assert(oracle_fixed_table_valid(
                fixture_fixed_core(backend, filter)));
        }
        g_backends[backend].destroy(filter);
        bcrm_destroy(&expected);
      }
    }
  }
  g_rng = saved_rng;
}

static void test_high_load_churn(uint32_t cycle_factor, uint32_t seeds,
                                 uint32_t base_fronts, uint32_t first_seed) {
  for (int backend = 0; backend < NUM_BACKENDS; ++backend) {
    for (uint32_t level = 0u; level <= 3u; ++level) {
      for (uint32_t seed = first_seed; seed < first_seed + seeds; ++seed) {
        fprintf(stderr, "BCF churn: %s level=%u seed=%u fronts=%u\n",
                g_backends[backend].name, level, seed, base_fronts);
        uint64_t load_salt = scenario_salt(UINT64_C(0x434855524e),
                                           (uint32_t)backend, level, seed);
        void *probe = create_at_level(backend, base_fronts, level);
        size_t slots = g_backends[backend].slot_capacity(probe);
        size_t first_failure = 0u;
        size_t live_count;
        if (backend < 3) {
          /* The published variants must support the paper's 0.8-load
           * workload relative to their actual slot geometry.  Do not derive
           * the target from where this implementation happens to fail: doing
           * so would let a capacity regression lower its own test load. */
          live_count = slots * 4u / 5u;
          g_backends[backend].destroy(probe);
        } else {
          /* Variable-width records have no single physical-slot load.  Give
           * each X profile deterministic 20% headroom relative to its own
           * first failure; this is an extension endurance contract, not the
           * paper's nominal 0.8-slot-load result. */
          for (; first_failure < slots * 4u; ++first_failure) {
            bcf_err_t status = g_backends[backend].insert(
                probe, statistical_key(first_failure, load_salt));
            if (status == BCF_ERR_FULL)
              break;
            assert(status == BCF_OK);
          }
          assert(first_failure != 0u && first_failure < slots * 4u);
          g_backends[backend].destroy(probe);
          live_count = first_failure * 4u / 5u;
        }
        assert(live_count != 0u);
        uint64_t *live = malloc(live_count * sizeof(*live));
        assert(live != NULL);
        void *filter = create_at_level(backend, base_fronts, level);
        bcf_ref_model_t fixed_expected = {0};
        bcf_ref_model_t x_expected[4] = {0};
        if (backend < 3)
          bcrm_init(&fixed_expected, live_count + 1u);
        else
          for (uint32_t length = 0u; length <= 3u; ++length)
            bcrm_init(&x_expected[length], live_count / 4u + 1u);
        for (size_t i = 0u; i < live_count; ++i) {
          live[i] = statistical_key(i, load_salt);
          if (backend >= 3)
            bcf_x_test_events_reset();
          assert(g_backends[backend].insert(filter, live[i]) == BCF_OK);
          if (backend < 3)
            bcrm_insert(&fixed_expected, canonical_of(&g_backends[backend].cfg,
                                                      base_fronts, live[i]));
          else {
            bcf_x_test_events_t events = bcf_x_test_events_get();
            x_length_models_add(backend, filter, live[i], &events, x_expected);
          }
        }
        assert(g_backends[backend].count(filter) == live_count);
        if (backend < 3)
          assert_exact_expected(backend, filter, &fixed_expected, NULL);
        else
          assert_x_length_models(backend, filter, x_expected);

        size_t operations = (size_t)cycle_factor * slots;
        for (size_t operation = 0u; operation < operations; ++operation) {
          size_t victim = (operation * 17u + seed) % live_count;
          if (backend >= 3)
            bcf_x_test_events_reset();
          assert(g_backends[backend].delete_one(filter, live[victim]) ==
                 BCF_OK);
          if (backend < 3) {
            assert(bcrm_delete(&fixed_expected,
                               canonical_of(&g_backends[backend].cfg,
                                            base_fronts, live[victim])));
          } else {
            bcf_x_test_events_t events = bcf_x_test_events_get();
            x_length_models_delete(&events, x_expected);
          }
          uint64_t replacement = 0u;
          bcf_err_t replacement_status = BCF_ERR_FULL;
          for (size_t attempt = 0u; attempt < 4096u; ++attempt) {
            replacement = statistical_key(
                (backend < 3 ? live_count : first_failure) +
                    operation * 4096u + attempt + 1u,
                load_salt ^ UINT64_C(0xbb67ae8584caa73b));
            if (backend >= 3)
              bcf_x_test_events_reset();
            replacement_status =
                g_backends[backend].insert(filter, replacement);
            if (replacement_status == BCF_OK)
              break;
            assert(replacement_status == BCF_ERR_FULL);
            assert(g_backends[backend].count(filter) == live_count - 1u);
          }
          assert(replacement_status == BCF_OK);
          if (backend < 3)
            bcrm_insert(&fixed_expected,
                        canonical_of(&g_backends[backend].cfg, base_fronts,
                                     replacement));
          else {
            bcf_x_test_events_t events = bcf_x_test_events_get();
            x_length_models_add(backend, filter, replacement, &events,
                                x_expected);
          }
          live[victim] = replacement;
          assert(g_backends[backend].count(filter) == live_count);
          if ((operation & 1023u) == 1023u) {
            assert(backend_deep_valid(&g_backends[backend], filter));
            size_t samples = live_count < 32u ? live_count : 32u;
            for (size_t i = 0u; i < samples; ++i)
              assert(g_backends[backend].lookup(
                  filter, live[(i * 131u + operation) % live_count]));
          }
          if (operation % slots == slots - 1u) {
            if (backend < 3)
              assert_exact_expected(backend, filter, &fixed_expected, NULL);
            else
              assert_x_length_models(backend, filter, x_expected);
          }
        }
        assert(backend_deep_valid(&g_backends[backend], filter));
        for (size_t i = 0u; i < live_count; ++i)
          assert(g_backends[backend].lookup(filter, live[i]));
        if (backend < 3)
          assert_exact_expected(backend, filter, &fixed_expected, NULL);
        else
          assert_x_length_models(backend, filter, x_expected);
        g_backends[backend].destroy(filter);
        if (backend < 3)
          bcrm_destroy(&fixed_expected);
        else
          for (uint32_t length = 0u; length <= 3u; ++length)
            bcrm_destroy(&x_expected[length]);
        free(live);
      }
    }
  }
}

static size_t fill_until_full(int backend, void *filter, uint64_t salt) {
  size_t inserted = 0u;
  size_t limit = g_backends[backend].slot_capacity(filter) * 2u + 1u;
  for (size_t ordinal = 0u; ordinal < limit; ++ordinal) {
    bcf_err_t status = g_backends[backend].insert(
        filter, statistical_key((uint64_t)ordinal, salt));
    if (status == BCF_ERR_FULL)
      break;
    assert(status == BCF_OK);
    inserted++;
  }
  assert(inserted != limit);
  assert(g_backends[backend].count(filter) == inserted);
  assert(backend_deep_valid(&g_backends[backend], filter));
  return inserted;
}

static void test_x_exact_width_statistics(size_t requested_queries) {
  static const bcf_x_profile_t profiles[] = {BCF_X_PROFILE_53,
                                             BCF_X_PROFILE_36,
                                             BCF_X_PROFILE_52T};
  static const double fixed_ceiling[4][3] = {
      {0.00220, 0.000025, 0.00220},
      {0.00450, 0.000060, 0.00450},
      {0.00900, 0.000120, 0.00900},
      {0.01800, 0.000240, 0.01800}};
  const size_t queries = requested_queries < 500000u ? requested_queries
                                                      : 500000u;
  const size_t population = 40000u;
  for (uint32_t profile = 0u; profile < 3u; ++profile) {
    for (uint32_t level = 1u; level <= 3u; ++level) {
      bcf_x_table_t *tables[4] = {0};
      for (uint32_t length = 0u; length <= level; ++length) {
        tables[length] =
            bcf_x_table_create(profiles[profile], 4096u >> level, level);
        assert(tables[length] != NULL);
      }
      uint64_t population_salt = scenario_salt(
          UINT64_C(0x585749445448504f), profile, level, 0u);
      bcf_ref_model_t raw_population;
      bcrm_init(&raw_population, population + 1u);
      for (size_t i = 0u; i < population; ++i) {
        uint64_t key = statistical_key(i, population_salt);
        bcrm_insert(&raw_population, key);
        for (uint32_t length = 0u; length <= level; ++length)
          assert(bcf_x_table_insert(tables[length], key, length) == BCF_OK);
      }
      size_t positives[4] = {0u};
      uint64_t query_salt = scenario_salt(
          UINT64_C(0x5857494454485152), profile, level, 0u);
      for (size_t accepted = 0u, ordinal = 0u; accepted < queries; ++ordinal) {
        uint64_t query = statistical_key(ordinal, query_salt);
        if (bcrm_contains(&raw_population, query))
          continue;
        bool previous = bcf_x_table_lookup(tables[0], query);
        positives[0] += previous;
        for (uint32_t length = 1u; length <= level; ++length) {
          bool hit = bcf_x_table_lookup(tables[length], query);
          /* Retaining another hash bit makes the accepted-query set a subset
           * when the stored population and front-only placement are equal. */
          assert(!hit || previous);
          positives[length] += hit;
          previous = hit;
        }
        accepted++;
      }
      for (uint32_t length = 0u; length <= level; ++length) {
        double ceiling =
            fixed_ceiling[level][profile] /
            (double)(UINT32_C(1) << length);
        double limit = ceiling +
                       6.0 * sqrt(ceiling * (1.0 - ceiling) /
                                  (double)queries);
        assert((double)positives[length] / (double)queries <= limit);
        assert(bcf_x_table_validate(tables[length]));
        bcf_x_table_destroy(tables[length]);
      }
      bcrm_destroy(&raw_population);
    }
  }
}

static void test_statistical_contracts(size_t query_count,
                                       uint32_t fill_seeds) {
  static const double minimum_fill[4][NUM_BACKENDS] = {
      {0.92, 0.86, 0.91, 0.90, 0.87, 0.90},
      {0.92, 0.89, 0.91, 0.82, 0.85, 0.82},
      {0.92, 0.89, 0.91, 0.72, 0.77, 0.74},
      {0.92, 0.89, 0.92, 0.65, 0.75, 0.65}};
  static const double maximum_fpr[4][NUM_BACKENDS] = {
      {0.00220, 0.000025, 0.00220, 0.00220, 0.000025, 0.00220},
      {0.00450, 0.000060, 0.00450, 0.00220, 0.000025, 0.00220},
      {0.00900, 0.000120, 0.00900, 0.00220, 0.000025, 0.00220},
      {0.01800, 0.000240, 0.01800, 0.00220, 0.000025, 0.00220}};
  enum { FPR_STREAMS = 8 };
  const uint32_t levels[] = {0u, 1u, 2u, 3u};

  printf("=== BCF statistical contracts: probes=%zu fill-seeds=%u ===\n",
         query_count, fill_seeds);
  for (size_t level_index = 0u; level_index < 4u; ++level_index) {
    uint32_t level = levels[level_index];
    for (int backend = 0; backend < NUM_BACKENDS; ++backend) {
      double minimum_observed = 1.0;
      for (uint32_t seed = 0u; seed < fill_seeds; ++seed) {
        void *filter = create_at_level(backend, 64u, level);
        size_t inserted = fill_until_full(
            backend, filter,
            scenario_salt(UINT64_C(0x5354415446494c), (uint32_t)backend,
                          level, seed));
        double load = (double)inserted /
                      (double)g_backends[backend].slot_capacity(filter);
        if (load < minimum_observed)
          minimum_observed = load;
        g_backends[backend].destroy(filter);
      }
      printf("  %-7s level=%u min-fill=%8.5f", g_backends[backend].name, level,
             minimum_observed);

      /* Use equal base geometry and equal element count for each family.
       * This measures the expansion-level fingerprint contract, not a
       * capacity-normalized workload that would give the denser variant more
       * stored keys. */
      const size_t population = 80000u;
      size_t positives = 0u;
      size_t spatial_queries[4] = {0u}, spatial_positives[4] = {0u};
      size_t topology_queries[2] = {0u}, topology_positives[2] = {0u};
      size_t minibucket_queries[5] = {0u}, minibucket_positives[5] = {0u};
      size_t remainder_queries[4] = {0u}, remainder_positives[4] = {0u};
      size_t joint_queries[2][5][4] = {{{0u}}};
      size_t joint_positives[2][5][4] = {{{0u}}};
      size_t x_length_positives[4] = {0u};
      size_t x_length_records[4] = {0u};
      size_t total_absent_queries = 0u;
      for (size_t sample = 0u; sample < FPR_STREAMS; ++sample) {
        uint64_t population_salt =
            scenario_salt(UINT64_C(0x53544154504f50), (uint32_t)backend, level,
                          (uint32_t)sample);
        uint64_t query_salt =
            scenario_salt(UINT64_C(0x53544154515259), (uint32_t)backend, level,
                          (uint32_t)sample);
        void *filter = create_at_level(backend, 4096u >> level, level);
        bcf_ref_model_t raw_population;
        bcrm_init(&raw_population, population + 1u);
        for (size_t i = 0u; i < population; ++i) {
          uint64_t inserted_key =
              statistical_stream_key(sample, (uint64_t)i, population_salt);
          assert(g_backends[backend].insert(filter, inserted_key) == BCF_OK);
          bcrm_insert(&raw_population, inserted_key);
        }
        for (size_t i = 0u; i < population; ++i)
          assert(g_backends[backend].lookup(
              filter, statistical_stream_key(sample, (uint64_t)i,
                                              population_salt)));
        if (backend >= 3) {
          x_snapshot_t stored = {0};
          assert(take_independent_x_snapshot(public_x_table(backend, filter),
                                             &stored));
          for (size_t i = 0u; i < stored.count; ++i)
            x_length_records[stored.records[i].length]++;
          destroy_x_snapshot(&stored);
        }
        size_t begin = query_count * sample / FPR_STREAMS;
        size_t end = query_count * (sample + 1u) / FPR_STREAMS;
        size_t stream_positives = 0u;
        size_t accepted = 0u;
        uint64_t ordinal = begin;
        while (accepted < end - begin) {
          uint64_t query = statistical_stream_key(sample, ordinal++, query_salt);
          uint32_t low_bits = g_backends[backend].cfg.rem_bits - level;
          if ((accepted & 3u) == 0u) {
            const uint32_t m = g_backends[backend].cfg.minibuckets;
            const uint32_t boundary_m[5] = {0u, 1u, m / 2u, m - 2u, m - 1u};
            const uint32_t max_r = (UINT32_C(1) << low_bits) - 1u;
            const uint32_t boundary_r[4] = {0u, 1u, max_r - 1u, max_r};
            uint64_t quotient = query >> low_bits;
            uint64_t domain = (uint64_t)4096u * m;
            uint64_t block = quotient / domain;
            uint32_t front = (uint32_t)((quotient / m) % 4096u);
            size_t targeted = accepted / 4u;
            quotient = block * domain + (uint64_t)front * m +
                       boundary_m[targeted % 5u];
            query = (quotient << low_bits) |
                    boundary_r[(targeted / 5u) % 4u];
          }
          if (bcrm_contains(&raw_population, query))
            continue;
          uint64_t quotient = query >> low_bits;
          uint32_t front = (uint32_t)((quotient /
                                       g_backends[backend].cfg.minibuckets) %
                                      4096u);
          uint32_t spatial = front & 3u;
          uint32_t minibucket = (uint32_t)(quotient %
                                            g_backends[backend].cfg.minibuckets);
          const uint32_t m = g_backends[backend].cfg.minibuckets;
          const uint32_t mini_values[5] = {0u, 1u, m / 2u, m - 2u, m - 1u};
          int minibucket_cohort = -1;
          for (int cohort = 0; cohort < 5; ++cohort)
            if (minibucket == mini_values[cohort])
              minibucket_cohort = cohort;
          const uint32_t remainder =
              (uint32_t)(query & ((UINT64_C(1) << low_bits) - 1u));
          const uint32_t max_r = (UINT32_C(1) << low_bits) - 1u;
          const uint32_t remainder_values[4] = {0u, 1u, max_r - 1u, max_r};
          int remainder_cohort = -1;
          for (int cohort = 0; cohort < 4; ++cohort)
            if (remainder == remainder_values[cohort])
              remainder_cohort = cohort;
          uint32_t first = front / 8u;
          uint32_t last = front % 8u;
          uint32_t b0 = first;
          uint32_t b1 = first / 8u + last * 65u;
          uint32_t topology = b0 == b1 ? 0u : 1u;
          if (backend >= 3)
            bcf_x_test_events_reset();
          bool hit = g_backends[backend].lookup(filter, query);
          if (backend >= 3 && hit) {
            bcf_x_test_events_t events = bcf_x_test_events_get();
            uint32_t matched = 0u;
            for (uint32_t length = 0u; length <= 3u; ++length) {
              x_length_positives[length] += events.query_hit_length[length];
              matched += (uint32_t)events.query_hit_length[length];
            }
            assert(matched == 1u);
          }
          stream_positives += hit;
          spatial_queries[spatial]++;
          spatial_positives[spatial] += hit;
          topology_queries[topology]++;
          topology_positives[topology] += hit;
          if (minibucket_cohort >= 0) {
            minibucket_queries[minibucket_cohort]++;
            minibucket_positives[minibucket_cohort] += hit;
          }
          if (remainder_cohort >= 0) {
            remainder_queries[remainder_cohort]++;
            remainder_positives[remainder_cohort] += hit;
          }
          if (minibucket_cohort >= 0 && remainder_cohort >= 0) {
            joint_queries[topology][minibucket_cohort][remainder_cohort]++;
            joint_positives[topology][minibucket_cohort][remainder_cohort] +=
                hit;
          }
          total_absent_queries++;
          accepted++;
        }
        positives += stream_positives;
        size_t stream_queries = end - begin;
        double ceiling = maximum_fpr[level_index][backend];
        double stream_limit = ceiling + 6.0 * sqrt(ceiling * (1.0 - ceiling) /
                                                   (double)stream_queries);
        assert((double)stream_positives / (double)stream_queries <=
               stream_limit);
        if (sample + 1u == FPR_STREAMS) {
          double localized_ceiling = maximum_fpr[level_index][backend];
          size_t minimum_alias_queries =
              (size_t)ceil(25.0 / localized_ceiling);
          uint32_t alias_fronts[8];
          uint32_t alias_count = 0u;
          for (uint32_t front = 0u; front < 4096u; ++front) {
            uint32_t first = front / 8u;
            uint32_t last = front % 8u;
            if (first == first / 8u + last * 65u)
              alias_fronts[alias_count++] = front;
          }
          assert(alias_count != 0u && alias_count <= 8u);
          uint64_t targeted_ordinal = 0u;
          while (topology_queries[0] < minimum_alias_queries) {
            uint64_t mixed = statistical_key(
                targeted_ordinal,
                query_salt ^ UINT64_C(0x414c494153515259));
            uint32_t front = alias_fronts[targeted_ordinal % alias_count];
            uint32_t low_bits = g_backends[backend].cfg.rem_bits - level;
            uint64_t low_mask = (UINT64_C(1) << low_bits) - 1u;
            uint64_t mini = (mixed >> low_bits) %
                            g_backends[backend].cfg.minibuckets;
            uint64_t block =
                (mixed >> low_bits) /
                ((uint64_t)4096u * g_backends[backend].cfg.minibuckets);
            uint64_t query =
                ((block * ((uint64_t)4096u *
                           g_backends[backend].cfg.minibuckets) +
                  (uint64_t)front * g_backends[backend].cfg.minibuckets + mini)
                 << low_bits) |
                (mixed & low_mask);
            ++targeted_ordinal;
            if (bcrm_contains(&raw_population, query))
              continue;
            if (backend >= 3)
              bcf_x_test_events_reset();
            bool hit = g_backends[backend].lookup(filter, query);
            if (backend >= 3 && hit) {
              bcf_x_test_events_t events = bcf_x_test_events_get();
              uint32_t matched = 0u;
              for (uint32_t length = 0u; length <= 3u; ++length) {
                x_length_positives[length] += events.query_hit_length[length];
                matched += (uint32_t)events.query_hit_length[length];
              }
              assert(matched == 1u);
            }
            topology_queries[0]++;
            topology_positives[0] += hit;
            total_absent_queries++;
          }
        }
        assert(backend_deep_valid(&g_backends[backend], filter));
        bcrm_destroy(&raw_population);
        g_backends[backend].destroy(filter);
      }
      double rate = (double)positives / (double)query_count;
      printf(" fpr=%9.7f (%zu/%zu)\n", rate, positives, query_count);
      assert(minimum_observed >= minimum_fill[level_index][backend]);
      double global_ceiling = maximum_fpr[level_index][backend];
      double global_limit =
          global_ceiling +
          6.0 * sqrt(global_ceiling * (1.0 - global_ceiling) /
                     (double)query_count);
      assert(rate <= global_limit);
      for (uint32_t spatial = 0u; spatial < 4u; ++spatial) {
        assert(spatial_queries[spatial] != 0u);
        double spatial_rate = (double)spatial_positives[spatial] /
                              (double)spatial_queries[spatial];
        double ceiling = maximum_fpr[level_index][backend];
        double limit = ceiling +
                       6.0 * sqrt(ceiling * (1.0 - ceiling) /
                                  (double)spatial_queries[spatial]);
        assert(spatial_rate <= limit);
      }
      for (uint32_t topology = 0u; topology < 2u; ++topology) {
        assert(topology_queries[topology] != 0u);
        double topology_rate = (double)topology_positives[topology] /
                               (double)topology_queries[topology];
        double ceiling = maximum_fpr[level_index][backend];
        double limit = ceiling +
                       6.0 * sqrt(ceiling * (1.0 - ceiling) /
                                  (double)topology_queries[topology]);
        double topology_discrete = 8.0 / (double)topology_queries[topology];
        if (limit < topology_discrete)
          limit = topology_discrete;
        if (topology_rate > limit)
          fprintf(stderr,
                  "topology FPR exceeded: backend=%s level=%u topology=%u "
                  "rate=%g limit=%g n=%zu\n",
                  g_backends[backend].name, level, topology, topology_rate,
                  limit, topology_queries[topology]);
        assert(topology_rate <= limit);
      }
      for (uint32_t cohort = 0u; cohort < 5u; ++cohort) {
        assert(minibucket_queries[cohort] != 0u);
        double ceiling = maximum_fpr[level_index][backend];
        double mini_limit =
            ceiling + 6.0 * sqrt(ceiling * (1.0 - ceiling) /
                                 (double)minibucket_queries[cohort]);
        double mini_rate = (double)minibucket_positives[cohort] /
                           (double)minibucket_queries[cohort];
        if (mini_rate > mini_limit)
          fprintf(stderr,
                  "minibucket FPR exceeded: backend=%s level=%u cohort=%u "
                  "rate=%g limit=%g n=%zu\n",
                  g_backends[backend].name, level, cohort, mini_rate,
                  mini_limit, minibucket_queries[cohort]);
        assert(mini_rate <= mini_limit);
      }
      for (uint32_t cohort = 0u; cohort < 4u; ++cohort) {
        assert(remainder_queries[cohort] != 0u);
        double ceiling = maximum_fpr[level_index][backend];
        double remainder_limit =
            ceiling + 6.0 * sqrt(ceiling * (1.0 - ceiling) /
                                 (double)remainder_queries[cohort]);
        assert((double)remainder_positives[cohort] /
                   (double)remainder_queries[cohort] <=
               remainder_limit);
      }
      /* Only distinct-choice topology has enough independent front buckets
       * for a joint statistical statement. Aliased choices have just eight
       * canonical fronts in this geometry and are covered exhaustively by
       * the truth-table tests plus the aggregate topology cohort above. */
      for (uint32_t topology = 1u; topology < 2u; ++topology)
        for (uint32_t mini = 0u; mini < 5u; ++mini)
          for (uint32_t remainder = 0u; remainder < 4u; ++remainder) {
            assert(joint_queries[topology][mini][remainder] != 0u);
            double ceiling = 4.0 * maximum_fpr[level_index][backend];
            if (ceiling > 1.0)
              ceiling = 1.0;
            double limit =
                ceiling +
                6.0 * sqrt(ceiling * (1.0 - ceiling) /
                           (double)joint_queries[topology][mini][remainder]);
            /* Gaussian tails are too optimistic when a stratum expects much
             * less than one positive. Preserve the six-sigma contract while
             * allowing eight discrete events in that Poisson regime. */
            double discrete_limit =
                8.0 / (double)joint_queries[topology][mini][remainder];
            if (limit < discrete_limit)
              limit = discrete_limit;
            double joint_rate =
                (double)joint_positives[topology][mini][remainder] /
                (double)joint_queries[topology][mini][remainder];
            if (joint_rate > limit)
              fprintf(stderr,
                      "joint FPR exceeded: backend=%s level=%u topology=%u "
                      "mini=%u remainder=%u rate=%g limit=%g n=%zu\n",
                      g_backends[backend].name, level, topology, mini,
                      remainder, joint_rate, limit,
                      joint_queries[topology][mini][remainder]);
            assert(joint_rate <= limit);
          }
      if (backend >= 3) {
        double fixed_ceiling = maximum_fpr[level_index][backend - 3];
        size_t represented_records = 0u;
        for (uint32_t length = 0u; length <= level; ++length) {
          represented_records += x_length_records[length];
          if (x_length_records[length] == 0u)
            assert(x_length_positives[length] == 0u);
          double contribution = (double)x_length_positives[length] /
                                (double)total_absent_queries;
          assert(contribution <= 2.0 * fixed_ceiling /
                                     (double)(UINT32_C(1) << length));
        }
        /* The dynamic policy may legitimately omit a width in a particular
         * natural fill. Exact-width fixtures above cover every width; here we
         * require the classification to account for every stored record. */
        assert(represented_records == population * FPR_STREAMS);
      }
      g_statistical_fpr[level_index][backend] = rate;
    }

    if (level != 0u) {
      /* A fixed profile loses one effective remainder bit per expansion, so
       * its FPR should grow by at most 2^level modulo finite-sample noise.
       * X retains those borrowed bits and should stay near its level-zero
       * rate.  Add a model allowance before the six-sigma sampling bound so
       * the contract detects mechanism regressions without becoming a golden
       * count tied to these particular salts. */
      for (int family = 0; family < 3; ++family) {
        double fixed = g_statistical_fpr[level_index][family];
        double baseline = g_statistical_fpr[0][family];
        double multiplier = (double)(1u << level);
        double expected = multiplier * baseline;
        double variance = fixed * (1.0 - fixed) / (double)query_count +
                          multiplier * multiplier * baseline *
                              (1.0 - baseline) / (double)query_count;
        assert(fixed <= expected * 1.15 + 6.0 * sqrt(variance));

        double x = g_statistical_fpr[level_index][family + 3];
        double x_baseline = g_statistical_fpr[0][family + 3];
        double x_variance =
            x * (1.0 - x) / (double)query_count +
            x_baseline * (1.0 - x_baseline) / (double)query_count;
        assert(x <= x_baseline * 1.15 + 6.0 * sqrt(x_variance));
      }

      /* At expanded levels the X representation is intended to buy at least
       * a twofold reduction in each family's measured FPR. At level zero its
       * policy deliberately selects X0, so it should match the fixed family.
       * Use a five-sigma bound for the sampled Bernoulli difference rather
       * than pretending a finite sample is an exact probability. */
      for (int family = 0; family < 3; ++family) {
        double fixed = g_statistical_fpr[level_index][family];
        double x = g_statistical_fpr[level_index][family + 3];
        double variance = x * (1.0 - x) / (double)query_count +
                          0.25 * fixed * (1.0 - fixed) / (double)query_count;
        assert(x - 0.5 * fixed <= 5.0 * sqrt(variance));
      }
    }
  }
  test_x_exact_width_statistics(query_count);
}

static void check_dense_family_queries(int fixed_backend, void *fixed,
                                       void *dynamic, uint32_t level,
                                       size_t query_count, uint64_t salt,
                                       const bcf_ref_model_t *raw_population,
                                       const char *phase) {
  size_t fixed_positives = 0u, x_positives = 0u;
  uint64_t ordinal = 0u;
  for (size_t accepted = 0u; accepted < query_count;) {
    uint64_t key = statistical_key(ordinal++, salt);
    if (bcrm_contains(raw_population, key))
      continue;
    bool fixed_hit = g_backends[fixed_backend].lookup(fixed, key);
    bool x_hit = g_backends[fixed_backend + 3].lookup(dynamic, key);
    /* Retaining additional hash bits may only remove matches. */
    assert(!x_hit || fixed_hit);
    fixed_positives += fixed_hit;
    x_positives += x_hit;
    accepted++;
  }
  double probability =
      ldexp(1.0, (int)level - (int)g_backends[fixed_backend].cfg.rem_bits);
  double allowance =
      6.0 * sqrt(probability * (1.0 - probability) / (double)query_count);
  double fixed_rate = (double)fixed_positives / (double)query_count;
  double x_rate = (double)x_positives / (double)query_count;
  assert(fixed_rate <= 1.25 * probability + allowance);
  assert(x_rate <= fixed_rate + allowance);
  printf("  dense %-6s level=%u %-5s fixed=%9.7f x=%9.7f\n",
         g_backends[fixed_backend].name, level, phase, fixed_rate, x_rate);
}

static void test_dense_statistical_contracts(size_t query_count,
                                             uint32_t seeds,
                                             uint32_t geometry_fronts,
                                             bool hold_current_geometry) {
  printf("=== BCF dense statistical contracts: probes=%zu seeds=%u ===\n",
         query_count, seeds);
  for (int family = 0; family < 3; ++family) {
    for (uint32_t level = 0u; level <= 3u; ++level) {
      const uint32_t base_fronts =
          hold_current_geometry ? geometry_fronts >> level : geometry_fronts;
      for (uint32_t seed = 0u; seed < seeds; ++seed) {
        uint64_t population_salt = scenario_salt(UINT64_C(0x44454e5345504f50),
                                                 (uint32_t)family, level, seed);
        size_t fixed_failure =
            probe_first_failure(family, base_fronts, level, population_salt);
        size_t x_failure = probe_first_failure(family + 3, base_fronts, level,
                                               population_salt);
        size_t lower_failure =
            fixed_failure < x_failure ? fixed_failure : x_failure;
        /* Stay below the measured placement boundary while retaining enough
         * pressure that every profile exercises overflow storage. */
        size_t population = lower_failure * 9u / 10u;
        assert(population != 0u);
        uint64_t *live = malloc(population * sizeof(*live));
        assert(live != NULL);
        bcf_ref_model_t raw_population;
        bcrm_init(&raw_population, population + 1u);
        void *fixed = create_at_level(family, base_fronts, level);
        void *dynamic = create_at_level(family + 3, base_fronts, level);
        for (size_t i = 0u; i < population; ++i) {
          live[i] = statistical_key((uint64_t)i, population_salt);
          bcrm_insert(&raw_population, live[i]);
          assert(g_backends[family].insert(fixed, live[i]) == BCF_OK);
          assert(g_backends[family + 3].insert(dynamic, live[i]) == BCF_OK);
        }
        assert(backyard_record_count(family, fixed) != 0u ||
               backyard_record_count(family + 3, dynamic) != 0u);
        assert(backend_deep_valid(&g_backends[family], fixed));
        assert(backend_deep_valid(&g_backends[family + 3], dynamic));
        for (size_t i = 0u; i < population; ++i) {
          assert(g_backends[family].lookup(fixed, live[i]));
          assert(g_backends[family + 3].lookup(dynamic, live[i]));
        }
        uint64_t query_salt = scenario_salt(UINT64_C(0x44454e5345515259),
                                            (uint32_t)family, level, seed);
        check_dense_family_queries(family, fixed, dynamic, level, query_count,
                                   query_salt, &raw_population, "fresh");

        for (size_t operation = 0u; operation < 2u * population; ++operation) {
          size_t victim = (operation * 17u + seed) % population;
          assert(g_backends[family].delete_one(fixed, live[victim]) == BCF_OK);
          assert(g_backends[family + 3].delete_one(dynamic, live[victim]) ==
                 BCF_OK);
          assert(bcrm_delete(&raw_population, live[victim]));
          uint64_t replacement = 0u;
          bool found_replacement = false;
          uint64_t replacement_salt = scenario_salt(
              UINT64_C(0x44454e5345414745), (uint32_t)family, level, seed);
          for (size_t attempt = 0u; attempt < 4096u; ++attempt) {
            uint64_t candidate =
                statistical_key(population + operation * 4096u + attempt + 1u,
                                replacement_salt);
            if (bcrm_contains(&raw_population, candidate))
              continue;
            bcf_err_t fixed_result =
                g_backends[family].insert(fixed, candidate);
            if (fixed_result == BCF_ERR_FULL)
              continue;
            assert(fixed_result == BCF_OK);
            bcf_err_t dynamic_result =
                g_backends[family + 3].insert(dynamic, candidate);
            if (dynamic_result == BCF_OK) {
              replacement = candidate;
              found_replacement = true;
              break;
            }
            assert(dynamic_result == BCF_ERR_FULL);
            assert(g_backends[family].delete_one(fixed, candidate) == BCF_OK);
          }
          assert(found_replacement);
          live[victim] = replacement;
          bcrm_insert(&raw_population, replacement);
        }
        assert(g_backends[family].count(fixed) == population);
        assert(g_backends[family + 3].count(dynamic) == population);
        /* Churn may legitimately pull the last overflow record back into a
         * newly available front slot.  The fresh assertions above prove that
         * this fixture exercised both backyards; here the stronger enduring
         * properties are exact population, lookup completeness, and layout
         * validity. */
        assert(backend_deep_valid(&g_backends[family], fixed));
        assert(backend_deep_valid(&g_backends[family + 3], dynamic));
        for (size_t i = 0u; i < population; ++i) {
          assert(g_backends[family].lookup(fixed, live[i]));
          assert(g_backends[family + 3].lookup(dynamic, live[i]));
        }
        check_dense_family_queries(family, fixed, dynamic, level, query_count,
                                   scenario_salt(UINT64_C(0x44454e5341515259),
                                                 (uint32_t)family, level, seed),
                                   &raw_population, "aged");
        g_backends[family + 3].destroy(dynamic);
        g_backends[family].destroy(fixed);
        bcrm_destroy(&raw_population);
        free(live);
      }
    }
  }
}

typedef enum {
  STRUCTURED_SEQUENTIAL,
  STRUCTURED_FIXED_HIGH,
  STRUCTURED_FIXED_LOW,
  STRUCTURED_POWER_NEIGHBOUR,
  STRUCTURED_STRIDE,
  STRUCTURED_FRONT_CLUSTER,
  STRUCTURED_ALIAS_CLUSTER,
  STRUCTURED_STREAM_COUNT
} structured_stream_t;

static uint64_t structured_key(structured_stream_t stream, uint64_t ordinal,
                               bool query, const bcf_config_t *cfg,
                               uint32_t base_fronts, uint32_t level) {
  uint64_t domain = (uint64_t)(base_fronts << level) * cfg->minibuckets;
  uint32_t low_bits = cfg->rem_bits - level;
  uint64_t suffix = query ? UINT64_C(0x9e3779b9) : 0u;
  switch (stream) {
  case STRUCTURED_SEQUENTIAL:
    return ordinal + (query ? UINT64_C(1) << 48u : 0u);
  case STRUCTURED_FIXED_HIGH:
    return UINT64_C(0xa5a5a5a500000000) |
           ((ordinal + suffix) & UINT64_C(0xffffffff));
  case STRUCTURED_FIXED_LOW:
    return ((ordinal + suffix) << 32u) | UINT64_C(0x5a5a5a5a);
  case STRUCTURED_POWER_NEIGHBOUR:
    return (UINT64_C(1) << (ordinal % 63u)) + ordinal / 63u + suffix;
  case STRUCTURED_STRIDE:
    return (ordinal + suffix) * UINT64_C(0x0101010101010101);
  case STRUCTURED_FRONT_CLUSTER: {
    uint64_t front = 3u;
    uint64_t minibucket = ordinal % cfg->minibuckets;
    uint64_t block = ordinal / cfg->minibuckets + (query ? 1024u : 0u);
    return ((block * domain + front * cfg->minibuckets + minibucket)
            << low_bits) |
           (ordinal & ((UINT64_C(1) << low_bits) - 1u));
  }
  case STRUCTURED_ALIAS_CLUSTER: {
    uint64_t canonical =
        ((UINT64_C(5) * cfg->minibuckets + ordinal % cfg->minibuckets)
         << low_bits) |
        (ordinal & ((UINT64_C(1) << low_bits) - 1u));
    uint64_t period = domain << low_bits;
    return canonical + period * (ordinal + (query ? 4096u : 1u));
  }
  default:
    abort();
  }
}

/* Non-uniform fingerprints are outside the paper's FPR premise, but they are
 * valuable adversarial correctness inputs.  Each X filter is populated with
 * exactly the same raw multiset as its fixed-profile counterpart. */
static void test_structured_streams(void) {
  enum { BASE_FRONTS = 64, POPULATION = 48, QUERIES = 512 };
  static const uint32_t levels[] = {0u, 3u};
  for (int family = 0; family < 3; ++family) {
    for (size_t li = 0u; li < sizeof(levels) / sizeof(levels[0]); ++li) {
      uint32_t level = levels[li];
      for (uint32_t stream = 0u; stream < STRUCTURED_STREAM_COUNT; ++stream) {
        void *fixed = create_at_level(family, BASE_FRONTS, level);
        void *dynamic = create_at_level(family + 3, BASE_FRONTS, level);
        uint64_t inserted[POPULATION];
        size_t accepted = 0u;
        for (; accepted < POPULATION; ++accepted) {
          inserted[accepted] = structured_key(
              (structured_stream_t)stream, accepted, false,
              &g_backends[family].cfg, BASE_FRONTS, level);
          bcf_err_t x_status =
              g_backends[family + 3].insert(dynamic, inserted[accepted]);
          assert(x_status == BCF_OK || x_status == BCF_ERR_FULL);
          if (x_status == BCF_ERR_FULL)
            break;
          assert(g_backends[family].insert(fixed, inserted[accepted]) ==
                 BCF_OK);
        }
        assert(accepted >= 8u);
        assert(g_backends[family].count(fixed) == accepted);
        assert(g_backends[family + 3].count(dynamic) == accepted);
        assert(backend_deep_valid(&g_backends[family], fixed));
        assert(backend_deep_valid(&g_backends[family + 3], dynamic));
        for (size_t i = 0u; i < accepted; ++i) {
          assert(g_backends[family].lookup(fixed, inserted[i]));
          assert(g_backends[family + 3].lookup(dynamic, inserted[i]));
        }
        for (size_t i = 0u; i < QUERIES; ++i) {
          uint64_t query = structured_key(
              (structured_stream_t)stream, i + 10000u, true,
              &g_backends[family].cfg, BASE_FRONTS, level);
          bool fixed_hit = g_backends[family].lookup(fixed, query);
          bool x_hit = g_backends[family + 3].lookup(dynamic, query);
          assert(!x_hit || fixed_hit);
        }
        g_backends[family + 3].destroy(dynamic);
        g_backends[family].destroy(fixed);
      }
    }
  }
}

typedef struct {
  uint64_t base;
  size_t copies[3][8];
} generation_histogram_t;

static bool generation_collect_x(uint64_t canonical, uint32_t retained_x,
                                  void *opaque) {
  generation_histogram_t *histogram = opaque;
  assert(canonical >= histogram->base && canonical - histogram->base < 8u &&
         retained_x < 3u);
  ++histogram->copies[retained_x][canonical - histogram->base];
  return true;
}

static bool generation_collect_fixed(uint64_t canonical, void *opaque) {
  return generation_collect_x(canonical, 0u, opaque);
}

static void test_generation_migration(void) {
  const bcf_config_t *profiles[] = {
      &bcf53_config, &bcf36_config, &bcf52t_config};
  for (size_t p = 0u; p < 3u; ++p) {
    bcf_err_t error;
    bcf_filter_t *source = bcf_internal_target_create(profiles[p], 65u, 0u, &error);
    bcf_filter_t *target = bcf_internal_target_create(profiles[p], 65u, 3u, &error);
    assert(source != NULL && target != NULL);
    generation_histogram_t expected = {0}, actual = {0}, unchanged = {0};
    expected.base = actual.base = unchanged.base =
        (uint64_t)profiles[p]->minibuckets << profiles[p]->rem_bits;
    for (size_t i = 0u; i < 64u; ++i) {
      assert(bcf_internal_generation_replay(source, expected.base + i % 8u) == BCF_OK);
      ++expected.copies[0][i % 8u];
    }
    assert(bcf_internal_generation_migrate(source, target) == BCF_OK);
    assert(bcf_filter_enumerate(target, generation_collect_fixed, &actual) == BCF_OK);
    assert(bcf_filter_enumerate(source, generation_collect_fixed, &unchanged) == BCF_OK);
    for (size_t i = 0u; i < 8u; ++i) {
      assert(actual.copies[0][i] == expected.copies[0][i]);
      assert(unchanged.copies[0][i] == expected.copies[0][i]);
    }
    assert(bcf_internal_generation_migrate(target, source) == BCF_ERR_INVALID_PARAM);
    assert(bcf_internal_generation_replay(target, UINT64_MAX) == BCF_ERR_INVALID_PARAM);
    bcf_internal_generation_destroy(target);
    bcf_internal_generation_destroy(source);
  }
  for (unsigned p = BCF_X_PROFILE_53; p <= BCF_X_PROFILE_52T; ++p) {
    bcf_x_table_t *source = bcf_x_table_create((bcf_x_profile_t)p, 65u, 2u);
    bcf_x_table_t *target = bcf_x_table_create((bcf_x_profile_t)p, 65u, 3u);
    assert(source != NULL && target != NULL);
    generation_histogram_t expected = {0}, actual = {0}, unchanged = {0};
    bcf_x_geometry_t geometry;
    assert(bcf_x_geometry((bcf_x_profile_t)p, &geometry));
    expected.base = actual.base = unchanged.base =
        (uint64_t)geometry.minibuckets << geometry.base_remainder_bits;
    for (uint32_t i = 0u; i < 48u; ++i) {
      /* Ordered pairs avoid assuming arbitrary exact-tag placement can always
       * displace just one differently sized record from a packed front. */
      bcf_err_t inserted = bcf_x_table_insert(source, expected.base + i / 8u, i % 3u);
      if (inserted != BCF_OK)
        fprintf(stderr, "migration fixture profile=%u item=%u error=%d\n",
                p, i, (int)inserted);
      assert(inserted == BCF_OK);
      ++expected.copies[i % 3u][i / 8u];
    }
    assert(bcf_x_table_migrate(source, target) == BCF_OK);
    assert(bcf_x_table_enumerate(target, generation_collect_x, &actual) == BCF_OK);
    assert(bcf_x_table_enumerate(source, generation_collect_x, &unchanged) == BCF_OK);
    for (size_t x = 0u; x < 3u; ++x)
      for (size_t i = 0u; i < 8u; ++i) {
        assert(actual.copies[x][i] == expected.copies[x][i]);
        assert(unchanged.copies[x][i] == expected.copies[x][i]);
      }
    assert(bcf_x_table_migrate(target, source) == BCF_ERR_INVALID_PARAM);
    bcf_x_table_destroy(target);
    bcf_x_table_destroy(source);
  }
}

static void test_fixed_generation_plan(void) {
  const bcf_config_t *profiles[] = {
      &bcf53_config, &bcf36_config, &bcf52t_config};
  const size_t fronts[] = {1u, 7u, 8u, 9u, 63u, 64u, 65u};
  for (size_t p = 0; p < sizeof(profiles) / sizeof(profiles[0]); ++p) {
    for (size_t n = 0; n < sizeof(fronts) / sizeof(fronts[0]); ++n) {
      bcf_filter_t plan;
      assert(bcf_internal_configured_plan(profiles[p], fronts[n], &plan) ==
             BCF_OK);
      assert(plan.front_buckets == NULL && plan.back_buckets == NULL);
      bcf_filter_t *actual =
          bcf_internal_configured_create(profiles[p], fronts[n]);
      assert(actual != NULL);
      bcf_crumb_geometry_t crumb_geometry;
      assert(bcf_crumb_geometry_for_front_count(
          profiles[p]->front_back_ratio, fronts[n], &crumb_geometry));
      assert(plan.nb == crumb_geometry.nominal_back_buckets);
      assert(plan.num_back_buckets == crumb_geometry.allocated_back_buckets);
      assert(plan.num_front_buckets == actual->num_front_buckets);
      assert(plan.num_back_buckets == actual->num_back_buckets);
      assert(plan.front_allocation_bytes == actual->front_allocation_bytes);
      assert(plan.back_allocation_bytes == actual->back_allocation_bytes);
      assert(plan.front_allocation_bytes % 64u == 0u);
      assert(plan.back_allocation_bytes % 64u == 0u);
      bcf_internal_configured_destroy(actual);
      assert(bcf_internal_configured_plan(profiles[p], 0u, &plan) ==
             BCF_ERR_INVALID_PARAM);
      assert(plan.num_front_buckets == 0u && plan.num_back_buckets == 0u);
      assert(plan.front_allocation_bytes == 0u && plan.back_allocation_bytes == 0u);
    }
  }
}

/* Mutation controls deliberately execute one narrow, named property.  The
 * mutation driver requires an assertion failure from this selected check; an
 * unrelated failure elsewhere in the aggregate differential suite does not
 * count as sensitivity evidence. */
static const char *g_active_mutation_property;

/* A native mutation is credited only when this exact, designated property
 * fails. Ordinary assertions remain setup/safety checks and deliberately do
 * not emit this marker. */
static void mutation_property_require(const char *property, bool condition) {
  /* A selected property uses a shared focused fixture.  Checks belonging to
   * another named property must not turn an incidental failure into credit for
   * this one; the ordinary full suite still evaluates every assertion. */
  if (g_active_mutation_property != NULL &&
      strcmp(g_active_mutation_property, property) != 0)
    return;
  if (!condition && g_active_mutation_property != NULL) {
    fprintf(stderr, "MUTATION PROPERTY FAIL: %s\n", property);
    fflush(stderr);
  }
  assert(condition);
}

static bool mutation_property_known(const char *property) {
  return property != NULL &&
         (!strcmp(property, "x_crumb_choice") ||
          !strcmp(property, "x_extension_matching") ||
          !strcmp(property, "x_promotion_minimum") ||
          !strcmp(property, "fixed_promotion_minimum") ||
          !strcmp(property, "x_insert_rollback") ||
          !strcmp(property, "x_second_backyard_lookup") ||
          !strcmp(property, "fixed_equal_load_layout") ||
          !strcmp(property, "fixed_prefix_generic") ||
          !strcmp(property, "fixed_prefix_bcf53") ||
          !strcmp(property, "fixed_prefix_bcf36") ||
          !strcmp(property, "x_shift_preservation") ||
          !strcmp(property, "x_batch_result_mask") ||
          !strcmp(property, "fixed-packed-backyard-matches") ||
          !strcmp(property, "fixed_merge_multiplicity"));
}

static int run_mutation_property(const char *property) {
  if (!mutation_property_known(property))
    return 2;

  g_active_mutation_property = property;
  init_backends();
  if (strcmp(property, "x_crumb_choice") == 0) {
    test_variable_x_repeated_expansion();
  } else if (strcmp(property, "x_extension_matching") == 0) {
    test_variable_x_foundation();
  } else if (strcmp(property, "x_promotion_minimum") == 0) {
    test_variable_x_repeated_normalization();
  } else if (strcmp(property, "fixed_promotion_minimum") == 0) {
    test_fixed_orchestration_equivalence();
  } else if (strcmp(property, "x_insert_rollback") == 0) {
    test_variable_x_dynamic_policy_and_promotion();
  } else if (strcmp(property, "x_second_backyard_lookup") == 0) {
    test_one_front_addressable_capacity();
  } else if (strcmp(property, "fixed_equal_load_layout") == 0) {
    test_fixed_orchestration_equivalence();
  } else if (strcmp(property, "fixed_prefix_generic") == 0) {
    test_fixed_prefix_mutation_contract(&bcf53_config, true, property);
    test_fixed_prefix_mutation_contract(&bcf36_config, true, property);
  } else if (strcmp(property, "fixed_prefix_bcf53") == 0) {
    test_fixed_prefix_mutation_contract(&bcf53_config, false, property);
  } else if (strcmp(property, "fixed_prefix_bcf36") == 0) {
    test_fixed_prefix_mutation_contract(&bcf36_config, false, property);
  } else if (strcmp(property, "x_shift_preservation") == 0) {
    test_variable_x_shift_preservation();
  } else if (strcmp(property, "x_batch_result_mask") == 0) {
    test_parameterized_batch_state_equivalence();
  } else if (strcmp(property, "fixed_merge_multiplicity") == 0) {
    test_fixed_merge_modes_and_failures();
    test_fixed_dense_ordered_merge();
  } else if (strcmp(property, "fixed-packed-backyard-matches") == 0) {
    uint8_t probe[64] = {0};
    uint64_t ignored;
    if (!bcf_runtime_dispatch_select_for_benchmark(2) ||
        !bcf_test_fixed_backyard_matches(probe, false, 0u, &ignored)) {
      fputs("SKIP: packed match property requires AVX-512BW/BMI2\n", stderr);
      for (int backend = 0; backend < NUM_BACKENDS; ++backend)
        g_backends[backend].destroy(g_backends[backend].bf);
      return 2;
    }
    test_fixed_packed_backyard_match_bitmap();
  }

  for (int backend = 0; backend < NUM_BACKENDS; ++backend)
    g_backends[backend].destroy(g_backends[backend].bf);
  printf("MUTATION PROPERTY PASS: %s\n", property);
  return 0;
}

/* Deliberately fail an unrelated assertion after the same property-selection
 * setup. The mutation driver must reject this as an unmarked failure. */
static int run_mutation_property_negative_control(const char *property) {
  if (!mutation_property_known(property))
    return 2;
  g_active_mutation_property = property;
  init_backends();
  assert(!"deliberate unmarked mutation-property negative control");
  return 1;
}

typedef enum {
  HISTORY_FULL,     /* Standalone run, including common regressions. */
  HISTORY_SEEDED,   /* Same seed-dependent checks and post-history transforms. */
  HISTORY_SANITIZER,
  HISTORY_FUZZ
} history_mode_t;

static uint64_t history_rng(uint64_t seed) {
  return seed * 0x2545F4914F6CDD1DULL + 0xC0FFEE;
}

/* These histories create private filters and derive their inputs solely
 * from the seed. Their lengths are independent of the differential run. */
static void run_seed_oracles(uint64_t seed) {
  fprintf(stderr, "BCF mutation oracles: seed=%llu\n", (unsigned long long)seed);
  g_rng = history_rng(seed);
  test_variable_x_independent_mutation_oracle();
  test_expanded_random_churn();
  test_fixed_exact_mutation_histories();
  assert(g_rng == history_rng(seed));
}

static int run_history(long n_ops, uint64_t seed, history_mode_t mode,
                       bool include_oracles);

static int run_seed_pair(bool large, bool shared_oracles) {
  const long operations = large ? 250000 : 30000;
  /* Only seed zero belongs exclusively to the short pair. */
  int result = run_history(operations, large ? 42u : 0u, HISTORY_SEEDED,
                           !large || !shared_oracles);
  if (result != 0)
    return result;
  return run_history(operations, UINT64_C(11400714819323198485), HISTORY_SEEDED,
                     !shared_oracles);
}

static void run_boundary_statistics(size_t queries, uint32_t seeds) {
  for (uint32_t fronts = 63u; fronts <= 65u; ++fronts)
    test_dense_statistical_contracts(queries, seeds, fronts, false);
}

int main(int argc, char **argv) {
  if (argc == 3 && strcmp(argv[1], "--mutation-property") == 0)
    return run_mutation_property(argv[2]);
  if (argc == 3 &&
      strcmp(argv[1], "--mutation-property-negative-control") == 0)
    return run_mutation_property_negative_control(argv[2]);
  test_fixed_generation_plan();
  test_generation_migration();
  if ((argc == 2 || argc == 3) &&
      strcmp(argv[1], "--sanitizer-core") == 0) {
    bool run_fixed = argc == 2 || strcmp(argv[2], "fixed") == 0;
    bool run_x = argc == 2 || strcmp(argv[2], "x") == 0;
    bool run_api = argc == 2 || strcmp(argv[2], "api") == 0;
    if (!run_fixed && !run_x && !run_api) {
      fprintf(stderr, "Usage: %s --sanitizer-core [fixed|x|api]\n", argv[0]);
      return 2;
    }
    init_backends();
    test_direct_decode_equivalence();
    if (run_fixed) {
      test_reference_model_against_linear_oracle();
      test_crumb_mapping();
      test_metadata_view_exhaustive();
      test_published_metadata_descriptors();
      test_bcf36_fixed_metadata_selection();
      test_public_validation_rejects_corruption();
      test_fixed_backyard_terminal_queries();
      test_fixed_packed_backyard_match_bitmap();
      test_fixed_avx512_selected_backyard_shift();
      test_fixed_vector_partial_payload_selection();
      test_fixed_partial_insert_bytes();
      test_fixed_backyard_insertion();
      test_fixed_avx512_front_replacement_bytes();
      test_bcf52t_partial_insert_bytes();
      test_bcf52t_partial_payload_selection();
      test_bcf53_avx512bw_without_vbmi_promotion();
      test_fixed_lookup_trace_accounting();
      test_fixed_aliased_promotion();
      test_fixed_bounded_promotion();
      test_fixed_promotion_destination_separator();
      test_fixed_independent_mutation_oracle();
      test_arbitrary_front_bucket_reduction();
      test_fixed_orchestration_equivalence();
      test_fixed_full_front_pruning_boundary();
    }
    if (run_x) {
      test_variable_x_foundation();
      test_variable_width_x_buckets();
      test_variable_x_metadata_extent_differential();
      test_variable_x_staged_mutation_equivalence();
      test_variable_x_private_delete_image();
      test_variable_x_private_fitted_encoding();
      test_variable_x_packed_prefix_validation();
      test_variable_x_batch_predicates();
      test_variable_x_exhaustive_truth_table();
      test_variable_x_mixed_tiny_refinement();
      test_variable_x_tied_width_placement();
      test_variable_x_tied_width_normalization();
      test_variable_x_prepared_physical_fit();
      test_variable_x_full_budget_tied_normalization_oracle();
      test_variable_x_fused_front_verdict();
      test_variable_x_bounded_promotion();
      test_variable_x_guaranteed_width_promotion();
      test_variable_x_independent_mutation_oracle();
      test_public_x_validation_rejects_corruption();
      test_x_validation_level_matrix();
      test_x_cross_bucket_deletion();
    }
    if (run_api) {
      test_public_contracts();
      test_public_merge_error_propagation();
      test_public_x_expand_error_propagation();
      test_x_insert_front_images();
      test_grouped_batch_insert();
      test_parameterized_batch_state_equivalence();
      test_public_boundaries_batches_and_enumeration();
      test_public_metrics();
      test_read_only_api_frames();
      test_exact_canonical_reset();
      test_bucket_region_alignment();
      test_fixed_forced_query_dispatch();
    }
    for (int backend = 0; backend < NUM_BACKENDS; ++backend)
      g_backends[backend].destroy(g_backends[backend].bf);
    return 0;
  }
  if (argc == 2 && strcmp(argv[1], "--sanitizer-layout") == 0) {
    init_backends();
    test_crumb_mapping();
    test_metadata_view_exhaustive();
    test_published_metadata_descriptors();
    test_bcf36_fixed_metadata_selection();
    test_fixed_independent_mutation_oracle();
    test_arbitrary_front_bucket_reduction();
    test_variable_width_x_buckets();
    test_variable_x_metadata_extent_differential();
    test_variable_x_staged_mutation_equivalence();
    test_variable_x_private_delete_image();
    test_variable_x_private_fitted_encoding();
    test_variable_x_packed_prefix_validation();
    test_variable_x_mixed_tiny_refinement();
    test_variable_x_tied_width_placement();
    test_variable_x_tied_width_normalization();
    test_variable_x_prepared_physical_fit();
    test_variable_x_full_budget_tied_normalization_oracle();
    test_public_validation_rejects_corruption();
    test_public_x_validation_rejects_corruption();
    for (int backend = 0; backend < NUM_BACKENDS; ++backend)
      g_backends[backend].destroy(g_backends[backend].bf);
    return 0;
  }
  if ((argc == 2 || argc == 3) &&
      strcmp(argv[1], "--sanitizer-transforms") == 0) {
    bool run_x = argc == 2 || strcmp(argv[2], "x") == 0;
    bool run_fixed = argc == 2 || strcmp(argv[2], "fixed") == 0;
    if (!run_x && !run_fixed) {
      fprintf(stderr, "Usage: %s --sanitizer-transforms [x|fixed]\n",
              argv[0]);
      return 2;
    }
    init_backends();
    if (run_x) {
      test_variable_x_whole_filter();
      test_variable_x_repeated_expansion();
      test_variable_x_physical_backyard_expansion();
      test_variable_x_dynamic_whole_filter();
      test_variable_x_enumeration_and_merge();
      test_shared_mixed_expansion_epochs();
      test_variable_x_full_is_transactional();
      test_variable_x_insert_images();
      test_variable_x_dynamic_policy_and_promotion();
      test_variable_x_guaranteed_width_promotion();
      test_variable_x_normalization_swap();
      test_variable_x_normalization_topology_matrix();
      test_variable_x_independent_fit_policy();
      test_variable_x_choice_specific_coverage();
      test_variable_x_aged_policy_optimality();
    }
    if (run_fixed) {
      test_fixed_merge_modes_and_failures();
      test_parameterized_fixed_merge_modes();
      test_managed_direct_front_replay_fallback();
      test_adversarial_shared_backyard_merges();
      test_merge_across_levels_and_epochs();
      test_exact_self_merge();
      test_dense_expansion_transactions();
      test_natural_infeasible_merges();
      test_all_level_exact_lifecycle();
    }
    for (int backend = 0; backend < NUM_BACKENDS; ++backend)
      g_backends[backend].destroy(g_backends[backend].bf);
    return 0;
  }
#ifdef DRAUGR_BCF_FAULT_ALLOC
  if (argc == 2 && (strcmp(argv[1], "--fault-alloc") == 0 ||
                    strcmp(argv[1], "--sanitizer-fault") == 0)) {
    init_backends();
    test_allocation_failure_atomicity();
    test_fixed_dense_ordered_merge();
    for (int backend = 0; backend < NUM_BACKENDS; ++backend)
      g_backends[backend].destroy(g_backends[backend].bf);
    return 0;
  }
#endif
  if (argc == 3 && !strcmp(argv[1], "--seed-oracles")) {
    uint64_t seed;
    if (!parse_u64(argv[2], &seed))
      return 2;
    init_backends();
    run_seed_oracles(seed);
    for (int i = 0; i < NUM_BACKENDS; ++i)
      g_backends[i].destroy(g_backends[i].bf);
    return 0;
  }
  /* CTest supplies the repeated seeds as fixtures. Standalone commands
   * always include their own oracles unless explicitly told otherwise. */
  if (argc == 2 && !strcmp(argv[1], "--shared-oracles"))
    return run_history(20000, 42u, HISTORY_FULL, false);
  if (argc == 2 || (argc == 3 && !strcmp(argv[2], "--shared-oracles"))) {
    if (!strcmp(argv[1], "--differential-fast"))
      return run_seed_pair(false, argc == 3);
    if (!strcmp(argv[1], "--differential-large"))
      return run_seed_pair(true, argc == 3);
  }
  if (argc == 2 && strcmp(argv[1], "--statistics-suite") == 0) {
    init_backends();
    test_statistical_contracts(4000000u, 8u);
    test_dense_statistical_contracts(250000u, 4u, 512u, true);
    run_boundary_statistics(250000u, 2u);
    for (int i = 0; i < NUM_BACKENDS; ++i)
      g_backends[i].destroy(g_backends[i].bf);
    return 0;
  }
  if (argc == 2 && strcmp(argv[1], "--boundary-churn") == 0) {
    init_backends();
    for (uint32_t fronts = 63u; fronts <= 65u; ++fronts) {
      fprintf(stderr, "BCF boundary churn: fronts=%u\n", fronts);
      test_high_load_churn(2u, 2u, fronts, 0u);
    }
    for (int i = 0; i < NUM_BACKENDS; ++i)
      g_backends[i].destroy(g_backends[i].bf);
    return 0;
  }
  bool sanitizer_differential = false;
  bool fuzz_differential = false;
  if (argc >= 2 && (strcmp(argv[1], "--sanitizer-differential") == 0 ||
                    strcmp(argv[1], "--fuzz-differential") == 0)) {
    sanitizer_differential = strcmp(argv[1], "--sanitizer-differential") == 0;
    fuzz_differential = !sanitizer_differential;
    --argc;
    ++argv;
  }
  if (argc == 2 && strcmp(argv[1], "--solver") == 0) {
    test_merge_assignment_solver(true);
    return 0;
  }
  const bool properties = argc == 2 && !strcmp(argv[1], "--transform-properties");
  const bool portable = argc == 2 && !strcmp(argv[1], "--portable-extended");
  const bool transforms = properties || portable ||
                          (argc == 2 && !strcmp(argv[1], "--transform-suite"));
  const bool dense = argc == 2 && strcmp(argv[1], "--dense-transforms") == 0;
  const bool deep = argc == 2 && strcmp(argv[1], "--deep-fixed") == 0;
  const bool structured = argc == 2 && !strcmp(argv[1], "--structured-streams");
  if (transforms || dense || deep || structured) {
    init_backends();
    if (properties || structured)
      test_structured_streams();
    if (transforms || dense) {
      test_dense_expansion_transactions();
      test_natural_infeasible_merges();
    }
    if (transforms || deep) {
      test_scenario_stream_separation();
      test_deep_fixed_query_semantics();
    }
    if (properties)
      test_merge_assignment_solver(true);
    if (portable) {
      test_dense_statistical_contracts(100000u, 2u, 512u, true);
      test_high_load_churn(3u, 2u, 64u, 0u);
    }
    for (int backend = 0; backend < NUM_BACKENDS; ++backend)
      g_backends[backend].destroy(g_backends[backend].bf);
    return 0;
  }
  if (argc >= 2 && strcmp(argv[1], "--dense-statistics") == 0) {
    uint64_t queries = 250000u, seeds = 4u;
    if (argc > 4 || (argc >= 3 && !parse_u64(argv[2], &queries)) ||
        (argc >= 4 && !parse_u64(argv[3], &seeds)) || queries < 10000u ||
        queries > 100000000u || seeds == 0u || seeds > 16u) {
      fprintf(stderr,
              "Usage: %s --dense-statistics [queries:10000..100000000] "
              "[fill-seeds:1..16]\n",
              argv[0]);
      return 2;
    }
    init_backends();
    test_dense_statistical_contracts((size_t)queries, (uint32_t)seeds, 512u,
                                     true);
    for (int backend = 0; backend < NUM_BACKENDS; ++backend)
      g_backends[backend].destroy(g_backends[backend].bf);
    return 0;
  }
  if (argc >= 2 && strcmp(argv[1], "--boundary-statistics") == 0) {
    uint64_t queries = 250000u, seeds = 2u;
    if (argc > 4 || (argc >= 3 && !parse_u64(argv[2], &queries)) ||
        (argc >= 4 && !parse_u64(argv[3], &seeds)) || queries < 10000u ||
        queries > 100000000u || seeds == 0u || seeds > 16u) {
      fprintf(stderr,
              "Usage: %s --boundary-statistics [queries:10000..100000000] "
              "[seeds:1..16]\n",
              argv[0]);
      return 2;
    }
    init_backends();
    run_boundary_statistics((size_t)queries, (uint32_t)seeds);
    for (int backend = 0; backend < NUM_BACKENDS; ++backend)
      g_backends[backend].destroy(g_backends[backend].bf);
    return 0;
  }
  if (argc >= 2 && strcmp(argv[1], "--churn") == 0) {
    uint64_t factor = 10u, seeds = 4u, fronts = 128u, first = 0u;
    if (argc > 6 || (argc >= 3 && !parse_u64(argv[2], &factor)) ||
        (argc >= 4 && !parse_u64(argv[3], &seeds)) || factor == 0u ||
        (argc >= 5 && !parse_u64(argv[4], &fronts)) || factor > 50u ||
        (argc >= 6 && !parse_u64(argv[5], &first)) || first > 15u ||
        seeds > 16u - first ||
        seeds == 0u || fronts < 1u || fronts > 4096u) {
      fprintf(stderr,
              "Usage: %s --churn [slot-cycles:1..50] [seeds:1..16] "
              "[base-fronts:1..4096] [first-seed:0..15]\n",
              argv[0]);
      return 2;
    }
    init_backends();
    test_high_load_churn((uint32_t)factor, (uint32_t)seeds, (uint32_t)fronts,
                         (uint32_t)first);
    for (int backend = 0; backend < NUM_BACKENDS; ++backend)
      g_backends[backend].destroy(g_backends[backend].bf);
    return 0;
  }
  if (argc >= 2 && strcmp(argv[1], "--statistics") == 0) {
    uint64_t queries = 1000000u, seeds = 8u;
    if (argc > 4 || (argc >= 3 && !parse_u64(argv[2], &queries)) ||
        (argc >= 4 && !parse_u64(argv[3], &seeds)) || queries < 10000u ||
        queries > 100000000u || seeds == 0u || seeds > 64u) {
      fprintf(stderr,
              "Usage: %s --statistics [queries:10000..100000000] "
              "[fill-seeds:1..64]\n",
              argv[0]);
      return 2;
    }
    init_backends();
    test_statistical_contracts((size_t)queries, (uint32_t)seeds);
    for (int backend = 0; backend < NUM_BACKENDS; ++backend)
      g_backends[backend].destroy(g_backends[backend].bf);
    return 0;
  }
  uint64_t parsed_ops = 20000, seed = 42;
  if (argc > 3 || (argc >= 2 && !parse_u64(argv[1], &parsed_ops)) ||
      (argc >= 3 && !parse_u64(argv[2], &seed)) || parsed_ops == 0 ||
      parsed_ops > 10000000) {
    fprintf(stderr, "Usage: %s [operations:1..10000000] [seed]\n", argv[0]);
    return 2;
  }
  return run_history((long)parsed_ops, seed,
                     fuzz_differential ? HISTORY_FUZZ :
                     sanitizer_differential ? HISTORY_SANITIZER : HISTORY_FULL,
                     !fuzz_differential && !sanitizer_differential);
}

static int run_history(long n_ops, uint64_t seed, history_mode_t mode,
                       bool include_oracles) {
  const bool fuzz_differential = mode == HISTORY_FUZZ;
  const bool full_history = mode == HISTORY_FULL || mode == HISTORY_SEEDED;
  fprintf(stderr, "BCF history: operations=%ld seed=%llu\n", n_ops,
          (unsigned long long)seed);
  g_rng = history_rng(seed);

  init_backends();
  if (mode == HISTORY_FULL) {
    test_direct_decode_equivalence();
    test_reference_model_against_linear_oracle();
    test_scenario_stream_separation();
    test_meta_insert_remove_differential();
    test_crumb_mapping();
    test_crumb_geometry_accounting();
    test_one_front_addressable_capacity();
    test_metadata_view_exhaustive();
    test_published_metadata_descriptors();
    test_bcf36_fixed_metadata_selection();
    test_public_validation_rejects_corruption();
    test_fixed_backyard_terminal_queries();
    test_fixed_packed_backyard_match_bitmap();
    test_fixed_avx512_selected_backyard_shift();
    test_fixed_vector_partial_payload_selection();
    test_fixed_partial_insert_bytes();
    test_fixed_backyard_insertion();
    test_fixed_avx512_front_replacement_bytes();
    test_bcf52t_partial_insert_bytes();
    test_bcf52t_partial_payload_selection();
    test_bcf53_avx512bw_without_vbmi_promotion();
    test_fixed_lookup_trace_accounting();
    test_fixed_aliased_promotion();
    test_fixed_bounded_promotion();
    test_fixed_promotion_destination_separator();
    test_fixed_independent_mutation_oracle();
    test_arbitrary_front_bucket_reduction();
    test_fixed_orchestration_equivalence();
    test_variable_x_foundation();
    test_variable_width_x_buckets();
    test_variable_x_metadata_extent_differential();
    test_variable_x_staged_mutation_equivalence();
    test_variable_x_private_delete_image();
    test_variable_x_private_fitted_encoding();
    test_variable_x_packed_prefix_validation();
    test_variable_x_mixed_tiny_refinement();
    test_variable_x_tied_width_placement();
    test_variable_x_tied_width_normalization();
    test_variable_x_prepared_physical_fit();
    test_variable_x_full_budget_tied_normalization_oracle();
    test_variable_x_whole_filter();
    test_variable_x_batch_predicates();
    test_variable_x_exhaustive_truth_table();
    test_variable_x_non_power_front_lookup();
    test_variable_x_repeated_expansion();
    test_variable_x_physical_backyard_expansion();
    test_variable_x_dynamic_whole_filter();
    test_variable_x_enumeration_and_merge();
    test_public_variable_x_variants();
    test_shared_mixed_expansion_epochs();
    test_variable_x_full_is_transactional();
    test_variable_x_insert_images();
    test_variable_x_dynamic_policy_and_promotion();
    test_variable_x_bounded_promotion();
    test_variable_x_guaranteed_width_promotion();
    test_variable_x_normalization_swap();
    test_variable_x_normalization_topology_matrix();
    test_variable_x_fused_front_verdict();
    test_variable_x_independent_fit_policy();
    test_variable_x_choice_specific_coverage();
    test_variable_x_aged_policy_optimality();
    test_variable_x_expected_state_sensitivity();
    test_x_backyard_inverse();
    test_public_x_validation_rejects_corruption();
    test_x_validation_level_matrix();
    test_x_cross_bucket_deletion();
    test_public_merge_error_propagation();
    test_public_x_expand_error_propagation();
    test_public_alias_multiplicity();
    test_public_contracts();
    test_public_full_insert_is_transactional();
    test_x_insert_front_images();
    test_grouped_batch_insert();
    test_parameterized_batch_state_equivalence();
    test_public_boundaries_batches_and_enumeration();
    test_public_metrics();
    test_read_only_api_frames();
    test_exact_canonical_reset();
    test_bucket_region_alignment();
    test_fixed_forced_query_dispatch();
    test_merge_assignment_solver(false);
    test_expand_reinsert_error_propagation();
    test_fixed_merge_modes_and_failures();
    test_parameterized_fixed_merge_modes();
    test_managed_direct_front_replay_fallback();
    test_adversarial_shared_backyard_merges();
    test_merge_across_levels_and_epochs();
    test_fixed_full_front_pruning_boundary();
    test_exact_self_merge();
    test_all_level_exact_lifecycle();
#ifdef DRAUGR_BCF_FAULT_ALLOC
    test_allocation_failure_atomicity();
#endif
  }
  if (include_oracles)
    run_seed_oracles(seed);
  for (int i = 0; i < NUM_BACKENDS; i++) {
    assert(g_backends[i].bf);
    bcrm_init(&g_models[i], 512);
  }

  printf("=== BCF cross-backend differential: ops=%ld seed=%llu "
         "(%s/%s/%s + %s/%s/%s nf=%u) ===\n",
         n_ops, (unsigned long long)seed, g_backends[0].name,
         g_backends[1].name, g_backends[2].name, g_backends[3].name,
         g_backends[4].name, g_backends[5].name, g_backends[0].nf);

  int failures = 0;
  /* Long fuzz campaigns retain the per-operation canonical model and count
   * checks, but amortize exhaustive enumeration and structural validation.
   * The ordinary differential test remains deliberately stricter. */
  size_t ckpt_interval = fuzz_differential ? 4096u : 64u;

  /* Shared live-set of raw keys. Successful operations are compared across
   * every layout. A BCF may legitimately become locally infeasible before a
   * different geometry at the same global count: front overflow has only two
   * backyard choices, and X layouts have different bucket capacities. Treat
   * such an insert as an all-backend transaction: remove each successful peer
   * insertion and leave the shared live set unchanged. This preserves the
   * sound precondition for later cross-backend delete and lookup checks.
   * Verdicts for non-live keys are not compared because raw-key collisions
   * legitimately differ by layout. */
  oracle_t live;
  oracle_init(&live);
  const size_t CROSS_CAP = 2500;
  size_t deletes_done = 0;

  for (long op = 0; op < n_ops && failures == 0; op++) {
    uint32_t act = rnd_below(100u);
    uint64_t key;

    if (act < 55 && live.total < CROSS_CAP) { /* insert, including duplicates */
      if (act < 12 && oracle_pick_live(&live, &key)) {
        /* Duplicate-heavy operations exercise multiplicity and equal-(m,r)
         * insertion paths. */
      } else {
        key = rnd();
        if (oracle_count_key(&live, key) != 0)
          continue;
      }
      bcf_err_t rc[NUM_BACKENDS];
      for (int i = 0; i < NUM_BACKENDS; i++) {
        rc[i] = g_backends[i].insert(g_backends[i].bf, key);
        if (rc[i] == BCF_OK)
          bcrm_insert(&g_models[i],
                      canonical_of(&g_backends[i].cfg, g_backends[i].nf, key));
      }
      bool all_inserted = true;
      for (int i = 0; i < NUM_BACKENDS; ++i) {
        if (rc[i] == BCF_OK)
          continue;
        if (rc[i] != BCF_ERR_FULL) {
          fprintf(stderr, "[DIFF-INSERT] %s rc=%d op=%ld\n",
                  g_backends[i].name, (int)rc[i], op);
          failures++;
        }
        all_inserted = false;
      }
      if (!all_inserted) {
        for (int i = 0; i < NUM_BACKENDS; ++i) {
          if (rc[i] != BCF_OK)
            continue;
          if (g_backends[i].delete_one(g_backends[i].bf, key) != BCF_OK ||
              !bcrm_delete(&g_models[i],
                           canonical_of(&g_backends[i].cfg,
                                        g_backends[i].nf, key))) {
            fprintf(stderr, "[DIFF-INSERT-ROLLBACK] %s op=%ld\n",
                    g_backends[i].name, op);
            failures++;
          }
        }
      } else {
        oracle_insert(&live, key);
      }

    } else if (act < 80 || live.total >= CROSS_CAP) {
      /* delete: live keys only (sound parity). When the cap is
       * reached this branch also runs for what would have been
       * insert ops, keeping the stream within capacity forever. */
      uint64_t victim;
      if (!oracle_pick_live(&live, &victim))
        continue;
      bcf_err_t rc[NUM_BACKENDS];
      for (int i = 0; i < NUM_BACKENDS; i++) {
        rc[i] = g_backends[i].delete_one(g_backends[i].bf, victim);
        bcrm_delete(&g_models[i],
                    canonical_of(&g_backends[i].cfg, g_backends[i].nf, victim));
      }
      bool removed = oracle_delete(&live, victim);
      for (int i = 0; i < NUM_BACKENDS; i++) {
        if (rc[i] != BCF_OK) {
          fprintf(stderr,
                  "[DIFF-DELETE] %s rc=%d for live key "
                  "%016llx op=%ld\n",
                  g_backends[i].name, (int)rc[i], (unsigned long long)victim,
                  op);
          failures++;
          break;
        }
      }
      assert(removed);
      deletes_done++;

    } else { /* probes: live keys must hit; canonically absent keys must miss */
      uint64_t k;
      if (act < 90 && oracle_pick_live(&live, &k)) {
        for (int i = 0; i < NUM_BACKENDS; i++) {
          if (!g_backends[i].lookup(g_backends[i].bf, k) ||
              (!fuzz_differential && !trace_matches_lookup(&g_backends[i], k))) {
            fprintf(stderr,
                    "[DIFF-FN] %s missed live key "
                    "%016llx op=%ld\n",
                    g_backends[i].name, (unsigned long long)k, op);
            failures++;
            break;
          }
        }
      } else {
        unsigned tries = 0;
        do {
          key = rnd();
        } while (!absent_from_every_canonical_model(key) && ++tries < 1000);
        if (tries == 1000)
          continue;
        for (int i = 0; i < NUM_BACKENDS; i++) {
          size_t before = g_backends[i].count(g_backends[i].bf);
          if (g_backends[i].lookup(g_backends[i].bf, key) ||
              (!fuzz_differential && !trace_matches_lookup(&g_backends[i], key))) {
            fprintf(stderr, "[X-ABSENT-LOOKUP] %s hit %016llx at op=%ld\n",
                    g_backends[i].name, (unsigned long long)key, op);
            failures++;
            break;
          }
          if (g_backends[i].delete_one(g_backends[i].bf, key) !=
                  BCF_ERR_NOT_FOUND ||
              g_backends[i].count(g_backends[i].bf) != before) {
            fprintf(stderr,
                    "[X-ABSENT-DELETE] %s mutated for %016llx at op=%ld\n",
                    g_backends[i].name, (unsigned long long)key, op);
            failures++;
            break;
          }
        }
      }
    }

    /* Count parity is cheap and therefore checked after every operation. */
    for (int i = 0; i < NUM_BACKENDS && failures == 0; i++) {
      if (g_backends[i].count(g_backends[i].bf) != live.total) {
        fprintf(stderr, "[DIFF-COUNT] %s count=%zu oracle=%llu at op=%ld\n",
                g_backends[i].name, g_backends[i].count(g_backends[i].bf),
                (unsigned long long)live.total, op);
        failures++;
      }
    }

    /* Exact enumeration and deep structural checks are periodic. */
    if (op % (long)ckpt_interval == (long)ckpt_interval - 1L) {
      for (int i = 0; i < NUM_BACKENDS && failures == 0; i++) {
        if (!backend_deep_valid(&g_backends[i], g_backends[i].bf)) {
          fprintf(stderr, "[X-DEEP] %s failed at op=%ld\n", g_backends[i].name,
                  op);
          failures++;
          break;
        }
        size_t n_enum = 0;
        if (!multiset_matches(&g_backends[i], &g_models[i], &n_enum)) {
          fprintf(stderr,
                  "[P1] %s multiset mismatch at op=%ld "
                  "(enum=%zu model=%llu)\n",
                  g_backends[i].name, op, n_enum,
                  (unsigned long long)g_models[i].total);
          failures++;
          break;
        }
      }
    }
  }

  printf("  stats: live=%llu deletes=%zu\n", (unsigned long long)live.total,
         deletes_done);
  /* Final full verification per backend. */
  for (int i = 0; i < NUM_BACKENDS && failures == 0; i++) {
    if (!backend_deep_valid(&g_backends[i], g_backends[i].bf) ||
        !multiset_matches(&g_backends[i], &g_models[i], NULL)) {
      fprintf(stderr, "[FINAL] %s failed final verification\n",
              g_backends[i].name);
      failures++;
    }
  }

  /* Exhaustive rather than sampled no-false-negative check. */
  for (size_t k = 0; k < live.used && failures == 0; k++) {
    assert(live.entries[k].count > 0);
    for (int i = 0; i < NUM_BACKENDS; i++) {
      if (!g_backends[i].lookup(g_backends[i].bf, live.entries[k].key)) {
        fprintf(stderr, "[FINAL-FN] %s missed %016llx multiplicity=%llu\n",
                g_backends[i].name, (unsigned long long)live.entries[k].key,
                (unsigned long long)live.entries[k].count);
        failures++;
        break;
      }
    }
  }

  for (int i = 0; i < NUM_BACKENDS && failures == 0; ++i) {
    if (!g_backends[i].dynamic_x &&
        !test_delete_promotion_coverage(&g_backends[i]))
      failures++;
  }

  if (full_history) {
  /* Expansion is a representation change, not a content change.  Exercise
   * two successive paper levels through each public API and require
   * exact multiset preservation, deep validity, and no false negatives at
   * every level.  Subsequent reset/batch tests deliberately keep using the
   * expanded objects so ordinary operations also cover reduced remainders. */
  for (int i = 0; i < NUM_BACKENDS && failures == 0; i++) {
    for (unsigned depth = 1; depth <= 2; depth++) {
      x_snapshot_t x_before = {0};
      if (g_backends[i].dynamic_x)
        take_x_snapshot(public_x_table(i, g_backends[i].bf), &x_before);
      bcf_err_t err = BCF_OK;
      void *next = g_backends[i].expand(g_backends[i].bf, &err);
      if (next == NULL || err != BCF_OK) {
        fprintf(stderr, "[EXPAND] %s failed at depth=%u err=%d\n",
                g_backends[i].name, depth, (int)err);
        failures++;
        break;
      }

      /* The production paper-method expansion and the direct partition
       * candidate must produce the same canonical multiset. The measured
       * slower direct path remains an independent oracle, not a runtime mode.
       */
      if (!g_backends[i].dynamic_x) {
        bcf_err_t oracle_err = BCF_ERR_INTEGRITY;
        bcf_filter_t *oracle = bcf_filter_expand_direct(
            fixture_fixed_core(i, g_backends[i].bf), &oracle_err);
        backend_t oracle_backend = g_backends[i];
        oracle_backend.bf = fixture_wrap_fixed(i, oracle);
        if (oracle_backend.bf == NULL || oracle_err != BCF_OK ||
            !oracle_backend.validate(oracle_backend.bf) ||
            !multiset_matches(&oracle_backend, &g_models[i], NULL)) {
          fprintf(stderr, "[EXPAND-ORACLE] %s disagreed at depth=%u err=%d\n",
                  g_backends[i].name, depth, (int)oracle_err);
          g_backends[i].destroy(oracle_backend.bf);
          g_backends[i].destroy(next);
          failures++;
          break;
        }
        g_backends[i].destroy(oracle_backend.bf);
      }
      g_backends[i].destroy(g_backends[i].bf);
      g_backends[i].bf = next;

      if (g_backends[i].dynamic_x) {
        x_snapshot_t x_after = {0};
        take_x_snapshot(public_x_table(i, g_backends[i].bf), &x_after);
        assert(x_before.count == 0u || x_before.records != NULL);
        assert(x_after.count == 0u || x_after.records != NULL);
        if (x_after.count != x_before.count ||
            (x_before.count != 0u &&
             memcmp(x_after.records, x_before.records,
                    x_before.count * sizeof(x_before.records[0])) != 0)) {
          fprintf(stderr,
                  "[EXPAND-X-MULTISET] %s changed records at depth=%u\n",
                  g_backends[i].name, depth);
          failures++;
          destroy_x_snapshot(&x_after);
          destroy_x_snapshot(&x_before);
          break;
        }
        destroy_x_snapshot(&x_after);
        destroy_x_snapshot(&x_before);
      }

      if (!backend_deep_valid(&g_backends[i], g_backends[i].bf) ||
          (!g_backends[i].dynamic_x &&
           !multiset_matches(&g_backends[i], &g_models[i], NULL))) {
        fprintf(stderr, "[EXPAND-CONTENT] %s changed content at depth=%u\n",
                g_backends[i].name, depth);
        failures++;
        break;
      }
      for (size_t k = 0; k < live.used; k++) {
        if (live.entries[k].count > 0 &&
            !g_backends[i].lookup(g_backends[i].bf, live.entries[k].key)) {
          fprintf(stderr, "[EXPAND-FN] %s missed %016llx at depth=%u\n",
                  g_backends[i].name, (unsigned long long)live.entries[k].key,
                  depth);
          failures++;
          break;
        }
      }
      if (failures != 0)
        break;
    }
  }

  /* Drive expansion to its representational boundary.  A level with one
   * remainder bit is still valid; borrowing beyond it is rejected because
   * the implementation deliberately requires a non-empty remainder.  Every
   * successful level must retain the exact multiplicity and all original
   * lookup representatives, and the rejected expansion must leave its source
   * untouched. */
  for (int i = 0; i < NUM_BACKENDS && failures == 0; i++) {
    void *level = g_backends[i].create(1);
    uint64_t boundary_keys[24];
    if (level == NULL) {
      fprintf(stderr, "[EXPAND-BOUNDARY-CREATE] %s\n", g_backends[i].name);
      failures++;
      break;
    }
    for (size_t k = 0; k < sizeof(boundary_keys) / sizeof(*boundary_keys);
         ++k) {
      boundary_keys[k] = UINT64_C(0xd6e8feb86659fd93) * (k + 1u);
      if (g_backends[i].insert(level, boundary_keys[k]) != BCF_OK) {
        fprintf(stderr, "[EXPAND-BOUNDARY-INSERT] %s key=%zu\n",
                g_backends[i].name, k);
        failures++;
        break;
      }
    }
    const unsigned legal_levels = g_backends[i].maximum_expansion;
    for (unsigned depth = 1; depth <= legal_levels && failures == 0; ++depth) {
      bcf_err_t err = BCF_ERR_INTEGRITY;
      void *next = g_backends[i].expand(level, &err);
      if (next == NULL || err != BCF_OK ||
          g_backends[i].count(next) !=
              sizeof(boundary_keys) / sizeof(*boundary_keys) ||
          !backend_deep_valid(&g_backends[i], next)) {
        fprintf(stderr, "[EXPAND-BOUNDARY] %s depth=%u err=%d\n",
                g_backends[i].name, depth, (int)err);
        if (next != NULL)
          g_backends[i].destroy(next);
        failures++;
        break;
      }
      for (size_t k = 0; k < sizeof(boundary_keys) / sizeof(*boundary_keys);
           ++k) {
        if (!g_backends[i].lookup(next, boundary_keys[k])) {
          fprintf(stderr, "[EXPAND-BOUNDARY-FN] %s depth=%u key=%zu\n",
                  g_backends[i].name, depth, k);
          failures++;
          break;
        }
      }
      g_backends[i].destroy(level);
      level = next;
    }
    if (failures == 0) {
      bcf_err_t err = BCF_OK;
      void *rejected = g_backends[i].expand(level, &err);
      if (rejected != NULL || err != BCF_ERR_INVALID_PARAM ||
          g_backends[i].count(level) !=
              sizeof(boundary_keys) / sizeof(*boundary_keys) ||
          !g_backends[i].validate(level)) {
        fprintf(stderr, "[EXPAND-BOUNDARY-REJECT] %s err=%d\n",
                g_backends[i].name, (int)err);
        if (rejected != NULL)
          g_backends[i].destroy(rejected);
        failures++;
      }
    }
    g_backends[i].destroy(level);
  }

  /* Reset must be idempotent and restore the exact empty representation. */
  for (int i = 0; i < NUM_BACKENDS && failures == 0; i++) {
    bcf_ref_model_t empty;
    bcrm_init(&empty, 1);
    if (g_backends[i].reset(g_backends[i].bf) != BCF_OK ||
        g_backends[i].reset(g_backends[i].bf) != BCF_OK ||
        g_backends[i].count(g_backends[i].bf) != 0 ||
        !backend_deep_valid(&g_backends[i], g_backends[i].bf) ||
        !multiset_matches(&g_backends[i], &empty, NULL)) {
      fprintf(stderr, "[RESET] %s did not return to valid empty state\n",
              g_backends[i].name);
      failures++;
    }
    bcrm_destroy(&empty);
  }

  /* Batch mutations and the 64-bit query-mask API have different natural
   * boundaries. Exercise both sides of the implementation chunk widths,
   * including the empty operation and mutation batches larger than one query
   * mask. Keys are unique and the filters are empty, so every result is exact.
   */
  const size_t mutation_sizes[] = {0, 1, 4, 5, 16, 17, 63, 64, 65, 127, 128};
  const size_t query_sizes[] = {0, 1, 4, 5, 15, 16, 17, 31, 32, 33, 63, 64};
  uint64_t batch_keys[128];
  for (size_t k = 0; k < 128; k++)
    batch_keys[k] = UINT64_C(0xd1b54a32d192ed03) * (k + 1);
  for (int i = 0; i < NUM_BACKENDS && failures == 0; i++) {
    for (size_t s = 0; s < sizeof(mutation_sizes) / sizeof(*mutation_sizes);
         s++) {
      size_t n = mutation_sizes[s];
      g_backends[i].reset(g_backends[i].bf);
      if (g_backends[i].batch_insert(g_backends[i].bf, batch_keys, n).completed != n ||
          g_backends[i].count(g_backends[i].bf) != n) {
        fprintf(stderr, "[BATCH-MUTATE] %s failed insert at size=%zu\n",
                g_backends[i].name, n);
        failures++;
        break;
      }
      for (size_t off = 0; off < n; off += 64) {
        size_t width = n - off < 64 ? n - off : 64;
        uint64_t expected =
            width == 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
        if (g_backends[i].batch_query(g_backends[i].bf, batch_keys + off,
                                      width) != expected) {
          fprintf(stderr, "[BATCH-MUTATE] %s missed size=%zu offset=%zu\n",
                  g_backends[i].name, n, off);
          failures++;
          break;
        }
      }
      if (failures != 0)
        break;
      if (g_backends[i].batch_delete(g_backends[i].bf, batch_keys, n).completed != n ||
          g_backends[i].count(g_backends[i].bf) != 0 ||
          !backend_deep_valid(&g_backends[i], g_backends[i].bf)) {
        fprintf(stderr, "[BATCH-MUTATE] %s failed delete at size=%zu\n",
                g_backends[i].name, n);
        failures++;
        break;
      }
    }
    for (size_t s = 0;
         s < sizeof(query_sizes) / sizeof(*query_sizes) && failures == 0; s++) {
      size_t n = query_sizes[s];
      uint64_t expected = n == 64 ? UINT64_MAX : (UINT64_C(1) << n) - 1;
      g_backends[i].reset(g_backends[i].bf);
      if (g_backends[i].batch_insert(g_backends[i].bf, batch_keys, n).completed != n ||
          g_backends[i].batch_query(g_backends[i].bf, batch_keys, n) !=
              expected) {
        fprintf(stderr, "[BATCH-QUERY] %s failed at size=%zu\n",
                g_backends[i].name, n);
        failures++;
      }

      /* Compare the batch result bit-for-bit with scalar lookups. This keeps
       * false positives legal while proving ordering, duplicates, and every
       * threshold boundary use identical semantics. */
      uint64_t mixed[64];
      uint64_t scalar = 0;
      for (size_t k = 0; k < n; ++k) {
        mixed[k] = (k % 3u == 0) ? batch_keys[k / 3u]
                                 : batch_keys[k] ^ UINT64_C(0x8000000000000000);
        if (g_backends[i].lookup(g_backends[i].bf, mixed[k]))
          scalar |= UINT64_C(1) << k;
      }
      if (g_backends[i].batch_query(g_backends[i].bf, mixed, n) != scalar) {
        fprintf(stderr, "[BATCH-DIFF] %s disagreed at size=%zu\n",
                g_backends[i].name, n);
        failures++;
      }
    }
  }

  /* Merge is the densest public operation: it enumerates two independently
   * arranged inputs, changes expansion level, preserves duplicates, and must
   * leave both sources untouched.  Parameterize empty, duplicate-only, and
   * overlapping multi-bucket cases for every variant. */
  static const struct {
    size_t left, right, overlap;
  } merge_cases[] = {{0, 0, 0}, {1, 1, 1}, {96, 80, 32}};
  for (int i = 0; i < NUM_BACKENDS && failures == 0; i++) {
    for (size_t c = 0; c < sizeof(merge_cases) / sizeof(*merge_cases); c++) {
      const size_t nl = merge_cases[c].left;
      const size_t nr = merge_cases[c].right;
      const size_t overlap = merge_cases[c].overlap;
      void *left = g_backends[i].create(g_backends[i].nf);
      void *right = g_backends[i].create(g_backends[i].nf);
      bcf_ref_model_t expected;
      bcrm_init(&expected, nl + nr + 1);
      if (left == NULL || right == NULL) {
        fprintf(stderr, "[MERGE-CREATE] %s case=%zu\n", g_backends[i].name, c);
        failures++;
      }

      for (size_t k = 0; k < nl && failures == 0; k++) {
        uint64_t key = UINT64_C(0x9e3779b97f4a7c15) * (k + 11u);
        if (g_backends[i].insert(left, key) != BCF_OK) {
          fprintf(stderr, "[MERGE-INSERT] %s left case=%zu key=%zu\n",
                  g_backends[i].name, c, k);
          failures++;
          break;
        }
        bcrm_insert(&expected,
                    canonical_of(&g_backends[i].cfg, g_backends[i].nf, key));
      }
      for (size_t k = 0; k < nr && failures == 0; k++) {
        size_t ordinal = nl >= overlap ? nl - overlap + k : k;
        uint64_t key = UINT64_C(0x9e3779b97f4a7c15) * (ordinal + 11u);
        if (g_backends[i].insert(right, key) != BCF_OK) {
          fprintf(stderr, "[MERGE-INSERT] %s right case=%zu key=%zu\n",
                  g_backends[i].name, c, k);
          failures++;
          break;
        }
        bcrm_insert(&expected,
                    canonical_of(&g_backends[i].cfg, g_backends[i].nf, key));
      }

      void *merged = NULL;
      if (failures == 0)
        merged = g_backends[i].merge(left, right, NULL);
      backend_t merged_backend = g_backends[i];
      merged_backend.bf = merged;
      if (failures == 0 &&
          (merged == NULL || g_backends[i].count(left) != nl ||
           g_backends[i].count(right) != nr || !g_backends[i].validate(left) ||
           !g_backends[i].validate(right) ||
           g_backends[i].count(merged) != nl + nr ||
           !g_backends[i].validate(merged) ||
           !backend_deep_valid(&g_backends[i], merged) ||
           !multiset_matches(&merged_backend, &expected, NULL))) {
        fprintf(stderr, "[MERGE] %s failed case=%zu (%zu+%zu overlap=%zu)\n",
                g_backends[i].name, c, nl, nr, overlap);
        failures++;
      }
      if (merged != NULL)
        g_backends[i].destroy(merged);
      if (left != NULL)
        g_backends[i].destroy(left);
      if (right != NULL)
        g_backends[i].destroy(right);
      bcrm_destroy(&expected);
    }
  }

  /* Force the direct merge's densest local mechanism.  Both inputs contain
   * many copies of one canonical fingerprint but neither source overflows;
   * their union exceeds one output front bucket and therefore must stage and
   * replay a duplicate-preserving backyard tail. */
  for (int i = 0; i < NUM_BACKENDS && failures == 0; ++i) {
    const size_t merged_count = (size_t)g_backends[i].cfg.front_capacity + 10u;
    const size_t left_count = (merged_count + 1u) / 2u;
    const size_t right_count = merged_count - left_count;
    const uint64_t key = UINT64_C(0x5a);
    void *left = g_backends[i].create(g_backends[i].nf);
    void *right = g_backends[i].create(g_backends[i].nf);
    void *merged = NULL;
    if (left == NULL || right == NULL) {
      failures++;
    }
    for (size_t k = 0; k < left_count && failures == 0; ++k)
      if (g_backends[i].insert(left, key) != BCF_OK)
        failures++;
    for (size_t k = 0; k < right_count && failures == 0; ++k)
      if (g_backends[i].insert(right, key) != BCF_OK)
        failures++;
    if (failures == 0)
      merged = g_backends[i].merge(left, right, NULL);
    if (failures == 0 &&
        (merged == NULL || g_backends[i].count(merged) != merged_count ||
         !g_backends[i].lookup(merged, key) ||
         !g_backends[i].validate(merged) ||
         !backend_deep_valid(&g_backends[i], merged))) {
      fprintf(stderr, "[MERGE-DENSE-TAIL] %s failed count=%zu\n",
              g_backends[i].name, merged_count);
      failures++;
    }
    if (merged != NULL)
      g_backends[i].destroy(merged);
    if (left != NULL)
      g_backends[i].destroy(left);
    if (right != NULL)
      g_backends[i].destroy(right);
  }

  }

  for (int i = 0; i < NUM_BACKENDS; i++) {
    g_backends[i].destroy(g_backends[i].bf);
    bcrm_destroy(&g_models[i]);
  }
  oracle_destroy(&live);

  if (failures == 0) {
    printf("=== BCF cross-backend differential PASSED (%ld ops) ===\n", n_ops);
    return 0;
  }
  fprintf(stderr, "=== BCF cross-backend differential FAILED (%d) ===\n",
          failures);
  return 1;
}
