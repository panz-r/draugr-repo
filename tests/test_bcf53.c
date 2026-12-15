#ifdef DRAUGR_BCF_PUBLIC_ONLY
#include "draugr/bcf_filter.h"
#ifdef DRAUGR_BCF_PUBLIC_CONCURRENCY
#include "bcf_public_concurrency.h"
#endif
enum {
  BCF53_M = 53,
  BCF53_FRONT_CAPACITY = 51,
  BCF53_REM_BITS = 8,
  BCF36_M = 36,
  BCF36_FRONT_CAPACITY = 28,
  BCF36_REM_BITS = 16,
  BCF52T_M = 52,
  BCF52T_FRONT_CAPACITY = 51,
  BCF52T_REM_BITS = 8,
  BCF_MAX_FRONT_BUCKETS = 1UL << 30
};
#else
#include "draugr/bcf_internal.h"
#endif

#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef DRAUGR_BCF_FAULT_ALLOC
void *__real_malloc(size_t size);
void *__real_calloc(size_t count, size_t size);
void *__real_realloc(void *pointer, size_t size);
void *__real_aligned_alloc(size_t alignment, size_t size);
void __real_free(void *pointer);
static _Thread_local bool fault_armed, fault_injecting, fault_triggered;
static _Thread_local size_t fault_call, fault_at, fault_outstanding;
static _Thread_local void *fault_ledger[256];
static void fault_add(void *pointer) {
  if (fault_armed && pointer != NULL) {
    assert(fault_outstanding < 256u);
    fault_ledger[fault_outstanding++] = pointer;
  }
}
static void fault_remove(void *pointer) {
  if (!fault_armed || pointer == NULL)
    return;
  for (size_t i = 0u; i < fault_outstanding; ++i)
    if (fault_ledger[i] == pointer) {
      fault_ledger[i] = fault_ledger[--fault_outstanding];
      return;
    }
}
static bool fault_now(void) {
  if (!fault_armed || !fault_injecting)
    return false;
  fault_call++;
  fault_triggered |= fault_call == fault_at;
  return fault_call == fault_at;
}
void *__wrap_malloc(size_t size) {
  void *result = fault_now() ? NULL : __real_malloc(size);
  fault_add(result);
  return result;
}
void *__wrap_calloc(size_t count, size_t size) {
  void *result = fault_now() ? NULL : __real_calloc(count, size);
  fault_add(result);
  return result;
}
void *__wrap_realloc(void *pointer, size_t size) {
  if (fault_now())
    return NULL;
  void *result = __real_realloc(pointer, size);
  if (result != NULL) {
    fault_remove(pointer);
    fault_add(result);
  } else if (size == 0u) {
    fault_remove(pointer);
  }
  return result;
}
void *__wrap_aligned_alloc(size_t alignment, size_t size) {
  void *result = fault_now() ? NULL : __real_aligned_alloc(alignment, size);
  fault_add(result);
  return result;
}
void __wrap_free(void *pointer) {
  fault_remove(pointer);
  __real_free(pointer);
}
static void fault_begin(size_t fail_at) {
  fault_call = fault_outstanding = 0u;
  fault_at = fail_at;
  fault_triggered = false;
  fault_armed = fault_injecting = true;
}
static size_t fault_pause(void) {
  fault_injecting = false;
  return fault_call;
}
static void fault_end(void) {
  assert(fault_outstanding == 0u);
  fault_armed = fault_injecting = false;
}
#endif

/* A single _Generic association list is ill-formed if any two public handle
 * types are compatible.  Keep this in the reused test source so production,
 * portable, and scalar-only public-header builds all enforce type isolation. */
#define BCF_PUBLIC_TYPE_ID(value_)                                             \
  _Generic((value_), struct bcf53_t *: 1, struct bcf36_t *: 2, struct bcf52t_t *: 3,               \
           struct bcf53x_t *: 4, struct bcf36x_t *: 5, struct bcf52tx_t *: 6)
_Static_assert(BCF_PUBLIC_TYPE_ID((struct bcf53_t *)0) == 1,
               "struct bcf53_t must be a distinct public handle type");
_Static_assert(BCF_PUBLIC_TYPE_ID((struct bcf36_t *)0) == 2,
               "struct bcf36_t must be a distinct public handle type");
_Static_assert(BCF_PUBLIC_TYPE_ID((struct bcf52t_t *)0) == 3,
               "struct bcf52t_t must be a distinct public handle type");
_Static_assert(BCF_PUBLIC_TYPE_ID((struct bcf53x_t *)0) == 4,
               "struct bcf53x_t must be a distinct public handle type");
_Static_assert(BCF_PUBLIC_TYPE_ID((struct bcf36x_t *)0) == 5,
               "struct bcf36x_t must be a distinct public handle type");
_Static_assert(BCF_PUBLIC_TYPE_ID((struct bcf52tx_t *)0) == 6,
               "struct bcf52tx_t must be a distinct public handle type");
#undef BCF_PUBLIC_TYPE_ID

#ifdef DRAUGR_BCF_PUBLIC_ONLY
#ifdef DRAUGR_BCF_TESTING
#error "the production public-API test must not enable DRAUGR_BCF_TESTING"
#endif
typedef struct {
  size_t count;
  size_t stop_after;
} public_enum_count_t;

typedef struct {
  uint64_t *values;
  size_t count, capacity;
} public_snapshot_t;

static bool collect_public_fingerprint(uint64_t fingerprint, void *opaque) {
  public_snapshot_t *snapshot = opaque;
  if (snapshot->count == snapshot->capacity) {
    size_t next = snapshot->capacity ? snapshot->capacity * 2u : 64u;
    snapshot->values =
        realloc(snapshot->values, next * sizeof(*snapshot->values));
    assert(snapshot->values != NULL);
    snapshot->capacity = next;
  }
  snapshot->values[snapshot->count++] = fingerprint;
  return true;
}

static int compare_public_fingerprint(const void *left, const void *right) {
  uint64_t a = *(const uint64_t *)left, b = *(const uint64_t *)right;
  return (a > b) - (a < b);
}

static void sort_public_snapshot(public_snapshot_t *snapshot) {
  if (snapshot->count > 1u)
    qsort(snapshot->values, snapshot->count, sizeof(*snapshot->values),
          compare_public_fingerprint);
}

static bool equal_public_snapshots(public_snapshot_t *left,
                                   public_snapshot_t *right) {
  sort_public_snapshot(left);
  sort_public_snapshot(right);
  return left->count == right->count &&
         (left->count == 0u ||
          memcmp(left->values, right->values,
                 left->count * sizeof(*left->values)) == 0);
}

static void append_public_snapshot(public_snapshot_t *destination,
                                   const public_snapshot_t *source) {
  while (destination->capacity < destination->count + source->count) {
    destination->capacity =
        destination->capacity ? destination->capacity * 2u : 64u;
    destination->values =
        realloc(destination->values,
                destination->capacity * sizeof(*destination->values));
    assert(destination->values != NULL);
  }
  memcpy(destination->values + destination->count, source->values,
         source->count * sizeof(*source->values));
  destination->count += source->count;
}

static void destroy_public_snapshot(public_snapshot_t *snapshot) {
  free(snapshot->values);
  *snapshot = (public_snapshot_t){0};
}

static bool count_public_fingerprint(uint64_t fingerprint, void *opaque) {
  public_enum_count_t *count = opaque;
  (void)fingerprint;
  count->count++;
  return count->stop_after == 0u || count->count < count->stop_after;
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

/* Public-only fixtures: constructing a chosen logical-stream level is a restore
 * test, not a public expansion operation. No internal layouts or gates are used. */
typedef struct {
  void *records;
  size_t count, capacity;
} public_restore_buffer_t;

static bool public_restore_fixed_record(uint64_t fingerprint, void *opaque) {
  public_restore_buffer_t *buffer = opaque;
  if (buffer->count == buffer->capacity) return false;
  ((uint64_t *)buffer->records)[buffer->count++] = fingerprint;
  return true;
}

static bool public_restore_x_record(uint64_t fingerprint, uint32_t tag,
                                     void *opaque) {
  public_restore_buffer_t *buffer = opaque;
  if (buffer->count == buffer->capacity) return false;
  ((bcf_x_fingerprint_t *)buffer->records)[buffer->count++] =
      (bcf_x_fingerprint_t){fingerprint, tag};
  return true;
}

#define PUBLIC_RESTORE_FIXTURE(prefix, record_type, callback_)                 \
  static struct prefix##_t *prefix##_test_create(size_t fronts) {             \
    bcf_options_t options = BCF_OPTIONS_INIT(fronts, 0u);                     \
    return prefix##_create(&options, NULL);                                  \
  }                                                                          \
  static struct prefix##_t *prefix##_test_restore_next(struct prefix##_t *f, \
                                                        bcf_err_t *error) { \
    bcf_info_t info;                                                         \
    bcf_err_t status = prefix##_get_info(f, &info);                           \
    if (error != NULL) *error = status;                                     \
    if (status != BCF_OK) return NULL;                                      \
    bcf_options_t options = BCF_OPTIONS_INIT(info.base_front_buckets,         \
                                             info.level + 1u);              \
    bcf_plan_t plan;                                                        \
    status = prefix##_plan(&options, &plan);                                \
    if (error != NULL) *error = status;                                     \
    if (status != BCF_OK) return NULL;                                      \
    public_restore_buffer_t buffer = {NULL, 0u, info.count};                 \
    if (info.count > SIZE_MAX / sizeof(record_type)) {                      \
      if (error != NULL) *error = BCF_ERR_OVERFLOW;                          \
      return NULL;                                                          \
    }                                                                        \
    if (info.count != 0u) {                                                 \
      buffer.records = malloc(info.count * sizeof(record_type));            \
      if (buffer.records == NULL) {                                        \
        if (error != NULL) *error = BCF_ERR_ALLOC;                           \
        return NULL;                                                        \
      }                                                                      \
    }                                                                        \
    status = prefix##_enumerate(f, callback_, &buffer);                      \
    struct prefix##_t *result = NULL;                                       \
    if (status == BCF_OK && buffer.count == info.count) {                    \
      bcf_record_stream_info_t stream = {1u, info.profile,                   \
          info.base_front_buckets, info.base_remainder_bits,                \
          info.level + 1u, info.count};                                     \
      result = prefix##_restore(&stream, buffer.records, buffer.count,       \
                                  &options, &status);                       \
    } else {                                                                \
      status = BCF_ERR_INTEGRITY;                                           \
    }                                                                        \
    free(buffer.records);                                                   \
    if (error != NULL) *error = status;                                     \
    return result;                                                          \
  }                                                                          \
  static struct prefix##_t *prefix##_test_merge(struct prefix##_t *a,        \
      struct prefix##_t *b, bcf_err_t *error) {                              \
    bcf_info_t ai, bi;                                                       \
    if (prefix##_get_info(a, &ai) != BCF_OK ||                              \
        prefix##_get_info(b, &bi) != BCF_OK) {                              \
      if (error != NULL) *error = BCF_ERR_INVALID_PARAM;                     \
      return NULL;                                                          \
    }                                                                        \
    uint32_t level = ai.level > bi.level ? ai.level : bi.level;              \
    bcf_options_t options = BCF_OPTIONS_INIT(ai.base_front_buckets, level + 1u); \
    return prefix##_merge(a, b, &options, error);                            \
  }
PUBLIC_RESTORE_FIXTURE(bcf53, uint64_t, public_restore_fixed_record)
PUBLIC_RESTORE_FIXTURE(bcf36, uint64_t, public_restore_fixed_record)
PUBLIC_RESTORE_FIXTURE(bcf52t, uint64_t, public_restore_fixed_record)
PUBLIC_RESTORE_FIXTURE(bcf53x, bcf_x_fingerprint_t, public_restore_x_record)
PUBLIC_RESTORE_FIXTURE(bcf36x, bcf_x_fingerprint_t, public_restore_x_record)
PUBLIC_RESTORE_FIXTURE(bcf52tx, bcf_x_fingerprint_t, public_restore_x_record)
#undef PUBLIC_RESTORE_FIXTURE

#define DEFINE_PUBLIC_INSERT_FIXED(prefix)                                    \
  static bcf_err_t prefix##_public_insert(struct prefix##_t *filter,          \
                                           uint64_t key) {                     \
    return prefix##_insert(filter, key);                                       \
  }

#define DEFINE_PUBLIC_INSERT_X(prefix)                                        \
  static bcf_err_t prefix##_public_insert(struct prefix##_t *filter,          \
                                           uint64_t key) {                     \
    return prefix##_insert(filter, key, NULL);                                 \
  }

DEFINE_PUBLIC_INSERT_FIXED(bcf53)
DEFINE_PUBLIC_INSERT_FIXED(bcf36)
DEFINE_PUBLIC_INSERT_FIXED(bcf52t)
DEFINE_PUBLIC_INSERT_X(bcf53x)
DEFINE_PUBLIC_INSERT_X(bcf36x)
DEFINE_PUBLIC_INSERT_X(bcf52tx)
#undef DEFINE_PUBLIC_INSERT_FIXED
#undef DEFINE_PUBLIC_INSERT_X

#define EXERCISE_PUBLIC_VARIANT(prefix, capacity_fn, mini_count, remainder_bits, \
                                dynamic_x, enumerate_, insert_)                 \
  do {                                                                         \
    const uint64_t boundary[] = {0u, 1u, UINT64_MAX, UINT64_MAX - 1u};         \
    {                                                                         \
      bcf_options_t options = BCF_OPTIONS_INIT(4u, 3u);                       \
      bcf_err_t error;                                                       \
      struct prefix##_t *managed = prefix##_create(&options, &error);         \
      assert(managed != NULL && error == BCF_OK);                            \
      struct prefix##_t *address = managed;                                  \
      uint64_t growth_keys[700];                                             \
      for (size_t i = 0u; i < 700u; ++i) {                                  \
        growth_keys[i] = (i + 1u) * UINT64_C(0xd6e8feb86659fd93);             \
        assert(insert_(managed, growth_keys[i]) == BCF_OK);                    \
      }                                                                       \
      bcf_info_t info;                                                       \
      assert(prefix##_get_info(managed, &info) == BCF_OK);                    \
      assert(managed == address && info.level > 0u && info.level <= 3u);      \
      assert(info.count == 700u && info.base_front_buckets == 4u);            \
      assert(prefix##_validate(managed));                                    \
      for (size_t i = 0u; i < 700u; ++i)                                   \
        assert(prefix##_lookup(managed, growth_keys[i]));                     \
      uint32_t saved_level = info.level;                                     \
      assert(prefix##_reset(managed) == BCF_OK);                              \
      assert(prefix##_get_info(managed, &info) == BCF_OK);                    \
      assert(info.count == 0u && info.level == saved_level &&                 \
             info.max_expansions == options.max_expansions);                  \
      prefix##_destroy(managed);                                             \
    }                                                                         \
    prefix##_destroy(NULL);                                                    \
    assert(prefix##_test_create(0u) == NULL);                                       \
    assert(prefix##_test_create(BCF_MAX_FRONT_BUCKETS + 1u) == NULL);               \
    assert(prefix##_reset(NULL) == BCF_ERR_INVALID_PARAM);                     \
    assert(insert_(NULL, 1u) == BCF_ERR_INVALID_PARAM);                        \
    assert(!prefix##_lookup(NULL, 1u));                                        \
    assert(prefix##_delete(NULL, 1u) == BCF_ERR_INVALID_PARAM);                \
    assert(prefix##_batch_insert(NULL, NULL, 0u).completed == 0u);                       \
    assert(prefix##_batch_insert(NULL, boundary, 1u).completed == 0u);                   \
    assert(prefix##_batch_query(NULL, NULL, 0u) == 0u);                        \
    assert(prefix##_batch_query(NULL, boundary, 1u) == 0u);                    \
    assert(prefix##_batch_delete(NULL, NULL, 0u).completed == 0u);                       \
    assert(prefix##_batch_delete(NULL, boundary, 1u).completed == 0u);                   \
    assert(enumerate_(NULL, count_public_fingerprint, NULL) ==                  \
           BCF_ERR_INVALID_PARAM);                                             \
    const uint32_t maximum_level =                                             \
        (dynamic_x) ? 3u : (uint32_t)(remainder_bits) - 1u;                    \
    for (uint32_t level = 0u; level <= maximum_level; ++level) {               \
      uint64_t keys[128];                                                      \
      struct prefix##_t *filter = prefix##_test_create(16u);                               \
      assert(filter != NULL);                                                  \
      assert(prefix##_batch_insert(filter, NULL, 1u).completed == 0u);                   \
      assert(prefix##_batch_query(filter, NULL, 1u) == 0u);                    \
      assert(prefix##_batch_delete(filter, NULL, 1u).completed == 0u);                   \
      assert(prefix##_count(filter) == 0u && prefix##_validate(filter));       \
      for (uint32_t depth = 0u; depth < level; ++depth) {                      \
        bcf_err_t expand_error = BCF_ERR_INTEGRITY;                            \
        struct prefix##_t *next = prefix##_test_restore_next(filter, &expand_error);             \
        assert(next != NULL && expand_error == BCF_OK);                        \
        prefix##_destroy(filter);                                              \
        filter = next;                                                         \
      }                                                                        \
      for (size_t i = 0u; i < 128u; ++i) {                                     \
        keys[i] = (i + 1u) * UINT64_C(0x9e3779b97f4a7c15) ^                    \
                  ((uint64_t)level << 56u);                                    \
        assert(insert_(filter, keys[i]) == BCF_OK);                            \
      }                                                                        \
      for (size_t i = 0u; i < sizeof(boundary) / sizeof(boundary[0]); ++i) {   \
        assert(insert_(filter, boundary[i]) == BCF_OK);                        \
        assert(prefix##_lookup(filter, boundary[i]));                          \
      }                                                                        \
      uint64_t alias_period = ((uint64_t)16u * (mini_count))                   \
                              << (remainder_bits);                             \
      const uint64_t alias_base = UINT64_C(0x35a);                             \
      for (size_t i = 0u; i < 4u; ++i) {                                       \
        uint64_t alias =                                                       \
            (dynamic_x) ? alias_base : alias_base + alias_period * (i + 1u);   \
        assert(insert_(filter, alias) == BCF_OK);                              \
        assert(prefix##_lookup(filter, alias_base));                           \
      }                                                                        \
      assert(prefix##_count(filter) == 136u);                                  \
      assert(prefix##_validate(filter));                                       \
      assert(capacity_fn(filter) >= 136u);                                     \
      assert(prefix##_load_factor(filter) > 0.0);                              \
      assert(prefix##_logical_bytes(filter) != 0u);                            \
      assert(prefix##_allocated_bytes(filter) >=                               \
             prefix##_logical_bytes(filter));                                  \
      assert(prefix##_batch_query(filter, keys, 64u) == UINT64_MAX);           \
      assert(prefix##_batch_query(filter, keys + 64u, 64u) == UINT64_MAX);     \
      assert(prefix##_batch_query(filter, keys, 65u) == 0u);                   \
      public_enum_count_t enumeration = {0};                                   \
      assert(enumerate_(filter, count_public_fingerprint,                      \
                                &enumeration) == BCF_OK);                      \
      assert(enumeration.count == 136u);                                       \
      public_enum_count_t stopped = {.stop_after = 5u};                        \
      assert(enumerate_(filter, count_public_fingerprint, &stopped) ==         \
             BCF_ERR_STOPPED);                                                 \
      assert(stopped.count == 5u && prefix##_count(filter) == 136u);           \
      for (size_t i = 0u; i < 128u; ++i)                                       \
        assert(prefix##_lookup(filter, keys[i]));                              \
      if (level == maximum_level) {                                            \
        public_snapshot_t terminal_before = {0}, terminal_after = {0};         \
        assert(enumerate_(filter, collect_public_fingerprint,                  \
                                  &terminal_before) == BCF_OK);                \
        bcf_err_t terminal_error = BCF_OK;                                     \
        struct prefix##_t *rejected = prefix##_test_restore_next(filter, &terminal_error);       \
        assert(rejected == NULL && terminal_error == BCF_ERR_INVALID_PARAM);   \
        assert(enumerate_(filter, collect_public_fingerprint,                  \
                                  &terminal_after) == BCF_OK);                 \
        assert(equal_public_snapshots(&terminal_before, &terminal_after));     \
        destroy_public_snapshot(&terminal_before);                             \
        destroy_public_snapshot(&terminal_after);                              \
      }                                                                        \
      for (size_t i = 0u; i < 128u; ++i)                                       \
        assert(prefix##_delete(filter, keys[i]) == BCF_OK);                    \
      for (size_t i = 0u; i < sizeof(boundary) / sizeof(boundary[0]); ++i)     \
        assert(prefix##_delete(filter, boundary[i]) == BCF_OK);                \
      for (size_t i = 0u; i < 4u; ++i)                                         \
        assert(prefix##_delete(filter,                                         \
                               (dynamic_x)                                     \
                                   ? alias_base                                \
                                   : alias_base + alias_period * (4u - i)) ==  \
               BCF_OK);                                                        \
      assert(prefix##_count(filter) == 0u && prefix##_validate(filter));       \
      assert(prefix##_reset(filter) == BCF_OK);                                \
      prefix##_destroy(filter);                                                \
    }                                                                          \
    static const size_t batch_sizes[] = {0u, 1u, 63u, 64u, 65u};               \
    for (size_t s = 0u; s < sizeof(batch_sizes) / sizeof(batch_sizes[0]);      \
         ++s) {                                                                \
      uint64_t keys[65];                                                       \
      for (size_t i = 0u; i < 65u; ++i)                                        \
        keys[i] = (i + 17u) * UINT64_C(0xd6e8feb86659fd93);                    \
      struct prefix##_t *batch = prefix##_test_create(32u);                                \
      assert(batch != NULL);                                                   \
      assert(prefix##_batch_insert(batch, keys, batch_sizes[s]).completed ==             \
             batch_sizes[s]);                                                  \
      if (batch_sizes[s] <= 64u) {                                             \
        uint64_t expected =                                                    \
            batch_sizes[s] == 64u                                              \
                ? UINT64_MAX                                                   \
                : (batch_sizes[s] == 0u                                        \
                       ? 0u                                                    \
                       : (UINT64_C(1) << batch_sizes[s]) - 1u);                \
        assert(prefix##_batch_query(batch, keys, batch_sizes[s]) == expected); \
      } else {                                                                 \
        assert(prefix##_batch_query(batch, keys, batch_sizes[s]) == 0u);       \
        for (size_t i = 0u; i < batch_sizes[s]; ++i)                           \
          assert(prefix##_lookup(batch, keys[i]));                             \
      }                                                                        \
      assert(prefix##_batch_delete(batch, keys, batch_sizes[s]).completed ==             \
             batch_sizes[s]);                                                  \
      assert(prefix##_count(batch) == 0u && prefix##_validate(batch));         \
      prefix##_destroy(batch);                                                 \
    }                                                                          \
    struct prefix##_t *left = prefix##_test_create(8u);                                    \
    struct prefix##_t *right = prefix##_test_create(8u);                                   \
    struct prefix##_t *wrong_geometry = prefix##_test_create(9u);                          \
    assert(left != NULL && right != NULL && wrong_geometry != NULL);           \
    uint64_t merge_keys[64];                                                   \
    for (size_t i = 0u; i < 64u; ++i) {                                        \
      merge_keys[i] = (i + 101u) * UINT64_C(0xa0761d6478bd642f);               \
      assert(insert_(i & 1u ? left : right, merge_keys[i]) == BCF_OK);         \
    }                                                                          \
    bcf_err_t merge_error = BCF_ERR_INTEGRITY;                                  \
    assert(prefix##_test_merge(left, wrong_geometry, &merge_error) == NULL);        \
    assert(merge_error == BCF_ERR_INVALID_PARAM);                               \
    struct prefix##_t *ab = prefix##_test_merge(left, right, &merge_error);         \
    assert(merge_error == BCF_OK);                                              \
    struct prefix##_t *ba = prefix##_test_merge(right, left, &merge_error);         \
    assert(merge_error == BCF_OK);                                              \
    struct prefix##_t *aa = prefix##_test_merge(left, left, &merge_error);          \
    assert(merge_error == BCF_OK);                                              \
    assert(ab != NULL && ba != NULL && aa != NULL &&                           \
           prefix##_count(ab) == 64u && prefix##_count(ba) == 64u &&           \
           prefix##_count(aa) == 64u);                                         \
    public_snapshot_t left_contents = {0}, right_contents = {0};               \
    public_snapshot_t expected_merge = {0}, ab_contents = {0},                 \
                      ba_contents = {0};                                       \
    public_snapshot_t expected_self = {0}, aa_contents = {0};                  \
    public_snapshot_t left_after = {0}, right_after = {0};                     \
    assert(enumerate_(left, collect_public_fingerprint,                        \
                              &left_contents) == BCF_OK);                      \
    assert(enumerate_(right, collect_public_fingerprint,                       \
                              &right_contents) == BCF_OK);                     \
    append_public_snapshot(&expected_merge, &left_contents);                   \
    append_public_snapshot(&expected_merge, &right_contents);                  \
    assert(enumerate_(ab, collect_public_fingerprint, &ab_contents) ==         \
           BCF_OK);                                                            \
    assert(enumerate_(ba, collect_public_fingerprint, &ba_contents) ==         \
           BCF_OK);                                                            \
    append_public_snapshot(&expected_self, &left_contents);                    \
    append_public_snapshot(&expected_self, &left_contents);                    \
    assert(enumerate_(aa, collect_public_fingerprint, &aa_contents) ==         \
           BCF_OK);                                                            \
    assert(equal_public_snapshots(&expected_merge, &ab_contents));             \
    assert(equal_public_snapshots(&expected_merge, &ba_contents));             \
    assert(equal_public_snapshots(&expected_self, &aa_contents));              \
    assert(enumerate_(left, collect_public_fingerprint,                        \
                              &left_after) == BCF_OK);                         \
    assert(enumerate_(right, collect_public_fingerprint,                       \
                              &right_after) == BCF_OK);                        \
    assert(equal_public_snapshots(&left_contents, &left_after));               \
    assert(equal_public_snapshots(&right_contents, &right_after));             \
    for (size_t i = 0u; i < 64u; ++i) {                                        \
      assert(prefix##_lookup(ab, merge_keys[i]));                              \
      assert(prefix##_lookup(ba, merge_keys[i]));                              \
    }                                                                          \
    prefix##_destroy(ba);                                                      \
    prefix##_destroy(ab);                                                      \
    prefix##_destroy(aa);                                                      \
    prefix##_destroy(wrong_geometry);                                          \
    prefix##_destroy(right);                                                   \
    prefix##_destroy(left);                                                    \
    destroy_public_snapshot(&left_contents);                                   \
    destroy_public_snapshot(&right_contents);                                  \
    destroy_public_snapshot(&expected_merge);                                  \
    destroy_public_snapshot(&ab_contents);                                     \
    destroy_public_snapshot(&ba_contents);                                     \
    destroy_public_snapshot(&expected_self);                                   \
    destroy_public_snapshot(&aa_contents);                                     \
    destroy_public_snapshot(&left_after);                                      \
    destroy_public_snapshot(&right_after);                                     \
    for (uint32_t level = 0u; level <= 3u; ++level) {                          \
      uint64_t accepted[8192];                                                 \
      size_t accepted_count = 0u;                                              \
      unsigned failures = 0u;                                                  \
      struct prefix##_t *full = prefix##_test_create(1u);                                  \
      assert(full != NULL);                                                    \
      for (uint32_t depth = 0u; depth < level; ++depth) {                      \
        bcf_err_t expand_error = BCF_ERR_INTEGRITY;                            \
        struct prefix##_t *next = prefix##_test_restore_next(full, &expand_error);               \
        assert(next != NULL && expand_error == BCF_OK);                        \
        prefix##_destroy(full);                                                \
        full = next;                                                           \
      }                                                                        \
      for (uint64_t i = 1u; i <= 8192u && failures < 4u; ++i) {                \
        uint64_t key = i * UINT64_C(0xe7037ed1a0b428db);                       \
        size_t before = prefix##_count(full);                                  \
        public_snapshot_t before_contents = {0};                               \
        assert(enumerate_(full, collect_public_fingerprint,                    \
                                  &before_contents) == BCF_OK);                \
        bcf_err_t status = insert_(full, key);                                 \
        if (status == BCF_OK) {                                                \
          accepted[accepted_count++] = key;                                    \
          destroy_public_snapshot(&before_contents);                           \
        } else {                                                               \
          assert(status == BCF_ERR_FULL && prefix##_count(full) == before);    \
          public_snapshot_t after_contents = {0};                              \
          assert(enumerate_(full, collect_public_fingerprint,                  \
                                    &after_contents) == BCF_OK);               \
          assert(equal_public_snapshots(&before_contents, &after_contents));   \
          destroy_public_snapshot(&before_contents);                           \
          destroy_public_snapshot(&after_contents);                            \
          ++failures;                                                          \
          for (size_t j = 0u; j < accepted_count; ++j)                         \
            assert(prefix##_lookup(full, accepted[j]));                        \
        }                                                                      \
      }                                                                        \
      assert(failures == 4u && prefix##_validate(full));                       \
      prefix##_destroy(full);                                                  \
    }                                                                          \
  } while (0)

static uint64_t public_differential_random(uint64_t *state) {
  *state += UINT64_C(0x9e3779b97f4a7c15);
  uint64_t value = *state;
  value = (value ^ (value >> 30u)) * UINT64_C(0xbf58476d1ce4e5b9);
  value = (value ^ (value >> 27u)) * UINT64_C(0x94d049bb133111eb);
  return value ^ (value >> 31u);
}

typedef struct {
  const char *name;
  uint32_t minibuckets, remainder_bits, front_capacity, maximum_level;
  bool dynamic_x;
  void *(*create)(size_t);
  void (*destroy)(void *);
  bcf_err_t (*insert)(void *, uint64_t);
  bool (*lookup)(void *, uint64_t);
  bcf_err_t (*delete_one)(void *, uint64_t);
  size_t (*count)(void *);
  bool (*validate)(void *);
  size_t (*slot_capacity)(void *);
  bcf_err_t (*enumerate)(const void *, bcf_fingerprint_fn, void *);
  void *(*restore_next)(void *, bcf_err_t *);
  void *(*merge)(void *, void *);
  bcf_err_t (*reset)(void *);
  bcf_batch_result_t (*batch_insert)(void *, const uint64_t *, size_t);
  uint64_t (*batch_query)(void *, const uint64_t *, size_t);
  bcf_batch_result_t (*batch_delete)(void *, const uint64_t *, size_t);
} public_differential_api_t;

#define DEFINE_PUBLIC_DIFFERENTIAL_ADAPTER(prefix, capacity_fn, enumerate_,    \
                                          insert_)                              \
  static void *prefix##_diff_create(size_t n) { return prefix##_test_create(n); }   \
  static void prefix##_diff_destroy(void *f) { prefix##_destroy(f); }          \
  static bcf_err_t prefix##_diff_insert(void *f, uint64_t k) {                 \
    return insert_(f, k);                                                      \
  }                                                                            \
  static bool prefix##_diff_lookup(void *f, uint64_t k) {                      \
    return prefix##_lookup(f, k);                                              \
  }                                                                            \
  static bcf_err_t prefix##_diff_delete(void *f, uint64_t k) {                 \
    return prefix##_delete(f, k);                                              \
  }                                                                            \
  static size_t prefix##_diff_count(void *f) { return prefix##_count(f); } \
  static bool prefix##_diff_validate(void *f) {                          \
    return prefix##_validate(f);                                               \
  }                                                                            \
  static size_t prefix##_diff_capacity(void *f) {                        \
    return capacity_fn(f);                                                      \
  }                                                                            \
  static bcf_err_t prefix##_diff_enumerate(const void *f,                      \
                                            bcf_fingerprint_fn fn, void *ctx) { \
    return enumerate_(f, fn, ctx);                                             \
  }                                                                            \
  static void *prefix##_diff_restore_next(void *f, bcf_err_t *e) {             \
    return prefix##_test_restore_next(f, e);                                              \
  }                                                                            \
  static void *prefix##_diff_merge(void *a, void *b) {             \
    return prefix##_test_merge(a, b, NULL);                                         \
  }                                                                            \
  static bcf_err_t prefix##_diff_reset(void *f) { return prefix##_reset(f); }  \
  static bcf_batch_result_t prefix##_diff_batch_insert(void *f, const uint64_t *v, \
                                            size_t n) {                         \
    return prefix##_batch_insert(f, v, n);                                    \
  }                                                                            \
  static uint64_t prefix##_diff_batch_query(void *f, const uint64_t *v,        \
                                             size_t n) {                        \
    return prefix##_batch_query(f, v, n);                                      \
  }                                                                            \
  static bcf_batch_result_t prefix##_diff_batch_delete(void *f, const uint64_t *v, \
                                            size_t n) {                         \
    return prefix##_batch_delete(f, v, n);                                    \
  }

DEFINE_PUBLIC_DIFFERENTIAL_ADAPTER(bcf53, bcf53_slot_capacity, bcf53_enumerate,
                                   bcf53_public_insert)
DEFINE_PUBLIC_DIFFERENTIAL_ADAPTER(bcf36, bcf36_slot_capacity, bcf36_enumerate,
                                   bcf36_public_insert)
DEFINE_PUBLIC_DIFFERENTIAL_ADAPTER(bcf52t, bcf52t_slot_capacity,
                                   bcf52t_enumerate, bcf52t_public_insert)
DEFINE_PUBLIC_DIFFERENTIAL_ADAPTER(bcf53x, bcf53x_max_x_slot_capacity,
                                   bcf53x_enumerate_as_fingerprint,
                                   bcf53x_public_insert)
DEFINE_PUBLIC_DIFFERENTIAL_ADAPTER(bcf36x, bcf36x_max_x_slot_capacity,
                                   bcf36x_enumerate_as_fingerprint,
                                   bcf36x_public_insert)
DEFINE_PUBLIC_DIFFERENTIAL_ADAPTER(bcf52tx, bcf52tx_max_x_slot_capacity,
                                   bcf52tx_enumerate_as_fingerprint,
                                   bcf52tx_public_insert)
#undef DEFINE_PUBLIC_DIFFERENTIAL_ADAPTER

#define PUBLIC_DIFFERENTIAL_API(prefix, m, rem, capacity, max_level, is_x)     \
  {                                                                            \
    #prefix, (m), (rem), (capacity), (max_level), (is_x),                      \
        prefix##_diff_create, prefix##_diff_destroy, prefix##_diff_insert,     \
        prefix##_diff_lookup, prefix##_diff_delete, prefix##_diff_count,       \
        prefix##_diff_validate, prefix##_diff_capacity,                        \
        prefix##_diff_enumerate, prefix##_diff_restore_next, prefix##_diff_merge,    \
        prefix##_diff_reset, prefix##_diff_batch_insert,                       \
        prefix##_diff_batch_query, prefix##_diff_batch_delete                  \
  }

static const public_differential_api_t public_differential_apis[] = {
    PUBLIC_DIFFERENTIAL_API(bcf53, BCF53_M, BCF53_REM_BITS,
                            BCF53_FRONT_CAPACITY, BCF53_REM_BITS - 1u, false),
    PUBLIC_DIFFERENTIAL_API(bcf36, BCF36_M, BCF36_REM_BITS,
                            BCF36_FRONT_CAPACITY, BCF36_REM_BITS - 1u, false),
    PUBLIC_DIFFERENTIAL_API(bcf52t, BCF52T_M, BCF52T_REM_BITS,
                            BCF52T_FRONT_CAPACITY, BCF52T_REM_BITS - 1u, false),
    PUBLIC_DIFFERENTIAL_API(bcf53x, BCF53_M, BCF53_REM_BITS,
                            BCF53_FRONT_CAPACITY, 3u, true),
    PUBLIC_DIFFERENTIAL_API(bcf36x, BCF36_M, BCF36_REM_BITS,
                            BCF36_FRONT_CAPACITY, 3u, true),
    PUBLIC_DIFFERENTIAL_API(bcf52tx, BCF52T_M, BCF52T_REM_BITS,
                            BCF52T_FRONT_CAPACITY, 3u, true),
};
#undef PUBLIC_DIFFERENTIAL_API

static uint64_t public_canonical_level_zero(
    const public_differential_api_t *api, size_t fronts, uint64_t key) {
  uint64_t period = ((uint64_t)fronts * api->minibuckets)
                    << api->remainder_bits;
  return key % period;
}

static uint64_t public_x_canonical(const public_differential_api_t *api,
                                   size_t base_fronts, uint32_t level,
                                   uint64_t key, uint32_t length) {
  assert(api->dynamic_x && length <= level && level < api->remainder_bits);
  const uint32_t r0 = api->remainder_bits;
  const uint32_t low_bits = r0 - level;
  const uint64_t base_mask = (UINT64_C(1) << r0) - 1u;
  const uint64_t low_mask = (UINT64_C(1) << low_bits) - 1u;
  const uint64_t base_remainder = key & base_mask;
  const uint64_t quotient = key >> r0;
  const uint64_t front_quotient = quotient / api->minibuckets;
  const uint64_t base_minibucket = quotient % api->minibuckets;
  const uint64_t extension_source = front_quotient / base_fronts;
  const uint64_t base_front = front_quotient % base_fronts;
  const uint64_t transformed =
      ((base_front * api->minibuckets + base_minibucket) << level) |
      (base_remainder >> low_bits);
  const uint64_t current_front = transformed / api->minibuckets;
  const uint64_t current_minibucket = transformed % api->minibuckets;
  const uint64_t base_ordinal =
      (current_front * api->minibuckets + current_minibucket) >> level;
  const uint64_t restored_front = base_ordinal / api->minibuckets;
  const uint64_t restored_minibucket = base_ordinal % api->minibuckets;
  const uint64_t extension =
      extension_source & ((UINT64_C(1) << length) - 1u);
  const uint64_t restored_quotient =
      (restored_front + base_fronts * extension) * api->minibuckets +
      restored_minibucket;
  const uint64_t borrowed = transformed & ((UINT64_C(1) << level) - 1u);
  return (restored_quotient << r0) | (borrowed << low_bits) |
         (base_remainder & low_mask);
}

typedef struct {
  const public_differential_api_t *api;
  const uint64_t *live;
  const uint64_t *actual;
  size_t count;
  size_t base_fronts;
  uint32_t level;
  size_t *owner;
  bool *seen;
} public_x_matching_t;

static bool public_x_match_live(public_x_matching_t *matching,
                                size_t live_index) {
  for (uint32_t length = 0u; length <= matching->level; ++length) {
    uint64_t candidate =
        public_x_canonical(matching->api, matching->base_fronts,
                           matching->level, matching->live[live_index], length);
    for (size_t actual_index = 0u; actual_index < matching->count;
         ++actual_index) {
      if (matching->seen[actual_index] ||
          matching->actual[actual_index] != candidate)
        continue;
      matching->seen[actual_index] = true;
      if (matching->owner[actual_index] == SIZE_MAX ||
          public_x_match_live(matching, matching->owner[actual_index])) {
        matching->owner[actual_index] = live_index;
        return true;
      }
    }
  }
  return false;
}

static void public_require_x_multiset(
    const public_differential_api_t *api, const public_snapshot_t *actual,
    const uint64_t *live, size_t live_count, size_t base_fronts,
    uint32_t level) {
  size_t *owner = malloc((live_count ? live_count : 1u) * sizeof(*owner));
  bool *seen = malloc((live_count ? live_count : 1u) * sizeof(*seen));
  assert(owner != NULL && seen != NULL);
  for (size_t i = 0u; i < live_count; ++i)
    owner[i] = SIZE_MAX;
  public_x_matching_t matching = {
      .api = api,       .live = live,       .actual = actual->values,
      .count = live_count, .base_fronts = base_fronts, .level = level,
      .owner = owner,   .seen = seen,
  };
  for (size_t live_index = 0u; live_index < live_count; ++live_index) {
    memset(seen, 0, live_count * sizeof(*seen));
    assert(public_x_match_live(&matching, live_index));
  }
  free(seen);
  free(owner);
}

static uint64_t public_targeted_key(const public_differential_api_t *api,
                                    size_t base_fronts, uint32_t level,
                                    uint32_t front, uint64_t ordinal) {
  uint32_t remainder_bits = api->remainder_bits - level;
  uint64_t mini = ordinal % api->minibuckets;
  uint64_t remainder_mask = (UINT64_C(1) << remainder_bits) - 1u;
  uint64_t low = (ordinal * UINT64_C(0xd6e8feb86659fd93)) & remainder_mask;
  uint64_t canonical =
      (((uint64_t)front * api->minibuckets + mini) << remainder_bits) | low;
  uint64_t current_fronts = (uint64_t)base_fronts << level;
  uint64_t period = (current_fronts * api->minibuckets) << remainder_bits;
  return canonical + period * (ordinal / api->minibuckets + 1u);
}

static void public_require_snapshot(const public_differential_api_t *api,
                                    const void *filter,
                                    public_snapshot_t *snapshot) {
  assert(api->enumerate(filter, collect_public_fingerprint, snapshot) == BCF_OK);
  sort_public_snapshot(snapshot);
}

static void public_require_differential_state(
    const public_differential_api_t *api, void *filter,
    const uint64_t *live, size_t live_count, size_t base_fronts,
    uint32_t level) {
  public_snapshot_t actual = {0};
  public_require_snapshot(api, filter, &actual);
  assert(actual.count == live_count);
  assert(api->count(filter) == live_count);
  assert(api->validate(filter));
  for (size_t i = 0u; i < live_count; ++i)
    assert(api->lookup(filter, live[i]));
  for (size_t i = 0u; i < actual.count; ++i)
    assert(api->lookup(filter, actual.values[i]));
  if (!api->dynamic_x) {
    public_snapshot_t expected = {0};
    expected.values = malloc((live_count ? live_count : 1u) * sizeof(uint64_t));
    assert(expected.values != NULL);
    expected.capacity = live_count ? live_count : 1u;
    expected.count = live_count;
    for (size_t i = 0u; i < live_count; ++i)
      expected.values[i] =
          public_canonical_level_zero(api, base_fronts, live[i]);
    sort_public_snapshot(&expected);
    assert(equal_public_snapshots(&actual, &expected));
    destroy_public_snapshot(&expected);
  } else {
    public_require_x_multiset(api, &actual, live, live_count, base_fronts,
                              level);
  }
  destroy_public_snapshot(&actual);
}

static void run_public_differential_scenario(
    const public_differential_api_t *api, size_t base_fronts, uint32_t level,
    size_t operations, uint64_t seed) {
  void *filter = api->create(base_fronts);
  assert(filter != NULL);
  for (uint32_t depth = 0u; depth < level; ++depth) {
    bcf_err_t error = BCF_ERR_INTEGRITY;
    void *next = api->restore_next(filter, &error);
    assert(next != NULL && error == BCF_OK);
    api->destroy(filter);
    filter = next;
  }

  size_t capacity = api->slot_capacity(filter);
  uint64_t *live = malloc(capacity * sizeof(*live));
  assert(live != NULL);
  size_t live_count = 0u;
  uint64_t initial_batch[16];
  uint32_t current_fronts = (uint32_t)base_fronts << level;
  for (size_t i = 0u; i < 16u; ++i)
    initial_batch[i] = public_targeted_key(
        api, base_fronts, level, (uint32_t)i % current_fronts, i + 4096u);
  assert(api->batch_insert(filter, initial_batch, 16u).completed == 16u);
  memcpy(live, initial_batch, sizeof(initial_batch));
  live_count = 16u;
  size_t pressure = 2u * api->front_capacity + 8u;
  if (pressure > capacity)
    pressure = capacity;
  for (size_t i = 0u; i < pressure; ++i) {
    uint64_t key = public_targeted_key(api, base_fronts, level, 0u, i + 1u);
    bcf_err_t status = api->insert(filter, key);
    assert(status == BCF_OK || status == BCF_ERR_FULL);
    if (status == BCF_OK)
      live[live_count++] = key;
  }
  public_require_differential_state(api, filter, live, live_count, base_fronts,
                                    level);

  uint64_t state = seed ^ ((uint64_t)base_fronts << 32u) ^
                   ((uint64_t)level << 56u) ^
                   (uint64_t)(api - public_differential_apis);
  size_t live_limit = capacity * 4u / 5u;
  if (live_limit < live_count)
    live_limit = live_count;
  for (size_t operation = 0u; operation < operations; ++operation) {
    uint32_t action = (uint32_t)(public_differential_random(&state) % 100u);
    if (live_count == 0u || (action < 55u && live_count < live_limit)) {
      uint64_t key = public_differential_random(&state);
      size_t before_count = live_count;
      public_snapshot_t before = {0};
      public_require_snapshot(api, filter, &before);
      bcf_err_t status = api->insert(filter, key);
      if (status == BCF_OK) {
        live[live_count++] = key;
      } else {
        assert(status == BCF_ERR_FULL && api->count(filter) == before_count);
        public_snapshot_t after = {0};
        public_require_snapshot(api, filter, &after);
        assert(equal_public_snapshots(&before, &after));
        destroy_public_snapshot(&after);
      }
      destroy_public_snapshot(&before);
    } else if (action < 82u) {
      size_t index =
          (size_t)(public_differential_random(&state) % live_count);
      assert(api->lookup(filter, live[index]));
    } else if (action < 96u) {
      size_t index =
          (size_t)(public_differential_random(&state) % live_count);
      assert(api->delete_one(filter, live[index]) == BCF_OK);
      live[index] = live[--live_count];
    } else if (action < 98u) {
      static const size_t batch_sizes[] = {1u,  4u,  15u, 16u, 17u,
                                           31u, 32u, 33u, 63u, 64u,
                                           65u, 80u};
      size_t requested = batch_sizes[public_differential_random(&state) %
                                     (sizeof(batch_sizes) /
                                      sizeof(batch_sizes[0]))];
      size_t n = requested < live_count ? requested : live_count;
      uint64_t batch[80];
      for (size_t i = 0u; i < n; ++i)
        batch[i] = live[live_count - n + i];
      if (n <= 64u) {
        uint64_t expected = n == 64u ? UINT64_MAX
                                     : (UINT64_C(1) << n) - 1u;
        assert(api->batch_query(filter, batch, n) == expected);
      } else {
        assert(api->batch_query(filter, batch, n) == 0u);
      }
      assert(api->batch_delete(filter, batch, n).completed == n);
      live_count -= n;
      public_require_differential_state(api, filter, live, live_count,
                                        base_fronts, level);
    } else {
      uint64_t absent = 0u;
      bool found = false;
      for (unsigned attempt = 0u; attempt < 4096u; ++attempt) {
        absent = public_differential_random(&state);
        if (!api->lookup(filter, absent)) {
          found = true;
          break;
        }
      }
      assert(found);
      public_snapshot_t before = {0}, after = {0};
      public_require_snapshot(api, filter, &before);
      assert(api->delete_one(filter, absent) == BCF_ERR_NOT_FOUND);
      public_require_snapshot(api, filter, &after);
      assert(equal_public_snapshots(&before, &after));
      destroy_public_snapshot(&before);
      destroy_public_snapshot(&after);
    }
    assert(api->count(filter) == live_count);
    if ((operation & 127u) == 127u)
      public_require_differential_state(api, filter, live, live_count,
                                        base_fronts, level);
  }
  public_require_differential_state(api, filter, live, live_count, base_fronts,
                                    level);
  while (live_count != 0u) {
    assert(api->delete_one(filter, live[live_count - 1u]) == BCF_OK);
    --live_count;
  }
  assert(api->count(filter) == 0u && api->validate(filter));
  free(live);
  api->destroy(filter);
}

static void run_public_differential_matrix(size_t operations, uint64_t seed) {
  static const size_t fronts[] = {1u, 7u, 8u, 9u, 64u, 65u};
  size_t scenarios = sizeof(fronts) / sizeof(fronts[0]) * 4u;
  size_t scenario_operations = operations / scenarios;
  if (scenario_operations < 256u)
    scenario_operations = 256u;
  for (size_t variant = 0u;
       variant < sizeof(public_differential_apis) /
                     sizeof(public_differential_apis[0]);
       ++variant)
    for (size_t geometry = 0u; geometry < sizeof(fronts) / sizeof(fronts[0]);
         ++geometry)
      for (uint32_t level = 0u; level <= 3u; ++level)
        run_public_differential_scenario(&public_differential_apis[variant],
                                         fronts[geometry], level,
                                         scenario_operations, seed);
}

static void public_restore_to_level(const public_differential_api_t *api,
                                   void **filter, uint32_t level) {
  for (uint32_t depth = 0u; depth < level; ++depth) {
    bcf_err_t error = BCF_ERR_INTEGRITY;
    void *next = api->restore_next(*filter, &error);
    assert(next != NULL && error == BCF_OK);
    api->destroy(*filter);
    *filter = next;
  }
}

static void public_require_unchanged(const public_differential_api_t *api,
                                     void *filter,
                                     public_snapshot_t *before) {
  public_snapshot_t after = {0};
  public_require_snapshot(api, filter, &after);
  assert(equal_public_snapshots(before, &after));
  assert(api->count(filter) == before->count && api->validate(filter));
  destroy_public_snapshot(&after);
}

/* Transform populated production objects.  The ordinary differential mode
 * deliberately starts at its requested expansion level; this mode closes the
 * complementary gap by moving live records through logical restore and merge. */
static void run_public_transform_scenario(const public_differential_api_t *api,
                                          size_t fronts, uint32_t level,
                                          uint64_t seed) {
  uint64_t left_keys[64], right_keys[64];
  const size_t key_count = api->front_capacity + 4u;
  assert(key_count <= sizeof(left_keys) / sizeof(left_keys[0]));
  void *left = api->create(fronts), *right = api->create(fronts);
  assert(left != NULL && right != NULL);
  public_restore_to_level(api, &left, level);
  public_restore_to_level(api, &right, level);

  for (size_t i = 0u; i < key_count; ++i) {
    /* Exceed the guaranteed front capacity so every production build moves
     * live records through its real backyard during preprocessing. */
    uint64_t seed_offset = (seed & 255u) * 4096u;
    left_keys[i] = public_targeted_key(api, fronts, level, 0u,
                                       i + 1u + seed_offset);
    right_keys[i] = public_targeted_key(api, fronts, level, 0u,
                                        i + 1001u + seed_offset);
  }
  assert(api->batch_insert(left, left_keys, key_count).completed == key_count);
  assert(api->batch_insert(right, right_keys, key_count).completed == key_count);
  /* Multiplicity must survive both a within-source and cross-source duplicate. */
  assert(api->insert(left, left_keys[0]) == BCF_OK);
  assert(api->insert(right, left_keys[0]) == BCF_OK);
  assert(api->count(left) == key_count + 1u);
  assert(api->count(right) == key_count + 1u);

  public_snapshot_t left_before = {0}, right_before = {0};
  public_require_snapshot(api, left, &left_before);
  public_require_snapshot(api, right, &right_before);

  bcf_err_t expand_error = BCF_ERR_INTEGRITY;
  void *expanded = api->restore_next(left, &expand_error);
  if (expanded == NULL || expand_error != BCF_OK)
    fprintf(stderr,
            "production populated restore failed: variant=%s fronts=%zu "
            "level=%u records=%zu error=%d\n",
            api->name, fronts, level, left_before.count, (int)expand_error);
  assert(expanded != NULL && expand_error == BCF_OK);
  public_snapshot_t expanded_contents = {0};
  public_require_snapshot(api, expanded, &expanded_contents);
  assert(equal_public_snapshots(&left_before, &expanded_contents));
  assert(api->count(expanded) == left_before.count && api->validate(expanded));
  public_require_unchanged(api, left, &left_before);

  public_snapshot_t expected_merge = {0};
  append_public_snapshot(&expected_merge, &left_before);
  append_public_snapshot(&expected_merge, &right_before);
  void *merged = api->merge(left, right);
  void *reversed = api->merge(right, left);
  assert(merged != NULL && reversed != NULL);
  public_snapshot_t merged_contents = {0}, reversed_contents = {0};
  public_require_snapshot(api, merged, &merged_contents);
  public_require_snapshot(api, reversed, &reversed_contents);
  assert(equal_public_snapshots(&expected_merge, &merged_contents));
  assert(equal_public_snapshots(&expected_merge, &reversed_contents));
  assert(api->count(merged) == expected_merge.count && api->validate(merged));
  assert(api->count(reversed) == expected_merge.count &&
         api->validate(reversed));
  public_require_unchanged(api, left, &left_before);
  public_require_unchanged(api, right, &right_before);

  /* The transformed object must remain mutable; otherwise a damaged index can
   * remain latent until the first post-transform update. */
  assert(api->batch_delete(expanded, left_keys, 16u).completed == 16u);
  assert(api->batch_insert(expanded, left_keys, 16u).completed == 16u);
  assert(api->batch_query(expanded, left_keys, 16u) == UINT64_C(0xffff));
  assert(api->validate(expanded));
  assert(api->batch_delete(reversed, right_keys, 16u).completed == 16u);
  assert(api->batch_insert(reversed, right_keys, 16u).completed == 16u);
  assert(api->batch_query(reversed, right_keys, 16u) == UINT64_C(0xffff));
  assert(api->count(reversed) == expected_merge.count &&
         api->validate(reversed));
  assert(api->reset(merged) == BCF_OK);
  assert(api->count(merged) == 0u && api->validate(merged));

  destroy_public_snapshot(&left_before);
  destroy_public_snapshot(&right_before);
  destroy_public_snapshot(&expanded_contents);
  destroy_public_snapshot(&expected_merge);
  destroy_public_snapshot(&merged_contents);
  destroy_public_snapshot(&reversed_contents);
  api->destroy(reversed);
  api->destroy(merged);
  api->destroy(expanded);
  api->destroy(right);
  api->destroy(left);
}

static void run_public_infeasible_merge(
    const public_differential_api_t *api) {
  void *left = api->create(1u), *right = api->create(1u);
  const uint64_t key = UINT64_C(0x2a);
  assert(left != NULL && right != NULL);
  while (api->insert(left, key) == BCF_OK)
    ;
  while (api->insert(right, key) == BCF_OK)
    ;
  public_snapshot_t left_before = {0}, right_before = {0};
  public_require_snapshot(api, left, &left_before);
  public_require_snapshot(api, right, &right_before);
  assert(left_before.count != 0u &&
         left_before.count == right_before.count);
  assert(api->merge(left, right) == NULL);
  public_require_unchanged(api, left, &left_before);
  public_require_unchanged(api, right, &right_before);
  destroy_public_snapshot(&left_before);
  destroy_public_snapshot(&right_before);
  api->destroy(right);
  api->destroy(left);
}

static void run_public_transform_matrix(uint64_t seed) {
  static const size_t fronts[] = {1u, 7u, 8u, 9u, 64u, 65u};
  for (size_t variant = 0u;
       variant < sizeof(public_differential_apis) /
                     sizeof(public_differential_apis[0]);
       ++variant) {
    const public_differential_api_t *api = &public_differential_apis[variant];
    for (size_t geometry = 0u; geometry < sizeof(fronts) / sizeof(fronts[0]);
         ++geometry) {
      uint32_t levels[] = {0u, 1u, 2u, 3u, api->maximum_level - 1u};
      for (size_t li = 0u; li < sizeof(levels) / sizeof(levels[0]); ++li) {
        uint32_t level = levels[li];
        bool duplicate = false;
        for (size_t prior = 0u; prior < li; ++prior)
          duplicate |= levels[prior] == level;
        if (duplicate || level >= api->maximum_level ||
            (li == 4u && fronts[geometry] != 1u))
          continue;
        run_public_transform_scenario(api, fronts[geometry], level, seed);
      }
    }
  }
}

static void run_public_infeasible_merges(void) {
  for (size_t i = 0; i < sizeof(public_differential_apis) /
                             sizeof(public_differential_apis[0]); ++i) {
    run_public_infeasible_merge(&public_differential_apis[i]);
  }
}

#ifdef DRAUGR_BCF_FAULT_ALLOC
/* A full aliased ownership domain forces growth in the middle of a decoded
 * chunk. Faults must preserve earlier successful items, not commit its suffix;
 * retry must decode the original hashes against the replacement generation. */
static void run_bcf36_batch_growth_faults(void) {
  const public_differential_api_t *api = &public_differential_apis[1];
  for (size_t prefix = 0u; prefix <= 17u; prefix += 17u) {
    size_t allocations = 0u;
    for (size_t failure = 0u; failure <= allocations; ++failure) {
      const bcf_options_t options = {.struct_size = sizeof(options),
          .initial_front_buckets = 3u, .max_expansions = 2u};
      struct bcf36_t *filter = bcf36_create(&options, NULL);
      assert(filter != NULL);
      const uint64_t duplicate = (UINT64_C(35) << 16u) | UINT64_C(65535);
      uint64_t live[114];
      for (size_t i = 0u; i < 50u; ++i) {
        assert(bcf36_insert(filter, duplicate) == BCF_OK);
        live[i] = duplicate;
      }
      uint64_t keys[64], before[64];
      for (size_t i = 0u; i < 64u; ++i)
        keys[i] = i < prefix ? ((UINT64_C(36) + i) << 16u) | i
            : i < prefix + 14u ? duplicate
            : ((UINT64_C(72) + (i - prefix - 14u) % 36u) << 16u) | i;
      memcpy(before, keys, sizeof(keys));
      memcpy(live + 50u, keys, sizeof(keys));
      bcf_info_t initial;
      assert(bcf36_get_info(filter, &initial) == BCF_OK && initial.level == 0u);
      fault_begin(failure != 0u ? failure : SIZE_MAX);
      bcf_batch_result_t result = bcf36_batch_insert(filter, keys, 64u);
      const size_t calls = fault_pause();
      if (failure == 0u) {
        allocations = calls;
        assert(allocations != 0u);
      } else {
        assert(fault_triggered && calls >= failure);
        assert(result.error == BCF_ERR_ALLOC && result.completed == prefix);
        assert(fault_outstanding == 0u);
        bcf_info_t failed;
        assert(bcf36_get_info(filter, &failed) == BCF_OK);
        assert(failed.level == 0u &&
               failed.allocated_bytes == initial.allocated_bytes);
        public_require_differential_state(api, filter, live, 50u + prefix, 3u, 0u);
        result = bcf36_batch_insert(filter, keys + prefix, 64u - prefix);
      }
      assert(result.error == BCF_OK && result.completed == 64u -
          (failure != 0u ? prefix : 0u));
      public_require_differential_state(api, filter, live, 114u, 3u, 1u);
      bcf_info_t final;
      assert(bcf36_get_info(filter, &final) == BCF_OK && final.level == 1u);
      assert(memcmp(before, keys, sizeof(keys)) == 0);
      bcf36_destroy(filter);
      fault_end();
    }
  }
}

static void run_public_fault_alloc_matrix(void) {
  run_bcf36_batch_growth_faults();
  for (size_t variant = 0u;
       variant < sizeof(public_differential_apis) /
                     sizeof(public_differential_apis[0]);
       ++variant) {
    const public_differential_api_t *api = &public_differential_apis[variant];
    void *left = api->create(7u), *right = api->create(7u);
    assert(left != NULL && right != NULL);
    for (uint64_t i = 0u; i < 96u; ++i) {
      uint64_t key = (i + 1u) * UINT64_C(0x9e3779b97f4a7c15);
      assert(api->insert((i & 1u) ? left : right, key) == BCF_OK);
    }
    public_snapshot_t left_before = {0}, right_before = {0};
    public_require_snapshot(api, left, &left_before);
    public_require_snapshot(api, right, &right_before);

    bcf_err_t error = BCF_ERR_INTEGRITY;
    fault_begin(SIZE_MAX);
    void *result = api->restore_next(left, &error);
    size_t restore_allocations = fault_pause();
    assert(result != NULL && error == BCF_OK && restore_allocations != 0u);
    api->destroy(result);
    fault_end();
    for (size_t fail = 1u; fail <= restore_allocations; ++fail) {
      error = BCF_ERR_INTEGRITY;
      fault_begin(fail);
      result = api->restore_next(left, &error);
      (void)fault_pause();
      assert(fault_triggered && result == NULL && error == BCF_ERR_ALLOC);
      public_require_unchanged(api, left, &left_before);
      fault_end();
    }

    fault_begin(SIZE_MAX);
    result = api->merge(left, right);
    size_t merge_allocations = fault_pause();
    assert(result != NULL && merge_allocations != 0u);
    api->destroy(result);
    fault_end();
    for (size_t fail = 1u; fail <= merge_allocations; ++fail) {
      fault_begin(fail);
      result = api->merge(left, right);
      (void)fault_pause();
      assert(fault_triggered && result == NULL);
      public_require_unchanged(api, left, &left_before);
      public_require_unchanged(api, right, &right_before);
      fault_end();
    }
    destroy_public_snapshot(&left_before);
    destroy_public_snapshot(&right_before);
    api->destroy(right);
    api->destroy(left);
  }
}
#endif

typedef struct {
  uint64_t fingerprint;
  uint32_t retained_x;
  size_t count;
} x_reinsert_capture_t;

static bool capture_x_reinsert_record(uint64_t fingerprint, uint32_t retained_x,
                                      void *opaque) {
  x_reinsert_capture_t *capture = opaque;
  assert(capture->count == 0u);
  capture->fingerprint = fingerprint;
  capture->retained_x = retained_x;
  capture->count++;
  return true;
}

#define EXERCISE_X_PUBLIC_REINSERT(prefix, mini_count, remainder_bits)         \
  do {                                                                          \
    const uint64_t original =                                                  \
        (uint64_t)(mini_count) << (remainder_bits);                             \
    struct prefix##_t *source = prefix##_test_create(1u);                           \
    assert(source != NULL && prefix##_insert(source, original, NULL) ==       \
                               BCF_OK);                                        \
    bcf_err_t error = BCF_ERR_INTEGRITY;                                        \
    struct prefix##_t *expanded = prefix##_test_restore_next(source, &error);             \
    assert(expanded != NULL && error == BCF_OK);                                \
    prefix##_destroy(source);                                                   \
    source = expanded;                                                          \
    x_reinsert_capture_t capture = {0};                                        \
    assert(prefix##_enumerate(source, capture_x_reinsert_record, &capture) ==  \
           BCF_OK);                                                             \
    assert(capture.count == 1u && capture.fingerprint == 0u &&                 \
           capture.retained_x == 0u);                                          \
    struct prefix##_t *restored = prefix##_test_create(1u);                         \
    assert(restored != NULL);                                                   \
    expanded = prefix##_test_restore_next(restored, &error);                               \
    assert(expanded != NULL && error == BCF_OK);                                \
    prefix##_destroy(restored);                                                 \
    restored = expanded;                                                        \
    assert(prefix##_reinsert(restored, capture.fingerprint,                    \
                             capture.retained_x) == BCF_OK);                   \
    assert(prefix##_lookup(restored, original));                                \
    assert(prefix##_reinsert(restored, capture.fingerprint, 2u) ==              \
           BCF_ERR_FULL);                                                       \
    bcf_options_t replay_options = BCF_OPTIONS_INIT(1u, 2u);                    \
    struct prefix##_t *managed = prefix##_create(&replay_options, &error);      \
    assert(managed != NULL && error == BCF_OK);                                \
    assert(prefix##_reinsert(managed, capture.fingerprint, 2u) == BCF_OK);      \
    bcf_info_t replay_info;                                                    \
    assert(prefix##_get_info(managed, &replay_info) == BCF_OK);                 \
    assert(replay_info.level == 2u && replay_info.count == 1u);                 \
    x_reinsert_capture_t replayed = {0};                                       \
    assert(prefix##_enumerate(managed, capture_x_reinsert_record, &replayed) == \
           BCF_OK);                                                            \
    assert(replayed.retained_x == 2u && replayed.fingerprint == capture.fingerprint); \
    prefix##_destroy(managed);                                                 \
    struct prefix##_t *ordinary = prefix##_test_create(1u);                         \
    assert(ordinary != NULL);                                                   \
    expanded = prefix##_test_restore_next(ordinary, &error);                               \
    assert(expanded != NULL && error == BCF_OK);                                \
    prefix##_destroy(ordinary);                                                 \
    ordinary = expanded;                                                        \
    assert(prefix##_insert(ordinary, capture.fingerprint, NULL) == BCF_OK);    \
    assert(!prefix##_lookup(ordinary, original));                               \
    prefix##_destroy(ordinary);                                                 \
    prefix##_destroy(restored);                                                 \
    prefix##_destroy(source);                                                   \
  } while (0)

static void test_public_x_reinsert(void) {
  EXERCISE_X_PUBLIC_REINSERT(bcf53x, BCF53_M, BCF53_REM_BITS);
  EXERCISE_X_PUBLIC_REINSERT(bcf36x, BCF36_M, BCF36_REM_BITS);
  EXERCISE_X_PUBLIC_REINSERT(bcf52tx, BCF52T_M, BCF52T_REM_BITS);
}

#undef EXERCISE_X_PUBLIC_REINSERT

static bool parse_public_u64(const char *text, uint64_t *value) {
  char *end = NULL;
  unsigned long long parsed = strtoull(text, &end, 0);
  if (text[0] == '\0' || end == NULL || *end != '\0')
    return false;
  *value = (uint64_t)parsed;
  return true;
}

int main(int argc, char **argv) {
#ifdef DRAUGR_BCF_PUBLIC_CONCURRENCY
  /* Race selectors must run before any other call initializes dispatch. */
  if (argc == 3 && !strcmp(argv[1], "--constructor-race"))
    return bcf_public_concurrency(argv[2]);
  if (argc == 2 && (!strcmp(argv[1], "--concurrency") ||
                    !strcmp(argv[1], "--sanitizer-concurrency")))
    return bcf_public_concurrency(NULL);
#endif
  const bool production = argc == 2 && !strcmp(argv[1], "--production-suite");
  const bool differential = argc == 2 && !strcmp(argv[1], "--differential-suite");
  const bool transforms = argc == 2 && !strcmp(argv[1], "--transform-suite");
  if (differential || transforms || production) {
    static const uint64_t seeds[] = {0, 42, UINT64_C(11400714819323198485)};
    for (size_t i = 0; i < sizeof(seeds) / sizeof(*seeds); ++i) {
      fprintf(stderr, "BCF public %s seed=%llu\n", argv[1],
              (unsigned long long)seeds[i]);
      if (differential)
        run_public_differential_matrix(30000u, seeds[i]);
      else
        run_public_transform_matrix(seeds[i]);
    }
    if (!differential)
      run_public_infeasible_merges();
    if (!production)
      return 0;
  }
  if (argc >= 2 && strcmp(argv[1], "--differential") == 0) {
    uint64_t operations = 30000u, seed = 42u;
    if (argc > 4 || (argc >= 3 && !parse_public_u64(argv[2], &operations)) ||
        (argc >= 4 && !parse_public_u64(argv[3], &seed)) || operations == 0u ||
        operations > 10000000u) {
      fprintf(stderr, "Usage: %s --differential [operations] [seed]\n",
              argv[0]);
      return 2;
    }
    run_public_differential_matrix((size_t)operations, seed);
    puts("BCF production black-box differential tests: PASS");
    return 0;
  }
  if (argc >= 2 && strcmp(argv[1], "--transforms") == 0) {
    uint64_t seed = 42u;
    if (argc > 3 || (argc == 3 && !parse_public_u64(argv[2], &seed))) {
      fprintf(stderr, "Usage: %s --transforms [seed]\n", argv[0]);
      return 2;
    }
    run_public_transform_matrix(seed);
    run_public_infeasible_merges();
    puts("BCF production populated transformation tests: PASS");
    return 0;
  }
#ifdef DRAUGR_BCF_FAULT_ALLOC
  if (argc == 2 && strcmp(argv[1], "--fault-alloc") == 0) {
    run_public_fault_alloc_matrix();
    puts("BCF production allocation-failure tests: PASS");
    return 0;
  }
#endif
  if (argc != 1 && !production) {
    fprintf(stderr,
            "Usage: %s [--differential [operations] [seed] | "
            "--transforms [seed] | --differential-suite | --transform-suite | --production-suite]\n",
            argv[0]);
    return 2;
  }
  EXERCISE_PUBLIC_VARIANT(bcf53, bcf53_slot_capacity, BCF53_M,
                          BCF53_REM_BITS, false, bcf53_enumerate,
                          bcf53_public_insert);
  EXERCISE_PUBLIC_VARIANT(bcf36, bcf36_slot_capacity, BCF36_M,
                          BCF36_REM_BITS, false, bcf36_enumerate,
                          bcf36_public_insert);
  EXERCISE_PUBLIC_VARIANT(bcf52t, bcf52t_slot_capacity, BCF52T_M,
                          BCF52T_REM_BITS, false, bcf52t_enumerate,
                          bcf52t_public_insert);
  EXERCISE_PUBLIC_VARIANT(bcf53x, bcf53x_max_x_slot_capacity, BCF53_M,
                          BCF53_REM_BITS, true,
                          bcf53x_enumerate_as_fingerprint, bcf53x_public_insert);
  EXERCISE_PUBLIC_VARIANT(bcf36x, bcf36x_max_x_slot_capacity, BCF36_M,
                          BCF36_REM_BITS, true,
                          bcf36x_enumerate_as_fingerprint, bcf36x_public_insert);
  EXERCISE_PUBLIC_VARIANT(bcf52tx, bcf52tx_max_x_slot_capacity, BCF52T_M,
                          BCF52T_REM_BITS, true,
                          bcf52tx_enumerate_as_fingerprint, bcf52tx_public_insert);
  test_public_x_reinsert();
#ifdef DRAUGR_BCF_PUBLIC_CONCURRENCY
  if (production && bcf_public_concurrency(NULL))
    return 1;
#endif
  puts("BCF production public-API tests: PASS");
  return 0;
}

#undef EXERCISE_PUBLIC_VARIANT
#else

enum { THREAD_COUNT = 4, OPERATIONS = 2000 };

static uint64_t bcf53_key(uint64_t i, uint64_t remainder) {
  uint64_t front = i % 64u;
  uint64_t mini = (i / 64u) % BCF53_M;
  return ((front * BCF53_M + mini) << BCF53_REM_BITS) | remainder;
}

static void exercise_bcf53(void *argument) {
  uint64_t remainder = (uint64_t)(uintptr_t)argument + 1u;
  bcf_options_t options = BCF_OPTIONS_INIT(64u, 0u);
  struct bcf53_t *bf = bcf53_create(&options, NULL);
  assert(bf != NULL);

  for (uint64_t i = 0; i < OPERATIONS; i++)
    assert(bcf53_insert(bf, bcf53_key(i, remainder)) == BCF_OK);
  assert(bcf53_count(bf) == OPERATIONS);
  assert(bcf53_validate(bf));

  for (uint64_t i = 0; i < OPERATIONS; i++)
    assert(bcf53_lookup(bf, bcf53_key(i, remainder)));
  for (uint64_t i = 0; i < OPERATIONS; i++)
    assert(bcf53_delete(bf, bcf53_key(i, remainder)) == BCF_OK);

  assert(bcf53_count(bf) == 0);
  assert(bcf53_validate(bf));
  bcf53_destroy(bf);
}

static void exercise_bcf53_x86_kernels(void) {
#if (defined(__x86_64__) || defined(__i386__)) &&                              \
    !defined(DRAUGR_BCF_TEST_SCALAR_ONLY)
  bcf_options_t options = BCF_OPTIONS_INIT(64u, 0u);
  struct bcf53_t *public_bf = bcf53_create(&options, NULL);
  assert(public_bf != NULL);
  bcf_filter_t *bf = bcf53_internal_core(public_bf);
  for (uint64_t i = 0; i < 1500; ++i)
    assert(bcf53_insert(public_bf, bcf53_key(i, i * 29u)) == BCF_OK);

  __builtin_cpu_init();
  bool has_avx2 = __builtin_cpu_supports("avx2");
  bool has_avx512 =
      __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512bw");
  bool has_vbmi = has_avx512 && __builtin_cpu_supports("avx512vbmi");

  bool scalar_results[512];
  assert(bcf_test_runtime_dispatch_select(0));
  assert(!bcf_runtime_dispatch_has_avx512vbmi());
  for (uint64_t i = 0u; i < 512u; ++i)
    scalar_results[i] = bcf53_lookup(public_bf, bcf53_key(i * 13u, i * 17u));
  for (int kernel = 1; kernel <= 2; ++kernel) {
    if (!bcf_test_runtime_dispatch_select(kernel))
      continue;
    if (kernel < 2)
      assert(!bcf_runtime_dispatch_has_avx512vbmi());
    else
      assert(bcf_runtime_dispatch_has_avx512vbmi() == has_vbmi);
    for (uint64_t i = 0u; i < 512u; ++i)
      assert(bcf53_lookup(public_bf, bcf53_key(i * 13u, i * 17u)) ==
             scalar_results[i]);
  }
  assert(bcf_test_runtime_dispatch_select(-1));

  if (has_vbmi) {
    for (uint32_t start = 0; start < BCF53_FRONT_CAPACITY; ++start) {
      for (uint32_t count = 0; count < BCF53_FRONT_CAPACITY - start; ++count) {
        uint8_t expected[64], actual[64];
        for (uint32_t i = 0; i < 64; ++i)
          expected[i] = actual[i] = (uint8_t)(i * 37u + 11u);
        memmove(expected + start + 1u, expected + start, count);
        bcf_shift_u8_right_avx512(actual, start, count);
        assert(memcmp(actual, expected, sizeof(actual)) == 0);
        memmove(expected + start, expected + start + 1u, count);
        bcf_shift_u8_left_avx512(actual, start, count);
        assert(memcmp(actual, expected, sizeof(actual)) == 0);
      }
    }
  }
  for (uint32_t f = 0; f < bf->num_front_buckets; ++f) {
    const uint8_t *bucket =
        bf->front_buckets + (size_t)f * bf->front_bucket_bytes;
    const uint8_t *remainders = bucket + (BCF53_META_BITS + 7u) / 8u;
    for (uint32_t m = 0u; m < BCF53_M; ++m) {
      uint32_t total, start, length, maximum;
      assert(bcf_test_metadata_descriptor(bucket, BCF53_META_BITS, BCF53_M, m,
                                          &total, &start, &length, &maximum));
      (void)total;
      (void)maximum;
      for (uint32_t r = 0; r < 256; r += 17) {
        bool present = false;
        for (uint32_t i = start; i < start + length; ++i)
          present |= remainders[i] == (uint8_t)r;
        if (has_avx2) {
          bool avx2 = bcf53_scan_avx2_whole(bucket, start, length, r);
          assert(avx2 == present);
        }
        if (has_avx512) {
          bool avx512 = bcf53_scan_avx512_whole(bucket, start, length, r);
          assert(avx512 == present);
        }
      }
    }
  }
  bcf53_destroy(public_bf);
#endif
}

static void *thread_main(void *argument) {
  exercise_bcf53(argument);
  return NULL;
}

#ifdef DRAUGR_BCF_FIXED_DRIVER
#include "bcf_fixed_cases.h"
int bcf_case_53(void) {
#else
int main(void) {
#endif
  exercise_bcf53_x86_kernels();
  /* BCF53 is single-threaded per filter. Multiple independent filters may be
   * used by different threads without introducing shared filter state. */
  pthread_t threads[THREAD_COUNT];
  for (uintptr_t i = 0; i < THREAD_COUNT; i++)
    assert(pthread_create(&threads[i], NULL, thread_main, (void *)i) == 0);
  for (size_t i = 0; i < THREAD_COUNT; i++)
    assert(pthread_join(threads[i], NULL) == 0);

  puts("BCF53 variant tests: PASS");
  return 0;
}
#endif
