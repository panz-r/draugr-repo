#include "draugr/bcf_internal.h"

#include <assert.h>
#include <string.h>

/* Selected x86 level-zero fixed mutation leaves are deliberately isolated
 * from bcf_filter.c. Other architectures and expanded generations retain the
 * established paths until independently measured. Source-local
 * specializations made one mutation faster while whole-program inlining
 * rewrote its neighbor. These immutable construction-time leaves instead keep
 * key decoding, one metadata snapshot, and the common underfull commit
 * together while tail-calling the rare full-front transaction.
 *
 * A one-time paired PMU experiment on AMD 9600X found that the composed BCF53
 * insertion leaf reduced cycles by another 10--11%, instructions by 16%, and
 * branches by 16%; the composed BCF36 work reduced cycles by about 6--8%,
 * instructions by 13%, and branches by 20%. The corresponding delete leaves
 * reduced cycles by about 5--7%, instructions by 11--12%, and branches by
 * 16--18%. A bounded manual payload-copy loop was rejected: libc memmove was
 * 14--21% faster in the complete insertion workload. Preserve that call until
 * a materially different copy mechanism is measured. The retained AVX-512
 * leaves are that different mechanism: one indexed permutation replaces the
 * variable-length move. Precomputed indices reduced AVX-512 fill cycles by
 * 28% for BCF53 and 41% for BCF36, and deletion cycles by 18% and 28%,
 * respectively, relative to the composed scalar-payload leaves.
 * BCF53's full-front continuation deliberately takes only the two metadata
 * words, not their already-proved fixed count. Keeping that rare tail call
 * within the x86-64 register ABI reduced complete-fill cycles 2.6%/4.1% and
 * complete-delete cycles 2.2%/3.9% for AVX2/AVX-512 in twenty paired runs.
 */
#if defined(__GNUC__) && !defined(__clang__)
#define BCF_FIXED_LEAF __attribute__((noinline, noipa))
#else
#define BCF_FIXED_LEAF __attribute__((noinline))
#endif

/* Portable bit-deletion reference for the metadata contract. The selected
 * BCF36 AVX2/AVX-512 leaves use PEXT; independent native byte tests bind that
 * instruction to this contract, while CBMC checks the scalar reference and
 * run identity. */
static inline __attribute__((unused)) uint64_t
fixed_delete_metadata_bit64(uint64_t metadata, uint32_t position) {
  assert(position < 63u);
  const uint64_t lower = (UINT64_C(1) << position) - UINT64_C(1);
#ifdef BCF_CBMC_FIXED_DELETE_MUTATE_SHIFT
  const uint32_t source_position = position;
#else
  const uint32_t source_position = position + 1u;
#endif
  return (metadata & lower) | ((metadata >> source_position) << position);
}

static inline uint32_t fixed_delete_zero_count64(uint32_t ones) {
  assert(ones <= 64u);
  const uint32_t zeros = 64u - ones;
#ifdef BCF_CBMC_FIXED_DELETE_MUTATE_COUNT
  return zeros ^ UINT32_C(1);
#else
  return zeros;
#endif
}

/* A same-word PDEP selects two separators. Extract their positions in
 * parallel rather than making the second CTZ depend on clearing the first.
 * Twenty paired AMD 9600X trials reduced complete-delete cycles about 0.4%;
 * dense deletion and churn did not establish a separate improvement. */
static inline uint32_t fixed_delete_second_delimiter64(uint64_t pair) {
  assert(pair != 0u);
#ifdef BCF_CBMC_FIXED_DELETE_MUTATE_DELIMITER
  return (uint32_t)__builtin_ctzll(pair);
#else
  return 63u - (uint32_t)__builtin_clzll(pair);
#endif
}

#ifdef DRAUGR_BCF_TESTING
/* Retained for the legacy mask adapter, not the joint deletion certificate. */
static inline uint32_t fixed_partial36_payload_mask(uint32_t count) {
  assert(count < BCF36_FRONT_CAPACITY);
  return ((UINT32_C(1) << count) - UINT32_C(1)) << 4u;
}
#endif

static inline uint64_t fixed_partial53_payload_mask(uint32_t start,
                                                   uint32_t end) {
  assert(start <= end && end < BCF53_FRONT_CAPACITY);
  const uint64_t lower = (UINT64_C(1) << (13u + start)) - UINT64_C(1);
  const uint64_t upper = (UINT64_C(1) << (13u + end)) - UINT64_C(1);
  return upper & ~lower;
}

static inline uint64_t fixed_delete_metadata_hi_mask(void) {
#ifdef BCF_CBMC_FIXED_DELETE_MUTATE_IMAGE_MASK
  return (UINT64_C(1) << 41u) - UINT64_C(1);
#else
  return (UINT64_C(1) << 40u) - UINT64_C(1);
#endif
}

/* Portable insertion reference; native BMI2/byte oracles bind its consumers.
 * The chosen position need not be a separator. */
static inline __attribute__((unused)) uint64_t
fixed_insert_metadata_bit64(uint64_t metadata, uint32_t position) {
  assert(position < 64u);
  const uint64_t lower = (UINT64_C(1) << position) - UINT64_C(1);
#ifdef BCF_CBMC_FIXED_INSERT_MUTATE_BIT
  const uint32_t inserted = position == 0u ? 0u : position - 1u;
#else
  const uint32_t inserted = position;
#endif
  return (metadata & lower) | (UINT64_C(1) << inserted) |
         ((metadata & ~lower) << 1u);
}

static inline uint64_t fixed_back_delete_byte_suffix(uint32_t byte) {
  assert(byte < 64u);
  return UINT64_MAX << byte;
}

static inline uint64_t fixed_back_delete_half_byte(uint32_t index,
                                                  uint32_t byte) {
  assert(byte < 64u);
#ifdef BCF_CBMC_FIXED_BACK_DELETE_MUTATE_HALF
  return (uint64_t)((index ^ 1u) & 1u) << byte;
#else
  return (uint64_t)(index & 1u) << byte;
#endif
}

/* The injected byte selects lane zero of the second 64-byte source. All
 * other lanes retain the original image's prefix or shifted suffix. */
static inline uint32_t fixed_insert53_shuffle_lane(uint32_t position,
                                                   uint32_t lane) {
  assert(position < BCF53_FRONT_CAPACITY && lane < 64u);
  const uint32_t pivot = BCF53_META_BITS / 8u + position;
#ifdef BCF_CBMC_FIXED_INSERT_MUTATE_SOURCE
  const uint32_t injected = 0u;
#else
  const uint32_t injected = 64u;
#endif
  return lane < pivot ? lane : lane == pivot ? injected : lane - 1u;
}

#ifdef DRAUGR_BCF_TESTING
uint32_t bcf_test_fixed_insert53_shuffle_lane(uint32_t position,
                                              uint32_t lane) {
  return fixed_insert53_shuffle_lane(position, lane);
}

uint64_t bcf_test_fixed_delete_metadata_bit64(uint64_t metadata,
                                             uint32_t position) {
  return fixed_delete_metadata_bit64(metadata, position);
}

uint32_t bcf_test_fixed_delete_zero_count64(uint32_t ones) {
  return fixed_delete_zero_count64(ones);
}

uint32_t bcf_test_fixed_delete_second_delimiter64(uint64_t pair) {
  return fixed_delete_second_delimiter64(pair);
}

uint32_t bcf_test_fixed_partial36_payload_mask(uint32_t count) {
  return fixed_partial36_payload_mask(count);
}

uint64_t bcf_test_fixed_partial53_payload_mask(uint32_t start, uint32_t end) {
  return fixed_partial53_payload_mask(start, end);
}

uint64_t bcf_test_fixed_delete_metadata_hi_mask(void) {
  return fixed_delete_metadata_hi_mask();
}

uint64_t bcf_test_fixed_insert_metadata_bit64(uint64_t metadata,
                                             uint32_t position) {
  return fixed_insert_metadata_bit64(metadata, position);
}

uint64_t bcf_test_fixed_back_delete_byte_suffix(uint32_t byte) {
  return fixed_back_delete_byte_suffix(byte);
}

uint64_t bcf_test_fixed_back_delete_half_byte(uint32_t index, uint32_t byte) {
  return fixed_back_delete_half_byte(index, byte);
}
#endif

static inline void store_le(uint8_t *destination, uint64_t value,
                            uint32_t bytes) {
#if !defined(__BYTE_ORDER__) || !defined(__ORDER_BIG_ENDIAN__) ||             \
    __BYTE_ORDER__ != __ORDER_BIG_ENDIAN__
  memcpy(destination, &value, bytes);
#else
  for (uint32_t i = 0u; i < bytes; ++i)
    destination[i] = (uint8_t)(value >> (i * 8u));
#endif
}

static inline uint64_t word_from_le(uint64_t value) {
#if defined(DRAUGR_BCF_TEST_FORCE_BIG_ENDIAN) ||                              \
    (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
  return __builtin_bswap64(value);
#else
  return value;
#endif
}

static inline __attribute__((unused)) uint32_t word32_from_le(uint32_t value) {
#if defined(DRAUGR_BCF_TEST_FORCE_BIG_ENDIAN) ||                              \
    (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
  return __builtin_bswap32(value);
#else
  return value;
#endif
}

static inline void store_le40(uint8_t destination[5], uint64_t value) {
  destination[0] = (uint8_t)value;
  destination[1] = (uint8_t)(value >> 8u);
  destination[2] = (uint8_t)(value >> 16u);
  destination[3] = (uint8_t)(value >> 24u);
  destination[4] = (uint8_t)(value >> 32u);
}

static inline uint64_t load_le40(const uint8_t source[5]) {
  /* Read only the five supplied bytes. The vector insertion entries can
   * instead load bytes 5..12 of the complete BCF53 header and discard
   * the three bytes that overlap the low word. */
  return (uint64_t)source[0] | ((uint64_t)source[1] << 8u) |
         ((uint64_t)source[2] << 16u) | ((uint64_t)source[3] << 24u) |
         ((uint64_t)source[4] << 32u);
}

static inline uint32_t read_packed12(const uint8_t *payload,
                                     uint32_t index) {
  /* The two containing bytes lie wholly in payload, beyond the backyard
   * lock byte even at slot 34. Paired AMD 9600X trials saved about 1--1.5%
   * of BCF52T churn cycles relative to guarded pair reads. */
  const uint8_t *record = payload + (size_t)index + (size_t)(index >> 1u);
  const uint32_t word = (uint32_t)record[0] | ((uint32_t)record[1] << 8u);
  return (word >> ((index & 1u) * 4u)) & UINT32_C(0x0fff);
}

BCF_FIXED_LEAF uint64_t bcf52t_base_promotion_candidate_packed(
    const bcf_filter_t *bf, uint32_t back_bucket, uint32_t crumb) {
  if (bf == NULL || back_bucket >= bf->num_back_buckets)
    return UINT64_MAX;
  const uint8_t *bucket =
      bf->back_buckets + (size_t)back_bucket * BCF52T_BUCKET_BYTES;
  uint64_t occupied_lo;
  memcpy(&occupied_lo, bucket, sizeof(occupied_lo));
  occupied_lo = word_from_le(occupied_lo);
  const uint8_t final = __atomic_load_n(bucket + 10u, __ATOMIC_RELAXED);
  uint64_t occupied_hi =
      (uint64_t)bucket[8] | ((uint64_t)bucket[9] << 8u) |
      ((uint64_t)(final & UINT8_C(0x7f)) << 16u);
  const uint32_t count =
      (uint32_t)(__builtin_popcountll(occupied_lo) +
                 __builtin_popcountll(occupied_hi));
  const uint8_t *payload = bucket + 11u;
  bool found = false;
  uint32_t best_m = 0u, best_r = 0u, best_index = 0u, zero_pos = 0u;
  for (uint32_t i = 0u; i < count; ++i) {
    uint32_t position;
    if (occupied_lo != 0u) {
      position = (uint32_t)__builtin_ctzll(occupied_lo);
      occupied_lo &= occupied_lo - UINT64_C(1);
    } else if (occupied_hi != 0u) {
      position = 64u + (uint32_t)__builtin_ctzll(occupied_hi);
      occupied_hi &= occupied_hi - UINT64_C(1);
    } else {
      return UINT64_MAX;
    }
    const uint32_t minibucket = position - i;
    if (found && minibucket != best_m)
      break;
    if (found)
      zero_pos = i + minibucket + 1u;
    const uint32_t element = read_packed12(payload, i);
    if ((element >> BCF52T_REM_BITS) != crumb)
      continue;
    const uint32_t remainder = element & UINT32_C(0xff);
    if (!found || remainder < best_r) {
      found = true;
      best_m = minibucket;
      best_r = remainder;
      best_index = i;
      zero_pos = i + minibucket + 1u;
    }
  }
  if (!found)
    return UINT64_MAX;
  return (uint64_t)best_m | ((uint64_t)best_r << 6u) |
         ((uint64_t)best_index << 14u) | ((uint64_t)count << 20u) |
         ((uint64_t)zero_pos << 26u);
}

static inline uint32_t select_set_portable(uint64_t word, uint32_t ordinal) {
  while (ordinal != 0u) {
    word &= word - UINT64_C(1);
    --ordinal;
  }
  assert(word != 0u);
  return (uint32_t)__builtin_ctzll(word);
}

static inline uint32_t select_zero_portable(uint64_t zeros_lo,
                                             uint64_t zeros_hi,
                                             uint32_t ordinal) {
  const uint32_t low_count = (uint32_t)__builtin_popcountll(zeros_lo);
  return ordinal < low_count
             ? select_set_portable(zeros_lo, ordinal)
             : 64u + select_set_portable(zeros_hi, ordinal - low_count);
}

/* Geometry specialization is confined to the separately qualified BCF36
 * AVX512 deletion below; keep this shared decoder for the other mutations. */
static inline void decode_base_key(const bcf_filter_t *bf, uint64_t key,
                                   uint32_t minibuckets,
                                   uint32_t remainder_bits, uint32_t *f,
                                   uint32_t *m, uint32_t *r) {
  const uint64_t quotient = key >> remainder_bits;
  const uint64_t front_quotient = quotient / minibuckets;
  *f = (uint32_t)bcf_fixed_reduce_ordinal(bf, quotient, front_quotient);
  *m = (uint32_t)(quotient - front_quotient * minibuckets);
  *r = (uint32_t)(key & ((UINT64_C(1) << remainder_bits) - UINT64_C(1)));
}

/* These private operation leaves run only after the public handle check and
 * the generation router's dereference. Do not duplicate a null branch here.
 * A paired AMD 9600X PMU run found that removing the unreachable checks cut
 * fixed mutation instructions by 0.8--1.6% and branches by 2.8--6.2%. */

static inline mini_insert_result_t
commit_partial(bcf_filter_t *bf, uint32_t f, uint32_t r,
               uint32_t front_count, uint32_t insert_pos,
               uint32_t zero_pos, uint64_t lo, uint64_t hi) {
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF53_BUCKET_BYTES;
  uint8_t *payload = bucket + BCF53_META_BITS / 8u;
  memmove(payload + insert_pos + 1u, payload + insert_pos,
          front_count - insert_pos);
  payload[insert_pos] = (uint8_t)r;

  if (zero_pos < 64u) {
    const uint64_t lower = zero_pos == 0u
                               ? 0u
                               : (UINT64_C(1) << zero_pos) - UINT64_C(1);
    hi = ((hi << 1u) | (lo >> 63u)) &
         ((UINT64_C(1) << 40u) - UINT64_C(1));
    lo = (lo & lower) | (UINT64_C(1) << zero_pos) |
         ((lo & ~lower) << 1u);
  } else {
    const uint32_t high_pos = zero_pos - 64u;
    const uint64_t lower = high_pos == 0u
                               ? 0u
                               : (UINT64_C(1) << high_pos) - UINT64_C(1);
    hi = (hi & lower) | (UINT64_C(1) << high_pos) |
         ((hi & ~lower) << 1u);
    hi &= (UINT64_C(1) << 40u) - UINT64_C(1);
  }
  store_le(bucket, lo, 8u);
  store_le40(bucket + 8u, hi);
  return (mini_insert_result_t){.evict_m = -1, .evict_r = 0u};
}

static inline __attribute__((always_inline)) mini_insert_result_t
bcf53_front_partial_insert_portable_impl(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint32_t front_count, uint64_t metadata_lo, uint64_t metadata_hi) {
  assert(bf != NULL && f < bf->num_front_buckets && m < BCF53_M);
  assert(front_count < BCF53_FRONT_CAPACITY);
  const uint64_t zeros_lo = ~metadata_lo;
  const uint64_t zeros_hi =
      ~metadata_hi & ((UINT64_C(1) << 40u) - UINT64_C(1));
  const uint32_t zero_pos =
      select_zero_portable(zeros_lo, zeros_hi, m);
  const uint32_t insert_pos =
      m == 0u ? 0u
              : select_zero_portable(zeros_lo, zeros_hi, m - 1u) -
                    (m - 1u);
  return commit_partial(bf, f, r, front_count, insert_pos, zero_pos,
                        metadata_lo, metadata_hi);
}

BCF_FIXED_LEAF mini_insert_result_t bcf53_front_partial_insert_portable(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint32_t front_count, uint64_t metadata_lo, uint64_t metadata_hi) {
  return bcf53_front_partial_insert_portable_impl(
      bf, f, m, r, front_count, metadata_lo, metadata_hi);
}

BCF_FIXED_LEAF bcf_err_t bcf53_base_insert_key_portable(bcf_filter_t *bf,
                                                         uint64_t key) {
  uint32_t f, m, r;
  decode_base_key(bf, key, BCF53_M, BCF53_REM_BITS, &f, &m, &r);
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF53_BUCKET_BYTES;
  uint64_t metadata_lo;
  memcpy(&metadata_lo, bucket, sizeof(metadata_lo));
  metadata_lo = word_from_le(metadata_lo);
  const uint64_t metadata_hi = load_le40(bucket + 8u);
  const uint32_t count =
      (uint32_t)(__builtin_popcountll(metadata_lo) +
                 __builtin_popcountll(metadata_hi));
  if (count >= BCF53_FRONT_CAPACITY)
    return bcf53_base_insert_full_continuation(bf, f, m, r, metadata_lo,
                                                metadata_hi);
  (void)bcf53_front_partial_insert_portable_impl(
      bf, f, m, r, count, metadata_lo, metadata_hi);
  return BCF_OK;
}

static inline mini_insert_result_t
commit_partial36(bcf_filter_t *bf, uint32_t f, uint32_t r,
                 uint32_t front_count, uint32_t insert_pos,
                 uint32_t zero_pos, uint64_t metadata) {
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF36_BUCKET_BYTES;
  uint8_t *payload = bucket + BCF36_META_BITS / 8u;
  memmove(payload + (size_t)(insert_pos + 1u) * 2u,
          payload + (size_t)insert_pos * 2u,
          (size_t)(front_count - insert_pos) * 2u);
  payload[(size_t)insert_pos * 2u] = (uint8_t)r;
  payload[(size_t)insert_pos * 2u + 1u] = (uint8_t)(r >> 8u);
  const uint64_t lower =
      zero_pos == 0u ? 0u : (UINT64_C(1) << zero_pos) - UINT64_C(1);
  metadata = (metadata & lower) | (UINT64_C(1) << zero_pos) |
             ((metadata & ~lower) << 1u);
  store_le(bucket, metadata, 8u);
  return (mini_insert_result_t){.evict_m = -1, .evict_r = 0u};
}

static inline __attribute__((always_inline)) mini_insert_result_t
bcf36_front_partial_insert_portable_impl(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint32_t front_count, uint64_t metadata) {
  assert(bf != NULL && f < bf->num_front_buckets && m < BCF36_M);
  assert(front_count < BCF36_FRONT_CAPACITY);
  const uint64_t zeros = ~metadata;
  const uint32_t zero_pos = select_set_portable(zeros, m);
  const uint32_t insert_pos =
      m == 0u ? 0u : select_set_portable(zeros, m - 1u) - (m - 1u);
  return commit_partial36(bf, f, r, front_count, insert_pos, zero_pos,
                          metadata);
}

BCF_FIXED_LEAF mini_insert_result_t bcf36_front_partial_insert_portable(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint32_t front_count, uint64_t metadata) {
  return bcf36_front_partial_insert_portable_impl(
      bf, f, m, r, front_count, metadata);
}

BCF_FIXED_LEAF bcf_err_t bcf36_base_insert_key_portable(bcf_filter_t *bf,
                                                         uint64_t key) {
  uint32_t f, m, r;
  decode_base_key(bf, key, BCF36_M, BCF36_REM_BITS, &f, &m, &r);
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF36_BUCKET_BYTES;
  uint64_t metadata;
  memcpy(&metadata, bucket, sizeof(metadata));
  metadata = word_from_le(metadata);
  const uint32_t count = (uint32_t)__builtin_popcountll(metadata);
  if (count >= BCF36_FRONT_CAPACITY)
    return bcf36_base_insert_full_continuation(bf, f, m, r, count, metadata);
  (void)bcf36_front_partial_insert_portable_impl(bf, f, m, r, count,
                                                  metadata);
  return BCF_OK;
}

static inline bool commit_partial_delete36(
    bcf_filter_t *bf, uint32_t f, uint32_t r, uint32_t front_count,
    uint32_t start, uint32_t end, uint32_t zero_pos, uint64_t metadata) {
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF36_BUCKET_BYTES;
  uint8_t *payload = bucket + BCF36_META_BITS / 8u;
  uint32_t found = start;
  while (found < end) {
    const uint32_t value = (uint32_t)payload[(size_t)found * 2u] |
                           ((uint32_t)payload[(size_t)found * 2u + 1u] << 8u);
    if (value == r)
      break;
    ++found;
  }
  if (found == end)
    return false;
  memmove(payload + (size_t)found * 2u,
          payload + (size_t)(found + 1u) * 2u,
          (size_t)(front_count - found - 1u) * 2u);
  assert(zero_pos > 0u && zero_pos <= 62u);
  const uint64_t lower =
      (UINT64_C(1) << (zero_pos - 1u)) - UINT64_C(1);
  const uint64_t upper = (metadata >> zero_pos) << (zero_pos - 1u);
  metadata = (metadata & lower) | upper;
  store_le(bucket, metadata, 8u);
  return true;
}

static inline bool commit_partial_delete53(
    bcf_filter_t *bf, uint32_t f, uint32_t r, uint32_t front_count,
    uint32_t start, uint32_t end, uint32_t zero_pos, uint64_t metadata_lo,
    uint64_t metadata_hi) {
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF53_BUCKET_BYTES;
  uint8_t *payload = bucket + BCF53_META_BITS / 8u;
  uint32_t found = start;
  while (found < end && payload[found] != (uint8_t)r)
    ++found;
  if (found == end)
    return false;
  memmove(payload + found, payload + found + 1u,
          front_count - found - 1u);
  assert(zero_pos > 0u && zero_pos <= BCF53_META_BITS);
  if (zero_pos <= 64u) {
    const uint64_t lower =
        zero_pos == 1u
            ? 0u
            : (UINT64_C(1) << (zero_pos - 1u)) - UINT64_C(1);
    const uint64_t upper =
        zero_pos == 64u
            ? 0u
            : (metadata_lo >> zero_pos) << (zero_pos - 1u);
    metadata_lo =
        (metadata_lo & lower) | upper | ((metadata_hi & 1u) << 63u);
    metadata_hi >>= 1u;
  } else {
    const uint32_t high_pos = zero_pos - 64u;
    const uint64_t lower =
        high_pos == 1u
            ? 0u
            : (UINT64_C(1) << (high_pos - 1u)) - UINT64_C(1);
    const uint64_t upper =
        high_pos == 40u
            ? 0u
            : (metadata_hi >> high_pos) << (high_pos - 1u);
    metadata_hi = (metadata_hi & lower) | upper;
  }
  store_le(bucket, metadata_lo, 8u);
  store_le40(bucket + 8u, metadata_hi);
  return true;
}

static inline __attribute__((always_inline)) bool
bcf53_front_partial_delete_portable_impl(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint32_t front_count, uint64_t metadata_lo, uint64_t metadata_hi) {
  assert(bf != NULL && f < bf->num_front_buckets && m < BCF53_M);
  assert(front_count < BCF53_FRONT_CAPACITY);
  const uint64_t zeros_lo = ~metadata_lo;
  const uint64_t zeros_hi =
      ~metadata_hi & ((UINT64_C(1) << 40u) - UINT64_C(1));
  const uint32_t zero_pos =
      select_zero_portable(zeros_lo, zeros_hi, m);
  const uint32_t start =
      m == 0u ? 0u
              : select_zero_portable(zeros_lo, zeros_hi, m - 1u) -
                    (m - 1u);
  const uint32_t end = zero_pos - m;
  return commit_partial_delete53(bf, f, r, front_count, start, end, zero_pos,
                                 metadata_lo, metadata_hi);
}

BCF_FIXED_LEAF bcf_err_t bcf53_base_delete_key_portable(bcf_filter_t *bf,
                                                         uint64_t key) {
  uint32_t f, m, r;
  decode_base_key(bf, key, BCF53_M, BCF53_REM_BITS, &f, &m, &r);
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF53_BUCKET_BYTES;
  uint64_t metadata_lo;
  memcpy(&metadata_lo, bucket, sizeof(metadata_lo));
  metadata_lo = word_from_le(metadata_lo);
  const uint64_t metadata_hi = load_le40(bucket + 8u);
  const uint32_t count =
      (uint32_t)(__builtin_popcountll(metadata_lo) +
                 __builtin_popcountll(metadata_hi));
  if (count >= BCF53_FRONT_CAPACITY)
    return bcf53_base_delete_full_continuation(bf, f, m, r, metadata_lo,
                                                metadata_hi);
  return bcf53_front_partial_delete_portable_impl(
             bf, f, m, r, count, metadata_lo, metadata_hi)
             ? BCF_OK
             : BCF_ERR_NOT_FOUND;
}

static inline __attribute__((always_inline)) bool
bcf36_front_partial_delete_portable_impl(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint32_t front_count, uint64_t metadata) {
  assert(bf != NULL && f < bf->num_front_buckets && m < BCF36_M);
  assert(front_count < BCF36_FRONT_CAPACITY);
  const uint64_t zeros = ~metadata;
  const uint32_t zero_pos = select_set_portable(zeros, m);
  const uint32_t start =
      m == 0u ? 0u : select_set_portable(zeros, m - 1u) - (m - 1u);
  const uint32_t end = zero_pos - m;
  return commit_partial_delete36(bf, f, r, front_count, start, end, zero_pos,
                                 metadata);
}

BCF_FIXED_LEAF bool bcf36_front_partial_delete_portable(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint32_t front_count, uint64_t metadata) {
  return bcf36_front_partial_delete_portable_impl(
      bf, f, m, r, front_count, metadata);
}

BCF_FIXED_LEAF bcf_err_t bcf36_base_delete_key_portable(bcf_filter_t *bf,
                                                         uint64_t key) {
  uint32_t f, m, r;
  decode_base_key(bf, key, BCF36_M, BCF36_REM_BITS, &f, &m, &r);
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF36_BUCKET_BYTES;
  uint64_t metadata;
  memcpy(&metadata, bucket, sizeof(metadata));
  metadata = word_from_le(metadata);
  const uint32_t count = (uint32_t)__builtin_popcountll(metadata);
  if (count >= BCF36_FRONT_CAPACITY)
    return bcf36_base_delete_full_continuation(bf, f, m, r, count, metadata);
  return bcf36_front_partial_delete_portable_impl(
             bf, f, m, r, count, metadata)
             ? BCF_OK
             : BCF_ERR_NOT_FOUND;
}

#if defined(__x86_64__) && defined(__GNUC__) && !defined(BCF_NO_BMI2)
#include <immintrin.h>
#include "bcf_fixed_select.h"

static inline __attribute__((target("bmi2"), always_inline)) uint64_t
fixed_insert_metadata_pdep64(uint64_t metadata, uint32_t position) {
  assert(position < 64u);
  const uint64_t inserted = UINT64_C(1) << position;
  return _pdep_u64(metadata, ~inserted) | inserted;
}

#ifdef DRAUGR_BCF_TESTING
__attribute__((target("bmi2"))) uint64_t
bcf_test_fixed_insert_metadata_pdep64(uint64_t metadata, uint32_t position) {
  return fixed_insert_metadata_pdep64(metadata, position);
}
#endif

#if defined(DRAUGR_BCF_AVX2)
static const uint8_t bcf_line_byte_indices[64]
    __attribute__((aligned(32))) = {
        0u,  1u,  2u,  3u,  4u,  5u,  6u,  7u,  8u,  9u,  10u, 11u, 12u,
        13u, 14u, 15u, 16u, 17u, 18u, 19u, 20u, 21u, 22u, 23u, 24u, 25u,
        26u, 27u, 28u, 29u, 30u, 31u, 32u, 33u, 34u, 35u, 36u, 37u, 38u,
        39u, 40u, 41u, 42u, 43u, 44u, 45u, 46u, 47u, 48u, 49u, 50u, 51u,
        52u, 53u, 54u, 55u, 56u, 57u, 58u, 59u, 60u, 61u, 62u, 63u};

/* AVX2 has no whole-vector byte permutation, so shift four 128-bit pieces
 * across their boundaries and blend the affected suffix as two 256-bit
 * halves.  A paired PMU screen at the certified high-load states reduced
 * partial-front insertion cycles by 33% (BCF53) and 49% (BCF36), and deletion
 * cycles by 23% and 25%, versus the scalar short-memmove leaves. */
#define BCF_DEFINE_AVX2_SUFFIX_SHIFT(suffix_, width_)                       \
  static inline __attribute__((target("avx2"), always_inline)) void        \
      bcf_payload_insert_avx2_##suffix_(uint8_t bucket[64],                 \
                                        uint32_t pivot) {                  \
    const __m256i image0 = _mm256_loadu_si256((const __m256i_u *)bucket);   \
    const __m256i image1 =                                                   \
        _mm256_loadu_si256((const __m256i_u *)(bucket + 32u));              \
    const __m128i c0 = _mm256_castsi256_si128(image0);                      \
    const __m128i c1 = _mm256_extracti128_si256(image0, 1);                 \
    const __m128i c2 = _mm256_castsi256_si128(image1);                      \
    const __m128i c3 = _mm256_extracti128_si256(image1, 1);                 \
    const __m128i s0 = _mm_slli_si128(c0, width_);                          \
    const __m128i s1 = _mm_alignr_epi8(c1, c0, 16 - (width_));              \
    const __m128i s2 = _mm_alignr_epi8(c2, c1, 16 - (width_));              \
    const __m128i s3 = _mm_alignr_epi8(c3, c2, 16 - (width_));              \
    const __m256i shifted0 = _mm256_inserti128_si256(                       \
        _mm256_castsi128_si256(s0), s1, 1);                                \
    const __m256i shifted1 = _mm256_inserti128_si256(                       \
        _mm256_castsi128_si256(s2), s3, 1);                                \
    const __m256i pivot_vector =                                            \
        _mm256_set1_epi8((char)((uint8_t)pivot - UINT8_C(1)));              \
    const __m256i mask0 = _mm256_cmpgt_epi8(                               \
        _mm256_load_si256(                                                  \
            (const __m256i *)(const void *)bcf_line_byte_indices),          \
        pivot_vector);                                                      \
    const __m256i mask1 = _mm256_cmpgt_epi8(                               \
        _mm256_load_si256((const __m256i *)(const void *)(                  \
            bcf_line_byte_indices + 32u)),                                  \
        pivot_vector);                                                      \
    _mm256_storeu_si256((__m256i_u *)bucket,                                \
                        _mm256_blendv_epi8(image0, shifted0, mask0));       \
    _mm256_storeu_si256((__m256i_u *)(bucket + 32u),                        \
                        _mm256_blendv_epi8(image1, shifted1, mask1));       \
  }                                                                         \
  static inline __attribute__((target("avx2"), always_inline)) void        \
      bcf_payload_delete_image_avx2_##suffix_(                            \
          uint8_t bucket[64], uint32_t pivot, __m256i image0,               \
          __m256i image1) {                                                 \
    const __m128i c0 = _mm256_castsi256_si128(image0);                      \
    const __m128i c1 = _mm256_extracti128_si256(image0, 1);                 \
    const __m128i c2 = _mm256_castsi256_si128(image1);                      \
    const __m128i c3 = _mm256_extracti128_si256(image1, 1);                 \
    const __m128i s0 = _mm_alignr_epi8(c1, c0, width_);                     \
    const __m128i s1 = _mm_alignr_epi8(c2, c1, width_);                     \
    const __m128i s2 = _mm_alignr_epi8(c3, c2, width_);                     \
    const __m128i s3 = _mm_srli_si128(c3, width_);                          \
    const __m256i shifted0 = _mm256_inserti128_si256(                       \
        _mm256_castsi128_si256(s0), s1, 1);                                \
    const __m256i shifted1 = _mm256_inserti128_si256(                       \
        _mm256_castsi128_si256(s2), s3, 1);                                \
    const __m256i pivot_vector =                                            \
        _mm256_set1_epi8((char)((uint8_t)pivot - UINT8_C(1)));              \
    const __m256i mask0 = _mm256_cmpgt_epi8(                               \
        _mm256_load_si256(                                                  \
            (const __m256i *)(const void *)bcf_line_byte_indices),          \
        pivot_vector);                                                      \
    const __m256i mask1 = _mm256_cmpgt_epi8(                               \
        _mm256_load_si256((const __m256i *)(const void *)(                  \
            bcf_line_byte_indices + 32u)),                                  \
        pivot_vector);                                                      \
    _mm256_storeu_si256((__m256i_u *)bucket,                                \
                        _mm256_blendv_epi8(image0, shifted0, mask0));       \
    _mm256_storeu_si256((__m256i_u *)(bucket + 32u),                        \
                        _mm256_blendv_epi8(image1, shifted1, mask1));       \
  }

BCF_DEFINE_AVX2_SUFFIX_SHIFT(byte, 1)
BCF_DEFINE_AVX2_SUFFIX_SHIFT(word, 2)
#undef BCF_DEFINE_AVX2_SUFFIX_SHIFT

static inline __attribute__((target("avx2,bmi2"), always_inline))
    mini_insert_result_t
    commit_partial53_avx2(bcf_filter_t *bf, uint32_t f, uint32_t r,
                          uint32_t insert_pos, uint32_t insert_bit_pos, uint64_t lo,
                          uint64_t hi) {
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF53_BUCKET_BYTES;
  const uint32_t pivot = BCF53_META_BITS / 8u + insert_pos;
  bcf_payload_insert_avx2_byte(bucket, pivot);
  bucket[pivot] = (uint8_t)r;
  if (insert_bit_pos < 64u) {
    const uint64_t lower =
        (UINT64_C(1) << insert_bit_pos) - UINT64_C(1);
    hi = ((hi << 1u) | (lo >> 63u)) &
         ((UINT64_C(1) << 40u) - UINT64_C(1));
    lo = (lo & lower) | (UINT64_C(1) << insert_bit_pos) |
         ((lo & ~lower) << 1u);
  } else {
    const uint32_t high_pos = insert_bit_pos - 64u;
    const uint64_t lower = high_pos == 0u
                               ? 0u
                               : (UINT64_C(1) << high_pos) - UINT64_C(1);
    hi = (hi & lower) | (UINT64_C(1) << high_pos) |
         ((hi & ~lower) << 1u);
    hi &= (UINT64_C(1) << 40u) - UINT64_C(1);
  }
  store_le(bucket, lo, 8u);
  store_le40(bucket + 8u, hi);
  return (mini_insert_result_t){.evict_m = -1, .evict_r = 0u};
}

static inline __attribute__((target("avx2,bmi2"), always_inline))
    mini_insert_result_t
    commit_partial36_avx2(bcf_filter_t *bf, uint32_t f, uint32_t r,
                          uint32_t insert_pos, uint32_t insert_bit_pos,
                          uint64_t metadata) {
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF36_BUCKET_BYTES;
  const uint32_t pivot = BCF36_META_BITS / 8u + insert_pos * 2u;
  bcf_payload_insert_avx2_word(bucket, pivot);
  bucket[pivot] = (uint8_t)r;
  bucket[pivot + 1u] = (uint8_t)(r >> 8u);
  /* The same local deposit used by AVX-512 saved about 6% complete-fill
   * cycles in twenty paired AMD 9600X PMU trials. Underfull BCF36 fronts
   * bound the chosen unary-run position by 35 + 27 = 62. */
  assert(insert_bit_pos < 64u);
  metadata = fixed_insert_metadata_pdep64(metadata, insert_bit_pos);
  store_le(bucket, metadata, 8u);
  return (mini_insert_result_t){.evict_m = -1, .evict_r = 0u};
}

/* Reuse the suffix mover's images to discover the first in-run match. Two
 * uint32 movemasks form one byte-coordinate mask without sign extension.
 * Twenty paired AMD 9600X PMU trials saved 26%/16% complete-delete cycles
 * for BCF53/36, but only about 5% in dense windows and 2% in churn. */
static inline __attribute__((target("avx2,bmi2"), always_inline)) bool
commit_partial_delete53_avx2(bcf_filter_t *bf, uint32_t f, uint32_t r,
                             uint32_t start, uint32_t end,
                             uint32_t zero_pos, uint64_t metadata_lo,
                             uint64_t metadata_hi) {
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF53_BUCKET_BYTES;
  if (start == end)
    return false;
  const __m256i image0 = _mm256_loadu_si256((const __m256i_u *)bucket);
  const __m256i image1 =
      _mm256_loadu_si256((const __m256i_u *)(bucket + 32u));
  const __m256i needle = _mm256_set1_epi8((char)r);
  const uint64_t equal =
      (uint64_t)(uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(image0, needle)) |
      ((uint64_t)(uint32_t)_mm256_movemask_epi8(
          _mm256_cmpeq_epi8(image1, needle)) << 32u);
  const uint64_t eligible = (UINT64_C(1) << (13u + end)) -
                            (UINT64_C(1) << (13u + start));
  const uint64_t matches = equal & eligible;
  if (matches == 0u)
    return false;
  const uint32_t found = (uint32_t)__builtin_ctzll(matches) - 13u;
  bcf_payload_delete_image_avx2_byte(
      bucket, BCF53_META_BITS / 8u + found, image0, image1);
  assert(zero_pos > 0u && zero_pos <= BCF53_META_BITS);
  if (zero_pos <= 64u) {
    const uint64_t lower =
        zero_pos == 1u
            ? 0u
            : (UINT64_C(1) << (zero_pos - 1u)) - UINT64_C(1);
    const uint64_t upper =
        zero_pos == 64u
            ? 0u
            : (metadata_lo >> zero_pos) << (zero_pos - 1u);
    metadata_lo =
        (metadata_lo & lower) | upper | ((metadata_hi & 1u) << 63u);
    metadata_hi >>= 1u;
  } else {
    const uint32_t high_pos = zero_pos - 64u;
    const uint64_t lower =
        high_pos == 1u
            ? 0u
            : (UINT64_C(1) << (high_pos - 1u)) - UINT64_C(1);
    const uint64_t upper =
        high_pos == 40u
            ? 0u
            : (metadata_hi >> high_pos) << (high_pos - 1u);
    metadata_hi = (metadata_hi & lower) | upper;
  }
  store_le(bucket, metadata_lo, 8u);
  store_le40(bucket + 8u, metadata_hi);
  return true;
}

static inline __attribute__((target("avx2,bmi2"), always_inline)) bool
commit_partial_delete36_avx2(bcf_filter_t *bf, uint32_t f, uint32_t r,
                             uint32_t start, uint32_t end,
                             uint32_t zero_pos, uint64_t metadata) {
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF36_BUCKET_BYTES;
  /* Removing this empty-run gate, even with earlier image comparisons, cost
   * about 25% sparse negative-delete cycles in paired AMD 9600X trials.
   * Fewer branches did not compensate for the extra comparisons. */
  if (start == end)
    return false;
  const __m256i image0 = _mm256_loadu_si256((const __m256i_u *)bucket);
  const __m256i image1 =
      _mm256_loadu_si256((const __m256i_u *)(bucket + 32u));
  const __m256i needle = _mm256_set1_epi16((short)r);
  const uint64_t equal =
      (uint64_t)(uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi16(image0, needle)) |
      ((uint64_t)(uint32_t)_mm256_movemask_epi8(
          _mm256_cmpeq_epi16(image1, needle)) << 32u);
  const uint64_t eligible = (UINT64_C(1) << (8u + end * 2u)) -
                            (UINT64_C(1) << (8u + start * 2u));
  const uint64_t matches = equal & eligible;
  if (matches == 0u)
    return false;
  /* Every matching word contributes two byte bits. Eligibility selects only
   * complete in-run words, so CTZ names the low byte of the first copy. */
  const uint32_t found = ((uint32_t)__builtin_ctzll(matches) - 8u) / 2u;
  bcf_payload_delete_image_avx2_word(
      bucket, BCF36_META_BITS / 8u + found * 2u, image0, image1);
  assert(zero_pos > 0u && zero_pos <= 62u);
  /* Remove the run's last unary one, irrespective of the matched payload
   * index: all ones in that run encode the same count. On AMD 9600X this
   * PEXT edit saved about 2.3% complete-deletion cycles; dense windows were
   * neutral. Carrying the separator bit instead of its position left
   * instructions unchanged and gave no dependable additional cycle gain.
   * BMI2 is already required by this leaf. */
  const uint64_t removed = UINT64_C(1) << (zero_pos - 1u);
  store_le(bucket, _pext_u64(metadata, ~removed), 8u);
  return true;
}
#endif

#if defined(DRAUGR_BCF_AVX512)
#ifdef DRAUGR_BCF_TESTING
static uint64_t bcf53_vbmi_promotion_calls;

void bcf_test_bcf53_vbmi_promotion_calls_reset(void) {
  __atomic_store_n(&bcf53_vbmi_promotion_calls, 0u, __ATOMIC_RELAXED);
}

uint64_t bcf_test_bcf53_vbmi_promotion_calls_get(void) {
  return __atomic_load_n(&bcf53_vbmi_promotion_calls, __ATOMIC_RELAXED);
}
#endif

static uint8_t bcf53_insert_shuffle[BCF53_FRONT_CAPACITY][64]
    __attribute__((aligned(64)));
static uint8_t bcf53_delete_shuffle[BCF53_FRONT_CAPACITY][64]
    __attribute__((aligned(64)));
/* BCF53's split unary image is deleted as one 128-bit value. These masks
 * preserve bits below the removed one while the complementary suffix comes
 * from a fixed one-bit shift. A paired AMD 9600X PMU run reduced complete
 * AVX-512 deletion cycles about 2.9% and branches about 14%. */
/* Keep both insertion masks in one half-cache-line row. Separator indexing
 * avoids the deletion decrement introduced by the initial position-indexed
 * trial. Paired AMD 9600X trials saved about 1% fill cycles, with about 0.3%
 * more complete-delete cycles. Row zero is unused; preparation sets all lanes.
 * These SIMD edits are BCF53-only: T needs atomic lock-byte access, while X
 * edits streams whose boundaries depend on the count and retained lengths. */
static struct {
  uint64_t lower[2];
  uint64_t inserted[2];
} bcf53_metadata_edit[BCF53_META_BITS + 1u] __attribute__((aligned(32)));
_Static_assert(sizeof(bcf53_metadata_edit[0]) == 32u,
               "metadata mask pair must occupy one 32-byte row");
static uint16_t bcf36_insert_shuffle[BCF36_FRONT_CAPACITY][32]
    __attribute__((aligned(64)));
static uint16_t bcf36_delete_shuffle[BCF36_FRONT_CAPACITY][32]
    __attribute__((aligned(64)));



/* The production dispatch winner builds these tables before its READY release
 * store publishes the AVX-512 leaves. Test/benchmark dispatch overrides have
 * the same external-quiescence precondition as the rest of the dispatch table.
 * Keeping the tables generated avoids ten KiB of opaque constant initializers
 * while leaving point operations with the reference-style single index load. */
void bcf_fixed_hot_prepare_avx512(void) {
  memset(&bcf53_metadata_edit[0], 0, sizeof(bcf53_metadata_edit[0]));
  for (uint32_t position = 0u; position < BCF53_META_BITS; ++position) {
    const uint32_t row = position + 1u;
    bcf53_metadata_edit[row].lower[0] =
        position >= 64u
            ? UINT64_MAX
            : position == 0u ? 0u
                             : (UINT64_C(1) << position) - UINT64_C(1);
    bcf53_metadata_edit[row].lower[1] =
        position <= 64u
            ? 0u
            : (UINT64_C(1) << (position - 64u)) - UINT64_C(1);
    bcf53_metadata_edit[row].inserted[0] =
        position < 64u ? UINT64_C(1) << position : 0u;
    bcf53_metadata_edit[row].inserted[1] =
        position >= 64u ? UINT64_C(1) << (position - 64u) : 0u;
  }
  for (uint32_t position = 0u; position < BCF53_FRONT_CAPACITY; ++position) {
    const uint32_t pivot = BCF53_META_BITS / 8u + position;
    for (uint32_t lane = 0u; lane < 64u; ++lane) {
      bcf53_insert_shuffle[position][lane] =
          (uint8_t)fixed_insert53_shuffle_lane(position, lane);
      bcf53_delete_shuffle[position][lane] =
          (uint8_t)(lane < pivot ? lane : lane + 1u);
    }
  }
  const uint32_t word_offset = BCF36_META_BITS / 16u;
  for (uint32_t position = 0u; position < BCF36_FRONT_CAPACITY; ++position) {
    const uint32_t pivot = word_offset + position;
    for (uint32_t lane = 0u; lane < 32u; ++lane) {
      bcf36_insert_shuffle[position][lane] =
          (uint16_t)(lane < pivot ? lane : lane == pivot ? 0u : lane - 1u);
      bcf36_delete_shuffle[position][lane] =
          (uint16_t)(lane < pivot ? lane : lane + 1u);
    }
  }
}

/* The insertion shuffle moves each payload lane one place to the
 * right from pos onwards. Stop the store at the last maximum so later
 * terminal copies and the separately edited metadata stay in place. */
__attribute__((target("avx512f,avx512bw,avx512vbmi")))
void bcf53_replace_insert_avx512(uint8_t *bucket, uint32_t pos,
                                 uint32_t victim, uint32_t r) {
  assert(pos <= victim && victim < BCF53_FRONT_CAPACITY);
  const __m512i image = _mm512_loadu_si512(bucket);
  const __m512i idx = _mm512_load_si512(bcf53_insert_shuffle[pos]);
  const __m512i edit = _mm512_permutex2var_epi8(
      image, idx, _mm512_set1_epi8((char)r));
  const __mmask64 mask = (UINT64_MAX >> (BCF53_FRONT_CAPACITY - 1u - victim))
                         & (UINT64_MAX << (13u + pos));
  _mm512_mask_storeu_epi8(bucket, mask, edit);
}

__attribute__((target("avx512f,avx512bw")))
void bcf36_replace_insert_avx512(uint8_t *bucket, uint32_t pos,
                                 uint32_t victim, uint32_t r) {
  assert(pos <= victim && victim < BCF36_FRONT_CAPACITY);
  const __m512i image = _mm512_loadu_si512(bucket);
  const __m512i idx = _mm512_load_si512(bcf36_insert_shuffle[pos]);
  /* Only the new slot selects lane zero. The mask excludes the header. */
  const __m512i edit = _mm512_permutexvar_epi16(
      idx, _mm512_mask_set1_epi16(image, 1, (short)r));
  const __mmask32 mask = (UINT32_MAX >> (BCF36_FRONT_CAPACITY - 1u - victim))
                         & (UINT32_MAX << (4u + pos));
  _mm512_mask_storeu_epi16(bucket, mask, edit);
}

static inline __attribute__((target("avx512f,avx512bw,avx512vbmi"),
                            always_inline)) __m128i
bcf53_payload_insert_avx512(uint8_t bucket[BCF53_BUCKET_BYTES],
                            uint32_t insert_pos, uint8_t remainder,
                            __m512i image) {
  /* Inject from a second source rather than borrowing a metadata lane. The
   * broadcast is independent of the original image, which promotion also
   * leaves intact. Paired AMD 9600X trials saved about 1.1% fill and 1.2%
   * churn cycles; the corresponding word-profile experiment was neutral. */
  const __m512i indices = _mm512_load_si512(
      (const void *)bcf53_insert_shuffle[insert_pos]);
  /* A VBMI2 merge-masked expansion matched every output byte, but cost
   * 3--5% more complete-fill cycles in AMD 9600X trials. Deriving its hole
   * directly from the selected separator did not rescue it; keep the shuffle. */
  const __m128i metadata = _mm512_castsi512_si128(image);
  const __m512i value = _mm512_set1_epi8((char)remainder);
  image = _mm512_permutex2var_epi8(image, indices, value);
  /* Payload-only stores helped only with masked metadata publication in AMD
   * 9600X trials; that linked combination failed an AVX2 neighbor gate. */
  _mm512_store_si512((void *)bucket, image);
  return metadata;
}

static inline __attribute__((target("avx512f,avx512bw,avx512vbmi"),
                            always_inline)) void
bcf53_payload_delete_selected_avx512(
    uint8_t bucket[BCF53_BUCKET_BYTES], __m512i image, uint64_t first) {
  /* The caller has already selected a live matching payload lane. General
   * callers still filter their equality/run masks before using this writer. */
  /* Reuse the caller's original line for exact-match selection, permutation
   * and the metadata edit. Replacing a separate scalar run walk with this
   * image search saved about 20% complete-delete cycles on AMD 9600X.
   * Unmasking equality alone did not improve cycles in an earlier experiment;
   * the caller now overlaps the load/comparison with delimiter selection. */
  assert(first >= (UINT64_C(1) << 13u) &&
         (first & (first - 1u)) == 0u);
  /* Index-free VBMI2 byte compression preserved this complete image but
   * raised churn cycles about 6.5% in paired AMD 9600X trials. A fixed byte
   * rotation with the exact first-match suffix mask instead saved about
   * 1.8% complete-delete and 2.4% churn cycles, without a new ISA. Row zero
   * preserves the existing wrapped final inactive byte. Unmasked rotation
   * plus a suffix-only store gave no useful delete/churn gain in AMD 9600X
   * PMU screens, including an early-rotation rescue; keep the merging move.
   * Two 256-bit shifts with cross-half carry also preserved the full image,
   * but added about 3% instructions and 1.6% complete-delete cycles in a
   * five-pair AMD 9600X screen. Earlier source preparation did not move the
   * carry chain ahead of the match branch in the generated code. */
  const __mmask64 suffix = (__mmask64)(UINT64_C(0) - first);
  const __m512i indices = _mm512_load_si512(
      (const void *)bcf53_delete_shuffle[0]);
  _mm512_store_si512((void *)bucket,
                     _mm512_mask_permutexvar_epi8(image, suffix, indices, image));
}

__attribute__((target("avx512f,avx512bw,avx512vbmi"))) BCF_FIXED_LEAF void
bcf53_front_replace_payload_avx512(bcf_filter_t *bf, uint32_t f,
                                   uint32_t removed_index,
                                   uint32_t insert_index,
                                   uint32_t promoted_remainder) {
#ifdef DRAUGR_BCF_TESTING
  __atomic_fetch_add(&bcf53_vbmi_promotion_calls, 1u, __ATOMIC_RELAXED);
#endif
  /* Promotion needs both a deletion and insertion in one full payload. Two
   * indexed permutations reuse one line image and preserve its metadata lanes
   * before the common unary transfer. Paired PMU trials reduced complete
   * AVX-512 deletion cycles 1.4--2.0% and branch misses about 4.6%; the
   * ordinary scalar path remains the fall-through for other backends.
   * Folding the 104-bit unary transfer into this image saved 2.8% dense-
   * window cycles but only 0.5% complete-delete cycles on AMD 9600X; retain
   * the simpler separate transfer. */
  assert(bf != NULL && f < bf->num_front_buckets);
  assert(removed_index < BCF53_FRONT_CAPACITY &&
         insert_index < BCF53_FRONT_CAPACITY);
  uint8_t *bucket =
      bf->front_buckets + (size_t)f * BCF53_BUCKET_BYTES;
  const __m512i original = _mm512_load_si512((const void *)bucket);
  const __m512i delete_indices = _mm512_load_si512(
      (const void *)bcf53_delete_shuffle[removed_index]);
  __m512i image = _mm512_permutexvar_epi8(delete_indices, original);
  const __m512i value = _mm512_set1_epi8((char)(uint8_t)promoted_remainder);
  const __m512i insert_indices = _mm512_load_si512(
      (const void *)bcf53_insert_shuffle[insert_index]);
  image = _mm512_permutex2var_epi8(image, insert_indices, value);
  _mm512_store_si512((void *)bucket, image);
}

__attribute__((target("avx512f,avx512bw"))) BCF_FIXED_LEAF void
bcf36_front_replace_payload_avx512(bcf_filter_t *bf, uint32_t f,
                                   uint32_t removed_index,
                                   uint32_t insert_index,
                                   uint32_t promoted_remainder) {
  /* The full-front transaction already selected both positions and needs no
   * further search. Reusing one line image for indexed delete and insert
   * permutations reduced promotion-window cycles about 6.5% and complete
   * high-load emptying cycles about 1.8% on AMD 9600X. */
  assert(bf != NULL && f < bf->num_front_buckets);
  assert(removed_index < BCF36_FRONT_CAPACITY &&
         insert_index < BCF36_FRONT_CAPACITY);
  uint8_t *bucket =
      bf->front_buckets + (size_t)f * BCF36_BUCKET_BYTES;
  const __m512i original = _mm512_load_si512((const void *)bucket);
  const __m512i delete_indices = _mm512_load_si512(
      (const void *)bcf36_delete_shuffle[removed_index]);
  __m512i image = _mm512_permutexvar_epi16(delete_indices, original);
  image = _mm512_mask_set1_epi16(image, UINT32_C(1),
                                 (short)(uint16_t)promoted_remainder);
  const __m512i insert_indices = _mm512_load_si512(
      (const void *)bcf36_insert_shuffle[insert_index]);
  image = _mm512_permutexvar_epi16(insert_indices, image);
  /* The insertion permutation borrows lane zero. Restore the four metadata
   * lanes before the existing unary transfer publishes the group change.
   * Payload-only masked stores removed this restoration, but their initial
   * churn gain did not survive the final paired-build confirmation. */
  image = _mm512_mask_mov_epi16(image, UINT32_C(0x0f), original);
  _mm512_store_si512((void *)bucket, image);
}

__attribute__((target("avx512f,avx512bw"))) BCF_FIXED_LEAF void
bcf36_back_remove_payload_avx512(bcf_filter_t *bf, uint32_t b,
                                 uint32_t removed_index) {
  /* Promotion preflight has selected this exact packed record. Twenty-bit
   * records start on bytes or half-bytes: blend that boundary directly from
   * the loaded images instead of rebuilding a partial word with scalar loads.
   * Twenty paired AMD 9600X PMU trials saved about 3.5% dense-delete cycles
   * and 1--1.5% complete-delete/churn cycles. A preservation table and fused
   * unary commit previously gave no reliable complete-delete improvement.
   * A suffix-only store removed the prefix blend, but its initial churn gain
   * also disappeared in the final paired-build confirmation. */
  assert(bf != NULL && b < bf->num_back_buckets);
  assert(removed_index < BCF36_BACK_CAPACITY);
  uint8_t *bucket =
      bf->back_buckets + (size_t)b * BCF36_BUCKET_BYTES;
  const __m512i original = _mm512_load_si512((const void *)bucket);
  const __m512i next =
      _mm512_alignr_epi64(_mm512_setzero_si512(), original, 1);
  const __m512i shifted =
      _mm512_or_si512(_mm512_srli_epi64(original, BCF36_COMBINED_REM_BITS),
                      _mm512_slli_epi64(
                          next, 64u - BCF36_COMBINED_REM_BITS));
  const uint32_t destination_bit =
      64u + removed_index * BCF36_COMBINED_REM_BITS;
  const uint32_t byte = destination_bit >> 3u;
  const __mmask64 suffix = fixed_back_delete_byte_suffix(byte);
  __m512i image = _mm512_mask_mov_epi8(original, suffix, shifted);
  const __mmask64 half_byte = fixed_back_delete_half_byte(removed_index, byte);
  const __m512i repaired = _mm512_ternarylogic_epi32(
      original, shifted, _mm512_set1_epi8(0x0f), 0xe4);
  image = _mm512_mask_mov_epi8(image, half_byte, repaired);
  _mm512_store_si512((void *)bucket, image);
}

__attribute__((target("avx512f,avx512bw"))) BCF_FIXED_LEAF void
bcf53_back_remove_payload_avx512(bcf_filter_t *bf, uint32_t b,
                                 uint32_t removed_index) {
  /* The split 88-bit metadata leaves 420 payload bits in this cache line;
   * the same selected-record transform is exact for its packed-12 suffix.
   * A byte/nibble blend retired fewer instructions but raised dense-delete
   * cycles about 18% on AMD 9600X; conditional nibble repair also worsened
   * churn. Keep the scalar boundary reconstruction for this profile. */
  assert(bf != NULL && b < bf->num_back_buckets);
  assert(removed_index < BCF53_BACK_CAPACITY);
  uint8_t *bucket =
      bf->back_buckets + (size_t)b * BCF53_BUCKET_BYTES;
  const __m512i original = _mm512_load_si512((const void *)bucket);
  const __m512i next =
      _mm512_alignr_epi64(_mm512_setzero_si512(), original, 1);
  const __m512i shifted = _mm512_or_si512(
      _mm512_srli_epi64(original, BCF53_REM_BITS + BCF53_CRUMB_BITS),
      _mm512_slli_epi64(next,
                        64u - (BCF53_REM_BITS + BCF53_CRUMB_BITS)));
  const uint32_t destination_bit =
      88u + removed_index * (BCF53_REM_BITS + BCF53_CRUMB_BITS);
  const uint32_t lane = destination_bit >> 6u;
  const uint32_t offset = destination_bit & 63u;
  const __mmask8 suffix_lanes = (__mmask8)(UINT32_C(0xff) << lane);
  __m512i image = _mm512_mask_mov_epi64(original, suffix_lanes, shifted);
  if (offset != 0u) {
    uint64_t original_lane;
    uint64_t shifted_lane;
    memcpy(&original_lane, bucket + (size_t)lane * 8u,
           sizeof(original_lane));
    shifted_lane = original_lane >> (BCF53_REM_BITS + BCF53_CRUMB_BITS);
    if (lane + 1u < 8u) {
      uint64_t following_lane;
      memcpy(&following_lane, bucket + (size_t)(lane + 1u) * 8u,
             sizeof(following_lane));
      shifted_lane |=
          following_lane << (64u - (BCF53_REM_BITS + BCF53_CRUMB_BITS));
    }
    const uint64_t lower = (UINT64_C(1) << offset) - UINT64_C(1);
    const uint64_t preserved_lane =
        (original_lane & lower) | (shifted_lane & ~lower);
    image = _mm512_mask_set1_epi64(image, (__mmask8)(UINT32_C(1) << lane),
                                   (long long)preserved_lane);
  }
  _mm512_store_si512((void *)bucket, image);
}

static inline __attribute__((target("avx512f,avx512bw"), always_inline)) void
bcf36_payload_insert_avx512(uint8_t bucket[BCF36_BUCKET_BYTES],
                            uint32_t insert_pos, uint16_t remainder) {
  /* Two-source injection saved 0.9% fill instructions but no repeatable fill,
   * deletion or churn cycles in paired AMD 9600X trials. Keep this word form. */
  const __m512i indices = _mm512_load_si512(
      (const void *)bcf36_insert_shuffle[insert_pos]);
  __m512i image = _mm512_load_si512((const void *)bucket);
  image = _mm512_mask_set1_epi16(image, UINT32_C(1), (short)remainder);
  image = _mm512_permutexvar_epi16(indices, image);
  _mm512_store_si512((void *)bucket, image);
}

static inline __attribute__((target("avx512f,avx512bw"),
                            always_inline)) bool
bcf36_payload_delete_avx512(uint8_t bucket[BCF36_BUCKET_BYTES], uint16_t r,
                            uint32_t start, uint32_t end,
                            uint32_t *delete_pos) {
  /* As above, fuse exact-match location with the line image required for the
   * permutation. The corresponding BCF36 trials reduced cycles about 17%.
   * A guarded direct-run mask saved a further 2.5% while retaining the
   * required empty-run result. */
  const __m512i image = _mm512_load_si512((const void *)bucket);
  if (start == end)
    return false;
  assert(start < end && end <= BCF36_FRONT_CAPACITY);
  const uint32_t width = end - start;
  const uint32_t run_mask =
      (UINT32_MAX >> (32u - width)) << (4u + start);
  const uint32_t matches =
      (uint32_t)_mm512_mask_cmpeq_epi16_mask(
          (__mmask32)run_mask, image, _mm512_set1_epi16((short)r));
  if (matches == 0u)
    return false;
  *delete_pos = (uint32_t)__builtin_ctz(matches) - 4u;
  const __m512i indices = _mm512_load_si512(
      (const void *)bcf36_delete_shuffle[*delete_pos]);
  _mm512_store_si512((void *)bucket,
                     _mm512_permutexvar_epi16(indices, image));
  return true;
}

static inline __attribute__((target("avx512f,avx512bw,avx512vbmi"),
                            always_inline)) mini_insert_result_t
commit_partial53_prepared_avx512(bcf_filter_t *bf, uint32_t f, uint32_t r,
                               uint32_t insert_pos, uint32_t insert_bit_pos,
                               __m512i image, __m128i metadata,
                               __m128i shifted) {
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF53_BUCKET_BYTES;
  /* Two-source final-image byte permutations were tried for partial insert
   * and delete. They put payload movement behind metadata preparation;
   * paired AMD 9600X fill/delete and window/churn screens did not justify
   * replacing the independently prepared payload mover and metadata store. */
  (void)bcf53_payload_insert_avx512(bucket, insert_pos, (uint8_t)r, image);
  /* A separator-anchored two-word add/subtract removed indexed edit loads,
   * but scalar suffix construction and vector transfers cost about 14% fill
   * and 19% complete-delete cycles in paired AMD 9600X screens. Keep this
   * independent vector edit; complementary payload stores also failed to
   * improve the current metadata-only publication path. */
  /* Treat split BCF53 metadata as one 128-bit unary image. Paired PMU trials
   * on AMD 9600X found this branch-light transform about 4% faster than the
   * scalar low/high cases despite retiring about 2% more instructions.
   * Reusing the original payload-load image saved another 1.7% fill cycles;
   * mask its adjacent payload before shifting the metadata. */
  /* Generating these masks from the raw ending bit removed the indexed loads
   * but introduced a saved-register frame in the linked run-end insertion
   * leaf. Keep the table rather than trading two hot loads for that setup. */
  const __m128i lower = _mm_loadu_si128(
      (const __m128i_u *)bcf53_metadata_edit[insert_bit_pos + 1u].lower);
  const __m128i inserted = _mm_loadu_si128(
      (const __m128i_u *)bcf53_metadata_edit[insert_bit_pos + 1u].inserted);
  /* A two-stage blend saved 1.4% fill instructions on AMD 9600X, but a
   * fresh paired PMU cohort did not confirm a cycle gain. Forcing a separate
   * prefix load also failed its screen; retain this grouping. */
  const __m128i updated = _mm_or_si128(
      inserted,
      _mm_or_si128(_mm_and_si128(metadata, lower),
                   _mm_andnot_si128(lower, shifted)));
  /* Only the low 13 bytes are written; upper cast lanes are disabled. Removing
   * scalar extraction and 8+4+1 stores saved 1--2% complete-delete cycles
   * across paired AMD 9600X trials without requiring AVX-512VL. */
  _mm512_mask_storeu_epi8((void *)bucket, UINT64_C(0x1fff),
                          _mm512_castsi128_si512(updated));
  return (mini_insert_result_t){.evict_m = -1, .evict_r = 0u};
}

#ifdef DRAUGR_BCF_TESTING
static inline __attribute__((target("avx512f,avx512bw,avx512vbmi"),
                            always_inline)) mini_insert_result_t
commit_partial53_avx512(bcf_filter_t *bf, uint32_t f, uint32_t r,
                        uint32_t insert_pos, uint32_t insert_bit_pos,
                        uint64_t lo, uint64_t hi) {
  const __m512i image = _mm512_load_si512(
      (const void *)(bf->front_buckets + (size_t)f * BCF53_BUCKET_BYTES));
  const __m128i metadata = _mm_and_si128(_mm512_castsi512_si128(image),
      _mm_set_epi64x((long long)fixed_delete_metadata_hi_mask(), -1LL));
  const __m128i shifted = _mm_or_si128(_mm_slli_epi64(metadata, 1),
      _mm_unpacklo_epi64(_mm_setzero_si128(), _mm_srli_epi64(metadata, 63)));
  (void)lo;
  (void)hi;
  return commit_partial53_prepared_avx512(
      bf, f, r, insert_pos, insert_bit_pos, image, metadata, shifted);
}
#endif

static inline __attribute__((target("avx512f,avx512bw,bmi2"), always_inline))
    mini_insert_result_t
    commit_partial36_avx512(bcf_filter_t *bf, uint32_t f, uint32_t r,
                            uint32_t insert_pos, uint32_t insert_bit_pos,
                            uint64_t metadata) {
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF36_BUCKET_BYTES;
  bcf36_payload_insert_avx512(bucket, insert_pos, (uint16_t)r);
  /* Deposit the old bits around the inserted one. Twenty paired AMD 9600X
   * PMU trials saved about 3.5% fill and 2% dense-insert cycles. Carrying the
   * selector's one-hot result into this commit added work; rebuild its mask
   * locally. Underfull fronts bound the selected edit position by 62. */
  assert(insert_bit_pos < 64u);
  metadata = fixed_insert_metadata_pdep64(metadata, insert_bit_pos);
  store_le(bucket, metadata, 8u);
  return (mini_insert_result_t){.evict_m = -1, .evict_r = 0u};
}

static inline __attribute__((target("avx512f,avx512bw,avx512vbmi"),
                            always_inline)) bool
commit_partial_delete53_selected_avx512(
    bcf_filter_t *bf, uint32_t f, __m512i image, uint64_t first,
    uint32_t zero_pos) {
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF53_BUCKET_BYTES;
  const __m128i original = _mm512_castsi512_si128(image);
  bcf53_payload_delete_selected_avx512(bucket, image, first);
  assert(zero_pos > 0u && zero_pos <= BCF53_META_BITS);
  /* Reusing the loaded image saved another 1.7% complete-delete cycles in
   * paired AMD 9600X trials. Clear adjacent payload bits before shifting;
   * otherwise payload bit 104 would enter metadata bit 103. Moving the clear
   * after blending, folding it into the suffix, or preparing the raw shift
   * earlier gave no delete/churn cycle win in AMD 9600X PMU screens. */
  const __m128i metadata =
      _mm_and_si128(original, _mm_set_epi64x(
          (long long)fixed_delete_metadata_hi_mask(), -1LL));
  __m128i shifted = _mm_srli_epi64(metadata, 1);
  const __m128i lane_carries = _mm_slli_epi64(metadata, 63);
  shifted = _mm_or_si128(
      shifted, _mm_unpackhi_epi64(lane_carries, _mm_setzero_si128()));
  /* Generating this prefix in registers removed the indexed load but added
   * 2.7% complete-delete instructions without a confirmed cycle gain in
   * twenty paired AMD 9600X trials. Scalar generation was slower; moving
   * vector generation ahead of payload movement did not rescue it. */
  const __m128i lower = _mm_loadu_si128(
      (const __m128i_u *)bcf53_metadata_edit[zero_pos].lower);
  const __m128i updated = _mm_or_si128(
      _mm_and_si128(metadata, lower), _mm_andnot_si128(lower, shifted));
  _mm512_mask_storeu_epi8((void *)bucket, UINT64_C(0x1fff),
                          _mm512_castsi128_si512(updated));
  return true;
}

static inline __attribute__((target("avx512f,avx512bw,avx512vbmi"),
                            always_inline)) bool
commit_partial_delete53_avx512(bcf_filter_t *bf, uint32_t f, __m512i image,
                               uint64_t equal, uint64_t eligible,
                               uint32_t zero_pos) {
  const uint64_t matches = equal & eligible;
  if (matches == 0u)
    return false;
  const uint64_t first = matches & (UINT64_C(0) - matches);
  return commit_partial_delete53_selected_avx512(
      bf, f, image, first, zero_pos);
}

static inline __attribute__((target("avx512f,avx512bw"),
                            always_inline, unused)) bool
commit_partial_delete36_avx512(bcf_filter_t *bf, uint32_t f, uint32_t r,
                               uint32_t start, uint32_t end,
                               uint32_t zero_pos, uint64_t metadata) {
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF36_BUCKET_BYTES;
  uint32_t found;
  if (!bcf36_payload_delete_avx512(bucket, (uint16_t)r, start, end, &found))
    return false;
  assert(zero_pos > 0u);
  const uint64_t lower = zero_pos == 1u
                             ? 0u
                             : (UINT64_C(1) << (zero_pos - 1u)) -
                                   UINT64_C(1);
  const uint64_t upper =
      zero_pos == 64u ? 0u : (metadata >> zero_pos) << (zero_pos - 1u);
  store_le(bucket, (metadata & lower) | upper, 8u);
  return true;
}
#endif

static inline __attribute__((target("bmi2"), always_inline))
    mini_insert_result_t
    bcf53_front_partial_insert_bmi2_impl(
        bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
        uint32_t front_count, uint64_t metadata_lo, uint64_t metadata_hi) {
  assert(bf != NULL && f < bf->num_front_buckets && m < BCF53_M);
  assert(front_count < BCF53_FRONT_CAPACITY);
  const uint64_t zeros_lo = ~metadata_lo;
  const uint64_t zeros_hi =
      ~metadata_hi & ((UINT64_C(1) << 40u) - UINT64_C(1));
  const uint32_t low_count = (uint32_t)__builtin_popcountll(zeros_lo);
  uint32_t previous_zero = 0u;
  uint32_t zero_pos;
  if (m == 0u) {
    zero_pos = (uint32_t)__builtin_ctzll(_pdep_u64(UINT64_C(1), zeros_lo));
  } else if (m < low_count) {
    const uint64_t pair = _pdep_u64(UINT64_C(3) << (m - 1u), zeros_lo);
    previous_zero = (uint32_t)__builtin_ctzll(pair);
    zero_pos = (uint32_t)__builtin_ctzll(pair & (pair - UINT64_C(1)));
  } else if (m > low_count) {
    const uint64_t pair =
        _pdep_u64(UINT64_C(3) << (m - low_count - 1u), zeros_hi);
    previous_zero = 64u + (uint32_t)__builtin_ctzll(pair);
    zero_pos =
        64u + (uint32_t)__builtin_ctzll(pair & (pair - UINT64_C(1)));
  } else {
    previous_zero = (uint32_t)__builtin_ctzll(
        _pdep_u64(UINT64_C(1) << (m - 1u), zeros_lo));
    zero_pos = 64u + (uint32_t)__builtin_ctzll(zeros_hi);
  }
  const uint32_t insert_pos =
      m == 0u ? 0u : previous_zero - (m - 1u);
  return commit_partial(bf, f, r, front_count, insert_pos, zero_pos,
                        metadata_lo, metadata_hi);
}

__attribute__((target("bmi2"))) BCF_FIXED_LEAF mini_insert_result_t
bcf53_front_partial_insert_bmi2(bcf_filter_t *bf, uint32_t f, uint32_t m,
                                uint32_t r, uint32_t front_count,
                                uint64_t metadata_lo, uint64_t metadata_hi) {
  return bcf53_front_partial_insert_bmi2_impl(
      bf, f, m, r, front_count, metadata_lo, metadata_hi);
}

__attribute__((target("bmi2"))) BCF_FIXED_LEAF bcf_err_t
bcf53_base_insert_key_bmi2(bcf_filter_t *bf, uint64_t key) {
  uint32_t f, m, r;
  decode_base_key(bf, key, BCF53_M, BCF53_REM_BITS, &f, &m, &r);
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF53_BUCKET_BYTES;
  uint64_t metadata_lo;
  memcpy(&metadata_lo, bucket, sizeof(metadata_lo));
  metadata_lo = word_from_le(metadata_lo);
  const uint64_t metadata_hi = load_le40(bucket + 8u);
  const uint32_t count =
      (uint32_t)(__builtin_popcountll(metadata_lo) +
                 __builtin_popcountll(metadata_hi));
  if (count >= BCF53_FRONT_CAPACITY)
    return bcf53_base_insert_full_continuation(bf, f, m, r, metadata_lo,
                                                metadata_hi);
  (void)bcf53_front_partial_insert_bmi2_impl(
      bf, f, m, r, count, metadata_lo, metadata_hi);
  return BCF_OK;
}

static inline __attribute__((target("bmi2"), always_inline))
    mini_insert_result_t
    bcf36_front_partial_insert_bmi2_impl(bcf_filter_t *bf, uint32_t f,
                                         uint32_t m, uint32_t r,
                                         uint32_t front_count,
                                         uint64_t metadata) {
  assert(bf != NULL && f < bf->num_front_buckets && m < BCF36_M);
  assert(front_count < BCF36_FRONT_CAPACITY);
  const uint64_t zeros = ~metadata;
  uint32_t previous_zero = 0u;
  uint32_t zero_pos;
  if (m == 0u) {
    zero_pos = (uint32_t)__builtin_ctzll(_pdep_u64(UINT64_C(1), zeros));
  } else {
    const uint64_t pair = _pdep_u64(UINT64_C(3) << (m - 1u), zeros);
    previous_zero = (uint32_t)__builtin_ctzll(pair);
    zero_pos = (uint32_t)__builtin_ctzll(pair & (pair - UINT64_C(1)));
  }
  const uint32_t insert_pos =
      m == 0u ? 0u : previous_zero - (m - 1u);
  return commit_partial36(bf, f, r, front_count, insert_pos, zero_pos,
                          metadata);
}

__attribute__((target("bmi2"))) BCF_FIXED_LEAF mini_insert_result_t
bcf36_front_partial_insert_bmi2(bcf_filter_t *bf, uint32_t f, uint32_t m,
                                uint32_t r, uint32_t front_count,
                                uint64_t metadata) {
  return bcf36_front_partial_insert_bmi2_impl(bf, f, m, r, front_count,
                                               metadata);
}

__attribute__((target("bmi2"))) BCF_FIXED_LEAF bcf_err_t
bcf36_base_insert_key_bmi2(bcf_filter_t *bf, uint64_t key) {
  uint32_t f, m, r;
  decode_base_key(bf, key, BCF36_M, BCF36_REM_BITS, &f, &m, &r);
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF36_BUCKET_BYTES;
  uint64_t metadata;
  memcpy(&metadata, bucket, sizeof(metadata));
  metadata = word_from_le(metadata);
  const uint32_t count = (uint32_t)__builtin_popcountll(metadata);
  if (count >= BCF36_FRONT_CAPACITY)
    return bcf36_base_insert_full_continuation(bf, f, m, r, count, metadata);
  (void)bcf36_front_partial_insert_bmi2_impl(bf, f, m, r, count, metadata);
  return BCF_OK;
}

static inline __attribute__((target("bmi2"), always_inline)) bool
bcf36_front_partial_delete_bmi2_impl(bcf_filter_t *bf, uint32_t f,
                                     uint32_t m, uint32_t r,
                                     uint32_t front_count,
                                     uint64_t metadata) {
  assert(bf != NULL && f < bf->num_front_buckets && m < BCF36_M);
  assert(front_count < BCF36_FRONT_CAPACITY);
  const uint64_t zeros = ~metadata;
  uint32_t previous_zero = 0u;
  uint32_t zero_pos;
  if (m == 0u) {
    zero_pos = (uint32_t)__builtin_ctzll(_pdep_u64(UINT64_C(1), zeros));
  } else {
    const uint64_t pair = _pdep_u64(UINT64_C(3) << (m - 1u), zeros);
    previous_zero = (uint32_t)__builtin_ctzll(pair);
    zero_pos = (uint32_t)__builtin_ctzll(pair & (pair - UINT64_C(1)));
  }
  const uint32_t start =
      m == 0u ? 0u : previous_zero - (m - 1u);
  const uint32_t end = zero_pos - m;
  return commit_partial_delete36(bf, f, r, front_count, start, end, zero_pos,
                                 metadata);
}

static inline __attribute__((target("bmi2"), always_inline)) bool
bcf53_front_partial_delete_bmi2_impl(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint32_t front_count, uint64_t metadata_lo, uint64_t metadata_hi) {
  assert(bf != NULL && f < bf->num_front_buckets && m < BCF53_M);
  assert(front_count < BCF53_FRONT_CAPACITY);
  const uint64_t zeros_lo = ~metadata_lo;
  const uint64_t zeros_hi =
      ~metadata_hi & ((UINT64_C(1) << 40u) - UINT64_C(1));
  const uint32_t low_count = (uint32_t)__builtin_popcountll(zeros_lo);
  uint32_t previous_zero = 0u;
  uint32_t zero_pos;
  if (m == 0u) {
    zero_pos = (uint32_t)__builtin_ctzll(_pdep_u64(UINT64_C(1), zeros_lo));
  } else if (m < low_count) {
    const uint64_t pair = _pdep_u64(UINT64_C(3) << (m - 1u), zeros_lo);
    previous_zero = (uint32_t)__builtin_ctzll(pair);
    zero_pos = (uint32_t)__builtin_ctzll(pair & (pair - UINT64_C(1)));
  } else if (m > low_count) {
    const uint64_t pair =
        _pdep_u64(UINT64_C(3) << (m - low_count - 1u), zeros_hi);
    previous_zero = 64u + (uint32_t)__builtin_ctzll(pair);
    zero_pos =
        64u + (uint32_t)__builtin_ctzll(pair & (pair - UINT64_C(1)));
  } else {
    previous_zero = (uint32_t)__builtin_ctzll(
        _pdep_u64(UINT64_C(1) << (m - 1u), zeros_lo));
    zero_pos = 64u + (uint32_t)__builtin_ctzll(zeros_hi);
  }
  const uint32_t start =
      m == 0u ? 0u : previous_zero - (m - 1u);
  const uint32_t end = zero_pos - m;
  return commit_partial_delete53(bf, f, r, front_count, start, end, zero_pos,
                                 metadata_lo, metadata_hi);
}

__attribute__((target("bmi2"))) BCF_FIXED_LEAF bool
bcf36_front_partial_delete_bmi2(bcf_filter_t *bf, uint32_t f, uint32_t m,
                                uint32_t r, uint32_t front_count,
                                uint64_t metadata) {
  return bcf36_front_partial_delete_bmi2_impl(bf, f, m, r, front_count,
                                               metadata);
}

__attribute__((target("bmi2"))) BCF_FIXED_LEAF bcf_err_t
bcf53_base_delete_key_bmi2(bcf_filter_t *bf, uint64_t key) {
  uint32_t f, m, r;
  decode_base_key(bf, key, BCF53_M, BCF53_REM_BITS, &f, &m, &r);
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF53_BUCKET_BYTES;
  uint64_t metadata_lo;
  memcpy(&metadata_lo, bucket, sizeof(metadata_lo));
  metadata_lo = word_from_le(metadata_lo);
  const uint64_t metadata_hi = load_le40(bucket + 8u);
  const uint32_t count =
      (uint32_t)(__builtin_popcountll(metadata_lo) +
                 __builtin_popcountll(metadata_hi));
  if (count >= BCF53_FRONT_CAPACITY)
    return bcf53_base_delete_full_continuation(bf, f, m, r, metadata_lo,
                                                metadata_hi);
  return bcf53_front_partial_delete_bmi2_impl(
             bf, f, m, r, count, metadata_lo, metadata_hi)
             ? BCF_OK
             : BCF_ERR_NOT_FOUND;
}

__attribute__((target("bmi2"))) BCF_FIXED_LEAF bcf_err_t
bcf36_base_delete_key_bmi2(bcf_filter_t *bf, uint64_t key) {
  uint32_t f, m, r;
  decode_base_key(bf, key, BCF36_M, BCF36_REM_BITS, &f, &m, &r);
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF36_BUCKET_BYTES;
  uint64_t metadata;
  memcpy(&metadata, bucket, sizeof(metadata));
  metadata = word_from_le(metadata);
  const uint32_t count = (uint32_t)__builtin_popcountll(metadata);
  if (count >= BCF36_FRONT_CAPACITY)
    return bcf36_base_delete_full_continuation(bf, f, m, r, count, metadata);
  return bcf36_front_partial_delete_bmi2_impl(bf, f, m, r, count, metadata)
             ? BCF_OK
             : BCF_ERR_NOT_FOUND;
}

#if defined(DRAUGR_BCF_AVX2)
/* Extending 1^count 0 at its start or separator gives identical metadata.
 * Keep payload insertion at the run start, but select only its predecessor.
 * Paired AMD 9600X PMU trials improved complete fill for both fixed profiles
 * and ISAs; the AVX-512 leaves below use the same identity. Reusing BCF53's
 * occupancy POPCNT to derive the complement count saved little work and did
 * not improve fill/churn cycles on either backend in paired AMD 9600X trials.
 * Keep the independent count here and in the AVX-512 insertion selector. */
static inline __attribute__((target("avx2,bmi2"), always_inline))
    mini_insert_result_t
    bcf53_front_partial_insert_avx2_impl(
        bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
        uint32_t front_count, uint64_t metadata_lo, uint64_t metadata_hi) {
  assert(bf != NULL && f < bf->num_front_buckets && m < BCF53_M);
  assert(front_count < BCF53_FRONT_CAPACITY);
  (void)front_count;
  const uint64_t zeros_lo = ~metadata_lo;
  const uint64_t zeros_hi =
      ~metadata_hi & ((UINT64_C(1) << 40u) - UINT64_C(1));
  const uint32_t low_count = (uint32_t)__builtin_popcountll(zeros_lo);
  uint32_t insert_bit_pos = 0u;
  if (m != 0u) {
    const uint32_t rank = m - 1u;
    const uint32_t previous_zero = rank < low_count
        ? (uint32_t)__builtin_ctzll(
              _pdep_u64(UINT64_C(1) << rank, zeros_lo))
        : 64u + (uint32_t)__builtin_ctzll(
                    _pdep_u64(UINT64_C(1) << (rank - low_count), zeros_hi));
    insert_bit_pos = previous_zero + 1u;
  }
  const uint32_t insert_pos = insert_bit_pos - m;
  return commit_partial53_avx2(bf, f, r, insert_pos, insert_bit_pos, metadata_lo,
                               metadata_hi);
}

static inline __attribute__((target("avx2,bmi2"), always_inline))
    mini_insert_result_t
    bcf36_front_partial_insert_avx2_impl(bcf_filter_t *bf, uint32_t f,
                                         uint32_t m, uint32_t r,
                                         uint32_t front_count,
                                         uint64_t metadata) {
  assert(bf != NULL && f < bf->num_front_buckets && m < BCF36_M);
  assert(front_count < BCF36_FRONT_CAPACITY);
  (void)front_count;
  const uint64_t zeros = ~metadata;
  const uint32_t insert_bit_pos =
      (uint32_t)__builtin_ctzll(_pdep_u64(UINT64_C(1) << m, zeros));
  const uint32_t insert_pos = insert_bit_pos - m;
  return commit_partial36_avx2(bf, f, r, insert_pos, insert_bit_pos, metadata);
}

static inline __attribute__((target("avx2,bmi2"), always_inline)) bool
bcf53_front_partial_delete_avx2_impl(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint32_t front_count, uint64_t metadata_lo, uint64_t metadata_hi) {
  assert(bf != NULL && f < bf->num_front_buckets && m < BCF53_M);
  assert(front_count < BCF53_FRONT_CAPACITY);
  (void)front_count;
  const uint64_t zeros_lo = ~metadata_lo;
  const uint64_t zeros_hi =
      ~metadata_hi & ((UINT64_C(1) << 40u) - UINT64_C(1));
  const uint32_t low_count = (uint32_t)__builtin_popcountll(zeros_lo);
  /* The normalized selector helps AVX-512's vector metadata commit, but
   * this scalar commit still branches on the edited word. Transferring it
   * here added about 4% instructions and did not improve delete/churn. */
  uint32_t previous_zero = 0u;
  uint32_t zero_pos;
  if (m == 0u) {
    zero_pos = (uint32_t)__builtin_ctzll(_pdep_u64(UINT64_C(1), zeros_lo));
  } else if (m < low_count) {
    const uint64_t pair = _pdep_u64(UINT64_C(3) << (m - 1u), zeros_lo);
    previous_zero = (uint32_t)__builtin_ctzll(pair);
    zero_pos = (uint32_t)__builtin_ctzll(pair & (pair - UINT64_C(1)));
  } else if (m > low_count) {
    const uint64_t pair =
        _pdep_u64(UINT64_C(3) << (m - low_count - 1u), zeros_hi);
    previous_zero = 64u + (uint32_t)__builtin_ctzll(pair);
    zero_pos =
        64u + (uint32_t)__builtin_ctzll(pair & (pair - UINT64_C(1)));
  } else {
    previous_zero = (uint32_t)__builtin_ctzll(
        _pdep_u64(UINT64_C(1) << (m - 1u), zeros_lo));
    zero_pos = 64u + (uint32_t)__builtin_ctzll(zeros_hi);
  }
  const uint32_t start =
      m == 0u ? 0u : previous_zero - (m - 1u);
  const uint32_t end = zero_pos - m;
  return commit_partial_delete53_avx2(
      bf, f, r, start, end, zero_pos, metadata_lo, metadata_hi);
}

static inline __attribute__((target("avx2,bmi2"), always_inline)) bool
bcf36_front_partial_delete_avx2_impl(bcf_filter_t *bf, uint32_t f,
                                     uint32_t m, uint32_t r,
                                     uint32_t front_count,
                                     uint64_t metadata) {
  assert(bf != NULL && f < bf->num_front_buckets && m < BCF36_M);
  assert(front_count < BCF36_FRONT_CAPACITY);
  (void)front_count;
  const uint64_t zeros = ~metadata;
  uint32_t previous_zero = 0u;
  uint32_t zero_pos;
  if (m == 0u) {
    zero_pos = (uint32_t)__builtin_ctzll(_pdep_u64(UINT64_C(1), zeros));
  } else {
    const uint64_t pair = _pdep_u64(UINT64_C(3) << (m - 1u), zeros);
    previous_zero = (uint32_t)__builtin_ctzll(pair);
    zero_pos = (uint32_t)__builtin_ctzll(pair & (pair - UINT64_C(1)));
  }
  const uint32_t start =
      m == 0u ? 0u : previous_zero - (m - 1u);
  const uint32_t end = zero_pos - m;
  return commit_partial_delete36_avx2(bf, f, r, start, end, zero_pos,
                                      metadata);
}

__attribute__((target("avx2,bmi2"))) BCF_FIXED_LEAF bcf_err_t
bcf53_base_insert_key_avx2(bcf_filter_t *bf, uint64_t key) {
  uint32_t f, m, r;
  decode_base_key(bf, key, BCF53_M, BCF53_REM_BITS, &f, &m, &r);
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF53_BUCKET_BYTES;
  uint64_t metadata_lo;
  memcpy(&metadata_lo, bucket, sizeof(metadata_lo));
  metadata_lo = word_from_le(metadata_lo);
  uint64_t top;
  memcpy(&top, bucket + 5u, sizeof(top));
  const uint64_t metadata_hi = word_from_le(top) >> 24u;
  const uint32_t count =
      (uint32_t)(__builtin_popcountll(metadata_lo) +
                 __builtin_popcountll(metadata_hi));
  if (count >= BCF53_FRONT_CAPACITY)
    return bcf53_base_insert_full_continuation(bf, f, m, r, metadata_lo,
                                                metadata_hi);
  (void)bcf53_front_partial_insert_avx2_impl(
      bf, f, m, r, count, metadata_lo, metadata_hi);
  return BCF_OK;
}

__attribute__((target("avx2,bmi2"))) BCF_FIXED_LEAF bcf_err_t
bcf36_base_insert_key_avx2(bcf_filter_t *bf, uint64_t key) {
  uint32_t f, m, r;
  decode_base_key(bf, key, BCF36_M, BCF36_REM_BITS, &f, &m, &r);
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF36_BUCKET_BYTES;
  uint64_t metadata;
  memcpy(&metadata, bucket, sizeof(metadata));
  metadata = word_from_le(metadata);
  const uint32_t count = (uint32_t)__builtin_popcountll(metadata);
  if (count >= BCF36_FRONT_CAPACITY)
    return bcf36_base_insert_full_continuation(bf, f, m, r, count, metadata);
  (void)bcf36_front_partial_insert_avx2_impl(bf, f, m, r, count, metadata);
  return BCF_OK;
}

__attribute__((target("avx2,bmi2"))) BCF_FIXED_LEAF bcf_err_t
bcf53_base_delete_key_avx2(bcf_filter_t *bf, uint64_t key) {
  uint32_t f, m, r;
  decode_base_key(bf, key, BCF53_M, BCF53_REM_BITS, &f, &m, &r);
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF53_BUCKET_BYTES;
  uint64_t metadata_lo;
  memcpy(&metadata_lo, bucket, sizeof(metadata_lo));
  metadata_lo = word_from_le(metadata_lo);
  const uint64_t metadata_hi = load_le40(bucket + 8u);
  const uint32_t count =
      (uint32_t)(__builtin_popcountll(metadata_lo) +
                 __builtin_popcountll(metadata_hi));
  if (count >= BCF53_FRONT_CAPACITY)
    return bcf53_base_delete_full_continuation(bf, f, m, r, metadata_lo,
                                                metadata_hi);
  return bcf53_front_partial_delete_avx2_impl(
             bf, f, m, r, count, metadata_lo, metadata_hi)
             ? BCF_OK
             : BCF_ERR_NOT_FOUND;
}

__attribute__((target("avx2,bmi2"))) BCF_FIXED_LEAF bcf_err_t
bcf36_base_delete_key_avx2(bcf_filter_t *bf, uint64_t key) {
  uint32_t f, m, r;
  decode_base_key(bf, key, BCF36_M, BCF36_REM_BITS, &f, &m, &r);
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF36_BUCKET_BYTES;
  uint64_t metadata;
  memcpy(&metadata, bucket, sizeof(metadata));
  metadata = word_from_le(metadata);
  const uint32_t count = (uint32_t)__builtin_popcountll(metadata);
  if (count >= BCF36_FRONT_CAPACITY)
    return bcf36_base_delete_full_continuation(bf, f, m, r, count, metadata);
  return bcf36_front_partial_delete_avx2_impl(bf, f, m, r, count, metadata)
             ? BCF_OK
             : BCF_ERR_NOT_FOUND;
}
#endif

#if defined(DRAUGR_BCF_AVX512)
#ifdef DRAUGR_BCF_TESTING
/* The production leaf inserts at the run end; only the old-edit oracle needs
 * this run-start helper. Keep it out of release builds, where it is unused. */
static inline __attribute__((target("avx512f,avx512bw,avx512vbmi,bmi2"),
                            always_inline)) mini_insert_result_t
bcf53_front_partial_insert_avx512_impl(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint32_t front_count, uint64_t metadata_lo, uint64_t metadata_hi) {
  assert(bf != NULL && f < bf->num_front_buckets && m < BCF53_M);
  assert(front_count < BCF53_FRONT_CAPACITY);
  (void)front_count;
  const uint64_t zeros_lo = ~metadata_lo;
  const uint64_t zeros_hi =
      ~metadata_hi & ((UINT64_C(1) << 40u) - UINT64_C(1));
  const uint32_t low_count = (uint32_t)__builtin_popcountll(zeros_lo);
  uint32_t insert_bit_pos = 0u;
  /* Putting the low-word predecessor case first cut fill branches about 15%
   * in paired AMD 9600X trials, but did not improve fill or churn cycles. */
  if (m != 0u) {
    const uint32_t rank = m - 1u;
    const uint32_t previous_zero = rank < low_count
        ? (uint32_t)__builtin_ctzll(
              _pdep_u64(UINT64_C(1) << rank, zeros_lo))
        : 64u + (uint32_t)__builtin_ctzll(
                    _pdep_u64(UINT64_C(1) << (rank - low_count), zeros_hi));
    insert_bit_pos = previous_zero + 1u;
  }
  const uint32_t insert_pos = insert_bit_pos - m;
  return commit_partial53_avx512(bf, f, r, insert_pos, insert_bit_pos,
                                 metadata_lo, metadata_hi);
}
#endif

static inline __attribute__((target("avx512f,avx512bw,bmi2"), always_inline))
    mini_insert_result_t
    bcf36_front_partial_insert_avx512_impl(
        bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
        uint32_t front_count, uint64_t metadata) {
  assert(bf != NULL && f < bf->num_front_buckets && m < BCF36_M);
  assert(front_count < BCF36_FRONT_CAPACITY);
  (void)front_count;
  const uint64_t zeros = ~metadata;
  /* Append to this unsorted run: its ending separator supplies both edit
   * coordinates without the run-start special case. Twenty paired AMD 9600X
   * trials saved about 4% complete-fill cycles and 4.5% instructions. The
   * independent byte-image oracle specifies this different physical order;
   * the logical prefix, full-front transaction and narrower mover are unchanged. */
  const uint32_t insert_bit_pos = (uint32_t)__builtin_ctzll(
      _pdep_u64(UINT64_C(1) << m, zeros));
  const uint32_t insert_pos = insert_bit_pos - m;
  return commit_partial36_avx512(bf, f, r, insert_pos, insert_bit_pos,
                                 metadata);
}

/* Fixed runs are grouped, not remainder-sorted. Append within the run so one
 * ending-separator selection supplies both payload and metadata coordinates;
 * choose the word/local ordinal before depositing to avoid invalid shifts.
 * Twenty paired AMD 9600X PMU trials saved about 11% complete-fill cycles,
 * with no established present/absent lookup or deletion regression. The
 * older run-start edit remains a separate test contract, not a byte alias. */
static inline __attribute__((target("avx512f,avx512bw,avx512vbmi,bmi2"),
                            always_inline)) mini_insert_result_t
bcf53_front_partial_insert_end_avx512_impl(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint32_t count, uint64_t lo, uint64_t hi) {
  assert(bf != NULL && f < bf->num_front_buckets && m < BCF53_M);
  assert(count < BCF53_FRONT_CAPACITY);
  (void)count;
  const __m512i image = _mm512_load_si512(
      (const void *)(bf->front_buckets + (size_t)f * BCF53_BUCKET_BYTES));
  const __m128i metadata = _mm_and_si128(_mm512_castsi512_si128(image),
      _mm_set_epi64x((long long)fixed_delete_metadata_hi_mask(), -1LL));
  const __m128i shifted = _mm_or_si128(_mm_slli_epi64(metadata, 1),
      _mm_unpacklo_epi64(_mm_setzero_si128(), _mm_srli_epi64(metadata, 63)));
  /* Prepare the immutable image/shift before scalar endpoint selection, but
   * leave indexed masks and every store until selection finishes. This empty
   * register constraint emits no instruction and is not a memory barrier.
   * Paired AMD 9600X trials saved 1.4% complete-fill and 1.9% window cycles;
   * masking adjacent payload keeps the prepared metadata canonical. */
  __asm__("" : "+r"(m) : "v"(shifted));
  const uint64_t zeros_lo = ~lo;
  const uint64_t zeros_hi = ~hi & ((UINT64_C(1) << 40u) - 1u);
  /* Independent low/high deposits still waited for the high candidate in
   * AMD 9600X PMU screens. A low-first branch saved 8% fill instructions but
   * cost 5.5% cycles; reusing occupancy did not rescue the branch-free form.
   * Keep the single deposit after word/rank selection. */
  const uint32_t low_count = (uint32_t)__builtin_popcountll(zeros_lo);
  const bool high = m >= low_count;
  const uint64_t high_mask = UINT64_MAX * (uint64_t)high;
  const uint64_t word = zeros_lo ^ ((zeros_lo ^ zeros_hi) & high_mask);
  const uint32_t local = m - (low_count & (uint32_t)high_mask);
  const uint64_t selected = _pdep_u64(UINT64_C(1) << local, word);
  assert(selected != 0u);
  const uint32_t separator = (uint32_t)__builtin_ctzll(selected) +
                              (uint32_t)(high_mask & UINT64_C(64));
  assert(separator <= 102u && separator - m <= count);
  /* Replacing the indexed edit masks with raw endpoint masks, also keeping
   * the word mask live to avoid Boolean reconstruction, raised complete-fill
   * cycles by 11--17% in paired AMD 9600X screens. Retain this prepared edit. */
  return commit_partial53_prepared_avx512(
      bf, f, r, separator - m, separator, image, metadata, shifted);
}

static inline __attribute__((target("avx512f,avx512bw,avx512vbmi,bmi2"),
                            always_inline)) bool
bcf53_front_partial_delete_avx512_impl(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint32_t front_count, uint32_t low_ones, uint64_t metadata_lo,
    uint64_t metadata_hi) {
  assert(bf != NULL && f < bf->num_front_buckets && m < BCF53_M);
  assert(front_count < BCF53_FRONT_CAPACITY);
  /* Payload-first occupied-bit selection saved about 11% instructions here,
   * but only 1.5% complete-delete cycles and no dense-window cycles in paired
   * AMD 9600X trials. A prefix-rank ownership check, also tested with a PEXT
   * metadata commit, saved 9--11% instructions without a complete-delete
   * gain and slightly worsened churn. Retain the split-width run selector. */
  /* A low-word-first layout cut complete-delete branches about 11% but raised
   * cycles about 2% in twenty paired AMD 9600X trials. A word-local PEXT edit
   * with a high-bit carry, exact 4+1-byte store and direct hot layout also
   * gave no representative cycle gain. The normalized coordinate selector
   * below instead keeps the vector commit and avoids the low/high decision:
   * twenty paired AMD 9600X trials saved 6.3% complete-delete cycles and
   * 4.6% churn cycles before changing the payload mover. */
  (void)front_count;
  const uint8_t *bucket = bf->front_buckets + (size_t)f * BCF53_BUCKET_BYTES;
  const __m512i image = _mm512_load_si512((const void *)bucket);
  const uint64_t equal = (uint64_t)_mm512_cmpeq_epi8_mask(
      image, _mm512_set1_epi8((char)r));
  /* Keep equality ahead of the selector, then apply its exact run mask.
   * This empty register constraint emits no instruction or memory barrier.
   * Twenty paired AMD 9600X PMU trials saved 3.3% complete-delete cycles and
   * 1.4% churn cycles; GCC also stopped saving three scalar registers. */
  __asm__("" : "+r"(m) : "r"(equal));
  /* Certify the first payload equality before selecting a complete run.
   * Deposit into both words independently: a dependent word-selection
   * branch lost about 12% complete-delete cycles in an AMD 9600X screen.
   * The branch-free rescue saved 4.6% complete-delete cycles in 20 paired
   * -O3/LTO trials; churn was inconclusive (2% higher median cycles). Keep
   * this scoped tradeoff, not a claim of faster mutations generally. Rotated
   * coordinates certify liveness and ownership together, but are not
   * numerically ordered across the word seam; ambiguous matches therefore
   * retain the exact selector below. No sorted-remainder assumption.
   * Bypassing this certificate for multiple equalities raised complete-delete
   * cycles 10.5% and branch misses 22% in a later twenty-pair trial: collisions
   * can still have a useful first witness, so keep trying it. */
  const uint64_t matches = equal >> 13u;
  if (matches == 0u)
    return false;
  const uint64_t first = matches & (UINT64_C(0) - matches);
  const uint64_t low_selected = _pdep_u64(first, metadata_lo);
  const uint64_t high_selected = _pdep_u64(first >> low_ones, metadata_hi);
  /* The deposits are exclusive: below low_ones the high source is zero;
   * above it the low deposit has no destination. OR removes word selection.
   * Passing the certified one-hot straight to the writer also avoids another
   * intersection/test/BLSI. Together they saved 4.6% complete-delete cycles
   * in twenty paired AMD 9600X -O3/LTO trials; dense/churn gains were not
   * established. AVX2 and the general fallible selector remain independent. */
  const uint64_t selected = low_selected | high_selected;
  const uint64_t wanted =
      (first << m) | (first >> ((64u - m) & 63u));
  if (selected == wanted) {
    const uint32_t index = (uint32_t)__builtin_ctzll(first);
    assert(index < front_count);
    assert((equal & (first << 13u)) == (first << 13u));
    return commit_partial_delete53_selected_avx512(
        bf, f, image, first << 13u, index + m + 1u);
  }
  if (selected == 0u)
    return false;
  const uint64_t zeros_lo = ~metadata_lo;
  const uint64_t zeros_hi =
      ~metadata_hi & ((UINT64_C(1) << 40u) - UINT64_C(1));
  /* Reuse the occupancy count instead of recounting its complement. Together
   * with the bounded payload mask, this saved about 2.5% complete-delete
   * cycles in paired AMD 9600X trials. */
  const uint32_t low_count = fixed_delete_zero_count64(low_ones);
  /* Joining these commits reduced text but added a scalar frame in AMD
   * 9600X builds, even after shortening match liveness and restricting the
   * exceptional selector to mini zero/crossing. A later packed match/q plan
   * removed the frame and shrank text, but its clipping/tag dependency still
   * cost instructions without a cycle gain. Keep the separate commits. */
  if (m != 0u && m != low_count) {
    /* Keep word selection local to this consumer: a ternary in the shared
     * query wrapper made GCC reintroduce the unpredictable word branch.
     * Mask spelling recovered conditional moves here; applying it to query
     * instead added instructions. Coordinate arithmetic remains shared. */
    const uint64_t high_mask = UINT64_C(0) - (uint64_t)(m > low_count);
    const uint64_t word = zeros_lo ^ ((zeros_lo ^ zeros_hi) & high_mask);
    const uint32_t local = m - (low_count & (uint32_t)high_mask);
    /* Independent endpoint deposits give the same virtual run as the query
     * selector, while retaining the raw end for metadata deletion. Paired
     * AMD 9600X PMU trials saved about 3% complete-delete instructions and
     * shrank the leaf; the roughly 2% median cycle saving remained uncertain.
     * Raw-prefix vector edits instead added mask-transport work without a
     * cycle gain, so retain the existing indexed metadata commit. */
    const uint64_t source = UINT64_C(1) << local;
    const uint64_t ending = _pdep_u64(source, word);
    const uint64_t preceding =
        _pdep_u64(source, (word << 1u) | UINT64_C(1));
    const uint64_t span = ending - preceding;
    const uint64_t eligible = (span >> m) | (span << (64u - m));
    return commit_partial_delete53_avx512(
        bf, f, image, equal, eligible << 13u,
        (uint32_t)__builtin_ctzll(ending) +
            (uint32_t)(high_mask & UINT64_C(64)));
  }
  uint32_t previous_zero = 0u;
  uint32_t zero_pos;
  if (m == 0u) {
    zero_pos = (uint32_t)__builtin_ctzll(_pdep_u64(UINT64_C(1), zeros_lo));
  } else if (m < low_count) {
    const uint64_t pair = _pdep_u64(UINT64_C(3) << (m - 1u), zeros_lo);
    previous_zero = (uint32_t)__builtin_ctzll(pair);
    zero_pos = fixed_delete_second_delimiter64(pair);
  } else if (m > low_count) {
    const uint64_t pair =
        _pdep_u64(UINT64_C(3) << (m - low_count - 1u), zeros_hi);
    previous_zero = 64u + (uint32_t)__builtin_ctzll(pair);
    zero_pos = 64u + fixed_delete_second_delimiter64(pair);
  } else {
    previous_zero = (uint32_t)__builtin_ctzll(
        _pdep_u64(UINT64_C(1) << (m - 1u), zeros_lo));
    zero_pos = 64u + (uint32_t)__builtin_ctzll(zeros_hi);
  }
  const uint32_t start =
      m == 0u ? 0u : previous_zero - (m - 1u);
  const uint32_t end = zero_pos - m;
  assert(start <= end && end <= front_count);
  return commit_partial_delete53_avx512(
      bf, f, image, equal, fixed_partial53_payload_mask(start, end), zero_pos);
}

static inline __attribute__((target("avx512f,avx512bw,bmi2"),
                            always_inline))
    bool
    bcf36_front_partial_delete_avx512_impl(
        bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
        uint32_t front_count, uint64_t metadata) {
  assert(bf != NULL && f < bf->num_front_buckets && m < BCF36_M);
  assert(front_count < BCF36_FRONT_CAPACITY);
  (void)front_count;
  /* For payload bit b=2^i, a live record owned by mini k deposits at 2^(i+k).
   * Equality with b<<m proves BOTH liveness and requested ownership: inactive
   * matches deposit to zero, whereas b<<m is nonzero (i+m<=62). Ascending
   * candidates preserve the first duplicate; a zero/later-owner deposit
   * excludes the remaining suffix. Only a certified match can publish.
   * Joining these checks removes live clipping and selected-bit decoding;
   * twenty paired AMD 9600X PMU trials saved about 7% complete-delete cycles
   * and instructions. Isolated one-hot/deposit changes had not shown a gain. */
  /* A narrow-parent restart with two VL word masks, an exact-run gate and
   * the AVX2 suffix mover raised complete-delete instructions by about 31%
   * and cycles by 18% in paired AMD 9600X screens. Its empty-run gate also
   * added branch misses on stable sparse negatives; keep equality-first. */
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF36_BUCKET_BYTES;
  const __m512i image = _mm512_load_si512((const void *)bucket);
  uint32_t equal = (uint32_t)_mm512_cmpeq_epi16_mask(
      image, _mm512_set1_epi16((short)r));
  /* Keep the whole-line predicate separate from candidate filtering. This
   * empty register constraint emits no instruction or memory barrier. */
  __asm__("" : "+r"(equal));
  /* Two independent exact-run selectors, even paired with an index-free
   * fixed masked word permutation, did not beat this owner-discovery path
   * in twenty paired AMD 9600X complete-deletion trials. Eager selection
   * also cost about 22% sparse negative-delete cycles without an early gate. */
  /* A later run-tail replacement prepared movement before ownership, but
   * exact-run setup and vector repair cost about 20% complete-delete cycles
   * in paired AMD 9600X screens. Peeling the first candidate and preparing
   * its row early added work without a gain; compact byte index rows did not
   * rescue it. Keep this single traversal and the existing word rows. */
  /* A carry-certified highest-match witness removed the owner loop, but its
   * extra ending deposit and witness recovery raised complete-delete cycles
   * about 5% in paired AMD 9600X screens. A zero-equality exit rescued negative
   * instruction cost, not successful deletion; retain first-copy discovery. */
  uint32_t matches = equal >> 4u;
  while (matches != 0u) {
    /* Nonzero matches makes the complement-plus-one representable, unlike
     * spelling the same isolation as an intentional unsigned subtraction. */
    const uint32_t bit = matches & (~matches + 1u);
    /* Depositing the whole live match set once parallelized index/owner
     * discovery, but added successful-commit work and cost about 5% complete-
     * deletion cycles in a paired AMD 9600X screen. Keep per-candidate PDEP. */
    /* Earlier isolated lowest-bit/one-hot trials kept live clipping or
     * candidate index reconstruction. They saved instructions or branches,
     * but not cycles; the joint certificate above removes those costs too. */
    const uint64_t selected = _pdep_u64((uint64_t)bit, metadata);
    const uint64_t wanted = (uint64_t)bit << m;
    if (selected == wanted) {
      const uint32_t index = (uint32_t)__builtin_ctz(bit);
      assert(index < front_count);
      /* Extract every bit except the already selected one. Reusing its mask
       * avoids a dependent splice; paired AMD 9600X trials saved about 4%
       * complete-delete cycles. Prefix-rank ownership instead of PDEP was
       * slower here, so keep selection and this commit separate. */
      const uint64_t updated = _pext_u64(metadata, ~selected);
      /* Fixed word rotation plus a suffix predicate removed this indexed
       * dependency but gave no cycle win in AMD 9600X PMU screens. Early
       * rotation and one-hot ownership did not rescue it. */
      const __m512i indices = _mm512_load_si512(
          (const void *)bcf36_delete_shuffle[index]);
      /* Selecting updated metadata from a second permutation source removed
       * the second metadata store, but did not establish a complete-delete or
       * churn gain in paired AMD 9600X screens, even without zero-extension. */
      _mm512_store_si512((void *)bucket,
                         _mm512_permutexvar_epi16(indices, image));
      store_le(bucket, updated, 8u);
      return true;
    }
    if (selected == 0u || selected > wanted)
      break;
    matches &= matches - 1u;
  }
  return false;
}

__attribute__((target("avx512f,avx512bw,avx512vbmi,bmi2"))) BCF_FIXED_LEAF
bcf_err_t bcf53_base_insert_key_avx512(bcf_filter_t *bf, uint64_t key) {
  /* A separate four-register decoded consumer removed three saved registers,
   * but its small isolated fill gain did not survive final composition.
   * Keep insertion fused rather than adding a boundary for that result. */
  uint32_t f, m, r;
  decode_base_key(bf, key, BCF53_M, BCF53_REM_BITS, &f, &m, &r);
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF53_BUCKET_BYTES;
  uint64_t metadata_lo;
  memcpy(&metadata_lo, bucket, sizeof(metadata_lo));
  metadata_lo = word_from_le(metadata_lo);
  uint64_t top;
  memcpy(&top, bucket + 5u, sizeof(top));
  const uint64_t metadata_hi = word_from_le(top) >> 24u;
  const uint32_t count =
      (uint32_t)(__builtin_popcountll(metadata_lo) +
                 __builtin_popcountll(metadata_hi));
  if (count >= BCF53_FRONT_CAPACITY)
    return bcf53_base_insert_full_continuation(bf, f, m, r, metadata_lo,
                                                metadata_hi);
  (void)bcf53_front_partial_insert_end_avx512_impl(
      bf, f, m, r, count, metadata_lo, metadata_hi);
  return BCF_OK;
}

#ifdef DRAUGR_BCF_TESTING
/* Preserve a binding for the old private run-start edit's byte oracle. */
__attribute__((target("avx512f,avx512bw,avx512vbmi,bmi2"))) bcf_err_t
bcf_test_bcf53_insert_start_avx512(bcf_filter_t *bf, uint64_t key) {
  uint32_t f, m, r;
  decode_base_key(bf, key, BCF53_M, BCF53_REM_BITS, &f, &m, &r);
  const uint8_t *bucket = bf->front_buckets + (size_t)f * BCF53_BUCKET_BYTES;
  uint64_t lo;
  memcpy(&lo, bucket, sizeof(lo));
  lo = word_from_le(lo);
  const uint64_t hi = load_le40(bucket + 8u);
  const uint32_t count =
      (uint32_t)(__builtin_popcountll(lo) + __builtin_popcountll(hi));
  assert(count < BCF53_FRONT_CAPACITY);
  (void)bcf53_front_partial_insert_avx512_impl(bf, f, m, r, count, lo, hi);
  return BCF_OK;
}
#endif

/* Share the point and predecoded entries' exact edit, including the full-front
 * transaction. Batching changes coordinate production, not placement policy. */
#define BCF36_INSERT_DECODED_AVX512_BODY(bf_, f_, m_, r_)                    \
  do {                                                                    \
    uint8_t *bucket = (bf_)->front_buckets +                               \
                      (size_t)(f_) * BCF36_BUCKET_BYTES;                  \
    uint64_t metadata;                                                     \
    memcpy(&metadata, bucket, sizeof(metadata));                           \
    metadata = word_from_le(metadata);                                    \
    const uint32_t count = (uint32_t)__builtin_popcountll(metadata);         \
    if (count >= BCF36_FRONT_CAPACITY)                                    \
      return bcf36_base_insert_full_continuation(                         \
          (bf_), (f_), (m_), (r_), count, metadata);                      \
    (void)bcf36_front_partial_insert_avx512_impl(                          \
        (bf_), (f_), (m_), (r_), count, metadata);                        \
    return BCF_OK;                                                        \
  } while (0)

__attribute__((target("avx512f,avx512bw,bmi2"))) BCF_FIXED_LEAF bcf_err_t
bcf36_base_insert_key_avx512(bcf_filter_t *bf, uint64_t key) {
  uint32_t f, m, r;
  decode_base_key(bf, key, BCF36_M, BCF36_REM_BITS, &f, &m, &r);
  BCF36_INSERT_DECODED_AVX512_BODY(bf, f, m, r);
}

__attribute__((target("avx512f,avx512bw,bmi2"))) BCF_FIXED_LEAF bcf_err_t
bcf36_base_insert_decoded_avx512(bcf_filter_t *bf,
                                uint32_t f, uint32_t m, uint32_t r) {
  BCF36_INSERT_DECODED_AVX512_BODY(bf, f, m, r);
}
#undef BCF36_INSERT_DECODED_AVX512_BODY

__attribute__((target("avx512f,avx512bw,avx512vbmi,bmi2"))) BCF_FIXED_LEAF
bcf_err_t bcf53_base_delete_key_avx512(bcf_filter_t *bf, uint64_t key) {
  /* A separate decoded consumer saved about 0.9% complete-delete cycles
   * before early equality removed the saves itself. Adding that boundary to
   * the new schedule cost about 3% in a five-pair screen; keep deletion fused.
   * A general-geometry clone later removed 3% of instructions and 8% of
   * branches, but twenty paired AMD 9600X seeds showed neutral cycles. Its
   * extra 806-byte leaf was not retained. */
  uint32_t f, m, r;
  decode_base_key(bf, key, BCF53_M, BCF53_REM_BITS, &f, &m, &r);
  uint8_t *bucket = bf->front_buckets + (size_t)f * BCF53_BUCKET_BYTES;
  uint64_t metadata_lo;
  memcpy(&metadata_lo, bucket, sizeof(metadata_lo));
  metadata_lo = word_from_le(metadata_lo);
  const uint64_t metadata_hi = load_le40(bucket + 8u);
  const uint32_t low_ones = (uint32_t)__builtin_popcountll(metadata_lo);
  const uint32_t count =
      low_ones + (uint32_t)__builtin_popcountll(metadata_hi);
  if (count >= BCF53_FRONT_CAPACITY)
    return bcf53_base_delete_full_continuation(bf, f, m, r, metadata_lo,
                                                metadata_hi);
  return bcf53_front_partial_delete_avx512_impl(
             bf, f, m, r, count, low_ones, metadata_lo, metadata_hi)
             ? BCF_OK
             : BCF_ERR_NOT_FOUND;
}

/* Bind the non-power-of-two reducer once at generation construction. Twenty
 * paired AMD 9600X PMU seeds saved 1.8% complete-deletion cycles, 3.9%
 * instructions and 7.9% branches after an inconclusive earlier screen.
 * Both leaves share the same edit and cold full-front continuation; no new
 * mutation policy, reduction arithmetic or generation storage is introduced.
 * A delete-only bounded /36 later removed one quotient shift, but complete
 * emptying was neutral; common-input MULX was slightly slower. Dense-window
 * and churn gains did not qualify those changes for this complete operation. */
#define BCF36_DELETE_DECODED_AVX512_BODY(bf_, f_, m_, r_)                 \
  do {                                                                   \
    uint8_t *bucket = (bf_)->front_buckets +                              \
                      (size_t)(f_) * BCF36_BUCKET_BYTES;                 \
    uint64_t metadata;                                                    \
    memcpy(&metadata, bucket, sizeof(metadata));                          \
    metadata = word_from_le(metadata);                                   \
    const uint32_t count = (uint32_t)__builtin_popcountll(metadata);        \
    if (count >= BCF36_FRONT_CAPACITY)                                    \
      return bcf36_base_delete_full_continuation(                         \
          (bf_), (f_), (m_), (r_), count, metadata);                      \
    return bcf36_front_partial_delete_avx512_impl(                        \
               (bf_), (f_), (m_), (r_), count, metadata)                 \
               ? BCF_OK : BCF_ERR_NOT_FOUND;                             \
  } while (0)

#define DEFINE_BCF36_DELETE_AVX512(name_, reduce_)                         \
  __attribute__((target("avx512f,avx512bw,bmi2"))) BCF_FIXED_LEAF         \
  bcf_err_t name_(bcf_filter_t *bf, uint64_t key) {                         \
    const uint64_t quotient = key >> BCF36_REM_BITS;                       \
    const uint64_t front_quotient = quotient / BCF36_M;                    \
    const uint32_t f = (uint32_t)(reduce_);                               \
    const uint32_t m = (uint32_t)(quotient - front_quotient * BCF36_M);    \
    const uint32_t r = (uint32_t)(key & UINT64_C(0xffff));                \
    BCF36_DELETE_DECODED_AVX512_BODY(bf, f, m, r);                         \
  }
DEFINE_BCF36_DELETE_AVX512(bcf36_base_delete_key_avx512,
    bcf_fixed_reduce_ordinal(bf, quotient, front_quotient))
DEFINE_BCF36_DELETE_AVX512(bcf36_base_delete_key_general_avx512,
    bcf_fixed_reduce_ordinal_nonpower2(bf, quotient, front_quotient))
#undef DEFINE_BCF36_DELETE_AVX512

/* The ordered batch consumer uses the same edit as the point leaves without
 * repeating whole-key division. Each call reads the current bucket; only
 * immutable coordinates, never mutable bucket images, are shared by a batch. */
__attribute__((target("avx512f,avx512bw,bmi2"))) BCF_FIXED_LEAF
bcf_err_t bcf36_base_delete_decoded_avx512(bcf_filter_t *bf,
                                         uint32_t f, uint32_t m, uint32_t r) {
  BCF36_DELETE_DECODED_AVX512_BODY(bf, f, m, r);
}
#undef BCF36_DELETE_DECODED_AVX512_BODY
#endif
#endif

#undef BCF_FIXED_LEAF
