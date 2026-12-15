#include "bcf_native_cases.h"
/* Full buckets are constructed by replay, not by writing synthetic metadata. */
#include "draugr/bcf_internal.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t occupied(const uint8_t *bucket, uint32_t bits) {
  uint32_t count = 0u;
  for (uint32_t bit = 0u; bit < bits; ++bit)
    count += (bucket[bit / 8u] >> (bit % 8u)) & 1u;
  return count;
}

int bcf_case_arm_fixed_full_failure_native(void) {
  const bcf_config_t *profiles[] = {&bcf53_config, &bcf36_config, &bcf52t_config};
  size_t cases = 0u, rejected = 0u, aliases = 0u, distinct = 0u;
  for (uint32_t profile = 0u; profile < 3u; ++profile) {
    for (uint32_t level = 0u; level < profiles[profile]->rem_bits; ++level) {
      for (uint32_t base = 1u; base <= 3u; base += 2u) {
        for (uint32_t last = 0u; last < 2u; ++last) {
          bcf_filter_t *filter = bcf_internal_target_create(profiles[profile], base, level, NULL);
          assert(filter != NULL);
          const uint32_t owner = last ? (uint32_t)filter->num_front_buckets - 1u : 0u;
          const uint32_t width = filter->cfg.rem_bits;
          const uint64_t ordinal = (uint64_t)owner * filter->cfg.minibuckets;
          const uint64_t duplicate = (ordinal << width) | 1u;
          uint32_t inserted = 0u;
          bcf_err_t status;
          while ((status = bcf_internal_generation_replay(filter, duplicate)) == BCF_OK) {
            ++inserted;
            assert(inserted <= filter->cfg.front_capacity + 2u * filter->cfg.back_capacity);
          }
          assert(status == BCF_ERR_FULL);
          const uint32_t scale = (uint32_t)((filter->num_front_buckets + 7u) >> 6u);
          const uint32_t b0 = owner / 8u;
          const uint32_t b1 = owner / 64u + (owner & 7u) * (scale + 1u);
          assert(b0 < filter->num_back_buckets && b1 < filter->num_back_buckets);
          const uint32_t front_bits = filter->cfg.minibuckets + filter->cfg.front_capacity;
          const uint32_t back_bits = filter->cfg.minibuckets + filter->cfg.back_capacity;
          assert(occupied(filter->front_buckets + (size_t)owner * 64u, front_bits) == filter->cfg.front_capacity);
          assert(occupied(filter->back_buckets + (size_t)b0 * 64u, back_bits) == filter->cfg.back_capacity);
          assert(occupied(filter->back_buckets + (size_t)b1 * 64u, back_bits) == filter->cfg.back_capacity);
          assert(inserted == filter->cfg.front_capacity + (b0 == b1 ? 1u : 2u) * filter->cfg.back_capacity);
          if (b0 == b1) ++aliases; else ++distinct;
          uint8_t *front = malloc(filter->front_allocation_bytes);
          uint8_t *back = malloc(filter->back_allocation_bytes);
          assert(front != NULL && back != NULL);
          memcpy(front, filter->front_buckets, filter->front_allocation_bytes);
          memcpy(back, filter->back_buckets, filter->back_allocation_bytes);
          uint8_t header[sizeof(*filter)];
          memcpy(header, filter, sizeof(header));
          for (uint32_t attempt = 0u; attempt < 3u; ++attempt) {
            const uint32_t mini = attempt == 0u ? 0u : filter->cfg.minibuckets - 1u;
            const uint32_t remainder = attempt == 2u ? (UINT32_C(1) << width) - 1u : 1u;
            const uint64_t canonical = ((ordinal + mini) << width) | remainder;
            assert(bcf_internal_generation_replay(filter, canonical) == BCF_ERR_FULL);
            assert(memcmp(header, filter, sizeof(header)) == 0);
            assert(memcmp(front, filter->front_buckets, filter->front_allocation_bytes) == 0);
            assert(memcmp(back, filter->back_buckets, filter->back_allocation_bytes) == 0);
            ++rejected;
          }
          free(front);
          free(back);
          bcf_internal_generation_destroy(filter);
          ++cases;
        }
      }
    }
  }
  assert(aliases != 0u && distinct != 0u);
  printf("PASS: %zu full generations; %zu unchanged rejected replays; %zu alias/%zu distinct choices\n",
      cases, rejected, aliases, distinct);
  return 0;
}
