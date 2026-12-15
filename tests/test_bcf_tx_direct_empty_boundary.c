#include "bcf_native_cases.h"
#include "bcfx_management.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static void assert_zero_buckets(const bcf_x_table_t *table) {
  bcf_x_test_layout_t layout;
  uint8_t bucket[64], zero[64] = {0};
  assert(bcf_x_test_layout(table, &layout));
  for (uint32_t i = 0; i < layout.front_count; ++i) {
    assert(bcf_x_test_copy_bucket(table, false, i, bucket));
    assert(memcmp(bucket, zero, sizeof(bucket)) == 0);
  }
  for (uint32_t i = 0; i < layout.back_count; ++i) {
    assert(bcf_x_test_copy_bucket(table, true, i, bucket));
    assert(memcmp(bucket, zero, sizeof(bucket)) == 0);
  }
}

int bcf_case_tx_direct_empty_boundary(void) {
  const uint32_t bases[] = {1u, 3u, 5u};
  unsigned clean = 0, invalid = 0;
  for (size_t b = 0; b < sizeof(bases) / sizeof(bases[0]); ++b) {
    for (uint32_t source_level = 0; source_level < 3; ++source_level) {
      for (uint32_t target_level = source_level + 1; target_level <= 3; ++target_level) {
        bcf_x_table_t *source = bcf_x_table_create(BCF_X_PROFILE_52T, bases[b], source_level);
        bcf_x_table_t *target = bcf_x_table_create(BCF_X_PROFILE_52T, bases[b], target_level);
        assert(source && target);
        assert(bcf_x_table_count(source) == 0 && bcf_x_table_validate(source));
        assert(bcf_x_table_count(target) == 0 && bcf_x_table_validate(target));
        assert(bcf_x_table_migrate_direct(source, target) == BCF_OK);
        assert(bcf_x_table_count(source) == 0 && bcf_x_table_validate(source));
        assert(bcf_x_table_count(target) == 0 && bcf_x_table_validate(target));
        assert_zero_buckets(source);
        assert_zero_buckets(target);
        ++clean;
        bcf_x_table_destroy(target);
        bcf_x_table_destroy(source);

        source = bcf_x_table_create(BCF_X_PROFILE_52T, bases[b], source_level);
        target = bcf_x_table_create(BCF_X_PROFILE_52T, bases[b], target_level);
        assert(source && target);
        /* Deliberately violate the private fresh-candidate invariant: the
         * first 128 unary bits have no zero delimiter.  This is not a claim
         * that a managed growth path creates or exposes such a candidate. */
        memset(target->front, 0xff, 16u);
        assert(!bcf_x_table_validate(target));
        assert(bcf_x_table_count(target) == 0);
        assert(bcf_x_table_migrate_direct(source, target) == BCF_OK);
        assert(bcf_x_table_count(target) == 0 && !bcf_x_table_validate(target));
        assert(bcf_x_table_count(source) == 0 && bcf_x_table_validate(source));
        assert_zero_buckets(source);
        ++invalid;
        bcf_x_table_destroy(target);
        bcf_x_table_destroy(source);
      }
    }
  }
  printf("PASS clean=%u deliberately_invalid=%u\n", clean, invalid);
  return 0;
}
