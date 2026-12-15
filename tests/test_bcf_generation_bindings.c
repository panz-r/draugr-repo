/* Link real production objects: DRAUGR_BCF_TESTING bypasses the bindings this
 * test must exercise. The logical oracle uses base-domain integer arithmetic,
 * not production decoding or replay. Dispatch changes are serial and occur
 * only before constructing a generation. */
#include "draugr/bcf_internal.h"
#include "../src/bcfx_management.h"

#include <assert.h>
#include <fenv.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { RECORD_LIMIT = 256 };
typedef struct {
  uint64_t values[RECORD_LIMIT];
  size_t count;
} records_t;

static bool collect(uint64_t h, void *opaque) {
  records_t *records = opaque;
  assert(records->count < RECORD_LIMIT);
  records->values[records->count++] = h;
  return true;
}

static int compare(const void *a, const void *b) {
  const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
  return (x > y) - (x < y);
}

static void check_multiset(const bcf_filter_t *filter, records_t expected) {
  records_t actual = {0};
  assert(bcf_filter_enumerate(filter, collect, &actual) == BCF_OK);
  assert(actual.count == expected.count);
  if (actual.count > 1u) {
    qsort(actual.values, actual.count, sizeof(*actual.values), compare);
    qsort(expected.values, expected.count, sizeof(*expected.values), compare);
  }
  assert(memcmp(actual.values, expected.values,
                actual.count * sizeof(*actual.values)) == 0);
  assert(bcf_filter_count(filter) == expected.count);
  assert(bcf_filter_validate(filter));
}

static void check_bindings(const bcf_filter_t *filter) {
#if BCF_EXPECT_MUTATION_BINDINGS
  assert(filter->fixed_insert_key != NULL);
  assert(filter->fixed_delete_key != NULL);
#else
  assert(filter->fixed_insert_key == NULL);
  assert(filter->fixed_delete_key == NULL);
#endif
}

static uint64_t next_key(uint64_t *state) {
  *state ^= *state << 13;
  *state ^= *state >> 7;
  *state ^= *state << 17;
  return *state;
}

static uint64_t base_canonical(const bcf_config_t *cfg, size_t base,
                               uint64_t key) {
  const uint64_t ordinal = key >> cfg->rem_bits;
  const uint64_t mask = (UINT64_C(1) << cfg->rem_bits) - 1u;
  return ((((ordinal / cfg->minibuckets) % base * cfg->minibuckets +
            ordinal % cfg->minibuckets) << cfg->rem_bits) |
          (key & mask));
}

static void fixture_bit(uint8_t *bytes, uint32_t position, uint32_t value) {
  if (value != 0u)
    bytes[position / 8u] |= (uint8_t)(1u << (position % 8u));
}

static void fixture_record(uint8_t *bytes, uint32_t position, uint32_t width,
                           uint32_t value) {
  for (uint32_t bit = 0u; bit < width; ++bit)
    fixture_bit(bytes, position + bit, (value >> bit) & 1u);
}

#if defined(__x86_64__) && defined(__GNUC__) && !defined(BCF_NO_BMI2)
#include "../src/bcf_fixed_select.h"
/* Check the actual carry consumer against independent record ownership,
 * including inactive predicate bits and the highest separator. The complete
 * release-query images below separately check its production callers. */
static __attribute__((target("bmi2"))) void test_bcf36_unary_carry(void) {
  if (!bcf_runtime_dispatch_select_for_benchmark(1))
    return;
  uint64_t state = UINT64_C(0x678a243f6a8885a3), checks = 0u;
  for (uint32_t count = 0u; count <= 28u; ++count)
    for (uint32_t shape = 0u; shape < 128u; ++shape) {
      uint32_t sizes[36] = {0};
      for (uint32_t i = 0u; i < count; ++i)
        ++sizes[shape < 36u ? shape : next_key(&state) % 36u];
      uint64_t metadata = 0u;
      uint32_t bit = 0u;
      for (uint32_t m = 0u; m < 36u; ++m) {
        metadata |= ((UINT64_C(1) << sizes[m]) - 1u) << bit;
        bit += sizes[m] + 1u;
      }
      assert(bit == count + 36u && (metadata >> 63u) == 0u);
      for (uint32_t sample = 0u; sample < 64u; ++sample) {
        const uint64_t predicate = (uint32_t)next_key(&state);
        const uint64_t deposited = _pdep_u64(predicate, metadata);
        assert(UINT64_MAX - metadata >= deposited &&
               "bcf36.unary_carry.representability");
        uint32_t position = 0u;
        for (uint32_t m = 0u; m < 36u; ++m) {
          bool expected = false;
          for (uint32_t i = 0u; i < sizes[m]; ++i)
            expected |= ((predicate >> (position + i)) & 1u) != 0u;
          const uint64_t ending = _pdep_u64(UINT64_C(1) << m, ~metadata);
          assert(bcf36_unary_run_any(metadata, predicate, ending) == expected &&
                 "bcf36.unary_carry.membership");
          position += sizes[m];
          ++checks;
        }
      }
    }
  printf("PASS independent unary-carry ownership/representability: %llu checks\n",
         (unsigned long long)checks);
}
#else
static void test_bcf36_unary_carry(void) {}
#endif

/* Independent unary/payload construction exercises the actual release query
 * binding, not only the testing-only tri-state classifier. Include every
 * occupancy, both metadata words, unsorted unsigned values, empty runs, and
 * a legal owned record under either CRUMB when owner zero's choices alias.
 * A threaded query must restore its lock bits as well as leave records intact. */
static void test_complete_query_images(void) {
  const bcf_config_t *profiles[] = {&bcf53_config, &bcf36_config, &bcf52t_config};
  size_t checked = 0u;
  for (int kernel = 0; kernel <= 2; ++kernel) {
    if (!bcf_runtime_dispatch_select_for_benchmark(kernel))
      continue;
    for (size_t profile = 0u; profile < 3u; ++profile) {
      const bcf_config_t *cfg = profiles[profile];
      bcf_filter_t *filter = bcf_internal_target_create(cfg, 64u, 0u, NULL);
      assert(filter != NULL);
      const uint32_t m_count = cfg->minibuckets, width = cfg->rem_bits;
      const uint32_t mask = (UINT32_C(1) << width) - 1u;
      const uint32_t queries[] = {0u, 1u, mask >> 1u, (mask >> 1u) + 1u,
                                   mask - 1u, mask};
      const uint32_t payload = (m_count + cfg->front_capacity + 7u) / 8u;
      const uint32_t back_payload = (m_count + cfg->back_capacity + 7u) / 8u;
      for (uint32_t count = 0u; count <= cfg->front_capacity; ++count) {
        for (uint32_t shape = 0u; shape < 8u; ++shape) {
          uint32_t sizes[53] = {0}, minis[51] = {0}, values[51] = {0};
          const uint32_t pivots[] = {0u, 1u, m_count / 2u, m_count - 1u};
          for (uint32_t i = 0u; i < count; ++i)
            ++sizes[shape < 4u ? pivots[shape] : (i * 17u + shape) % m_count];
          memset(filter->front_buckets, 0, (size_t)filter->num_front_buckets * 64u);
          uint8_t *front = filter->front_buckets;
          uint32_t position = 0u, slot = 0u, max_m = 0u, max_r = 0u;
          for (uint32_t m = 0u; m < m_count; ++m) {
            for (uint32_t i = 0u; i < sizes[m]; ++i, ++position, ++slot) {
              fixture_bit(front, position, 1u);
              minis[slot] = m;
              values[slot] = queries[(slot + shape) % 6u];
              fixture_record(front, payload * 8u + slot * width, width, values[slot]);
              if (slot == 0u || m > max_m || (m == max_m && values[slot] > max_r)) {
                max_m = m;
                max_r = values[slot];
              }
            }
            ++position;
          }
          assert(slot == count);
          for (uint32_t m = 0u; m < m_count; ++m) {
            for (size_t q = 0u; q < sizeof(queries) / sizeof(*queries); ++q) {
              const uint32_t r = queries[q];
              bool expected = false;
              for (uint32_t i = 0u; i < count; ++i)
                expected |= minis[i] == m && values[i] == r;
              for (uint32_t choice = 0u; choice < 3u; ++choice) {
                memset(filter->back_buckets, 0, (size_t)filter->num_back_buckets * 64u);
                const bool back = count == cfg->front_capacity && !expected &&
                    choice != 0u && (m > max_m || (m == max_m && r > max_r));
                if (back) {
                  fixture_bit(filter->back_buckets, m, 1u);
                  fixture_record(filter->back_buckets, back_payload * 8u,
                                 width + 4u, r | ((choice - 1u) << width));
                }
                uint8_t before_front[64], before_back[64];
                memcpy(before_front, front, sizeof(before_front));
                memcpy(before_back, filter->back_buckets, sizeof(before_back));
                const uint64_t key = ((uint64_t)m << width) | r;
                const bool found = profile == 0u ? bcf53_internal_lookup_static(filter, key)
                    : profile == 1u ? bcf36_internal_lookup_static(filter, key)
                                    : bcf52t_internal_lookup_static(filter, key);
                assert(found == (expected || back));
                assert(memcmp(before_front, front, sizeof(before_front)) == 0);
                assert(memcmp(before_back, filter->back_buckets, sizeof(before_back)) == 0);
                ++checked;
              }
            }
          }
        }
      }
      bcf_internal_generation_destroy(filter);
    }
  }
  printf("PASS independent complete release-query images: %zu checks\n", checked);
}

/* No equal front word is not a complete-filter miss: a full front may own
 * a matching backyard record above its exact frontier. Check the real release
 * point and batch bindings, including the neighbouring underfull threshold.
 * The backyard query avoids both live-front and metadata-word equality; this is
 * complementary to the general image matrix's repeated edge-value palette. */
static void test_bcf36_empty_predicate_continuation(void) {
  const uint32_t counts[] = {0u, 1u, 27u, 28u};
  const uint32_t minis[] = {0u, 35u};
  size_t checked = 0u;
  for (int kernel = 0; kernel <= 2; ++kernel) {
    if (!bcf_runtime_dispatch_select_for_benchmark(kernel))
      continue;
    for (size_t c = 0u; c < sizeof(counts) / sizeof(*counts); ++c)
      for (size_t m = 0u; m < sizeof(minis) / sizeof(*minis); ++m) {
        bcf_filter_t *filter =
            bcf_internal_target_create(&bcf36_config, 64u, 0u, NULL);
        assert(filter != NULL);
        const uint64_t base = (uint64_t)minis[m] << 16u;
        for (uint32_t i = 0u; i < counts[c]; ++i)
          assert(bcf_internal_generation_replay(filter, base | 17u) == BCF_OK);
        const bool owns_back = counts[c] == 28u;
        if (owns_back)
          assert(bcf_internal_generation_replay(filter, base | 32769u) == BCF_OK);
        assert(bcf_filter_validate(filter));
        assert(filter->num_back_buckets <= 16u);
        uint8_t front_before[64], back_before[16u * 64u];
        memcpy(front_before, filter->front_buckets, sizeof(front_before));
        const size_t back_bytes = (size_t)filter->num_back_buckets * 64u;
        memcpy(back_before, filter->back_buckets, back_bytes);
        const uint64_t queries[] = {base | 32769u, base | 32770u,
                                    base | 16u, base | 17u};
        const bool expected[] = {owns_back, false, false, counts[c] != 0u};
        uint64_t bitmap = 0u;
        for (size_t q = 0u; q < sizeof(queries) / sizeof(*queries); ++q) {
          assert(bcf36_internal_lookup_static(filter, queries[q]) == expected[q] &&
                 "bcf36.empty_predicate.frontier");
          bitmap |= (uint64_t)expected[q] << q;
          ++checked;
        }
        assert(bcf36_internal_batch_query_static(filter, queries, 4u) == bitmap &&
               "bcf36.empty_predicate.batch_frontier");
        assert(memcmp(front_before, filter->front_buckets, sizeof(front_before)) == 0);
        assert(memcmp(back_before, filter->back_buckets, back_bytes) == 0);
        assert(bcf_filter_count(filter) == counts[c] + (uint32_t)owns_back);
        bcf_internal_generation_destroy(filter);
      }
  }
  assert(bcf_runtime_dispatch_select_for_benchmark(-1));
  printf("PASS empty-predicate release continuation/frame: %zu queries\n", checked);
}

/* Check the real AVX512 whole-key deletion binding against independent unary
 * construction and an explicit byte permutation, not a production selector
 * or another deletion path. Include every underfull count/mini, low/high and
 * crossing runs, duplicate/foreign matches, and poisoned inactive bytes.
 * Byte equality also detects a wrong endpoint in the metadata commit. */
static void test_bcf53_partial_delete_images(void) {
#if BCF_EXPECT_MUTATION_BINDINGS
  /* Independent first-copy and complete-image oracle for both the early
   * payload certificate and its exact fallback. Include inactive equality,
   * foreign duplicates, empty runs, and runs crossing the metadata words. */
  if (!bcf_runtime_dispatch_select_for_benchmark(2))
    return;
  bcf_filter_t *filter =
      bcf_internal_target_create(&bcf53_config, 3u, 0u, NULL);
  assert(filter != NULL && filter->fixed_delete_key != NULL);
  const size_t back_bytes = (size_t)filter->num_back_buckets * 64u;
  uint8_t *back_before = malloc(back_bytes);
  assert(back_before != NULL);
  memcpy(back_before, filter->back_buckets, back_bytes);
  uint8_t other_fronts[128];
  memcpy(other_fronts, filter->front_buckets + 64u, sizeof(other_fronts));
  uint64_t state = UINT64_C(0x667a91bc);
  size_t checks = 0u;
  bool high_run = false, crossing_run = false, empty_run = false;
  bool certified_low = false, certified_high = false;
  bool foreign_first = false, inactive_first = false;
  for (uint32_t count = 0u; count < 51u; ++count)
    for (uint32_t shape = 0u; shape < 16u; ++shape) {
      uint32_t minis[51];
      uint8_t original[64], expected[64];
      for (uint32_t i = 0u; i < 64u; ++i)
        original[i] = (uint8_t)next_key(&state);
      memset(original, 0, 13u);
      for (uint32_t i = 0u; i < count; ++i) {
        minis[i] = shape < 8u ? (shape * 7u + count) % 53u
                              : (uint32_t)(next_key(&state) % 53u);
        for (uint32_t j = i; j != 0u && minis[j] < minis[j - 1u]; --j) {
          const uint32_t temp = minis[j];
          minis[j] = minis[j - 1u];
          minis[j - 1u] = temp;
        }
        original[13u + i] = shape % 4u == 0u ? 0u
                             : shape % 4u == 1u ? UINT8_MAX
                                               : (uint8_t)next_key(&state);
      }
      uint32_t bit = 0u, item = 0u;
      for (uint32_t m = 0u; m < 53u; ++m) {
        while (item < count && minis[item] == m) {
          fixture_bit(original, bit++, 1u);
          ++item;
        }
        ++bit;
      }
      for (uint32_t m = 0u; m < 53u; ++m) {
        uint32_t start = 0u, end = 0u;
        while (start < count && minis[start] < m)
          ++start;
        end = start;
        while (end < count && minis[end] == m)
          ++end;
        empty_run |= start == end;
        high_run |= m != 0u && start + m - 1u >= 64u;
        crossing_run |= m != 0u && start + m - 1u < 64u && end + m >= 64u;
        for (uint32_t target = 0u; target < count + 4u; ++target) {
          const uint32_t r = target < count ? original[13u + target]
                               : target == count ? 0u
                               : target == count + 1u ? UINT8_MAX
                               : target == count + 2u ? 128u
                                                     : original[13u + count];
          /* Classify the actual first equality independently of the SIMD
           * certificate. Both word deposits, and its false/stale complement,
           * must reach the production consumer checked by the image oracle. */
          uint32_t payload_first = 0u;
          while (payload_first < 51u && original[13u + payload_first] != r)
            ++payload_first;
          if (payload_first < count) {
            if (minis[payload_first] == m) {
              certified_low |= payload_first + m < 64u;
              certified_high |= payload_first + m >= 64u;
            } else {
              foreign_first = true;
            }
          } else if (payload_first < 51u) {
            inactive_first = true;
          }
          uint32_t first = start;
          while (first < end && original[13u + first] != r)
            ++first;
          memcpy(filter->front_buckets, original, sizeof(original));
          memcpy(expected, original, sizeof(expected));
          if (first != end) {
            for (uint32_t i = 13u + first; i < 63u; ++i)
              expected[i] = original[i + 1u];
            /* The final inactive byte follows VPERMB's wrapped source lane.
             * This is an image contract, not an extra logical record. */
            expected[63u] = original[0];
            memset(expected, 0, 13u);
            bit = 0u;
            for (uint32_t mini = 0u; mini < 53u; ++mini) {
              for (uint32_t i = 0u; i < count; ++i)
                if (i != first && minis[i] == mini)
                  fixture_bit(expected, bit++, 1u);
              ++bit;
            }
          }
          const bcf_err_t status = bcf53_internal_delete_static(
              filter, ((uint64_t)m << 8u) | r);
          assert(status == (first != end ? BCF_OK : BCF_ERR_NOT_FOUND) &&
                 "bcf53.partial_delete.status");
          assert(memcmp(filter->front_buckets, expected, sizeof(expected)) == 0 &&
                 "bcf53.partial_delete.byte_image");
          ++checks;
        }
      }
    }
  assert(high_run && crossing_run && empty_run);
  assert(certified_low && certified_high && foreign_first && inactive_first &&
         "bcf53.partial_delete.certificate_reachability");
  assert(memcmp(filter->front_buckets + 64u, other_fronts,
                sizeof(other_fronts)) == 0);
  assert(memcmp(filter->back_buckets, back_before, back_bytes) == 0);
  free(back_before);
  bcf_internal_generation_destroy(filter);
  printf("PASS independent BCF53 partial deletion statuses/full images: %zu checks\n",
         checks);
#endif
}

/* The wide partial-delete binding may inspect inactive equality lanes. An
 * independent record array, not the deposit/ownership helper, determines the
 * first live match. Poisoned tails and foreign equalities must never commit;
 * successful deletion must preserve the exact byte image and other buckets. */
/* Full-front deletion reaches the held-view T locator. Independently pack
 * unsorted runs and duplicate remainders, then require removal of the FIRST
 * owned copy rather than accepting a membership-only answer. Empty backyards
 * isolate discovery from promotion; the public threaded suites cover promotion
 * and lock contention separately. */
static void test_bcf52t_full_front_deletion(void) {
  const int saved = bcf_runtime_dispatch_get_selected_kernel();
  uint64_t state = UINT64_C(0x78252a71);
  size_t checks = 0u;
  for (int kernel = 0; kernel <= 2; ++kernel) {
    if (!bcf_runtime_dispatch_select_for_benchmark(kernel))
      continue;
    bcf_filter_t *filter =
        bcf_internal_target_create(&bcf52t_config, 3u, 0u, NULL);
    assert(filter != NULL);
    const size_t back_bytes = (size_t)filter->num_back_buckets * 64u;
    uint8_t *back_before = malloc(back_bytes);
    assert(back_before != NULL);
    memcpy(back_before, filter->back_buckets, back_bytes);
    uint8_t other_fronts[128];
    memcpy(other_fronts, filter->front_buckets + 64u, sizeof(other_fronts));
    for (uint32_t shape = 0u; shape < 64u; ++shape) {
      uint32_t minis[51], values[51];
      uint8_t original[64] = {0};
      for (uint32_t i = 0u; i < 51u; ++i) {
        minis[i] = shape < 52u ? shape : (uint32_t)(next_key(&state) % 52u);
        for (uint32_t j = i; j != 0u && minis[j] < minis[j - 1u]; --j) {
          const uint32_t temp = minis[j];
          minis[j] = minis[j - 1u];
          minis[j - 1u] = temp;
        }
      }
      uint32_t bit = 0u;
      for (uint32_t m = 0u; m < 52u; ++m) {
        for (uint32_t i = 0u; i < 51u; ++i)
          if (minis[i] == m)
            fixture_bit(original, bit++, 1u);
        ++bit;
      }
      assert(bit == 103u && (original[12] & UINT8_C(0x80)) == 0u);
      for (uint32_t i = 0u; i < 51u; ++i) {
        values[i] = shape % 4u == 0u ? 0u
                        : shape % 4u == 1u ? UINT8_MAX
                                          : (uint32_t)(next_key(&state) & 15u);
        original[13u + i] = (uint8_t)values[i];
      }
      for (uint32_t m = 0u; m < 52u; ++m)
        for (uint32_t target = 0u; target < 55u; ++target) {
          const uint32_t r = target < 51u ? values[target]
                                : target == 51u ? 0u
                                  : target == 52u ? UINT8_MAX
                                    : target == 53u ? 128u : 254u;
          uint32_t first = 51u;
          for (uint32_t i = 0u; i < 51u; ++i)
            if (minis[i] == m && values[i] == r) {
              first = i;
              break;
            }
          memcpy(filter->front_buckets, original, 64u);
          const bcf_err_t status = bcf52t_internal_delete_static(
              filter, ((uint64_t)m << 8u) | r);
          assert(status == (first != 51u ? BCF_OK : BCF_ERR_NOT_FOUND) &&
                 "bcf52t.full_delete.owned_match");
          if (first == 51u) {
            assert(memcmp(filter->front_buckets, original, 64u) == 0 &&
                   "bcf52t.full_delete.miss_frame");
          } else {
            uint8_t metadata[13] = {0};
            bit = 0u;
            uint32_t output = 0u;
            for (uint32_t mini = 0u; mini < 52u; ++mini) {
              for (uint32_t i = 0u; i < 51u; ++i)
                if (i != first && minis[i] == mini) {
                  fixture_bit(metadata, bit++, 1u);
                  assert(filter->front_buckets[13u + output++] == values[i] &&
                         "bcf52t.full_delete.first_copy");
                }
              ++bit;
            }
            assert(output == 50u &&
                   memcmp(filter->front_buckets, metadata, sizeof(metadata)) == 0 &&
                   "bcf52t.full_delete.metadata_lock_frame");
          }
          assert(bcf_filter_validate(filter));
          ++checks;
        }
    }
    assert(memcmp(filter->front_buckets + 64u, other_fronts,
                  sizeof(other_fronts)) == 0);
    assert(memcmp(filter->back_buckets, back_before, back_bytes) == 0);
    free(back_before);
    bcf_internal_generation_destroy(filter);
  }
  assert(bcf_runtime_dispatch_select_for_benchmark(saved));
  printf("PASS independent BCF52T full-front first-copy/lock-frame: %zu checks\n",
         checks);
}

static void test_bcf36_partial_delete_images(void) {
#if BCF_EXPECT_MUTATION_BINDINGS
  if (!bcf_runtime_dispatch_select_for_benchmark(2))
    return;
  bcf_filter_t *filter =
      bcf_internal_target_create(&bcf36_config, 3u, 0u, NULL);
  assert(filter != NULL && filter->fixed_delete_key != NULL);
  const size_t back_bytes = (size_t)filter->num_back_buckets * 64u;
  uint8_t *back_before = malloc(back_bytes);
  assert(back_before != NULL);
  memcpy(back_before, filter->back_buckets, back_bytes);
  uint8_t other_fronts[128];
  memcpy(other_fronts, filter->front_buckets + 64u, sizeof(other_fronts));
  uint64_t state = UINT64_C(0x70936a91bc);
  size_t checks = 0u;
  for (uint32_t count = 0u; count < 28u; ++count)
    for (uint32_t shape = 0u; shape < 64u; ++shape) {
      uint32_t minis[28], values[28];
      uint8_t original[64], expected[64];
      memset(original, 0, 8u);
      for (uint32_t i = 8u; i < 64u; ++i)
        original[i] = shape % 4u == 0u ? 0u
                       : shape % 4u == 1u ? UINT8_MAX
                                         : (uint8_t)next_key(&state);
      for (uint32_t i = 0u; i < count; ++i) {
        minis[i] = shape < 36u ? shape : (uint32_t)(next_key(&state) % 36u);
        for (uint32_t j = i; j != 0u && minis[j] < minis[j - 1u]; --j) {
          const uint32_t temp = minis[j];
          minis[j] = minis[j - 1u];
          minis[j - 1u] = temp;
        }
        values[i] = shape % 4u == 0u ? 0u
                      : shape % 4u == 1u ? UINT16_MAX
                        : shape % 4u == 2u ? UINT32_C(32768)
                                          : (uint32_t)(next_key(&state) & 15u);
        original[8u + 2u * i] = (uint8_t)values[i];
        original[9u + 2u * i] = (uint8_t)(values[i] >> 8u);
      }
      uint32_t bit = 0u;
      for (uint32_t m = 0u; m < 36u; ++m) {
        for (uint32_t i = 0u; i < count; ++i)
          if (minis[i] == m)
            fixture_bit(original, bit++, 1u);
        ++bit;
      }
      for (uint32_t m = 0u; m < 36u; ++m)
        for (uint32_t target = 0u; target < count + 4u; ++target) {
          const uint32_t r = target < count ? values[target]
                               : target == count ? 0u
                                 : target == count + 1u ? UINT16_MAX
                                   : target == count + 2u ? UINT32_C(32768)
                                                         : UINT32_C(65534);
          uint32_t first = count;
          for (uint32_t i = 0u; i < count; ++i)
            if (minis[i] == m && values[i] == r) {
              first = i;
              break;
            }
          memcpy(filter->front_buckets, original, 64u);
          memcpy(expected, original, 64u);
          if (first != count) {
            for (uint32_t i = 8u + 2u * first; i < 62u; ++i)
              expected[i] = original[i + 2u];
            expected[62u] = original[0];
            expected[63u] = original[1];
            memset(expected, 0, 8u);
            bit = 0u;
            for (uint32_t mini = 0u; mini < 36u; ++mini) {
              for (uint32_t i = 0u; i < count; ++i)
                if (i != first && minis[i] == mini)
                  fixture_bit(expected, bit++, 1u);
              ++bit;
            }
          }
          const bcf_err_t status = bcf36_internal_delete_static(
              filter, ((uint64_t)m << 16u) | r);
          assert(status == (first != count ? BCF_OK : BCF_ERR_NOT_FOUND) &&
                 "bcf36.partial_delete.liveness_ownership");
          assert(memcmp(filter->front_buckets, expected, 64u) == 0 &&
                 "bcf36.partial_delete.first_copy_image");
          ++checks;
        }
    }
  assert(memcmp(filter->front_buckets + 64u, other_fronts, sizeof(other_fronts)) == 0);
  assert(memcmp(filter->back_buckets, back_before, back_bytes) == 0);
  free(back_before);
  bcf_internal_generation_destroy(filter);
  printf("PASS independent BCF36 partial deletion ownership/full images: %zu checks\n",
         checks);
#endif
}

/* The wide insertion appends within an unsorted run. Derive that position
 * from an independent owner array, not production rank/select, and check the
 * actual release point and predecoded edits. Poison inactive words so the
 * full-line permutation's frame is checked as well as its logical records. */
static void test_bcf36_run_end_insert_images(void) {
#if BCF_EXPECT_MUTATION_BINDINGS && defined(__x86_64__) &&                \
    defined(__GNUC__) && !defined(BCF_NO_BMI2) && defined(DRAUGR_BCF_AVX512)
  if (!bcf_runtime_dispatch_select_for_benchmark(2))
    return;
  bcf_filter_t *filter =
      bcf_internal_target_create(&bcf36_config, 3u, 0u, NULL);
  assert(filter != NULL);
  assert(filter->fixed_insert_key == bcf36_base_insert_key_avx512);
  const size_t back_bytes = (size_t)filter->num_back_buckets * 64u;
  uint8_t *back_before = malloc(back_bytes);
  assert(back_before != NULL);
  memcpy(back_before, filter->back_buckets, back_bytes);
  uint8_t other_fronts[128];
  memcpy(other_fronts, filter->front_buckets + 64u, sizeof(other_fronts));
  uint64_t state = UINT64_C(0x76336a91bc);
  size_t checks = 0u;
  for (uint32_t count = 0u; count < 28u; ++count)
    for (uint32_t shape = 0u; shape < 64u; ++shape) {
      uint32_t minis[28];
      uint8_t original[64], expected[64];
      memset(original, 0, 8u);
      for (uint32_t i = 8u; i < 64u; ++i)
        original[i] = shape % 4u == 0u ? 0u
                       : shape % 4u == 1u ? UINT8_MAX
                                         : (uint8_t)next_key(&state);
      for (uint32_t i = 0u; i < count; ++i) {
        minis[i] = shape < 36u ? shape : (uint32_t)(next_key(&state) % 36u);
        for (uint32_t j = i; j != 0u && minis[j] < minis[j - 1u]; --j) {
          const uint32_t temporary = minis[j];
          minis[j] = minis[j - 1u];
          minis[j - 1u] = temporary;
        }
      }
      for (uint32_t i = 0u; i < count; ++i)
        fixture_bit(original, minis[i] + i, 1u);
      const uint32_t values[] = {0u, UINT16_MAX, UINT32_C(32768),
                                (uint32_t)(next_key(&state) & UINT16_MAX)};
      for (uint32_t m = 0u; m < 36u; ++m) {
        uint32_t position = 0u;
        while (position < count && minis[position] <= m)
          ++position;
        for (size_t v = 0u; v < sizeof(values) / sizeof(*values); ++v) {
          memcpy(expected, original, sizeof(expected));
          const uint32_t destination = 8u + 2u * position;
          for (uint32_t i = destination + 2u; i < 64u; ++i)
            expected[i] = original[i - 2u];
          expected[destination] = (uint8_t)values[v];
          expected[destination + 1u] = (uint8_t)(values[v] >> 8u);
          memset(expected, 0, 8u);
          for (uint32_t i = 0u; i <= count; ++i) {
            const uint32_t owner = i < position ? minis[i]
                : i == position ? m : minis[i - 1u];
            fixture_bit(expected, owner + i, 1u);
          }
          for (uint32_t entry = 0u; entry < 2u; ++entry) {
            memcpy(filter->front_buckets, original, sizeof(original));
            const uint64_t key = ((uint64_t)m << 16u) | values[v];
            const bcf_err_t status = entry == 0u
                ? bcf36_internal_insert_static(filter, key)
                : bcf36_base_insert_decoded_avx512(filter, 0u, m, values[v]);
            assert(status == BCF_OK && "bcf36.run_end.insert_success");
            assert(memcmp(filter->front_buckets, expected, sizeof(expected)) == 0 &&
                   "bcf36.run_end.insert_image");
            assert(bcf_filter_count(filter) == count + 1u &&
                   "bcf36.run_end.insert_count");
            ++checks;
          }
        }
      }
    }
  assert(memcmp(filter->front_buckets + 64u, other_fronts, sizeof(other_fronts)) == 0);
  assert(memcmp(filter->back_buckets, back_before, back_bytes) == 0);
  free(back_before);
  bcf_internal_generation_destroy(filter);
  printf("PASS independent BCF36 run-end release insertion images: %zu checks\n",
         checks);
#endif
}

static void check_base_key(bcf_filter_t *filter, const bcf_config_t *cfg,
                           size_t base, bool profile36, uint64_t key) {
  const uint64_t mask = (UINT64_C(1) << cfg->rem_bits) - 1u;
  records_t expected = {.count = 1u};
  expected.values[0] = base_canonical(cfg, base, key);
  assert((profile36 ? bcf36_internal_insert_static(filter, key)
                    : bcf53_internal_insert_static(filter, key)) == BCF_OK);
  /* Large geometries are decoder fixtures, not repeated full-table scans.
   * Check their complete empty state once after the boundary series below. */
  if (base <= 257u)
    check_multiset(filter, expected);
  const uint64_t queries[] = {
      key, expected.values[0], key ^ (UINT64_C(1) << cfg->rem_bits), key ^ mask,
      UINT64_MAX, UINT64_C(0)};
  for (size_t i = 0u; i < sizeof(queries) / sizeof(*queries); ++i) {
    const bool found = profile36
                           ? bcf36_internal_lookup_static(filter, queries[i])
                           : bcf53_internal_lookup_static(filter, queries[i]);
    assert(found == (base_canonical(cfg, base, queries[i]) ==
                     expected.values[0]));
  }
  assert((profile36 ? bcf36_internal_delete_static(filter, key)
                    : bcf53_internal_delete_static(filter, key)) == BCF_OK);
  expected.count = 0u;
  if (base <= 257u)
    check_multiset(filter, expected);
}

/* Exercise the actual production whole-key leaves near quotient boundaries,
 * including the top of the 48/56-bit domain. The oracle uses ordinary integer
 * division, not the production reciprocal or a second production decoding.
 * Reset the population through deletion so local FULL cannot hide a boundary. */
static void test_base_decode_boundaries(void) {
  /* Include full-size general and power-of-two lookup bindings: the latter
   * reduces the mini quotient with a mask instead of the combined reciprocal.
   * Single-record fixtures isolate decoding from local placement failure. */
  const size_t bases[] = {1u, 2u, 7u, 8u, 65u, 257u, 32768u, 33289u};
  for (unsigned profile = 0u; profile < 2u; ++profile) {
    const bcf_config_t *cfg = profile ? &bcf36_config : &bcf53_config;
    const uint64_t limit = UINT64_MAX >> cfg->rem_bits;
    const uint64_t mask = (UINT64_C(1) << cfg->rem_bits) - 1u;
    for (int kernel = 0; kernel <= 2; ++kernel) {
      if (!bcf_runtime_dispatch_select_for_benchmark(kernel))
        continue;
      for (size_t b = 0u; b < sizeof(bases) / sizeof(*bases); ++b) {
        bcf_err_t error;
        bcf_filter_t *filter =
            bcf_internal_target_create(cfg, bases[b], 0u, &error);
        assert(filter != NULL && error == BCF_OK);
        for (unsigned bit = 0u; bit <= 64u - cfg->rem_bits; ++bit) {
          const uint64_t pivot = bit == 64u - cfg->rem_bits
                                     ? limit : UINT64_C(1) << bit;
          const uint64_t multiple = pivot / cfg->minibuckets * cfg->minibuckets;
          for (unsigned neighbor = 0u; neighbor < 5u; ++neighbor) {
            if (neighbor < 2u && multiple < 2u - neighbor)
              continue;
            const uint64_t ordinal = neighbor < 2u
                                         ? multiple - (2u - neighbor)
                                         : multiple + (neighbor - 2u);
            if (ordinal > limit)
              continue;
            const uint64_t key = (ordinal << cfg->rem_bits) | mask;
            check_base_key(filter, cfg, bases[b], profile != 0u, key);
          }
        }
        /* Exercise both high products at combined M*F boundaries, not just
         * the constant mini quotient. Use zero and maximum payloads so the
         * queried key and its canonical representative cannot accidentally
         * share a decoder error in the insertion path. */
        const uint64_t divisor = (uint64_t)cfg->minibuckets * bases[b];
        for (unsigned bit = 0u; bit <= 64u - cfg->rem_bits; ++bit) {
          const uint64_t pivot = bit == 64u - cfg->rem_bits
                                     ? limit : UINT64_C(1) << bit;
          const uint64_t multiple = pivot / divisor * divisor;
          for (unsigned neighbor = 0u; neighbor < 5u; ++neighbor) {
            if (neighbor < 2u && multiple < 2u - neighbor)
              continue;
            const uint64_t ordinal = neighbor < 2u
                                         ? multiple - (2u - neighbor)
                                         : multiple + (neighbor - 2u);
            if (ordinal > limit)
              continue;
            check_base_key(filter, cfg, bases[b], profile != 0u,
                           ordinal << cfg->rem_bits);
            check_base_key(filter, cfg, bases[b], profile != 0u,
                           (ordinal << cfg->rem_bits) | mask);
          }
        }
        check_multiset(filter, (records_t){0});
        bcf_internal_generation_destroy(filter);
      }
    }
  }
}

typedef struct {
  uint64_t fingerprint;
  uint32_t retained_x;
  unsigned seen;
} x_boundary_record_t;

static bool collect_x_boundary(uint64_t fingerprint, uint32_t retained_x,
                                void *opaque) {
  x_boundary_record_t *expected = opaque;
  assert(expected->seen == 0u);
  assert(fingerprint == expected->fingerprint);
  assert(retained_x == expected->retained_x);
  ++expected->seen;
  return true;
}

static bool lookup_x_boundary(unsigned profile, bcf_x_table_t *table,
                               uint64_t key) {
  return profile == BCF_X_PROFILE_53 ? bcf_x_table_lookup_53(table, key)
         : profile == BCF_X_PROFILE_36 ? bcf_x_table_lookup_36(table, key)
                                      : bcf_x_table_lookup_52t(table, key);
}

typedef struct {
  bcf_x_fingerprint_t values[RECORD_LIMIT];
  size_t count;
} prefix_records_t;

static bool collect_prefix_record(uint64_t h, uint32_t tag, void *opaque) {
  prefix_records_t *records = opaque;
  assert(records->count < RECORD_LIMIT);
  records->values[records->count++] = (bcf_x_fingerprint_t){h, tag};
  return true;
}

static int compare_prefix_record(const void *a, const void *b) {
  const bcf_x_fingerprint_t *x = a, *y = b;
  if (x->canonical_fingerprint != y->canonical_fingerprint)
    return (x->canonical_fingerprint > y->canonical_fingerprint) -
           (x->canonical_fingerprint < y->canonical_fingerprint);
  return (x->retained_x > y->retained_x) - (x->retained_x < y->retained_x);
}

static bool prefix_model_matches(const prefix_records_t *records,
                                  uint64_t domain, uint64_t key) {
  for (size_t i = 0u; i < records->count; ++i) {
    const bcf_x_fingerprint_t *r = &records->values[i];
    const uint64_t mask = (UINT64_C(1) << r->retained_x) - 1u;
    if (key % domain == r->canonical_fingerprint % domain &&
        (key / domain & mask) == r->canonical_fingerprint / domain)
      return true;
  }
  return false;
}

/* Encode a legal physical assignment independently, without relying on replay
 * order or its choice balancing. Four saturated fronts share backyard zero
 * through their first C=8 choice; owner zero also has aliased choices. The
 * queried terminal run follows seventeen mixed tags, exercising a full packet
 * and a one-code tail with nonzero adjacent tags/payload and foreign owners. */
static prefix_records_t build_prefix_images(bcf_x_table_t *table,
                                             uint32_t m, uint32_t base_bits,
                                             uint32_t usable) {
  const uint32_t low = base_bits - 3u;
  const uint64_t domain = UINT64_C(8) * m << base_bits;
  const uint32_t front_count = (usable - m) / (1u + 2u + low + 3u);
  const uint32_t spare = usable - m - front_count * (1u + 2u + low + 3u);
  const bool filler = spare >= 1u + 2u + low;
  prefix_records_t expected = {0};
  for (uint32_t owner = 0u; owner < 4u; ++owner) {
    uint8_t *front = table->front + owner * 64u;
    const uint32_t count = front_count + (uint32_t)filler;
    for (uint32_t i = 0u; i < count; ++i) {
      const uint32_t tag = i < front_count ? 3u : 0u;
      fixture_bit(front, i, 1u);
      fixture_record(front, m + count + 2u * i, 2u, tag);
      expected.values[expected.count++] =
          (bcf_x_fingerprint_t){(uint64_t)(owner * m) << low, tag};
    }
    /* All front payloads are zero. Even an X0 cannot fit in the remainder. */
    assert(spare - (filler ? 1u + 2u + low : 0u) < 1u + 2u + low);
  }
  const uint32_t count = 21u;
  uint32_t payload = m + count * 3u;
  for (uint32_t i = 0u; i < count; ++i) {
    const uint32_t owner = i < 17u ? i % 4u : i - 17u;
    const uint32_t mini = i < 17u ? i + 1u : m - 1u;
    const uint32_t tag = i < 17u ? (i + 2u) % 4u : 3u - owner;
    const uint32_t extension = (UINT32_C(1) << tag) - 1u;
    const uint32_t mask = (UINT32_C(1) << low) - 1u;
    const uint32_t remainder = i < 17u ? (i * 7u + 3u) & mask : mask;
    fixture_bit(table->back, mini + i, 1u);
    fixture_record(table->back, m + count + 2u * i, 2u, tag);
    const uint32_t packed = remainder | (extension << low) |
                           ((2u * owner) << (low + tag));
    fixture_record(table->back, payload, low + tag + 4u, packed);
    payload += low + tag + 4u;
    const uint64_t h = (((uint64_t)(owner * m + mini) << low) | remainder) +
                       extension * domain;
    expected.values[expected.count++] = (bcf_x_fingerprint_t){h, tag};
  }
  assert(payload <= usable && expected.count <= RECORD_LIMIT);
  table->count = expected.count;
  return expected;
}

#define DEFINE_PREFIX_FIXTURE(prefix_, profile_, m_, bits_, usable_)           \
  static void test_prefix_##prefix_(void) {                                 \
    const bcf_options_t options = BCF_OPTIONS_INIT(8u, 3u);                  \
    const bcf_record_stream_info_t stream = {                              \
        .format_version = BCF_RECORD_STREAM_FORMAT_VERSION,                \
        .profile = (profile_), .base_front_buckets = 8u,                    \
        .base_remainder_bits = (bits_), .saved_level = 3u};                 \
    struct prefix_##_t *filter = prefix_##_restore(                        \
        &stream, NULL, 0u, &options, NULL);                                \
    assert(filter != NULL);                                                \
    prefix_records_t expected = build_prefix_images(                       \
        prefix_##_internal_table(filter), (m_), (bits_), (usable_));        \
    assert(prefix_##_validate(filter) &&                                    \
           "x.backyard_prefix.legal_fixture");                            \
    const uint64_t domain = UINT64_C(8) * (m_) << (bits_);                  \
    uint64_t state = UINT64_C(0x76717ab42);                                 \
    for (size_t i = 0u; i < expected.count + 4096u; ++i) {                  \
      const uint64_t key = i < expected.count                              \
          ? expected.values[i].canonical_fingerprint : next_key(&state);  \
      assert(prefix_##_lookup(filter, key) ==                               \
             prefix_model_matches(&expected, domain, key) &&               \
             "x.backyard_prefix.public_model");                          \
      assert(prefix_##_lookup(filter, key ^ domain) ==                      \
             prefix_model_matches(&expected, domain, key ^ domain) &&      \
             "x.backyard_prefix.extension_model");                       \
    }                                                                     \
    for (size_t i = 0u; i < expected.count; ++i)                           \
      for (uint64_t extension = 0u; extension < 8u; ++extension) {         \
        const uint64_t key = expected.values[i].canonical_fingerprint %   \
                             domain + extension * domain;                 \
        assert(prefix_##_lookup(filter, key) ==                            \
               prefix_model_matches(&expected, domain, key) &&             \
               "x.backyard_prefix.all_retained_predicates");            \
      }                                                                   \
    for (size_t i = expected.count - 4u; i < expected.count; ++i) {         \
      const bcf_lookup_trace_t trace = prefix_##_trace_lookup(              \
          filter, expected.values[i].canonical_fingerprint);               \
      assert(trace.found && trace.backyard_queries == 1u &&                 \
             "x.backyard_prefix.reaches_shared_backyard");               \
    }                                                                     \
    prefix_records_t actual = {0};                                         \
    assert(prefix_##_enumerate(filter, collect_prefix_record, &actual) ==   \
           BCF_OK);                                                       \
    assert(actual.count == expected.count);                                \
    qsort(actual.values, actual.count, sizeof(*actual.values),              \
          compare_prefix_record);                                         \
    qsort(expected.values, expected.count, sizeof(*expected.values),        \
          compare_prefix_record);                                         \
    for (size_t i = 0u; i < actual.count; ++i)                              \
      assert(compare_prefix_record(&actual.values[i],                      \
                                   &expected.values[i]) == 0 &&            \
             "x.backyard_prefix.exact_multiset");                        \
    assert(prefix_##_count(filter) == expected.count &&                     \
           prefix_##_validate(filter));                                    \
    prefix_##_destroy(filter);                                             \
  }
DEFINE_PREFIX_FIXTURE(bcf53x, BCF_PROFILE_53X, 53u, 8u, 512u)
DEFINE_PREFIX_FIXTURE(bcf36x, BCF_PROFILE_36X, 36u, 16u, 512u)
DEFINE_PREFIX_FIXTURE(bcf52tx, BCF_PROFILE_52TX, 52u, 8u, 511u)
#undef DEFINE_PREFIX_FIXTURE

static void test_x_shared_backyard_prefixes(void) {
  const int saved = bcf_runtime_dispatch_get_selected_kernel();
  for (int kernel = 0; kernel <= 2; ++kernel) {
    if (!bcf_runtime_dispatch_select_for_benchmark(kernel))
      continue;
    test_prefix_bcf53x();
    test_prefix_bcf36x();
    test_prefix_bcf52tx();
  }
  assert(bcf_runtime_dispatch_select_for_benchmark(saved));
  puts("PASS independent shared/aliased X backyard packet-prefix fixtures");
}

/* Manually pack legal threshold fronts with owned and foreign records sharing
 * a backyard. A strictly earlier mini may fit without changing the boundary;
 * the terminal control instead crosses that boundary and must normalize.
 * Neither the fixture nor its tagged multiset is constructed by replay. */
static prefix_records_t build_front_fit_images(bcf_x_table_t *table,
                                               uint32_t m, uint32_t bits,
                                               uint32_t usable,
                                               uint32_t owner) {
  const uint32_t low = bits - table->level;
  const uint32_t tag_bits = table->level == 1u ? 1u : 2u;
  const uint32_t count = (usable - m) / (1u + tag_bits + bits);
  const uint64_t domain = UINT64_C(8) * m << bits;
  assert(table->front_capacity == count);
  prefix_records_t expected = {0};
  for (uint32_t f = owner; f <= owner + 1u; ++f) {
    uint8_t *front = table->front + (size_t)f * 64u;
    uint32_t payload = m + count * (1u + tag_bits);
    for (uint32_t i = 0u; i < count; ++i) {
      const uint32_t mini = i + 1u == count ? m - 2u : 0u;
      const uint32_t rem = i + 1u == count ? 3u : i % 3u;
      fixture_bit(front, mini + i, 1u);
      fixture_record(front, payload, low, rem);
      payload += low;
      expected.values[expected.count++] = (bcf_x_fingerprint_t){
          ((uint64_t)f * m + mini) << low | rem, 0u};
    }
    assert(payload + 1u + tag_bits + bits <= usable);
  }
  uint8_t *back = table->back + (size_t)(owner / 8u) * 64u;
  uint32_t payload = m + 8u * (1u + tag_bits);
  for (uint32_t i = 0u; i < 8u; ++i) {
    const uint32_t f = owner + (i >= 4u);
    const uint32_t tag = i % (table->level + 1u);
    const uint32_t ext = (i >> 1u) & ((1u << tag) - 1u);
    const uint32_t rem = 4u + (i / 2u) % 4u;
    const uint32_t crumb = 2u * (f % 8u);
    fixture_bit(back, m - 2u + i, 1u);
    fixture_record(back, m + 8u + tag_bits * i, tag_bits, tag);
    fixture_record(back, payload, low + tag + 4u,
                   rem | ext << low | crumb << (low + tag));
    payload += low + tag + 4u;
    expected.values[expected.count++] = (bcf_x_fingerprint_t){
        (((uint64_t)f * m + m - 2u) << low | rem) + ext * domain, tag};
  }
  assert(payload <= usable && expected.count < RECORD_LIMIT);
  table->count = expected.count;
  return expected;
}

#define DEFINE_FRONT_FIT_FIXTURE(prefix_, profile_, m_, bits_, usable_)      \
  static void test_front_fit_##prefix_(void) {                              \
    for (uint32_t level = 1u; level <= 3u; ++level)                         \
      for (uint32_t owner = 0u; owner <= 8u; owner += 8u)                  \
        for (unsigned terminal = 0u; terminal < 2u; ++terminal) {          \
          const bcf_options_t options = BCF_OPTIONS_INIT(8u, level);      \
          const bcf_record_stream_info_t stream = {                      \
              .format_version = BCF_RECORD_STREAM_FORMAT_VERSION,        \
              .profile = (profile_), .base_front_buckets = 8u,           \
              .base_remainder_bits = (bits_), .saved_level = level};      \
          struct prefix_##_t *filter = prefix_##_restore(                 \
              &stream, NULL, 0u, &options, NULL);                         \
          assert(filter != NULL);                                        \
          bcf_x_table_t *table = prefix_##_internal_table(filter);         \
          prefix_records_t expected = build_front_fit_images(             \
              table, (m_), (bits_), (usable_), owner);                    \
          assert(prefix_##_validate(filter) &&                            \
                 "x.front_fit.legal_partition");                       \
          uint8_t foreign[64], back[16u * 64u];                          \
          const size_t back_bytes = (size_t)table->back_count * 64u;      \
          assert(back_bytes <= sizeof(back));                             \
          memcpy(foreign, table->front + (size_t)(owner + 1u) * 64u, 64u); \
          memcpy(back, table->back, back_bytes);                           \
          const uint32_t mini = terminal ? (m_) - 2u : 1u;                \
          const uint32_t rem = terminal ? 5u : 2u;                        \
          const uint64_t domain = UINT64_C(8) * (m_) << (bits_);           \
          const uint64_t key =                                           \
              (((uint64_t)owner * (m_) + mini) << ((bits_) - level) | rem) \
              + ((UINT64_C(1) << level) - 1u) * domain;                   \
          bcf_x_insert_info_t info;                                       \
          assert(prefix_##_insert(filter, key, &info) == BCF_OK);          \
          assert(info.retained_x == level && !info.fell_back);             \
          expected.values[expected.count++] =                             \
              (bcf_x_fingerprint_t){key, level};                          \
          assert(prefix_##_validate(filter) &&                            \
                 "x.front_fit.partition");                             \
          assert(memcmp(foreign,                                          \
              table->front + (size_t)(owner + 1u) * 64u, 64u) == 0 &&     \
                 "x.front_fit.foreign_front_frame");                   \
          assert((memcmp(back, table->back, back_bytes) != 0) ==           \
                 (terminal != 0u) && "x.front_fit.strict_witness");     \
          prefix_records_t actual = {0};                                  \
          assert(prefix_##_enumerate(filter, collect_prefix_record,        \
                                       &actual) == BCF_OK);                \
          assert(actual.count == expected.count &&                        \
                 prefix_##_count(filter) == expected.count);              \
          qsort(actual.values, actual.count, sizeof(*actual.values),        \
                compare_prefix_record);                                  \
          qsort(expected.values, expected.count, sizeof(*expected.values), \
                compare_prefix_record);                                  \
          for (size_t i = 0u; i < actual.count; ++i)                       \
            assert(compare_prefix_record(&actual.values[i],               \
                       &expected.values[i]) == 0 &&                       \
                   "x.front_fit.exact_tagged_multiset");               \
          for (size_t i = 0u; i < expected.count + 1024u; ++i) {           \
            const uint64_t query = i < expected.count                      \
                ? expected.values[i].canonical_fingerprint                \
                : (uint64_t)i * UINT64_C(0x9e3779b97f4a7c15);             \
            assert(prefix_##_lookup(filter, query) ==                      \
                   prefix_model_matches(&expected, domain, query));       \
          }                                                               \
          prefix_##_destroy(filter);                                      \
        }                                                                 \
  }
DEFINE_FRONT_FIT_FIXTURE(bcf53x, BCF_PROFILE_53X, 53u, 8u, 512u)
DEFINE_FRONT_FIT_FIXTURE(bcf36x, BCF_PROFILE_36X, 36u, 16u, 512u)
DEFINE_FRONT_FIT_FIXTURE(bcf52tx, BCF_PROFILE_52TX, 52u, 8u, 511u)
#undef DEFINE_FRONT_FIT_FIXTURE

static void test_x_front_fit_partitions(void) {
  const int saved = bcf_runtime_dispatch_get_selected_kernel();
  for (int kernel = 0; kernel <= 2; ++kernel) {
    if (!bcf_runtime_dispatch_select_for_benchmark(kernel))
      continue;
    test_front_fit_bcf53x();
    test_front_fit_bcf36x();
    test_front_fit_bcf52tx();
  }
  assert(bcf_runtime_dispatch_select_for_benchmark(saved));
  puts("PASS independent X front-fit/terminal/shared/aliased partition fixtures");
}

/* General expanded lookup has a different bound leaf from the power-of-two
 * path. Insertion retains its original decoder: querying both the supplied
 * hash and its independently computed canonical representative prevents the
 * two operations from hiding the same decomposition mistake. */
static void test_bcf36_general_expanded_boundaries(void) {
  size_t checks = 0u;
  for (int kernel = 0; kernel <= 2; ++kernel) {
    if (!bcf_runtime_dispatch_select_for_benchmark(kernel))
      continue;
    for (uint32_t level = 1u; level < 16u; ++level) {
      bcf_filter_t *filter = bcf_internal_target_create(&bcf36_config, 3u, level, NULL);
      assert(filter != NULL);
      const uint64_t domain = UINT64_C(3) * 36u * 65536u;
      for (unsigned bit = 0u; bit <= 64u; ++bit) {
        const uint64_t pivot = bit == 64u ? UINT64_MAX : UINT64_C(1) << bit;
        const uint64_t centers[] = {pivot / domain * domain, pivot / 36u * 36u};
        for (size_t c = 0u; c < 2u; ++c)
          for (int delta = -1; delta <= 1; ++delta) {
            if ((delta < 0 && centers[c] == 0u) ||
                (delta > 0 && centers[c] == UINT64_MAX))
              continue;
            const uint64_t key = delta < 0 ? centers[c] - 1u
                                          : centers[c] + (unsigned)delta;
            const uint64_t canonical = key % domain;
            assert(bcf36_internal_insert_static(filter, key) == BCF_OK);
            assert(bcf36_internal_lookup_static(filter, key));
            assert(bcf36_internal_lookup_static(filter, canonical));
            assert(!bcf36_internal_lookup_static(filter, canonical ^ UINT64_C(1)));
            assert(bcf36_internal_delete_static(filter, key) == BCF_OK);
            ++checks;
          }
      }
      assert(bcf_filter_validate(filter) && bcf_filter_count(filter) == 0u);
      bcf_internal_generation_destroy(filter);
    }
  }
  printf("PASS independent general expanded coordinate boundaries: %zu checks\n", checks);
}

/* The general L3 batch consumes the same full-hash coordinates as point
 * queries, including bit 63, and must preserve the caller's floating-point
 * state. Restore supplies a real managed L3 generation; the oracle uses the
 * canonical multiset, not point lookup or a production decoder. */
static void test_bcf36_l3_batch_environment(void) {
  fenv_t saved;
  assert(fegetenv(&saved) == 0);
  const int modes[] = {FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO};
  const size_t bases[] = {1u, 3u, 5u, 65u, 8193u};
  size_t checks = 0u;
  for (int kernel = 0; kernel <= 2; ++kernel) {
    if (!bcf_runtime_dispatch_select_for_benchmark(kernel))
      continue;
    for (size_t b = 0u; b < sizeof(bases) / sizeof(*bases); ++b) {
      const size_t base = bases[b];
      bcf_filter_t *filter =
          bcf_internal_target_create(&bcf36_config, base, 3u, NULL);
      assert(filter != NULL);
      const uint64_t domain = (uint64_t)base * 36u * 65536u;
      uint64_t state = UINT64_C(0x624bcf36), keys[192], canonical[192];
      for (size_t i = 0u; i < 192u; ++i) {
        keys[i] = i % 17u == 16u ? keys[i - 1u] : next_key(&state);
        canonical[i] = keys[i] % domain;
        assert(bcf36_internal_insert_static(filter, keys[i]) == BCF_OK);
      }
      const bcf_options_t options = BCF_OPTIONS_INIT(base, 3u);
      const bcf_record_stream_info_t stream = {
          BCF_RECORD_STREAM_FORMAT_VERSION, BCF_PROFILE_36, base, 16u, 3u, 192u};
      bcf_err_t error;
      struct bcf36_t *managed =
          bcf36_restore(&stream, canonical, 192u, &options, &error);
      assert(managed != NULL && error == BCF_OK);
      assert(bcf36_internal_core(managed)->expansion_level == 3u);
      const uint64_t anchors[] = {
          0u, (UINT64_C(36) << 13u) - 1u, UINT64_C(36) << 13u,
          domain - 1u, domain, domain + 1u, (UINT64_C(1) << 61u) - 1u,
          UINT64_MAX};
      for (size_t mode = 0u; mode < 4u; ++mode)
        for (size_t count = 1u; count <= 64u; ++count) {
          uint64_t queries[64], before[64], expected = 0u;
          for (size_t i = 0u; i < count; ++i) {
            queries[i] = i % 3u == 0u ? keys[(i + mode) % 192u]
                         : i % 3u == 1u ? anchors[(i + mode) % 8u]
                                        : next_key(&state);
            bool found = false;
            for (size_t j = 0u; j < 192u; ++j)
              found |= canonical[j] == queries[i] % domain;
            expected |= (uint64_t)found << i;
          }
          memcpy(before, queries, count * sizeof(*queries));
          assert(fesetround(modes[mode]) == 0);
          assert(feclearexcept(FE_ALL_EXCEPT) == 0);
          assert(feraiseexcept(FE_INVALID | FE_DIVBYZERO | FE_INEXACT) == 0);
          const int flags = fetestexcept(FE_ALL_EXCEPT);
          assert(bcf36_internal_batch_query_static(filter, queries, count) == expected);
          assert(bcf36_batch_query(managed, queries, count) == expected);
          assert(fegetround() == modes[mode] && fetestexcept(FE_ALL_EXCEPT) == flags);
          assert(memcmp(before, queries, count * sizeof(*queries)) == 0);
          ++checks;
        }
      uint64_t invalid[65] = {0};
      assert(bcf36_internal_batch_query_static(filter, invalid, 0u) == 0u);
      assert(bcf36_internal_batch_query_static(filter, invalid, 65u) == 0u);
      assert(bcf36_internal_batch_query_static(filter, NULL, 32u) == 0u);
      assert(bcf36_batch_query(managed, invalid, 0u) == 0u);
      assert(bcf36_batch_query(managed, invalid, 65u) == 0u);
      assert(bcf36_batch_query(managed, NULL, 32u) == 0u);
      assert(bcf36_count(managed) == 192u && bcf36_validate(managed));
      assert(bcf_filter_count(filter) == 192u && bcf_filter_validate(filter));
      bcf36_destroy(managed);
      bcf_internal_generation_destroy(filter);
    }
  }
  assert(fesetenv(&saved) == 0);
  printf("PASS exact general-L3 static/restore batch bitmaps and fenv: %zu checks\n", checks);
}

/* Batch decoding must be exact and transparent to the caller's floating-point
 * environment, including directed rounding and pre-existing exception flags.
 * This runs real release static/public wrappers; no testing-only classifier
 * or production decoder supplies the expected bitmap. */
/* Both public and static batches must preserve the complete input and bucket
 * images. The integer multiset oracle includes duplicates, finite-universe
 * edges and a saturated aliased owner; it does not call point lookup. */
static void test_bcf53_batch_environment(void) {
  const size_t bases[] = {1u, 3u, 8u, 65u};
  const int modes[] = {FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO};
  fenv_t saved;
  assert(fegetenv(&saved) == 0);
  size_t checks = 0u;
  for (int kernel = 0; kernel <= 2; ++kernel) {
    if (!bcf_runtime_dispatch_select_for_benchmark(kernel))
      continue;
    for (size_t b = 0u; b < sizeof(bases) / sizeof(*bases); ++b) {
      const size_t base = bases[b];
      bcf_filter_t *filter = bcf_internal_target_create(&bcf53_config, base, 0u, NULL);
      const bcf_options_t options = {sizeof(options), base, 0u, 0u, 0u};
      struct bcf53_t *managed = bcf53_create(&options, NULL);
      assert(filter != NULL && managed != NULL);
      records_t records = {0};
      uint64_t state = UINT64_C(0x633bcf53);
      for (size_t i = 0u; i < 128u; ++i) {
        const uint64_t key = i < 75u ? (UINT64_C(52) << 8u) | (i % 7u)
            : i == 75u ? UINT64_MAX : i == 76u ? UINT64_C(1) << 63u
            : next_key(&state);
        const bcf_err_t error = bcf53_internal_insert_static(filter, key);
        assert(error == BCF_OK || error == BCF_ERR_FULL);
        assert(bcf53_insert(managed, key) == error);
        if (error == BCF_OK)
          records.values[records.count++] = base_canonical(&bcf53_config, base, key);
      }
      check_multiset(filter, records);
      const bcf_filter_t *managed_core = bcf53_internal_core_const(managed);
      check_multiset(managed_core, records);
      const size_t front_bytes = (size_t)filter->num_front_buckets * 64u;
      const size_t back_bytes = (size_t)filter->num_back_buckets * 64u;
      const size_t image_bytes = front_bytes + back_bytes;
      uint8_t *before = malloc(2u * image_bytes);
      assert(before != NULL);
      memcpy(before, filter->front_buckets, front_bytes);
      memcpy(before + front_bytes, filter->back_buckets, back_bytes);
      memcpy(before + image_bytes, managed_core->front_buckets, front_bytes);
      memcpy(before + image_bytes + front_bytes, managed_core->back_buckets, back_bytes);
      for (size_t mode = 0u; mode < 4u; ++mode) {
        for (size_t count = 1u; count <= 64u; ++count) {
          uint64_t keys[64], original[64], expected = 0u;
          for (size_t i = 0u; i < count; ++i) {
            keys[i] = (i + mode) % 3u == 0u
                ? records.values[(i + mode) % records.count]
                : i == 63u ? UINT64_MAX : next_key(&state);
            const uint64_t h = base_canonical(&bcf53_config, base, keys[i]);
            bool found = false;
            for (size_t j = 0u; j < records.count; ++j)
              found |= records.values[j] == h;
            expected |= (uint64_t)found << i;
          }
          memcpy(original, keys, count * sizeof(*keys));
          assert(fesetround(modes[mode]) == 0);
          assert(feclearexcept(FE_ALL_EXCEPT) == 0);
          assert(feraiseexcept(FE_INEXACT | FE_DIVBYZERO) == 0);
          const int flags = fetestexcept(FE_ALL_EXCEPT);
          assert(bcf53_internal_batch_query_static(filter, keys, count) == expected);
          assert(bcf53_batch_query(managed, keys, count) == expected);
          assert(fegetround() == modes[mode] && fetestexcept(FE_ALL_EXCEPT) == flags);
          assert(memcmp(original, keys, count * sizeof(*keys)) == 0);
          ++checks;
        }
      }
      const uint64_t invalid[65] = {0};
      assert(bcf53_internal_batch_query_static(NULL, invalid, 64u) == 0u);
      assert(bcf53_internal_batch_query_static(filter, NULL, 64u) == 0u);
      assert(bcf53_internal_batch_query_static(filter, invalid, 0u) == 0u);
      assert(bcf53_internal_batch_query_static(filter, invalid, 65u) == 0u);
      assert(bcf53_batch_query(NULL, invalid, 64u) == 0u);
      assert(bcf53_batch_query(managed, NULL, 64u) == 0u);
      assert(bcf53_batch_query(managed, invalid, 0u) == 0u);
      assert(bcf53_batch_query(managed, invalid, 65u) == 0u);
      assert(memcmp(before, filter->front_buckets, front_bytes) == 0);
      assert(memcmp(before + front_bytes, filter->back_buckets, back_bytes) == 0);
      assert(memcmp(before + image_bytes, managed_core->front_buckets, front_bytes) == 0);
      assert(memcmp(before + image_bytes + front_bytes, managed_core->back_buckets, back_bytes) == 0);
      free(before);
      bcf53_destroy(managed);
      bcf_internal_generation_destroy(filter);
    }
  }
  assert(fesetenv(&saved) == 0);
  printf("PASS independent BCF53 batch bitmaps/input/images/fenv: %zu checks\n", checks);
}

static void test_bcf36_batch_environment(void) {
  fenv_t saved;
  assert(fegetenv(&saved) == 0);
  const int modes[] = {FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO};
  const size_t bases[] = {1u, 2u, 3u, 5u, 65u, 257u, 8193u, 33289u};
  size_t checks = 0u;
  for (int kernel = 0; kernel <= 2; ++kernel) {
    if (!bcf_runtime_dispatch_select_for_benchmark(kernel))
      continue;
    for (size_t b = 0u; b < sizeof(bases) / sizeof(*bases); ++b) {
      const size_t base = bases[b];
      bcf_filter_t *filter =
          bcf_internal_target_create(&bcf36_config, base, 0u, NULL);
      const bcf_options_t options = {sizeof(options), base, 0u, 0u, 0u};
      struct bcf36_t *managed = bcf36_create(&options, NULL);
      assert(filter != NULL && managed != NULL);
      uint64_t state = UINT64_C(0x582bcf36), keys[24], canonical[24];
      const uint64_t q_mask = UINT64_MAX >> 16u, d = (uint64_t)base * 36u;
      const uint64_t anchors[] = {
          0u, 35u, 36u, d - 1u, d, d + 1u, q_mask - q_mask % d, q_mask};
      /* Compare actual release batches with integer-domain membership, not
       * point queries or the vector producer. Divisor and finite-universe
       * boundaries exercise grouped decode and every scalar residue length.
       * Twenty-four records also fit the smallest one-front fixture. */
      for (size_t i = 0u; i < 24u; ++i) {
        const uint64_t q = (anchors[i % 8u] + i / 8u - 1u) & q_mask;
        keys[i] = (q << 16u) | (next_key(&state) & 65535u);
        canonical[i] = base_canonical(&bcf36_config, base, keys[i]);
        assert(bcf36_internal_insert_static(filter, keys[i]) == BCF_OK);
        assert(bcf36_insert(managed, keys[i]) == BCF_OK);
      }
      for (size_t mode = 0u; mode < 4u; ++mode)
        for (size_t count = 1u; count <= 64u; ++count) {
          uint64_t queries[64], expected = 0u;
          for (size_t i = 0u; i < count; ++i) {
            const uint64_t q = (anchors[(i / 2u) % 8u] + mode - 1u) & q_mask;
            queries[i] = i & 1u ? (q << 16u) | (next_key(&state) & 65535u)
                                : keys[(i + mode) % 24u];
            const uint64_t h = base_canonical(&bcf36_config, base, queries[i]);
            bool found = false;
            for (size_t j = 0u; j < 24u; ++j)
              found |= canonical[j] == h;
            expected |= (uint64_t)found << i;
          }
          assert(fesetround(modes[mode]) == 0);
          assert(feclearexcept(FE_ALL_EXCEPT) == 0);
          assert(bcf36_internal_batch_query_static(filter, queries, count) ==
                 expected);
          assert(bcf36_batch_query(managed, queries, count) == expected);
          assert(fegetround() == modes[mode] &&
                 fetestexcept(FE_ALL_EXCEPT) == 0);
          assert(feraiseexcept(FE_INEXACT) == 0);
          const int flags = fetestexcept(FE_ALL_EXCEPT);
          assert(bcf36_internal_batch_query_static(filter, queries, count) ==
                 expected);
          assert(bcf36_batch_query(managed, queries, count) == expected);
          assert(fegetround() == modes[mode] &&
                 fetestexcept(FE_ALL_EXCEPT) == flags);
          ++checks;
        }
      bcf36_destroy(managed);
      bcf_internal_generation_destroy(filter);
    }
  }
  assert(fesetenv(&saved) == 0);
  printf("PASS exact release batch bitmaps and floating-point environment: %zu "
         "checks\n",
         checks);
}

/* Test real point decoders, not the mathematical codec or a test seam. The
 * oracle independently computes h = H mod D and E = floor(H/D), preserving
 * every retained tag. High-domain hashes must agree with their canonical
 * record even when H itself is outside that record's numeric encoding range. */
static void test_x_point_decode_boundaries(void) {
  const uint32_t bases[] = {1u, 7u, 8u, 65u, 257u};
  for (int kernel = 0; kernel <= 2; ++kernel) {
    if (!bcf_runtime_dispatch_select_for_benchmark(kernel))
      continue;
    for (unsigned profile = 0u; profile < 3u; ++profile)
      for (size_t b = 0u; b < sizeof(bases) / sizeof(*bases); ++b)
        for (uint32_t level = 1u; level <= 3u; ++level) {
          const unsigned mini = profile == BCF_X_PROFILE_36 ? 36u
                                : profile == BCF_X_PROFILE_53 ? 53u : 52u;
          const unsigned base_bits = profile == BCF_X_PROFILE_36 ? 16u : 8u;
          const unsigned low_bits = base_bits - level;
          const uint64_t limit = UINT64_MAX >> low_bits;
          const uint64_t domain = (uint64_t)bases[b] * mini << base_bits;
          bcf_x_table_t *table = bcf_x_table_create(
              (bcf_x_profile_t)profile, bases[b], level);
          assert(table != NULL);
          for (unsigned bit = 0u; bit <= 64u - low_bits; ++bit) {
            const uint64_t pivot = bit == 64u - low_bits
                                       ? limit : UINT64_C(1) << bit;
            const uint64_t center = pivot / mini * mini;
            for (int delta = -1; delta <= 1; ++delta) {
              if ((delta < 0 && center == 0u) ||
                  (delta > 0 && center == limit))
                continue;
              const uint64_t q = delta < 0 ? center - 1u
                                          : center + (unsigned)delta;
              const uint64_t key = (q << low_bits) |
                                   ((UINT64_C(1) << low_bits) - 1u);
              for (uint32_t retained = 0u; retained <= level; ++retained) {
                const uint64_t extension =
                    (key / domain) & ((UINT64_C(1) << retained) - 1u);
                const uint64_t canonical = key % domain + extension * domain;
                x_boundary_record_t expected = {canonical, retained, 0u};
                assert(bcf_x_table_insert(table, canonical, retained) == BCF_OK);
                assert(lookup_x_boundary(profile, table, key));
                assert(lookup_x_boundary(profile, table, canonical));
                assert(!lookup_x_boundary(profile, table, key ^ UINT64_C(1)));
                const uint64_t other_extension =
                    canonical <= UINT64_MAX - domain ? canonical + domain
                                                     : canonical - domain;
                assert(lookup_x_boundary(profile, table, other_extension) ==
                       (retained == 0u));
                assert(bcf_x_table_enumerate(table, collect_x_boundary,
                                             &expected) == BCF_OK);
                assert(expected.seen == 1u);
                assert(bcf_x_table_delete(table, canonical) == BCF_OK);
                assert(!lookup_x_boundary(profile, table, key));
              }
            }
          }
          assert(bcf_x_table_validate(table));
          assert(bcf_x_table_count(table) == 0u);
          bcf_x_table_destroy(table);
        }
  }
}

static void test_generations(void) {
  uint64_t state = UINT64_C(0x468);
  size_t checks = 0u;
  for (unsigned profile = 0u; profile < 2u; ++profile) {
    const bcf_config_t *cfg = profile ? &bcf36_config : &bcf53_config;
    for (int kernel = 0; kernel <= 2; ++kernel) {
      if (!bcf_runtime_dispatch_select_for_benchmark(kernel))
        continue; /* Unsupported vector backends are not executed. */
      for (size_t base = 8u; base <= 9u; ++base) {
        for (unsigned level = 0u; level <= 3u; ++level) {
          bcf_err_t error;
          bcf_filter_t *filter =
              bcf_internal_target_create(cfg, base, level, &error);
          assert(filter != NULL && error == BCF_OK);
          check_bindings(filter);
          uint64_t keys[RECORD_LIMIT];
          records_t records = {0};
          for (size_t i = 0u; i < RECORD_LIMIT; ++i) {
            keys[i] = i % 19u == 18u ? keys[i - 1u] : next_key(&state);
            const uint64_t ordinal = keys[i] >> cfg->rem_bits;
            const uint64_t canonical =
                (((ordinal / cfg->minibuckets) % base * cfg->minibuckets +
                  ordinal % cfg->minibuckets) << cfg->rem_bits) |
                (keys[i] & ((UINT64_C(1) << cfg->rem_bits) - 1u));
            records.values[records.count++] = canonical;
            assert((profile ? bcf36_internal_insert_static(filter, keys[i])
                            : bcf53_internal_insert_static(filter, keys[i])) ==
                   BCF_OK);
            check_multiset(filter, records);
            ++checks;
          }
          bcf_filter_t *expanded = bcf_filter_expand(filter, &error);
          assert(expanded != NULL && error == BCF_OK);
          check_bindings(expanded);
          check_multiset(expanded, records);
          const bcf_fixed_mutation_key_fn insert = expanded->fixed_insert_key;
          const bcf_fixed_mutation_key_fn delete = expanded->fixed_delete_key;
#if BCF_EXPECT_MUTATION_BINDINGS
          if (level == 0u) {
            assert(insert != filter->fixed_insert_key);
            assert(delete != filter->fixed_delete_key);
          }
#endif
          bcf_internal_generation_adopt(filter, expanded);
          assert(filter->fixed_insert_key == insert);
          assert(filter->fixed_delete_key == delete);
          check_bindings(filter);
          check_multiset(filter, records);
          for (size_t remaining = RECORD_LIMIT; remaining != 0u; --remaining) {
            assert((profile ? bcf36_internal_delete_static(
                                  filter, keys[remaining - 1u])
                            : bcf53_internal_delete_static(
                                  filter, keys[remaining - 1u])) == BCF_OK);
            --records.count;
            check_multiset(filter, records);
            ++checks;
          }
          assert(bcf_internal_configured_reset(filter) == BCF_OK);
          check_bindings(filter);
          assert((profile ? bcf36_internal_insert_static(filter, keys[0])
                          : bcf53_internal_insert_static(filter, keys[0])) ==
                 BCF_OK);
          bcf_internal_generation_destroy(filter);
        }
      }
      /* Nonstandard geometry must still receive ordinary fallback bindings.
       * This checks binding totality, not a new custom-profile API promise. */
      bcf_config_t custom = *cfg;
      custom.bucket_bytes *= 2u;
      bcf_err_t error;
      bcf_filter_t *filter =
          bcf_internal_target_create(&custom, 8u, 0u, &error);
      assert(filter != NULL && error == BCF_OK);
      check_bindings(filter);
      bcf_internal_generation_destroy(filter);
    }
  }
  assert(checks != 0u);
  printf("generation binding multiset checks: %zu\n", checks);
}

/* Exact plan/cap boundaries include the enlarged core and, for T, gate
 * alignment and admission slots. No hidden binding allocation is permitted. */
#define TEST_CAP(prefix_)                                                    \
  static void test_cap_##prefix_(void) {                                    \
    bcf_options_t options = {sizeof(options), 1u, 2u, 0u, 0u};              \
    bcf_plan_t plan;                                                        \
    assert(prefix_##_plan(&options, &plan) == BCF_OK);                       \
    options.max_owned_bytes = plan.initial_total_bytes;                     \
    bcf_err_t error;                                                        \
    struct prefix_##_t *filter = prefix_##_create(&options, &error);         \
    assert(filter != NULL && error == BCF_OK);                              \
    bcf_info_t info;                                                        \
    assert(prefix_##_get_info(filter, &info) == BCF_OK);                     \
    assert(info.allocated_bytes == options.max_owned_bytes);                \
    assert(info.peak_allocated_bytes == options.max_owned_bytes);           \
    bcf_filter_t *core = prefix_##_internal_core(filter);                   \
    const bcf_fixed_mutation_key_fn insert = core->fixed_insert_key;        \
    const bcf_fixed_mutation_key_fn delete = core->fixed_delete_key;        \
    size_t count = 0u;                                                      \
    while (count < RECORD_LIMIT) {                                          \
      error = prefix_##_insert(filter, UINT64_C(0));                        \
      if (error != BCF_OK)                                                  \
        break;                                                             \
      ++count;                                                             \
    }                                                                       \
    assert(count != 0u && count < RECORD_LIMIT && error == BCF_ERR_FULL);    \
    assert(prefix_##_count(filter) == count && prefix_##_validate(filter));  \
    assert(prefix_##_insert(filter, UINT64_C(0)) == BCF_ERR_FULL);           \
    assert(prefix_##_count(filter) == count);                               \
    assert(core->fixed_insert_key == insert);                              \
    assert(core->fixed_delete_key == delete);                              \
    assert(prefix_##_get_info(filter, &info) == BCF_OK);                     \
    assert(info.allocated_bytes <= options.max_owned_bytes);                \
    assert(info.peak_allocated_bytes <= options.max_owned_bytes);            \
    prefix_##_destroy(filter);                                              \
    --options.max_owned_bytes;                                              \
    assert(prefix_##_create(&options, &error) == NULL);                      \
    assert(error == BCF_ERR_FULL);                                          \
  }
TEST_CAP(bcf53)
TEST_CAP(bcf36)
TEST_CAP(bcf52t)
#undef TEST_CAP

/* Exercise the same bindings after successful public reconstruction, not only
 * adoption by a private fixture. Every logical copy is compared independently. */
#define TEST_PUBLIC_TRANSFORMS(prefix_, m_, bits_)                           \
  static void test_transforms_##prefix_(void) {                             \
    const bcf_options_t options = {sizeof(options), 1u, 4u, 0u, 0u};         \
    bcf_err_t error;                                                        \
    struct prefix_##_t *filter = prefix_##_create(&options, &error);         \
    assert(filter != NULL && error == BCF_OK);                              \
    bcf_filter_t *core = prefix_##_internal_core(filter);                   \
    const uint32_t m = (m_), bits = (bits_);                                \
    assert(core->cfg.minibuckets == m && core->base_rem_bits == bits);       \
    uint64_t state = UINT64_C(0x468471);                                    \
    uint64_t keys[128];                                                     \
    records_t records = {0};                                                \
    for (size_t i = 0u; i < 128u; ++i) {                                    \
      keys[i] = i % 19u == 18u ? keys[i - 1u] : next_key(&state);            \
      records.values[records.count++] =                                    \
          (((keys[i] >> bits) % m) << bits) |                              \
          (keys[i] & ((UINT64_C(1) << bits) - 1u));                         \
      assert(prefix_##_insert(filter, keys[i]) == BCF_OK);                  \
      check_multiset(core, records);                                        \
      check_bindings(core);                                                \
    }                                                                       \
    bcf_info_t info;                                                        \
    assert(prefix_##_get_info(filter, &info) == BCF_OK && info.level > 0u);  \
    assert(info.allocated_bytes <= info.peak_allocated_bytes);              \
    bcf_record_stream_info_t stream = {                                    \
        BCF_RECORD_STREAM_FORMAT_VERSION, info.profile,                    \
        info.base_front_buckets, info.base_remainder_bits, info.level,     \
        records.count};                                                    \
    struct prefix_##_t *restored = prefix_##_restore(                       \
        &stream, records.values, records.count, &options, &error);         \
    assert(restored != NULL && error == BCF_OK);                            \
    check_bindings(prefix_##_internal_core(restored));                      \
    check_multiset(prefix_##_internal_core(restored), records);             \
    struct prefix_##_t *merged =                                           \
        prefix_##_merge(filter, restored, &options, &error);                \
    assert(merged != NULL && error == BCF_OK);                              \
    records_t union_records = records;                                      \
    for (size_t i = 0u; i < records.count; ++i)                             \
      union_records.values[union_records.count++] = records.values[i];     \
    check_bindings(prefix_##_internal_core(merged));                        \
    check_multiset(prefix_##_internal_core(merged), union_records);         \
    prefix_##_destroy(merged);                                              \
    prefix_##_destroy(restored);                                            \
    for (size_t remaining = 128u; remaining != 0u; --remaining) {            \
      assert(prefix_##_delete(filter, keys[remaining - 1u]) == BCF_OK);     \
      --records.count;                                                      \
      check_multiset(core, records);                                        \
    }                                                                       \
    prefix_##_destroy(filter);                                              \
  }
TEST_PUBLIC_TRANSFORMS(bcf53, 53u, 8u)
TEST_PUBLIC_TRANSFORMS(bcf36, 36u, 16u)
#undef TEST_PUBLIC_TRANSFORMS

/* Full batches must intersect physical packed matches with the live run and
 * the choice-specific CRUMB. Construct the bytes independently: the selected
 * AVX512 batch continuation is not the same path as point lookup. */
static void test_bcf36_batch_backyard_images(void) {
  size_t checks = 0u;
  for (int kernel = 0; kernel <= 2; ++kernel) {
    if (!bcf_runtime_dispatch_select_for_benchmark(kernel))
      continue;
    for (uint32_t owner = 0u; owner < 2u; ++owner) {
      bcf_filter_t *filter = bcf_internal_target_create(
          &bcf36_config, 64u, 0u, NULL);
      assert(filter != NULL);
      const bcf_options_t options = {sizeof(options), 64u, 0u, 0u, 0u};
      bcf_err_t error;
      struct bcf36_t *managed = bcf36_create(&options, &error);
      assert(managed != NULL && error == BCF_OK);
      bcf_filter_t *managed_core = bcf36_internal_core(managed);
      uint8_t *front = filter->front_buckets + owner * 64u;
      for (uint32_t i = 0u; i < 28u; ++i) {
        fixture_bit(front, 34u + i, 1u);
        fixture_record(front, 64u + 16u * i, 16u, i);
      }
      const uint32_t buckets[2] = {owner / 8u, (owner % 8u) * 2u};
      const uint32_t crumbs[2] = {(owner % 8u) * 2u, 1u};
      const size_t back_bytes = (size_t)filter->num_back_buckets * 64u;
      uint8_t *before = malloc(back_bytes);
      assert(before != NULL);
      for (uint32_t shape = 0u; shape < 9u; ++shape) {
        memset(filter->back_buckets, 0, back_bytes);
        const uint32_t needle = shape & 1u ? 65535u : 32768u;
        for (uint32_t choice = 0u; choice < 2u; ++choice) {
          if ((shape == 1u && choice != 0u) ||
              (shape == 2u && choice != 1u) ||
              (buckets[0] == buckets[1] && choice == 1u && shape != 2u))
            continue;
          uint8_t *back = filter->back_buckets + buckets[choice] * 64u;
          const uint32_t count = shape == 5u ? 0u : shape == 6u ? 1u
                                    : shape == 7u ? 2u : 22u;
          const uint32_t mini = shape == 0u ? 34u : 35u;
          const uint32_t crumb = shape == 4u ? 14u : crumbs[choice];
          if (shape == 4u) {
            const uint32_t foreign = buckets[choice] * 8u + 7u;
            for (uint32_t i = 0u; i < 28u; ++i)
              fixture_bit(filter->front_buckets + foreign * 64u, i, 1u);
          }
          for (uint32_t i = 0u; i < count; ++i) {
            fixture_bit(back, mini + i, 1u);
            const uint32_t r = shape == 0u || i + 1u == count || (shape == 3u && i == 0u)
                                   ? needle : i;
            fixture_record(back, 64u + 20u * i, 20u, (crumb << 16u) | r);
          }
          if (shape == 5u)
            fixture_record(back, 64u, 20u, (crumb << 16u) | needle);
        }
        memcpy(before, filter->back_buckets, back_bytes);
        uint8_t before_front[64];
        memcpy(before_front, front, sizeof(before_front));
        memcpy(managed_core->front_buckets, filter->front_buckets, 64u * 64u);
        memcpy(managed_core->back_buckets, filter->back_buckets, back_bytes);
        for (unsigned layout = 0u; layout < 4u; ++layout)
          for (size_t count = 1u; count <= 64u; ++count) {
            uint64_t keys[64], original[64], expected = 0u;
            for (size_t i = 0u; i < count; ++i) {
              const size_t phase = layout == 0u ? (i + shape) % 3u
                  : layout == 1u ? 0u : layout == 2u ? 1u + (i & 1u) : 1u;
              const uint32_t mini = phase == 0u ? 34u : 35u;
              const uint32_t r = phase == 0u ? 7u
                                    : phase == 1u ? needle : needle - 1u;
              keys[i] = (((uint64_t)owner * 36u + mini) << 16u) | r;
              const bool found = mini == 34u ||
                  (r == needle && shape != 0u && shape != 4u && shape != 5u);
              expected |= (uint64_t)found << i;
            }
            memcpy(original, keys, count * sizeof(*keys));
            assert(bcf36_internal_batch_query_static(filter, keys, count) == expected);
            assert(bcf36_batch_query(managed, keys, count) == expected);
            assert(memcmp(original, keys, count * sizeof(*keys)) == 0);
            assert(memcmp(before, filter->back_buckets, back_bytes) == 0);
            assert(memcmp(before_front, front, sizeof(before_front)) == 0);
            assert(memcmp(managed_core->front_buckets, filter->front_buckets,
                          64u * 64u) == 0);
            assert(memcmp(managed_core->back_buckets, before, back_bytes) == 0);
            ++checks;
          }
      }
      free(before);
      bcf36_destroy(managed);
      bcf_internal_generation_destroy(filter);
    }
  }
  printf("PASS independent BCF36 batch backyard/read-frame images: %zu checks\n", checks);
}

/* Expanded fixed profiles retain their front slot bounds at every level.
 * Construct unary groups and packed payloads independently, then query the
 * release binding. Underfull exclusion, unsorted terminal values, empty runs
 * and both aliased choice tags follow the mathematical count/order rule.
 * For BCF52T this also checks restoration of the shared atomic lock bytes. */
static void test_fixed_expanded_query_images_geometry(size_t base) {
  const bcf_config_t *profiles[] = {&bcf36_config, &bcf53_config,
                                    &bcf52t_config};
  bcf_fixed_lookup_key_fn scalar[16] = {0};
  size_t checked = 0u;
#if BCF_EXPECT_MUTATION_BINDINGS
  bool has_bmi2 = false;
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
  __builtin_cpu_init();
  has_bmi2 = __builtin_cpu_supports("bmi2");
#endif
#endif
  for (int kernel = 0; kernel <= 2; ++kernel) {
    if (!bcf_runtime_dispatch_select_for_benchmark(kernel))
      continue;
    for (size_t profile = 0u; profile < 3u; ++profile) {
      const bcf_config_t *cfg = profiles[profile];
      const uint32_t payload = cfg->rem_bits == 16u ? 8u : 13u;
      for (uint32_t level = 1u; level < cfg->rem_bits; ++level) {
        if (base != 1u && (profile != 0u ||
                           (level != 2u && level != 3u && level != 4u && level != 8u)))
          continue;
        bcf_filter_t *filter = bcf_internal_target_create(cfg, base, level, NULL);
        assert(filter != NULL);
        if (kernel == 0 && profile == 0u)
          scalar[level] = filter->fixed_lookup_key;
#if BCF_EXPECT_MUTATION_BINDINGS
        if (kernel != 0 && has_bmi2 && profile == 0u)
          assert(filter->fixed_lookup_key != NULL &&
                 filter->fixed_lookup_key != scalar[level]);
#endif
        const uint32_t width = cfg->rem_bits - level;
        const uint32_t mask = (UINT32_C(1) << width) - 1u;
        for (uint32_t count = 0u; count <= cfg->front_capacity; ++count) {
          for (uint32_t shape = 0u; shape < 6u; ++shape) {
            uint32_t sizes[53] = {0}, minis[51], values[51];
            const uint32_t pivots[] = {0u, 1u, cfg->minibuckets / 2u,
                                       cfg->minibuckets - 1u};
            for (uint32_t i = 0u; i < count; ++i)
              ++sizes[shape < 4u ? pivots[shape]
                                 : (i * 17u + shape) % cfg->minibuckets];
            memset(filter->front_buckets, 0, 64u);
            uint32_t position = 0u, slot = 0u, max_m = 0u, max_r = 0u;
            for (uint32_t m = 0u; m < cfg->minibuckets; ++m) {
              for (uint32_t i = 0u; i < sizes[m]; ++i, ++position, ++slot) {
                fixture_bit(filter->front_buckets, position, 1u);
                minis[slot] = m;
                values[slot] = slot % 3u == 0u   ? 0u
                               : slot % 3u == 1u ? mask
                                                 : mask >> 1u;
                fixture_record(filter->front_buckets,
                               payload * 8u + slot * width, width,
                               values[slot]);
                if (slot == 0u || m > max_m ||
                    (m == max_m && values[slot] > max_r)) {
                  max_m = m;
                  max_r = values[slot];
                }
              }
              ++position;
            }
            assert(slot == count && position == count + cfg->minibuckets);
            for (uint32_t m = 0u; m < cfg->minibuckets; ++m) {
              const uint32_t queries[] = {0u, 1u, mask >> 1u, mask};
              for (size_t q = 0u; q < sizeof(queries) / sizeof(*queries); ++q) {
                const uint32_t r = queries[q];
                bool front = false;
                for (uint32_t i = 0u; i < count; ++i)
                  front |= minis[i] == m && values[i] == r;
                const bool eligible = count == cfg->front_capacity && !front &&
                                      (m > max_m || (m == max_m && r > max_r));
                for (uint32_t choice = 0u; choice < 3u; ++choice) {
                  memset(filter->back_buckets, 0, 64u);
                  const bool back = eligible && choice != 0u;
                  if (back) {
                    fixture_bit(filter->back_buckets, m, 1u);
                    const uint32_t back_payload =
                        (cfg->minibuckets + cfg->back_capacity + 7u) / 8u;
                    fixture_record(filter->back_buckets, back_payload * 8u,
                                   width + 4u, r | ((choice - 1u) << width));
                  }
                  uint8_t before_front[64], before_back[64];
                  memcpy(before_front, filter->front_buckets, 64u);
                  memcpy(before_back, filter->back_buckets, 64u);
                  const uint64_t key = ((uint64_t)m << width) | r;
                  const bool found =
                      profile == 0u ? bcf36_internal_lookup_static(filter, key)
                      : profile == 1u
                          ? bcf53_internal_lookup_static(filter, key)
                          : bcf52t_internal_lookup_static(filter, key);
                  assert(found == (front || back));
                  assert(memcmp(before_front, filter->front_buckets, 64u) == 0);
                  assert(memcmp(before_back, filter->back_buckets, 64u) == 0);
                  ++checked;
                }
              }
            }
          }
        }
        bcf_internal_generation_destroy(filter);
      }
    }
  }
  (void)scalar;
  printf("PASS independent expanded fixed release-query images: %zu checks\n",
         checked);
}
static void test_fixed_expanded_query_images(void) {
  test_fixed_expanded_query_images_geometry(1u);
  /* General geometry reaches the L2/L3 packed fronts, L4 word backyards and
   * L8 byte front; owner zero still aliases its two choices. The oracle shares
   * neither its decoder nor its packed-field predicate with production. */
  test_fixed_expanded_query_images_geometry(3u);
}

/* All 420 BCF36 slot/width pairs reach the real release binding. Poison
 * neighboring bits, vary native alignment, and parse each value bit by bit:
 * neither the expected value nor membership uses a production packed reader.
 * Owner zero's empty backyards cannot create an approximate positive here.
 * These private read-frame fixtures do not model malformed persistence. */
static void test_bcf36_expanded_reader_images_geometry(size_t base) {
  size_t checks = 0u;
  for (int kernel = 0; kernel <= 2; ++kernel) {
    if (!bcf_runtime_dispatch_select_for_benchmark(kernel))
      continue;
    for (uint32_t level = 1u; level < BCF36_REM_BITS; ++level) {
      if (base != 1u && level != 2u && level != 3u && level != 4u && level != 8u)
        continue;
      bcf_filter_t *filter =
          bcf_internal_target_create(&bcf36_config, base, level, NULL);
      assert(filter != NULL);
      const uint32_t width = BCF36_REM_BITS - level;
      const uint32_t mask = (UINT32_C(1) << width) - 1u;
      uint8_t *allocated_front = filter->front_buckets;
      for (uint32_t offset = 0u; offset < 4u; ++offset) {
        for (uint32_t pattern = 0u; pattern < 32u; ++pattern) {
          uint8_t storage[BCF36_BUCKET_BYTES + 3u], before[sizeof(storage)];
          memset(storage, (int)(pattern * 73u + 0xa5u), sizeof(storage));
          uint8_t *front = storage + offset;
          memset(front, 0, 8u);
          uint32_t values[BCF36_FRONT_CAPACITY];
          for (uint32_t slot = 0u; slot < BCF36_FRONT_CAPACITY; ++slot) {
            fixture_bit(front, BCF36_M - 1u + slot, 1u);
            values[slot] = slot % 4u == 0u ? 0u
                           : slot % 4u == 1u ? mask
                           : slot % 4u == 2u ? UINT32_C(1) << (width - 1u)
                           : (slot * 781u + pattern * 3191u) & mask;
            for (uint32_t b = 0u; b < width; ++b) {
              const uint32_t at = 64u + slot * width + b;
              front[at / 8u] &= (uint8_t)~(1u << (at % 8u));
              fixture_bit(front, at, (values[slot] >> b) & 1u);
            }
          }
          memcpy(before, storage, sizeof(storage));
          filter->front_buckets = front;
          for (uint32_t slot = 0u; slot < BCF36_FRONT_CAPACITY; ++slot) {
            uint32_t value = 0u;
            for (uint32_t b = 0u; b < width; ++b) {
              const uint32_t at = 64u + slot * width + b;
              value |= (uint32_t)((front[at / 8u] >> (at % 8u)) & 1u) << b;
            }
            assert(value == values[slot]);
            const uint64_t ordinal = (uint64_t)(BCF36_M - 1u) << width;
            assert(bcf36_internal_lookup_static(filter, ordinal | value));
            const uint32_t negative = (value + 1u) & mask;
            bool expected = false;
            for (uint32_t j = 0u; j < BCF36_FRONT_CAPACITY; ++j)
              expected |= values[j] == negative;
            assert(bcf36_internal_lookup_static(filter, ordinal | negative) ==
                   expected);
            assert(memcmp(before, storage, sizeof(storage)) == 0);
            ++checks;
          }
          /* Count64 reaches the literal batch consumer, including bit63.
           * High-domain hashes retain owner zero by mathematical periodicity,
           * so this one-bucket frame never fabricates an out-of-frame owner. */
          uint64_t queries[64], expected = 0u;
          const uint64_t domain = (uint64_t)base * BCF36_M * 65536u;
          for (size_t i = 0u; i < 64u; ++i) {
            const uint32_t mini = i % 4u == 0u ? BCF36_M - 2u : BCF36_M - 1u;
            const uint32_t value = i % 2u == 0u ? values[i % BCF36_FRONT_CAPACITY]
                : (uint32_t)(i * 193u + pattern) & mask;
            uint64_t key = ((uint64_t)mini << width) | value;
            if (i % 3u == 0u)
              key += ((UINT64_MAX - key) / domain) * domain;
            queries[i] = key;
            bool found = false;
            if (mini == BCF36_M - 1u)
              for (uint32_t j = 0u; j < BCF36_FRONT_CAPACITY; ++j)
                found |= values[j] == value;
            expected |= (uint64_t)found << i;
          }
          uint64_t before_queries[64];
          memcpy(before_queries, queries, sizeof(queries));
          assert(bcf36_internal_batch_query_static(filter, queries, 64u) == expected);
          assert(memcmp(before_queries, queries, sizeof(queries)) == 0);
          assert(memcmp(before, storage, sizeof(storage)) == 0);
          ++checks;
          filter->front_buckets = allocated_front;
        }
      }
      bcf_internal_generation_destroy(filter);
    }
  }
  printf("PASS independent expanded BCF36 packed-reader release frames: %zu checks\n",
         checks);
}
static void test_bcf36_expanded_reader_images(void) {
  test_bcf36_expanded_reader_images_geometry(1u);
  test_bcf36_expanded_reader_images_geometry(3u);
}

/* Exercise the real expanded continuation at its last physical record and
 * every bit width/alignment. Owner zero's choices alias; foreign owner one's
 * records and inactive payload must not become matches. The bytes and expected
 * membership are constructed independently, without a production packed reader.
 * Padding poison is a query-image check, not a malformed-persistence fixture. */
static void test_bcf36_expanded_backyard_images_geometry(size_t base) {
  const uint32_t counts[] = {0u, 1u, 21u, 22u};
  size_t checks = 0u;
  for (int kernel = 0; kernel <= 2; ++kernel) {
    if (!bcf_runtime_dispatch_select_for_benchmark(kernel))
      continue;
    for (uint32_t level = 1u; level < 16u; ++level) {
      if (base != 1u && level != 2u && level != 3u && level != 4u && level != 8u)
        continue;
      bcf_filter_t *filter = bcf_internal_target_create(&bcf36_config, base, level, NULL);
      assert(filter != NULL);
      const uint32_t width = 16u - level, back_width = width + 4u;
      const uint32_t mask = (UINT32_C(1) << width) - 1u;
      for (uint32_t slot = 0u; slot < 28u; ++slot) {
        fixture_bit(filter->front_buckets, 35u + slot, 1u);
        fixture_bit(filter->front_buckets + 64u, slot, 1u);
      }
      uint8_t before_front[128];
      memcpy(before_front, filter->front_buckets, sizeof(before_front));
      uint8_t *allocated_back = filter->back_buckets;
      for (uint32_t count_index = 0u; count_index < 4u; ++count_index)
        for (uint32_t shape = 0u; shape < 4u; ++shape)
          for (uint32_t offset = 0u; offset < 8u; ++offset) {
            uint8_t storage[72], before[72];
            memset(storage, 0xa5, sizeof(storage));
            uint8_t *back = storage + offset;
            memset(back, 0, 8u);
            const uint32_t count = counts[count_index];
            const uint32_t crumb = shape < 2u ? shape : 2u;
            /* Foreign records both outside and inside the queried run:
             * the latter must be excluded by CRUMB, not an empty-run shortcut. */
            const uint32_t mini = shape == 2u ? 34u : 35u;
            uint32_t values[22];
            for (uint32_t slot = 0u; slot < count; ++slot) {
              fixture_bit(back, mini + slot, 1u);
              values[slot] = slot % 3u == 0u ? mask
                                : slot % 3u == 1u ? 1u
                                : 1u + (slot * 31u + offset) % mask;
              for (uint32_t bit = 0u; bit < back_width; ++bit) {
                const uint32_t at = 64u + slot * back_width + bit;
                back[at / 8u] &= (uint8_t)~(1u << (at % 8u));
              }
              fixture_record(back, 64u + slot * back_width, back_width,
                             values[slot] | (crumb << width));
            }
            for (uint32_t bit = 58u; bit < 64u; ++bit)
              fixture_bit(back, bit, 1u);
            memcpy(before, storage, sizeof(storage));
            filter->back_buckets = back;
            const uint32_t queries[] = {0u, 1u, mask >> 1u, mask};
            for (uint32_t q = 0u; q < 4u; ++q) {
              const uint32_t r = queries[q];
              bool expected = r == 0u;
              if (shape < 2u)
                for (uint32_t slot = 0u; slot < count; ++slot)
                  expected |= values[slot] == r;
              const uint64_t key = ((uint64_t)35u << width) | r;
              assert(bcf36_internal_lookup_static(filter, key) == expected);
              uint64_t keys[64];
              for (size_t i = 0u; i < 64u; ++i)
                keys[i] = key;
              assert(bcf36_internal_batch_query_static(filter, keys, 17u) ==
                     (expected ? (UINT64_C(1) << 17u) - 1u : 0u));
              assert(bcf36_internal_batch_query_static(filter, keys, 32u) ==
                     (expected ? UINT64_C(0xffffffff) : 0u));
              assert(bcf36_internal_batch_query_static(filter, keys, 64u) ==
                     (expected ? UINT64_MAX : 0u));
              for (size_t i = 0u; i < 64u; ++i)
                assert(keys[i] == key);
              assert(memcmp(before, storage, sizeof(storage)) == 0);
              assert(memcmp(before_front, filter->front_buckets, sizeof(before_front)) == 0);
              ++checks;
            }
            filter->back_buckets = allocated_back;
          }
      bcf_internal_generation_destroy(filter);
    }
  }
  printf("PASS independent expanded backyard last-slot/alias/foreign frames: %zu checks\n", checks);
}
static void test_bcf36_expanded_backyard_images(void) {
  test_bcf36_expanded_backyard_images_geometry(1u);
  test_bcf36_expanded_backyard_images_geometry(3u);
}

/* Independent native images for the general L3 17-bit binding. Vary runs,
 * every live count, both owner-zero CRUMBs, foreign tags, field boundaries,
 * duplicates and poisoned trailing fields. A full mini-zero front containing
 * only zero makes all other structural pairs eligible; no production packed
 * reader, selector or validator supplies the expected membership. Foreign
 * tags are query-image fixtures, not globally legal ownership partitions. */
static void test_bcf36_l3_backyard_images(void) {
  size_t checks = 0u;
  for (int kernel = 0; kernel <= 2; ++kernel) {
    if (!bcf_runtime_dispatch_select_for_benchmark(kernel))
      continue;
    bcf_filter_t *filter =
        bcf_internal_target_create(&bcf36_config, 3u, 3u, NULL);
    assert(filter != NULL);
    for (uint32_t i = 0u; i < BCF36_FRONT_CAPACITY; ++i)
      fixture_bit(filter->front_buckets, i, 1u);
    uint8_t *allocated_back = filter->back_buckets;
    uint8_t front_before[64];
    memcpy(front_before, filter->front_buckets, sizeof(front_before));
    for (uint32_t count = 0u; count <= BCF36_BACK_CAPACITY; ++count) {
      for (uint32_t shape = 0u; shape < 40u; ++shape) {
        uint32_t sizes[36] = {0}, minis[22], values[22], crumbs[22];
        for (uint32_t i = 0u; i < count; ++i)
          ++sizes[shape < 36u ? shape : (i * 17u + shape) % 36u];
        for (uint32_t offset = 0u; offset < 4u; ++offset) {
          uint8_t storage[68], before[68];
          memset(storage, (shape + offset) % 2u == 0u ? 0 : 0xa5,
                 sizeof(storage));
          uint8_t *back = storage + offset;
          memset(back, 0, 8u);
          uint32_t position = 0u, slot = 0u;
          for (uint32_t m = 0u; m < 36u; ++m) {
            for (uint32_t i = 0u; i < sizes[m]; ++i, ++position, ++slot) {
              fixture_bit(back, position, 1u);
              minis[slot] = m;
              const uint32_t values_at_edges[] = {0u, 1u, 4095u, 4096u, 8190u, 8191u};
              values[slot] = (slot + shape) % 2u == 0u
                  ? values_at_edges[(slot + shape) % 6u]
                  : (slot * 1031u + shape * 73u + offset) & 8191u;
              crumbs[slot] = shape < 2u ? shape : (slot + offset + shape) % 16u;
              const uint32_t encoded = values[slot] | (crumbs[slot] << 13u);
              for (uint32_t b = 0u; b < 17u; ++b) {
                const uint32_t at = 64u + slot * 17u + b;
                back[at / 8u] &= (uint8_t)~(1u << (at % 8u));
                fixture_bit(back, at, (encoded >> b) & 1u);
              }
            }
            ++position;
          }
          assert(slot == count && position == count + 36u);
          for (uint32_t b = 58u; b < 64u; ++b)
            fixture_bit(back, b, 1u);
          memcpy(before, storage, sizeof(storage));
          filter->back_buckets = back;
          for (uint32_t m = 0u; m < 36u; ++m) {
            const uint32_t queries[] = {0u, 1u, 2u, 4095u, 4096u, 4097u, 8190u, 8191u};
            const size_t edge_count = sizeof(queries) / sizeof(*queries);
            for (size_t q = 0u; q < edge_count + count; ++q) {
              const uint32_t r = q < edge_count ? queries[q] : values[q - edge_count];
              bool expected = m == 0u && r == 0u;
              for (uint32_t i = 0u; i < count; ++i)
                expected |= minis[i] == m && values[i] == r && crumbs[i] < 2u;
              assert(bcf36_internal_lookup_static(filter, ((uint64_t)m << 13u) | r) ==
                     expected);
              assert(memcmp(before, storage, sizeof(before)) == 0);
              assert(memcmp(front_before, filter->front_buckets, sizeof(front_before)) == 0);
              ++checks;
            }
          }
          filter->back_buckets = allocated_back;
        }
      }
    }
    bcf_internal_generation_destroy(filter);
  }
  printf("PASS independent literal17 live-run/foreign-CRUMB frames: %zu checks\n", checks);
}

static bool erase_record(records_t *records, uint64_t canonical) {
  for (size_t i = 0u; i < records->count; ++i) {
    if (records->values[i] != canonical)
      continue;
    memmove(records->values + i, records->values + i + 1u,
            (records->count - i - 1u) * sizeof(*records->values));
    --records->count;
    return true;
  }
  return false;
}

/* The independent multiset predicts the first unsuccessful deletion, not a
 * second production replay. Repeated owners/copies, aliased choices, high
 * hashes and every failure position exercise ordered chunks and their tails.
 * The vector coordinate producer must also preserve the caller's fenv. */
static void test_bcf36_ordered_batch_delete(void) {
  const size_t bases[] = {3u, 8u, 65u};
  const size_t counts[] = {1u, 16u, 32u, 64u, 65u, 129u};
  const int modes[] = {FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO};
  uint64_t state = UINT64_C(0x650bcf36);
  size_t checks = 0u;
  fenv_t saved;
  assert(fegetenv(&saved) == 0);
  for (int kernel = 0; kernel <= 2; ++kernel) {
    if (!bcf_runtime_dispatch_select_for_benchmark(kernel))
      continue;
    for (size_t g = 0u; g < sizeof(bases) / sizeof(*bases); ++g) {
      const uint64_t domain = (uint64_t)bases[g] * 36u * 65536u;
      for (size_t c = 0u; c < sizeof(counts) / sizeof(*counts); ++c) {
        for (size_t failure = 0u; failure <= counts[c]; ++failure) {
          const bcf_options_t options = {
              .struct_size = sizeof(options),
              .initial_front_buckets = bases[g], .max_expansions = 0u};
          bcf_err_t error;
          struct bcf36_t *filter = bcf36_create(&options, &error);
          assert(filter != NULL && error == BCF_OK);
          records_t expected = {0};
          for (size_t i = 0u; i < 384u && expected.count < RECORD_LIMIT; ++i) {
            const uint64_t key = i < 40u
                ? (UINT64_C(35) << 16u) | (i % 9u) : next_key(&state);
            const bcf_err_t status = bcf36_insert(filter, key);
            assert(status == BCF_OK || status == BCF_ERR_FULL);
            if (status == BCF_OK)
              expected.values[expected.count++] = key % domain;
          }
          assert(expected.count > 64u && bcf36_validate(filter));
          uint64_t keys[129], before[129];
          for (size_t i = 0u; i < counts[c]; ++i) {
            keys[i] = expected.values[i % expected.count];
            if (i % 3u == 0u)
              keys[i] += ((UINT64_MAX - keys[i]) / domain) * domain;
          }
          if (failure < counts[c]) {
            uint64_t absent = next_key(&state) % domain;
            for (;;) {
              bool present = false;
              for (size_t i = 0u; i < expected.count; ++i)
                present |= expected.values[i] == absent;
              if (!present)
                break;
              absent = (absent + 1u) % domain;
            }
            keys[failure] = absent;
          }
          memcpy(before, keys, counts[c] * sizeof(*keys));
          size_t completed = 0u;
          while (completed < counts[c] &&
                 erase_record(&expected, keys[completed] % domain))
            ++completed;
          const int rounding = modes[failure % 4u];
          assert(fesetround(rounding) == 0);
          assert(feclearexcept(FE_ALL_EXCEPT) == 0);
          assert(feraiseexcept(FE_INVALID | FE_DIVBYZERO) == 0);
          const int flags = fetestexcept(FE_ALL_EXCEPT);
          const bcf_batch_result_t result =
              bcf36_batch_delete(filter, keys, counts[c]);
          assert(fegetround() == rounding);
          assert(fetestexcept(FE_ALL_EXCEPT) == flags);
          assert(result.completed == completed);
          assert(result.error == (completed == counts[c]
              ? BCF_OK : BCF_ERR_NOT_FOUND));
          assert(memcmp(keys, before, counts[c] * sizeof(*keys)) == 0);
          check_multiset(bcf36_internal_core_const(filter), expected);
          assert(bcf36_batch_delete(filter, NULL, 0u).error == BCF_OK);
          assert(bcf36_batch_delete(filter, NULL, 1u).error == BCF_ERR_INVALID_PARAM);
          assert(bcf36_batch_delete(NULL, keys, counts[c]).error == BCF_ERR_INVALID_PARAM);
          check_multiset(bcf36_internal_core_const(filter), expected);
          bcf36_destroy(filter);
          ++checks;
        }
      }
    }
  }
  assert(fesetenv(&saved) == 0);
  printf("PASS independent ordered batch-delete prefixes/multisets/fenv: %zu checks\n",
         checks);
}

/* Initial owner zero has one aliased 22-slot backyard plus its 28-slot front.
 * The high-remainder duplicate moves to an owner with two distinct backyards
 * after expansion, giving 72 local slots. These independently calculated
 * limits predict committed prefixes without replaying a second filter. */
static void test_bcf36_ordered_batch_insert(void) {
  const size_t bases[] = {3u, 8u, 65u};
  const size_t counts[] = {0u, 1u, 16u, 31u, 32u, 33u, 64u, 65u, 129u};
  const size_t preloads[] = {0u, 40u, 50u};
  const int modes[] = {FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO};
  size_t checks = 0u;
  fenv_t saved;
  assert(fegetenv(&saved) == 0);
  for (int kernel = 0; kernel <= 2; ++kernel) {
    if (!bcf_runtime_dispatch_select_for_benchmark(kernel))
      continue;
    for (size_t b = 0u; b < sizeof(bases) / sizeof(*bases); ++b) {
      for (uint32_t growth = 0u; growth < 2u; ++growth) {
        const uint64_t key = growth != 0u
            ? (UINT64_C(35) << 16u) | UINT64_C(65535) : 0u;
        for (size_t p = 0u; p < sizeof(preloads) / sizeof(*preloads); ++p) {
          for (size_t c = 0u; c < sizeof(counts) / sizeof(*counts); ++c) {
            const bcf_options_t options = {
                .struct_size = sizeof(options),
                .initial_front_buckets = bases[b],
                .max_expansions = growth != 0u ? 2u : 0u};
            struct bcf36_t *filter = bcf36_create(&options, NULL);
            assert(filter != NULL);
            records_t expected = {0};
            for (size_t i = 0u; i < preloads[p]; ++i) {
              assert(bcf36_insert(filter, key) == BCF_OK);
              expected.values[expected.count++] = key;
            }
            uint64_t keys[129], before[129];
            for (size_t i = 0u; i < counts[c]; ++i)
              keys[i] = key;
            memcpy(before, keys, counts[c] * sizeof(*keys));
            const size_t available = (growth != 0u ? 72u : 50u) - expected.count;
            const size_t completed = counts[c] < available ? counts[c] : available;
            const int rounding = modes[c % 4u];
            assert(fesetround(rounding) == 0);
            assert(feclearexcept(FE_ALL_EXCEPT) == 0);
            assert(feraiseexcept(FE_INVALID | FE_DIVBYZERO) == 0);
            const int flags = fetestexcept(FE_ALL_EXCEPT);
            const bcf_batch_result_t result =
                bcf36_batch_insert(filter, keys, counts[c]);
            assert(fegetround() == rounding && fetestexcept(FE_ALL_EXCEPT) == flags);
            assert(result.completed == completed);
            assert(result.error == (completed == counts[c] ? BCF_OK : BCF_ERR_FULL));
            for (size_t i = 0u; i < completed; ++i)
              expected.values[expected.count++] = key;
            check_multiset(bcf36_internal_core_const(filter), expected);
            assert(memcmp(before, keys, counts[c] * sizeof(*keys)) == 0);
            assert(bcf36_batch_insert(filter, NULL, 0u).error == BCF_OK);
            assert(bcf36_batch_insert(filter, NULL, 1u).error == BCF_ERR_INVALID_PARAM);
            assert(bcf36_batch_insert(NULL, keys, counts[c]).error == BCF_ERR_INVALID_PARAM);
            check_multiset(bcf36_internal_core_const(filter), expected);
            bcf36_destroy(filter);
            ++checks;
          }
        }
      }
    }
    /* Grow after predecode, both at item zero and after a committed prefix.
     * Later original hashes move to different front coordinates, so merely
     * retaining the old tuple suffix cannot satisfy this multiset oracle. */
    for (size_t prefix = 0u; prefix <= 17u; prefix += 17u) {
      const bcf_options_t options = {.struct_size = sizeof(options),
          .initial_front_buckets = 3u, .max_expansions = 2u};
      struct bcf36_t *filter = bcf36_create(&options, NULL);
      assert(filter != NULL);
      records_t expected = {0};
      const uint64_t duplicate = (UINT64_C(35) << 16u) | UINT64_C(65535);
      for (size_t i = 0u; i < 50u; ++i) {
        assert(bcf36_insert(filter, duplicate) == BCF_OK);
        expected.values[expected.count++] = duplicate;
      }
      uint64_t keys[64], before[64];
      for (size_t i = 0u; i < 64u; ++i)
        keys[i] = i < prefix ? ((UINT64_C(36) + i) << 16u) | i
            : i < prefix + 14u ? duplicate
            : ((UINT64_C(72) + (i - prefix - 14u) % 36u) << 16u) | i;
      memcpy(before, keys, sizeof(keys));
      const bcf_batch_result_t result = bcf36_batch_insert(filter, keys, 64u);
      assert(result.error == BCF_OK && result.completed == 64u);
      for (size_t i = 0u; i < 64u; ++i)
        expected.values[expected.count++] = keys[i];
      check_multiset(bcf36_internal_core_const(filter), expected);
      bcf_info_t info;
      assert(bcf36_get_info(filter, &info) == BCF_OK && info.level == 1u);
      assert(memcmp(before, keys, sizeof(keys)) == 0);
      bcf36_destroy(filter);
      ++checks;
    }
  }
  assert(fesetenv(&saved) == 0);
  printf("PASS independent ordered batch-insert prefixes/growth/fenv: %zu checks\n",
         checks);
}

int main(void) {
  test_bcf36_unary_carry();
  test_bcf36_empty_predicate_continuation();
  test_bcf53_partial_delete_images();
  test_bcf36_partial_delete_images();
  test_bcf52t_full_front_deletion();
  test_bcf36_run_end_insert_images();
  test_x_shared_backyard_prefixes();
  test_x_front_fit_partitions();
  test_bcf36_ordered_batch_insert();
  test_bcf36_ordered_batch_delete();
  test_bcf36_l3_batch_environment();
  test_bcf36_l3_backyard_images();
  test_bcf36_expanded_backyard_images();
  test_bcf36_general_expanded_boundaries();
  test_bcf53_batch_environment();
  test_bcf36_batch_environment();
  test_bcf36_expanded_reader_images();
  test_fixed_expanded_query_images();
  test_bcf36_batch_backyard_images();
  test_complete_query_images();
  test_base_decode_boundaries();
  test_x_point_decode_boundaries();
  test_generations();
  test_cap_bcf53();
  test_cap_bcf36();
  test_cap_bcf52t();
  for (int kernel = 0; kernel <= 2; ++kernel) {
    if (!bcf_runtime_dispatch_select_for_benchmark(kernel))
      continue;
    test_transforms_bcf53();
    test_transforms_bcf36();
  }
  puts("PASS production generation bindings and exact memory caps");
  return 0;
}
