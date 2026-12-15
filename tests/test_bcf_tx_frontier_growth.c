#include "bcf_native_cases.h"
#include "draugr/bcf_internal.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

int bcf_case_tx_frontier_growth(void) {
  const uint32_t base = 1u, level = 1u;
  bcf_x_geometry_t geometry;
  assert(bcf_x_geometry(BCF_X_PROFILE_52T, &geometry));
  bcf_x_table_t *table = bcf_x_table_create(BCF_X_PROFILE_52T, base, level);
  assert(table != NULL && bcf_x_table_validate(table));
  const bcf_x_decoded_t incoming = {.front_bucket = 0u, .minibucket = 1u,
      .low_remainder = 0u, .extension = 0u, .length = 0u};
  uint8_t before[64], after[64];
  bcf_x_record_t records[64];
  uint32_t count = 0u;
  assert(bcf_x_test_copy_bucket(table, false, incoming.front_bucket, before));
  assert(bcf_vx_bucket_enumerate(before, &geometry, false, level,
                                 records, 64u, &count));
  assert(count == 0u);
  uint64_t canonical = 0u;
  assert(bcf_x_encode(&geometry, base, level, &incoming, &canonical));
  assert(bcf_x_table_replay(table, canonical, incoming.length) == BCF_OK);
  assert(bcf_x_table_validate(table));
  assert(bcf_x_test_copy_bucket(table, false, incoming.front_bucket, after));
  assert(bcf_vx_bucket_enumerate(after, &geometry, false, level,
                                 records, 64u, &count));
  assert(count == 1u && records[0].minibucket == incoming.minibucket &&
         records[0].low_remainder == incoming.low_remainder &&
         records[0].length == incoming.length && records[0].extension == incoming.extension);
  const uint32_t inserted_rank = records[0].minibucket *
      (UINT32_C(1) << (geometry.base_remainder_bits - level)) + records[0].low_remainder;
  assert(inserted_rank > 0u);
  bcf_x_table_destroy(table);
  printf("PASS TX empty-front replay adds rank %u above previous bound 0\n", inserted_rank);
  return 0;
}
