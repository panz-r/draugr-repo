#include "bcf_management_cases.h"
#include "draugr/bcf_internal.h"
#include "../src/bcf_fixed_management.h"
#include "../src/bcfx_management.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef DRAUGR_BCF_FAULT_ALLOC
/* Keep managed-growth fault injection local to this target.  Allocation is
 * armed only around the triggering insertion, so source setup and snapshots
 * cannot consume a candidate allocation ordinal. */
void *__real_malloc(size_t size);
void *__real_calloc(size_t count, size_t size);
void *__real_realloc(void *pointer, size_t size);
void *__real_aligned_alloc(size_t alignment, size_t size);
void __real_free(void *pointer);

enum { MANAGED_FAULT_LEDGER_CAPACITY = 16 };
static _Thread_local bool managed_fault_armed, managed_fault_injecting;
static _Thread_local bool managed_fault_triggered;
static _Thread_local size_t managed_fault_call, managed_fault_at;
static _Thread_local size_t managed_fault_outstanding;
static _Thread_local void *managed_fault_ledger[MANAGED_FAULT_LEDGER_CAPACITY];

static void managed_fault_track_add(void *pointer) {
  if (!managed_fault_armed || pointer == NULL)
    return;
  assert(managed_fault_outstanding < MANAGED_FAULT_LEDGER_CAPACITY);
  managed_fault_ledger[managed_fault_outstanding++] = pointer;
}

static void managed_fault_track_remove(void *pointer) {
  if (!managed_fault_armed || pointer == NULL)
    return;
  for (size_t i = 0u; i < managed_fault_outstanding; ++i) {
    if (managed_fault_ledger[i] == pointer) {
      managed_fault_ledger[i] =
          managed_fault_ledger[--managed_fault_outstanding];
      return;
    }
  }
}

static bool managed_fault_now(void) {
  if (!managed_fault_armed || !managed_fault_injecting)
    return false;
  ++managed_fault_call;
  if (managed_fault_call != managed_fault_at)
    return false;
  managed_fault_triggered = true;
  return true;
}

void *__wrap_malloc(size_t size) {
  void *pointer = managed_fault_now() ? NULL : __real_malloc(size);
  managed_fault_track_add(pointer);
  return pointer;
}
void *__wrap_calloc(size_t count, size_t size) {
  void *pointer = managed_fault_now() ? NULL : __real_calloc(count, size);
  managed_fault_track_add(pointer);
  return pointer;
}
void *__wrap_realloc(void *pointer, size_t size) {
  if (managed_fault_now())
    return NULL;
  void *replacement = __real_realloc(pointer, size);
  if (replacement != NULL) {
    managed_fault_track_remove(pointer);
    managed_fault_track_add(replacement);
  } else if (size == 0u) {
    managed_fault_track_remove(pointer);
  }
  return replacement;
}
void *__wrap_aligned_alloc(size_t alignment, size_t size) {
  void *pointer =
      managed_fault_now() ? NULL : __real_aligned_alloc(alignment, size);
  managed_fault_track_add(pointer);
  return pointer;
}
void __wrap_free(void *pointer) {
  managed_fault_track_remove(pointer);
  __real_free(pointer);
}

static void managed_fault_begin(size_t at) {
  managed_fault_call = 0u;
  managed_fault_at = at;
  managed_fault_triggered = false;
  managed_fault_outstanding = 0u;
  managed_fault_armed = managed_fault_injecting = true;
}

static size_t managed_fault_pause(void) {
  managed_fault_injecting = false;
  return managed_fault_call;
}

static void managed_fault_end(void) {
  assert(managed_fault_outstanding == 0u);
  managed_fault_armed = managed_fault_injecting = false;
}
#endif

enum { RECORDS = 700 };
typedef struct { uint64_t values[RECORDS]; size_t count; } records_t;

static uint64_t managed_hash(uint64_t x) {
  x += UINT64_C(0x9e3779b97f4a7c15);
  x = (x ^ (x >> 30u)) * UINT64_C(0xbf58476d1ce4e5b9);
  x = (x ^ (x >> 27u)) * UINT64_C(0x94d049bb133111eb);
  return x ^ (x >> 31u);
}

static bool collect(uint64_t canonical, void *opaque) {
  records_t *records = opaque;
  assert(records->count < RECORDS);
  records->values[records->count++] = canonical;
  return true;
}

static bool plan_is_clear(const bcf_plan_t *plan) {
  if (plan->level_count != 0u || plan->control_bytes != 0u ||
      plan->initial_total_bytes != 0u ||
      plan->maximum_steady_total_bytes != 0u ||
      plan->maximum_growth_peak_bytes != 0u)
    return false;
  for (size_t i = 0u; i < BCF_PLAN_MAX_LEVELS; ++i)
    if (plan->active_owned_bytes[i] != 0u ||
        plan->candidate_owned_bytes[i] != 0u ||
        plan->logical_bytes[i] != 0u ||
        plan->normalized_capacity[i] != 0u)
      return false;
  return true;
}

/* The managed generic fixtures exercise all six profiles through one shape;
 * keep the X observation output intentionally out of those legacy histories. */
#define DEFINE_FIXED_INSERT_ADAPTER(prefix)                                   \
  static bcf_err_t prefix##_managed_insert(struct prefix##_t *filter,         \
                                            uint64_t key) {                    \
    return prefix##_insert(filter, key);                                      \
  }
#define DEFINE_X_INSERT_ADAPTER(prefix)                                       \
  static bcf_err_t prefix##_managed_insert(struct prefix##_t *filter,         \
                                            uint64_t key) {                    \
    return prefix##_insert(filter, key, NULL);                                \
  }
DEFINE_FIXED_INSERT_ADAPTER(bcf53)
DEFINE_FIXED_INSERT_ADAPTER(bcf36)
DEFINE_FIXED_INSERT_ADAPTER(bcf52t)
DEFINE_X_INSERT_ADAPTER(bcf53x)
DEFINE_X_INSERT_ADAPTER(bcf36x)
DEFINE_X_INSERT_ADAPTER(bcf52tx)
#undef DEFINE_X_INSERT_ADAPTER
#undef DEFINE_FIXED_INSERT_ADAPTER

#define TEST_STATIC_FIXED(prefix, profile_, config_)                         \
  static void test_##prefix##_static_equivalence(void) {                      \
    const uint32_t levels[] = {0u, 1u, 3u};                                 \
    for (size_t li = 0u; li < 3u; ++li) {                                  \
      uint32_t level = levels[li];                                          \
      bcf_options_t options = BCF_OPTIONS_INIT(7u, level);                   \
      bcf_record_stream_info_t stream = {BCF_RECORD_STREAM_FORMAT_VERSION, profile_, 7u, \
          config_.rem_bits, level, 0u};                                     \
      bcf_err_t error;                                                      \
      struct prefix##_t *managed = prefix##_restore(&stream, NULL, 0u,      \
                                                       &options, &error);  \
      assert(managed != NULL && error == BCF_OK);                          \
      bcf_filter_t *core = bcf_internal_target_create(&config_, 7u, level, &error); \
      assert(core != NULL && error == BCF_OK);                             \
      uint64_t keys[180];                                                   \
      for (size_t i = 0u; i < 180u; ++i) {                                \
        keys[i] = managed_hash(i);                                         \
        assert(prefix##_internal_insert_static(core, keys[i]) ==           \
               prefix##_managed_insert(managed, keys[i]));                 \
      }                                                                     \
      const size_t widths[] = {0u, 1u, 8u, 16u, 32u, 64u, 65u};           \
      for (size_t wi = 0u; wi < sizeof(widths) / sizeof(*widths); ++wi)     \
        assert(prefix##_internal_batch_query_static(core, keys, widths[wi]) == \
               prefix##_batch_query(managed, keys, widths[wi]));             \
      for (size_t i = 0u; i < 180u; ++i) {                                \
        assert(prefix##_internal_lookup_static(core, keys[i]) ==           \
               prefix##_lookup(managed, keys[i]));                          \
        assert(prefix##_internal_lookup_static(core, ~keys[i]) ==           \
               prefix##_lookup(managed, ~keys[i]));                         \
        assert(prefix##_internal_delete_static(core, keys[i]) ==           \
               prefix##_delete(managed, keys[i]));                          \
      }                                                                     \
      const bcf_filter_t *managed_core = prefix##_internal_core_const(managed); \
      assert(memcmp(core->front_buckets, managed_core->front_buckets,      \
                    core->front_allocation_bytes) == 0);                  \
      assert(memcmp(core->back_buckets, managed_core->back_buckets,        \
                    core->back_allocation_bytes) == 0);                   \
      assert(prefix##_validate(managed) && bcf_filter_validate(core));      \
      bcf_internal_generation_destroy(core);                              \
      prefix##_destroy(managed);                                           \
    }                                                                       \
  }
TEST_STATIC_FIXED(bcf53, BCF_PROFILE_53, bcf53_config)
TEST_STATIC_FIXED(bcf36, BCF_PROFILE_36, bcf36_config)
TEST_STATIC_FIXED(bcf52t, BCF_PROFILE_52T, bcf52t_config)
#undef TEST_STATIC_FIXED

/* Validate the complete public level domain without manufacturing large
 * populations. An empty logical restore constructs the requested target level
 * directly, while plan() preflights every intervening level's arithmetic. */
#define TEST_POLICY_CEILING(prefix, profile_, rem_, ceiling_, concurrent_)    \
  static void test_##prefix##_policy_ceiling(void) {                           \
    bcf_options_t options = BCF_OPTIONS_INIT(1u, (ceiling_));                 \
    if (concurrent_) options.concurrency_slots = 1u;                           \
    bcf_plan_t plan;                                                           \
    assert(prefix##_plan(&options, &plan) == BCF_OK);                          \
    assert(plan.level_count == (ceiling_) + 1u &&                              \
           plan.active_owned_bytes[ceiling_] != 0u);                           \
    bcf_record_stream_info_t stream = {                                       \
        BCF_RECORD_STREAM_FORMAT_VERSION, (profile_), 1u, (rem_),             \
        (ceiling_), 0u};                                                       \
    bcf_err_t error;                                                           \
    struct prefix##_t *at_ceiling =                                           \
        prefix##_restore(&stream, NULL, 0u, &options, &error);                \
    assert(at_ceiling != NULL && error == BCF_OK);                             \
    bcf_info_t info;                                                           \
    assert(prefix##_get_info(at_ceiling, &info) == BCF_OK &&                   \
           info.level == (ceiling_) && info.max_expansions == (ceiling_) &&   \
           prefix##_validate(at_ceiling));                                    \
    prefix##_destroy(at_ceiling);                                             \
    options.max_expansions = (ceiling_) + 1u;                                  \
    memset(&plan, 0xa5, sizeof(plan));                                        \
    assert(prefix##_plan(&options, &plan) == BCF_ERR_INVALID_PARAM);          \
    assert(plan_is_clear(&plan));                                              \
  }
TEST_POLICY_CEILING(bcf53, BCF_PROFILE_53, 8u, 7u, false)
TEST_POLICY_CEILING(bcf36, BCF_PROFILE_36, 16u, 15u, false)
TEST_POLICY_CEILING(bcf52t, BCF_PROFILE_52T, 8u, 7u, true)
TEST_POLICY_CEILING(bcf53x, BCF_PROFILE_53X, 8u, 3u, false)
TEST_POLICY_CEILING(bcf36x, BCF_PROFILE_36X, 16u, 3u, false)
TEST_POLICY_CEILING(bcf52tx, BCF_PROFILE_52TX, 8u, 3u, true)
#undef TEST_POLICY_CEILING

#define TEST_FIXED(prefix, profile_)                                          \
  static void test_##prefix(void) {                                           \
    bcf_options_t options = BCF_OPTIONS_INIT(4u, 3u);                          \
    bcf_plan_t plan;                                                          \
    assert(prefix##_plan(&options, &plan) == BCF_OK);                         \
    bcf_err_t error;                                                         \
    struct prefix##_t *filter = prefix##_create(&options, &error);            \
    assert(filter != NULL && error == BCF_OK);                               \
    struct prefix##_t *address = filter;                                     \
    assert(prefix##_allocated_bytes(filter) == plan.initial_total_bytes);    \
    for (uint64_t i = 0u; i < RECORDS; ++i)                                  \
      assert(prefix##_managed_insert(filter, managed_hash(i)) == BCF_OK);    \
    assert(filter == address);                                               \
    assert(prefix##_count(filter) == RECORDS);                               \
    assert(prefix##_validate(filter));                                       \
    bcf_info_t info;                                                         \
    assert(prefix##_get_info(filter, &info) == BCF_OK);                       \
    assert(info.level > 0u && info.level <= options.max_expansions);          \
    assert(info.base_front_buckets == 4u && info.max_expansions == 3u);       \
    assert(info.allocated_bytes <= info.peak_allocated_bytes);                \
    assert(info.peak_allocated_bytes <= plan.maximum_growth_peak_bytes);      \
    for (uint64_t i = 0u; i < RECORDS; ++i)                                  \
      assert(prefix##_lookup(filter, managed_hash(i)));                       \
    records_t records = {0};                                                 \
    assert(prefix##_enumerate(filter, collect, &records) == BCF_OK);          \
    assert(records.count == RECORDS);                                        \
    bcf_record_stream_info_t stream = {1u, (profile_), 4u,                    \
        info.base_remainder_bits, info.level, RECORDS};                      \
    struct prefix##_t *restored = prefix##_restore(&stream, records.values,   \
        records.count, &options, &error);                                    \
    assert(restored != NULL && error == BCF_OK);                             \
    assert(prefix##_count(restored) == RECORDS);                             \
    for (uint64_t i = 0u; i < RECORDS; ++i)                                  \
      assert(prefix##_lookup(restored, managed_hash(i)));                     \
    struct prefix##_t *small = prefix##_create(&options, &error);             \
    assert(small != NULL);                                                   \
    assert(prefix##_managed_insert(small, managed_hash(0u)) == BCF_OK);       \
    struct prefix##_t *merged = prefix##_merge(filter, small, &options, &error); \
    assert(merged != NULL && error == BCF_OK);                               \
    assert(prefix##_count(merged) == RECORDS + 1u);                          \
    assert(prefix##_count(filter) == RECORDS && prefix##_count(small) == 1u); \
    assert(prefix##_validate(merged));                                       \
    prefix##_destroy(merged);                                                \
    prefix##_destroy(small);                                                 \
    prefix##_destroy(restored);                                              \
    uint32_t saved_level = info.level;                                       \
    assert(prefix##_reset(filter) == BCF_OK);                                \
    assert(prefix##_get_info(filter, &info) == BCF_OK);                       \
    assert(info.level == saved_level && info.count == 0u);                   \
    uint64_t keys[] = {1u, 2u, 3u};                                          \
    bcf_batch_result_t batch = prefix##_batch_insert(filter, keys, 2u);       \
    assert(batch.completed == 2u && batch.error == BCF_OK);                   \
    assert((prefix##_batch_query(filter, keys, 2u) & 3u) == 3u);              \
    batch = prefix##_batch_delete(filter, keys, 3u);                          \
    assert(batch.completed == 2u && batch.error == BCF_ERR_NOT_FOUND);        \
    batch = prefix##_batch_insert(filter, NULL, 0u);                          \
    assert(batch.completed == 0u && batch.error == BCF_OK);                   \
    batch = prefix##_batch_insert(NULL, NULL, 0u);                            \
    assert(batch.completed == 0u && batch.error == BCF_ERR_INVALID_PARAM);    \
    prefix##_destroy(filter);                                                \
    options.max_owned_bytes = plan.initial_total_bytes;                      \
    filter = prefix##_create(&options, &error);                               \
    assert(filter != NULL);                                                  \
    size_t inserted = 0u;                                                    \
    for (; inserted < RECORDS; ++inserted) {                                 \
      error = prefix##_managed_insert(filter, managed_hash(inserted));       \
      if (error == BCF_ERR_FULL) break;                                      \
      assert(error == BCF_OK);                                               \
    }                                                                        \
    assert(inserted > 0u && inserted < RECORDS);                             \
    assert(prefix##_get_info(filter, &info) == BCF_OK);                       \
    assert(info.level == 0u && info.count == inserted);                      \
    assert(info.peak_allocated_bytes <= options.max_owned_bytes);             \
    assert(prefix##_delete(filter, managed_hash(0u)) == BCF_OK);              \
    assert(prefix##_managed_insert(filter, managed_hash(0u)) == BCF_OK);      \
    prefix##_destroy(filter);                                                \
    options.max_owned_bytes = 0u;                                           \
    filter = prefix##_create(&options, &error);                              \
    assert(filter != NULL);                                                 \
    /* Identical zero records stay at front/back zero at every level.       \
     * A full copy therefore makes every candidate's pending insert fail. */ \
    bcf_filter_t *core = prefix##_internal_core(filter);                     \
    size_t duplicate_limit = (size_t)core->cfg.front_capacity +              \
                             core->cfg.back_capacity;                       \
    for (size_t i = 0u; i < duplicate_limit; ++i)                            \
      assert(prefix##_managed_insert(filter, 0u) == BCF_OK);                  \
    size_t front_bytes = core->front_allocation_bytes;                       \
    size_t back_bytes = core->back_allocation_bytes;                         \
    uint8_t *snapshot = malloc(front_bytes + back_bytes);                     \
    assert(snapshot != NULL);                                               \
    memcpy(snapshot, core->front_buckets, front_bytes);                       \
    memcpy(snapshot + front_bytes, core->back_buckets, back_bytes);           \
    uint8_t *front_address = core->front_buckets;                             \
    assert(prefix##_managed_insert(filter, 0u) == BCF_ERR_FULL);             \
    assert(core->front_buckets == front_address && core->expansion_level == 0u); \
    assert(prefix##_count(filter) == duplicate_limit);                       \
    assert(memcmp(snapshot, core->front_buckets, front_bytes) == 0);          \
    assert(memcmp(snapshot + front_bytes, core->back_buckets, back_bytes) == 0); \
    free(snapshot);                                                         \
    assert(prefix##_delete(filter, 0u) == BCF_OK);                           \
    assert(prefix##_managed_insert(filter, 0u) == BCF_OK);                   \
    prefix##_destroy(filter);                                               \
  }

TEST_FIXED(bcf53, BCF_PROFILE_53)
TEST_FIXED(bcf36, BCF_PROFILE_36)
TEST_FIXED(bcf52t, BCF_PROFILE_52T)
#undef TEST_FIXED

/* Crossing a placement boundary inside one batch must release any current
 * chunk lease, grow transactionally, and report the entire committed prefix. */
#define TEST_BATCH_GROW(prefix, concurrent_)                                 \
  static void test_##prefix##_batch_grow(void) {                              \
    enum { BATCH_KEYS = 350 };                                                \
    bcf_options_t options = BCF_OPTIONS_INIT(4u, 3u);                         \
    if (concurrent_)                                                          \
      options.concurrency_slots = 1u;                                         \
    uint64_t keys[BATCH_KEYS];                                                \
    for (size_t i = 0u; i < BATCH_KEYS; ++i)                                  \
      keys[i] = managed_hash(UINT64_C(10000) + i);                            \
    bcf_err_t error;                                                          \
    struct prefix##_t *filter = prefix##_create(&options, &error);           \
    assert(filter != NULL && error == BCF_OK);                                \
    bcf_batch_result_t inserted = prefix##_batch_insert(filter, keys, BATCH_KEYS); \
    assert(inserted.completed == BATCH_KEYS && inserted.error == BCF_OK);     \
    bcf_info_t info;                                                          \
    assert(prefix##_get_info(filter, &info) == BCF_OK);                       \
    assert(info.level > 0u && info.count == BATCH_KEYS);                      \
    for (size_t i = 0u; i < BATCH_KEYS; ++i)                                  \
      assert(prefix##_lookup(filter, keys[i]));                               \
    bcf_batch_result_t deleted = prefix##_batch_delete(filter, keys, BATCH_KEYS); \
    assert(deleted.completed == BATCH_KEYS && deleted.error == BCF_OK);       \
    assert(prefix##_count(filter) == 0u && prefix##_validate(filter));       \
    prefix##_destroy(filter);                                                 \
  }
TEST_BATCH_GROW(bcf53, false)
TEST_BATCH_GROW(bcf36, false)
TEST_BATCH_GROW(bcf52t, true)
TEST_BATCH_GROW(bcf53x, false)
TEST_BATCH_GROW(bcf36x, false)
TEST_BATCH_GROW(bcf52tx, true)
#undef TEST_BATCH_GROW

static void test_bcf52t_batch_chunk_boundaries(void) {
  static const size_t counts[] = {0u, 1u, 2u, 15u, 16u, 17u, 32u, 65u};
  uint64_t keys[66];
  for (size_t i = 0u; i < 66u; ++i)
    keys[i] = managed_hash(UINT64_C(70000) + i);

  for (size_t c = 0u; c < sizeof(counts) / sizeof(counts[0]); ++c) {
    bcf_options_t options = BCF_OPTIONS_INIT(256u, 0u);
    options.concurrency_slots = 4u;
    bcf_err_t error;
    struct bcf52t_t *filter = bcf52t_create(&options, &error);
    assert(filter != NULL && error == BCF_OK);
    size_t count = counts[c];
    bcf_batch_result_t inserted = bcf52t_batch_insert(filter, keys, count);
    assert(inserted.completed == count && inserted.error == BCF_OK);
    bcf_batch_result_t deleted = bcf52t_batch_delete(filter, keys, count);
    assert(deleted.completed == count && deleted.error == BCF_OK);
    assert(bcf52t_count(filter) == 0u && bcf52t_validate(filter));
    bcf52t_destroy(filter);
  }

  for (size_t successful = 15u; successful <= 17u; ++successful) {
    bcf_options_t options = BCF_OPTIONS_INIT(256u, 0u);
    bcf_err_t error;
    struct bcf52t_t *filter = bcf52t_create(&options, &error);
    assert(filter != NULL && error == BCF_OK);
    bcf_batch_result_t inserted =
        bcf52t_batch_insert(filter, keys, successful);
    assert(inserted.completed == successful && inserted.error == BCF_OK);
    uint64_t deletion[18];
    memcpy(deletion, keys, successful * sizeof(*deletion));
    deletion[successful] = managed_hash(UINT64_C(999999));
    bcf_batch_result_t deleted =
        bcf52t_batch_delete(filter, deletion, successful + 1u);
    assert(deleted.completed == successful &&
           deleted.error == BCF_ERR_NOT_FOUND);
    assert(bcf52t_count(filter) == 0u && bcf52t_validate(filter));
    bcf52t_destroy(filter);
  }
}

/* FULL is a current placement/policy result, never a permanent latched state.
 * With growth disabled, every profile must remain at level zero and recover
 * after deleting one successfully inserted fingerprint. */
#define TEST_TERMINAL_RECOVERY(prefix, concurrent_)                          \
  static void test_##prefix##_terminal_recovery(void) {                       \
    bcf_options_t options = BCF_OPTIONS_INIT(1u, 0u);                         \
    if (concurrent_)                                                          \
      options.concurrency_slots = 1u;                                         \
    bcf_err_t error;                                                          \
    struct prefix##_t *filter = prefix##_create(&options, &error);            \
    assert(filter != NULL && error == BCF_OK);                                \
    uint64_t last = 0u;                                                       \
    size_t inserted = 0u;                                                     \
    for (uint64_t i = 0u; i < 2048u; ++i) {                                   \
      uint64_t key = managed_hash(UINT64_C(50000) + i);                       \
      error = prefix##_managed_insert(filter, key);                           \
      if (error == BCF_ERR_FULL)                                              \
        break;                                                                \
      assert(error == BCF_OK);                                                \
      last = key;                                                             \
      ++inserted;                                                             \
    }                                                                         \
    assert(inserted != 0u && error == BCF_ERR_FULL);                          \
    bcf_info_t info;                                                          \
    assert(prefix##_get_info(filter, &info) == BCF_OK &&                      \
           info.level == 0u && info.count == inserted);                       \
    assert(prefix##_delete(filter, last) == BCF_OK);                          \
    assert(prefix##_managed_insert(filter, last) == BCF_OK);                  \
    assert(prefix##_get_info(filter, &info) == BCF_OK &&                      \
           info.level == 0u && info.count == inserted && prefix##_validate(filter)); \
    prefix##_destroy(filter);                                                 \
  }
TEST_TERMINAL_RECOVERY(bcf53, false)
TEST_TERMINAL_RECOVERY(bcf36, false)
TEST_TERMINAL_RECOVERY(bcf52t, true)
TEST_TERMINAL_RECOVERY(bcf53x, false)
TEST_TERMINAL_RECOVERY(bcf36x, false)
TEST_TERMINAL_RECOVERY(bcf52tx, true)
#undef TEST_TERMINAL_RECOVERY

/* A placement failure at level zero need not be recoverable at level one.
 * Keep the top remainder bit clear so level one retains one owner front; vary
 * the next bit so level two splits the same committed source over two fronts.
 * The level-one candidate must be discarded and level two rebuilt directly
 * from the original source, never from an unpublished partial candidate. */
#define TEST_INTERMEDIATE_GROWTH_RETRY(prefix, m_, rem_, concurrent_)         \
  static void test_##prefix##_intermediate_growth_retry(void) {                \
    bcf_options_t options = BCF_OPTIONS_INIT(1u, 2u);                          \
    if (concurrent_) options.concurrency_slots = 1u;                           \
    bcf_err_t error;                                                           \
    struct prefix##_t *filter = prefix##_create(&options, &error);            \
    assert(filter != NULL && error == BCF_OK);                                 \
    bcf_info_t info;                                                           \
    assert(prefix##_get_info(filter, &info) == BCF_OK && info.level == 0u);   \
    const size_t source_count =                                                \
        (size_t)info.front_capacity + 2u * (size_t)info.back_capacity;        \
    const uint64_t split_remainder = UINT64_C(1) << ((rem_) - 2u);             \
    for (size_t i = 0u; i <= source_count; ++i) {                              \
      const uint64_t key =                                                     \
          ((uint64_t)((i & 1u) == 0u ? 0u : (m_) / 2u - 1u) << (rem_)) |       \
          ((i & 2u) == 0u ? 0u : split_remainder);                             \
      assert(prefix##_managed_insert(filter, key) == BCF_OK);                 \
    }                                                                          \
    assert(prefix##_get_info(filter, &info) == BCF_OK &&                      \
           info.level == 2u && info.count == source_count + 1u);              \
    assert(prefix##_validate(filter));                                        \
    prefix##_destroy(filter);                                                  \
  }
TEST_INTERMEDIATE_GROWTH_RETRY(bcf53, 53u, 8u, false)
TEST_INTERMEDIATE_GROWTH_RETRY(bcf36, 36u, 16u, false)
TEST_INTERMEDIATE_GROWTH_RETRY(bcf52t, 52u, 8u, true)
TEST_INTERMEDIATE_GROWTH_RETRY(bcf53x, 53u, 8u, false)
TEST_INTERMEDIATE_GROWTH_RETRY(bcf36x, 36u, 16u, false)
TEST_INTERMEDIATE_GROWTH_RETRY(bcf52tx, 52u, 8u, true)
#undef TEST_INTERMEDIATE_GROWTH_RETRY

/* A transactional growth budget covers both the committed level-zero
 * generation and the complete unpublished level-one candidate.  One byte
 * below that peak must reject before allocation/mutation; exactly that peak
 * must admit the same triggering record. */
#define TEST_GROWTH_BUDGET_BOUNDARY(prefix, concurrent_)                      \
  static void test_##prefix##_growth_budget_boundary(void) {                   \
    enum { BUDGET_KEYS = 512 };                                                \
    uint64_t keys[BUDGET_KEYS];                                                \
    for (size_t i = 0u; i < BUDGET_KEYS; ++i)                                  \
      keys[i] = managed_hash(UINT64_C(70000) + i);                             \
    bcf_options_t options = BCF_OPTIONS_INIT(1u, 1u);                         \
    if (concurrent_) options.concurrency_slots = 1u;                           \
    bcf_plan_t plan;                                                           \
    assert(prefix##_plan(&options, &plan) == BCF_OK);                          \
    const size_t required = plan.maximum_growth_peak_bytes;                    \
    assert(required > plan.initial_total_bytes);                               \
    bcf_err_t error;                                                          \
    options.max_owned_bytes = required - 1u;                                   \
    struct prefix##_t *limited = prefix##_create(&options, &error);           \
    assert(limited != NULL && error == BCF_OK);                                \
    size_t trigger = 0u;                                                       \
    for (; trigger < BUDGET_KEYS; ++trigger) {                                 \
      error = prefix##_managed_insert(limited, keys[trigger]);                 \
      if (error == BCF_ERR_FULL) break;                                       \
      assert(error == BCF_OK);                                                 \
    }                                                                          \
    assert(trigger != 0u && trigger < BUDGET_KEYS);                            \
    bcf_info_t limited_info;                                                   \
    assert(prefix##_get_info(limited, &limited_info) == BCF_OK);               \
    assert(limited_info.level == 0u && limited_info.count == trigger);         \
    assert(limited_info.peak_allocated_bytes <= plan.initial_total_bytes);     \
    assert(prefix##_validate(limited));                                        \
    for (size_t i = 0u; i < trigger; ++i)                                     \
      assert(prefix##_lookup(limited, keys[i]));                               \
    prefix##_destroy(limited);                                                 \
    options.max_owned_bytes = required;                                       \
    struct prefix##_t *exact = prefix##_create(&options, &error);             \
    assert(exact != NULL && error == BCF_OK);                                  \
    for (size_t i = 0u; i <= trigger; ++i)                                    \
      assert(prefix##_managed_insert(exact, keys[i]) == BCF_OK);              \
    bcf_info_t exact_info;                                                     \
    assert(prefix##_get_info(exact, &exact_info) == BCF_OK);                   \
    assert(exact_info.level == 1u && exact_info.count == trigger + 1u);        \
    assert(exact_info.peak_allocated_bytes == required);                       \
    assert(prefix##_validate(exact));                                          \
    prefix##_destroy(exact);                                                   \
    options.max_owned_bytes = required + 1u;                                  \
    struct prefix##_t *extra = prefix##_create(&options, &error);             \
    assert(extra != NULL && error == BCF_OK);                                  \
    for (size_t i = 0u; i <= trigger; ++i)                                    \
      assert(prefix##_managed_insert(extra, keys[i]) == BCF_OK);              \
    assert(prefix##_get_info(extra, &exact_info) == BCF_OK);                   \
    assert(exact_info.level == 1u && exact_info.count == trigger + 1u &&       \
           exact_info.peak_allocated_bytes == required);                       \
    prefix##_destroy(extra);                                                   \
  }
TEST_GROWTH_BUDGET_BOUNDARY(bcf53, false)
TEST_GROWTH_BUDGET_BOUNDARY(bcf36, false)
TEST_GROWTH_BUDGET_BOUNDARY(bcf52t, true)
TEST_GROWTH_BUDGET_BOUNDARY(bcf53x, false)
TEST_GROWTH_BUDGET_BOUNDARY(bcf36x, false)
TEST_GROWTH_BUDGET_BOUNDARY(bcf52tx, true)
#undef TEST_GROWTH_BUDGET_BOUNDARY

/* A base count outside an exact C=8 group is a supported Draugr geometry.
 * The final CRUMB group has one unreachable trailing backyard index here, so
 * storage stops at the greatest mapped index rather than the old ceiling plus
 * C-1 allocation bound. */
#define TEST_PARTIAL_BASE_GROUP(prefix, concurrent_)                          \
  static void test_##prefix##_partial_base_group(void) {                      \
    enum { FRONTS = 65, BACKS = 15, KEYS = 256 };                              \
    bcf_options_t options = BCF_OPTIONS_INIT(FRONTS, 1u);                     \
    if (concurrent_) options.concurrency_slots = 1u;                          \
    bcf_err_t error;                                                          \
    struct prefix##_t *filter = prefix##_create(&options, &error);            \
    assert(filter != NULL && error == BCF_OK);                                \
    bcf_info_t info;                                                          \
    assert(prefix##_get_info(filter, &info) == BCF_OK &&                      \
           info.level == 0u && info.front_buckets == FRONTS &&                \
           info.back_buckets == BACKS &&                                      \
           info.logical_bytes == (size_t)(FRONTS + BACKS) * 64u);             \
    for (uint64_t i = 0u; i < KEYS; ++i)                                     \
      assert(prefix##_managed_insert(filter, managed_hash(UINT64_C(110000) + i)) == \
             BCF_OK);                                                        \
    assert(prefix##_get_info(filter, &info) == BCF_OK &&                      \
           info.level == 0u && info.count == KEYS && prefix##_validate(filter)); \
    prefix##_destroy(filter);                                                 \
  }
TEST_PARTIAL_BASE_GROUP(bcf53, false)
TEST_PARTIAL_BASE_GROUP(bcf36, false)
TEST_PARTIAL_BASE_GROUP(bcf52t, true)
TEST_PARTIAL_BASE_GROUP(bcf53x, false)
TEST_PARTIAL_BASE_GROUP(bcf36x, false)
TEST_PARTIAL_BASE_GROUP(bcf52tx, true)
#undef TEST_PARTIAL_BASE_GROUP

/* Public capacity reports only CRUMB-addressable slots. With one front bucket
 * both choices map to backyard zero, so the former seven unused tail buckets
 * are neither allocated nor included in load normalization. */
#define TEST_ONE_FRONT_PUBLIC_ACCOUNTING(prefix, concurrent_)                 \
  static void test_##prefix##_one_front_public_accounting(void) {             \
    bcf_options_t options = BCF_OPTIONS_INIT(1u, 0u);                         \
    if (concurrent_) options.concurrency_slots = 1u;                          \
    bcf_err_t error = BCF_ERR_INTEGRITY;                                      \
    struct prefix##_t *filter = prefix##_create(&options, &error);            \
    assert(filter != NULL && error == BCF_OK);                                \
    bcf_info_t info;                                                          \
    assert(prefix##_get_info(filter, &info) == BCF_OK);                       \
    const size_t expected = (size_t)info.front_capacity + info.back_capacity; \
    assert(info.front_buckets == 1u && info.back_buckets == 1u &&             \
           info.logical_bytes == 128u && info.capacity == expected &&         \
           info.load_factor == 0.0);                                          \
    prefix##_destroy(filter);                                                 \
  }
TEST_ONE_FRONT_PUBLIC_ACCOUNTING(bcf53, false)
TEST_ONE_FRONT_PUBLIC_ACCOUNTING(bcf36, false)
TEST_ONE_FRONT_PUBLIC_ACCOUNTING(bcf52t, true)
TEST_ONE_FRONT_PUBLIC_ACCOUNTING(bcf53x, false)
TEST_ONE_FRONT_PUBLIC_ACCOUNTING(bcf36x, false)
TEST_ONE_FRONT_PUBLIC_ACCOUNTING(bcf52tx, true)
#undef TEST_ONE_FRONT_PUBLIC_ACCOUNTING

/* Automatic growth means compatible inputs need not have the same current
 * level. The output starts at the larger input level under its own explicit
 * policy; this sparse union must not consume an unnecessary extra level. */
#define TEST_UNEQUAL_LEVEL_MERGE(prefix, concurrent_)                         \
  static void test_##prefix##_unequal_level_merge(void) {                      \
    enum { MAX_KEYS = 512 };                                                   \
    bcf_options_t source_options = BCF_OPTIONS_INIT(1u, 1u);                  \
    bcf_options_t output_options = BCF_OPTIONS_INIT(1u, 1u);                  \
    if (concurrent_) {                                                         \
      source_options.concurrency_slots = 1u;                                  \
      output_options.concurrency_slots = 1u;                                  \
    }                                                                          \
    bcf_err_t error;                                                          \
    struct prefix##_t *grown = prefix##_create(&source_options, &error);      \
    struct prefix##_t *base = prefix##_create(&source_options, &error);       \
    assert(grown != NULL && base != NULL && error == BCF_OK);                 \
    uint64_t keys[MAX_KEYS];                                                   \
    size_t count = 0u;                                                        \
    bcf_info_t info;                                                          \
    for (; count < MAX_KEYS; ++count) {                                       \
      keys[count] = managed_hash(UINT64_C(120000) + count);                   \
      assert(prefix##_managed_insert(grown, keys[count]) == BCF_OK);          \
      assert(prefix##_get_info(grown, &info) == BCF_OK);                      \
      if (info.level == 1u) { ++count; break; }                               \
    }                                                                          \
    assert(count != 0u && count < MAX_KEYS && info.level == 1u);              \
    const uint64_t base_key = managed_hash(UINT64_C(130000));                 \
    assert(prefix##_managed_insert(base, base_key) == BCF_OK);                \
    assert(prefix##_get_info(base, &info) == BCF_OK && info.level == 0u);     \
    struct prefix##_t *merged =                                               \
        prefix##_merge(grown, base, &output_options, &error);                 \
    assert(merged != NULL && error == BCF_OK);                                \
    assert(prefix##_get_info(merged, &info) == BCF_OK &&                      \
           info.level == 1u && info.count == count + 1u);                     \
    for (size_t i = 0u; i < count; ++i)                                       \
      assert(prefix##_lookup(merged, keys[i]));                               \
    assert(prefix##_lookup(merged, base_key) && prefix##_validate(merged));   \
    assert(prefix##_count(grown) == count && prefix##_count(base) == 1u);     \
    prefix##_destroy(merged);                                                 \
    prefix##_destroy(base);                                                   \
    prefix##_destroy(grown);                                                  \
  }
TEST_UNEQUAL_LEVEL_MERGE(bcf53, false)
TEST_UNEQUAL_LEVEL_MERGE(bcf36, false)
TEST_UNEQUAL_LEVEL_MERGE(bcf52t, true)
TEST_UNEQUAL_LEVEL_MERGE(bcf53x, false)
TEST_UNEQUAL_LEVEL_MERGE(bcf36x, false)
TEST_UNEQUAL_LEVEL_MERGE(bcf52tx, true)
#undef TEST_UNEQUAL_LEVEL_MERGE

/* These canonical streams fill one owner front's two reachable backyards at
 * levels zero and one, then split across two fronts at level two. Restore must
 * rebuild each candidate from the original stream rather than requiring a
 * successful intermediate packing. */
#define TEST_FIXED_RESTORE_RETRY(prefix, profile_, m_, rem_, count_, concurrent_) \
  static void test_##prefix##_restore_retry(void) {                           \
    enum { RESTORE_COUNT = (count_) };                                       \
    uint64_t records[RESTORE_COUNT];                                         \
    for (size_t i = 0u; i < RESTORE_COUNT; ++i)                               \
      records[i] = ((uint64_t)((i & 1u) ? (m_) / 2u - 1u : 0u) << (rem_)) |   \
                   (uint64_t)(i >> 1u);                                     \
    bcf_record_stream_info_t stream = {BCF_RECORD_STREAM_FORMAT_VERSION,     \
        (profile_), 1u, (rem_), 0u, RESTORE_COUNT};                           \
    bcf_options_t limited = BCF_OPTIONS_INIT(1u, 1u);                         \
    if (concurrent_) limited.concurrency_slots = 1u;                          \
    bcf_err_t error;                                                         \
    assert(prefix##_restore(&stream, records, RESTORE_COUNT, &limited,        \
                            &error) == NULL && error == BCF_ERR_FULL);       \
    bcf_options_t options = BCF_OPTIONS_INIT(1u, 2u);                         \
    if (concurrent_) options.concurrency_slots = 1u;                          \
    struct prefix##_t *restored =                                            \
        prefix##_restore(&stream, records, RESTORE_COUNT, &options, &error); \
    assert(restored != NULL && error == BCF_OK);                              \
    bcf_info_t info;                                                         \
    assert(prefix##_get_info(restored, &info) == BCF_OK &&                    \
           info.level == 2u && info.count == RESTORE_COUNT);                  \
    for (size_t i = 0u; i < RESTORE_COUNT; ++i)                               \
      assert(prefix##_lookup(restored, records[i]));                          \
    assert(prefix##_validate(restored));                                      \
    prefix##_destroy(restored);                                               \
  }
TEST_FIXED_RESTORE_RETRY(bcf53, BCF_PROFILE_53, 53u, 8u, 122u, false)
TEST_FIXED_RESTORE_RETRY(bcf36, BCF_PROFILE_36, 36u, 16u, 73u, false)
TEST_FIXED_RESTORE_RETRY(bcf52t, BCF_PROFILE_52T, 52u, 8u, 122u, true)
#undef TEST_FIXED_RESTORE_RETRY

#define TEST_X_RESTORE_RETRY(prefix, profile_, m_, rem_, count_, concurrent_) \
  static void test_##prefix##_restore_retry(void) {                           \
    enum { RESTORE_COUNT = (count_) };                                       \
    bcf_x_fingerprint_t records[RESTORE_COUNT];                              \
    for (size_t i = 0u; i < RESTORE_COUNT; ++i)                               \
      records[i] = (bcf_x_fingerprint_t){                                    \
          ((uint64_t)((i & 1u) ? (m_) / 2u - 1u : 0u) << (rem_)) |            \
              (uint64_t)(i >> 1u),                                          \
          0u};                                                               \
    bcf_record_stream_info_t stream = {BCF_RECORD_STREAM_FORMAT_VERSION,     \
        (profile_), 1u, (rem_), 0u, RESTORE_COUNT};                           \
    bcf_options_t limited = BCF_OPTIONS_INIT(1u, 1u);                         \
    if (concurrent_) limited.concurrency_slots = 1u;                          \
    bcf_err_t error;                                                         \
    assert(prefix##_restore(&stream, records, RESTORE_COUNT, &limited,        \
                            &error) == NULL && error == BCF_ERR_FULL);       \
    bcf_options_t options = BCF_OPTIONS_INIT(1u, 2u);                         \
    if (concurrent_) options.concurrency_slots = 1u;                          \
    struct prefix##_t *restored =                                            \
        prefix##_restore(&stream, records, RESTORE_COUNT, &options, &error); \
    assert(restored != NULL && error == BCF_OK);                              \
    bcf_info_t info;                                                         \
    assert(prefix##_get_info(restored, &info) == BCF_OK &&                    \
           info.level == 2u && info.count == RESTORE_COUNT);                  \
    for (size_t i = 0u; i < RESTORE_COUNT; ++i)                               \
      assert(prefix##_lookup(restored, records[i].canonical_fingerprint));   \
    assert(prefix##_validate(restored));                                      \
    prefix##_destroy(restored);                                               \
  }
TEST_X_RESTORE_RETRY(bcf53x, BCF_PROFILE_53X, 53u, 8u, 122u, false)
TEST_X_RESTORE_RETRY(bcf36x, BCF_PROFILE_36X, 36u, 16u, 73u, false)
TEST_X_RESTORE_RETRY(bcf52tx, BCF_PROFILE_52TX, 52u, 8u, 122u, true)
#undef TEST_X_RESTORE_RETRY

typedef struct { struct bcf52t_t *filter; uint64_t start; } worker_t;
static void *insert_thread(void *opaque) {
  worker_t *worker = opaque;
  for (uint64_t i = 0u; i < 400u; ++i)
    assert(bcf52t_insert(worker->filter, managed_hash(worker->start + i)) == BCF_OK);
  return NULL;
}

static void test_threaded_growth(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(8u, 4u);
  options.concurrency_slots = 2u;
  bcf_err_t error;
  struct bcf52t_t *filter = bcf52t_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  pthread_t threads[4];
  worker_t workers[4];
  for (size_t i = 0u; i < 4u; ++i) {
    workers[i] = (worker_t){filter, i * 400u};
    assert(pthread_create(&threads[i], NULL, insert_thread, &workers[i]) == 0);
  }
  for (size_t i = 0u; i < 4u; ++i)
    assert(pthread_join(threads[i], NULL) == 0);
  assert(bcf52t_count(filter) == 1600u);
  assert(bcf52t_validate(filter));
  for (uint64_t i = 0u; i < 1600u; ++i)
    assert(bcf52t_lookup(filter, managed_hash(i)));
  bcf52t_destroy(filter);
}

typedef struct { bcf_x_fingerprint_t values[RECORDS]; size_t count; } x_records_t;
static bool collect_x(uint64_t canonical, uint32_t tag, void *opaque) {
  x_records_t *records = opaque;
  assert(records->count < RECORDS);
  records->values[records->count++] = (bcf_x_fingerprint_t){canonical, tag};
  return true;
}

#define TEST_X(prefix, profile_, m_, rem_)                                    \
  static void test_##prefix(void) {                                          \
    bcf_options_t options = BCF_OPTIONS_INIT(4u, 3u);                         \
    bcf_plan_t plan;                                                         \
    assert(prefix##_plan(&options, &plan) == BCF_OK);                        \
    bcf_err_t error;                                                        \
    struct prefix##_t *filter = prefix##_create(&options, &error);           \
    assert(filter != NULL && error == BCF_OK);                              \
    struct prefix##_t *address = filter;                                    \
    assert(prefix##_allocated_bytes(filter) == plan.initial_total_bytes);   \
    for (uint64_t i = 0u; i < RECORDS; ++i)                                 \
      assert(prefix##_managed_insert(filter, managed_hash(i)) == BCF_OK);   \
    assert(filter == address && prefix##_count(filter) == RECORDS);         \
    assert(prefix##_validate(filter));                                      \
    bcf_info_t info;                                                        \
    assert(prefix##_get_info(filter, &info) == BCF_OK);                      \
    assert(info.level > 0u && info.level <= 3u);                             \
    x_records_t records = {0};                                              \
    assert(prefix##_enumerate(filter, collect_x, &records) == BCF_OK);       \
    bcf_record_stream_info_t stream = {BCF_RECORD_STREAM_FORMAT_VERSION, profile_, 4u, rem_, info.level, RECORDS}; \
    struct prefix##_t *restored = prefix##_restore(&stream, records.values,  \
        records.count, &options, &error);                                   \
    assert(restored != NULL && error == BCF_OK);                            \
    assert(prefix##_count(restored) == RECORDS);                            \
    for (uint64_t i = 0u; i < RECORDS; ++i) {                               \
      assert(prefix##_lookup(filter, managed_hash(i)));                      \
      assert(prefix##_lookup(restored, managed_hash(i)));                    \
    }                                                                       \
    x_records_t replayed = {0};                                             \
    assert(prefix##_enumerate(restored, collect_x, &replayed) == BCF_OK);     \
    /* Compare multisets without assuming identical physical packing. */     \
    bool used[RECORDS] = {false};                                           \
    for (size_t i = 0u; i < records.count; ++i) {                            \
      size_t j = 0u;                                                       \
      for (; j < replayed.count; ++j)                                      \
        if (!used[j] && records.values[i].canonical_fingerprint ==           \
            replayed.values[j].canonical_fingerprint &&                     \
            records.values[i].retained_x == replayed.values[j].retained_x) break; \
      assert(j < replayed.count);                                          \
      used[j] = true;                                                      \
    }                                                                       \
    prefix##_destroy(restored);                                             \
    prefix##_destroy(filter);                                               \
    filter = prefix##_create(&options, &error);                              \
    assert(filter != NULL);                                                 \
    uint64_t domain = (UINT64_C(4) * (m_)) << (rem_);                        \
    assert(prefix##_reinsert(filter, 0u, 0u) == BCF_OK);                     \
    assert(prefix##_reinsert(filter, domain * 3u + 7u, 2u) == BCF_OK);        \
    assert(prefix##_get_info(filter, &info) == BCF_OK && info.level == 2u);   \
    assert(prefix##_lookup(filter, domain * 7u));                            \
    assert(prefix##_lookup(filter, domain * 7u + 7u));                       \
    assert(!prefix##_lookup(filter, domain * 4u + 7u));                      \
    assert(prefix##_reinsert(filter, 0u, 4u) == BCF_ERR_INVALID_PARAM);       \
    assert(prefix##_reinsert(filter, domain * 4u, 1u) == BCF_ERR_INVALID_PARAM); \
    struct prefix##_t *small = prefix##_create(&options, &error);             \
    assert(small != NULL && prefix##_reinsert(small, 0u, 0u) == BCF_OK);      \
    struct prefix##_t *merged = prefix##_merge(filter, small, &options, &error); \
    assert(merged != NULL && error == BCF_OK && prefix##_count(merged) == 3u); \
    assert(prefix##_lookup(merged, domain * 7u));                            \
    assert(prefix##_lookup(merged, domain * 7u + 7u));                       \
    prefix##_destroy(merged);                                               \
    prefix##_destroy(small);                                                \
    assert(prefix##_reset(filter) == BCF_OK);                               \
    assert(prefix##_get_info(filter, &info) == BCF_OK && info.level == 2u);   \
    uint64_t keys[] = {1u, 2u, 3u};                                         \
    bcf_batch_result_t batch = prefix##_batch_insert(filter, keys, 2u);      \
    assert(batch.completed == 2u && batch.error == BCF_OK);                  \
    assert(prefix##_batch_query(filter, keys, 2u) == 3u);                    \
    batch = prefix##_batch_delete(filter, keys, 3u);                         \
    assert(batch.completed == 2u && batch.error == BCF_ERR_NOT_FOUND);       \
    prefix##_destroy(filter);                                               \
    options.max_expansions = 1u;                                            \
    filter = prefix##_create(&options, &error);                              \
    assert(filter != NULL);                                                 \
    assert(prefix##_reinsert(filter, 0u, 2u) == BCF_ERR_FULL);                \
    assert(prefix##_get_info(filter, &info) == BCF_OK);                      \
    assert(info.level == 0u && info.count == 0u);                            \
    prefix##_destroy(filter);                                               \
    options.max_expansions = 3u;                                            \
    filter = prefix##_create(&options, &error);                              \
    assert(filter != NULL);                                                 \
    assert(prefix##_get_info(filter, &info) == BCF_OK);                      \
    size_t copies = (size_t)info.front_capacity + info.back_capacity;         \
    for (size_t i = 0u; i < copies; ++i)                                    \
      assert(prefix##_reinsert(filter, 0u, 0u) == BCF_OK);                   \
    /* X0 footprints at levels 1/2 cannot admit the pending copy, while     \
     * level 3 can. This exercises retries from the original generation. */ \
    assert(prefix##_reinsert(filter, 0u, 0u) == BCF_OK);                     \
    ++copies;                                                               \
    assert(prefix##_get_info(filter, &info) == BCF_OK && info.level == 3u);   \
    x_records_t tags = {0};                                                 \
    assert(prefix##_enumerate(filter, collect_x, &tags) == BCF_OK);          \
    assert(tags.count == copies);                                          \
    for (size_t i = 0u; i < tags.count; ++i)                                \
      assert(tags.values[i].retained_x == 0u && tags.values[i].canonical_fingerprint == 0u); \
    bcf_x_table_t *table = prefix##_internal_table(filter);                   \
    size_t front_bytes = (size_t)table->front_count * 64u;                    \
    size_t back_bytes = (size_t)table->back_count * 64u;                       \
    uint8_t *snapshot = malloc(front_bytes + back_bytes);                    \
    assert(snapshot != NULL);                                              \
    for (; copies < RECORDS; ++copies) {                                   \
      memcpy(snapshot, table->front, front_bytes);                           \
      memcpy(snapshot + front_bytes, table->back, back_bytes);               \
      error = prefix##_reinsert(filter, 0u, 0u);                            \
      if (error == BCF_ERR_FULL) break;                                    \
      assert(error == BCF_OK);                                             \
    }                                                                       \
    assert(copies < RECORDS && prefix##_count(filter) == copies);            \
    assert(table == prefix##_internal_table(filter));                       \
    assert(memcmp(snapshot, table->front, front_bytes) == 0);                \
    assert(memcmp(snapshot + front_bytes, table->back, back_bytes) == 0);     \
    free(snapshot);                                                        \
    prefix##_destroy(filter);                                               \
  }
TEST_X(bcf53x, BCF_PROFILE_53X, 53u, 8u)
TEST_X(bcf36x, BCF_PROFILE_36X, 36u, 16u)
TEST_X(bcf52tx, BCF_PROFILE_52TX, 52u, 8u)
#undef TEST_X

typedef struct {
  uint64_t counts[4];
} x_tag_histogram_t;

static bool count_x_tag(uint64_t canonical, uint32_t retained_x, void *opaque) {
  (void)canonical;
  x_tag_histogram_t *histogram = opaque;
  assert(retained_x < 4u);
  histogram->counts[retained_x]++;
  return true;
}

/* The optional insert result is derived from the operation that committed the
 * record, including after automatic replacement.  The public histogram is a
 * quiescent snapshot, so it must agree with ordinary enumeration. */
#define TEST_X_INSERT_OBSERVABILITY(prefix, concurrent_)                      \
  static void test_##prefix##_insert_observability(void) {                    \
    bcf_options_t options = BCF_OPTIONS_INIT(1u, 3u);                         \
    if (concurrent_) options.concurrency_slots = 1u;                           \
    bcf_x_insert_info_t insert_info = {UINT32_MAX, UINT32_MAX, true};         \
    assert(prefix##_insert(NULL, 0u, &insert_info) == BCF_ERR_INVALID_PARAM); \
    assert(insert_info.retained_x == 0u && insert_info.preferred_x == 0u &&   \
           !insert_info.fell_back);                                            \
    uint64_t histogram[4] = {UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX}; \
    assert(prefix##_retained_x_histogram(NULL, histogram) ==                  \
           BCF_ERR_INVALID_PARAM);                                             \
    assert(histogram[0] == 0u && histogram[1] == 0u &&                        \
           histogram[2] == 0u && histogram[3] == 0u);                         \
    bcf_err_t error;                                                           \
    struct prefix##_t *filter = prefix##_create(&options, &error);            \
    assert(filter != NULL && error == BCF_OK);                                 \
    assert(prefix##_insert(filter, managed_hash(UINT64_C(900000)),            \
                           &insert_info) == BCF_OK);                           \
    assert(insert_info.retained_x == 0u && insert_info.preferred_x == 0u &&   \
           !insert_info.fell_back);                                            \
    bcf_info_t table_info;                                                     \
    assert(prefix##_get_info(filter, &table_info) == BCF_OK);                 \
    for (uint64_t i = 1u; table_info.level == 0u && i < 4096u; ++i) {         \
      assert(prefix##_insert(filter,                                          \
                             managed_hash(UINT64_C(900000) + i),              \
                             &insert_info) == BCF_OK);                         \
      assert(prefix##_get_info(filter, &table_info) == BCF_OK);               \
    }                                                                           \
    assert(table_info.level != 0u);                                            \
    assert(insert_info.preferred_x == table_info.level &&                      \
           insert_info.retained_x <= insert_info.preferred_x &&                \
           insert_info.fell_back ==                                            \
               (insert_info.retained_x < insert_info.preferred_x));           \
    assert(prefix##_retained_x_histogram(filter, histogram) == BCF_OK);       \
    uint64_t before_insert[4];                                                \
    memcpy(before_insert, histogram, sizeof(before_insert));                  \
    assert(prefix##_insert(filter, managed_hash(UINT64_C(9999999)),           \
                           &insert_info) == BCF_OK);                           \
    assert(prefix##_get_info(filter, &table_info) == BCF_OK);                 \
    assert(insert_info.preferred_x == table_info.level &&                      \
           insert_info.retained_x <= insert_info.preferred_x &&                \
           insert_info.fell_back ==                                            \
               (insert_info.retained_x < insert_info.preferred_x));           \
    assert(prefix##_retained_x_histogram(filter, histogram) == BCF_OK);       \
    for (uint32_t x = 0u; x < 4u; ++x)                                        \
      assert(histogram[x] == before_insert[x] +                               \
          (x == insert_info.retained_x ? 1u : 0u));                           \
    x_tag_histogram_t enumerated = {{0u, 0u, 0u, 0u}};                        \
    assert(prefix##_enumerate(filter, count_x_tag, &enumerated) == BCF_OK);   \
    assert(memcmp(histogram, enumerated.counts, sizeof(histogram)) == 0);     \
    uint64_t total = histogram[0] + histogram[1] + histogram[2] + histogram[3]; \
    assert(total == prefix##_count(filter));                                  \
    prefix##_destroy(filter);                                                  \
  }
TEST_X_INSERT_OBSERVABILITY(bcf53x, false)
TEST_X_INSERT_OBSERVABILITY(bcf36x, false)
TEST_X_INSERT_OBSERVABILITY(bcf52tx, true)
#undef TEST_X_INSERT_OBSERVABILITY

/* Maximum-X slots normalize X load; short X0 records remain admissible after
 * this denominator. Spread records over current front buckets so this checks
 * representation policy rather than an avoidable placement hotspot. */
#define TEST_X_EXCEEDS_NORMALIZATION(prefix, profile_, m_, rem_, concurrent_) \
  static void test_##prefix##_x0_exceeds_normalization(void) {                \
    bcf_options_t options = BCF_OPTIONS_INIT(8u, 3u);                         \
    if (concurrent_) options.concurrency_slots = 1u;                          \
    bcf_record_stream_info_t stream = {                                      \
        BCF_RECORD_STREAM_FORMAT_VERSION, (profile_), 8u, (rem_), 3u, 0u};   \
    bcf_err_t error;                                                          \
    struct prefix##_t *filter =                                               \
        prefix##_restore(&stream, NULL, 0u, &options, &error);               \
    assert(filter != NULL && error == BCF_OK);                                \
    const size_t capacity = prefix##_max_x_slot_capacity(filter);             \
    bcf_info_t info;                                                          \
    assert(prefix##_get_info(filter, &info) == BCF_OK);                       \
    for (size_t i = 0u; i <= capacity; ++i) {                                 \
      const uint64_t front = i % info.front_buckets;                          \
      const uint64_t mini = (i / info.front_buckets) % (m_);                  \
      const uint64_t low = (i / (info.front_buckets * (m_))) &                \
                           ((UINT64_C(1) << ((rem_) - 3u)) - UINT64_C(1));   \
      const uint64_t canonical = ((front * (m_) + mini) << ((rem_) - 3u)) | low; \
      assert(prefix##_reinsert(filter, canonical, 0u) == BCF_OK);            \
    }                                                                         \
    assert(prefix##_count(filter) == capacity + 1u &&                         \
           prefix##_load_factor(filter) > 1.0 && prefix##_validate(filter)); \
    prefix##_destroy(filter);                                                 \
  }
TEST_X_EXCEEDS_NORMALIZATION(bcf53x, BCF_PROFILE_53X, 53u, 8u, false)
TEST_X_EXCEEDS_NORMALIZATION(bcf36x, BCF_PROFILE_36X, 36u, 16u, false)
TEST_X_EXCEEDS_NORMALIZATION(bcf52tx, BCF_PROFILE_52TX, 52u, 8u, true)
#undef TEST_X_EXCEEDS_NORMALIZATION

/* Logical restore is deliberately not a native image format. Exercise the
 * public rejection categories and the valid empty stream independently of
 * ordinary nonempty round-trip coverage above. Self-merge must retain both
 * source multisets, even though both input pointers identify one object. */
#define TEST_FIXED_STREAM_EDGES(prefix, profile_, m_, rem_)                  \
  static void test_##prefix##_stream_edges(void) {                           \
    bcf_options_t options = BCF_OPTIONS_INIT(7u, 3u);                        \
    bcf_record_stream_info_t stream = {BCF_RECORD_STREAM_FORMAT_VERSION, profile_, 7u, rem_, 2u, 0u}; \
    bcf_err_t error = BCF_OK;                                                \
    struct prefix##_t *empty = prefix##_restore(&stream, NULL, 0u,          \
                                                  &options, &error);          \
    assert(empty != NULL && error == BCF_OK && prefix##_count(empty) == 0u); \
    bcf_info_t info;                                                         \
    assert(prefix##_get_info(empty, &info) == BCF_OK && info.level == 2u);   \
    assert(prefix##_validate(empty));                                        \
    prefix##_destroy(empty);                                                 \
    uint64_t valid = 0u;                                                      \
    empty = prefix##_restore(&stream, &valid, 0u, &options, &error);         \
    assert(empty != NULL && error == BCF_OK && prefix##_count(empty) == 0u); \
    prefix##_destroy(empty);                                                 \
    stream.format_version = 2u;                                             \
    assert(prefix##_restore(&stream, NULL, 0u, &options, &error) == NULL && \
           error == BCF_ERR_INTEGRITY);                                     \
    stream.format_version = BCF_RECORD_STREAM_FORMAT_VERSION;                \
    stream.profile = (bcf_profile_id_t)99;                                  \
    assert(prefix##_restore(&stream, NULL, 0u, &options, &error) == NULL && \
           error == BCF_ERR_INTEGRITY);                                     \
    stream.profile = profile_; stream.record_count = 1u;                    \
    assert(prefix##_restore(&stream, NULL, 1u, &options, &error) == NULL && \
           error == BCF_ERR_INVALID_PARAM);                                 \
    assert(prefix##_restore(&stream, NULL, 0u, &options, &error) == NULL && \
           error == BCF_ERR_INTEGRITY);                                     \
    struct prefix##_t *one =                                                \
        prefix##_restore(&stream, &valid, 1u, &options, &error);             \
    assert(one != NULL && error == BCF_OK && prefix##_count(one) == 1u &&    \
           prefix##_lookup(one, valid) && prefix##_validate(one));           \
    prefix##_destroy(one);                                                   \
    uint64_t malformed = ((uint64_t)7u * (m_)) << (rem_);                   \
    assert(prefix##_restore(&stream, &malformed, 1u, &options, &error) == NULL && \
           error == BCF_ERR_INTEGRITY);                                     \
    stream.record_count = 0u;                                               \
    bcf_options_t incompatible = BCF_OPTIONS_INIT(8u, 3u);                  \
    assert(prefix##_restore(&stream, NULL, 0u, &incompatible, &error) == NULL && \
           error == BCF_ERR_INVALID_PARAM);                                 \
    incompatible = (bcf_options_t)BCF_OPTIONS_INIT(7u, 1u);                 \
    assert(prefix##_restore(&stream, NULL, 0u, &incompatible, &error) == NULL && \
           error == BCF_ERR_FULL);                                          \
    struct prefix##_t *source = prefix##_create(&options, &error);          \
    assert(source != NULL && prefix##_managed_insert(source, 1u) == BCF_OK && \
           prefix##_managed_insert(source, 2u) == BCF_OK);                   \
    struct prefix##_t *merged = prefix##_merge(source, source, &options, &error); \
    assert(merged != NULL && error == BCF_OK && prefix##_count(source) == 2u && \
           prefix##_count(merged) == 4u && prefix##_validate(merged));      \
    prefix##_destroy(merged); prefix##_destroy(source);                      \
  }
TEST_FIXED_STREAM_EDGES(bcf53, BCF_PROFILE_53, 53u, 8u)
TEST_FIXED_STREAM_EDGES(bcf36, BCF_PROFILE_36, 36u, 16u)
TEST_FIXED_STREAM_EDGES(bcf52t, BCF_PROFILE_52T, 52u, 8u)
#undef TEST_FIXED_STREAM_EDGES

#define TEST_X_STREAM_EDGES(prefix, profile_, m_, rem_)                     \
  static void test_##prefix##_stream_edges(void) {                           \
    bcf_options_t options = BCF_OPTIONS_INIT(7u, 3u);                        \
    bcf_record_stream_info_t stream = {BCF_RECORD_STREAM_FORMAT_VERSION, profile_, 7u, rem_, 2u, 0u}; \
    bcf_err_t error = BCF_OK;                                                \
    struct prefix##_t *empty = prefix##_restore(&stream, NULL, 0u,          \
                                                  &options, &error);          \
    assert(empty != NULL && error == BCF_OK && prefix##_count(empty) == 0u); \
    bcf_info_t info;                                                         \
    assert(prefix##_get_info(empty, &info) == BCF_OK && info.level == 2u);   \
    prefix##_destroy(empty);                                                 \
    bcf_x_fingerprint_t valid = {0u, 0u};                                   \
    empty = prefix##_restore(&stream, &valid, 0u, &options, &error);         \
    assert(empty != NULL && error == BCF_OK && prefix##_count(empty) == 0u); \
    prefix##_destroy(empty);                                                 \
    stream.base_remainder_bits++;                                            \
    assert(prefix##_restore(&stream, NULL, 0u, &options, &error) == NULL && \
           error == BCF_ERR_INTEGRITY);                                     \
    stream.base_remainder_bits = rem_; stream.record_count = 1u;             \
    assert(prefix##_restore(&stream, NULL, 1u, &options, &error) == NULL && \
           error == BCF_ERR_INVALID_PARAM);                                 \
    assert(prefix##_restore(&stream, NULL, 0u, &options, &error) == NULL && \
           error == BCF_ERR_INTEGRITY);                                     \
    struct prefix##_t *one =                                                \
        prefix##_restore(&stream, &valid, 1u, &options, &error);             \
    assert(one != NULL && error == BCF_OK && prefix##_count(one) == 1u &&    \
           prefix##_lookup(one, valid.canonical_fingerprint) &&              \
           prefix##_validate(one));                                          \
    prefix##_destroy(one);                                                   \
    bcf_x_fingerprint_t malformed = {((uint64_t)7u * (m_)) << (rem_), 0u};  \
    assert(prefix##_restore(&stream, &malformed, 1u, &options, &error) == NULL && \
           error == BCF_ERR_INTEGRITY);                                     \
    malformed = (bcf_x_fingerprint_t){0u, 3u};                              \
    assert(prefix##_restore(&stream, &malformed, 1u, &options, &error) == NULL && \
           error == BCF_ERR_INTEGRITY);                                     \
    stream.record_count = 0u;                                               \
    bcf_options_t incompatible = BCF_OPTIONS_INIT(8u, 3u);                  \
    assert(prefix##_restore(&stream, NULL, 0u, &incompatible, &error) == NULL && \
           error == BCF_ERR_INVALID_PARAM);                                 \
    incompatible = (bcf_options_t)BCF_OPTIONS_INIT(7u, 1u);                 \
    assert(prefix##_restore(&stream, NULL, 0u, &incompatible, &error) == NULL && \
           error == BCF_ERR_FULL);                                          \
    struct prefix##_t *source = prefix##_create(&options, &error);          \
    assert(source != NULL && prefix##_reinsert(source, 0u, 0u) == BCF_OK);  \
    struct prefix##_t *merged = prefix##_merge(source, source, &options, &error); \
    assert(merged != NULL && error == BCF_OK && prefix##_count(source) == 1u && \
           prefix##_count(merged) == 2u && prefix##_validate(merged));      \
    assert(prefix##_delete(merged, 0u) == BCF_OK &&                         \
           prefix##_count(merged) == 1u && prefix##_lookup(merged, 0u));    \
    assert(prefix##_managed_insert(merged, managed_hash(999u)) == BCF_OK && \
           prefix##_count(merged) == 2u && prefix##_validate(merged));      \
    prefix##_destroy(merged); prefix##_destroy(source);                      \
  }
TEST_X_STREAM_EDGES(bcf53x, BCF_PROFILE_53X, 53u, 8u)
TEST_X_STREAM_EDGES(bcf36x, BCF_PROFILE_36X, 36u, 16u)
TEST_X_STREAM_EDGES(bcf52tx, BCF_PROFILE_52TX, 52u, 8u)
#undef TEST_X_STREAM_EDGES

typedef struct { struct bcf52tx_t *filter; uint64_t start; } x_worker_t;
static void *insert_x_thread(void *opaque) {
  x_worker_t *worker = opaque;
  for (uint64_t i = 0u; i < 400u; ++i)
    assert(bcf52tx_insert(worker->filter, managed_hash(worker->start + i),
                          NULL) == BCF_OK);
  return NULL;
}
static void test_threaded_x_growth(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(8u, 3u);
  options.concurrency_slots = 2u;
  bcf_err_t error;
  struct bcf52tx_t *filter = bcf52tx_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  pthread_t threads[4];
  x_worker_t workers[4];
  for (size_t i = 0u; i < 4u; ++i) {
    workers[i] = (x_worker_t){filter, i * 400u};
    assert(pthread_create(&threads[i], NULL, insert_x_thread, &workers[i]) == 0);
  }
  for (size_t i = 0u; i < 4u; ++i)
    assert(pthread_join(threads[i], NULL) == 0);
  assert(bcf52tx_count(filter) == 1600u && bcf52tx_validate(filter));
  for (uint64_t i = 0u; i < 1600u; ++i)
    assert(bcf52tx_lookup(filter, managed_hash(i)));
  bcf52tx_destroy(filter);
}

/* Mutation batches intentionally acquire one admission lease per scalar item.
 * Two batch writers with one slot therefore exercise queued per-item admission
 * while both filters grow; neither result is a whole-batch snapshot. */
#define TEST_CONCURRENT_BATCH_GROW(prefix)                                   \
  typedef struct {                                                            \
    struct prefix##_t *filter;                                                \
    const uint64_t *keys;                                                     \
    bcf_batch_result_t result;                                                \
  } prefix##_batch_worker_t;                                                  \
  static void *prefix##_batch_worker(void *opaque) {                          \
    prefix##_batch_worker_t *worker = opaque;                                 \
    worker->result = prefix##_batch_insert(worker->filter, worker->keys, 180u); \
    return NULL;                                                              \
  }                                                                           \
  static void test_##prefix##_concurrent_batch_growth(void) {                 \
    bcf_options_t options = BCF_OPTIONS_INIT(4u, 3u);                         \
    options.concurrency_slots = 1u;                                           \
    bcf_err_t error;                                                          \
    struct prefix##_t *filter = prefix##_create(&options, &error);            \
    assert(filter != NULL && error == BCF_OK);                                \
    uint64_t left_keys[180], right_keys[180];                                 \
    for (size_t i = 0u; i < 180u; ++i) {                                      \
      left_keys[i] = managed_hash(UINT64_C(30000) + i);                       \
      right_keys[i] = managed_hash(UINT64_C(40000) + i);                      \
    }                                                                         \
    prefix##_batch_worker_t left = {filter, left_keys, {0u, BCF_ERR_FULL}};   \
    prefix##_batch_worker_t right = {filter, right_keys, {0u, BCF_ERR_FULL}}; \
    pthread_t left_thread, right_thread;                                      \
    assert(pthread_create(&left_thread, NULL, prefix##_batch_worker, &left) == 0); \
    assert(pthread_create(&right_thread, NULL, prefix##_batch_worker, &right) == 0); \
    assert(pthread_join(left_thread, NULL) == 0);                             \
    assert(pthread_join(right_thread, NULL) == 0);                            \
    assert(left.result.completed == 180u && left.result.error == BCF_OK);     \
    assert(right.result.completed == 180u && right.result.error == BCF_OK);   \
    assert(prefix##_count(filter) == 360u && prefix##_validate(filter));     \
    for (size_t i = 0u; i < 180u; ++i)                                       \
      assert(prefix##_lookup(filter, left_keys[i]) &&                         \
             prefix##_lookup(filter, right_keys[i]));                        \
    prefix##_destroy(filter);                                                 \
  }
TEST_CONCURRENT_BATCH_GROW(bcf52t)
TEST_CONCURRENT_BATCH_GROW(bcf52tx)
#undef TEST_CONCURRENT_BATCH_GROW

#ifdef DRAUGR_BCF_FAULT_ALLOC
/* The candidate allocation routines are shared by all fixed profiles and by
 * all X profiles. Exercise their concurrent-handle callers so every candidate
 * shell/front/back allocation ordinal is forced to fail after a real level-zero
 * placement failure. The committed source must remain byte-identical. */
static size_t fill_bcf52t_level_zero(struct bcf52t_t *filter,
                                     uint64_t keys[256], uint64_t *trigger) {
  for (size_t i = 0u; i < 256u; ++i) {
    keys[i] = managed_hash(UINT64_C(90000) + i);
    bcf_err_t status =
        bcf52t_internal_insert_static(&filter->state.core, keys[i]);
    if (status == BCF_ERR_FULL) {
      *trigger = keys[i];
      return i;
    }
    assert(status == BCF_OK);
  }
  assert(false && "level-zero fixed source should become full");
  return 0u;
}

static size_t fill_bcf52tx_level_zero(struct bcf52tx_t *filter,
                                      uint64_t keys[256], uint64_t *trigger) {
  const uint64_t domain = (uint64_t)BCF52T_M << BCF52T_REM_BITS;
  for (size_t i = 0u; i < 256u; ++i) {
    keys[i] = managed_hash(UINT64_C(100000) + i) % domain;
    bcf_err_t status = bcf_x_table_replay(filter->state.table, keys[i], 0u);
    if (status == BCF_ERR_FULL) {
      *trigger = keys[i];
      return i;
    }
    assert(status == BCF_OK);
  }
  assert(false && "level-zero X source should become full");
  return 0u;
}

static struct bcf52t_t *new_fault_bcf52t(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(1u, 1u);
  options.concurrency_slots = 1u;
  bcf_err_t error;
  struct bcf52t_t *filter = bcf52t_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  return filter;
}

static struct bcf52tx_t *new_fault_bcf52tx(void) {
  bcf_options_t options = BCF_OPTIONS_INIT(1u, 1u);
  options.concurrency_slots = 1u;
  bcf_err_t error;
  struct bcf52tx_t *filter = bcf52tx_create(&options, &error);
  assert(filter != NULL && error == BCF_OK);
  return filter;
}

static void test_bcf52t_growth_allocation_failures(void) {
  uint64_t keys[256], trigger;
  struct bcf52t_t *successful = new_fault_bcf52t();
  size_t count = fill_bcf52t_level_zero(successful, keys, &trigger);
  managed_fault_begin(SIZE_MAX);
  assert(bcf52t_insert(successful, trigger) == BCF_OK);
  size_t allocations = managed_fault_pause();
  assert(allocations != 0u);
  bcf52t_destroy(successful);
  managed_fault_end();

  for (size_t fail = 1u; fail <= allocations; ++fail) {
    struct bcf52t_t *filter = new_fault_bcf52t();
    assert(fill_bcf52t_level_zero(filter, keys, &trigger) == count);
    bcf_filter_t *core = &filter->state.core;
    const size_t front_bytes = core->front_allocation_bytes;
    const size_t back_bytes = core->back_allocation_bytes;
    uint8_t *snapshot = malloc(front_bytes + back_bytes);
    assert(snapshot != NULL);
    memcpy(snapshot, core->front_buckets, front_bytes);
    memcpy(snapshot + front_bytes, core->back_buckets, back_bytes);
    uint8_t *front = core->front_buckets;
    uint8_t *back = core->back_buckets;
    managed_fault_begin(fail);
    assert(bcf52t_insert(filter, trigger) == BCF_ERR_ALLOC);
    (void)managed_fault_pause();
    assert(managed_fault_triggered && core->expansion_level == 0u &&
           core->front_buckets == front && core->back_buckets == back &&
           bcf52t_count(filter) == count);
    assert(memcmp(snapshot, core->front_buckets, front_bytes) == 0);
    assert(memcmp(snapshot + front_bytes, core->back_buckets, back_bytes) == 0);
    assert(bcf52t_validate(filter));
    free(snapshot);
    bcf52t_destroy(filter);
    managed_fault_end();
  }
}

static void test_bcf52tx_growth_allocation_failures(void) {
  uint64_t keys[256], trigger;
  struct bcf52tx_t *successful = new_fault_bcf52tx();
  size_t count = fill_bcf52tx_level_zero(successful, keys, &trigger);
  managed_fault_begin(SIZE_MAX);
  assert(bcf52tx_reinsert(successful, trigger, 0u) == BCF_OK);
  size_t allocations = managed_fault_pause();
  assert(allocations != 0u);
  bcf52tx_destroy(successful);
  managed_fault_end();

  for (size_t fail = 1u; fail <= allocations; ++fail) {
    struct bcf52tx_t *filter = new_fault_bcf52tx();
    assert(fill_bcf52tx_level_zero(filter, keys, &trigger) == count);
    bcf_x_table_t *table = filter->state.table;
    const size_t front_bytes = (size_t)table->front_count * 64u;
    const size_t back_bytes = (size_t)table->back_count * 64u;
    uint8_t *snapshot = malloc(front_bytes + back_bytes);
    assert(snapshot != NULL);
    memcpy(snapshot, table->front, front_bytes);
    memcpy(snapshot + front_bytes, table->back, back_bytes);
    uint8_t *front = table->front;
    uint8_t *back = table->back;
    managed_fault_begin(fail);
    assert(bcf52tx_reinsert(filter, trigger, 0u) == BCF_ERR_ALLOC);
    (void)managed_fault_pause();
    assert(managed_fault_triggered && filter->state.table == table &&
           table->level == 0u && table->front == front && table->back == back &&
           bcf52tx_count(filter) == count);
    assert(memcmp(snapshot, table->front, front_bytes) == 0);
    assert(memcmp(snapshot + front_bytes, table->back, back_bytes) == 0);
    assert(bcf52tx_validate(filter));
    free(snapshot);
    bcf52tx_destroy(filter);
    managed_fault_end();
  }
}
#endif

#ifdef DRAUGR_BCF_FAULT_ALLOC
int main(int argc, char **argv) {
  if (argc == 2 && strcmp(argv[1], "--fault-alloc") == 0) {
    test_bcf52t_growth_allocation_failures();
    test_bcf52tx_growth_allocation_failures();
    puts("Managed BCF growth allocation-failure tests passed");
    return 0;
  }
  return argc == 1 ? bcf_case_managed() : 2;
}
#endif

int bcf_case_managed(void) {
  test_bcf53_static_equivalence();
  test_bcf36_static_equivalence();
  test_bcf52t_static_equivalence();
  test_bcf53_policy_ceiling();
  test_bcf36_policy_ceiling();
  test_bcf52t_policy_ceiling();
  test_bcf53x_policy_ceiling();
  test_bcf36x_policy_ceiling();
  test_bcf52tx_policy_ceiling();
  test_bcf53();
  test_bcf36();
  test_bcf52t();
  test_bcf53_batch_grow();
  test_bcf36_batch_grow();
  test_bcf52t_batch_grow();
  test_threaded_growth();
  test_bcf53x();
  test_bcf36x();
  test_bcf52tx();
  test_bcf53x_insert_observability();
  test_bcf36x_insert_observability();
  test_bcf52tx_insert_observability();
  test_bcf53x_x0_exceeds_normalization();
  test_bcf36x_x0_exceeds_normalization();
  test_bcf52tx_x0_exceeds_normalization();
  test_bcf53x_batch_grow();
  test_bcf36x_batch_grow();
  test_bcf52tx_batch_grow();
  test_bcf52t_batch_chunk_boundaries();
  test_bcf53_terminal_recovery();
  test_bcf36_terminal_recovery();
  test_bcf52t_terminal_recovery();
  test_bcf53_stream_edges();
  test_bcf36_stream_edges();
  test_bcf52t_stream_edges();
  test_bcf53x_stream_edges();
  test_bcf36x_stream_edges();
  test_bcf52tx_stream_edges();
  test_bcf53x_terminal_recovery();
  test_bcf36x_terminal_recovery();
  test_bcf52tx_terminal_recovery();
  test_bcf53_intermediate_growth_retry();
  test_bcf36_intermediate_growth_retry();
  test_bcf52t_intermediate_growth_retry();
  test_bcf53x_intermediate_growth_retry();
  test_bcf36x_intermediate_growth_retry();
  test_bcf52tx_intermediate_growth_retry();
  test_bcf53_growth_budget_boundary();
  test_bcf36_growth_budget_boundary();
  test_bcf52t_growth_budget_boundary();
  test_bcf53x_growth_budget_boundary();
  test_bcf36x_growth_budget_boundary();
  test_bcf52tx_growth_budget_boundary();
  test_bcf53_partial_base_group();
  test_bcf36_partial_base_group();
  test_bcf52t_partial_base_group();
  test_bcf53x_partial_base_group();
  test_bcf36x_partial_base_group();
  test_bcf52tx_partial_base_group();
  test_bcf53_one_front_public_accounting();
  test_bcf36_one_front_public_accounting();
  test_bcf52t_one_front_public_accounting();
  test_bcf53x_one_front_public_accounting();
  test_bcf36x_one_front_public_accounting();
  test_bcf52tx_one_front_public_accounting();
  test_bcf53_unequal_level_merge();
  test_bcf36_unequal_level_merge();
  test_bcf52t_unequal_level_merge();
  test_bcf53x_unequal_level_merge();
  test_bcf36x_unequal_level_merge();
  test_bcf52tx_unequal_level_merge();
  test_bcf53_restore_retry();
  test_bcf36_restore_retry();
  test_bcf52t_restore_retry();
  test_bcf53x_restore_retry();
  test_bcf36x_restore_retry();
  test_bcf52tx_restore_retry();
  test_threaded_x_growth();
  test_bcf52t_concurrent_batch_growth();
  test_bcf52tx_concurrent_batch_growth();
  puts("Managed BCF growth, merge, restore, replay, and concurrent insertion passed");
  return 0;
}
