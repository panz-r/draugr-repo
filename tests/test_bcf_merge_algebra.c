#include "bcf_native_cases.h"
#include "draugr/bcf_filter.h"
#include "draugr/bcf_filter_persistence.h"
#include "draugr/bcf_internal.h"

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  uint64_t canonical;
  uint32_t retained_x;
} logical_record_t;

typedef struct {
  logical_record_t *data;
  size_t count;
  size_t capacity;
} logical_records_t;

typedef struct profile_ops profile_ops_t;
struct profile_ops {
  const char *name;
  bcf_profile_id_t profile;
  uint32_t minibuckets;
  uint32_t remainder_bits;
  bool dynamic_x;
  bool threaded;
  bcf_err_t (*plan)(const bcf_options_t *, bcf_plan_t *);
  void *(*create)(const bcf_options_t *, bcf_err_t *);
  void *(*restore)(const profile_ops_t *, const logical_records_t *, uint32_t,
                   const bcf_options_t *, bcf_err_t *);
  void *(*merge)(const void *, const void *, const bcf_options_t *, bcf_err_t *);
  void (*destroy)(void *);
  bcf_err_t (*insert)(void *, uint64_t, uint32_t *);
  bool (*lookup)(void *, uint64_t);
  bcf_err_t (*delete_record)(void *, uint64_t);
  size_t (*count)(void *);
  bool (*validate)(void *);
  bcf_err_t (*get_info)(void *, bcf_info_t *);
  bcf_err_t (*snapshot)(const void *, logical_records_t *);
  bcf_err_t (*persistence_size)(void *, size_t *);
  bcf_err_t (*persistence_store)(void *, uint64_t, uint8_t *, size_t, size_t *);
  void *(*persistence_load)(const uint8_t *, size_t, uint64_t, bcf_err_t *);
};

static const profile_ops_t *g_profile;
static const char *g_case;
static uint64_t g_seed;
static size_t g_step;

static void fail_check(const char *expression, const char *file, int line) {
  fprintf(stderr,
          "%s:%d: check failed: %s [profile=%s case=%s seed=%llu step=%zu]\n",
          file, line, expression, g_profile == NULL ? "none" : g_profile->name,
          g_case == NULL ? "none" : g_case,
          (unsigned long long)g_seed, g_step);
  abort();
}

#define CHECK(expression)                                                     \
  do {                                                                        \
    if (!(expression)) fail_check(#expression, __FILE__, __LINE__);           \
  } while (0)

static void records_reserve(logical_records_t *records, size_t wanted) {
  if (wanted <= records->capacity) return;
  size_t next = records->capacity == 0u ? 32u : records->capacity;
  while (next < wanted) {
    CHECK(next <= SIZE_MAX / 2u);
    next *= 2u;
  }
  logical_record_t *grown = realloc(records->data, next * sizeof(*grown));
  CHECK(grown != NULL);
  records->data = grown;
  records->capacity = next;
}

static void records_push(logical_records_t *records, logical_record_t record) {
  records_reserve(records, records->count + 1u);
  records->data[records->count++] = record;
}

static void records_destroy(logical_records_t *records) {
  free(records->data);
  *records = (logical_records_t){0};
}

static int compare_record(const void *left, const void *right) {
  const logical_record_t *a = left, *b = right;
  if (a->canonical != b->canonical)
    return a->canonical < b->canonical ? -1 : 1;
  if (a->retained_x != b->retained_x)
    return a->retained_x < b->retained_x ? -1 : 1;
  return 0;
}

static void records_sort(logical_records_t *records) {
  if (records->count > 1u)
    qsort(records->data, records->count, sizeof(*records->data), compare_record);
}

static logical_records_t records_union(const logical_records_t *a,
                                       const logical_records_t *b) {
  logical_records_t out = {0};
  records_reserve(&out, a->count + b->count);
  if (a->count != 0u)
    memcpy(out.data, a->data, a->count * sizeof(*out.data));
  if (b->count != 0u)
    memcpy(out.data + a->count, b->data, b->count * sizeof(*out.data));
  out.count = a->count + b->count;
  records_sort(&out);
  return out;
}

static void records_require_equal(const logical_records_t *actual,
                                  const logical_records_t *expected) {
  CHECK(actual->count == expected->count);
  for (size_t i = 0u; i < actual->count; ++i) {
    g_step = i;
    CHECK(actual->data[i].canonical == expected->data[i].canonical);
    CHECK(actual->data[i].retained_x == expected->data[i].retained_x);
  }
}

static bool collect_fixed(uint64_t canonical, void *opaque) {
  records_push(opaque, (logical_record_t){canonical, 0u});
  return true;
}

static bool collect_x(uint64_t canonical, uint32_t retained_x, void *opaque) {
  records_push(opaque, (logical_record_t){canonical, retained_x});
  return true;
}

#define DEFINE_FIXED_WRAPPERS(prefix)                                        \
  static bcf_err_t prefix##_plan_any(const bcf_options_t *o, bcf_plan_t *p) { \
    return prefix##_plan(o, p);                                               \
  }                                                                           \
  static void *prefix##_create_any(const bcf_options_t *o, bcf_err_t *e) {    \
    return prefix##_create(o, e);                                             \
  }                                                                           \
  static void *prefix##_restore_any(const profile_ops_t *ops,                 \
      const logical_records_t *records, uint32_t level,                       \
      const bcf_options_t *options, bcf_err_t *error) {                       \
    uint64_t *plain = NULL;                                                   \
    if (records->count != 0u) {                                               \
      plain = malloc(records->count * sizeof(*plain));                        \
      CHECK(plain != NULL);                                                   \
      for (size_t i = 0u; i < records->count; ++i)                            \
        plain[i] = records->data[i].canonical;                                \
    }                                                                         \
    bcf_record_stream_info_t stream = {                                       \
        BCF_RECORD_STREAM_FORMAT_VERSION, ops->profile,                       \
        options->initial_front_buckets, ops->remainder_bits, level,           \
        records->count};                                                      \
    struct prefix##_t *out =                                                  \
        prefix##_restore(&stream, plain, records->count, options, error);     \
    free(plain);                                                              \
    return out;                                                               \
  }                                                                           \
  static void *prefix##_merge_any(const void *a, const void *b,               \
      const bcf_options_t *o, bcf_err_t *e) {                                 \
    return prefix##_merge(a, b, o, e);                                        \
  }                                                                           \
  static void prefix##_destroy_any(void *p) { prefix##_destroy(p); }          \
  static bcf_err_t prefix##_insert_any(void *p, uint64_t key, uint32_t *x) {  \
    if (x != NULL) *x = 0u;                                                   \
    return prefix##_insert(p, key);                                           \
  }                                                                           \
  static bool prefix##_lookup_any(void *p, uint64_t key) {                    \
    return prefix##_lookup(p, key);                                           \
  }                                                                           \
  static bcf_err_t prefix##_delete_any(void *p, uint64_t key) {               \
    return prefix##_delete(p, key);                                           \
  }                                                                           \
  static size_t prefix##_count_any(void *p) { return prefix##_count(p); }     \
  static bool prefix##_validate_any(void *p) { return prefix##_validate(p); } \
  static bcf_err_t prefix##_info_any(void *p, bcf_info_t *i) {                \
    return prefix##_get_info(p, i);                                           \
  }                                                                           \
  static bcf_err_t prefix##_snapshot_any(const void *p,                       \
      logical_records_t *records) {                                           \
    bcf_err_t status = prefix##_enumerate(p, collect_fixed, records);         \
    if (status == BCF_OK) records_sort(records);                              \
    return status;                                                            \
  }                                                                           \
  static bcf_err_t prefix##_psize_any(void *p, size_t *n) {                   \
    return prefix##_persistence_size(p, n);                                   \
  }                                                                           \
  static bcf_err_t prefix##_pstore_any(void *p, uint64_t d, uint8_t *b,       \
      size_t n, size_t *w) {                                                  \
    return prefix##_persistence_store(p, d, b, n, w);                         \
  }                                                                           \
  static void *prefix##_pload_any(const uint8_t *b, size_t n, uint64_t d,     \
      bcf_err_t *e) {                                                         \
    return prefix##_persistence_load(b, n, d, e);                             \
  }

#define DEFINE_X_WRAPPERS(prefix)                                             \
  static bcf_err_t prefix##_plan_any(const bcf_options_t *o, bcf_plan_t *p) { \
    return prefix##_plan(o, p);                                               \
  }                                                                           \
  static void *prefix##_create_any(const bcf_options_t *o, bcf_err_t *e) {    \
    return prefix##_create(o, e);                                             \
  }                                                                           \
  static void *prefix##_restore_any(const profile_ops_t *ops,                 \
      const logical_records_t *records, uint32_t level,                       \
      const bcf_options_t *options, bcf_err_t *error) {                       \
    bcf_x_fingerprint_t *exact = NULL;                                        \
    if (records->count != 0u) {                                               \
      exact = malloc(records->count * sizeof(*exact));                        \
      CHECK(exact != NULL);                                                   \
      for (size_t i = 0u; i < records->count; ++i)                            \
        exact[i] = (bcf_x_fingerprint_t){records->data[i].canonical,          \
                                         records->data[i].retained_x};        \
    }                                                                         \
    bcf_record_stream_info_t stream = {                                       \
        BCF_RECORD_STREAM_FORMAT_VERSION, ops->profile,                       \
        options->initial_front_buckets, ops->remainder_bits, level,           \
        records->count};                                                      \
    struct prefix##_t *out =                                                  \
        prefix##_restore(&stream, exact, records->count, options, error);     \
    free(exact);                                                              \
    return out;                                                               \
  }                                                                           \
  static void *prefix##_merge_any(const void *a, const void *b,               \
      const bcf_options_t *o, bcf_err_t *e) {                                 \
    return prefix##_merge(a, b, o, e);                                        \
  }                                                                           \
  static void prefix##_destroy_any(void *p) { prefix##_destroy(p); }          \
  static bcf_err_t prefix##_insert_any(void *p, uint64_t key, uint32_t *x) {  \
    bcf_x_insert_info_t info;                                                 \
    bcf_err_t status = prefix##_insert(p, key, &info);                        \
    if (status == BCF_OK && x != NULL) *x = info.retained_x;                  \
    return status;                                                            \
  }                                                                           \
  static bool prefix##_lookup_any(void *p, uint64_t key) {                    \
    return prefix##_lookup(p, key);                                           \
  }                                                                           \
  static bcf_err_t prefix##_delete_any(void *p, uint64_t key) {               \
    return prefix##_delete(p, key);                                           \
  }                                                                           \
  static size_t prefix##_count_any(void *p) { return prefix##_count(p); }     \
  static bool prefix##_validate_any(void *p) { return prefix##_validate(p); } \
  static bcf_err_t prefix##_info_any(void *p, bcf_info_t *i) {                \
    return prefix##_get_info(p, i);                                           \
  }                                                                           \
  static bcf_err_t prefix##_snapshot_any(const void *p,                       \
      logical_records_t *records) {                                           \
    bcf_err_t status = prefix##_enumerate(p, collect_x, records);             \
    if (status == BCF_OK) records_sort(records);                              \
    return status;                                                            \
  }                                                                           \
  static bcf_err_t prefix##_psize_any(void *p, size_t *n) {                   \
    return prefix##_persistence_size(p, n);                                   \
  }                                                                           \
  static bcf_err_t prefix##_pstore_any(void *p, uint64_t d, uint8_t *b,       \
      size_t n, size_t *w) {                                                  \
    return prefix##_persistence_store(p, d, b, n, w);                         \
  }                                                                           \
  static void *prefix##_pload_any(const uint8_t *b, size_t n, uint64_t d,     \
      bcf_err_t *e) {                                                         \
    return prefix##_persistence_load(b, n, d, e);                             \
  }

DEFINE_FIXED_WRAPPERS(bcf53)
DEFINE_FIXED_WRAPPERS(bcf36)
DEFINE_FIXED_WRAPPERS(bcf52t)
DEFINE_X_WRAPPERS(bcf53x)
DEFINE_X_WRAPPERS(bcf36x)
DEFINE_X_WRAPPERS(bcf52tx)

#define OPS(prefix, profile_id, mini, bits, is_x, is_threaded)                \
  {#prefix, profile_id, mini, bits, is_x, is_threaded,                        \
   prefix##_plan_any, prefix##_create_any, prefix##_restore_any,              \
   prefix##_merge_any, prefix##_destroy_any, prefix##_insert_any,             \
   prefix##_lookup_any, prefix##_delete_any, prefix##_count_any,              \
   prefix##_validate_any, prefix##_info_any, prefix##_snapshot_any,           \
   prefix##_psize_any, prefix##_pstore_any, prefix##_pload_any}

static const profile_ops_t profiles[] = {
    OPS(bcf53, BCF_PROFILE_53, 53u, 8u, false, false),
    OPS(bcf36, BCF_PROFILE_36, 36u, 16u, false, false),
    OPS(bcf52t, BCF_PROFILE_52T, 52u, 8u, false, true),
    OPS(bcf53x, BCF_PROFILE_53X, 53u, 8u, true, false),
    OPS(bcf36x, BCF_PROFILE_36X, 36u, 16u, true, false),
    OPS(bcf52tx, BCF_PROFILE_52TX, 52u, 8u, true, true),
};

static bcf_options_t options_for(const profile_ops_t *ops, size_t fronts,
                                 uint32_t max_expansions) {
  bcf_options_t options = BCF_OPTIONS_INIT(fronts, max_expansions);
  options.concurrency_slots = ops->threaded ? 4u : 0u;
  return options;
}

static uint64_t mix64(uint64_t value) {
  value ^= value >> 30u;
  value *= UINT64_C(0xbf58476d1ce4e5b9);
  value ^= value >> 27u;
  value *= UINT64_C(0x94d049bb133111eb);
  return value ^ (value >> 31u);
}

static uint64_t fingerprint_domain(const profile_ops_t *ops, size_t fronts) {
  return (uint64_t)fronts * ops->minibuckets *
         (UINT64_C(1) << ops->remainder_bits);
}

static uint64_t canonical_for(const profile_ops_t *ops, size_t fronts,
                              uint64_t hash, uint32_t retained_x) {
  uint64_t domain = fingerprint_domain(ops, fronts);
  uint64_t canonical = hash % domain;
  if (ops->dynamic_x) {
    CHECK(retained_x <= 3u);
    canonical += domain * ((hash / domain) % (UINT64_C(1) << retained_x));
  } else {
    CHECK(retained_x == 0u);
  }
  return canonical;
}

static logical_records_t generated_records(const profile_ops_t *ops,
    size_t fronts, uint32_t level, size_t count, uint64_t seed) {
  logical_records_t records = {0};
  for (size_t i = 0u; i < count; ++i) {
    uint64_t ordinal = (i % 11u == 0u) ? i % 5u : i;
    uint64_t raw = mix64(seed + ordinal * UINT64_C(0x9e3779b97f4a7c15));
    uint32_t retained = ops->dynamic_x ? (uint32_t)(i % (level + 1u)) : 0u;
    records_push(&records,
                 (logical_record_t){canonical_for(ops, fronts, raw, retained),
                                    retained});
  }
  records_sort(&records);
  return records;
}

static void *restore_checked(const profile_ops_t *ops,
                             const logical_records_t *records,
                             uint32_t saved_level,
                             const bcf_options_t *options) {
  bcf_err_t error = BCF_ERR_INTEGRITY;
  void *filter = ops->restore(ops, records, saved_level, options, &error);
  CHECK(filter != NULL);
  CHECK(error == BCF_OK);
  CHECK(ops->validate(filter));
  CHECK(ops->count(filter) == records->count);
  return filter;
}

static logical_records_t snapshot_checked(const profile_ops_t *ops,
                                          const void *filter) {
  logical_records_t records = {0};
  CHECK(ops->snapshot(filter, &records) == BCF_OK);
  return records;
}

static void require_filter(const profile_ops_t *ops, void *filter,
                           const logical_records_t *expected) {
  CHECK(filter != NULL);
  CHECK(ops->validate(filter));
  CHECK(ops->count(filter) == expected->count);
  logical_records_t actual = snapshot_checked(ops, filter);
  records_require_equal(&actual, expected);
  records_destroy(&actual);
}

static void *merge_checked(const profile_ops_t *ops, const void *left,
                           const void *right, const bcf_options_t *options,
                           const logical_records_t *expected) {
  bcf_err_t error = BCF_ERR_INTEGRITY;
  void *merged = ops->merge(left, right, options, &error);
  CHECK(merged != NULL);
  CHECK(error == BCF_OK);
  require_filter(ops, merged, expected);
  return merged;
}

static void test_algebra_profile(const profile_ops_t *ops) {
  g_profile = ops;
  g_case = "algebra";
  g_step = 0u;
  const size_t fronts = 8u;
  const uint32_t level = ops->dynamic_x ? 3u : 1u;
  bcf_options_t options = options_for(ops, fronts, 3u);
  logical_records_t a_model = generated_records(
      ops, fronts, level, 27u, g_seed ^ UINT64_C(0x243f6a8885a308d3));
  logical_records_t b_model = generated_records(
      ops, fronts, level, 25u, g_seed ^ UINT64_C(0x13198a2e03707344));
  logical_records_t c_model = generated_records(
      ops, fronts, level, 19u, g_seed ^ UINT64_C(0xa4093822299f31d0));
  logical_records_t empty_model = {0};
  void *a = restore_checked(ops, &a_model, level, &options);
  void *b = restore_checked(ops, &b_model, level, &options);
  void *c = restore_checked(ops, &c_model, level, &options);
  void *empty = restore_checked(ops, &empty_model, level, &options);
  logical_records_t a_before = snapshot_checked(ops, a);
  logical_records_t b_before = snapshot_checked(ops, b);
  logical_records_t c_before = snapshot_checked(ops, c);

  logical_records_t ab_model = records_union(&a_model, &b_model);
  void *ab = merge_checked(ops, a, b, &options, &ab_model);
  void *ba = merge_checked(ops, b, a, &options, &ab_model);
  logical_records_t ab_snapshot = snapshot_checked(ops, ab);
  logical_records_t ba_snapshot = snapshot_checked(ops, ba);
  records_require_equal(&ab_snapshot, &ba_snapshot);

  logical_records_t abc_model = records_union(&ab_model, &c_model);
  void *ab_c = merge_checked(ops, ab, c, &options, &abc_model);
  logical_records_t bc_model = records_union(&b_model, &c_model);
  void *bc = merge_checked(ops, b, c, &options, &bc_model);
  void *a_bc = merge_checked(ops, a, bc, &options, &abc_model);
  logical_records_t left_tree = snapshot_checked(ops, ab_c);
  logical_records_t right_tree = snapshot_checked(ops, a_bc);
  records_require_equal(&left_tree, &right_tree);

  void *identity = merge_checked(ops, a, empty, &options, &a_model);
  logical_records_t aa_model = records_union(&a_model, &a_model);
  void *self = merge_checked(ops, a, a, &options, &aa_model);

  logical_records_t a_after = snapshot_checked(ops, a);
  logical_records_t b_after = snapshot_checked(ops, b);
  logical_records_t c_after = snapshot_checked(ops, c);
  records_require_equal(&a_before, &a_after);
  records_require_equal(&b_before, &b_after);
  records_require_equal(&c_before, &c_after);

  records_destroy(&c_after);
  records_destroy(&b_after);
  records_destroy(&a_after);
  records_destroy(&aa_model);
  records_destroy(&right_tree);
  records_destroy(&left_tree);
  records_destroy(&bc_model);
  records_destroy(&abc_model);
  records_destroy(&ba_snapshot);
  records_destroy(&ab_snapshot);
  records_destroy(&ab_model);
  records_destroy(&c_before);
  records_destroy(&b_before);
  records_destroy(&a_before);
  ops->destroy(self);
  ops->destroy(identity);
  ops->destroy(a_bc);
  ops->destroy(bc);
  ops->destroy(ab_c);
  ops->destroy(ba);
  ops->destroy(ab);
  ops->destroy(empty);
  ops->destroy(c);
  ops->destroy(b);
  ops->destroy(a);
  records_destroy(&c_model);
  records_destroy(&b_model);
  records_destroy(&a_model);
}

static void fill_created_filter(const profile_ops_t *ops, void *filter,
                                size_t fronts, size_t wanted, uint64_t seed) {
  size_t accepted = 0u;
  for (uint64_t ordinal = 0u;
       accepted < wanted && ordinal < (uint64_t)(wanted + 1u) * 10000u;
       ++ordinal) {
    uint32_t retained = 0u;
    bcf_err_t status = ops->insert(filter, mix64(seed + ordinal), &retained);
    CHECK(status == BCF_OK || status == BCF_ERR_FULL);
    if (status == BCF_OK) {
      CHECK(retained == 0u);
      ++accepted;
    }
  }
  (void)fronts;
  CHECK(accepted == wanted);
  CHECK(ops->validate(filter));
}

static void test_level_change_profile(const profile_ops_t *ops) {
  g_profile = ops;
  g_case = "associativity-level-change";
  g_step = 0u;
  const size_t fronts = 1u;
  bcf_options_t source_options = options_for(ops, fronts, 0u);
  bcf_options_t merge_options = options_for(ops, fronts, 3u);
  bcf_plan_t plan;
  CHECK(ops->plan(&merge_options, &plan) == BCF_OK);
  CHECK(plan.normalized_capacity[0] >= 8u);
  size_t large = plan.normalized_capacity[0] * 3u / 5u;
  size_t small = plan.normalized_capacity[0] / 10u;
  if (small == 0u) small = 1u;
  logical_records_t a_model = generated_records(
      ops, fronts, 0u, large, g_seed ^ UINT64_C(0x082efa98ec4e6c89));
  logical_records_t b_model = generated_records(
      ops, fronts, 0u, large, g_seed ^ UINT64_C(0x452821e638d01377));
  logical_records_t c_model = generated_records(
      ops, fronts, 0u, small, g_seed ^ UINT64_C(0xbe5466cf34e90c6c));
  void *a = restore_checked(ops, &a_model, 0u, &source_options);
  void *b = restore_checked(ops, &b_model, 0u, &source_options);
  void *c = restore_checked(ops, &c_model, 0u, &source_options);
  logical_records_t ab_model = records_union(&a_model, &b_model);
  void *ab = merge_checked(ops, a, b, &merge_options, &ab_model);
  bcf_info_t ab_info;
  CHECK(ops->get_info(ab, &ab_info) == BCF_OK);
  CHECK(ab_info.level > 0u);
  logical_records_t abc_model = records_union(&ab_model, &c_model);
  void *ab_c = merge_checked(ops, ab, c, &merge_options, &abc_model);
  logical_records_t bc_model = records_union(&b_model, &c_model);
  void *bc = merge_checked(ops, b, c, &merge_options, &bc_model);
  void *a_bc = merge_checked(ops, a, bc, &merge_options, &abc_model);
  logical_records_t left = snapshot_checked(ops, ab_c);
  logical_records_t right = snapshot_checked(ops, a_bc);
  records_require_equal(&left, &right);

  records_destroy(&right);
  records_destroy(&left);
  records_destroy(&bc_model);
  records_destroy(&abc_model);
  records_destroy(&ab_model);
  ops->destroy(a_bc);
  ops->destroy(bc);
  ops->destroy(ab_c);
  ops->destroy(ab);
  ops->destroy(c);
  ops->destroy(b);
  ops->destroy(a);
  records_destroy(&c_model);
  records_destroy(&b_model);
  records_destroy(&a_model);
}

/* Unequal source levels force the generalized sparse direct route for every
 * X profile and the retained fixed profiles. The injected FULL control also
 * verifies that this new route resets/discards its private candidate before
 * exact replay at the same target level. */
static void test_unequal_level_direct_profile(const profile_ops_t *ops) {
  g_profile = ops;
  g_case = "unequal-level-direct";
  g_step = 0u;
  const size_t fronts = 8u;
  const uint32_t left_level = 0u, right_level = 2u;
  bcf_options_t options = options_for(ops, fronts, 3u);
  logical_records_t left_model = generated_records(
      ops, fronts, left_level, 27u,
      g_seed ^ UINT64_C(0x6a09e667f3bcc909));
  logical_records_t right_model = generated_records(
      ops, fronts, right_level, 41u,
      g_seed ^ UINT64_C(0xbb67ae8584caa73b));
  void *left = restore_checked(ops, &left_model, left_level, &options);
  void *right = restore_checked(ops, &right_model, right_level, &options);
  logical_records_t left_before = snapshot_checked(ops, left);
  logical_records_t right_before = snapshot_checked(ops, right);
  logical_records_t expected = records_union(&left_model, &right_model);

  /* First commit through the selected sparse route, then independently force
   * its retryable rejection and require same-target canonical replay. */
  void *direct = merge_checked(ops, left, right, &options, &expected);
  ops->destroy(direct);
  const bool sparse_fixed = !ops->dynamic_x &&
      (ops->profile == BCF_PROFILE_53 || ops->profile == BCF_PROFILE_52T);
  if (ops->dynamic_x)
    CHECK(bcf_x_test_exchange_direct_merge_error(BCF_ERR_FULL) == BCF_OK);
  else if (sparse_fixed)
    CHECK(bcf_test_exchange_direct_front_merge_error(BCF_ERR_FULL) == BCF_OK);
  void *merged = merge_checked(ops, left, right, &options, &expected);
  if (ops->dynamic_x)
    CHECK(bcf_x_test_exchange_direct_merge_error(BCF_OK) == BCF_OK);
  else if (sparse_fixed)
    CHECK(bcf_test_exchange_direct_front_merge_error(BCF_OK) == BCF_OK);
  bcf_info_t info;
  CHECK(ops->get_info(merged, &info) == BCF_OK);
  CHECK(info.level >= right_level);
  logical_records_t left_after = snapshot_checked(ops, left);
  logical_records_t right_after = snapshot_checked(ops, right);
  records_require_equal(&left_after, &left_before);
  records_require_equal(&right_after, &right_before);

  records_destroy(&right_after);
  records_destroy(&left_after);
  ops->destroy(merged);
  records_destroy(&expected);
  records_destroy(&right_before);
  records_destroy(&left_before);
  ops->destroy(right);
  ops->destroy(left);
  records_destroy(&right_model);
  records_destroy(&left_model);
}

static void test_forced_replay_profile(const profile_ops_t *ops) {
  g_profile = ops;
  g_case = "forced-replay";
  g_step = 0u;
  const size_t fronts = ops->dynamic_x ? 8u : 64u;
  bcf_options_t source_options = options_for(ops, fronts, 0u);
  bcf_options_t merge_options = options_for(ops, fronts, 1u);
  bcf_plan_t plan;
  CHECK(ops->plan(&merge_options, &plan) == BCF_OK);
  size_t wanted;
  if (ops->dynamic_x)
    wanted = plan.normalized_capacity[0] / 8u;
  else if (ops->profile == BCF_PROFILE_53)
    wanted = plan.normalized_capacity[0] * 85u / 100u;
  else if (ops->profile == BCF_PROFILE_52T)
    wanted = plan.normalized_capacity[0] * 70u / 100u;
  else
    return;
  bcf_err_t error = BCF_ERR_INTEGRITY;
  void *left = ops->create(&source_options, &error);
  CHECK(left != NULL && error == BCF_OK);
  void *right = ops->create(&source_options, &error);
  CHECK(right != NULL && error == BCF_OK);
  fill_created_filter(ops, left, fronts, wanted,
                      g_seed ^ UINT64_C(0xc0ac29b7c97c50dd));
  fill_created_filter(ops, right, fronts, wanted,
                      g_seed ^ UINT64_C(0x3f84d5b5b5470917));
  logical_records_t left_model = snapshot_checked(ops, left);
  logical_records_t right_model = snapshot_checked(ops, right);
  logical_records_t expected = records_union(&left_model, &right_model);
  if (ops->dynamic_x)
    CHECK(bcf_x_test_exchange_direct_merge_error(BCF_ERR_FULL) == BCF_OK);
  else
    CHECK(bcf_test_exchange_direct_front_merge_error(BCF_ERR_FULL) == BCF_OK);
  void *merged = merge_checked(ops, left, right, &merge_options, &expected);
  if (ops->dynamic_x)
    CHECK(bcf_x_test_exchange_direct_merge_error(BCF_OK) == BCF_OK);
  else
    CHECK(bcf_test_exchange_direct_front_merge_error(BCF_OK) == BCF_OK);
  logical_records_t left_after = snapshot_checked(ops, left);
  logical_records_t right_after = snapshot_checked(ops, right);
  records_require_equal(&left_after, &left_model);
  records_require_equal(&right_after, &right_model);

  records_destroy(&right_after);
  records_destroy(&left_after);
  records_destroy(&expected);
  records_destroy(&right_model);
  records_destroy(&left_model);
  ops->destroy(merged);
  ops->destroy(right);
  ops->destroy(left);
}

static bool record_matches(const profile_ops_t *ops, size_t fronts,
                           logical_record_t record, uint64_t query) {
  return record.canonical ==
         canonical_for(ops, fronts, query, record.retained_x);
}

static void model_delete_longest(const profile_ops_t *ops, size_t fronts,
                                 logical_records_t *model, uint64_t query) {
  bool found = false;
  uint32_t longest = 0u;
  for (size_t i = 0u; i < model->count; ++i) {
    if (record_matches(ops, fronts, model->data[i], query)) {
      if (!found || model->data[i].retained_x > longest)
        longest = model->data[i].retained_x;
      found = true;
    }
  }
  CHECK(found);
  for (size_t i = 0u; i < model->count; ++i) {
    if (model->data[i].retained_x == longest &&
        record_matches(ops, fronts, model->data[i], query)) {
      memmove(model->data + i, model->data + i + 1u,
              (model->count - i - 1u) * sizeof(*model->data));
      --model->count;
      return;
    }
  }
  CHECK(false);
}

static void insert_and_model(const profile_ops_t *ops, size_t fronts,
                             void *filter, logical_records_t *model,
                             uint64_t key) {
  uint32_t retained = 0u;
  CHECK(ops->insert(filter, key, &retained) == BCF_OK);
  records_push(model, (logical_record_t){
                          canonical_for(ops, fronts, key, retained), retained});
  records_sort(model);
  require_filter(ops, filter, model);
}

static void *persistence_roundtrip(const profile_ops_t *ops, void *filter,
                                   const logical_records_t *model) {
  const uint64_t domain = UINT64_C(0x6d65726765616c67);
  size_t required = 0u, written = 0u;
  CHECK(ops->persistence_size(filter, &required) == BCF_OK);
  uint8_t *bytes = malloc(required);
  CHECK(bytes != NULL);
  CHECK(ops->persistence_store(filter, domain, bytes, required, &written) ==
        BCF_OK);
  CHECK(written == required);
  bcf_err_t error = BCF_ERR_INTEGRITY;
  void *loaded = ops->persistence_load(bytes, required, domain, &error);
  free(bytes);
  CHECK(loaded != NULL && error == BCF_OK);
  require_filter(ops, loaded, model);
  return loaded;
}

static void test_chain_profile(const profile_ops_t *ops, uint64_t seed) {
  g_profile = ops;
  g_case = "merge-chain";
  g_seed = seed;
  g_step = 0u;
  enum { SHARDS = 32 };
  const size_t fronts = 1u;
  const uint32_t source_level = 1u;
  bcf_options_t options = options_for(ops, fronts, 3u);
  bcf_plan_t plan;
  CHECK(ops->plan(&options, &plan) == BCF_OK);
  size_t total = plan.normalized_capacity[source_level] + SHARDS;
  CHECK(total < plan.normalized_capacity[2u]);
  void *filters[SHARDS] = {0};
  logical_records_t models[SHARDS] = {{0}};
  size_t remaining = total;
  for (size_t i = 0u; i < SHARDS; ++i) {
    size_t count = remaining / (SHARDS - i);
    remaining -= count;
    models[i] = generated_records(
        ops, fronts, source_level, count,
        seed ^ mix64(i + UINT64_C(0x9e3779b97f4a7c15)));
    filters[i] = restore_checked(ops, &models[i], source_level, &options);
  }
  logical_records_t model = records_union(&models[0], &models[1]);
  void *accumulator = merge_checked(
      ops, filters[0], filters[1], &options, &model);
  bool saw_level_change = false;
  bcf_info_t info;
  CHECK(ops->get_info(accumulator, &info) == BCF_OK);
  saw_level_change = info.level > source_level;
  for (size_t i = 2u; i < SHARDS; ++i) {
    g_step = i;
    logical_records_t next_model = records_union(&model, &models[i]);
    void *next = merge_checked(
        ops, accumulator, filters[i], &options, &next_model);
    ops->destroy(accumulator);
    records_destroy(&model);
    accumulator = next;
    model = next_model;
    CHECK(ops->get_info(accumulator, &info) == BCF_OK);
    saw_level_change = saw_level_change || info.level > source_level;
  }
  CHECK(saw_level_change);
  CHECK(info.level == 2u);

  g_case = "post-chain-lookup-delete";
  for (size_t i = 0u; i < model.count; i += model.count / 11u + 1u)
    CHECK(ops->lookup(accumulator, model.data[i].canonical));
  for (size_t deletion = 0u; deletion < 12u; ++deletion) {
    g_step = deletion;
    size_t index = (deletion * 17u + 3u) % model.count;
    uint64_t query = model.data[index].canonical;
    CHECK(ops->delete_record(accumulator, query) == BCF_OK);
    model_delete_longest(ops, fronts, &model, query);
    require_filter(ops, accumulator, &model);
  }
  uint64_t absent = mix64(seed ^ UINT64_C(0xbb67ae8584caa73b));
  while (true) {
    bool matches = false;
    for (size_t i = 0u; i < model.count; ++i)
      matches = matches || record_matches(ops, fronts, model.data[i], absent);
    if (!matches) break;
    absent = mix64(absent);
  }
  CHECK(!ops->lookup(accumulator, absent));
  CHECK(ops->delete_record(accumulator, absent) == BCF_ERR_NOT_FOUND);
  require_filter(ops, accumulator, &model);

  g_case = "post-chain-insert-expand";
  for (size_t i = 0u; i < 8u; ++i)
    insert_and_model(ops, fronts, accumulator, &model,
                     mix64(seed + UINT64_C(0x510e527fade682d1) + i));
  CHECK(ops->get_info(accumulator, &info) == BCF_OK);
  uint32_t before_level = info.level;
  CHECK(before_level < 3u);
  for (uint64_t ordinal = 0u; ordinal < plan.normalized_capacity[2u] * 4u;
       ++ordinal) {
    uint64_t key = mix64(seed ^ UINT64_C(0x1f83d9abfb41bd6b) ^ ordinal);
    uint32_t retained = 0u;
    bcf_err_t status = ops->insert(accumulator, key, &retained);
    CHECK(status == BCF_OK || status == BCF_ERR_FULL);
    if (status == BCF_OK) {
      records_push(&model, (logical_record_t){
                               canonical_for(ops, fronts, key, retained),
                               retained});
      records_sort(&model);
    }
    CHECK(ops->get_info(accumulator, &info) == BCF_OK);
    if (info.level > before_level) break;
  }
  CHECK(info.level > before_level);
  require_filter(ops, accumulator, &model);
  for (size_t i = 0u; i < 4u; ++i)
    insert_and_model(ops, fronts, accumulator, &model,
                     mix64(seed + UINT64_C(0x5be0cd19137e2179) + i));

  /* Persistence reconstructs by canonical replay and is allowed to return
   * FULL for a valid, tightly packed source. Leave deterministic terminal
   * headroom here so this composition test exercises a successful round trip;
   * the persistence suite separately covers the permitted FULL outcome. */
  size_t replay_headroom = plan.normalized_capacity[3u] / 4u;
  while (model.count > replay_headroom) {
    uint64_t query = model.data[model.count - 1u].canonical;
    CHECK(ops->delete_record(accumulator, query) == BCF_OK);
    model_delete_longest(ops, fronts, &model, query);
  }
  require_filter(ops, accumulator, &model);

  g_case = "post-chain-persistence-merge";
  void *loaded = persistence_roundtrip(ops, accumulator, &model);
  logical_records_t extra_model = generated_records(
      ops, fronts, 3u, 17u, seed ^ UINT64_C(0xcbbb9d5dc1059ed8));
  void *extra = restore_checked(ops, &extra_model, 3u, &options);
  logical_records_t final_model = records_union(&model, &extra_model);
  void *final = merge_checked(ops, loaded, extra, &options, &final_model);
  for (size_t i = 0u; i < final_model.count;
       i += final_model.count / 7u + 1u)
    CHECK(ops->lookup(final, final_model.data[i].canonical));

  ops->destroy(final);
  records_destroy(&final_model);
  ops->destroy(extra);
  records_destroy(&extra_model);
  ops->destroy(loaded);
  ops->destroy(accumulator);
  records_destroy(&model);
  for (size_t i = 0u; i < SHARDS; ++i) {
    ops->destroy(filters[i]);
    records_destroy(&models[i]);
  }
}

static void run_algebra(void) {
  static const uint64_t seeds[] = {
      UINT64_C(42), UINT64_C(0x9e3779b97f4a7c15)};
  for (size_t seed = 0u; seed < sizeof(seeds) / sizeof(seeds[0]); ++seed) {
    g_seed = seeds[seed];
    for (size_t i = 0u; i < sizeof(profiles) / sizeof(profiles[0]); ++i) {
      test_algebra_profile(&profiles[i]);
      test_level_change_profile(&profiles[i]);
      test_unequal_level_direct_profile(&profiles[i]);
      test_forced_replay_profile(&profiles[i]);
    }
  }
}

static void run_chains(void) {
  static const uint64_t seeds[] = {
      UINT64_C(42), UINT64_C(104729), UINT64_C(0x243f6a8885a308d3),
      UINT64_C(0x9e3779b97f4a7c15)};
  for (size_t seed = 0u; seed < sizeof(seeds) / sizeof(seeds[0]); ++seed)
    for (size_t i = 0u; i < sizeof(profiles) / sizeof(profiles[0]); ++i)
      test_chain_profile(&profiles[i], seeds[seed]);
}

int bcf_case_merge_algebra(void) {
  run_algebra();
  return 0;
}

int bcf_case_merge_chain(void) {
  run_chains();
  return 0;
}
