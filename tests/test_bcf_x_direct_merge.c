#include "bcf_native_cases.h"
#include "draugr/bcf_internal.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  uint64_t canonical;
  uint32_t retained_x;
} exact_record_t;

typedef struct {
  exact_record_t *records;
  size_t count;
  size_t capacity;
} exact_records_t;

static bool collect_exact(uint64_t canonical, uint32_t retained_x,
                          void *opaque) {
  exact_records_t *records = opaque;
  if (records->count == records->capacity) {
    size_t next = records->capacity == 0u ? 64u : records->capacity * 2u;
    exact_record_t *grown = realloc(records->records, next * sizeof(*grown));
    assert(grown != NULL);
    records->records = grown;
    records->capacity = next;
  }
  records->records[records->count++] =
      (exact_record_t){canonical, retained_x};
  return true;
}

static int compare_exact(const void *left, const void *right) {
  const exact_record_t *a = left, *b = right;
  if (a->canonical != b->canonical)
    return a->canonical < b->canonical ? -1 : 1;
  if (a->retained_x != b->retained_x)
    return a->retained_x < b->retained_x ? -1 : 1;
  return 0;
}

static exact_records_t snapshot(const bcf_x_table_t *table) {
  exact_records_t records = {0};
  assert(bcf_x_table_enumerate(table, collect_exact, &records) == BCF_OK);
  qsort(records.records, records.count, sizeof(*records.records), compare_exact);
  return records;
}

static void assert_equal(const exact_records_t *a, const exact_records_t *b) {
  assert(a->count == b->count);
  for (size_t i = 0u; i < a->count; ++i) {
    assert(a->records[i].canonical == b->records[i].canonical);
    assert(a->records[i].retained_x == b->records[i].retained_x);
  }
}

static uint64_t mix64(uint64_t value) {
  value ^= value >> 30u;
  value *= UINT64_C(0xbf58476d1ce4e5b9);
  value ^= value >> 27u;
  value *= UINT64_C(0x94d049bb133111eb);
  return value ^ (value >> 31u);
}

#define DEFINE_MANAGED_FALLBACK(prefix)                                      \
  static void prefix##_managed_fallback(void) {                              \
    bcf_options_t options = BCF_OPTIONS_INIT(8u, 3u);                        \
    bcf_err_t error = BCF_OK;                                                \
    struct prefix##_t *left = prefix##_create(&options, &error);             \
    struct prefix##_t *right = prefix##_create(&options, &error);            \
    assert(left != NULL && right != NULL && error == BCF_OK);                \
    for (uint64_t i = 0u; i < 4u; ++i) {                                    \
      assert(prefix##_insert(left, mix64(i), NULL) == BCF_OK);               \
      assert(prefix##_insert(right, mix64(i + 4u), NULL) == BCF_OK);         \
    }                                                                        \
    assert(bcf_x_test_exchange_direct_merge_error(BCF_ERR_FULL) == BCF_OK);  \
    struct prefix##_t *merged =                                              \
        prefix##_merge(left, right, &options, &error);                       \
    assert(merged != NULL && error == BCF_OK &&                              \
           prefix##_count(merged) == 8u && prefix##_validate(merged));       \
    assert(bcf_x_test_exchange_direct_merge_error(BCF_OK) == BCF_OK);        \
    for (uint64_t i = 0u; i < 8u; ++i)                                      \
      assert(prefix##_lookup(merged, mix64(i)));                             \
    prefix##_destroy(merged);                                                \
    prefix##_destroy(right);                                                 \
    prefix##_destroy(left);                                                  \
  }
DEFINE_MANAGED_FALLBACK(bcf53x)
DEFINE_MANAGED_FALLBACK(bcf36x)
DEFINE_MANAGED_FALLBACK(bcf52tx)
#undef DEFINE_MANAGED_FALLBACK

static void fill_exact(bcf_x_table_t *table, bcf_x_profile_t profile,
                       uint32_t base_fronts, uint32_t level, size_t wanted,
                       uint64_t salt) {
  bcf_x_geometry_t geometry;
  assert(bcf_x_geometry(profile, &geometry));
  size_t accepted = 0u;
  for (uint64_t ordinal = 0u; accepted < wanted && ordinal < wanted * 100u;
       ++ordinal) {
    uint32_t retained = level == 0u ? 0u : (uint32_t)(ordinal % (level + 1u));
    bcf_x_decoded_t decoded;
    uint64_t canonical;
    assert(bcf_x_decode(&geometry, base_fronts, level, retained,
                        mix64(ordinal + salt), &decoded));
    assert(bcf_x_encode(&geometry, base_fronts, level, &decoded, &canonical));
    bcf_err_t status = bcf_x_table_replay(table, canonical, retained);
    if (status == BCF_OK)
      ++accepted;
    else
      assert(status == BCF_ERR_FULL);
  }
  assert(accepted == wanted && bcf_x_table_validate(table));
}

static void check_lock_bits_clear(const bcf_x_table_t *table) {
  bcf_x_test_layout_t layout;
  assert(bcf_x_test_layout(table, &layout));
  if (layout.profile != BCF_X_PROFILE_52T)
    return;
  uint8_t bucket[64];
  for (uint32_t i = 0u; i < layout.front_count; ++i) {
    assert(bcf_x_test_copy_bucket(table, false, i, bucket));
    assert((bucket[63] & UINT8_C(0x80)) == 0u);
  }
  for (uint32_t i = 0u; i < layout.back_count; ++i) {
    assert(bcf_x_test_copy_bucket(table, true, i, bucket));
    assert((bucket[63] & UINT8_C(0x80)) == 0u);
  }
}

static size_t backyard_record_count(const bcf_x_table_t *table) {
  bcf_x_test_layout_t layout;
  bcf_x_geometry_t geometry;
  assert(bcf_x_test_layout(table, &layout));
  assert(bcf_x_geometry(layout.profile, &geometry));
  size_t total = 0u;
  uint8_t bucket[64];
  bcf_x_record_t records[64];
  for (uint32_t i = 0u; i < layout.back_count; ++i) {
    uint32_t count = 0u;
    assert(bcf_x_test_copy_bucket(table, true, i, bucket));
    assert(bcf_vx_bucket_enumerate(bucket, &geometry, true,
                                   layout.expansion_level, records, 64u,
                                   &count));
    total += count;
  }
  return total;
}

static void run_case(bcf_x_profile_t profile, uint32_t level, bool grow,
                     bool self_merge) {
  const uint32_t base_fronts = 8u;
  bcf_x_table_t *left = bcf_x_table_create(profile, base_fronts, level);
  bcf_x_table_t *right = self_merge ? left :
      bcf_x_table_create(profile, base_fronts, level);
  assert(left != NULL && right != NULL);
  size_t source_capacity = bcf_x_table_max_x_slot_capacity(left);
  size_t wanted = source_capacity / (grow ? 3u : 8u);
  if (wanted < 8u) wanted = 8u;
  fill_exact(left, profile, base_fronts, level, wanted,
             UINT64_C(0x243f6a8885a308d3));
  if (!self_merge)
    fill_exact(right, profile, base_fronts, level, wanted,
               UINT64_C(0x13198a2e03707344));
  exact_records_t left_before = snapshot(left);
  exact_records_t right_before = snapshot(right);
  assert(bcf_x_table_merge_direct(left, right, left) ==
         BCF_ERR_INVALID_PARAM);
  uint32_t target_level = level + (grow ? 1u : 0u);
  bcf_x_table_t *direct = bcf_x_table_create(profile, base_fronts, target_level);
  bcf_x_table_t *replay = bcf_x_table_create(profile, base_fronts, target_level);
  assert(direct != NULL && replay != NULL);
  assert(bcf_x_table_merge_direct(left, right, direct) == BCF_OK);
  assert(bcf_x_table_migrate_private(left, replay) == BCF_OK);
  assert(bcf_x_table_migrate_private(right, replay) == BCF_OK);
  assert(bcf_x_table_validate(direct) && bcf_x_table_validate(replay));
  exact_records_t direct_records = snapshot(direct);
  exact_records_t replay_records = snapshot(replay);
  assert_equal(&direct_records, &replay_records);
  exact_records_t left_after = snapshot(left);
  exact_records_t right_after = snapshot(right);
  assert_equal(&left_before, &left_after);
  assert_equal(&right_before, &right_after);
  check_lock_bits_clear(direct);
  free(right_after.records);
  free(left_after.records);
  free(replay_records.records);
  free(direct_records.records);
  free(right_before.records);
  free(left_before.records);
  bcf_x_table_destroy(replay);
  bcf_x_table_destroy(direct);
  if (!self_merge) bcf_x_table_destroy(right);
  bcf_x_table_destroy(left);
}

static void run_mixed_tie_case(bcf_x_profile_t profile) {
  const uint32_t base_fronts = 8u, level = 3u;
  bcf_x_table_t *left = bcf_x_table_create(profile, base_fronts, level);
  bcf_x_table_t *right = bcf_x_table_create(profile, base_fronts, level);
  bcf_x_table_t *direct = bcf_x_table_create(profile, base_fronts, level);
  bcf_x_table_t *replay = bcf_x_table_create(profile, base_fronts, level);
  assert(left != NULL && right != NULL && direct != NULL && replay != NULL);
  /* All records share one structural (m,r) key, while retained lengths and
   * extension values differ. Six copies force BCF36X's boundary tie to split
   * and exercise shortest-width selection plus exact tail replay. */
  for (uint32_t length = 0u; length <= level; ++length) {
    uint64_t canonical = (UINT64_C(1) << length) - 1u;
    for (uint32_t copy = 0u; copy < 6u; ++copy) {
      assert(bcf_x_table_replay(left, canonical, length) == BCF_OK);
      assert(bcf_x_table_replay(right, canonical, length) == BCF_OK);
    }
  }
  assert(bcf_x_table_merge_direct(left, right, direct) == BCF_OK);
  assert(bcf_x_table_migrate_private(left, replay) == BCF_OK);
  assert(bcf_x_table_migrate_private(right, replay) == BCF_OK);
  exact_records_t direct_records = snapshot(direct);
  exact_records_t replay_records = snapshot(replay);
  assert_equal(&direct_records, &replay_records);
  assert(bcf_x_table_count(direct) == 48u && bcf_x_table_validate(direct));
  check_lock_bits_clear(direct);
  free(replay_records.records);
  free(direct_records.records);
  bcf_x_table_destroy(replay);
  bcf_x_table_destroy(direct);
  bcf_x_table_destroy(right);
  bcf_x_table_destroy(left);
}

static void run_empty_cases(bcf_x_profile_t profile) {
  const uint32_t base_fronts = 8u;
  bcf_x_table_t *empty = bcf_x_table_create(profile, base_fronts, 0u);
  bcf_x_table_t *populated = bcf_x_table_create(profile, base_fronts, 0u);
  assert(empty != NULL && populated != NULL);
  fill_exact(populated, profile, base_fronts, 0u, 8u,
             UINT64_C(0xa4093822299f31d0));
  for (uint32_t target_level = 0u; target_level <= 1u; ++target_level) {
    bcf_x_table_t *direct =
        bcf_x_table_create(profile, base_fronts, target_level);
    bcf_x_table_t *replay =
        bcf_x_table_create(profile, base_fronts, target_level);
    assert(direct != NULL && replay != NULL);
    assert(bcf_x_table_merge_direct(empty, populated, direct) == BCF_OK);
    assert(bcf_x_table_migrate_private(populated, replay) == BCF_OK);
    exact_records_t direct_records = snapshot(direct);
    exact_records_t replay_records = snapshot(replay);
    assert_equal(&direct_records, &replay_records);
    free(replay_records.records);
    free(direct_records.records);
    bcf_x_table_destroy(replay);
    bcf_x_table_destroy(direct);
  }
  bcf_x_table_t *both_empty = bcf_x_table_create(profile, base_fronts, 0u);
  assert(both_empty != NULL);
  assert(bcf_x_table_merge_direct(empty, empty, both_empty) == BCF_OK);
  assert(bcf_x_table_count(both_empty) == 0u &&
         bcf_x_table_validate(both_empty));
  check_lock_bits_clear(both_empty);
  bcf_x_table_destroy(both_empty);
  bcf_x_table_destroy(populated);
  bcf_x_table_destroy(empty);
}

static void run_backyard_repair_case(bcf_x_profile_t profile) {
  const uint32_t base_fronts = 8u, source_level = 2u;
  bcf_x_table_t *left =
      bcf_x_table_create(profile, base_fronts, source_level);
  bcf_x_table_t *right =
      bcf_x_table_create(profile, base_fronts, source_level);
  assert(left != NULL && right != NULL);
  bcf_x_test_layout_t layout;
  assert(bcf_x_test_layout(left, &layout));
  for (uint32_t copy = 0u; copy < layout.front_capacity + 4u; ++copy)
    assert(bcf_x_table_replay(left, 0u, source_level) == BCF_OK);
  fill_exact(right, profile, base_fronts, source_level, 8u,
             UINT64_C(0x452821e638d01377));
  assert(backyard_record_count(left) != 0u);
  bcf_x_table_t *direct =
      bcf_x_table_create(profile, base_fronts, source_level + 1u);
  bcf_x_table_t *replay =
      bcf_x_table_create(profile, base_fronts, source_level + 1u);
  assert(direct != NULL && replay != NULL);
  assert(bcf_x_table_merge_direct(left, right, direct) == BCF_OK);
  assert(bcf_x_table_migrate_private(left, replay) == BCF_OK);
  assert(bcf_x_table_migrate_private(right, replay) == BCF_OK);
  exact_records_t direct_records = snapshot(direct);
  exact_records_t replay_records = snapshot(replay);
  assert_equal(&direct_records, &replay_records);
  assert(bcf_x_table_validate(direct));
  check_lock_bits_clear(direct);
  free(replay_records.records);
  free(direct_records.records);
  bcf_x_table_destroy(replay);
  bcf_x_table_destroy(direct);
  bcf_x_table_destroy(right);
  bcf_x_table_destroy(left);
}

static void run_sparse_dense_tie_case(bcf_x_profile_t profile) {
  const uint32_t base_fronts = 8u, left_level = 0u, right_level = 1u, target_level = 3u;
  bcf_x_table_t *left = bcf_x_table_create(profile, base_fronts, left_level);
  bcf_x_table_t *right = bcf_x_table_create(profile, base_fronts, right_level);
  bcf_x_table_t *target = bcf_x_table_create(profile, base_fronts, target_level);
  assert(left != NULL && right != NULL && target != NULL);
  bcf_x_geometry_t geometry;
  bcf_x_test_layout_t layout;
  assert(bcf_x_geometry(profile, &geometry) && bcf_x_test_layout(left, &layout));
  const uint32_t left_copies = layout.front_capacity + 4u;
  const uint32_t right_copies = 4u;
  exact_records_t expected_left = {0}, expected_right = {0}, expected = {0};
  for (uint32_t i = 0u; i < left_copies; ++i) {
    assert(collect_exact(0u, 0u, &expected_left));
    assert(collect_exact(0u, 0u, &expected));
    assert(bcf_x_table_replay(left, 0u, 0u) == BCF_OK);
  }
  for (uint32_t i = 0u; i < right_copies; ++i) {
    assert(collect_exact(0u, 1u, &expected_right));
    assert(collect_exact(0u, 1u, &expected));
    assert(bcf_x_table_replay(right, 0u, 1u) == BCF_OK);
  }
  qsort(expected.records, expected.count, sizeof(*expected.records), compare_exact);
  bcf_x_decoded_t left_at_target, right_at_target;
  assert(bcf_x_decode(&geometry, base_fronts, target_level, 0u, 0u, &left_at_target));
  assert(bcf_x_decode(&geometry, base_fronts, target_level, 1u, 0u, &right_at_target));
  assert(left_at_target.front_bucket == right_at_target.front_bucket);
  assert(left_at_target.minibucket == right_at_target.minibucket);
  assert(left_at_target.low_remainder == right_at_target.low_remainder);
  assert(left_at_target.length != right_at_target.length);
  assert(backyard_record_count(left) != 0u);
  assert(bcf_x_table_validate(left) && bcf_x_table_validate(right));
  check_lock_bits_clear(left);
  check_lock_bits_clear(right);
  exact_records_t left_before = snapshot(left), right_before = snapshot(right);
  assert_equal(&left_before, &expected_left);
  assert_equal(&right_before, &expected_right);
  assert(bcf_x_table_merge_direct_sparse(left, right, target) == BCF_OK);
  assert(bcf_x_table_validate(target));
  exact_records_t result = snapshot(target);
  assert_equal(&result, &expected);
  exact_records_t left_after = snapshot(left), right_after = snapshot(right);
  assert_equal(&left_before, &left_after);
  assert_equal(&right_before, &right_after);
  check_lock_bits_clear(target);
  free(left_after.records); free(right_after.records); free(result.records);
  free(left_before.records); free(right_before.records);
  free(expected_left.records); free(expected_right.records); free(expected.records);
  bcf_x_table_destroy(target); bcf_x_table_destroy(right); bcf_x_table_destroy(left);
}

/* Use canonical integers immediately on either side of the child boundary.
 * With odd M these share a source run. Vary both child counts independently
 * through exact fit, including the final payload byte and TX lock bit. */
static void run_base_splits(bcf_x_profile_t profile) {
  bcf_x_geometry_t g;
  assert(bcf_x_geometry(profile, &g));
  const uint32_t capacity = ((g.concurrent ? 511u : 512u) - g.minibuckets) /
                            (1u + g.base_remainder_bits);
  const uint64_t middle = (uint64_t)g.minibuckets << (g.base_remainder_bits - 1u);
  for (uint32_t a = 0; a <= capacity; ++a) {
    for (uint32_t b = 0; b <= capacity; ++b) {
      if (!a && !b)
        continue;
      bcf_x_table_t *left = bcf_x_table_create(profile, 1u, 0u);
      bcf_x_table_t *right = bcf_x_table_create(profile, 1u, 0u);
      assert(left && right);
      exact_records_t expected = {0};
      for (uint32_t i = 0; i < a + b; ++i) {
        uint64_t key = i < a ? middle - 1u - (i % 7u) : middle + (i % 5u);
        assert(bcf_x_table_replay(i & 1u ? left : right, key, 0u) == BCF_OK);
        assert(collect_exact(key, 0u, &expected));
      }
      qsort(expected.records, expected.count, sizeof(*expected.records), compare_exact);
      bcf_err_t error;
      bcf_x_table_t *merged = bcf_x_table_merge(left, right, &error);
      assert(merged && error == BCF_OK && bcf_x_table_validate(merged));
      assert(backyard_record_count(merged) == 0u);
      check_lock_bits_clear(merged);
      exact_records_t result = snapshot(merged);
      assert_equal(&expected, &result);
      free(result.records);
      free(expected.records);
      bcf_x_table_destroy(merged);
      bcf_x_table_destroy(right);
      bcf_x_table_destroy(left);
    }
  }
}

/* Each length tuple and routing pattern is a separate parent. Exercise
 * both child payload origins, including empty inputs and duplicate keys. */
static void run_packed_blocks(bcf_x_profile_t profile) {
  bcf_x_geometry_t g;
  assert(bcf_x_geometry(profile, &g));
  enum { parents = 2 * 209 + 1 };
  bcf_x_table_t *a = bcf_x_table_create(profile, parents, 0);
  bcf_x_table_t *b = bcf_x_table_create(profile, parents, 0);
  assert(a && b);
  exact_records_t expected = {0};
  unsigned owner = 0;
  for (unsigned side = 0; side < 2; ++side) {
    for (unsigned lengths = 0; lengths < 256; ++lengths) {
      unsigned n = 0;
      for (unsigned j = 0; j < 4; ++j)
        n += (lengths >> (2 * j)) & 3u;
      if (n > 3)
        continue;
      for (unsigned route = 0; route < (1u << n); ++route, ++owner) {
        unsigned t = 0;
        for (unsigned j = 0; j < 4; ++j) {
          unsigned m = (side ? g.minibuckets - 2u : 0u) + (j & 1u);
          unsigned count = (lengths >> (2 * j)) & 3u;
          for (unsigned i = 0; i < count; ++i, ++t) {
            uint64_t key = ((uint64_t)owner * g.minibuckets + m)
                           << g.base_remainder_bits;
            key |= ((route >> t) & 1u) << (g.base_remainder_bits - 1);
            key |= t + 1;
            assert(bcf_x_table_replay(j < 2 ? a : b, key, 0) == BCF_OK);
            assert(collect_exact(key, 0, &expected));
          }
        }
      }
    }
  }
  assert(owner == parents - 1);
  /* The run ends with bit 63 set and its delimiter in an otherwise
   * empty upper metadata word. BCF36X has only 64 metadata bits. */
  if (g.minibuckets > 36) {
    uint64_t key = ((uint64_t)parents * g.minibuckets - 1) << g.base_remainder_bits;
    for (unsigned i = 0; i < 65 - g.minibuckets; ++i) {
      assert(bcf_x_table_replay(a, key, 0) == BCF_OK);
      assert(collect_exact(key, 0, &expected));
    }
  }
  bcf_x_table_t *out = bcf_x_table_create(profile, parents, 1);
  assert(out && bcf_x_table_merge_direct(a, b, out) == BCF_OK);
  assert(bcf_x_table_validate(out));
  check_lock_bits_clear(out);
  qsort(expected.records, expected.count, sizeof(*expected.records), compare_exact);
  exact_records_t actual = snapshot(out);
  assert_equal(&expected, &actual);
  free(expected.records);
  free(actual.records);
  bcf_x_table_destroy(out);
  bcf_x_table_destroy(a);
  bcf_x_table_destroy(b);
}

/* A retained tag is part of the record, including when several copies
 * share a structural key. Exercise insertion against an existing tail. */
static void run_tagged_delta(bcf_x_profile_t profile) {
  for (uint32_t level = 0; level <= 3; ++level) {
    bcf_x_table_t *base = bcf_x_table_create(profile, 8, level);
    bcf_x_table_t *delta = bcf_x_table_create(profile, 8, level);
    bcf_x_table_t *out = bcf_x_table_create(profile, 8, level);
    bcf_x_test_layout_t layout;
    assert(base && delta && out && bcf_x_test_layout(base, &layout));
    exact_records_t wanted = {0};
    for (uint32_t i = 0; i < layout.front_capacity + 8; ++i) {
      assert(bcf_x_table_replay(base, 0, level) == BCF_OK);
      assert(collect_exact(0, level, &wanted));
    }
    assert(backyard_record_count(base) == 8);
    for (uint32_t tag = 0; tag <= level; ++tag) {
      uint64_t key = (UINT64_C(1) << tag) - 1;
      assert(bcf_x_table_replay(delta, key, tag) == BCF_OK);
      assert(collect_exact(key, tag, &wanted));
    }
    assert(bcf_x_table_merge_direct(base, delta, out) == BCF_OK);
    assert(bcf_x_table_validate(out));
    check_lock_bits_clear(out);
    qsort(wanted.records, wanted.count, sizeof(*wanted.records), compare_exact);
    exact_records_t actual = snapshot(out);
    assert_equal(&wanted, &actual);
    free(wanted.records);
    free(actual.records);
    bcf_x_table_destroy(out);
    if (!level) {
      /* Owner zero has only one choice. Neither the copy nor the fresh
       * rebuild can accommodate its final spill. */
      for (unsigned i = 8; i < layout.back_capacity; ++i)
        assert(bcf_x_table_replay(base, 0, 0) == BCF_OK);
      out = bcf_x_table_create(profile, 8, 0);
      assert(out && bcf_x_table_merge_direct(base, delta, out) == BCF_ERR_FULL);
      assert(bcf_x_table_count(base) == layout.front_capacity + layout.back_capacity);
      assert(bcf_x_table_count(delta) == 1);
      assert(bcf_x_table_validate(base) && bcf_x_table_validate(delta));
      bcf_x_table_destroy(out);
    }
    bcf_x_table_destroy(delta);
    bcf_x_table_destroy(base);
  }
}

static void run_delta_ring(bcf_x_profile_t profile) {
  bcf_x_table_t *a = bcf_x_table_create(profile, 12, 0);
  bcf_x_table_t *b = bcf_x_table_create(profile, 12, 0);
  bcf_x_test_layout_t layout;
  assert(a && b && bcf_x_test_layout(a, &layout) && !layout.back_scale);
  /* Owners 1, 10 and 2 form a triangle. Fill buckets 0 and 1 with
   * forced copies after placing the movable ones. The new forced copy
   * at 0 needs two moves, from 1 to 2 and from 0 to 1. */
  const unsigned owners[] = {1, 10, 0, 9, 2};
  const unsigned extra[] = {2, 3, layout.back_capacity - 1,
                            layout.back_capacity - 2, 1};
  for (unsigned j = 0; j < 5; ++j) {
    uint64_t key = ((uint64_t)owners[j] * layout.geometry.minibuckets)
                   << layout.geometry.base_remainder_bits;
    for (unsigned i = 0; i < layout.front_capacity + extra[j]; ++i)
      assert(bcf_x_table_replay(a, key, 0) == BCF_OK);
  }
  assert(bcf_x_table_validate(a));
  assert(bcf_x_table_replay(b, 0, 0) == BCF_OK);
  exact_records_t before = snapshot(a), expected = snapshot(a);
  assert(collect_exact(0, 0, &expected));
  qsort(expected.records, expected.count, sizeof(*expected.records), compare_exact);
  for (unsigned reverse = 0; reverse < 2; ++reverse) {
    bcf_x_table_t *out = bcf_x_table_create(profile, 12, 0);
    bcf_x_test_events_reset();
    assert(out && bcf_x_table_merge_direct(reverse ? b : a, reverse ? a : b, out) == BCF_OK);
    assert(bcf_x_test_events_get().merge_moves == 2);
    assert(bcf_x_table_validate(out));
    check_lock_bits_clear(out);
    exact_records_t actual = snapshot(out);
    assert_equal(&expected, &actual);
    free(actual.records);
    bcf_x_table_destroy(out);
  }
  exact_records_t after = snapshot(a);
  assert_equal(&before, &after);
  free(before.records);
  free(after.records);
  free(expected.records);
  bcf_x_table_destroy(a);
  bcf_x_table_destroy(b);
}

static void run_static_retry(bcf_x_profile_t profile) {
  bcf_x_table_t *source = bcf_x_table_create(profile, 1u, 0u);
  assert(source && bcf_x_table_replay(source, 7u, 0u) == BCF_OK);
  bcf_err_t error;
  assert(bcf_x_test_exchange_direct_merge_error(BCF_ERR_INTEGRITY) == BCF_OK);
  assert(!bcf_x_table_merge(source, source, &error) && error == BCF_ERR_INTEGRITY);
  assert(bcf_x_test_exchange_direct_merge_error(BCF_ERR_FULL) == BCF_OK);
  bcf_x_table_t *merged = bcf_x_table_merge(source, source, &error);
  assert(merged && error == BCF_OK && bcf_x_table_validate(merged));
  assert(bcf_x_test_exchange_direct_merge_error(BCF_OK) == BCF_OK);
  exact_records_t result = snapshot(merged);
  assert(result.count == 2u);
  for (size_t i = 0; i < result.count; ++i)
    assert(result.records[i].canonical == 7u && result.records[i].retained_x == 0u);
  assert(bcf_x_table_count(source) == 1u && bcf_x_table_validate(source));
  free(result.records);
  bcf_x_table_destroy(merged);
  bcf_x_table_destroy(source);
}

/* Independent charge DP for a single tie. Store n+1 (zero means
 * unreachable). At fixed backyard charges a,b, the largest n minimizes
 * the front cost W-a-b-4n and maximizes the threshold margin. */
static void check_tie(bcf_x_table_t *t, unsigned before, uint8_t *widths, unsigned n) {
  bcf_x_test_layout_t layout;
  assert(bcf_x_test_layout(t, &layout));
  const unsigned budget = 512 - layout.geometry.concurrent - layout.geometry.minibuckets;
  const unsigned unit = layout.geometry.base_remainder_bits;
  const unsigned stride = budget + 1;
  uint8_t *dp = calloc(stride * stride, 1);
  assert(dp && layout.expansion_level == 3);
  dp[0] = (uint8_t)(before + 1);
  unsigned total = before * (unit + 4);
  for (unsigned i = 0; i < n; ++i) {
    unsigned cost = unit + 4 + widths[i];
    total += cost;
    for (unsigned a = stride; a-- > 0;)
      for (unsigned b = stride; b-- > 0;) {
        unsigned pos = a * stride + b;
        unsigned v = dp[pos];
        if (!v)
          continue;
        if (a + cost <= budget && v > dp[pos + cost * stride])
          dp[pos + cost * stride] = (uint8_t)v;
        if (b + cost <= budget && v > dp[pos + cost])
          dp[pos + cost] = (uint8_t)v;
        dp[pos] = total - a - b - 4 * v <= budget ? (uint8_t)(v + 1) : 0;
      }
  }
  uint16_t right[513];
  assert(bcf_x_test_merge_tie(t, before, widths, n, right));
  unsigned best = UINT16_MAX;
  for (unsigned a = 0; a <= budget; ++a) {
    unsigned expected = UINT16_MAX;
    for (unsigned b = 0; b < best && b <= budget; ++b) {
      unsigned v = dp[a * stride + b];
      if (v && (!(a + b) || v > layout.front_capacity)) {
        expected = best = b;
        break;
      }
    }
    assert(right[a] == expected);
  }
  free(dp);
}

static bool enumerate_edges(unsigned n, const uint8_t *ends, uint8_t *room,
                            const uint8_t *options) {
  if (!n)
    return true;
  unsigned v = ends[0], w = ends[1];
  for (unsigned a = 0; a <= room[v]; ++a) {
    unsigned b = options[a];
    if (b > room[w])
      continue;
    room[v] -= a;
    room[w] -= b;
    bool ok = enumerate_edges(n - 1, ends + 2, room, options + 9);
    room[v] += a;
    room[w] += b;
    if (ok)
      return true;
  }
  return false;
}

static void check_graphs(void) {
  /* Tree, parallel cycle, triangle with fringe, and a chord. */
  static const uint8_t edges[][8] = {
    {0,1,1,2,2,3,3,4}, {0,1,1,0,2,1,3,2},
    {0,1,1,2,2,0,0,3}, {0,1,1,2,2,0,0,2}};
  for (unsigned trial = 0; trial < 12000; ++trial) {
    const uint8_t *ends = edges[trial % 4];
    uint8_t room[5], options[36], chosen[4];
    for (unsigned i = 0; i < 5; ++i)
      room[i] = (uint8_t)(mix64(5 * trial + i) % 9);
    memset(options, 255, sizeof(options));
    for (unsigned i = 0; i < 4; ++i) {
      unsigned best = 9;
      for (unsigned a = 0; a <= 8; ++a) {
        unsigned b = (unsigned)(mix64(36 * trial + 9 * i + a + 300) % 12);
        if (b < best)
          options[9 * i + a] = (uint8_t)(best = b);
      }
    }
    bool ok = bcf_x_test_merge_graph(4, ends, room, options, chosen);
    assert(ok == enumerate_edges(4, ends, room, options));
    if (ok)
      for (unsigned i = 0; i < 4; ++i) {
        unsigned a = chosen[i], v = ends[2 * i], w = ends[2 * i + 1];
        assert(a <= room[v]);
        unsigned b = options[9 * i + a];
        assert(b <= room[w]);
        room[v] -= a;
        room[w] -= b;
      }
  }
}

static void check_packed_delta(bcf_x_profile_t profile) {
  bcf_x_table_t *base = bcf_x_table_create(profile, 512, 0);
  bcf_x_table_t *delta = bcf_x_table_create(profile, 512, 0);
  bcf_x_test_layout_t l;
  assert(base && delta && bcf_x_test_layout(base, &l));
  /* Sweep all singleton positions, every split of a full bucket, and
   * repeated terminal runs. The untouched owners keep the ratio below 1:8. */
  unsigned M = l.geometry.minibuckets, k = l.front_capacity;
  for (unsigned f = 0; f < 512; ++f) {
    unsigned incoming = f < M ? 1 : f < M + k ? f - M + 1 : 0;
    for (unsigned i = 0; i < k; ++i) {
      unsigned m = f < M ? (i ? (i * 13 + f) % M : f) : M - 1;
      uint64_t key = (((uint64_t)f * M + m) << l.geometry.base_remainder_bits) |
                     (mix64(i + f) & ((1u << l.geometry.base_remainder_bits) - 1));
      assert(bcf_x_table_replay(i < incoming ? delta : base, key, 0) == BCF_OK);
    }
  }
  assert(bcf_x_table_count(base) / 8 >= bcf_x_table_count(delta));
  exact_records_t wanted = snapshot(base);
  assert(bcf_x_table_enumerate(delta, collect_exact, &wanted) == BCF_OK);
  qsort(wanted.records, wanted.count, sizeof(*wanted.records), compare_exact);
  for (unsigned reverse = 0; reverse < 2; ++reverse) {
    bcf_x_table_t *out = bcf_x_table_create(profile, 512, 0);
    assert(out && bcf_x_table_merge_direct(reverse ? delta : base,
                                           reverse ? base : delta, out) == BCF_OK);
    assert(bcf_x_table_validate(out));
    check_lock_bits_clear(out);
    exact_records_t got = snapshot(out);
    assert_equal(&wanted, &got);
    free(got.records);
    bcf_x_table_destroy(out);
  }
  free(wanted.records);
  bcf_x_table_destroy(base);
  bcf_x_table_destroy(delta);
}

static void check_dense_merge(bcf_x_profile_t profile) {
  bcf_x_table_t *t = bcf_x_table_create(profile, 2, 3);
  uint8_t widths[64] = {3,3,3,3,0,0,0,0,0};
  assert(t);
  unsigned before = profile == BCF_X_PROFILE_36 ? 26 : 52;
  check_tie(t, before, widths, 9);
  for (unsigned i = 0; i < 64; ++i)
    widths[i] = (uint8_t)(i % 4);
  check_tie(t, 0, widths, profile == BCF_X_PROFILE_36 ? 40 : 64);
  bcf_x_table_destroy(t);

  unsigned rescued = 0;
  for (unsigned i = 0; i < 48; ++i) {
    bcf_x_table_t *a = bcf_x_table_create(profile, 2, 3);
    bcf_x_table_t *b = bcf_x_table_create(profile, 2, 3);
    bcf_x_table_t *out = bcf_x_table_create(profile, 2, 3);
    assert(a && b && out);
    size_t n = bcf_x_table_max_x_slot_capacity(a) * 51 / 100;
    fill_exact(a, profile, 2, 3, n, 1234567u * i);
    fill_exact(b, profile, 2, 3, n, 1234567u * i + 212345678u);
    exact_records_t wanted = snapshot(a);
    assert(bcf_x_table_enumerate(b, collect_exact, &wanted) == BCF_OK);
    qsort(wanted.records, wanted.count, sizeof(*wanted.records), compare_exact);
    bcf_x_test_events_reset();
    bcf_err_t rc = bcf_x_table_merge_direct(a, b, out);
    assert(rc == BCF_OK || rc == BCF_ERR_FULL);
    if (rc == BCF_OK) {
      rescued += bcf_x_test_events_get().merge_reassigned != 0;
      assert(bcf_x_table_validate(out));
      check_lock_bits_clear(out);
      exact_records_t got = snapshot(out);
      assert_equal(&wanted, &got);
      free(got.records);
    }
    free(wanted.records);
    bcf_x_table_destroy(a);
    bcf_x_table_destroy(b);
    bcf_x_table_destroy(out);
  }
  assert(rescued);
}

static void check_many(bcf_x_profile_t profile, bool wide) {
  bcf_x_geometry_t g;
  assert(bcf_x_geometry(profile, &g));
  unsigned level = wide ? 3 : 1;
  bcf_x_table_t *src = bcf_x_table_create(profile, 8, level);
  bcf_x_table_t *out = bcf_x_table_create(profile, 8, 3);
  assert(src && out);
  /* At level three, 132 X0 copies need more than two 64-slot buffers.
   * At level one, recover mixed widths from both tiers of owner zero. */
  unsigned count = wide ? 44 : g.minibuckets;
  for (unsigned i = 0; i < count; ++i) {
    unsigned u = (i % 4) * g.minibuckets;
    unsigned len = wide ? 0 : i % 2;
    bcf_x_decoded_t r = {.front_bucket = wide ? 1 : 0,
        .minibucket = wide ? 0 : u / 4,
        .low_remainder = wide ? 0 : ((u % 4) << (g.base_remainder_bits - 3)) + i / 4,
        .length = len, .extension = len};
    uint64_t key;
    assert(bcf_x_encode(&g, 8, level, &r, &key));
    assert(bcf_x_table_replay(src, key, len) == BCF_OK);
  }
  if (!wide)
    assert(backyard_record_count(src));
  const bcf_x_table_t *inputs[16];
  for (unsigned j = 0; j < 16; ++j)
    inputs[j] = src;
  exact_records_t before = snapshot(src), want = snapshot(src);
  for (unsigned j = 1; j < 3; ++j)
    assert(bcf_x_table_enumerate(src, collect_exact, &want) == BCF_OK);
  qsort(want.records, want.count, sizeof(*want.records), compare_exact);
  assert(bcf_x_table_merge_many(inputs, 1, out) == BCF_ERR_INVALID_PARAM);
  assert(bcf_x_table_merge_many(inputs, 3, out) == BCF_OK);
  assert(bcf_x_table_validate(out));
  check_lock_bits_clear(out);
  exact_records_t got = snapshot(out);
  assert_equal(&want, &got);
  bcf_x_table_destroy(out);
  out = bcf_x_table_create(profile, 8, 3);
  assert(out && bcf_x_table_merge_many(inputs, 16, out) == BCF_ERR_FULL);
  exact_records_t after = snapshot(src);
  assert_equal(&before, &after);
  free(before.records);
  free(after.records);
  free(want.records);
  free(got.records);
  bcf_x_table_destroy(out);
  bcf_x_table_destroy(src);
}

int bcf_case_x_direct_merge(void) {
  check_graphs();
  check_many(BCF_X_PROFILE_53, true);
  for (unsigned profile = BCF_X_PROFILE_53;
       profile <= BCF_X_PROFILE_52T; ++profile) {
    for (uint32_t level = 0u; level < 3u; ++level) {
      run_case((bcf_x_profile_t)profile, level, true, false);
      run_case((bcf_x_profile_t)profile, level, true, true);
      run_case((bcf_x_profile_t)profile, level, false, false);
    }
    /* Level 3 cannot grow, so successful same-level reconstruction is the
     * only direct case available at the terminal X level. */
    run_case((bcf_x_profile_t)profile, 3u, false, false);
    run_case((bcf_x_profile_t)profile, 3u, false, true);
    check_many((bcf_x_profile_t)profile, false);
    run_base_splits((bcf_x_profile_t)profile);
    run_packed_blocks((bcf_x_profile_t)profile);
    run_delta_ring((bcf_x_profile_t)profile);
    run_tagged_delta((bcf_x_profile_t)profile);
    check_packed_delta((bcf_x_profile_t)profile);
    check_dense_merge((bcf_x_profile_t)profile);
    run_static_retry((bcf_x_profile_t)profile);
    run_mixed_tie_case((bcf_x_profile_t)profile);
    run_empty_cases((bcf_x_profile_t)profile);
    run_backyard_repair_case((bcf_x_profile_t)profile);
    run_sparse_dense_tie_case((bcf_x_profile_t)profile);
  }
  bcf53x_managed_fallback();
  bcf36x_managed_fallback();
  bcf52tx_managed_fallback();
  return 0;
}
