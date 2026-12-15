#include "draugr/bcf_internal.h"
#include "bcfx_direct_prefix.h"
#include "bcfx_management.h"

#include <assert.h>
#include <limits.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#if (defined(__GNUC__) || defined(__clang__)) &&                              \
    (defined(__x86_64__) || defined(_M_X64)) && !defined(BCF_NO_BMI2)
#include <immintrin.h>
#define BCF_X_BMI2_DISPATCH 1
#endif

/* This is a Clang Static Analyzer constraint, not a replacement for the
 * preceding runtime guards. Other compilers retain the guarded expression. */
#if defined(__clang__)
#define BCF_X_ANALYZER_ASSUME(condition_) __builtin_assume(condition_)
#else
#define BCF_X_ANALYZER_ASSUME(condition_) ((void)0)
#endif

#define BCF_X_LOCK_MASK UINT8_C(0x80)
#define BCF_X_PAYLOAD_MASK UINT8_C(0x7f)


/* Full-bucket scratch images retain the cache-line alignment of live buckets,
 * so compiler-generated full-line moves have the same alignment contract for
 * staged and published representations. */

#ifdef DRAUGR_BCF_TESTING
static _Thread_local bcf_x_test_events_t g_bcf_x_test_events;
static _Thread_local bool g_bcf_x_test_force_rebuild_mutation;
static _Thread_local bcf_err_t g_bcf_x_test_force_expand_insert_error = BCF_OK;
static _Thread_local bcf_err_t g_bcf_x_test_force_merge_insert_error = BCF_OK;
static _Thread_local bcf_err_t g_bcf_x_test_force_direct_merge_error = BCF_OK;
static _Thread_local size_t g_bcf_x_test_generation_migrate_ordinal;
static _Thread_local bcf_err_t g_bcf_x_test_generation_migrate_error = BCF_OK;
#define BCF_X_TEST_EVENT(expr_) (g_bcf_x_test_events.expr_)
#define BCF_X_FAST_MUTATION_ENABLED() (!g_bcf_x_test_force_rebuild_mutation)
#else
#define BCF_X_TEST_EVENT(expr_) ((void)0)
#define BCF_X_FAST_MUTATION_ENABLED() true
#endif

bool bcf_x_geometry(bcf_x_profile_t profile, bcf_x_geometry_t *geometry) {
  if (geometry == NULL)
    return false;
  switch (profile) {
  case BCF_X_PROFILE_53:
    *geometry = (bcf_x_geometry_t){.minibuckets = 53u,
                                   .front_capacity = 41u,
                                   .back_capacity = 30u,
                                   .base_remainder_bits = 8u,
                                   .maximum_x = 3u,
                                   .length_bits = 2u,
                                   .concurrent = false};
    return true;
  case BCF_X_PROFILE_36:
    *geometry = (bcf_x_geometry_t){.minibuckets = 36u,
                                   .front_capacity = 25u,
                                   .back_capacity = 20u,
                                   .base_remainder_bits = 16u,
                                   .maximum_x = 3u,
                                   .length_bits = 2u,
                                   .concurrent = false};
    return true;
  case BCF_X_PROFILE_52T:
    *geometry = (bcf_x_geometry_t){.minibuckets = 52u,
                                   .front_capacity = 41u,
                                   .back_capacity = 30u,
                                   .base_remainder_bits = 8u,
                                   .maximum_x = 3u,
                                   .length_bits = 2u,
                                   .concurrent = true};
    return true;
  }
  return false;
}

static uint64_t low_mask(uint32_t bits) {
  if (bits >= 64u)
    return UINT64_MAX;
  /* Record fields and unary metadata both use this helper, including full
   * 64-bit metadata words handled above. The analyzer constraint proves the
   * remaining shift count is strictly below the 64-bit operand width. */
  BCF_X_ANALYZER_ASSUME(bits < 64u);
  return (UINT64_C(1) << bits) - UINT64_C(1);
}

static inline uint32_t x_shr_u32(uint32_t value, uint32_t bits) {
  if (bits >= 32u)
    return 0u;
  /* X records use 5..16 remainder bits plus at most three extension bits.
   * The guard keeps malformed internal geometry defined; this annotation
   * proves every retained shift is below the 32-bit operand width. */
  BCF_X_ANALYZER_ASSUME(bits < 32u);
  return value >> bits;
}

static inline void x_divmod_minibuckets(uint64_t value, uint32_t minibuckets,
                                        uint64_t *quotient,
                                        uint64_t *remainder) {
  switch (minibuckets) {
  case 36u:
    *quotient = value / UINT64_C(36);
    *remainder = value - *quotient * UINT64_C(36);
    return;
  case 52u:
    *quotient = value / UINT64_C(52);
    *remainder = value - *quotient * UINT64_C(52);
    return;
  case 53u:
    *quotient = value / UINT64_C(53);
    *remainder = value - *quotient * UINT64_C(53);
    return;
  default:
    *quotient = value / minibuckets;
    *remainder = value % minibuckets;
    return;
  }
}

static inline void x_divmod_fronts(uint64_t value, uint32_t front_count,
                                   uint64_t *quotient,
                                   uint64_t *remainder) {
  if ((front_count & (front_count - 1u)) == 0u) {
    uint32_t shift = (uint32_t)__builtin_ctz(front_count);
    *quotient = value >> shift;
    *remainder = value & (front_count - 1u);
    return;
  }
  *quotient = value / front_count;
  *remainder = value % front_count;
}

/* Variable-X semantics (Draugr's realization of the expandability suggestion
 * in Krapivin et al., doi:10.1145/3786629).
 *
 * Let B be the immutable base front-bucket count, M the mini-bucket count,
 * and R0 the base remainder width. For the caller's 64-bit hash H, define
 * D = B*M*2^R0, h = H mod D, and E = floor(H/D). D is a mathematical
 * domain size; the implementation uses checked mixed-radix arithmetic.
 * At expansion level L, split q = floor(h/2^(R0-L)) into f = floor(q/M)
 * and m = q mod M, with low remainder r = h mod 2^(R0-L).
 *
 * A record retains x extension bits e = E mod 2^x. It matches exactly the
 * hashes with the same h and E mod 2^x = e. "Prefix" here means the lowest
 * x extension bits; X0 imposes no extension restriction. Moving one ordinary
 * remainder bit into (f,m) preserves h. Keeping (e,x) unchanged therefore
 * preserves the record's represented hash set across expansion and merge:
 * every previously matching hash still matches after a successful transform.
 * Keeping x with the canonical representative is necessary when an internal
 * transform preserves the represented set; ordinary insertion of that
 * representative can choose a longer x and narrow the represented set.
 *
 * New insertions prefer x=L and transactionally fall back to shorter widths
 * only when the bounded local placement policy cannot place that width. Equal
 * structural boundary records are considered by retained width, so this
 * decision does not depend on their packed order. The policy exhausts the
 * two CRUMB destinations and each local normalization exchange; it is not an
 * unbounded global repacking search. With an approximately uniform hash stream,
 * one record matches about 1/(D*2^x) of queries. Summing those probabilities
 * estimates an upper bound before accounting for overlapping records; it is
 * not an exact FPR formula for the finite 64-bit mixed-radix domain. At fixed
 * load, population grows with 2^L, so choosing x=L compensates for that growth
 * in a new cohort. Older/shortened records retain broader match sets.
 *
 * MAX_X=3 is an engineering bound of this encoding: L=0..3, at most three
 * expansions. Length tags use 0/1/2/2 bits at levels 0/1/2/3. Guaranteed
 * capacities assume the longest representable width; shorter records may fit
 * beyond them. BCF52TX reserves only one bit of its cache-line bucket for
 * locking.
 */
bool bcf_x_decode(const bcf_x_geometry_t *geometry, uint32_t base_front_count,
                  uint32_t expansion_level, uint32_t record_length,
                  uint64_t fingerprint, bcf_x_decoded_t *decoded) {
  if (geometry == NULL || decoded == NULL || geometry->minibuckets == 0u ||
      geometry->base_remainder_bits == 0u ||
      geometry->base_remainder_bits > 32u ||
      base_front_count == 0u ||
      expansion_level > geometry->maximum_x ||
      expansion_level >= geometry->base_remainder_bits ||
      record_length > expansion_level)
    return false;
  const uint32_t r0 = geometry->base_remainder_bits;
  const uint64_t base_r = fingerprint & low_mask(r0);
  /* Remainders must fit the decoded uint32_t field. This also bounds the
   * uint64_t shift below. Keep the analyzer constraint next to its proof. */
  BCF_X_ANALYZER_ASSUME(r0 < 64u);
  const uint64_t quotient = fingerprint >> r0;
  uint64_t front_quotient, base_m;
  x_divmod_minibuckets(quotient, geometry->minibuckets, &front_quotient,
                       &base_m);
  uint64_t extension_source, base_f;
  x_divmod_fronts(front_quotient, base_front_count, &extension_source,
                  &base_f);
  if (expansion_level == 0u) {
    decoded->front_bucket = (uint32_t)base_f;
    decoded->minibucket = (uint32_t)base_m;
    decoded->low_remainder = (uint32_t)base_r;
    decoded->extension = 0u;
    decoded->length = 0u;
    return true;
  }
  const uint64_t scale = UINT64_C(1) << expansion_level;
  const uint64_t borrowed = base_r >> (r0 - expansion_level);
  const uint64_t transformed =
      scale * (base_f * geometry->minibuckets + base_m) + borrowed;
  uint64_t transformed_front, transformed_minibucket;
  x_divmod_minibuckets(transformed, geometry->minibuckets, &transformed_front,
                       &transformed_minibucket);
  decoded->front_bucket = (uint32_t)transformed_front;
  decoded->minibucket = (uint32_t)transformed_minibucket;
  decoded->low_remainder = (uint32_t)(base_r & low_mask(r0 - expansion_level));
  decoded->extension = (uint32_t)(extension_source & low_mask(record_length));
  decoded->length = record_length;
  return true;
}

bool bcf_x_encode(const bcf_x_geometry_t *geometry, uint32_t base_front_count,
                  uint32_t expansion_level, const bcf_x_decoded_t *record,
                  uint64_t *fingerprint) {
  if (geometry == NULL || record == NULL || fingerprint == NULL ||
      geometry->base_remainder_bits == 0u ||
      geometry->base_remainder_bits > 32u ||
      base_front_count == 0u || expansion_level > geometry->maximum_x ||
      expansion_level >= geometry->base_remainder_bits ||
      (uint64_t)record->front_bucket >=
          (uint64_t)base_front_count * (UINT64_C(1) << expansion_level) ||
      record->minibucket >= geometry->minibuckets ||
      record->length > expansion_level ||
      (uint64_t)record->low_remainder >
          low_mask(geometry->base_remainder_bits - expansion_level) ||
      (uint64_t)record->extension > low_mask(record->length))
    return false;

  uint64_t transformed =
      (uint64_t)record->front_bucket * geometry->minibuckets +
      record->minibucket;
  uint64_t borrowed = transformed & low_mask(expansion_level);
  uint64_t base_ordinal = transformed >> expansion_level;
  uint64_t base_f, base_m;
  x_divmod_minibuckets(base_ordinal, geometry->minibuckets, &base_f, &base_m);
  if (base_f >= base_front_count)
    return false;
  uint64_t front_quotient =
      base_f + (uint64_t)base_front_count * record->extension;
  if (front_quotient > (UINT64_MAX - base_m) / geometry->minibuckets)
    return false;
  uint64_t quotient = front_quotient * geometry->minibuckets + base_m;
  uint32_t low_bits = geometry->base_remainder_bits - expansion_level;
  uint64_t base_remainder = (borrowed << low_bits) | record->low_remainder;
  if (quotient > (UINT64_MAX >> geometry->base_remainder_bits))
    return false;
  *fingerprint = (quotient << geometry->base_remainder_bits) | base_remainder;
  return true;
}

bool bcf_x_migrate_one_level(const bcf_x_geometry_t *geometry,
                             uint32_t expansion_level,
                             const bcf_x_decoded_t *source,
                             bcf_x_decoded_t *destination) {
  if (geometry == NULL || source == NULL || destination == NULL ||
      geometry->base_remainder_bits == 0u ||
      geometry->base_remainder_bits > 32u ||
      expansion_level >= geometry->base_remainder_bits ||
      expansion_level >= geometry->maximum_x ||
      expansion_level + 1u >= geometry->base_remainder_bits ||
      source->minibucket >= geometry->minibuckets ||
      source->length > expansion_level)
    return false;
  const uint32_t next_low_bits =
      geometry->base_remainder_bits - expansion_level - 1u;
  const uint32_t borrowed = source->low_remainder >> next_low_bits;
  const uint64_t transformed =
      UINT64_C(2) * ((uint64_t)source->front_bucket * geometry->minibuckets +
                     source->minibucket) +
      borrowed;
  uint64_t next_front, next_minibucket;
  x_divmod_minibuckets(transformed, geometry->minibuckets, &next_front,
                       &next_minibucket);
  *destination = (bcf_x_decoded_t){
      .front_bucket = (uint32_t)next_front,
      .minibucket = (uint32_t)next_minibucket,
      .low_remainder =
          source->low_remainder & (uint32_t)low_mask(next_low_bits),
      .extension = source->extension,
      .length = source->length,
  };
  return true;
}

bool bcf_x_extension_matches(uint32_t stored_extension, uint32_t stored_length,
                             uint32_t query_extension) {
  if (stored_length > 31u)
    return false;
  const uint32_t mask =
      stored_length == 0u ? 0u : (UINT32_C(1) << stored_length) - UINT32_C(1);
#ifdef BCF_CBMC_MUTATE_X_EXACT_EXTENSION
  /* Sensitivity mutation for the mixed-X table refinement proof: treating a
   * stored prefix as a complete extension must lose X0/X1 alias matches. */
  return stored_extension == query_extension;
#endif
  return ((stored_extension ^ query_extension) & mask) == 0u;
}

static inline uint32_t x_load_le32(const uint8_t data[4]) {
  uint32_t word;
  memcpy(&word, data, sizeof(word));
#if defined(DRAUGR_BCF_TEST_FORCE_BIG_ENDIAN) ||                           \
    (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
  return __builtin_bswap32(word);
#elif defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
  return word;
#else
  return (uint32_t)data[0] | ((uint32_t)data[1] << 8u) |
         ((uint32_t)data[2] << 16u) | ((uint32_t)data[3] << 24u);
#endif
}

static inline void x_store_le32(uint8_t data[4], uint32_t word) {
#if defined(DRAUGR_BCF_TEST_FORCE_BIG_ENDIAN) ||                           \
    (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
  word = __builtin_bswap32(word);
#elif !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
  data[0] = (uint8_t)word;
  data[1] = (uint8_t)(word >> 8u);
  data[2] = (uint8_t)(word >> 16u);
  data[3] = (uint8_t)(word >> 24u);
  return;
#endif
  memcpy(data, &word, sizeof(word));
}

static inline uint64_t x_load_le64(const uint8_t data[8]) {
#if defined(__CBMC__) && defined(BCF_CBMC_X_PREPARE_IMPORT_LOAD64)
  return bcf_cbmc_prepare_load64(data);
#else
  uint64_t word;
  memcpy(&word, data, sizeof(word));
#if defined(DRAUGR_BCF_TEST_FORCE_BIG_ENDIAN) ||                           \
    (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
  return __builtin_bswap64(word);
#elif defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
  return word;
#else
  return (uint64_t)data[0] | ((uint64_t)data[1] << 8u) |
         ((uint64_t)data[2] << 16u) | ((uint64_t)data[3] << 24u) |
         ((uint64_t)data[4] << 32u) | ((uint64_t)data[5] << 40u) |
         ((uint64_t)data[6] << 48u) | ((uint64_t)data[7] << 56u);
#endif
#endif
}

static inline void x_store_le16(uint8_t data[2], uint16_t word) {
#if defined(DRAUGR_BCF_TEST_FORCE_BIG_ENDIAN) ||                           \
    (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
  word = __builtin_bswap16(word);
#elif !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
  data[0] = (uint8_t)word;
  data[1] = (uint8_t)(word >> 8u);
  return;
#endif
  memcpy(data, &word, sizeof(word));
}

static inline void x_store_le64(uint8_t data[8], uint64_t word) {
#if defined(DRAUGR_BCF_TEST_FORCE_BIG_ENDIAN) ||                           \
    (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
  word = __builtin_bswap64(word);
#elif !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
  for (uint32_t i = 0u; i < 8u; ++i)
    data[i] = (uint8_t)(word >> (i * 8u));
  return;
#endif
  memcpy(data, &word, sizeof(word));
}

/* BCF52TX shares byte 63's high bit between its lock and the final seven
 * payload bits. x_bits_get_edge() is also used for private staging images and
 * nonconcurrent profiles, so it has no profile argument. Always load that
 * terminal byte atomically: this prevents a live BCF52TX edge read from
 * mixing an ordinary access with a lock RMW, while leaving every other byte
 * and the common four-byte path unchanged. Relaxed ordering is sufficient;
 * bucket lock acquire/release establishes payload synchronization. */
static inline uint8_t x_bits_load_byte(const uint8_t data[64], uint32_t byte) {
  assert(byte < 64u);
  if (byte == 63u)
    return __atomic_load_n(data + byte, __ATOMIC_RELAXED);
  return data[byte];
}

__attribute__((noinline)) static uint32_t
x_bits_get_edge(const uint8_t *data, uint32_t byte, uint32_t shift,
                uint32_t width) {
  uint32_t bytes = (shift + width + 7u) >> 3u;
  uint64_t word = 0u;
  for (uint32_t i = 0u; i < bytes; i++)
    word |= (uint64_t)x_bits_load_byte(data, byte + i) << (i * 8u);
  return (uint32_t)((word >> shift) & low_mask(width));
}

/* Keep the uncommon bounded edge reader out of scalar lookup kernels.  When
 * inlined, aggressive loop vectorization expands its tiny byte loop into a
 * large multi-version SIMD sequence even though almost every field uses the
 * four-byte path. */
static inline uint32_t x_bits_get(const uint8_t *data, uint32_t bit,
                                  uint32_t width) {
#if defined(__CBMC__) && defined(BCF_CBMC_X_PREPARE_IMPORT_PACKET_READER)
  return bcf_cbmc_prepare_packet_read(data, bit, width);
#else
  if (width == 0u)
    return 0u;
  uint32_t byte = bit >> 3u;
  uint32_t shift = bit & 7u;
  if (byte <= 59u && shift + width <= 32u)
    return (x_load_le32(data + byte) >> shift) & (uint32_t)low_mask(width);
  return x_bits_get_edge(data, byte, shift, width);
#endif
}

/* Canonical table records always have a nonzero width of at most 20 bits. */
static inline uint32_t x_bits_get_record(const uint8_t *data, uint32_t bit,
                                         uint32_t width) {
  if (width == 0u || width > 20u)
    return 0u;
  uint32_t byte = bit >> 3u;
  uint32_t shift = bit & 7u;
  /* At level L, ordinary remainder bits plus retained X use at most
   * (16 - L) + L = 16 bits; a backyard CRUMB adds four, for at most 20.
   * The guard rejects wider malformed records; the annotation proves the
   * subsequent mask construction cannot shift a 32-bit value by its width. */
  BCF_X_ANALYZER_ASSUME(width <= 20u);
  if (byte <= 59u)
    return (x_load_le32(data + byte) >> shift) &
           (uint32_t)low_mask(width);
  return x_bits_get_edge(data, byte, shift, width);
}

/* Cortex-A720 twenty-pair scalar/NEON trials saved about 0.4--1.9% on
 * expanded-X front/point lookup by omitting a redundant full-record mask.
 * Low remainder and stored-extension masks remain in the fused consumer;
 * adjacent high bits are never interpreted. TX negative-heavy gains were
 * smaller and one interval crossed zero. Level zero and other readers retain
 * their existing paths. The bounded common load ends before byte 63; the edge
 * reader keeps atomic terminal-byte access and logical masking. Raw paired
 * evidence is local/ignored, not retained in the source checkout. */
static inline uint32_t x_front_record_window(const uint8_t bucket[64],
                                            uint32_t bit, uint32_t width) {
#if defined(__aarch64__)
  if (width == 0u || width > 20u)
    return 0u;
  const uint32_t byte = bit >> 3u;
  const uint32_t shift = bit & 7u;
  if (byte <= 59u)
    return x_load_le32(bucket + byte) >> shift;
  return x_bits_get_edge(bucket, byte, shift, width);
#else
  /* The reader-only ARM transfer, with the original split predicate, saved
   * x86 instructions but not cycles; a five-pair AMD 9600X L3 screen raised
   * negative-query cycles about 5%. Keep this mask rather than repeating the
   * earlier combined packed-comparison or reader-only experiments. */
  return x_bits_get_record(bucket, bit, width);
#endif
}

/* Bounded mutable bitstream primitives for X's staged in-place mutation
 * path. A field is at most 20 bits, and all production shifts stay within the
 * 511/512-bit bucket payload. The four-byte path covers all but the final
 * word; the edge path is intentionally scalar and bounded. */
static inline void x_bits_set_small(uint8_t data[64], uint32_t bit,
                                    uint32_t width, uint32_t value) {
  assert(width <= 20u && bit + width <= 512u);
  if (width == 0u)
    return;
  uint32_t byte = bit >> 3u;
  uint32_t shift = bit & 7u;
  if (byte <= 59u && shift + width <= 32u) {
    uint32_t mask = (uint32_t)low_mask(width) << shift;
    uint32_t word = x_load_le32(data + byte);
    word = (word & ~mask) | ((value << shift) & mask);
    x_store_le32(data + byte, word);
    return;
  }
  for (uint32_t i = 0u; i < width; ++i) {
    uint8_t mask = (uint8_t)(UINT8_C(1) << ((bit + i) & 7u));
    uint8_t *target = data + ((bit + i) >> 3u);
    if (((value >> i) & 1u) != 0u)
      *target |= mask;
    else
      *target &= (uint8_t)~mask;
  }
}

#if defined(__aarch64__) || defined(__x86_64__)
/* Private bucket images only: bounded word loads may include byte 63.
 * On Cortex-A720, destination-word-bounded movement replaces 20-bit chunks;
 * each masked store preserves adjacent bits and traversal preserves overlap.
 * Fresh paired scalar/NEON L3 trials across BCF53X/BCF36X/BCF52TX saved
 * about 18--22% insertion, 36--39% deletion and 27--30% churn cycles. Loads
 * never pass byte 63; legal TX edits end at bit 511.
 * Twenty fresh paired AMD 9600X trials at level three and 85% normalization
 * load saved about 27% bounded insertion, 43% bounded deletion and 37% churn
 * cycles for BCF36X. Level-zero and scalar controls also favored this mover;
 * BCF53X/TX transfer checks preserve the same private-image contract.
 * Live copying, terminal-byte atomics and staged publication are unchanged. */
static inline uint64_t x_private_bits_get64(const uint8_t data[64],
                                            uint32_t bit_offset,
                                            uint32_t field_width) {
  assert(field_width > 0u && field_width <= 64u && bit_offset <= 512u &&
         field_width <= 512u - bit_offset);
  const uint32_t word_index = bit_offset >> 6u;
  const uint32_t shift = bit_offset & 63u;
  uint64_t value = x_load_le64(data + word_index * 8u) >> shift;
  if (shift != 0u && field_width > 64u - shift) {
    assert(word_index < 7u);
    value |= x_load_le64(data + (word_index + 1u) * 8u) << (64u - shift);
  }
#if defined(__CBMC__) && defined(BCF_CBMC_MUTATE_PRIVATE_READ_MASK)
  /* Behavioral sensitivity control: lose the top requested bit. */
  return value & low_mask(field_width - 1u);
#else
  return value & low_mask(field_width);
#endif
}
#endif

#if defined(__aarch64__)
#if defined(__CBMC__) && \
    ((defined(BCF_CBMC_ARM_SPLICE_GATHER) && \
      defined(BCF_CBMC_ARM_SPLICE_IMPORT_WORD)) || \
     (defined(BCF_CBMC_ARM_SPLICE_IMPORT_IMAGE) && \
      (defined(BCF_CBMC_ARM_SPLICE_GATHER) || \
       defined(BCF_CBMC_ARM_SPLICE_IMPORT_WORD))))
#error "A splice proof cannot import its own image/word postcondition"
#endif
#if defined(__CBMC__) && defined(BCF_CBMC_ARM_SPLICE_IMPORT_DEPOSIT) && \
    !defined(BCF_CBMC_ARM_SPLICE_GATHER)
#error "Fragment deposition may be imported only by the later gather proof"
#endif
#if defined(__CBMC__) && defined(BCF_CBMC_ARM_SPLICE_IMPORT_INNER) && \
    (defined(BCF_CBMC_ARM_SPLICE_INNER_STEP) || \
     defined(BCF_CBMC_ARM_SPLICE_INNER_ENTRY))
#error "An inner-loop prerequisite cannot import its own transition"
#endif
#if defined(__CBMC__) && \
    (defined(BCF_CBMC_ARM_SPLICE_IMPORT_INNER) || \
     defined(BCF_CBMC_ARM_SPLICE_INNER_STEP) || \
     defined(BCF_CBMC_ARM_SPLICE_INNER_ENTRY)) && \
    !defined(BCF_CBMC_ARM_SPLICE_GATHER)
#error "Inner-loop bindings require the explicit gathering proof mode"
#endif
/* Cortex-A720 paired scalar/NEON trials replaced three expanded-X deletion
 * shifts with one pass gathering original fragments before each word store.
 * Complete successful deletion saved about 7--10% cycles; churn saved 2--5%.
 * Outlining keeps the edit out of the selection kernel. Level zero retains
 * its two-shift path: splice setup regressed 53X by about 1%. The 53X NOT_FOUND
 * control has a small remaining cost (about 1%), unlike successful deletion.
 * Only private images are edited; selection, tail clearing, live terminal-byte
 * atomics, staging and publication are unchanged. */
static __attribute__((noinline)) void
x_private_delete_splice(uint8_t image[64], uint32_t unary_one_bit,
                        uint32_t length_tag_bit, uint32_t length_tag_width,
                        uint32_t payload_bit, uint32_t record_width,
                        uint32_t used_bits) {
  assert(unary_one_bit < length_tag_bit && length_tag_width <= 2u &&
         length_tag_bit + length_tag_width <= payload_bit &&
         payload_bit + record_width <= used_bits && used_bits <= 512u);
#if defined(__CBMC__) && defined(BCF_CBMC_ARM_SPLICE_IMPORT_IMAGE)
  /* Later packed-edit binding imports the earlier complete image contract. */
  bcf_cbmc_arm_splice_image_contract(image, unary_one_bit, length_tag_bit,
      length_tag_width, payload_bit, record_width, used_bits);
  return;
#else
  const uint32_t edited_end_bit =
      used_bits - 1u - length_tag_width - record_width;
  const uint32_t shifted_tag_bit = length_tag_bit - 1u;
  const uint32_t shifted_payload_bit = payload_bit - 1u - length_tag_width;
  uint32_t destination_bit = unary_one_bit;
#if defined(__CBMC__) && (defined(BCF_CBMC_ARM_SPLICE_GATHER) || \
                         defined(BCF_CBMC_ARM_SPLICE_IMPORT_WORD))
  destination_bit = bcf_cbmc_arm_splice_begin(unary_one_bit, edited_end_bit);
#endif
  while (destination_bit < edited_end_bit) {
#if defined(__CBMC__) && defined(BCF_CBMC_ARM_SPLICE_IMPORT_WORD)
    bcf_cbmc_arm_splice_loop_head(destination_bit, edited_end_bit);
#endif
    const uint32_t word = destination_bit >> 6u;
    uint32_t word_end_bit = (word + 1u) * 64u;
    if (word_end_bit > edited_end_bit)
      word_end_bit = edited_end_bit;
#if defined(__CBMC__) && defined(BCF_CBMC_ARM_SPLICE_IMPORT_WORD)
    /* Only gathering/publication is summarized; word traversal is concrete. */
    bcf_cbmc_arm_splice_word_projection(image, destination_bit, word_end_bit,
        unary_one_bit, length_tag_bit, length_tag_width, payload_bit,
        record_width, used_bits);
    destination_bit = word_end_bit;
#if defined(BCF_CBMC_ARM_SPLICE_MUTATE_LOOP)
    destination_bit = edited_end_bit;
#endif
#if defined(BCF_CBMC_ARM_SPLICE_LOOP_STEP)
    bcf_cbmc_arm_splice_loop_finish(destination_bit);
    return;
#endif
#else
    uint64_t value = 0u;
    const uint32_t word_begin_bit = destination_bit;
#if defined(__CBMC__) && defined(BCF_CBMC_ARM_SPLICE_INNER_ENTRY)
    bcf_cbmc_arm_splice_inner_entry(word_begin_bit, word_end_bit, value);
    return;
#elif defined(__CBMC__) && defined(BCF_CBMC_ARM_SPLICE_INNER_STEP)
    value = bcf_cbmc_arm_splice_inner_start(word_begin_bit, word_end_bit,
                                           &destination_bit);
#endif
    while (destination_bit < word_end_bit) {
#if defined(__CBMC__) && defined(BCF_CBMC_ARM_SPLICE_IMPORT_INNER)
      bcf_cbmc_arm_splice_inner_summary(image, word_begin_bit, word_end_bit,
          shifted_tag_bit, shifted_payload_bit, edited_end_bit,
          &destination_bit, &value);
#else
      uint32_t fragment_end_bit, source_displacement;
      if (destination_bit < shifted_tag_bit) {
        fragment_end_bit = shifted_tag_bit;
        source_displacement = 1u;
      } else if (destination_bit < shifted_payload_bit) {
        fragment_end_bit = shifted_payload_bit;
        source_displacement = 1u + length_tag_width;
      } else {
        fragment_end_bit = edited_end_bit;
        source_displacement = 1u + length_tag_width + record_width;
      }
      if (fragment_end_bit > word_end_bit)
        fragment_end_bit = word_end_bit;
      const uint32_t fragment_width = fragment_end_bit - destination_bit;
#if defined(__CBMC__) && defined(BCF_CBMC_ARM_SPLICE_GATHER)
#if defined(BCF_CBMC_ARM_SPLICE_IMPORT_DEPOSIT)
      value |= bcf_cbmc_arm_splice_deposit(
          bcf_cbmc_arm_splice_read(image,
              destination_bit + source_displacement, fragment_width),
          destination_bit & 63u, fragment_width);
#else
      value |= bcf_cbmc_arm_splice_read(image,
                                   destination_bit + source_displacement,
                                   fragment_width)
               << (destination_bit & 63u);
#endif
#if defined(BCF_CBMC_ARM_SPLICE_MUTATE_GATHER)
      value ^= UINT64_C(1) << (destination_bit & 63u);
#endif
      if (bcf_cbmc_arm_splice_fragment(destination_bit, fragment_end_bit,
              destination_bit + source_displacement, fragment_width))
        return;
#else
      value |= x_private_bits_get64(image,
                                   destination_bit + source_displacement,
                                   fragment_width)
               << (destination_bit & 63u);
#endif
      destination_bit = fragment_end_bit;
#if defined(__CBMC__) && defined(BCF_CBMC_ARM_SPLICE_INNER_STEP)
      bcf_cbmc_arm_splice_inner_finish(word_begin_bit, word_end_bit,
                                      destination_bit, value);
      return;
#endif
#endif
    }
    const uint64_t mask =
        low_mask(word_end_bit - word_begin_bit) << (word_begin_bit & 63u);
    uint8_t *destination = image + word * 8u;
#if defined(__CBMC__) && defined(BCF_CBMC_ARM_SPLICE_GATHER)
    (void)destination;
    bcf_cbmc_arm_splice_word_result(image, destination, word_begin_bit, word_end_bit,
                                   value, mask);
    return;
#else
    x_store_le64(destination, (x_load_le64(destination) & ~mask) | value);
#endif
#endif
  }
#if defined(__CBMC__) && defined(BCF_CBMC_ARM_SPLICE_IMPORT_WORD)
  bcf_cbmc_arm_splice_loop_finish(destination_bit);
#endif
#endif
}
#endif

static inline void x_bits_shift_right_small(uint8_t data[64], uint32_t first,
                                            uint32_t end, uint32_t distance) {
  assert(first <= end && end <= 512u && distance <= 20u &&
         distance <= 512u - end);
#if defined(__CBMC__) && defined(BCF_CBMC_IMPORT_PRIVATE_MOVES)
  /* Later caller binding: all 37 cbmc_bcf_x_private_right_*_little cases
   * prove this complete image contract. The harness asserts its domain and
   * checks the mathematical replacement separately; no caller result is
   * assumed. This branch is absent from every native/release build. */
  bcf_cbmc_private_move_contract(data, first, end, distance, true);
#else
#if defined(__aarch64__) || defined(__x86_64__)
  while (end > first) {
    const uint32_t target_end = end + distance;
    uint32_t width = ((target_end - 1u) & 63u) + 1u;
    if (width > end - first)
      width = end - first;
    end -= width;
    const uint32_t target = end + distance;
    const uint32_t shift = target & 63u;
    const uint64_t value = x_private_bits_get64(data, end, width);
    uint8_t *word = data + (target >> 6u) * 8u;
    const uint64_t mask = low_mask(width) << shift;
    x_store_le64(word, (x_load_le64(word) & ~mask) | (value << shift));
  }
#else
  while (end > first) {
    uint32_t width = end - first;
    if (width > 20u)
      width = 20u;
    end -= width;
    x_bits_set_small(data, end + distance, width,
                     x_bits_get(data, end, width));
  }
#endif
#if defined(__CBMC__) && defined(BCF_CBMC_MUTATE_PRIVATE_MOVE_CLEAR)
  /* Behavioral control: omit clearing, leaving the moved copy intact. */
  distance = 0u;
#endif
  while (distance != 0u) {
    uint32_t width = distance > 20u ? 20u : distance;
    x_bits_set_small(data, first + distance - width, width, 0u);
    distance -= width;
  }
#endif
}

static void x_bits_shift_left_small(uint8_t data[64], uint32_t first,
                                    uint32_t end, uint32_t distance) {
  assert(first <= end && end <= 512u && distance <= 20u && first >= distance);
#if defined(__CBMC__) && defined(BCF_CBMC_IMPORT_PRIVATE_MOVES)
  /* Strict backward import of the complete cbmc_bcf_x_private_left_*_little
   * family. The composition harness asserts every invocation's domain. */
  bcf_cbmc_private_move_contract(data, first, end, distance, false);
#else
#if defined(__aarch64__) || defined(__x86_64__)
  uint32_t cursor = first;
  while (cursor < end) {
    const uint32_t target = cursor - distance;
    const uint32_t shift = target & 63u;
    uint32_t width = 64u - shift;
    if (width > end - cursor)
      width = end - cursor;
    const uint64_t value = x_private_bits_get64(data, cursor, width);
    uint8_t *word = data + (target >> 6u) * 8u;
    const uint64_t mask = low_mask(width) << shift;
    x_store_le64(word, (x_load_le64(word) & ~mask) | (value << shift));
    cursor += width;
  }
#else
  uint32_t cursor = first;
  while (cursor < end) {
    uint32_t width = end - cursor;
    if (width > 20u)
      width = 20u;
    x_bits_set_small(data, cursor - distance, width,
                     x_bits_get(data, cursor, width));
    cursor += width;
  }
#endif
#if defined(__CBMC__) && defined(BCF_CBMC_MUTATE_PRIVATE_MOVE_CLEAR)
  /* Behavioral control paired with the independent complete-image oracle. */
  distance = 0u;
#endif
  while (distance != 0u) {
    uint32_t width = distance > 20u ? 20u : distance;
    x_bits_set_small(data, end - distance, width, 0u);
    distance -= width;
  }
#endif
}

/* Clear only a private staged image: masked boundary bytes preserve adjacent
 * bits (including TX bit 511), and complete interior bytes need no bit-field
 * read/modify/write. Cortex-A720 scalar/NEON fresh paired L3 trials across
 * BCF53X/BCF36X/BCF52TX saved 11--15% insertion and 5--7% deletion cycles
 * versus 20-bit clearing chunks. Live terminal-byte copying and atomic
 * publication remain in their existing helpers. This function never accesses
 * an unlocked live bucket. */
static void x_bits_zero_private(uint8_t data[64], uint32_t begin_bit,
                                uint32_t end_bit) {
  assert(begin_bit <= end_bit && end_bit <= 512u);
  if (begin_bit == end_bit)
    return;
  const uint32_t first_byte = begin_bit >> 3u;
  const uint32_t last_byte = (end_bit - 1u) >> 3u;
#if defined(__CBMC__) && defined(BCF_CBMC_MUTATE_PRIVATE_CLEAR_BOUNDARY)
  const uint32_t begin_bit_in_byte = 0u;
#else
  const uint32_t begin_bit_in_byte = begin_bit & 7u;
#endif
  const uint32_t last_byte_bits = ((end_bit - 1u) & 7u) + 1u;
  if (first_byte == last_byte) {
    const uint8_t mask = (uint8_t)((UINT32_C(0xff) >> (8u - last_byte_bits)) &
                                 (UINT32_C(0xff) << begin_bit_in_byte));
    data[first_byte] &= (uint8_t)~mask;
    return;
  }
  data[first_byte] &= (uint8_t)((UINT32_C(1) << begin_bit_in_byte) - 1u);
  const uint32_t interior_bytes = last_byte - first_byte - 1u;
  if (interior_bytes != 0u)
    memset(data + first_byte + 1u, 0, interior_bytes);
  data[last_byte] &= (uint8_t)~((UINT32_C(1) << last_byte_bits) - 1u);
}

/* Paired A720 scalar/NEON trials at 8K fronts, L3 and 85% load retained this
 * bounded reader: 36X/52TX absent lookup saved 1.2--2.0%, positive lookup
 * saved 1.5--3.0% across X profiles, and batch64 saved 2.2--2.7%. 53X absent
 * point lookup was neutral; its L1 and 128-front absent controls lost about
 * 1--2%. Actual FPR sampling improved about 2%. The two-bit front sum stays
 * outlined; general mutation/backyard extraction and sum arithmetic are
 * unchanged. These are workload-specific results, not a universal speedup.
 *
 * The fused front validates M/count <=64 before locating this tag stream:
 * metadata ends by bit128 and all length codes end by bit256. A nonempty
 * packet starts before byte32, so even its eight-byte physical load ends
 * before byte40. Adjacent payload bits are masked; live TX byte63 is never
 * touched. General payload and backyard readers keep their terminal-byte
 * access discipline. */
static inline uint32_t x_front_prefix_packet(const uint8_t bucket[64],
                                             uint32_t length_bit,
                                             uint32_t packet_bits) {
#if defined(__aarch64__)
  if (packet_bits == 0u)
    return 0u;
  assert(packet_bits <= 32u && length_bit + packet_bits <= 256u);
  const uint32_t first_byte = length_bit >> 3u;
  const uint32_t bit_shift = length_bit & 7u;
  if (bit_shift + packet_bits <= 32u)
    return (x_load_le32(bucket + first_byte) >> bit_shift) &
           (uint32_t)low_mask(packet_bits);
  return (uint32_t)((x_load_le64(bucket + first_byte) >> bit_shift) &
                    low_mask(packet_bits));
#else
  return x_bits_get(bucket, length_bit, packet_bits);
#endif
}

/* Generate the same checked sixteen-code sum with a compile-time reader.
 * A two-bit value is its low bit plus twice its high bit, so the arithmetic
 * remains popcount(all) + popcount(high). Keep the general kernel's lowering
 * separate from the outlined ARM front kernel; no per-extraction mode branch
 * enters general mutation or backyard consumers. */
#define X_DEFINE_LENGTH2_SUM(name_, attributes_, read_packet_)                \
  static attributes_ bool name_(const uint8_t *bucket, uint32_t length_bit,   \
      uint32_t record_count, uint32_t max_length, uint32_t *sum_out) {        \
    uint32_t total_length = 0u;                                               \
    while (record_count != 0u) {                                              \
      uint32_t packet_records = record_count < 16u ? record_count : 16u;      \
      uint32_t packed_tags =                                                  \
          read_packet_(bucket, length_bit, packet_records * 2u);              \
      switch (max_length) {                                                   \
      case 0u:                                                                \
        if (packed_tags != 0u)                                                \
          return false;                                                       \
        break;                                                                \
      case 1u:                                                                \
        if ((packed_tags & UINT32_C(0xaaaaaaaa)) != 0u)                       \
          return false;                                                       \
        break;                                                                \
      case 2u:                                                                \
        if ((packed_tags & (packed_tags >> 1u) & UINT32_C(0x55555555)) != 0u) \
          return false;                                                       \
        break;                                                                \
      case 3u:                                                                \
        break;                                                                \
      default:                                                                \
        return false;                                                         \
      }                                                                       \
      total_length +=                                                         \
          (uint32_t)__builtin_popcount(packed_tags) +                         \
          (uint32_t)__builtin_popcount(packed_tags & UINT32_C(0xaaaaaaaa));   \
      length_bit += packet_records * 2u;                                      \
      record_count -= packet_records;                                         \
    }                                                                         \
    *sum_out = total_length;                                                  \
    return true;                                                              \
  }

X_DEFINE_LENGTH2_SUM(x_length2_sum, , x_bits_get)
#if defined(__aarch64__)
X_DEFINE_LENGTH2_SUM(x_front_length2_sum, __attribute__((noinline)),
                    x_front_prefix_packet)
#else
#define x_front_length2_sum x_length2_sum
#endif
#undef X_DEFINE_LENGTH2_SUM

static inline void x_or_length2_tags_into_zeroed_range(
    uint8_t *image, uint32_t length_bit, uint32_t record_count,
    uint64_t low_tags, uint64_t high_tags) {
  uint8_t *first_word = image + (size_t)(length_bit >> 6u) * 8u;
  uint32_t bit_shift = length_bit & 63u;
  if (bit_shift == 0u) {
    x_store_le64(first_word, x_load_le64(first_word) | low_tags);
    if (record_count > 32u)
      x_store_le64(first_word + 8u, x_load_le64(first_word + 8u) | high_tags);
    return;
  }
  uint32_t carry_shift = 64u - bit_shift;
  x_store_le64(first_word, x_load_le64(first_word) | (low_tags << bit_shift));
  x_store_le64(first_word + 8u,
               x_load_le64(first_word + 8u) | (low_tags >> carry_shift) |
               (high_tags << bit_shift));
  if (record_count > 32u)
    x_store_le64(first_word + 16u,
                 x_load_le64(first_word + 16u) | (high_tags >> carry_shift));
}

/* A record length is implicit while no extension is representable. At level
 * one one bit distinguishes X0/X1; the two-bit X0..X3 representation is only
 * needed from level two onward. */
static inline uint32_t vx_length_bits(uint32_t expansion_level) {
  return expansion_level < 2u ? expansion_level : 2u;
}

static inline uint32_t x_length_get(const uint8_t *data, uint32_t bit,
                                    uint32_t length_bits) {
  return length_bits == 0u ? 0u : x_bits_get(data, bit, length_bits);
}

static inline uint32_t x_length_get_record(const uint8_t *data, uint32_t bit,
                                           uint32_t length_bits) {
  /* Paired AMD 9600X trials: guarded two-byte tag reads saved about 1% of
   * BCF52TX churn cycles but cost 4% of absent lookups. Restricting them to
   * mutation decoding and promotion removed that query penalty without a
   * repeatable churn gain. Keep the shared record reader. */
  return length_bits == 0u ? 0u
                           : x_bits_get_record(data, bit, length_bits);
}

static bool x_length_sum(const uint8_t *bucket, uint32_t length_bit,
                         uint32_t record_count, uint32_t length_bits,
                         uint32_t max_length, uint32_t *sum_out) {
  if (length_bits == 0u) {
    *sum_out = 0u;
    return true;
  }
  if (length_bits == 2u)
    return x_length2_sum(bucket, length_bit, record_count, max_length, sum_out);
  uint32_t total_length = 0u;
  for (uint32_t i = 0u; i < record_count; ++i) {
    uint32_t length =
        x_length_get(bucket, length_bit + i * length_bits, length_bits);
    if (length > max_length)
      return false;
    total_length += length;
  }
  *sum_out = total_length;
  return true;
}

/* Validate one length-code stream while deriving both a prefix offset and
 * its complete payload width. Mutation planning needs both values; walking
 * the same packed codes twice only lengthens the dependency chain. Splitting
 * a chunk at the prefix boundary keeps each code in exactly one sum. A
 * one-time paired Zen 5 PMU screen across all X profiles found 6--10% fewer
 * instructions and roughly 5--8% fewer cycles at level one; levels two and
 * three saved about 3--4% instructions with neutral-to-modest cycle gains.
 * A later 32-tag window saved another 1--2% of mutation instructions, but
 * neither of two 20-seed Zen 5 blocks established a stable complete-operation
 * cycle gain. Keep the bounded 16-tag packets for two-bit lengths. */
static inline __attribute__((always_inline)) bool
x_length_prefix_and_total(const uint8_t *data, uint32_t bit, uint32_t count,
                          uint32_t prefix_count, uint32_t length_bits,
                          uint32_t maximum, uint32_t *prefix_sum,
                          uint32_t *total_sum) {
#if defined(__CBMC__) && defined(BCF_CBMC_X_DELETE_SCAN)
  /* Strictly later deletion-producer join: the complete tag-stream theorem
   * supplies input sums at the requested prefix; arguments remain asserted. */
  return bcf_cbmc_delete_sums(data, bit, count, prefix_count, length_bits,
                              maximum, prefix_sum, total_sum);
#elif defined(__CBMC__) && defined(BCF_CBMC_X_PREPARE_IMPORT_SUMMARIES)
  return bcf_cbmc_prepare_lengths_summary(data, bit, count, prefix_count,
                                         length_bits, maximum, prefix_sum, total_sum);
#else
  if (prefix_count > count || length_bits > 2u)
    return false;
  if (length_bits == 0u) {
    *prefix_sum = 0u;
    *total_sum = 0u;
    return true;
  }

  uint32_t processed = 0u;
  uint32_t total = 0u;
  uint32_t prefix = 0u;
  while (processed != count) {
    uint32_t lanes = count - processed;
    const uint32_t maximum_lanes = length_bits == 2u ? 16u : 32u;
    if (lanes > maximum_lanes)
      lanes = maximum_lanes;
    if (processed < prefix_count && processed + lanes > prefix_count)
      lanes = prefix_count - processed;

#if defined(__CBMC__) && defined(BCF_CBMC_X_PREPARE_IMPORT_PACKETS)
    uint32_t chunk_sum = 0u;
    /* The later length-loop proof imports only the qualified packet's
     * value/validity contract. Loop control, accumulation and publication
     * of both outputs still execute below. */
    if (!bcf_cbmc_prepare_packet_stream(data, bit + processed * length_bits,
                                      lanes, length_bits, maximum, &chunk_sum))
      return false;
#else
    const uint32_t packed =
        x_bits_get(data, bit + processed * length_bits, lanes * length_bits);
    uint32_t chunk_sum = 0u;
    if (length_bits == 1u) {
      if (maximum == 0u && packed != 0u)
        return false;
      if (maximum > 1u)
        return false;
      chunk_sum = (uint32_t)__builtin_popcount(packed);
    } else {
      switch (maximum) {
      case 0u:
        if (packed != 0u)
          return false;
        break;
      case 1u:
        if ((packed & UINT32_C(0xaaaaaaaa)) != 0u)
          return false;
        break;
      case 2u:
        if ((packed & (packed >> 1u) & UINT32_C(0x55555555)) != 0u)
          return false;
        break;
      case 3u:
        break;
      default:
        return false;
      }
      chunk_sum = (uint32_t)__builtin_popcount(packed) +
                  (uint32_t)__builtin_popcount(
                      packed & UINT32_C(0xaaaaaaaa));
    }
#endif
    total += chunk_sum;
    processed += lanes;
    if (processed == prefix_count)
#if defined(__CBMC__) && defined(BCF_CBMC_X_PREPARE_MUTATE_PREFIX)
      prefix = processed == count ? total : 0u;
#else
      prefix = total;
#endif
  }
  *prefix_sum = prefix_count == 0u ? 0u : prefix;
  *total_sum = total;
  return true;
#endif
}

static bool x_pair_less(const bcf_x_record_t *left,
                        const bcf_x_record_t *right) {
  return left->minibucket < right->minibucket ||
         (left->minibucket == right->minibucket &&
          left->low_remainder < right->low_remainder);
}

typedef struct {
  uint8_t *next;
  uint64_t pending;
  uint32_t pending_bits;
} x_zeroed_writer_t;

/* Append fitted fields to a zeroed bucket.  Only the first output byte can
 * contain preceding metadata, and its low bits are retained at initialization.
 * Canonical record widths are at most 20 bits, so after each byte flush the
 * accumulator holds at most 27 bits. */
static inline x_zeroed_writer_t x_zeroed_writer_begin(uint8_t *data,
                                                       uint32_t bit) {
  uint32_t shift = bit & 7u;
  uint8_t *next = data + (bit >> 3u);
  return (x_zeroed_writer_t){
      .next = next,
      .pending = shift == 0u ? 0u : (*next & (uint8_t)low_mask(shift)),
      .pending_bits = shift,
  };
}

static inline void x_zeroed_writer_put(x_zeroed_writer_t *writer,
                                        uint32_t value, uint32_t width) {
  writer->pending |= (uint64_t)value << writer->pending_bits;
  writer->pending_bits += width;
  if (writer->pending_bits >= 16u) {
    x_store_le16(writer->next, (uint16_t)writer->pending);
    writer->next += 2u;
    writer->pending >>= 16u;
    writer->pending_bits -= 16u;
  }
  if (writer->pending_bits >= 8u) {
    *writer->next++ = (uint8_t)writer->pending;
    writer->pending >>= 8u;
    writer->pending_bits -= 8u;
  }
}

static inline void x_zeroed_writer_finish(x_zeroed_writer_t *writer) {
  if (writer->pending_bits != 0u)
    *writer->next = (uint8_t)writer->pending;
}

static bool x_record_is_representable(const bcf_x_geometry_t *geometry,
                                      bool backyard, uint32_t expansion_level,
                                      const bcf_x_record_t *record) {
  if (expansion_level > geometry->maximum_x ||
      expansion_level >= geometry->base_remainder_bits)
    return false;
  uint32_t low_bits = geometry->base_remainder_bits - expansion_level;
  return record->minibucket < geometry->minibuckets &&
         record->length <= expansion_level &&
         record->length <= geometry->maximum_x &&
         (uint64_t)record->low_remainder <= low_mask(low_bits) &&
         (uint64_t)record->extension <= low_mask(record->length) &&
         ((!backyard && record->crumb == 0u) ||
          (backyard && record->crumb < 16u));
}

static uint32_t vx_usable_bits(const bcf_x_geometry_t *geometry) {
#ifdef DRAUGR_BCF_TESTING
  if (geometry->usable_bits_override != 0u)
    return geometry->usable_bits_override;
#endif
  /* BCF52TX reserves only byte 63's high bit for the lock. Its low seven
   * bits remain payload, so the concurrently protected layout has 511 data
   * bits rather than discarding a full byte. */
  return geometry->concurrent ? 511u : 512u;
}

typedef struct {
  uint32_t length_bits;
  uint32_t low_remainder_bits;
  uint32_t usable_bits;
  uint32_t front_record_bits;
  uint32_t back_record_bits;
  uint32_t front_capacity;
  uint32_t back_capacity;
} vx_level_layout_t;

/* The constructor and its arithmetic proof share this level-specific maximum
 * record layout. A resident may use fewer extension bits; these widths define
 * the maximum-width per-bucket fit from which the X API's normalization
 * capacity is calculated, not a global admission guarantee. */
static bool vx_level_layout(const bcf_x_geometry_t *geometry,
                            uint32_t expansion_level,
                            vx_level_layout_t *layout) {
  if (geometry == NULL || layout == NULL || geometry->minibuckets == 0u ||
      geometry->base_remainder_bits == 0u ||
      expansion_level > geometry->maximum_x ||
      expansion_level >= geometry->base_remainder_bits)
    return false;
  const uint32_t length_bits = vx_length_bits(expansion_level);
  const uint32_t usable_bits = vx_usable_bits(geometry);
  const uint32_t front_record_bits = geometry->base_remainder_bits;
  const uint32_t back_record_bits = front_record_bits + 4u;
  const uint32_t front_footprint = 1u + length_bits + front_record_bits;
  const uint32_t back_footprint = 1u + length_bits + back_record_bits;
  *layout = (vx_level_layout_t){
      .length_bits = length_bits,
      .low_remainder_bits =
          geometry->base_remainder_bits - expansion_level,
      .usable_bits = usable_bits,
      .front_record_bits = front_record_bits,
      .back_record_bits = back_record_bits,
      .front_capacity =
          usable_bits <= geometry->minibuckets
              ? 0u
              : (usable_bits - geometry->minibuckets) / front_footprint,
      .back_capacity =
          usable_bits <= geometry->minibuckets
              ? 0u
              : (usable_bits - geometry->minibuckets) / back_footprint,
  };
  return true;
}

/* Keep BMI2 local to target-attributed helpers: the X source remains
 * baseline-x86 compilable, while capable CPUs use PDEP at runtime. */
#if defined(BCF_X_BMI2_DISPATCH)
__attribute__((target("bmi2"))) static uint32_t
vx_select_set_bit_bmi2_trusted(uint64_t bits, uint32_t ordinal) {
  uint64_t selected = _pdep_u64(UINT64_C(1) << ordinal, bits);
  /* The common checked boundary proves ordinal < popcount(bits), so PDEP
   * deposits into an existing set-bit position. selected is nonzero and ctz
   * is defined. */
  assert(selected != 0u);
  return (uint32_t)__builtin_ctzll(selected);
}

static bool vx_cpu_has_bmi2(void) {
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH)
  /* X constructors publish the shared immutable feature table before this
   * selector is reachable, so rank-select performs no CPUID-style probe. */
  return bcf_runtime_dispatch_has_bmi2();
#else
  /* The no-runtime-dispatch build deliberately keeps the portable selector.
   * It must not execute feature probing on every rank-select operation. */
  return false;
#endif
}

#endif

/* PRECONDITION: ordinal < popcount(bits). Thus bits is nonzero, the selected
 * one-hot bit exists, and every ctz below receives a nonzero operand.
 * Untrusted metadata must enter through vx_select_set_bit_checked(). */
static uint32_t vx_select_set_bit_trusted(uint64_t bits, uint32_t ordinal) {
#if defined(__CBMC__) && defined(BCF_CBMC_X_PREPARE_IMPORT_POPULATION)
  /* The later orchestration proof uses numeric word summaries; its callback
   * asserts the exact word and ordinal domain. The full-bit selector proof
   * retains all original preconditions and executes the implementation. */
  return bcf_cbmc_prepare_select(bits, ordinal);
#else
#ifdef __CPROVER__
  __CPROVER_assert(bits != 0u,
                   "X rank-select requires a nonempty candidate bitset");
  __CPROVER_assert(ordinal < (uint32_t)__builtin_popcountll(bits),
                   "X rank-select ordinal must exist");
#endif
#if defined(__CBMC__) && defined(BCF_CBMC_X_PREPARE_IMPORT_SELECT)
  /* Earlier full-width selector contract; only later metadata/producer
   * proofs select this binding. See bcf_cbmc_x_prepare_contracts.h. */
  return bcf_cbmc_prepare_select(bits, ordinal);
#else
#if defined(BCF_X_BMI2_DISPATCH)
  if (vx_cpu_has_bmi2())
    return vx_select_set_bit_bmi2_trusted(bits, ordinal);
#endif
  uint32_t position = 0u;
  uint32_t lower_count = (uint32_t)__builtin_popcount((uint32_t)bits);
  if (ordinal >= lower_count) {
    bits >>= 32u;
    ordinal -= lower_count;
    position = 32u;
  }
  lower_count = (uint32_t)__builtin_popcount((uint32_t)bits & 0xffffu);
  if (ordinal >= lower_count) {
    bits >>= 16u;
    ordinal -= lower_count;
    position += 16u;
  }
  lower_count = (uint32_t)__builtin_popcount((uint32_t)bits & 0xffu);
  if (ordinal >= lower_count) {
    bits >>= 8u;
    ordinal -= lower_count;
    position += 8u;
  }
  while (ordinal != 0u) {
    bits &= bits - 1u;
    --ordinal;
  }
#if defined(__CBMC__) && defined(BCF_CBMC_X_PREPARE_MUTATE_SELECT)
  return (position + (uint32_t)__builtin_ctzll(bits)) ^ 1u;
#else
  return position + (uint32_t)__builtin_ctzll(bits);
#endif
#endif
#endif
}

static bool vx_select_set_bit_checked(uint64_t bits, uint32_t ordinal,
                                      uint32_t *position) {
  if (position == NULL || ordinal >= (uint32_t)__builtin_popcountll(bits))
    return false;
  *position = vx_select_set_bit_trusted(bits, ordinal);
  return true;
}

/* Locate one minibucket's unary run and the end of the quotient metadata.
 * Scanning zero ranks a word at a time avoids a data-dependent branch for
 * every occupied slot while preserving the exact on-bucket representation.
 * A one-off AArch64 screen of a fixed two-word 53/52/36 parser covered
 * initial and grown X tables on Cortex-A720/A520. It had no aggregate median
 * gain (+0.11%) and a repeatable -20.6% case, so keep this generic parser.
 * An AMD 9600X paired-BMI2 separator trial saved less than 0.6% of insertion
 * instructions across X profiles/levels, without a repeatable cycle gain;
 * twenty dense TX pairs regressed about 3%. Keep independent selections.
 * A separate end-only insertion parser omitted the unused preceding rank.
 * Twenty paired AMD 9600X trials saved about 1% of fill instructions but
 * gave no consistent cycle gain across levels and mixed-width churn. Keep
 * the shared checked run parser rather than another insertion-only variant. */
static bool vx_metadata_range(
    const uint8_t bucket[64], uint32_t usable_bits, uint32_t minibuckets,
    uint32_t target, uint32_t *metadata_end, uint32_t *record_count,
    uint32_t *target_begin, uint32_t *target_end) {
#if defined(__CBMC__) && defined(BCF_CBMC_X_DELETE_SCAN)
  /* Import the earlier complete metadata family, not a deletion result. */
  return bcf_cbmc_delete_metadata(bucket, usable_bits, minibuckets, target,
      metadata_end, record_count, target_begin, target_end);
#elif defined(__CBMC__) && defined(BCF_CBMC_X_PREPARE_IMPORT_SUMMARIES)
  return bcf_cbmc_prepare_metadata_summary(bucket, usable_bits, minibuckets,
      target, metadata_end, record_count, target_begin, target_end);
#else
  if (bucket == NULL || minibuckets == 0u || target >= minibuckets ||
      metadata_end == NULL || record_count == NULL || target_begin == NULL ||
      target_end == NULL || usable_bits > 512u)
    return false;

  const uint32_t previous_ordinal = target == 0u ? UINT32_MAX : target - 1u;
  const uint32_t final_ordinal = minibuckets - 1u;
  uint32_t previous_position = UINT32_MAX;
  uint32_t target_position = UINT32_MAX;
  uint32_t final_position = UINT32_MAX;
  uint32_t zero_base = 0u;

  const uint32_t usable_bytes = (usable_bits + 7u) / 8u;
  for (uint32_t byte = 0u; byte < usable_bytes; byte += 8u) {
    uint32_t bytes = usable_bytes - byte;
    if (bytes > 8u)
      bytes = 8u;
    uint64_t word = 0u;
    if (bytes == 8u) {
      word = x_load_le64(bucket + byte);
    } else {
      for (uint32_t i = 0u; i < bytes; ++i)
        word |= (uint64_t)bucket[byte + i] << (i * 8u);
    }
    uint32_t available_bits = bytes * 8u;
    if (byte * 8u + available_bits > usable_bits)
      available_bits = usable_bits - byte * 8u;
    uint64_t zeros = ~word & low_mask(available_bits);
#if defined(__CBMC__) && defined(BCF_CBMC_X_PREPARE_IMPORT_POPULATION)
    uint32_t zero_count = bcf_cbmc_prepare_population(zeros);
#else
    uint32_t zero_count = (uint32_t)__builtin_popcountll(zeros);
#endif
    if (previous_ordinal != UINT32_MAX &&
        previous_ordinal >= zero_base &&
        previous_ordinal < zero_base + zero_count)
      previous_position =
          byte * 8u +
          vx_select_set_bit_trusted(zeros, previous_ordinal - zero_base);
    if (target >= zero_base && target < zero_base + zero_count)
      target_position =
          byte * 8u +
          vx_select_set_bit_trusted(zeros, target - zero_base);
    if (final_ordinal >= zero_base &&
        final_ordinal < zero_base + zero_count)
      final_position =
          byte * 8u +
          vx_select_set_bit_trusted(zeros, final_ordinal - zero_base);
    zero_base += zero_count;
    if (zero_base >= minibuckets)
      break;
  }

  if (target_position == UINT32_MAX || final_position == UINT32_MAX ||
      (target != 0u && previous_position == UINT32_MAX))
    return false;
  *metadata_end = final_position + 1u;
  *record_count = *metadata_end - minibuckets;
  *target_begin =
      target == 0u ? 0u : previous_position + 1u - target;
  *target_end = target_position - target;
  return *target_begin <= *target_end && *target_end <= *record_count;
#endif
}

typedef struct {
  uint16_t low_remainder;
  uint8_t minibucket;
  uint8_t extension;
  uint8_t length;
  uint8_t crumb;
} vx_compact_record_t;

_Static_assert(sizeof(vx_compact_record_t) == 6u,
               "variable-X mutation scratch records must remain compact");

static void x_lengths_or_zeroed_fitted(uint8_t *data, uint32_t bit,
                                       const vx_compact_record_t records[64],
                                       uint32_t count, uint32_t length_bits) {
  if (length_bits == 0u)
    return;
  if (length_bits == 2u) {
    uint64_t lo = 0u, hi = 0u;
    for (uint32_t i = 0u; i < count; ++i) {
      if (i < 32u)
        lo |= (uint64_t)records[i].length << (i * 2u);
      else
        hi |= (uint64_t)records[i].length << ((i - 32u) * 2u);
    }
    x_or_length2_tags_into_zeroed_range(data, bit, count, lo, hi);
    return;
  }
  x_zeroed_writer_t writer = x_zeroed_writer_begin(data, bit);
  for (uint32_t i = 0u; i < count; ++i)
    x_zeroed_writer_put(&writer, records[i].length, length_bits);
  x_zeroed_writer_finish(&writer);
}

static bcf_x_record_t vx_widen_record(const vx_compact_record_t *record) {
  return (bcf_x_record_t){.minibucket = record->minibucket,
                          .low_remainder = record->low_remainder,
                          .extension = record->extension,
                          .length = record->length,
                          .crumb = record->crumb};
}

static vx_compact_record_t vx_narrow_record(const bcf_x_record_t *record) {
  return (vx_compact_record_t){.low_remainder =
                                  (uint16_t)record->low_remainder,
                               .minibucket = (uint8_t)record->minibucket,
                               .extension = (uint8_t)record->extension,
                               .length = (uint8_t)record->length,
                               .crumb = (uint8_t)record->crumb};
}

static bool vx_compact_matches(const vx_compact_record_t *record,
                               const bcf_x_record_t *query, bool backyard) {
  return record->low_remainder == query->low_remainder &&
         (!backyard || record->crumb == query->crumb) &&
         bcf_x_extension_matches(record->extension, record->length,
                                 query->extension);
}

static inline bool vx_table_metadata_extent(const uint8_t bucket[64],
                                            uint32_t minibuckets,
                                            uint32_t *lengths, uint32_t *count);

static inline uint32_t vx_decode_occupied_word(
    uint64_t occupied, uint32_t base, uint32_t decoded_count,
    vx_compact_record_t records[restrict 64]) {
  while (occupied != 0u) {
    uint32_t position = base + (uint32_t)__builtin_ctzll(occupied);
    records[decoded_count].minibucket = (uint8_t)(position - decoded_count);
    decoded_count++;
    occupied &= occupied - 1u;
  }
  return decoded_count;
}

static bool vx_decode_records(const uint8_t bucket[restrict 64],
                              const bcf_x_geometry_t *geometry, bool backyard,
                              uint32_t expansion_level, bool trusted,
                              uint32_t required_minibucket,
                              uint32_t known_lengths, uint32_t known_count,
                              vx_compact_record_t records[restrict 64],
                              uint32_t *count, uint32_t *used_bits) {
  if (!trusted && (bucket == NULL || geometry == NULL || records == NULL ||
                   count == NULL || expansion_level > geometry->maximum_x ||
                   expansion_level >= geometry->base_remainder_bits))
    return false;
  uint32_t usable = vx_usable_bits(geometry);
  uint32_t lengths = 0u, n = 0u;
  uint32_t decoded_count = 0u;
  bool required_present = false;
  bool found_extent = false;
  uint32_t zero_base = 0u;
  const uint32_t final_zero = geometry->minibuckets - 1u;
  if (trusted) {
    if (known_lengths != UINT32_MAX) {
      lengths = known_lengths;
      n = known_count;
    } else if (!vx_table_metadata_extent(bucket, geometry->minibuckets,
                                         &lengths, &n)) {
      return false;
    }
    uint64_t occupied =
        x_load_le64(bucket) & low_mask(lengths < 64u ? lengths : 64u);
    if (required_minibucket >= geometry->minibuckets) {
      decoded_count =
          vx_decode_occupied_word(occupied, 0u, decoded_count, records);
      if (lengths > 64u) {
        occupied = x_load_le64(bucket + 8u) & low_mask(lengths - 64u);
        decoded_count =
            vx_decode_occupied_word(occupied, 64u, decoded_count, records);
      }
      required_present = true;
    } else {
      while (occupied != 0u) {
        uint32_t position = (uint32_t)__builtin_ctzll(occupied);
        uint32_t minibucket = position - decoded_count;
        records[decoded_count++].minibucket = (uint8_t)minibucket;
        required_present |= minibucket == required_minibucket;
        occupied &= occupied - 1u;
      }
      if (lengths > 64u) {
        occupied = x_load_le64(bucket + 8u) & low_mask(lengths - 64u);
        while (occupied != 0u) {
          uint32_t position = 64u + (uint32_t)__builtin_ctzll(occupied);
          uint32_t minibucket = position - decoded_count;
          records[decoded_count++].minibucket = (uint8_t)minibucket;
          required_present |= minibucket == required_minibucket;
          occupied &= occupied - 1u;
        }
      }
    }
    found_extent = true;
  } else {
    for (uint32_t base = 0u; base < usable; base += 64u) {
      uint32_t width = usable - base;
      if (width > 64u)
        width = 64u;
      uint64_t word;
      if (width == 64u) {
        word = x_load_le64(bucket + (base >> 3u));
      } else {
        word = 0u;
        uint32_t bytes = (width + 7u) >> 3u;
        for (uint32_t i = 0u; i < bytes; ++i)
          word |= (uint64_t)bucket[(base >> 3u) + i] << (i * 8u);
      }
      word &= low_mask(width);
      uint64_t zeros = ~word & low_mask(width);
      uint32_t zero_count = (uint32_t)__builtin_popcountll(zeros);
      bool final_here = final_zero < zero_base + zero_count;
      if (final_here) {
        width =
            vx_select_set_bit_trusted(zeros, final_zero - zero_base) + 1u;
        lengths = base + width;
        if (!trusted && lengths < geometry->minibuckets)
          return false;
        n = lengths - geometry->minibuckets;
        if (!trusted && n > 64u)
          return false;
      }
      uint64_t occupied = word & low_mask(width);
      while (occupied != 0u) {
        uint32_t position = base + (uint32_t)__builtin_ctzll(occupied);
        uint32_t minibucket = position - decoded_count;
        if (!trusted &&
            (decoded_count >= 64u || minibucket >= geometry->minibuckets))
          return false;
        records[decoded_count++].minibucket = (uint8_t)minibucket;
        required_present |= minibucket == required_minibucket;
        occupied &= occupied - 1u;
      }
      if (final_here) {
        found_extent = true;
        break;
      }
      zero_base += zero_count;
    }
  }
  if (!trusted && (!found_extent || decoded_count != n))
    return false;
  if (required_minibucket < geometry->minibuckets && !required_present) {
    *count = 0u;
    if (used_bits != NULL)
      *used_bits = 0u;
    return true;
  }
  const uint32_t length_bits = vx_length_bits(expansion_level);
  uint32_t payload = lengths + n * length_bits;
  if (!trusted && payload > usable)
    return false;
  uint32_t low_bits = geometry->base_remainder_bits - expansion_level;
  uint32_t low_bits_mask = (uint32_t)low_mask(low_bits);
  /* Profiles use at most 16 low remainder bits; the level-dependent length
   * code bounds retained X to 3, and a backyard crumb to 4 bits. */
  assert(low_bits <= 16u);
  if (backyard) {
    for (uint32_t i = 0u; i < n; i++) {
      uint32_t length = x_length_get(bucket, lengths + i * length_bits,
                                     length_bits);
      uint32_t width = low_bits + length + 4u;
      if (!trusted &&
          (length > expansion_level || length > geometry->maximum_x ||
           payload > usable || width > usable - payload))
        return false;
      uint32_t packed = trusted ? x_bits_get_record(bucket, payload, width)
                                : x_bits_get(bucket, payload, width);
      records[i].low_remainder = (uint16_t)(packed & low_bits_mask);
      uint32_t upper = x_shr_u32(packed, low_bits);
      records[i].extension = (uint8_t)(upper & (uint32_t)low_mask(length));
      records[i].length = (uint8_t)length;
        records[i].crumb = (uint8_t)x_shr_u32(upper, length);
      payload += width;
    }
  } else {
    for (uint32_t i = 0u; i < n; i++) {
      uint32_t length = x_length_get(bucket, lengths + i * length_bits,
                                     length_bits);
      uint32_t width = low_bits + length;
      if (!trusted &&
          (length > expansion_level || length > geometry->maximum_x ||
           payload > usable || width > usable - payload))
        return false;
      uint32_t packed = trusted ? x_bits_get_record(bucket, payload, width)
                                : x_bits_get(bucket, payload, width);
      records[i].low_remainder = (uint16_t)(packed & low_bits_mask);
      records[i].extension = (uint8_t)x_shr_u32(packed, low_bits);
      records[i].length = (uint8_t)length;
      records[i].crumb = 0u;
      payload += width;
    }
  }
  *count = n;
  if (used_bits != NULL)
    *used_bits = payload;
  return true;
}

/* Table mutation operates only on buckets produced by this implementation.
 * Keep that canonical path separate from the public checked decoder so its
 * record loops contain neither format-validation branches nor a per-record
 * trusted/checked selection. */
static bool vx_decode_records_trusted(
    const uint8_t bucket[restrict 64], const bcf_x_geometry_t *geometry,
    bool backyard, uint32_t expansion_level, uint32_t required_minibucket,
    uint32_t known_lengths, uint32_t known_count,
    vx_compact_record_t records[restrict 64], uint32_t *count,
    uint32_t *used_bits) {
  uint32_t lengths = 0u, n = 0u;
    if (known_lengths != UINT32_MAX) {
      lengths = known_lengths;
      n = known_count;
    } else if (!vx_table_metadata_extent(bucket, geometry->minibuckets,
                                         &lengths, &n)) {
      return false;
    }

  uint32_t decoded_count = 0u;
  bool required_present = required_minibucket >= geometry->minibuckets;
  uint64_t occupied =
      x_load_le64(bucket) & low_mask(lengths < 64u ? lengths : 64u);
  if (required_present) {
    decoded_count =
        vx_decode_occupied_word(occupied, 0u, decoded_count, records);
    if (lengths > 64u) {
      occupied = x_load_le64(bucket + 8u) & low_mask(lengths - 64u);
      (void)vx_decode_occupied_word(occupied, 64u, decoded_count, records);
    }
  } else {
    while (occupied != 0u) {
      uint32_t position = (uint32_t)__builtin_ctzll(occupied);
      uint32_t minibucket = position - decoded_count;
      records[decoded_count++].minibucket = (uint8_t)minibucket;
      required_present |= minibucket == required_minibucket;
      occupied &= occupied - 1u;
    }
    if (lengths > 64u) {
      occupied = x_load_le64(bucket + 8u) & low_mask(lengths - 64u);
      while (occupied != 0u) {
        uint32_t position = 64u + (uint32_t)__builtin_ctzll(occupied);
        uint32_t minibucket = position - decoded_count;
        records[decoded_count++].minibucket = (uint8_t)minibucket;
        required_present |= minibucket == required_minibucket;
        occupied &= occupied - 1u;
      }
    }
  }

  if (!required_present) {
    *count = 0u;
    if (used_bits != NULL)
      *used_bits = 0u;
    return true;
  }

  const uint32_t length_bits = vx_length_bits(expansion_level);
  uint32_t payload = lengths + n * length_bits;
  uint32_t low_bits = geometry->base_remainder_bits - expansion_level;
  uint32_t low_bits_mask = (uint32_t)low_mask(low_bits);
  /* Canonical records have the same bounded fields as the checked decoder:
   * at most 16 low bits, at most two length-code bits, and a four-bit crumb. */
  assert(low_bits <= 16u);
  if (backyard) {
    for (uint32_t i = 0u; i < n; ++i) {
      uint32_t length = x_length_get_record(bucket,
                                            lengths + i * length_bits,
                                            length_bits);
      uint32_t packed = x_bits_get_record(
          bucket, payload, low_bits + length + 4u);
      records[i].low_remainder = (uint16_t)(packed & low_bits_mask);
      uint32_t upper = x_shr_u32(packed, low_bits);
      records[i].extension = (uint8_t)(upper & (uint32_t)low_mask(length));
      records[i].length = (uint8_t)length;
        records[i].crumb = (uint8_t)x_shr_u32(upper, length);
      payload += low_bits + length + 4u;
    }
  } else {
    for (uint32_t i = 0u; i < n; ++i) {
      uint32_t length = x_length_get_record(bucket,
                                            lengths + i * length_bits,
                                            length_bits);
      uint32_t packed =
          x_bits_get_record(bucket, payload, low_bits + length);
      records[i].low_remainder = (uint16_t)(packed & low_bits_mask);
      records[i].extension = (uint8_t)x_shr_u32(packed, low_bits);
      records[i].length = (uint8_t)length;
      records[i].crumb = 0u;
      payload += low_bits + length;
    }
  }
  *count = n;
  if (used_bits != NULL)
    *used_bits = payload;
  return true;
}

/* The caller has validated ordering, representability and bit fit. Output is
 * exclusive private storage or a nonconcurrent bucket; threaded live
 * publication stays in the wrapper below. */
static inline __attribute__((always_inline)) void vx_encode_records_zeroed_fitted(
    uint8_t output[restrict 64], const bcf_x_geometry_t *geometry, bool backyard,
    uint32_t expansion_level, const vx_compact_record_t records[restrict 64],
    uint32_t count) {
  memset(output, 0, 64u);
  uint64_t unary_lo = 0u;
  uint64_t unary_hi = 0u;
  const uint32_t length_bits = vx_length_bits(expansion_level);
  uint32_t lengths = geometry->minibuckets + count;
  if (lengths <= 64u) {
    for (uint32_t i = 0u; i < count; ++i) {
      uint32_t bit = i + records[i].minibucket;
      unary_lo |= UINT64_C(1) << bit;
    }
  } else {
    uint32_t low_count = count < 32u ? count : 32u;
    for (uint32_t i = 0u; i < low_count; ++i) {
      uint32_t bit = i + records[i].minibucket;
      if (bit < 64u)
        unary_lo |= UINT64_C(1) << bit;
      else
        unary_hi |= UINT64_C(1) << (bit - 64u);
    }
    for (uint32_t i = 32u; i < count; ++i) {
      uint32_t bit = i + records[i].minibucket;
      if (bit < 64u)
        unary_lo |= UINT64_C(1) << bit;
      else
        unary_hi |= UINT64_C(1) << (bit - 64u);
    }
  }
  x_store_le64(output, unary_lo);
  x_store_le64(output + sizeof(unary_lo), unary_hi);
  x_lengths_or_zeroed_fitted(output, lengths, records, count, length_bits);
  uint32_t payload = lengths + count * length_bits;
  uint32_t low_bits = geometry->base_remainder_bits - expansion_level;
  x_zeroed_writer_t writer = x_zeroed_writer_begin(output, payload);
  if (backyard) {
    for (uint32_t i = 0u; i < count; i++) {
      uint32_t packed = (uint32_t)records[i].low_remainder |
                        ((uint32_t)records[i].extension << low_bits) |
                        ((uint32_t)records[i].crumb
                         << (low_bits + records[i].length));
      uint32_t width = low_bits + records[i].length + 4u;
      x_zeroed_writer_put(&writer, packed, width);
    }
  } else {
    for (uint32_t i = 0u; i < count; i++) {
      uint32_t packed = (uint32_t)records[i].low_remainder |
                        ((uint32_t)records[i].extension << low_bits);
      uint32_t width = low_bits + records[i].length;
      x_zeroed_writer_put(&writer, packed, width);
    }
  }
  x_zeroed_writer_finish(&writer);
}

static bool vx_encode_records_fitted(uint8_t bucket[restrict 64],
                                     const bcf_x_geometry_t *geometry,
                                     bool backyard,
                                     uint32_t expansion_level,
                                     const vx_compact_record_t
                                         records[restrict 64],
                                     uint32_t count) {
  _Alignas(64) uint8_t image[64];
  uint8_t *output = geometry->concurrent ? image : bucket;
  vx_encode_records_zeroed_fitted(output, geometry, backyard, expansion_level,
                                  records, count);
  if (geometry->concurrent) {
    /* Byte 63 carries both payload bits 504..510 and the high lock bit.
     * Rebuild payload in a private image, then preserve the live lock state
     * with an atomic byte store; no ordinary access races with lock RMWs. */
    uint8_t lock = __atomic_load_n(bucket + 63u, __ATOMIC_RELAXED) &
                   BCF_X_LOCK_MASK;
    memcpy(bucket, image, 63u);
    __atomic_store_n(bucket + 63u,
                     lock | (image[63] & BCF_X_PAYLOAD_MASK),
                     __ATOMIC_RELAXED);
  }
  return true;
}

#if defined(DRAUGR_BCF_TESTING) || \
    (defined(__aarch64__) && !defined(__CPROVER__))
/* One-off Cortex-A720 qualification removed the scratch image and terminal
 * atomic publication from exclusive private growth/sparse-merge front seeds.
 * Forty fresh pairs at 8K fronts saved 0.35--0.80% complete threaded growth
 * cycles across scalar, NEON and native builds; migration instructions fell
 * 0.4--1.9%. Point-insertion controls were mixed, so these numbers describe
 * growth events rather than a general point-operation gain.
 * The ignored raw experiment files are not part of the source checkout.
 *
 * Only unpublished bulk candidates reach this binding. An anomalous lock
 * bit retains the former encoder's preservation behavior rather than hiding
 * an invalid state by clearing it. No live caller uses ordinary byte63 stores. */
static bool vx_encode_records_private_fitted(
    uint8_t bucket[restrict 64], const bcf_x_geometry_t *geometry, bool backyard,
    uint32_t expansion_level, const vx_compact_record_t records[restrict 64],
    uint32_t count) {
  if (geometry->concurrent &&
      (__atomic_load_n(bucket + 63u, __ATOMIC_RELAXED) & BCF_X_LOCK_MASK))
    return vx_encode_records_fitted(bucket, geometry, backyard, expansion_level,
                                     records, count);
  vx_encode_records_zeroed_fitted(bucket, geometry, backyard, expansion_level,
                                  records, count);
  return true;
}

#endif

/* Publish a complete staged bucket image.  For BCF52TX byte 63 shares seven
 * payload bits with the lock bit, so ordinary writes must exclude it and the
 * final update preserves the lock with an atomic store.  The caller owns the
 * bucket lock when one exists. */
static void vx_bucket_publish_staged(uint8_t bucket[64],
                                     const bcf_x_geometry_t *geometry,
                                     const uint8_t staged[64]) {
  if (!geometry->concurrent) {
    memcpy(bucket, staged, 64u);
    return;
  }
  uint8_t lock = __atomic_load_n(bucket + 63u, __ATOMIC_RELAXED) &
                 BCF_X_LOCK_MASK;
  memcpy(bucket, staged, 63u);
  __atomic_store_n(bucket + 63u,
                   lock | (staged[63] & BCF_X_PAYLOAD_MASK),
                   __ATOMIC_RELAXED);
}

/* A BCF52TX bucket's terminal byte combines seven payload bits with the
 * atomic lock bit.  The lock owner may stage the complete logical image, but
 * a waiting contender can still atomically inspect that byte.  Keep the
 * source read atomic so a 64-byte copy never overlaps the lock object with an
 * ordinary access. */
static inline void vx_bucket_copy_staged(uint8_t staged[64],
                                         const uint8_t bucket[64],
                                         const bcf_x_geometry_t *geometry) {
  if (!geometry->concurrent) {
    memcpy(staged, bucket, 64u);
    return;
  }
  memcpy(staged, bucket, 63u);
  staged[63] = __atomic_load_n(bucket + 63u, __ATOMIC_RELAXED);
}

/* Fast path for a fitted insert.  The representation is three contiguous
 * bitstreams: unary metadata, record-length codes, and variable-width
 * payloads.  Shifting the suffix of each stream preserves every existing
 * record bit-for-bit, avoids materializing 64 scratch records, and publishes
 * only after the complete staged image fits.  Overflows and malformed raw
 * buckets deliberately fall back to the checked rebuild implementation. */
/* A front-only insertion view is valid only until the owning front changes.
 * It deliberately carries bit offsets rather than decoded records: the common
 * below-threshold path needs one target run and two packed length sums, not a
 * materialized 64-record snapshot. */
typedef struct {
  uint32_t target_minibucket;
  uint32_t metadata_extent;
  uint32_t count;
  uint32_t target_end;
  uint32_t length_bits;
  uint32_t total_extension_bits;
  uint32_t prefix_extension_bits;
  uint32_t payload_begin;
  uint32_t used_bits;
  uint32_t insertion_payload_bit;
} vx_front_insert_view_t;

/* A fitting X bucket has at most 64 records and 53 separators. Select
 * the target and final separators directly. Insertion appends to a run,
 * so only an overflow needs the start of the last occupied run. */
static bool x_insert_extent(const uint8_t bucket[64], uint32_t minis,
                            uint32_t target, uint32_t *extent,
                            uint32_t *count, uint32_t *end) {
  if (target >= minis)
    return false;
  const uint64_t lo = ~x_load_le64(bucket);
  const uint64_t hi = ~x_load_le64(bucket + 8u);
  const uint32_t n = (uint32_t)__builtin_popcountll(lo);
  if (n < minis && minis - n > (uint32_t)__builtin_popcountll(hi))
    return false;
  *extent = 1u + (minis <= n
      ? vx_select_set_bit_trusted(lo, minis - 1u)
      : 64u + vx_select_set_bit_trusted(hi, minis - n - 1u));
  *count = *extent - minis;
  *end = (target < n ? vx_select_set_bit_trusted(lo, target)
                     : 64u + vx_select_set_bit_trusted(hi, target - n)) - target;
  return true;
}

/* Insertions need both the payload offset and the total bit budget.
 * A tag is one bit at level one and two bits thereafter. The complete
 * stream occupies at most two words and ends well before the TX lock. */
static inline uint32_t x_tag_sum(uint64_t tags) {
  const uint64_t odd = UINT64_C(0xaaaaaaaaaaaaaaaa);
  return (uint32_t)__builtin_popcountll(tags) +
         (uint32_t)__builtin_popcountll(tags & odd);
}

static bool x_insert_lengths(const uint8_t *data, uint32_t bit, uint32_t count,
                             uint32_t end, uint32_t bits, uint32_t maximum,
                             uint32_t *prefix, uint32_t *total) {
  if (bits == 0u) {
    *prefix = *total = 0u;
    return true;
  }
  const uint32_t offset = bit & 7u;
  const uint8_t *p = data + (bit >> 3u);
  const uint64_t middle = x_load_le64(p + 8u);
  uint64_t lo = x_load_le64(p) >> offset;
  if (offset)
    lo |= middle << (64u - offset);
  if (bits == 1u) {
    *prefix = (uint32_t)__builtin_popcountll(lo & low_mask(end));
    *total = (uint32_t)__builtin_popcountll(lo & low_mask(count));
    return true;
  }
  uint64_t hi = 0u;
  if (count > 32u) {
    hi = middle >> offset;
    if (offset)
      hi |= x_load_le64(p + 16u) << (64u - offset);
    hi &= low_mask(2u * count - 64u);
  } else {
    lo &= low_mask(2u * count);
  }
  if (maximum == 2u &&
      (((lo & (lo >> 1u)) | (hi & (hi >> 1u))) & UINT64_C(0x5555555555555555)))
    return false;
  const uint32_t lower = x_tag_sum(lo);
  *total = lower + x_tag_sum(hi);
  *prefix = end <= 32u ? x_tag_sum(lo & low_mask(2u * end))
                       : lower + x_tag_sum(hi & low_mask(2u * end - 64u));
  return true;
}

/* A positive fit_threshold permits an upper bound on used_bits and
 * total_extension_bits only below that threshold. These callers insert
 * directly and consume only the exact prefix offset and a fit check.
 * Cutoff, victim and overflow consumers always receive exact lengths. */
static bool vx_front_prepare_insert_impl(const uint8_t front[64],
                                         const bcf_x_geometry_t *geometry,
                                         uint32_t expansion_level,
                                         uint32_t target_minibucket,
                                         uint32_t fit_threshold,
                                         vx_front_insert_view_t *view) {
  if (front == NULL || geometry == NULL || view == NULL ||
      expansion_level > geometry->maximum_x ||
      target_minibucket >= geometry->minibuckets)
    return false;

  const uint32_t usable = vx_usable_bits(geometry);
  uint32_t lengths, count, target_end;
  if (!x_insert_extent(front, geometry->minibuckets, target_minibucket,
                       &lengths, &count, &target_end) ||
      count >= 64u)
    return false;

  const uint32_t length_bits = vx_length_bits(expansion_level);
  const uint32_t maximum_length = expansion_level < geometry->maximum_x
                                      ? expansion_level
                                      : geometry->maximum_x;
  uint32_t total_extensions = 0u, prefix_extensions = 0u;
#if defined(__SIZEOF_INT128__)
  /* At level three every tag is legal. Below the reference count even
   * all-longest tags fit, and the first 32 tags occupy just one word.
   * Keep level two on the checked path to reject the reserved code. */
  if (maximum_length == 3u && count < fit_threshold && target_end <= 32u) {
    const uint8_t *p = front + (lengths >> 3u);
    const uint32_t offset = lengths & 7u;
    uint64_t tags = x_load_le64(p) >> offset;
    if (offset)
      tags |= (uint64_t)p[8] << (64u - offset);
    prefix_extensions = x_tag_sum(tags & low_mask(2u * target_end));
    total_extensions = count * 3u;
  } else
#endif
  {
    (void)fit_threshold;
    if (!x_insert_lengths(front, lengths, count, target_end, length_bits,
                          maximum_length, &prefix_extensions, &total_extensions))
      return false;
  }

  const uint32_t low_bits = geometry->base_remainder_bits - expansion_level;
  const uint32_t payload_begin = lengths + count * length_bits;
  const uint64_t payload_bits =
      (uint64_t)count * low_bits + total_extensions;
  if (payload_begin > usable || payload_bits > usable - payload_begin)
    return false;
  const uint32_t used_bits = payload_begin + (uint32_t)payload_bits;
  const uint64_t prefix_payload =
      (uint64_t)target_end * low_bits + prefix_extensions;
  if (prefix_payload > payload_bits)
    return false;

  *view = (vx_front_insert_view_t){
      .target_minibucket = target_minibucket,
      .metadata_extent = lengths,
      .count = count,
      .target_end = target_end,
      .length_bits = length_bits,
      .total_extension_bits = total_extensions,
      .prefix_extension_bits = prefix_extensions,
      .payload_begin = payload_begin,
      .used_bits = used_bits,
      .insertion_payload_bit =
          lengths + 1u + (count + 1u) * length_bits +
          (uint32_t)prefix_payload,
  };
#if defined(__CBMC__) && defined(BCF_CBMC_X_PREPARE_MUTATE_OFFSET)
  ++view->insertion_payload_bit;
#endif
  return true;
}

static bool vx_front_prepare_insert(const uint8_t front[64],
                                    const bcf_x_geometry_t *geometry,
                                    uint32_t expansion_level,
                                    uint32_t target_minibucket,
                                    vx_front_insert_view_t *view) {
  return vx_front_prepare_insert_impl(front, geometry, expansion_level,
                                      target_minibucket, 0u, view);
}

/* Insert in destination coordinates. The low word holds the next output
 * word. Above it are the bits displaced by earlier insertions, at most
 * 1 unary bit, 2 tag bits and 20 payload bits. Consume each staged word
 * once, even when two or three insertions land in the same word. */
#if defined(__SIZEOF_INT128__)
typedef struct {
  __uint128_t pending;
  uint32_t word;
  uint32_t shift;
} x_insert_stream_t;

static inline void x_insert_advance(uint8_t image[64], x_insert_stream_t *s,
                                    uint32_t word) {
  while (s->word < word) {
    x_store_le64(image + 8u * s->word, (uint64_t)s->pending);
    ++s->word;
    s->pending = (s->pending >> 64u) |
        ((__uint128_t)x_load_le64(image + 8u * s->word) << s->shift);
  }
}

static inline void x_insert_field(uint8_t image[64], x_insert_stream_t *s,
                                  uint32_t bit, uint32_t width, uint32_t value) {
  x_insert_advance(image, s, bit >> 6u);
  const uint32_t offset = bit & 63u;
  const uint64_t prefix = (uint64_t)s->pending & low_mask(offset);
  s->pending = ((s->pending ^ prefix) << width) | prefix |
               ((__uint128_t)value << offset);
  s->shift += width;
}
#endif

static void x_insert_streams(uint8_t image[64], uint32_t used, uint32_t one,
                             uint32_t tag, uint32_t tag_bits, uint32_t length,
                             uint32_t payload, uint32_t width, uint32_t packed) {
#if defined(__SIZEOF_INT128__)
  (void)used;
  x_insert_stream_t s = {.pending = x_load_le64(image)};
  x_insert_field(image, &s, one, 1u, 1u);
  if (tag_bits != 0u)
    x_insert_field(image, &s, tag, tag_bits, length);
  x_insert_field(image, &s, payload, width, packed);
  x_insert_advance(image, &s, 7u);
  x_store_le64(image + 56u, (uint64_t)s.pending);
#else
  x_bits_shift_right_small(image, one, used, 1u);
  x_bits_set_small(image, one, 1u, 1u);
  if (tag_bits != 0u) {
    x_bits_shift_right_small(image, tag, used + 1u, tag_bits);
    x_bits_set_small(image, tag, tag_bits, length);
  }
  x_bits_shift_right_small(image, payload, used + 1u + tag_bits, width);
  x_bits_set_small(image, payload, width, packed);
#endif
}

static bool vx_front_insert_from_view(uint8_t front[64],
                                      const bcf_x_geometry_t *geometry,
                                      uint32_t expansion_level,
                                      const vx_front_insert_view_t *view,
                                      const bcf_x_record_t *record,
                                      bcf_x_insert_result_t *result) {
  if (front == NULL || geometry == NULL || view == NULL || record == NULL ||
      expansion_level > geometry->maximum_x ||
      record->minibucket != view->target_minibucket ||
      record->length > expansion_level || view->count >= 64u)
    return false;

  const uint32_t usable = vx_usable_bits(geometry);
  const uint32_t low_bits = geometry->base_remainder_bits - expansion_level;
  const uint32_t record_width = low_bits + record->length;
  const uint32_t incoming = 1u + view->length_bits + record_width;
  if (view->used_bits > usable || incoming > usable - view->used_bits)
    return false;

  _Alignas(64) uint8_t staged[64];
  vx_bucket_copy_staged(staged, front, geometry);
  const uint32_t one_position = record->minibucket + view->target_end;
  const uint32_t length_position =
      view->metadata_extent + 1u + view->target_end * view->length_bits;
  uint32_t length = record->length;
#if defined(__CBMC__) && defined(BCF_CBMC_X_INSERT_MUTATE_TAG)
  length ^= 1u;
#endif
  const uint32_t packed =
      record->low_remainder | (record->extension << low_bits);
  x_insert_streams(staged, view->used_bits, one_position, length_position,
                   view->length_bits, length, view->insertion_payload_bit,
                   record_width, packed);
  /* The wide writer shifts all 512 bits of a canonical table front.
   * Its zero suffix stays zero and the TX lock shifts out of the image.
   * Publication restores the live lock. The portable writer moves only
   * the live range, so keep its explicit clearing step. */
#if !defined(__SIZEOF_INT128__)
  x_bits_zero_private(staged, view->used_bits + incoming, usable);
#endif
  vx_bucket_publish_staged(front, geometry, staged);
  result->inserted = true;
  result->previous_count = view->count;
  return true;
}

static bool vx_bucket_try_insert_fitting(
    uint8_t bucket[64], const bcf_x_geometry_t *geometry, bool backyard,
    uint32_t expansion_level, const bcf_x_record_t *record,
    bcf_x_insert_result_t *result) {
  const uint32_t usable = vx_usable_bits(geometry);
  uint32_t lengths, count, target_end;
  if (!x_insert_extent(bucket, geometry->minibuckets, record->minibucket,
                       &lengths, &count, &target_end) ||
      count >= 64u)
    return false;

  const uint32_t length_bits = vx_length_bits(expansion_level);
  const uint32_t maximum_length = expansion_level < geometry->maximum_x
                                      ? expansion_level
                                      : geometry->maximum_x;
  uint32_t total_extensions = 0u;
  uint32_t prefix_extensions = 0u;
  if (!x_insert_lengths(
          bucket, lengths, count, target_end, length_bits, maximum_length,
          &prefix_extensions, &total_extensions))
    return false;
  const uint32_t low_bits = geometry->base_remainder_bits - expansion_level;
  const uint32_t backyard_bits = backyard ? 4u : 0u;
  const uint32_t base_width = low_bits + backyard_bits;
  const uint32_t payload_start = lengths + count * length_bits;
  uint64_t existing_payload = (uint64_t)count * base_width + total_extensions;
  if (payload_start > usable || existing_payload > usable - payload_start)
    return false;
  const uint32_t used = payload_start + (uint32_t)existing_payload;
  const uint32_t record_width = base_width + record->length;
  const uint32_t incoming = 1u + length_bits + record_width;
  if (incoming > usable - used)
    return false;

  /* Existing insertion order puts a duplicate mini-bucket after its current
   * run.  The direct path keeps that observable order exactly. */
  const uint32_t position = target_end;
  uint64_t prefix_payload =
      (uint64_t)position * base_width + prefix_extensions;
  if (prefix_payload > existing_payload)
    return false;

  _Alignas(64) uint8_t staged[64];
  vx_bucket_copy_staged(staged, bucket, geometry);
  const uint32_t one_position = record->minibucket + position;
  const uint32_t length_position = lengths + 1u + position * length_bits;
  const uint32_t new_record_position =
      payload_start + 1u + length_bits + (uint32_t)prefix_payload;
  uint32_t packed = record->low_remainder |
                    (record->extension << low_bits);
  if (backyard)
    packed |= record->crumb << (low_bits + record->length);
  x_insert_streams(staged, used, one_position, length_position, length_bits,
                   record->length, new_record_position, record_width, packed);
  x_bits_zero_private(staged, used + incoming, usable);

  vx_bucket_publish_staged(bucket, geometry, staged);
  result->inserted = true;
  result->previous_count = count;
  return true;
}

/* Fast path for a successful delete.  As with insertion, the three packed
 * streams are edited in a private image.  Among prefix-compatible records the
 * public X deletion contract removes the longest retained extension.
 * An AMD 9600X PMU trial reused the caller's pre-delete metadata extent:
 * level-0/1 deletion saved 0.7--1.4% cycles, but the -O3/LTO build's lookup
 * and insertion controls lost 1.6--3%, with no clear dense/churn gain.
 * Non-AArch64 retains that parser; the ARM qualification below is separate
 * from post-delete count reuse. */
/* Cortex-A720 qualification (twenty paired scalar/NEON trials) removed the
 * inner staging transfers when the deletion controller already owns a private
 * candidate: X/TX deletion saved 0.7--1.1% cycles and churn 0.2--0.6%.
 * Some LTO NOT_FOUND controls slowed 1--3%; non-LTO miss instruction/branch
 * counts were approximately unchanged. Qualify application builds separately.
 * All validation and selection finish before the first edit, so a failed fast
 * attempt leaves its input unchanged. private_image is an ownership contract,
 * not a consequence of trusted decoding: raw/live callers still stage and
 * publish, including atomic BCF52TX terminal-byte handling. The outer
 * controller retains candidate isolation, longest-match choice and commit. */
/* Cortex-A720 qualification (twenty fresh paired scalar/NEON trials, 8K
 * fronts, level-three mixed histories) saved about 5--7% of successful-delete
 * cycles and 2--4% of churn cycles by reusing the validated pre-delete front
 * extent and skipping the second metadata walk after an empty private run.
 * Chronological and shuffled live-occurrence schedules both qualified.
 * Empty-run MISS certifies metadata absence only: it neither validates
 * unrelated length tags/payload nor permits an edit. Nonempty MISS retains
 * all length and payload checks. Raw callers retain checked parsing/staging;
 * unknown extents retain the common metadata parser, and forced-rebuild tests
 * keep their reference route. Locks, selection and commit are unchanged. */
typedef enum {
  VX_DELETE_FALLBACK = -1,
  VX_DELETE_MISS = 0,
  VX_DELETE_APPLIED = 1
} vx_delete_result_t;
#if defined(__aarch64__)
/* The controller validated this same unchanged front before copying it.
 * At most 53 separators and 64 records fit its two metadata words; target
 * and preceding ranks exist at or before the validated final separator. Payload
 * zeros after that separator cannot affect either selected rank. This extent
 * belongs only to the pre-edit private copy and must not survive an edit. */
static inline bool vx_front_range_from_known_extent(
    const uint8_t bucket[64], uint32_t target, uint32_t count,
    uint32_t *begin, uint32_t *end) {
  const uint64_t zeros0 = ~x_load_le64(bucket);
  const uint32_t low_count = (uint32_t)__builtin_popcountll(zeros0);
  const uint64_t zeros1 = target < low_count ? 0u : ~x_load_le64(bucket + 8u);
  const uint32_t target_position = target < low_count
      ? vx_select_set_bit_trusted(zeros0, target)
      : 64u + vx_select_set_bit_trusted(zeros1, target - low_count);
  uint32_t previous = UINT32_MAX;
  if (target != 0u) {
    const uint32_t ordinal = target - 1u;
    previous = ordinal < low_count
        ? vx_select_set_bit_trusted(zeros0, ordinal)
        : 64u + vx_select_set_bit_trusted(zeros1, ordinal - low_count);
  }
  *begin = target == 0u ? 0u : previous + 1u - target;
  *end = target_position - target;
  return *begin <= *end && *end <= count;
}
#endif

static vx_delete_result_t vx_bucket_try_delete_fast(
    uint8_t bucket[64], const bcf_x_geometry_t *geometry, bool backyard,
    uint32_t expansion_level, const bcf_x_record_t *query,
    bcf_x_record_t *removed, bool private_image,
    uint32_t known_lengths, uint32_t known_count) {
  const uint32_t usable = vx_usable_bits(geometry);
#if defined(__CBMC__) && defined(BCF_CBMC_X_DELETE_EDIT)
  /* Strictly later producer-to-editor join. The earlier entry/step/exit
   * family supplies this exact pre-edit packet; the concrete edit and its
   * complete image/frame postcondition remain assertions in this consumer. */
  uint32_t lengths, selected, selected_payload, selected_width, used;
  bcf_x_record_t selected_record;
  const uint32_t length_bits = vx_length_bits(expansion_level);
  bcf_cbmc_delete_selection(bucket, geometry, backyard, expansion_level,
      query, &lengths, &selected, &selected_payload, &selected_width, &used,
      &selected_record);
#elif defined(__CBMC__) && defined(__aarch64__) && \
    defined(BCF_CBMC_ARM_DELETE_EDIT)
  uint32_t lengths, selected, selected_payload, selected_width, used;
  bcf_x_record_t selected_record;
  const uint32_t length_bits = vx_length_bits(expansion_level);
  bcf_cbmc_arm_delete_selection(bucket, geometry, backyard, expansion_level,
      query, &lengths, &selected, &selected_payload, &selected_width, &used,
      &selected_record);
#else
  uint32_t lengths = 0u, count = 0u, target_begin = 0u, target_end = 0u;
  bool ranged;
#if defined(__aarch64__)
  if (private_image && !backyard && known_lengths != UINT32_MAX) {
    assert(known_count <= 64u && known_lengths <= 128u &&
           known_lengths == geometry->minibuckets + known_count &&
           query->minibucket < geometry->minibuckets);
    lengths = known_lengths;
    count = known_count;
    ranged = vx_front_range_from_known_extent(
        bucket, query->minibucket, count, &target_begin, &target_end);
  } else
#else
  (void)known_lengths;
  (void)known_count;
#endif
  {
    ranged = vx_metadata_range(bucket, usable, geometry->minibuckets,
        query->minibucket, &lengths, &count, &target_begin, &target_end);
  }
  if (!ranged || count > 64u)
    return VX_DELETE_FALLBACK;
  if (target_begin == target_end)
    return private_image ? VX_DELETE_MISS : VX_DELETE_FALLBACK;

  const uint32_t length_bits = vx_length_bits(expansion_level);
  const uint32_t maximum_length = expansion_level < geometry->maximum_x
                                      ? expansion_level
                                      : geometry->maximum_x;
  uint32_t total_extensions = 0u, prefix_extensions = 0u;
  if (!x_length_prefix_and_total(
          bucket, lengths, count, target_begin, length_bits, maximum_length,
          &prefix_extensions, &total_extensions))
    return VX_DELETE_FALLBACK;
  const uint32_t low_bits = geometry->base_remainder_bits - expansion_level;
  const uint32_t backyard_bits = backyard ? 4u : 0u;
  const uint32_t base_width = low_bits + backyard_bits;
  const uint32_t payload_start = lengths + count * length_bits;
  uint64_t existing_payload = (uint64_t)count * base_width + total_extensions;
  if (payload_start > usable || existing_payload > usable - payload_start)
    return VX_DELETE_FALLBACK;
  const uint32_t used = payload_start + (uint32_t)existing_payload;
  uint64_t prefix_payload =
      (uint64_t)target_begin * base_width + prefix_extensions;
  if (prefix_payload > existing_payload)
    return VX_DELETE_FALLBACK;

  uint32_t payload_position = payload_start + (uint32_t)prefix_payload;
  uint32_t selected = UINT32_MAX, selected_payload = 0u,
           selected_width = 0u;
  bcf_x_record_t selected_record = {0};
  const uint32_t low_mask_bits = (uint32_t)low_mask(low_bits);
#if defined(__CBMC__) && defined(BCF_CBMC_X_DELETE_SCAN) && \
    BCF_CBMC_X_DELETE_SCAN_PHASE == 0
  /* Entry leaf establishes the concrete setup, not a deletion outcome. The
   * later step and exit leaves import its packet/offset preconditions. */
  bcf_cbmc_delete_scan_entry(lengths, count, target_begin, target_end,
      base_width, payload_start, used, payload_position, selected);
  return VX_DELETE_MISS;
#endif
  /* A private-only exit at the first maximum-length match passed independent
   * image checks, but saved under 1% of complete-delete instructions without
   * a repeatable cycle gain in paired AMD 9600X screens. Its longer live state
   * also taxed misses; keep this checked scan until a cheaper producer exists. */
  #if defined(__CBMC__) && defined(BCF_CBMC_X_DELETE_SCAN)
  const uint32_t scan_begin = bcf_cbmc_delete_scan_start(
      base_width, payload_start, used, &payload_position, &selected,
      &selected_payload, &selected_width, &selected_record);
  for (uint32_t index = scan_begin; index < target_end; ++index) {
  #else
  for (uint32_t index = target_begin; index < target_end; ++index) {
  #endif
    #if defined(__CBMC__) && defined(BCF_CBMC_X_DELETE_SCAN)
    uint32_t length = bcf_cbmc_delete_length(
        bucket, lengths + index * length_bits, length_bits, index);
    #else
    uint32_t length =
        x_length_get(bucket, lengths + index * length_bits, length_bits);
    #endif
    uint32_t width = base_width + length;
    if (length > maximum_length || width > used - payload_position)
      return VX_DELETE_FALLBACK;
    #if defined(__CBMC__) && defined(BCF_CBMC_X_DELETE_SCAN)
    uint32_t packed = bcf_cbmc_delete_field(bucket, payload_position, width, index);
    #else
    uint32_t packed = x_bits_get(bucket, payload_position, width);
    #endif
    bcf_x_record_t candidate = {
        .minibucket = query->minibucket,
        .low_remainder = packed & low_mask_bits,
        .extension = x_shr_u32(packed, low_bits) &
                     (uint32_t)low_mask(length),
        .length = length,
        .crumb = backyard ? x_shr_u32(packed, low_bits + length) : 0u,
    };
    if (candidate.low_remainder == query->low_remainder &&
        (!backyard || candidate.crumb == query->crumb) &&
        bcf_x_extension_matches(candidate.extension, candidate.length,
                                query->extension) &&
        (selected == UINT32_MAX ||
#if defined(__CBMC__) && defined(BCF_CBMC_X_DELETE_SCAN_MUTATE_LONGEST)
         candidate.length < selected_record.length)) {
#else
         candidate.length > selected_record.length)) {
#endif
      selected = index;
      selected_payload = payload_position;
      selected_width = width;
      selected_record = candidate;
    }
    payload_position += width;
#if defined(__CBMC__) && defined(BCF_CBMC_X_DELETE_SCAN) && \
    BCF_CBMC_X_DELETE_SCAN_PHASE == 1
    /* One actual body transition; its induction input describes only the
     * already-scanned prefix. Output maximality/identity are assertions. */
    bcf_cbmc_delete_scan_step(index + 1u, base_width, payload_start, used,
        payload_position, selected, selected_payload, selected_width,
        &selected_record);
    return VX_DELETE_MISS;
#endif
  }
#if defined(__CBMC__) && defined(BCF_CBMC_X_DELETE_SCAN) && \
    BCF_CBMC_X_DELETE_SCAN_PHASE == 2
  bcf_cbmc_delete_scan_exit(lengths, base_width, payload_start, used,
      payload_position, selected, selected_payload, selected_width,
      &selected_record);
#endif
  if (selected == UINT32_MAX)
    return VX_DELETE_MISS;
#if defined(__CBMC__) && defined(BCF_CBMC_X_DELETE_SCAN) && \
    BCF_CBMC_X_DELETE_SCAN_PHASE == 2
  /* Only the selection producer is cut here. Complete image/edit contracts
   * remain earlier prerequisites of a later mutation consumer join. */
  return VX_DELETE_APPLIED;
#endif
#endif

  _Alignas(64) uint8_t staged[64];
  uint8_t *image = private_image ? bucket : staged;
  if (!private_image)
    vx_bucket_copy_staged(image, bucket, geometry);
  const uint32_t length_position = lengths + selected * length_bits;
#if defined(__CBMC__) && defined(__aarch64__) && \
    defined(BCF_CBMC_ARM_DELETE_MUTATE_SEPARATOR)
  const uint32_t one_position = query->minibucket + selected + 1u;
#else
  const uint32_t one_position = query->minibucket + selected;
#endif
  const uint32_t new_used = used - selected_width - length_bits - 1u;
#if defined(__aarch64__)
  if (length_bits != 0u) {
    x_private_delete_splice(image, one_position, length_position, length_bits,
                            selected_payload, selected_width, used);
  } else
#endif
  {
#if defined(__CBMC__) && defined(BCF_CBMC_X_DELETE_EDIT_MUTATE)
    x_bits_shift_left_small(image, selected_payload + selected_width, used,
                            selected_width - 1u);
#else
    x_bits_shift_left_small(image, selected_payload + selected_width, used,
                            selected_width);
#endif
    uint32_t after_payload = used - selected_width;
    if (length_bits != 0u) {
      x_bits_shift_left_small(image, length_position + length_bits,
                              after_payload, length_bits);
      after_payload -= length_bits;
    }
    x_bits_shift_left_small(image, one_position + 1u, after_payload, 1u);
  }
  x_bits_zero_private(image, new_used, usable);

  if (!private_image)
    vx_bucket_publish_staged(bucket, geometry, image);
  if (removed != NULL)
    *removed = selected_record;
  return VX_DELETE_APPLIED;
}

bool bcf_vx_bucket_enumerate(const uint8_t bucket[64],
                             const bcf_x_geometry_t *geometry, bool backyard,
                             uint32_t expansion_level, bcf_x_record_t *records,
                             uint32_t records_capacity, uint32_t *count) {
  vx_compact_record_t decoded[64];
  uint32_t n = 0u;
  if (count == NULL ||
      !vx_decode_records(bucket, geometry, backyard, expansion_level,
                         false, UINT32_MAX, UINT32_MAX, 0u, decoded, &n,
                         NULL) ||
      records_capacity < n || (n != 0u && records == NULL))
    return false;
  for (uint32_t i = 0u; i < n; i++)
    records[i] = vx_widen_record(&decoded[i]);
  *count = n;
  return true;
}

bool bcf_vx_bucket_lookup(const uint8_t bucket[64],
                          const bcf_x_geometry_t *geometry, bool backyard,
                          uint32_t expansion_level,
                          const bcf_x_record_t *query) {
  if (query == NULL || geometry == NULL ||
      !x_record_is_representable(geometry, backyard, expansion_level, query))
    return false;
  const uint32_t usable = vx_usable_bits(geometry);
  uint32_t lengths = 0u, count = 0u;
  uint32_t target_begin = 0u, target_end = 0u;
  if (!vx_metadata_range(bucket, usable, geometry->minibuckets,
                         query->minibucket, &lengths, &count, &target_begin,
                         &target_end) ||
      count > 64u || target_begin == target_end)
    return false;
  const uint32_t length_bits = vx_length_bits(expansion_level);
  uint32_t payload = lengths + count * length_bits;
  if (payload > usable)
    return false;
  const uint32_t low_bits = geometry->base_remainder_bits - expansion_level;
  const uint32_t low_bits_mask = (uint32_t)low_mask(low_bits);
  const uint32_t backyard_bits = backyard ? 4u : 0u;

  /* Variable record widths require the preceding length codes to locate the
   * target payload, but records after the target minibucket cannot affect the
   * verdict and need not be decoded by a point query. */
  uint32_t prefix_extension_bits = 0u;
  uint32_t maximum_length = expansion_level < geometry->maximum_x
                                ? expansion_level
                                : geometry->maximum_x;
  if (!x_length_sum(bucket, lengths, target_begin, length_bits, maximum_length,
                    &prefix_extension_bits))
    return false;
  uint32_t prefix_base_width = low_bits + backyard_bits;
  if (geometry->concurrent) {
    if (prefix_extension_bits > usable - payload ||
        target_begin >
            (usable - payload - prefix_extension_bits) / prefix_base_width)
      return false;
    payload += target_begin * prefix_base_width + prefix_extension_bits;
  } else {
    uint64_t prefix_bits = (uint64_t)target_begin * prefix_base_width +
                           prefix_extension_bits;
    if (prefix_bits > usable - payload)
      return false;
    payload += (uint32_t)prefix_bits;
  }
  for (uint32_t i = target_begin; i < target_end; ++i) {
    uint32_t length =
        x_length_get(bucket, lengths + i * length_bits, length_bits);
    uint32_t width = low_bits + length + backyard_bits;
    if (length > expansion_level || length > geometry->maximum_x ||
        width > usable - payload)
      return false;
    uint32_t packed = x_bits_get(bucket, payload, width);
    uint32_t extension =
        x_shr_u32(packed, low_bits) & (uint32_t)low_mask(length);
    uint32_t crumb = backyard ? x_shr_u32(packed, low_bits + length) : 0u;
    if ((packed & low_bits_mask) == query->low_remainder &&
        (!backyard || crumb == query->crumb) &&
        bcf_x_extension_matches(extension, length, query->extension))
      return true;
    payload += width;
  }
  return false;
}

#if defined(__x86_64__)
static bool vx_table_prefix_lengths(const uint8_t bucket[64], uint32_t bit,
    uint32_t count, uint32_t length_bits, uint32_t maximum, bool packed_sum,
    uint32_t *sum);
#endif

/* A one-off Cortex-A720 byte-prefix metadata selector saved 14-18% of
 * BCF53X/BCF36X lookup cycles. Shared-kernel variants did not establish
 * BCF52TX threaded non-regression: an outlined-front screen lost 8-10%,
 * while later same-binary controls exposed wide handoff variance. The extra
 * selector-policy plumbing was rejected; the original selectors remain. */
/* Table operations call this on table-owned buckets; the concurrent profile
 * holds the owning operation's locks. These buckets were produced by the
 * checked mutation encoder, so metadata, length codes, and payload bounds
 * already satisfy the table invariant. Keep the public raw-bucket lookup
 * above fully defensive. */
static inline __attribute__((always_inline)) bool vx_table_bucket_lookup(
    const uint8_t bucket[64], const bcf_x_geometry_t *geometry, bool backyard,
    bool fixed_small_extension, uint32_t expansion_level,
    const bcf_x_record_t *query, uint32_t *bucket_count_out) {
  if (bucket_count_out != NULL)
    *bucket_count_out = 0u;
  uint64_t zeros0 = ~x_load_le64(bucket);
  uint64_t zeros1 = ~x_load_le64(bucket + 8u);
  uint32_t zeros0_count = (uint32_t)__builtin_popcountll(zeros0);
  uint32_t target = query->minibucket;
  uint32_t final = geometry->minibuckets - 1u;
  uint32_t zeros1_count = (uint32_t)__builtin_popcountll(zeros1);
  /* The final separator exists iff every lower separator exists. Establish
   * that rank bound before the trusted selector, so corrupt metadata cannot
   * turn a selector miss into ctz(0). */
  if (final >= zeros0_count + zeros1_count)
    return false;
#define VX_TABLE_SELECT_ZERO(ordinal_)                                         \
  ((ordinal_) < zeros0_count                                                   \
       ? vx_select_set_bit_trusted(zeros0, (ordinal_))                         \
       : 64u +                                                                 \
             vx_select_set_bit_trusted(zeros1, (ordinal_) - zeros0_count))
  uint32_t target_position;
  uint32_t previous_position = UINT32_MAX;
  target_position = VX_TABLE_SELECT_ZERO(target);
  if (target != 0u)
    previous_position = VX_TABLE_SELECT_ZERO(target - 1u);
  uint32_t target_begin =
      target == 0u ? 0u : previous_position + 1u - target;
  uint32_t target_end = target_position - target;
  uint32_t final_position =
      target == final ? target_position : VX_TABLE_SELECT_ZERO(final);
#undef VX_TABLE_SELECT_ZERO
  uint32_t lengths = final_position + 1u;
  uint32_t count = lengths - geometry->minibuckets;
  if (bucket_count_out != NULL)
    *bucket_count_out = count;
  if (target_begin == target_end)
    return false;

  const uint32_t length_bits = vx_length_bits(expansion_level);
  uint32_t payload = lengths + count * length_bits;
  uint32_t prefix_extension_bits = 0u;
#if defined(__x86_64__)
  /* Reuse the checked tag-packet sum after selecting the target run. Twenty
   * paired AMD 9600X trials saved about 3--5% dense L3 negative-query cycles
   * for BCF53X/BCF36X, without a material present-query regression. On x86 this
   * helper uses the general bounded reader, not ARM's front-only packet
   * reader. Preserve the ARM walk until a separate transfer is measured. */
  /* X0 has no tag stream. Calling the packet helper merely to obtain zero
   * cost 2--4% negative-query cycles in a paired guard; keep that work absent. */
  if (length_bits != 0u) {
    const uint32_t maximum = expansion_level < geometry->maximum_x
        ? expansion_level : geometry->maximum_x;
    if (!vx_table_prefix_lengths(bucket, lengths, target_begin, length_bits,
                                 maximum, true, &prefix_extension_bits))
      return false;
  }
#else
  uint32_t length_bit = lengths;
  uint32_t remaining = target_begin;
  while (remaining != 0u) {
    uint32_t length = x_length_get_record(bucket, length_bit, length_bits);
    prefix_extension_bits += length;
    length_bit += length_bits;
    remaining--;
  }
#endif

  uint32_t low_bits = geometry->base_remainder_bits - expansion_level;
  uint32_t backyard_bits = backyard ? 4u : 0u;
  payload += target_begin * (low_bits + backyard_bits) +
             prefix_extension_bits;
  uint32_t low_bits_mask = (uint32_t)low_mask(low_bits);
#if defined(__x86_64__)
  /* X0 has no tags. Compare complete fields, including any CRUMB, in a
   * single unaligned window. Leave room for the bit offset within its first
   * byte and never load byte 63, which holds the TX lock. */
  const uint32_t stride = low_bits + backyard_bits;
  const uint32_t span = (target_end - target_begin) * stride;
  if (length_bits == 0u && payload < 448u && span <= 56u &&
      (low_bits == 8u || low_bits == 16u)) {
    const uint64_t window =
        x_load_le64(bucket + (payload >> 3u)) >> (payload & 7u);
    const uint32_t needle = query->low_remainder |
        (backyard ? query->crumb << low_bits : 0u);
    const uint64_t ones = backyard
        ? (low_bits == 8u ? UINT64_C(0x1001001001001) : UINT64_C(0x100001))
        : (low_bits == 8u ? UINT64_C(0x0101010101010101)
                          : UINT64_C(0x0001000100010001));
    const uint64_t guards = ones << (stride - 1u);
    const uint64_t diff = window ^ (ones * needle);
    /* Each guard stops a borrow. A zero field alone clears its guard on
     * subtraction and also has a clear high bit in the original XOR. */
    const uint64_t matches = ~(((diff | guards) - ones) | diff) & guards;
    if ((matches & low_mask(span)) == 0u)
      return false;
    BCF_X_TEST_EVENT(query_hit_length[0]++);
    return true;
  }
#endif
  for (uint32_t i = target_begin; i < target_end; ++i) {
    uint32_t length = x_length_get_record(bucket, lengths + i * length_bits,
                                          length_bits);
    uint32_t width = low_bits + length + backyard_bits;
    uint32_t packed = x_bits_get_record(bucket, payload, width);
    uint32_t upper = x_shr_u32(packed, low_bits);
    uint32_t extension =
        backyard ? upper & (uint32_t)low_mask(length) : upper;
    uint32_t crumb = backyard ? x_shr_u32(upper, length) : 0u;
    if ((packed & low_bits_mask) == query->low_remainder &&
        (!backyard || crumb == query->crumb) &&
        (fixed_small_extension
             ? (((extension ^ query->extension) &
                 (uint32_t)low_mask(length)) == 0u)
             : bcf_x_extension_matches(extension, length,
                                       query->extension))) {
      BCF_X_TEST_EVENT(query_hit_length[length]++);
      return true;
    }
    payload += width;
  }
  return false;
}

/* X alias helper. Performance-counter experiments found that an aliased
 * second-choice hit otherwise parses one physical backyard twice. Keep this
 * noinline and separate from the ordinary lookup kernel: folding it into that
 * hot helper regressed frontier-pruned negatives. It first seeks a matching
 * first CRUMB, then accepts a matching second CRUMB only if none exists. */
__attribute__((noinline)) static bool vx_table_bucket_lookup_aliased(
    const uint8_t bucket[64], const bcf_x_geometry_t *geometry,
    uint32_t expansion_level, const bcf_x_record_t *query,
    uint32_t primary_crumb, uint32_t secondary_crumb,
    uint32_t *matched_choice_out) {
  if (matched_choice_out != NULL)
    *matched_choice_out = UINT32_MAX;
  uint64_t zeros0 = ~x_load_le64(bucket);
  uint64_t zeros1 = ~x_load_le64(bucket + 8u);
  uint32_t zeros0_count = (uint32_t)__builtin_popcountll(zeros0);
  uint32_t target = query->minibucket;
  uint32_t final = geometry->minibuckets - 1u;
  uint32_t zeros1_count = (uint32_t)__builtin_popcountll(zeros1);
  if (final >= zeros0_count + zeros1_count)
    return false;
#define VX_TABLE_ALIAS_SELECT_ZERO(ordinal_)                                   \
  ((ordinal_) < zeros0_count                                                   \
       ? vx_select_set_bit_trusted(zeros0, (ordinal_))                         \
       : 64u +                                                                 \
             vx_select_set_bit_trusted(zeros1, (ordinal_) - zeros0_count))
  uint32_t target_position = VX_TABLE_ALIAS_SELECT_ZERO(target);
  uint32_t previous_position = UINT32_MAX;
  if (target != 0u)
    previous_position = VX_TABLE_ALIAS_SELECT_ZERO(target - 1u);
  uint32_t target_begin =
      target == 0u ? 0u : previous_position + 1u - target;
  uint32_t target_end = target_position - target;
  uint32_t final_position =
      target == final ? target_position : VX_TABLE_ALIAS_SELECT_ZERO(final);
#undef VX_TABLE_ALIAS_SELECT_ZERO
  uint32_t lengths = final_position + 1u;
  uint32_t count = lengths - geometry->minibuckets;
  if (target_begin == target_end)
    return false;

  const uint32_t length_bits = vx_length_bits(expansion_level);
  uint32_t payload = lengths + count * length_bits;
  uint32_t prefix_extension_bits = 0u;
#if defined(__x86_64__)
  if (length_bits != 0u) {
    const uint32_t maximum = expansion_level < geometry->maximum_x
        ? expansion_level : geometry->maximum_x;
    if (!vx_table_prefix_lengths(bucket, lengths, target_begin, length_bits,
                                 maximum, true, &prefix_extension_bits))
      return false;
  }
#else
  uint32_t length_bit = lengths;
  for (uint32_t remaining = target_begin; remaining != 0u; --remaining) {
    uint32_t length = x_length_get_record(bucket, length_bit, length_bits);
    prefix_extension_bits += length;
    length_bit += length_bits;
  }
#endif

  const uint32_t low_bits = geometry->base_remainder_bits - expansion_level;
  payload += target_begin * (low_bits + 4u) + prefix_extension_bits;
  const uint32_t low_bits_mask = (uint32_t)low_mask(low_bits);
  bool secondary_found = false;
  uint32_t secondary_length = 0u;
  for (uint32_t i = target_begin; i < target_end; ++i) {
    uint32_t length = x_length_get_record(bucket, lengths + i * length_bits,
                                          length_bits);
    uint32_t width = low_bits + length + 4u;
    uint32_t packed = x_bits_get_record(bucket, payload, width);
    uint32_t upper = x_shr_u32(packed, low_bits);
    uint32_t extension = upper & (uint32_t)low_mask(length);
    uint32_t crumb = x_shr_u32(upper, length);
    const bool matching_identity =
        (packed & low_bits_mask) == query->low_remainder &&
        ((extension ^ query->extension) & (uint32_t)low_mask(length)) == 0u;
    if (matching_identity && crumb == primary_crumb) {
      BCF_X_TEST_EVENT(query_hit_length[length]++);
      if (matched_choice_out != NULL)
        *matched_choice_out = 0u;
      return true;
    }
    if (matching_identity && crumb == secondary_crumb && !secondary_found) {
      secondary_found = true;
      secondary_length = length;
    }
    payload += width;
  }
  if (!secondary_found)
    return false;
  BCF_X_TEST_EVENT(query_hit_length[secondary_length]++);
  (void)secondary_length;
  if (matched_choice_out != NULL)
    *matched_choice_out = 1u;
  return true;
}

static inline bool vx_table_metadata_extent(const uint8_t bucket[64],
                                            uint32_t minibuckets,
                                            uint32_t *lengths,
                                            uint32_t *count) {
  if (bucket == NULL || lengths == NULL || count == NULL ||
      minibuckets == 0u || minibuckets > 64u)
    return false;
  *lengths = 0u;
  *count = 0u;
  uint64_t zeros0 = ~x_load_le64(bucket);
  uint32_t zeros0_count = (uint32_t)__builtin_popcountll(zeros0);
  uint32_t final = minibuckets - 1u;
  uint32_t final_position;
  if (final < zeros0_count) {
    if (!vx_select_set_bit_checked(zeros0, final, &final_position))
      return false;
  } else {
    uint64_t zeros1 = ~x_load_le64(bucket + 8u);
    uint32_t second_position;
#ifdef BCF_CBMC_X_SKIP_SECOND_WORD_RANK_CHECK
    /* Sensitivity mutation: the metadata CBMC slice must reject selecting a
     * nonexistent second-word delimiter through the trusted contract. Keep
     * the mutation property's assertion ahead of the trusted helper: ctz on
     * zero is a secondary safety failure, not the property this control is
     * intended to demonstrate. */
#ifdef __CPROVER__
    const uint32_t second_rank = final - zeros0_count;
    __CPROVER_assert(
        zeros1 != 0u && second_rank < (uint32_t)__builtin_popcountll(zeros1),
        "bcf_mutation_x_metadata_rank");
    second_position = vx_select_set_bit_trusted(zeros1, second_rank);
#else
    second_position = vx_select_set_bit_trusted(zeros1, final - zeros0_count);
#endif
#else
    if (!vx_select_set_bit_checked(zeros1, final - zeros0_count,
                                   &second_position))
      return false;
#endif
    final_position = 64u + second_position;
  }
  *lengths = final_position + 1u;
  if (*lengths < minibuckets) {
    *lengths = 0u;
    *count = 0u;
    return false;
  }
  *count = *lengths - minibuckets;
  if (*count > 64u) {
    /* Rejection has a single observable result: callers cannot accidentally
     * treat a partial extent as a valid bucket after a malformed image. */
    *lengths = 0u;
    *count = 0u;
    return false;
  }
  return true;
}

/* The front keeps the lexicographically smallest (mini-bucket,
 * low-remainder) prefix. A front at or above the guaranteed-fit record-count
 * threshold can therefore have a backyard record only when the query is at
 * or above its terminal pair. This is deliberately a
 * trusted-table helper: public raw-bucket operations remain defensive, while
 * table callers hold the necessary lock (or operate quiescently) and the
 * checked encoder established the metadata/payload bounds.  Any unexpected
 * layout condition returns true conservatively, never pruning a possible hit.
 */
static inline bool vx_table_front_may_reach_backyard(
    const uint8_t bucket[64], const bcf_x_geometry_t *geometry,
    uint32_t expansion_level, uint32_t front_count,
    const bcf_x_record_t *query) {
  if (bucket == NULL || geometry == NULL || query == NULL ||
      front_count < geometry->front_capacity)
    return false;

  uint32_t lengths = 0u, count = 0u;
  if (!vx_table_metadata_extent(bucket, geometry->minibuckets, &lengths,
                                &count) ||
      count != front_count || count == 0u)
    return true;

  /* The last metadata one is the final stored record.  If it is at position
   * p and is record count-1, its mini-bucket is p-(count-1). */
  uint32_t remaining = lengths;
  uint32_t last_one = UINT32_MAX;
  while (remaining != 0u) {
    uint32_t base = remaining > 64u ? 64u : 0u;
    uint32_t width = remaining - base;
    uint64_t occupied = x_load_le64(bucket + (base >> 3u)) & low_mask(width);
    if (occupied != 0u) {
      last_one = base + 63u - (uint32_t)__builtin_clzll(occupied);
      break;
    }
    remaining = base;
  }
  if (last_one == UINT32_MAX || last_one < count - 1u)
    return true;
  uint32_t terminal_m = last_one - (count - 1u);
  if (terminal_m >= geometry->minibuckets)
    return true;
  if (query->minibucket < terminal_m)
    return false;
  if (query->minibucket > terminal_m)
    return true;

  /* Equal mini-buckets need the terminal low-remainder boundary. Decode
   * only that run, not the whole variable-width bucket. The paired F6
   * AArch64 screen covered this X route: exact routing avoided 725--2,777
   * distinct backyard accesses per million at a 50/50 mix across profiles,
   * while elapsed timings varied by profile and working-set size. It is
   * access-routing evidence rather than a general throughput claim. The raw
   * F6 screen artifacts were kept in an ignored local directory and are not
   * retained in this checkout. */
  const uint32_t usable = vx_usable_bits(geometry);
  uint32_t range_lengths = 0u, range_count = 0u;
  uint32_t terminal_begin = 0u, terminal_end = 0u;
  if (!vx_metadata_range(bucket, usable, geometry->minibuckets, terminal_m,
                         &range_lengths, &range_count, &terminal_begin,
                         &terminal_end) ||
      range_lengths != lengths || range_count != count ||
      terminal_begin == terminal_end)
    return true;
  const uint32_t length_bits = vx_length_bits(expansion_level);
  uint32_t payload = lengths + count * length_bits;
  if (payload > usable)
    return true;
  uint32_t extension_bits = 0u;
  uint32_t maximum_length = expansion_level < geometry->maximum_x
                                ? expansion_level
                                : geometry->maximum_x;
  if (!x_length_sum(bucket, lengths, terminal_begin, length_bits,
                    maximum_length, &extension_bits))
    return true;
  const uint32_t low_bits =
      geometry->base_remainder_bits - expansion_level;
  uint64_t prefix = (uint64_t)terminal_begin * low_bits + extension_bits;
  if (prefix > usable - payload)
    return true;
  payload += (uint32_t)prefix;

  bool have_terminal = false;
  uint32_t maximum_low = 0u;
  for (uint32_t index = terminal_begin; index < terminal_end; ++index) {
    uint32_t length =
        x_length_get_record(bucket, lengths + index * length_bits, length_bits);
    uint32_t width = low_bits + length;
    if (length > maximum_length || width > usable - payload)
      return true;
    uint32_t low = x_bits_get_record(bucket, payload, width) &
                   (uint32_t)low_mask(low_bits);
    if (!have_terminal || low > maximum_low) {
      maximum_low = low;
      have_terminal = true;
    }
    payload += width;
  }
  return !have_terminal || query->low_remainder >= maximum_low;
}

/* The X front has two jobs on a lookup miss: find an exact retained-prefix
 * match and decide whether the exact lexicographic frontier still permits an
 * owned backyard match.  Keep that result explicit so point and batch lookup
 * do not parse the same packed front twice.  INVALID is private to this
 * table-owned kernel; callers retry the older conservative path rather than
 * turning an unexpected image into a false negative. */
typedef enum {
  VX_FRONT_HIT,
  VX_FRONT_DEFINITIVE_MISS,
  VX_FRONT_REQUIRES_BACKYARD,
  VX_FRONT_INVALID,
} vx_front_verdict_t;

/* The former two-stage classification, retained as a differential reference
 * and as the conservative recovery path for an unexpected table image. */
static vx_front_verdict_t vx_table_front_verdict_reference(
    const uint8_t bucket[64], const bcf_x_geometry_t *geometry,
    uint32_t expansion_level, uint32_t front_capacity,
    const bcf_x_record_t *query,
    uint32_t *front_count_out) {
  uint32_t front_count = 0u;
  if (front_count_out != NULL)
    *front_count_out = 0u;
  if (bucket == NULL || geometry == NULL || query == NULL)
    return VX_FRONT_INVALID;
  if (vx_table_bucket_lookup(bucket, geometry, false, true, expansion_level,
                             query, &front_count)) {
    if (front_count_out != NULL)
      *front_count_out = front_count;
    return VX_FRONT_HIT;
  }
  if (front_count_out != NULL)
    *front_count_out = front_count;
  if (front_count < front_capacity)
    return VX_FRONT_DEFINITIVE_MISS;
  return vx_table_front_may_reach_backyard(bucket, geometry, expansion_level,
                                           front_count, query)
             ? VX_FRONT_REQUIRES_BACKYARD
             : VX_FRONT_DEFINITIVE_MISS;
}

/* Sum the retained lengths before a target run.  The scalar form matches the
 * former table lookup's record walk.  The packed form keeps the checked X2
 * lane rule while summing 16 codes at a time, and uses bounded bit chunks for
 * X1.  It is deliberately separate from the metadata parser experiment that
 * was rejected on A720/A520: this starts only after the fused lookup already
 * knows the target run. */
#ifdef DRAUGR_BCF_TESTING
static bool vx_table_prefix_lengths_reference(
    const uint8_t bucket[64], uint32_t bit, uint32_t count, uint32_t length_bits,
    uint32_t maximum, bool packed_sum, uint32_t *sum) {
  if (bucket == NULL || sum == NULL || maximum > 3u)
    return false;
  if (length_bits == 0u) {
    *sum = 0u;
    return true;
  }
  if (packed_sum && length_bits == 2u)
    return x_length2_sum(bucket, bit, count, maximum, sum);

  uint32_t total = 0u;
  while (count != 0u) {
    uint32_t lanes = count;
    if (packed_sum && length_bits == 1u && lanes > 32u)
      lanes = 32u;
    if (packed_sum && length_bits == 1u) {
      total += (uint32_t)__builtin_popcount(x_bits_get(bucket, bit, lanes));
      bit += lanes;
      count -= lanes;
      continue;
    }
    uint32_t length = x_length_get_record(bucket, bit, length_bits);
    if (length > maximum)
      return false;
    total += length;
    bit += length_bits;
    --count;
  }
  *sum = total;
  return true;
}
#endif

static bool vx_table_prefix_lengths(const uint8_t bucket[64], uint32_t bit,
                                    uint32_t count, uint32_t length_bits,
                                    uint32_t maximum, bool packed_sum,
                                uint32_t *sum) {
  if (bucket == NULL || sum == NULL || maximum > 3u)
    return false;
  if (length_bits == 0u) {
    *sum = 0u;
    return true;
  }
  if (packed_sum && length_bits == 2u)
    return x_front_length2_sum(bucket, bit, count, maximum, sum);

  uint32_t total = 0u;
  while (count != 0u) {
    uint32_t lanes = count;
    if (packed_sum && length_bits == 1u && lanes > 32u)
      lanes = 32u;
    if (packed_sum && length_bits == 1u) {
      total += (uint32_t)__builtin_popcount(
          x_front_prefix_packet(bucket, bit, lanes));
      bit += lanes;
      count -= lanes;
      continue;
    }
    uint32_t length = x_length_get_record(bucket, bit, length_bits);
    if (length > maximum)
      return false;
    total += length;
    bit += length_bits;
    --count;
  }
  *sum = total;
  return true;
}

/* Fused table-owned front lookup.  The encoder establishes normal metadata,
 * tag, and payload bounds; the small validation below only gives an
 * unexpected image a defined, conservative escape route.
 * In paired AMD 9600X PMU screens, a packed-query comparison saved instructions
 * but slowed expanded negative lookup by 3--4%. Moving its sole mask to the
 * consumer gained 1.2% on present queries but still lost 2.8% on negatives.
 * A Boolean frontier witness alone was inconclusive and did not rescue the
 * combined rewrite. Keep the low-remainder short circuit and numeric frontier;
 * fewer decoded fields do not by themselves establish a faster lookup. */
static inline __attribute__((always_inline)) vx_front_verdict_t
vx_table_front_verdict_fused_impl(
    const uint8_t bucket[64], const bcf_x_geometry_t *geometry,
    uint32_t expansion_level, uint32_t front_capacity,
    const bcf_x_record_t *query, bool packed_sum, bool native_bmi2,
    uint32_t *front_count_out, bool prepare_first_tag) {
#if !defined(__aarch64__)
  prepare_first_tag = false;
#endif
  if (front_count_out != NULL)
    *front_count_out = 0u;
  if (bucket == NULL || geometry == NULL || query == NULL ||
      geometry->minibuckets == 0u || geometry->minibuckets > 64u ||
      query->minibucket >= geometry->minibuckets ||
      expansion_level > geometry->maximum_x ||
      expansion_level > geometry->base_remainder_bits)
    return VX_FRONT_INVALID;

  const uint32_t final = geometry->minibuckets - 1u;
  /* Select the target run and total occupancy from one metadata image. */
  const uint64_t metadata0 = x_load_le64(bucket);
  const uint64_t metadata1 = x_load_le64(bucket + 8u);
  const uint64_t zeros0 = ~metadata0;
  const uint64_t zeros1 = ~metadata1;
  const uint32_t zeros0_count = (uint32_t)__builtin_popcountll(zeros0);
  const uint32_t zeros1_count = (uint32_t)__builtin_popcountll(zeros1);
  if (final >= zeros0_count + zeros1_count)
    return VX_FRONT_INVALID;

#if defined(BCF_X_BMI2_DISPATCH)
#define VX_FUSED_SELECT_WORD(bits_, ordinal_)                                \
  (native_bmi2 ? vx_select_set_bit_bmi2_trusted(bits_, ordinal_)               \
               : vx_select_set_bit_trusted(bits_, ordinal_))
#else
  (void)native_bmi2;
#define VX_FUSED_SELECT_WORD(bits_, ordinal_) \
  vx_select_set_bit_trusted(bits_, ordinal_)
#endif
#define VX_FUSED_SELECT_ZERO(ordinal_)                                       \
  ((ordinal_) < zeros0_count                                                  \
       ? VX_FUSED_SELECT_WORD(zeros0, (ordinal_))                             \
       : 64u + VX_FUSED_SELECT_WORD(zeros1,                                   \
                                         (ordinal_) - zeros0_count))
  const uint32_t final_position = VX_FUSED_SELECT_ZERO(final);
  const uint32_t lengths = final_position + 1u;
  if (lengths < geometry->minibuckets)
    return VX_FRONT_INVALID;
  const uint32_t count = lengths - geometry->minibuckets;
  if (count > 64u)
    return VX_FRONT_INVALID;
  if (front_count_out != NULL)
    *front_count_out = count;
  if (count == 0u)
    return VX_FRONT_DEFINITIVE_MISS;

  const uint32_t target_position =
      VX_FUSED_SELECT_ZERO(query->minibucket);
  const uint32_t previous_position =
      query->minibucket == 0u
          ? UINT32_MAX
          : VX_FUSED_SELECT_ZERO(query->minibucket - 1u);
#undef VX_FUSED_SELECT_ZERO
#undef VX_FUSED_SELECT_WORD
  const uint32_t target_begin =
      query->minibucket == 0u ? 0u
                              : previous_position + 1u - query->minibucket;
  const uint32_t target_end = target_position - query->minibucket;
  if (target_begin > target_end || target_end > count)
    return VX_FRONT_INVALID;
  if (target_begin == target_end)
    return target_end < count || count < front_capacity
               ? VX_FRONT_DEFINITIVE_MISS : VX_FRONT_REQUIRES_BACKYARD;

  const uint32_t usable = vx_usable_bits(geometry);
  const uint32_t length_bits = vx_length_bits(expansion_level);
  const uint32_t maximum_length = expansion_level < geometry->maximum_x
                                      ? expansion_level
                                      : geometry->maximum_x;
  const uint32_t low_bits =
      geometry->base_remainder_bits - expansion_level;
  const uint32_t low_bits_mask = (uint32_t)low_mask(low_bits);
  uint32_t payload = lengths + count * length_bits;
  uint32_t prefix_extension_bits = 0u;
  if (payload > usable)
    return VX_FRONT_INVALID;
  /* Cortex-A720 qualification: twenty fresh scalar/NEON pairs at 8K
   * mixed-history fronts saved 2.4--3.0% on BCF36X negative-heavy lookup
   * and 4.6--4.8% on BCF52TX absent lookup. The known36 and locked52
   * callers prepare the first tag independently of packed prefix summation,
   * then enter the existing scan. A global scheduling rewrite regressed53;
   * its binding and generic/raw callers retain tag loading after the prefix.
   * Nonempty range, tag-stream extent and prefix validity checks precede
   * interpretation. Record matching, lock scope and frontier rules are
   * unchanged. Contended-thread timing was noisy; no p99 gain is claimed. */
  uint32_t length = 0u;
  if (prepare_first_tag)
    length = x_length_get_record(bucket, lengths + target_begin * length_bits,
                                 length_bits);
#if defined(__x86_64__)
  /* Treat the prefix as the entire tag stream so the insertion reader
   * validates and sums only preceding tags. At most 64 tags follow at
   * most 128 metadata bits, well short of the lock byte. */
  if (packed_sum && maximum_length <= 3u) {
    uint32_t unused;
    if (!x_insert_lengths(bucket, lengths, target_begin, target_begin,
                          length_bits, maximum_length, &unused,
                          &prefix_extension_bits))
      return VX_FRONT_INVALID;
  } else
#endif
  {
    if (!vx_table_prefix_lengths(bucket, lengths, target_begin, length_bits,
                                 maximum_length, packed_sum,
                                 &prefix_extension_bits))
      return VX_FRONT_INVALID;
  }
  const uint64_t prefix =
      (uint64_t)target_begin * low_bits + prefix_extension_bits;
  if (prefix > usable - payload)
    return VX_FRONT_INVALID;
  payload += (uint32_t)prefix;

  /* A nonempty run ending at count is the terminal run. An earlier end is
   * below it; an empty run ending at count is above it. No separate terminal
   * mini-bucket decode is needed, and remainders need not be sorted. */
  const bool terminal = target_end == count;
  const bool need_boundary = terminal && count >= front_capacity;
#if defined(__x86_64__) && !defined(BCF_CBMC_MUTATE_X_FUSED_EQUALITY_PRUNE)
  /* Both records fit in one window even with different retained lengths.
   * Check each tag before using it. The general reader handles the last
   * bytes, including the TX lock, and shorter test images. */
  const uint32_t run = target_end - target_begin;
  /* A start below bit 448 leaves at least 32 usable bits for the
   * two payloads on every image with at least 480 usable bits. */
  const bool short_run = (run <= 2u) & (payload < 448u);
  const bool normal = (geometry->base_remainder_bits <= 16u) &
                      (usable >= 480u) & (query->low_remainder <= low_bits_mask);
  if (__builtin_expect((unsigned)packed_sum & short_run & normal, 1)) {
    const uint64_t window =
        x_load_le64(bucket + (payload >> 3u)) >> (payload & 7u);
    const uint32_t tag = lengths + target_begin * length_bits;
    /* Both tags occupy at most four bits, starting below bit 256. */
    const uint32_t tags = x_load_le32(bucket + (tag >> 3u)) >> (tag & 7u);
    const uint32_t mask = (uint32_t)low_mask(length_bits);
    const uint32_t first = tags & mask;
    if (first > maximum_length)
      return VX_FRONT_INVALID;
    const uint32_t width = low_bits + first;
    const uint32_t needle =
        query->low_remainder | (query->extension << low_bits);
    if (((window ^ needle) & low_mask(width)) == 0u) {
      BCF_X_TEST_EVENT(query_hit_length[first]++);
      return VX_FRONT_HIT;
    }
    bool higher = (window & low_bits_mask) > query->low_remainder;
    if (run == 2u) {
      const uint32_t second = (tags >> length_bits) & mask;
      if (second > maximum_length)
        return VX_FRONT_INVALID;
      const uint32_t next = (uint32_t)(window >> width);
      if (((next ^ needle) & low_mask(low_bits + second)) == 0u) {
        BCF_X_TEST_EVENT(query_hit_length[second]++);
        return VX_FRONT_HIT;
      }
      higher |= (next & low_bits_mask) > query->low_remainder;
    }
    /* Equal base pairs can have different retained extensions. */
    return need_boundary && !higher ? VX_FRONT_REQUIRES_BACKYARD
                                    : VX_FRONT_DEFINITIVE_MISS;
  }
#endif
  uint32_t terminal_maximum = 0u;
  bool have_terminal = false;
  uint32_t index = target_begin;
  if (prepare_first_tag)
    goto interpret_record;
  for (; index < target_end; ++index) {
    length = x_length_get_record(bucket, lengths + index * length_bits,
                                 length_bits);
  interpret_record:; /* Nonempty range and prefix checks precede this entry. */
    const uint32_t width = low_bits + length;
    if (length > maximum_length || width > usable - payload)
      return VX_FRONT_INVALID;
    const uint32_t packed = x_front_record_window(bucket, payload, width);
    const uint32_t low_remainder = packed & low_bits_mask;
    const uint32_t extension =
        x_shr_u32(packed, low_bits) & (uint32_t)low_mask(length);
    if (need_boundary && (!have_terminal || low_remainder > terminal_maximum)) {
      terminal_maximum = low_remainder;
      have_terminal = true;
    }
    if (low_remainder == query->low_remainder &&
        ((extension ^ query->extension) & (uint32_t)low_mask(length)) == 0u) {
      BCF_X_TEST_EVENT(query_hit_length[length]++);
      return VX_FRONT_HIT;
    }
    payload += width;
  }
  if (count < front_capacity || !terminal)
    return VX_FRONT_DEFINITIVE_MISS;
  if (!have_terminal)
    return VX_FRONT_INVALID;
  /* Equality is deliberately reachable: an equal structural backyard record
   * may accept a retained extension that every front copy rejects. */
#ifdef BCF_CBMC_MUTATE_X_FUSED_EQUALITY_PRUNE
  return query->low_remainder <= terminal_maximum
             ? VX_FRONT_DEFINITIVE_MISS
             : VX_FRONT_REQUIRES_BACKYARD;
#else
  return query->low_remainder < terminal_maximum
             ? VX_FRONT_DEFINITIVE_MISS
             : VX_FRONT_REQUIRES_BACKYARD;
#endif
}

static vx_front_verdict_t vx_table_front_verdict_fused(
    const uint8_t bucket[64], const bcf_x_geometry_t *geometry,
    uint32_t expansion_level, uint32_t front_capacity,
    const bcf_x_record_t *query, bool packed_sum, uint32_t *front_count_out,
    bool prepare_first_tag) {
  return vx_table_front_verdict_fused_impl(bucket, geometry, expansion_level,
      front_capacity, query, packed_sum, false, front_count_out, prepare_first_tag);
}

#if defined(BCF_X_BMI2_DISPATCH)
/* Keep all three rank selections in one BMI2 target region. The shared body
 * inlines here, so PDEP needs neither per-selector dispatch nor helper calls;
 * the portable body and this leaf retain identical matching/escape rules. */
static __attribute__((target("bmi2"))) vx_front_verdict_t
vx_table_front_verdict_bmi2(
    const uint8_t bucket[64], const bcf_x_geometry_t *geometry,
    uint32_t expansion_level, uint32_t front_capacity,
    const bcf_x_record_t *query, uint32_t *front_count_out) {
  return vx_table_front_verdict_fused_impl(bucket, geometry, expansion_level,
      front_capacity, query, true, true, front_count_out, false);
}
#endif

static inline vx_front_verdict_t vx_table_front_verdict(
    const uint8_t bucket[64], const bcf_x_geometry_t *geometry,
    uint32_t expansion_level, uint32_t front_capacity,
    const bcf_x_record_t *query,
    uint32_t *front_count_out, bool prepare_first_tag) {
  /* One-off Cortex-A720 PMU qualification compared the prior two-stage X
   * front lookup/frontier decision with fused scalar-prefix and packed-prefix
   * variants across high-load cache-resident levels 0--3, mixed X widths,
   * point/batch queries, and TX contention. Packed fusion reduced high-load
   * level-1--3 point-query cycles by roughly 3--11% and instructions by
   * 3--14%; BCF53X batch lookup improved about 12%, and two-thread BCF52TX
   * lookup about 8%. At level 0 BCF53X/BCF52TX cost 1--3% cycles and
   * 8--11% more instructions while BCF36X was marginal, so all profiles
   * retain the smaller former path. The scalar prefix walk lost to the
   * packed X1/X2/X3 sum.
   *
   * A later AMD 9600X PMU experiment (-O3/LTO, five paired seeds, mixed-tag
   * level-1--3 present/absent queries) saved 4--6% cycles by deriving the
   * frontier from the target run's end. Fusing BMI2 rank/select brought the
   * combined reduction to 5--7%. Applying that leaf at level zero instead
   * regressed present queries 5--9%; retain the reference path there on x86
   * too. No full-line SIMD load or change to TX lock-byte access is needed.
   * Large public TX cross-process timings were noisy; a same-filter control
   * (20 alternating warmed pairs) saved 2--5% cycles for present/absent queries.
   *
   * Structural equality after an extension-predicate miss still requires
   * backyard inspection. Only pairs strictly below the terminal
   * (mini-bucket, low-remainder) pair are pruned at/above the guaranteed-fit
   * threshold. The old two-stage path remains the test/reference and an
   * unexpected-image fallback. */
  /* A guarded aligned-word shortcut for full 28-record BCF36X fronts saved
   * instructions but cost 13--24% present-query cycles in paired AMD 9600X
   * PMU screens. Early first-word certification and an outlined reader did
   * not rescue it. Keep the smaller shared X0 parser; the exceptional full
   * layout alone does not justify another per-query path. */
  if (expansion_level == 0u)
    return vx_table_front_verdict_reference(bucket, geometry, expansion_level,
                                            front_capacity, query,
                                            front_count_out);
  vx_front_verdict_t verdict;
#if defined(BCF_X_BMI2_DISPATCH)
  if (vx_cpu_has_bmi2()) {
    verdict = vx_table_front_verdict_bmi2(bucket, geometry, expansion_level,
        front_capacity, query, front_count_out);
  } else
#endif
  {
    verdict = vx_table_front_verdict_fused(
        bucket, geometry, expansion_level, front_capacity, query, true,
        front_count_out, prepare_first_tag);
  }
  if (verdict != VX_FRONT_INVALID)
    return verdict;
  verdict = vx_table_front_verdict_reference(bucket, geometry, expansion_level,
                                              front_capacity, query,
                                              front_count_out);
  /* The historical lookup has no invalid-image verdict. A reference hit is
   * still useful, but a reference miss after fused validation rejected the
   * image must retain conservative backyard reachability. */
  return verdict == VX_FRONT_HIT ? VX_FRONT_HIT : VX_FRONT_REQUIRES_BACKYARD;
}

/* These wrappers make the BCF52TX access contract explicit without putting an
 * access-mode branch in the common X kernels.  Their callers own the bucket
 * lock.  Metadata loads remain in bytes 0..15 and x_bits_get[_record]()
 * routes every terminal-byte read through x_bits_load_byte(), which is atomic
 * for byte 63 and excludes bit 511 from every legal field. */
static inline vx_front_verdict_t vx_table_front_verdict_locked_52tx(
    const uint8_t bucket[64], const bcf_x_geometry_t *geometry,
    uint32_t expansion_level, uint32_t front_capacity,
    const bcf_x_record_t *query, uint32_t *front_count_out) {
  return vx_table_front_verdict(bucket, geometry, expansion_level,
                                front_capacity, query, front_count_out, true);
}

/* Find one pair-extreme record without materializing the bucket.  This is an
 * internal table kernel: callers hold the applicable locks and the checked
 * encoder established all metadata, length, and payload bounds. crumb_filter
 * is UINT32_MAX for a front bucket or a specific backyard owner crumb.
 * For minima, finish the first eligible run and include every record through
 * upper_m; later runs cannot win. This also bounds a second distinct backyard
 * by the first candidate without changing tag or equal-pair precedence.
 * One-time AMD 9600X paired PMU runs saved about 2--4% of dense level-three
 * delete cycles; sparse and full-drain workloads were mostly neutral. */
static bool vx_bucket_find_extreme_known_extent(const uint8_t bucket[64],
    const bcf_x_geometry_t *geometry, bool backyard, uint32_t expansion_level,
    uint32_t crumb_filter, bool maximum, bcf_x_record_t *selected,
    uint32_t upper_m, uint32_t lengths, uint32_t count) {
  assert(lengths == geometry->minibuckets + count && count <= 64u);
  const uint32_t length_bits = vx_length_bits(expansion_level);
  uint32_t payload = lengths + count * length_bits;
  uint32_t low_bits = geometry->base_remainder_bits - expansion_level;
  uint32_t low_bits_mask = (uint32_t)low_mask(low_bits);
  uint32_t record_index = 0u;
  bool found = false;
  for (uint32_t base = 0u; base < lengths; base += 64u) {
    uint32_t width = lengths - base;
    if (width > 64u)
      width = 64u;
    uint64_t occupied = x_load_le64(bucket + (base >> 3u)) & low_mask(width);
    while (occupied != 0u) {
      uint32_t position = base + (uint32_t)__builtin_ctzll(occupied);
      uint32_t minibucket = position - record_index;
      if (!maximum && minibucket > upper_m)
        return found;
      uint32_t length = x_length_get_record(
          bucket, lengths + record_index * length_bits, length_bits);
      uint32_t record_width = low_bits + length + (backyard ? 4u : 0u);
      uint32_t packed = x_bits_get_record(bucket, payload, record_width);
      bcf_x_record_t candidate = {
          .minibucket = minibucket,
          .low_remainder = packed & low_bits_mask,
          .extension =
              x_shr_u32(packed, low_bits) & (uint32_t)low_mask(length),
          .length = length,
          .crumb = backyard ? x_shr_u32(packed, low_bits + length) : 0u,
      };
      if ((!backyard || candidate.crumb == crumb_filter) &&
          (!found || (maximum ? x_pair_less(selected, &candidate)
                              : x_pair_less(&candidate, selected)))) {
        *selected = candidate;
        found = true;
        if (!maximum)
          upper_m = minibucket;
      }
      payload += record_width;
      record_index++;
      occupied &= occupied - 1u;
    }
  }
  return found;
}

static bool vx_bucket_find_extreme(const uint8_t bucket[64],
                                   const bcf_x_geometry_t *geometry,
                                   bool backyard, uint32_t expansion_level,
                                   uint32_t crumb_filter, bool maximum,
                                   bcf_x_record_t *selected, uint32_t upper_m) {
  uint32_t lengths = 0u, count = 0u;
  if (!vx_table_metadata_extent(bucket, geometry->minibuckets, &lengths,
                                &count))
    return false;
  return vx_bucket_find_extreme_known_extent(bucket, geometry, backyard,
      expansion_level, crumb_filter, maximum, selected, upper_m, lengths, count);
}

/* When both CRUMBs select one physical backyard, walk its packed records once
 * and retain the pair minimum for each owner. The promotion caller still
 * chooses choice zero on an equal pair. A paired counter experiment found
 * that this avoids the second copy/decode on promotion-heavy alias deletes;
 * non-aliased backyards retain the narrower one-owner scan. */
static bool vx_bucket_find_aliased_minima(
    const uint8_t bucket[64], const bcf_x_geometry_t *geometry,
    uint32_t expansion_level, uint32_t first_crumb, uint32_t second_crumb,
    bcf_x_record_t *first, bool *first_found, bcf_x_record_t *second,
    bool *second_found) {
  uint32_t lengths = 0u, count = 0u;
  if (!vx_table_metadata_extent(bucket, geometry->minibuckets, &lengths,
                                &count))
    return false;
  const uint32_t length_bits = vx_length_bits(expansion_level);
  uint32_t payload = lengths + count * length_bits;
  const uint32_t low_bits = geometry->base_remainder_bits - expansion_level;
  const uint32_t low_bits_mask = (uint32_t)low_mask(low_bits);
  uint32_t record_index = 0u;
  *first_found = false;
  *second_found = false;
  for (uint32_t base = 0u; base < lengths; base += 64u) {
    uint32_t width = lengths - base;
    if (width > 64u)
      width = 64u;
    uint64_t occupied = x_load_le64(bucket + (base >> 3u)) & low_mask(width);
    while (occupied != 0u) {
      const uint32_t position = base + (uint32_t)__builtin_ctzll(occupied);
      const uint32_t minibucket = position - record_index;
      const uint32_t length = x_length_get_record(
          bucket, lengths + record_index * length_bits, length_bits);
      const uint32_t record_width = low_bits + length + 4u;
      const uint32_t packed = x_bits_get_record(bucket, payload, record_width);
      const bcf_x_record_t candidate = {
          .minibucket = minibucket,
          .low_remainder = packed & low_bits_mask,
          .extension = x_shr_u32(packed, low_bits) &
                       (uint32_t)low_mask(length),
          .length = length,
          .crumb = x_shr_u32(packed, low_bits + length),
      };
      if (candidate.crumb == first_crumb &&
          (!*first_found || x_pair_less(&candidate, first))) {
        *first = candidate;
        *first_found = true;
      }
      if (candidate.crumb == second_crumb &&
          (!*second_found || x_pair_less(&candidate, second))) {
        *second = candidate;
        *second_found = true;
      }
      payload += record_width;
      record_index++;
      occupied &= occupied - 1u;
    }
  }
  return true;
}

static bcf_x_insert_result_t
vx_bucket_insert_impl(uint8_t bucket[64], const bcf_x_geometry_t *geometry,
                      bool backyard, uint32_t expansion_level, bool trusted,
                      uint32_t known_lengths, uint32_t known_count,
                      const bcf_x_record_t *record) {
  bcf_x_insert_result_t result = {0};
  if (record == NULL ||
      (!trusted &&
       !x_record_is_representable(geometry, backyard, expansion_level,
                                  record)))
    return result;
  if (BCF_X_FAST_MUTATION_ENABLED() &&
      vx_bucket_try_insert_fitting(bucket, geometry, backyard,
                                   expansion_level, record, &result)) {
    BCF_X_TEST_EVENT(fast_insert++);
    return result;
  }
  BCF_X_TEST_EVENT(rebuild_insert++);
  vx_compact_record_t records[64];
  uint32_t count = 0u, used_bits = 0u;
  if (!vx_decode_records(bucket, geometry, backyard, expansion_level, trusted,
                         UINT32_MAX, known_lengths, known_count, records,
                         &count, &used_bits) ||
      count == 64u)
    return result;
  result.previous_count = count;
  uint32_t position = 0u;
  while (position < count &&
         records[position].minibucket <= record->minibucket)
    position++;
  memmove(&records[position + 1u], &records[position],
          (size_t)(count - position) * sizeof(*records));
  records[position] = vx_narrow_record(record);
  count++;
  uint32_t low_bits = geometry->base_remainder_bits - expansion_level;
  const uint32_t usable_bits = vx_usable_bits(geometry);
  const uint32_t length_bits = vx_length_bits(expansion_level);
  uint32_t incoming_bits =
      1u + length_bits + low_bits + record->length + (backyard ? 4u : 0u);
  uint32_t expanded_bits = used_bits + incoming_bits;
  if (expanded_bits <= usable_bits) {
    result.inserted = vx_encode_records_fitted(
        bucket, geometry, backyard, expansion_level, records, count);
    return result;
  }
  uint32_t maximum = count - 1u;
  uint32_t maximum_minibucket = records[maximum].minibucket;
  uint32_t maximum_remainder = records[maximum].low_remainder;
  for (uint32_t i = maximum; i != 0u &&
                               records[i - 1u].minibucket == maximum_minibucket;
       i--) {
    if (records[i - 1u].low_remainder > maximum_remainder) {
      maximum = i - 1u;
      maximum_remainder = records[maximum].low_remainder;
    }
  }
  result.evicted = true;
  result.record = vx_widen_record(&records[maximum]);
  memmove(&records[maximum], &records[maximum + 1u],
          (size_t)(count - maximum - 1u) * sizeof(*records));
  count--;
  uint32_t evicted_bits =
      1u + length_bits + low_bits + result.record.length +
      (backyard ? 4u : 0u);
  if (expanded_bits < evicted_bits ||
      expanded_bits - evicted_bits > usable_bits)
    return result;
  result.inserted = vx_encode_records_fitted(
      bucket, geometry, backyard, expansion_level, records, count);
  return result;
}

bcf_x_insert_result_t bcf_vx_bucket_insert(uint8_t bucket[64],
                                           const bcf_x_geometry_t *geometry,
                                           bool backyard,
                                           uint32_t expansion_level,
                                           const bcf_x_record_t *record) {
  if (bucket == NULL || geometry == NULL || record == NULL)
    return (bcf_x_insert_result_t){0};
  return vx_bucket_insert_impl(bucket, geometry, backyard, expansion_level,
                               false, UINT32_MAX, 0u, record);
}

/* private_candidate explicitly promises both private storage and a query
 * validated by the controller. Raw callers promise neither and keep staging
 * and checked decoding. This occupies the former query-trust argument slot;
 * do not infer private ownership from trusted parsing anywhere else. */
static bool vx_bucket_delete_impl(uint8_t bucket[64],
                                  const bcf_x_geometry_t *geometry,
                                  bool backyard, uint32_t expansion_level,
                                  bool private_candidate,
                                  const bcf_x_record_t *query,
                                  uint32_t known_lengths,
                                  uint32_t known_count,
                                  bcf_x_record_t *removed) {
  if (query == NULL ||
      (!private_candidate &&
       !x_record_is_representable(geometry, backyard, expansion_level,
                                  query)))
    return false;
  if (BCF_X_FAST_MUTATION_ENABLED()) {
    const vx_delete_result_t fast = vx_bucket_try_delete_fast(
        bucket, geometry, backyard, expansion_level, query, removed,
        private_candidate, known_lengths, known_count);
    if (fast == VX_DELETE_APPLIED) {
      BCF_X_TEST_EVENT(fast_delete++);
      return true;
    }
    if (private_candidate && fast == VX_DELETE_MISS)
      return false;
  }
  BCF_X_TEST_EVENT(rebuild_delete++);
  vx_compact_record_t records[64];
  uint32_t count = 0u;
  bool decoded = private_candidate
                     ? vx_decode_records_trusted(
                           bucket, geometry, backyard, expansion_level,
                           query->minibucket, known_lengths, known_count,
                           records, &count, NULL)
                     : vx_decode_records(bucket, geometry, backyard,
                                         expansion_level, false,
                                         query->minibucket, UINT32_MAX, 0u,
                                         records, &count, NULL);
  if (!decoded)
    return false;
  uint32_t selected = 0u;
  bool found = false;
  for (uint32_t i = 0u; i < count; i++) {
    if (records[i].minibucket > query->minibucket)
      break;
    if (records[i].minibucket == query->minibucket &&
        vx_compact_matches(&records[i], query, backyard) &&
        (!found || records[i].length > records[selected].length)) {
      selected = i;
      found = true;
    }
  }
  if (!found)
    return false;
  if (removed != NULL)
    *removed = vx_widen_record(&records[selected]);
  memmove(&records[selected], &records[selected + 1u],
          (size_t)(count - selected - 1u) * sizeof(*records));
  return vx_encode_records_fitted(bucket, geometry, backyard, expansion_level,
                                  records, count - 1u);
}

/* Only the controller's stack copies may skip the inner staging image.
 * Query and removed-record storage must not overlap the image; the controller
 * keeps these in separate local objects through every speculative edit. */
static inline bool vx_bucket_delete_private_image(
    uint8_t image[64], const bcf_x_geometry_t *geometry, bool backyard,
    uint32_t expansion_level, const bcf_x_record_t *query,
    uint32_t known_lengths, uint32_t known_count, bcf_x_record_t *removed) {
  return vx_bucket_delete_impl(image, geometry, backyard, expansion_level,
                               true, query, known_lengths, known_count,
                               removed);
}

bool bcf_vx_bucket_delete(uint8_t bucket[64], const bcf_x_geometry_t *geometry,
                          bool backyard, uint32_t expansion_level,
                          const bcf_x_record_t *query,
                          bcf_x_record_t *removed) {
  if (bucket == NULL || geometry == NULL || query == NULL)
    return false;
  return vx_bucket_delete_impl(bucket, geometry, backyard, expansion_level,
                               false, query, UINT32_MAX, 0u, removed);
}

static bool vx_bucket_delete_exact(uint8_t bucket[64],
                                   const bcf_x_geometry_t *geometry,
                                   bool backyard, uint32_t expansion_level,
                                   const bcf_x_record_t *record) {
  vx_compact_record_t records[64];
  uint32_t count = 0u;
  if (!vx_decode_records(bucket, geometry, backyard, expansion_level, true,
                         UINT32_MAX, UINT32_MAX, 0u, records, &count, NULL))
    return false;
  for (uint32_t i = 0u; i < count; i++) {
    if (records[i].minibucket > record->minibucket)
      break;
    if (records[i].minibucket == record->minibucket &&
        records[i].low_remainder == record->low_remainder &&
        records[i].extension == record->extension &&
        records[i].length == record->length &&
        records[i].crumb == record->crumb) {
      memmove(&records[i], &records[i + 1u],
              (size_t)(count - i - 1u) * sizeof(*records));
      return vx_encode_records_fitted(bucket, geometry, backyard,
                                      expansion_level, records, count - 1u);
    }
  }
  return false;
}

/* An aliased backyard represents two CRUMB owners in one packed stream.
 * Decode it once, select each owner's longest compatible record, then retain
 * the first-CRUMB choice on an equal length. A paired counter experiment
 * showed this avoids a failed first-owner delete/rebuild before the second
 * owner succeeds. Distinct backyards retain the established fast-delete
 * kernel. */
static bool vx_bucket_delete_aliased(uint8_t bucket[64],
                                     const bcf_x_geometry_t *geometry,
                                     uint32_t expansion_level,
                                     const bcf_x_record_t *query,
                                     uint32_t first_crumb,
                                     uint32_t second_crumb,
                                     bcf_x_record_t *removed,
                                     uint32_t *selected_choice) {
  vx_compact_record_t records[64];
  uint32_t count = 0u;
#if defined(__CPROVER__) && defined(BCF_CBMC_X_ALIAS_SCAN)
  /* Decoded-array input, not a claim about the decoder. The separate
   * entry/step/exit leaves bind this actual fold; codec lifting remains an
   * explicit predecessor obligation in bcf_qualification_joins.md. */
  extern bool bcf_cbmc_alias_decode(uint8_t *, const bcf_x_geometry_t *,
      uint32_t, const bcf_x_record_t *, vx_compact_record_t *, uint32_t *);
  extern uint32_t bcf_cbmc_alias_start(vx_compact_record_t *, uint32_t,
      uint32_t *, uint32_t *);
  extern void bcf_cbmc_alias_observe(const vx_compact_record_t *, uint32_t,
      uint32_t, uint32_t, bool);
  extern void bcf_cbmc_alias_exit(const vx_compact_record_t *, uint32_t,
      uint32_t, uint32_t);
  if (!bcf_cbmc_alias_decode(bucket, geometry, expansion_level, query,
                             records, &count))
    return false;
#else
  if (!vx_decode_records(bucket, geometry, true, expansion_level, true,
                         query->minibucket, UINT32_MAX, 0u, records, &count,
                         NULL))
    return false;
#endif
  uint32_t first = UINT32_MAX, second = UINT32_MAX;
#if defined(__CPROVER__) && defined(BCF_CBMC_X_ALIAS_SCAN) && BCF_CBMC_X_ALIAS_PHASE == 0
  bcf_cbmc_alias_observe(records, 0u, first, second, false);
  return false; /* Entry cutpoint, not the operation's result. */
#endif
  for (uint32_t i =
#if defined(__CPROVER__) && defined(BCF_CBMC_X_ALIAS_SCAN)
           bcf_cbmc_alias_start(records, count, &first, &second);
#else
           0u;
#endif
       i < count; ++i) {
#if defined(__CPROVER__) && defined(BCF_CBMC_X_ALIAS_SCAN) && BCF_CBMC_X_ALIAS_PHASE == 1
    if (records[i].minibucket > query->minibucket) {
      bcf_cbmc_alias_observe(records, i, first, second, true);
      return false;
    }
    if (records[i].minibucket != query->minibucket ||
        records[i].low_remainder != query->low_remainder ||
        !bcf_x_extension_matches(records[i].extension, records[i].length,
                                 query->extension)) {
      bcf_cbmc_alias_observe(records, i, first, second, false);
      return false;
    }
#endif
    if (records[i].minibucket > query->minibucket)
      break;
    if (records[i].minibucket != query->minibucket ||
        records[i].low_remainder != query->low_remainder ||
        !bcf_x_extension_matches(records[i].extension, records[i].length,
                                 query->extension))
      continue;
    if (records[i].crumb == first_crumb &&
        (first == UINT32_MAX ||
#if defined(__CPROVER__) && defined(BCF_CBMC_X_ALIAS_MUTATE_LONGEST)
         records[i].length < records[first].length))
#else
         records[i].length > records[first].length))
#endif
      first = i;
    else if (records[i].crumb == second_crumb &&
             (second == UINT32_MAX ||
              records[i].length > records[second].length))
      second = i;
#if defined(__CPROVER__) && defined(BCF_CBMC_X_ALIAS_SCAN) && BCF_CBMC_X_ALIAS_PHASE == 1
    bcf_cbmc_alias_observe(records, i, first, second, false);
    return false; /* One transition; the exit leaf imports its induction. */
#endif
  }
#if defined(__CPROVER__) && defined(BCF_CBMC_X_ALIAS_SCAN) && BCF_CBMC_X_ALIAS_PHASE == 1
  /* A step input has ordinal<count and every body path reaches its cutpoint.
   * Assert, do not assume, that the zero-iteration/tail path is unreachable.
   * Without this boundary CBMC expands an infeasible fitted-encoder tail
   * before solving the loop-entry predicate, defeating the memory split. */
  __CPROVER_assert(false, "bcf_x_alias_step_tail_unreachable");
  return false;
#endif
  uint32_t selected = first;
  uint32_t choice = 0u;
  if (selected == UINT32_MAX ||
      (second != UINT32_MAX &&
       records[second].length > records[selected].length)) {
    selected = second;
    choice = 1u;
  }
#if defined(__CPROVER__) && defined(BCF_CBMC_X_ALIAS_SCAN) && BCF_CBMC_X_ALIAS_PHASE == 2
  bcf_cbmc_alias_exit(records, count, selected, choice);
  return selected != UINT32_MAX; /* Selection only; no writer summary. */
#endif
  if (selected == UINT32_MAX)
    return false;
  if (removed != NULL)
    *removed = vx_widen_record(&records[selected]);
  memmove(&records[selected], &records[selected + 1u],
          (size_t)(count - selected - 1u) * sizeof(*records));
  BCF_X_TEST_EVENT(rebuild_delete++);
  if (!vx_encode_records_fitted(bucket, geometry, true, expansion_level,
                                records, count - 1u))
    return false;
  *selected_choice = choice;
  return true;
}


typedef struct {
  bcf_x_geometry_t geometry;
  uint32_t front_count;
  uint32_t back_count;
  uint32_t addressable_back_count;
  uint32_t back_scale;
  vx_level_layout_t layout;
  uint64_t front_bytes;
  uint64_t back_bytes;
  uint64_t logical_bytes;
  uint64_t table_bytes;
  uint64_t allocated_bytes;
} x_table_dimensions_t;

static bool x_add_with_limit(uint64_t left, uint64_t right, uint64_t limit,
                             uint64_t *sum) {
  if (sum == NULL || left > limit || right > limit - left)
    return false;
  *sum = left + right;
  return true;
}

/* Pure constructor arithmetic. Keeping the aggregate-byte checks here makes
 * the public logical/allocated metrics representable whenever a table exists,
 * even on a narrower size_t data model. */
static bool x_table_dimensions(bcf_x_profile_t profile,
                               uint32_t base_front_count,
                               uint32_t expansion_level,
                               uint64_t byte_limit,
                               x_table_dimensions_t *dimensions) {
  if (dimensions == NULL)
    return false;
  *dimensions = (x_table_dimensions_t){0};

  bcf_x_geometry_t geometry;
  vx_level_layout_t layout;
  if (!bcf_x_geometry(profile, &geometry) || base_front_count == 0u ||
      !vx_level_layout(&geometry, expansion_level, &layout))
    return false;

  const uint64_t scale = UINT64_C(1) << expansion_level;
  if ((uint64_t)base_front_count > UINT32_MAX / scale)
    return false;
  const uint64_t front_count = (uint64_t)base_front_count * scale;
  size_t crumb_front_count = (size_t)front_count;
#if defined(__CPROVER__) && defined(BCF_CBMC_MUTATE_X_DIMENSIONS_FLOOR_BACK)
  /* Sensitivity control: dropping a partial final C-group must disagree with
   * the independent constructor-dimensions oracle. */
  crumb_front_count = (crumb_front_count / 8u) * 8u;
#endif
  bcf_crumb_geometry_t crumb_geometry;
  if (!bcf_crumb_geometry_for_front_count(8u, crumb_front_count,
                                           &crumb_geometry) ||
      crumb_geometry.nominal_back_buckets > UINT32_MAX ||
      crumb_geometry.allocated_back_buckets > UINT32_MAX ||
      crumb_geometry.addressable_back_buckets > UINT32_MAX ||
      crumb_geometry.back_scale > UINT32_MAX)
    return false;
  const uint64_t back_count = crumb_geometry.allocated_back_buckets;

  uint64_t front_bytes = 0u, back_bytes = 0u;
  if (!bcf_x_region_bytes_for_limit(front_count, 64u, byte_limit,
                                    &front_bytes) ||
      !bcf_x_region_bytes_for_limit(back_count, 64u, byte_limit,
                                    &back_bytes))
    return false;
  uint64_t logical_bytes = 0u, allocated_bytes = 0u;
  const uint64_t table_bytes = sizeof(bcf_x_table_t);
  if (!x_add_with_limit(front_bytes, back_bytes, byte_limit, &logical_bytes) ||
      !x_add_with_limit(table_bytes, logical_bytes,
                        byte_limit, &allocated_bytes))
    return false;

  *dimensions = (x_table_dimensions_t){
      .geometry = geometry,
      .front_count = (uint32_t)front_count,
      .back_count = (uint32_t)back_count,
      .addressable_back_count =
          (uint32_t)crumb_geometry.addressable_back_buckets,
      .back_scale = (uint32_t)crumb_geometry.back_scale,
      .layout = layout,
      .front_bytes = front_bytes,
      .back_bytes = back_bytes,
      .logical_bytes = logical_bytes,
      .table_bytes = table_bytes,
      .allocated_bytes = allocated_bytes,
  };
  return true;
}

static bool x_backyard_to_front(const bcf_x_table_t *table,
                                uint32_t back_bucket, uint32_t crumb,
                                uint32_t *front_out);

#ifdef DRAUGR_BCF_TESTING
void bcf_x_test_events_reset(void) {
  memset(&g_bcf_x_test_events, 0, sizeof(g_bcf_x_test_events));
}
bcf_x_test_events_t bcf_x_test_events_get(void) {
  return g_bcf_x_test_events;
}
void bcf_x_test_force_rebuild_mutation(bool enabled) {
  g_bcf_x_test_force_rebuild_mutation = enabled;
}

void bcf_x_test_force_expand_insert_error(bcf_err_t error) {
  g_bcf_x_test_force_expand_insert_error = error;
}

void bcf_x_test_force_merge_insert_error(bcf_err_t error) {
  g_bcf_x_test_force_merge_insert_error = error;
}

bcf_err_t bcf_x_test_exchange_direct_merge_error(bcf_err_t error) {
  bcf_err_t previous = g_bcf_x_test_force_direct_merge_error;
  g_bcf_x_test_force_direct_merge_error = error;
  return previous;
}

void bcf_x_test_force_generation_migrate_error(size_t ordinal,
                                               bcf_err_t error) {
  assert((ordinal == 0u && error == BCF_OK) ||
         (ordinal != 0u && error != BCF_OK));
  g_bcf_x_test_generation_migrate_ordinal = ordinal;
  g_bcf_x_test_generation_migrate_error = error;
}

bool bcf_x_test_dimensions(bcf_x_profile_t profile,
                           uint32_t base_front_count,
                           uint32_t expansion_level, uint64_t byte_limit,
                           bcf_x_test_dimensions_t *dimensions) {
  if (dimensions == NULL)
    return false;
  x_table_dimensions_t internal;
  if (!x_table_dimensions(profile, base_front_count, expansion_level,
                          byte_limit, &internal)) {
    *dimensions = (bcf_x_test_dimensions_t){0};
    return false;
  }
  *dimensions = (bcf_x_test_dimensions_t){
      .geometry = internal.geometry,
      .front_count = internal.front_count,
      .back_count = internal.back_count,
      .addressable_back_count = internal.addressable_back_count,
      .back_scale = internal.back_scale,
      .length_bits = internal.layout.length_bits,
      .low_remainder_bits = internal.layout.low_remainder_bits,
      .usable_bits = internal.layout.usable_bits,
      .front_record_bits = internal.layout.front_record_bits,
      .back_record_bits = internal.layout.back_record_bits,
      .front_capacity = internal.layout.front_capacity,
      .back_capacity = internal.layout.back_capacity,
      .front_bytes = internal.front_bytes,
      .back_bytes = internal.back_bytes,
      .logical_bytes = internal.logical_bytes,
      .table_bytes = internal.table_bytes,
      .allocated_bytes = internal.allocated_bytes,
  };
  return true;
}

bool bcf_x_test_layout(const bcf_x_table_t *table,
                       bcf_x_test_layout_t *layout) {
  if (table == NULL || layout == NULL)
    return false;
  *layout = (bcf_x_test_layout_t){
      .profile = table->profile,
      .geometry = table->geometry,
      .front_address = (uintptr_t)table->front,
      .back_address = (uintptr_t)table->back,
      .base_front_count = table->base_front_count,
      .front_count = table->front_count,
      .back_count = table->back_count,
      .back_scale = table->back_scale,
      .expansion_level = table->level,
      .front_capacity = table->front_capacity,
      .back_capacity = table->back_capacity,
      .count = bcf_x_table_count(table),
  };
  return true;
}

bool bcf_x_test_copy_bucket(const bcf_x_table_t *table, bool backyard,
                            uint32_t index, uint8_t bucket[64]) {
  if (table == NULL || bucket == NULL ||
      index >= (backyard ? table->back_count : table->front_count))
    return false;
  const uint8_t *source =
      (backyard ? table->back : table->front) + (size_t)index * 64u;
  memcpy(bucket, source, 64u);
  return true;
}

bool bcf_x_test_backyard_to_front(const bcf_x_table_t *table,
                                  uint32_t back_bucket, uint32_t crumb,
                                  uint32_t *front_out) {
  return x_backyard_to_front(table, back_bucket, crumb, front_out);
}

bool bcf_x_test_replace_bucket(bcf_x_table_t *table, bool backyard,
                               uint32_t index, const uint8_t bucket[64]) {
  if (table == NULL || bucket == NULL ||
      index >= (backyard ? table->back_count : table->front_count))
    return false;
  uint8_t *destination =
      (backyard ? table->back : table->front) + (size_t)index * 64u;
  memcpy(destination, bucket, 64u);
  return true;
}

static void x_test_record_insert(const bcf_x_table_t *table,
                                 const bcf_x_decoded_t *decoded) {
  uint32_t index = g_bcf_x_test_events.inserted_event_count++;
  if (index >= BCF_X_TEST_EVENT_LOG_CAPACITY) {
    g_bcf_x_test_events.event_log_overflow = true;
    return;
  }
  assert(bcf_x_encode(&table->geometry, table->base_front_count, table->level,
                      decoded,
                      &g_bcf_x_test_events.inserted_fingerprints[index]));
  g_bcf_x_test_events.inserted_lengths[index] = (uint8_t)decoded->length;
}
static void x_test_record_delete(uint64_t fingerprint, uint32_t length) {
  uint32_t index = g_bcf_x_test_events.deleted_event_count++;
  if (index >= BCF_X_TEST_EVENT_LOG_CAPACITY) {
    g_bcf_x_test_events.event_log_overflow = true;
    return;
  }
  g_bcf_x_test_events.deleted_fingerprints[index] = fingerprint;
  g_bcf_x_test_events.deleted_lengths[index] = (uint8_t)length;
}
#define BCF_X_TEST_RECORD_INSERT(table_, decoded_)                             \
  x_test_record_insert((table_), (decoded_))
#define BCF_X_TEST_RECORD_DELETE(fingerprint_, length_)                       \
  x_test_record_delete((fingerprint_), (length_))
#else
#define BCF_X_TEST_RECORD_INSERT(table_, decoded_) ((void)0)
#define BCF_X_TEST_RECORD_DELETE(fingerprint_, length_) ((void)0)
#endif

/* A broad experiment previously rejected direct current-level decomposition
 * because BCF53X live deletion regressed about 4%. Mutations, replay, and
 * batch decoding therefore keep this established canonical re-split. Point
 * lookup is qualified separately below: it cannot alter representation. */
static inline void x_table_decode_full_known(const bcf_x_table_t *table,
                                             uint64_t fingerprint,
                                             uint32_t minibuckets,
                                             uint32_t remainder_bits,
                                             bcf_x_decoded_t *decoded) {
  uint64_t base_remainder = fingerprint & low_mask(remainder_bits);
  uint64_t quotient = fingerprint >> remainder_bits;
  uint64_t front_quotient = quotient / minibuckets;
  uint64_t base_minibucket = quotient - front_quotient * minibuckets;
  uint64_t extension_source, base_front;
  x_divmod_fronts(front_quotient, table->base_front_count, &extension_source,
                  &base_front);
  if (table->level == 0u) {
    *decoded = (bcf_x_decoded_t){.front_bucket = (uint32_t)base_front,
                                 .minibucket = (uint32_t)base_minibucket,
                                 .low_remainder = (uint32_t)base_remainder};
    return;
  }
  uint32_t low_bits = remainder_bits - table->level;
  uint64_t borrowed = base_remainder >> low_bits;
  uint64_t transformed =
      ((base_front * minibuckets + base_minibucket) << table->level) + borrowed;
  uint64_t transformed_front = transformed / minibuckets;
  *decoded = (bcf_x_decoded_t){
      .front_bucket = (uint32_t)transformed_front,
      .minibucket =
          (uint32_t)(transformed - transformed_front * minibuckets),
      .low_remainder = (uint32_t)(base_remainder & low_mask(low_bits)),
      .extension = (uint32_t)(extension_source & low_mask(table->level)),
      .length = table->level,
  };
}

/* At the active width, dividing by the profile constant leaves a
 * quotient whose low log2(F) bits are the owner and whose next L bits
 * are the extension. Keep the existing level-zero and general decoders. */
static inline void x_point_route(const bcf_x_table_t *table, uint64_t hash,
                                 uint32_t minis, uint32_t base_bits,
                                 bcf_x_decoded_t *decoded) {
  const uint32_t level = table->level;
  const uint32_t fronts = table->front_count;
  if (level != 0u && (fronts & (fronts - 1u)) == 0u) {
    const uint32_t bits = base_bits - level;
    const uint64_t q = hash >> bits;
    const uint64_t u = q / minis;
    *decoded = (bcf_x_decoded_t){
        .front_bucket = (uint32_t)u & (fronts - 1u),
        .minibucket = (uint32_t)(q - u * minis),
        .low_remainder = (uint32_t)(hash & low_mask(bits)),
        .extension = (uint32_t)((u >> __builtin_ctz(fronts)) & low_mask(level)),
        .length = level,
    };
    return;
  }
  x_table_decode_full_known(table, hash, minis, base_bits, decoded);
}

/* Computing the extension quotient independently via M*F helped expanded
 * BCF53X queries in paired AMD 9600X trials, but the extra live state added
 * a saved register and cost about 2% at level zero. An outlined rescue
 * added 9% instructions to expanded absent lookup without a cycle gain.
 * Keep this extension decomposition; the fixed cached-reciprocal result does
 * not transfer directly to X's quotient-and-remainder consumer. */
/* Expanded ARM point queries use the existing bounded quotients below:
 * q < 2^51 for /36 and q < 2^59 for /53. Paired Cortex-A720 scalar/NEON
 * confirmation saved about 0.7--1.8% complete point-query cycles. The rounded
 * reciprocal's error stays below the 1/M gap; /53 uses high64 then >>1.
 * TX keeps its original quotient because both bounded bindings failed to
 * establish a gain. Mutations, replay and 53X/TX query batches retain their
 * canonical decoders; all geometry is loaded after admission. */
#if defined(__CBMC__) && defined(BCF_CBMC_IMPORT_RECIPROCAL_PRODUCT)
/* Caller composition imports only the product-range theorem, not a decoded
 * result. Its numeric prerequisites and algebraic join are documented in
 * tests/bcf_qualification_composition.md; the harness asserts operand binding. */
#define X_DIRECT_RECIPROCAL_PRODUCT(q_, c_, shift_) \
  bcf_cbmc_reciprocal_product(q_, c_, shift_)
#else
#define X_DIRECT_RECIPROCAL_PRODUCT(q_, c_, shift_) ((__uint128_t)q_ * c_)
#endif
static inline void x_table_decode_known_direct_expanded(
    const bcf_x_table_t *table, uint64_t fingerprint, uint32_t record_length,
    uint32_t minibuckets, uint32_t remainder_bits,
    bcf_x_decoded_t *decoded) {
  const uint32_t level = table->level;
  const uint32_t low_bits = remainder_bits - level;
  const uint64_t quotient = fingerprint >> low_bits;
  uint64_t ordinal, minibucket;
#if defined(__CBMC__) && defined(BCF_CBMC_IMPORT_DIRECT_DIVMOD)
  /* Later projection consumer: the earlier direct-prefix proofs establish
   * the complete ordinal/remainder for these operands. They execute the
   * source coefficient and extraction; this import cannot run in them. */
  bcf_cbmc_import_direct_divmod(quotient, minibuckets, &ordinal, &minibucket);
#else
#if (defined(__x86_64__) || defined(__aarch64__)) &&                         \
    defined(__SIZEOF_INT128__) && __SIZEOF_INT128__ >= 16 &&                 \
    !defined(DRAUGR_BCF_TEST_FORCE_NO_UINT128)
  /* At L1--L3, q < 2^51 for 36X and q < 2^59 for 53X. Rounded-up
   * reciprocals are exact: quotient error is < 2^-13 for /36 and < 1/64
   * for /53, below the respective 1/M gaps. Paired x86 PMU trials favored
   * removing the /36 post-shift and /53 correction chain in expanded queries.
   * Keep L0, mutation/replay decoding and the extension division unchanged. */
  if (minibuckets == 36u) {
    const uint64_t coefficient = UINT64_MAX / UINT64_C(36) + UINT64_C(1)
#if defined(__CBMC__) && defined(BCF_CBMC_RECIPROCAL_MUTATE_COEFFICIENT)
        + UINT64_C(1)
#endif
        ;
    ordinal = (uint64_t)(X_DIRECT_RECIPROCAL_PRODUCT(quotient, coefficient,
                                                   64u) >> 64u);
    minibucket = quotient - ordinal * UINT64_C(36);
  } else if (minibuckets == 53u) {
    const __uint128_t basis = (__uint128_t)1u << 65u;
    const uint64_t coefficient = (uint64_t)((basis + 52u) / 53u);
    ordinal = (uint64_t)(X_DIRECT_RECIPROCAL_PRODUCT(quotient, coefficient,
                                                   65u) >> 64u) >>
#if defined(__CBMC__) && defined(BCF_CBMC_RECIPROCAL_MUTATE_EXTRA_SHIFT)
        2u;
#else
        1u;
#endif
    minibucket = quotient - ordinal * UINT64_C(53);
  } else
#endif
  x_divmod_minibuckets(quotient, minibuckets, &ordinal, &minibucket);
#endif
#if defined(__CBMC__) && defined(BCF_CBMC_ASSERT_DIRECT_DIVMOD)
  /* Observe the actual full-width reciprocal/division result. The harness
   * constructs its independent Euclidean input; this checks, rather than
   * assumes, the quotient and remainder before their later projections. */
  bcf_cbmc_assert_direct_divmod(quotient, ordinal, minibucket, minibuckets);
#endif
#if defined(__CBMC__) && defined(BCF_CBMC_DIRECT_PREFIX_ONLY)
  /* The prefix harness asserts the full-width result above. Projection is
   * proved by strictly later consumers, not assumed by this slice. */
  return;
#endif
  const uint64_t front_low = ordinal & low_mask(level);
  const uint64_t high = ordinal >> level;
  uint64_t extension_source, front_high;
  x_divmod_fronts(high, table->base_front_count, &extension_source,
                  &front_high);
  const uint64_t front = (front_high << level) | front_low;
  assert(level != 0u && record_length <= level);
  assert(front < table->front_count);
  *decoded = (bcf_x_decoded_t){
      .front_bucket = (uint32_t)front,
      .minibucket = (uint32_t)minibucket,
      .low_remainder = (uint32_t)(fingerprint & low_mask(low_bits)),
      .extension = (uint32_t)(extension_source & low_mask(record_length)),
      .length = record_length,
  };
}
#undef X_DIRECT_RECIPROCAL_PRODUCT

#ifdef DRAUGR_BCF_TESTING
bool bcf_x_test_decode_direct(const bcf_x_table_t *table, uint64_t fingerprint,
                              uint32_t record_length,
                              bcf_x_decoded_t *decoded) {
  if (table == NULL || decoded == NULL || record_length > table->level)
    return false;
  if (table->level == 0u)
    return bcf_x_decode(&table->geometry, table->base_front_count, 0u,
                        record_length, fingerprint, decoded);
  switch (table->profile) {
  case BCF_X_PROFILE_53:
    x_table_decode_known_direct_expanded(table, fingerprint, record_length,
                                         53u, 8u, decoded);
    return true;
  case BCF_X_PROFILE_36:
    x_table_decode_known_direct_expanded(table, fingerprint, record_length,
                                         36u, 16u, decoded);
    return true;
  case BCF_X_PROFILE_52T:
    x_table_decode_known_direct_expanded(table, fingerprint, record_length,
                                         52u, 8u, decoded);
    return true;
  }
  return false;
}
#endif

static bool x_table_decode_full(const bcf_x_table_t *table,
                                uint64_t fingerprint,
                                bcf_x_decoded_t *decoded) {
  switch (table->profile) {
  case BCF_X_PROFILE_53:
    x_table_decode_full_known(table, fingerprint, 53u, 8u, decoded);
    return true;
  case BCF_X_PROFILE_36:
    x_table_decode_full_known(table, fingerprint, 36u, 16u, decoded);
    return true;
  case BCF_X_PROFILE_52T:
    x_table_decode_full_known(table, fingerprint, 52u, 8u, decoded);
    return true;
  }
  return false;
}

static void *x_aligned_zero(size_t bytes) {
  size_t rounded = (bytes + 63u) & ~(size_t)63u;
  if (rounded == 0u)
    rounded = 64u;
  void *memory = aligned_alloc(64u, rounded);
  if (memory != NULL)
    memset(memory, 0, rounded);
  return memory;
}

static uint8_t *x_front(bcf_x_table_t *table, uint32_t index) {
  return table->front + (size_t)index * 64u;
}

static const uint8_t *x_front_const(const bcf_x_table_t *table,
                                    uint32_t index) {
  return table->front + (size_t)index * 64u;
}

static uint8_t *x_back(bcf_x_table_t *table, uint32_t index) {
  return table->back + (size_t)index * 64u;
}

static const uint8_t *x_back_const(const bcf_x_table_t *table,
                                   uint32_t index) {
  return table->back + (size_t)index * 64u;
}

static void x_map_back(const bcf_x_table_t *table, uint32_t front,
                       uint32_t buckets[2], uint32_t crumbs[2]) {
  uint32_t d0 = front & 7u;
  buckets[0] = front >> 3u;
  uint32_t d1 = buckets[0] & 7u;
  buckets[1] = (buckets[0] >> 3u) + d0 * (table->back_scale + 1u);
  crumbs[0] = d0 << 1u;
  crumbs[1] = (d1 << 1u) | 1u;
}

/* Invert one CRUMB mapping. The even choice carries the low base-8 digit
 * directly. The odd choice partitions backyard indices into digit-0 regions
 * of width back_scale + 1. Re-map before accepting the candidate so malformed
 * crumbs and truncated final regions cannot manufacture an owner. */
static bool x_backyard_to_front(const bcf_x_table_t *table,
                                uint32_t back_bucket, uint32_t crumb,
                                uint32_t *front_out) {
  if (table == NULL || front_out == NULL || back_bucket >= table->back_count ||
      crumb >= 16u)
    return false;
  uint64_t front;
  uint32_t choice;
  if ((crumb & 1u) == 0u) {
    front = (uint64_t)back_bucket * 8u + (crumb >> 1u);
    choice = 0u;
  } else {
    uint32_t span = table->back_scale + 1u;
    uint32_t digit0 = back_bucket / span;
    uint32_t q_high = back_bucket % span;
    uint32_t q = q_high * 8u + (crumb >> 1u);
    front = (uint64_t)q * 8u + digit0;
    choice = 1u;
  }
  if (front >= table->front_count)
    return false;
  uint32_t buckets[2], crumbs[2];
  x_map_back(table, (uint32_t)front, buckets, crumbs);
  if (buckets[choice] != back_bucket || crumbs[choice] != crumb)
    return false;
  *front_out = (uint32_t)front;
  return true;
}

static bool x_try_lock_bucket(uint8_t *bucket) {
  /* The inline-LSE screening is documented with the fixed BCF52T lock
   * helper. It did not support adding a separately dispatched lock leaf. */
  uint8_t expected = __atomic_load_n(bucket + 63u, __ATOMIC_RELAXED);
  while ((expected & BCF_X_LOCK_MASK) == 0u) {
    uint8_t desired = expected | BCF_X_LOCK_MASK;
    if (__atomic_compare_exchange_n(bucket + 63u, &expected, desired, false,
                                    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
      return true;
  }
  return false;
}

#ifdef DRAUGR_BCF_LOCK_BENCHMARK
static _Thread_local bcf_lock_benchmark_stats_t bcf_x_lock_benchmark_stats;

void bcf_x_lock_benchmark_reset(void) {
  bcf_x_lock_benchmark_stats = (bcf_lock_benchmark_stats_t){0};
}

void bcf_x_lock_benchmark_read(bcf_lock_benchmark_stats_t *out) {
  if (out != NULL)
    *out = bcf_x_lock_benchmark_stats;
}

static inline void bcf_x_lock_benchmark_record(unsigned failures) {
  bcf_x_lock_benchmark_stats.acquisitions++;
  bcf_x_lock_benchmark_stats.failed_acquisitions += failures;
  if (failures > bcf_x_lock_benchmark_stats.maximum_failures)
    bcf_x_lock_benchmark_stats.maximum_failures = failures;
}
#else
static inline void bcf_x_lock_benchmark_record(unsigned failures) {
  (void)failures;
}
#endif

/* One pause/yield per read-CAS failure is deliberate: pinned hot-front
 * measurements found no sufficiently broad tail-latency benefit from bounded
 * exponential backoff. */
static inline void x_lock_relax(void) {
#if defined(__CBMC__)
  /* PAUSE is only a processor scheduling hint. CBMC models the atomic lock
   * operations themselves, not microarchitectural spin-loop behaviour. */
#elif defined(__x86_64__) || defined(__i386__)
  __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(_M_ARM64)
  __asm__ __volatile__("yield" : : : "memory");
#else
  __asm__ __volatile__("" : : : "memory");
#endif
}

static void x_lock_bucket(uint8_t *bucket) {
  /* Waiters that observe the lock set spin on atomic loads rather than
   * repeatedly attempting compare-exchange. */
  unsigned failures = 0u;
  while (!x_try_lock_bucket(bucket)) {
    failures++;
    x_lock_relax();
  }
  bcf_x_lock_benchmark_record(failures);
}

static void x_unlock_bucket(uint8_t *bucket) {
  /* The lock is only the high bit; fetch-and releases it without losing the
   * seven payload bits packed into the same byte. */
  (void)__atomic_fetch_and(bucket + 63u, BCF_X_PAYLOAD_MASK,
                           __ATOMIC_RELEASE);
}

#ifdef DRAUGR_BCF_TESTING
#define BCF_X_SCHEDULE_POINT(operation_, phase_, front_, low_, high_)         \
  bcf_test_schedule_point((operation_), (phase_), true, (front_), (low_),    \
                          (high_))
#else
#define BCF_X_SCHEDULE_POINT(operation_, phase_, front_, low_, high_) ((void)0)
#endif

#ifdef DRAUGR_BCF_TESTING
bool bcf_x_test_try_lock_bucket(uint8_t bucket[64]) {
  return x_try_lock_bucket(bucket);
}

void bcf_x_test_unlock_bucket(uint8_t bucket[64]) {
  x_unlock_bucket(bucket);
}
#endif

static void x_lock_operation(bcf_x_table_t *table, uint32_t front,
                             uint32_t *low, uint32_t *high) {
  if (table->profile != BCF_X_PROFILE_52T)
    return;
  uint32_t buckets[2], crumbs[2];
  x_map_back(table, front, buckets, crumbs);
  (void)crumbs;
  *low = buckets[0] < buckets[1] ? buckets[0] : buckets[1];
  *high = buckets[0] < buckets[1] ? buckets[1] : buckets[0];
  x_lock_bucket(x_front(table, front));
  x_lock_bucket(x_back(table, *low));
  if (*high != *low)
    x_lock_bucket(x_back(table, *high));
}

static void x_unlock_operation(bcf_x_table_t *table, uint32_t front,
                               uint32_t low, uint32_t high) {
  if (table->profile != BCF_X_PROFILE_52T)
    return;
  if (high != low)
    x_unlock_bucket(x_back(table, high));
  x_unlock_bucket(x_back(table, low));
  x_unlock_bucket(x_front(table, front));
}

static void x_count_increment(bcf_x_table_t *table) {
  /* BCF52TX derives its quiescent cardinality from unary metadata.  Keeping
   * no table-wide mutation counter avoids turning independent bucket updates
   * into a shared cache-line RMW after their bucket locks release. */
  if (table->profile != BCF_X_PROFILE_52T)
    table->count++;
}

static void x_count_decrement(bcf_x_table_t *table) {
  if (table->profile != BCF_X_PROFILE_52T)
    table->count--;
}

bcf_err_t bcf_x_table_plan(bcf_x_profile_t profile, uint32_t base_front_count,
                          uint32_t level, bcf_x_generation_plan_t *out) {
  if (out == NULL)
    return BCF_ERR_INVALID_PARAM;
  *out = (bcf_x_generation_plan_t){0};
  bcf_x_geometry_t geometry;
  if (!bcf_x_geometry(profile, &geometry) || base_front_count == 0u ||
      level > geometry.maximum_x)
    return BCF_ERR_INVALID_PARAM;
  x_table_dimensions_t dimensions;
  if (!x_table_dimensions(profile, base_front_count, level, SIZE_MAX, &dimensions))
    return BCF_ERR_OVERFLOW;
  const uint64_t capacity =
      (uint64_t)dimensions.front_count * dimensions.layout.front_capacity +
      (uint64_t)dimensions.addressable_back_count *
          dimensions.layout.back_capacity;
  if (capacity > SIZE_MAX)
    return BCF_ERR_OVERFLOW;
  *out = (bcf_x_generation_plan_t){
      .front_count = dimensions.front_count,
      .back_count = dimensions.back_count,
      .front_capacity = dimensions.layout.front_capacity,
      .back_capacity = dimensions.layout.back_capacity,
      .logical_bytes = (size_t)dimensions.logical_bytes,
      .allocated_bytes = (size_t)dimensions.allocated_bytes,
      .normalization_capacity = (size_t)capacity,
  };
  return BCF_OK;
}

bcf_x_table_t *bcf_x_table_create_tracked(bcf_x_profile_t profile,
                                        uint32_t base_front_count,
                                        uint32_t expansion_level,
                                        bcf_err_t *err, size_t *peak_bytes) {
  if (peak_bytes != NULL)
    *peak_bytes = 0u;
  bcf_x_generation_plan_t plan;
  bcf_err_t error = bcf_x_table_plan(profile, base_front_count, expansion_level,
                                   &plan);
  if (err != NULL)
    *err = error;
  if (error != BCF_OK)
    return NULL;
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH)
  bcf_runtime_dispatch_init();
#endif
  x_table_dimensions_t dimensions;
  if (!x_table_dimensions(profile, base_front_count, expansion_level,
                          SIZE_MAX, &dimensions)) {
    if (err != NULL)
      *err = BCF_ERR_OVERFLOW;
    return NULL;
  }
  if (err != NULL)
    *err = BCF_ERR_ALLOC;
  bcf_x_table_t *table = calloc(1u, sizeof(*table));
  if (table == NULL)
    return NULL;
  if (peak_bytes != NULL)
    *peak_bytes = sizeof(*table);
  table->geometry = dimensions.geometry;
  table->profile = profile;
  table->base_front_count = base_front_count;
  table->front_count = dimensions.front_count;
  table->back_count = dimensions.back_count;
  table->back_scale = dimensions.back_scale;
  table->level = expansion_level;
  table->front_capacity = dimensions.layout.front_capacity;
  table->back_capacity = dimensions.layout.back_capacity;
  table->front = x_aligned_zero((size_t)dimensions.front_bytes);
  if (table->front == NULL) {
    bcf_x_table_destroy(table);
    return NULL;
  }
  if (peak_bytes != NULL)
    *peak_bytes += (size_t)dimensions.front_bytes;
  table->back = x_aligned_zero((size_t)dimensions.back_bytes);
  if (table->back == NULL) {
#if defined(__CPROVER__) && defined(BCF_CBMC_MUTATE_X_ALLOC_CLEANUP)
    /* Allocation-site sensitivity control: omit partial-candidate cleanup. */
#else
    bcf_x_table_destroy(table);
#endif
    return NULL;
  }
  if (peak_bytes != NULL)
    *peak_bytes += (size_t)dimensions.back_bytes;
  if (err != NULL)
    *err = BCF_OK;
  return table;
}

bcf_x_table_t *bcf_x_table_create_checked(bcf_x_profile_t profile,
    uint32_t fronts, uint32_t level, bcf_err_t *err) {
  return bcf_x_table_create_tracked(profile, fronts, level, err, NULL);
}

bcf_x_table_t *bcf_x_table_create(bcf_x_profile_t profile,
                                  uint32_t base_front_count,
                                  uint32_t expansion_level) {
  return bcf_x_table_create_checked(profile, base_front_count, expansion_level,
                                   NULL);
}

void bcf_x_table_destroy(bcf_x_table_t *table) {
  if (table == NULL)
    return;
  free(table->front);
  free(table->back);
  free(table);
}

bcf_err_t bcf_x_table_reset(bcf_x_table_t *table) {
  if (table == NULL)
    return BCF_ERR_INVALID_PARAM;
  memset(table->front, 0, (size_t)table->front_count * 64u);
  memset(table->back, 0, (size_t)table->back_count * 64u);
  if (table->profile != BCF_X_PROFILE_52T)
    table->count = 0u;
  return BCF_OK;
}

static void x_commit_bucket(const bcf_x_table_t *table, uint8_t *destination,
                            const uint8_t source[64]) {
  if (table->profile == BCF_X_PROFILE_52T) {
    memcpy(destination, source, 63u);
    /* The caller owns the lock. Preserve its high bit while publishing the
     * staged byte-63 payload with release ordering before unlock. */
    uint8_t lock = __atomic_load_n(destination + 63u, __ATOMIC_RELAXED) &
                   BCF_X_LOCK_MASK;
    __atomic_store_n(destination + 63u,
                     lock | (source[63] & BCF_X_PAYLOAD_MASK),
                     __ATOMIC_RELEASE);
  } else {
    memcpy(destination, source, 64u);
  }
}

static void x_copy_bucket(const bcf_x_table_t *table, uint8_t destination[64],
                          const uint8_t source[64]) {
  if (table->profile == BCF_X_PROFILE_52T) {
    /* The lock owner copies a stable payload image. The final byte is atomic
     * because its high lock bit can otherwise race with a concurrent waiter. */
    memcpy(destination, source, 63u);
    destination[63] = __atomic_load_n(source + 63u, __ATOMIC_RELAXED);
  } else {
    memcpy(destination, source, 64u);
  }
}

/* A BCF52TX lookup owns the source bucket lock while taking this image.  The
 * resulting image is private: retain payload bits 504..510 but clear byte
 * 63's high lock bit before the caller releases the live bucket.  Keeping
 * this separate from x_copy_bucket() makes it impossible for an early-unlock
 * lookup to accidentally retain a pointer to the live representation.
 * Zen 5 inspection already found two overlapping 32-byte copies at offsets
 * 0 and 31. Explicitly spelling them offers no new work removal; keep the
 * portable 63-byte copy and the separate atomic terminal-byte load. */
static inline void x_snapshot_locked_bucket_52tx(uint8_t destination[64],
                                                  const uint8_t source[64]) {
  memcpy(destination, source, 63u);
  destination[63] = __atomic_load_n(source + 63u, __ATOMIC_RELAXED) &
                    BCF_X_PAYLOAD_MASK;
}

static bool x_vx_bucket_count(const uint8_t bucket[64],
                              const bcf_x_table_t *table, bool backyard,
                              uint32_t *count_out) {
  (void)backyard;
  if (table == NULL || count_out == NULL)
    return false;
  uint32_t lengths = 0u, count = 0u;
  if (!vx_table_metadata_extent(bucket, table->geometry.minibuckets, &lengths,
                                &count))
    return false;
  (void)lengths;
  *count_out = count;
  return true;
}

/* Compute the occupied bit extent without materializing compact records.
 * The unary extent and length-code sum are sufficient to decide whether a
 * record of a given retained-X width can physically fit. */
static bool x_vx_bucket_used_bits(const uint8_t bucket[64],
                                  const bcf_x_table_t *table, bool backyard,
                                  uint32_t *used_bits, uint32_t *count_out) {
  if (bucket == NULL || table == NULL || used_bits == NULL || count_out == NULL)
    return false;
  uint32_t lengths = 0u, count = 0u;
  if (!vx_table_metadata_extent(bucket, table->geometry.minibuckets, &lengths,
                                &count))
    return false;
  const uint32_t length_bits = vx_length_bits(table->level);
  uint32_t extensions = 0u;
  if (length_bits != 0u &&
      !x_length_sum(bucket, lengths, count, length_bits, table->level,
                    &extensions))
    return false;
  const uint32_t base_width =
      table->geometry.base_remainder_bits - table->level + (backyard ? 4u : 0u);
  uint64_t total = (uint64_t)lengths + (uint64_t)count * length_bits +
                   (uint64_t)count * base_width + extensions;
  if (total > vx_usable_bits(&table->geometry))
    return false;
  *used_bits = (uint32_t)total;
  *count_out = count;
  return true;
}

enum { X_RETAINED_WIDTH_COUNT = 4u };

typedef struct {
  bool present;
  bool incoming;
  bcf_x_record_t record;
} x_tied_record_t;

typedef struct {
  bool evicts;
  x_tied_record_t victim;
  uint32_t destination_choice;
  uint32_t victim_index;
  uint32_t victim_bit;
} x_direct_overflow_plan_t;

/* Dynamic width planning is allowed to carry one selected local overflow
 * decision into the immediately following commit.  It contains no decoded
 * bucket records and remains valid only while the operation's existing locks
 * keep the front and mapped backyards unchanged. */
typedef struct {
  uint32_t length;
  bool has_overflow_plan;
  x_direct_overflow_plan_t overflow;
} x_dynamic_insert_plan_t;

typedef struct {
  bool done;
  bool evicts;
  bcf_x_record_t promoted;
  uint32_t source_choice;
  uint32_t source_image;
  bcf_x_record_t victim;
  uint32_t destination_choice;
  uint32_t destination_image;
} x_normalization_plan_t;

static bool x_pair_equal(const bcf_x_record_t *left,
                         const bcf_x_record_t *right) {
  return !x_pair_less(left, right) && !x_pair_less(right, left);
}

static bool x_record_equal(const bcf_x_record_t *left,
                           const bcf_x_record_t *right) {
  return left->minibucket == right->minibucket &&
         left->low_remainder == right->low_remainder &&
         left->extension == right->extension && left->length == right->length &&
         left->crumb == right->crumb;
}

static uint32_t x_stored_record_bits(const bcf_x_table_t *table,
                                     bool backyard, uint32_t length) {
  return 1u + vx_length_bits(table->level) +
         table->geometry.base_remainder_bits - table->level + length +
         (backyard ? 4u : 0u);
}

/* One representative per retained width is sufficient for placement: tied
 * records of one width consume the same number of bits. Select by value, not
 * physical order, so permuting otherwise identical front/back images cannot
 * change whether the requested width is admitted. */
static void x_consider_tied_record(x_tied_record_t candidates[4],
                                   const bcf_x_record_t *record,
                                   bool incoming) {
  assert(record->length < X_RETAINED_WIDTH_COUNT);
  x_tied_record_t *candidate = &candidates[record->length];
  if (!candidate->present || record->extension < candidate->record.extension ||
      (record->extension == candidate->record.extension && incoming &&
       !candidate->incoming)) {
    *candidate = (x_tied_record_t){
        .present = true, .incoming = incoming, .record = *record};
  }
}

/* Rebuild a front insertion with the selected tied victim. The selection is
 * made by the ownership-domain planner, which can see both backyard budgets;
 * the bucket encoder alone cannot decide which equal (m,r) copy is feasible.
 * For a resident TX victim, initialize output byte 63 first: fitted encoding
 * preserves the private destination's reserved lock bit. */
static bool x_build_front_with_victim(const bcf_x_table_t *table,
                                      const uint8_t source[64],
                                      const bcf_x_record_t *incoming,
                                      const x_tied_record_t *victim,
                                      uint8_t output[64]) {
  if (victim->incoming) {
    memcpy(output, source, 64u);
    return true;
  }

  vx_compact_record_t records[64];
  uint32_t count = 0u;
  if (!vx_decode_records(source, &table->geometry, false, table->level, true,
                         UINT32_MAX, UINT32_MAX, 0u, records, &count, NULL))
    return false;

  uint32_t selected = UINT32_MAX;
  for (uint32_t i = 0u; i < count; ++i) {
    bcf_x_record_t decoded = vx_widen_record(&records[i]);
    if (x_record_equal(&decoded, &victim->record)) {
      selected = i;
      break;
    }
  }
  if (selected == UINT32_MAX)
    return false;
  memmove(&records[selected], &records[selected + 1u],
          (size_t)(count - selected - 1u) * sizeof(*records));
  --count;

  uint32_t position = 0u;
  while (position < count &&
         records[position].minibucket <= incoming->minibucket)
    ++position;
  memmove(&records[position + 1u], &records[position],
          (size_t)(count - position) * sizeof(*records));
  records[position] = vx_narrow_record(incoming);
  return vx_encode_records_fitted(output, &table->geometry, false,
                                  table->level, records, count + 1u);
}

/* Replace the selected terminal copy in a private front. Keep the same
 * order as removal followed by append to the incoming mini-bucket. Only
 * the payload after the victim moves by the difference in retained widths. */
static bool x_replace_front_victim(const bcf_x_table_t *table,
                                   const uint8_t front[64],
                                   const vx_front_insert_view_t *view,
                                   const bcf_x_record_t *record,
                                   const x_direct_overflow_plan_t *plan,
                                   uint8_t image[64]) {
  const bcf_x_record_t *victim = &plan->victim.record;
  const uint32_t i = plan->victim_index;
  const uint32_t low = table->geometry.base_remainder_bits - table->level;
  const uint32_t width = low + record->length;
  const uint32_t old_width = low + victim->length;
  const uint32_t bit = plan->victim_bit;
  const uint32_t used = view->used_bits;
  const uint32_t tag_bits = view->length_bits;
  const uint32_t old_tag = view->metadata_extent + i * tag_bits;
  if (i >= view->count || bit < view->payload_begin || bit + old_width > used ||
      used - old_width + width > vx_usable_bits(&table->geometry))
    return false;

  x_copy_bucket(table, image, front);
  uint32_t payload, tag;
  if (record->minibucket == victim->minibucket) {
    payload = used - old_width;
    tag = view->payload_begin - tag_bits;
    if (i + 1u < view->count) {
      x_bits_shift_left_small(image, bit + old_width, used, old_width);
      if (tag_bits != 0u)
        x_bits_shift_left_small(image, old_tag + tag_bits, view->payload_begin,
                                tag_bits);
    }
    if (width < old_width)
      x_bits_set_small(image, payload + width, old_width - width, 0u);
  } else {
    payload = view->insertion_payload_bit - 1u - tag_bits;
    tag = view->metadata_extent + view->target_end * tag_bits;
    const uint32_t one = record->minibucket + view->target_end;
    const uint32_t last = victim->minibucket + view->count - 1u;
    if (payload > bit || tag > old_tag || one >= last)
      return false;
    /* Make room for a wider incoming record before moving the intervening
     * payloads. For a narrower one, close the gap afterwards. */
    if (width > old_width)
      x_bits_shift_right_small(image, bit + old_width, used, width - old_width);
    x_bits_shift_right_small(image, payload, bit, width);
    if (width < old_width)
      x_bits_shift_left_small(image, bit + old_width, used, old_width - width);
    if (tag_bits != 0u)
      x_bits_shift_right_small(image, tag, old_tag, tag_bits);
    x_bits_shift_right_small(image, one, last, 1u);
    x_bits_set_small(image, one, 1u, 1u);
  }
  x_bits_set_small(image, tag, tag_bits, record->length);
  x_bits_set_small(image, payload, width,
                   record->low_remainder | (record->extension << low));
  return true;
}

/* A resident victim must belong to the last occupied mini-bucket.
 * Decode its entire run so all widths tied at the maximum remain eligible.
 * The insertion view covers this same locked or exclusively owned front. */
static bool x_decode_overflow_suffix(
    const bcf_x_table_t *table, const uint8_t front[64],
    const bcf_x_record_t *incoming, const vx_front_insert_view_t *view,
    vx_compact_record_t records[64], uint32_t *begin_out) {
  assert(view->target_minibucket == incoming->minibucket);
  const uint32_t count = view->count;
  if (count == 0u) {
    *begin_out = 0u;
    return true;
  }
  const uint32_t extent = view->metadata_extent;
  const uint64_t bits0 = x_load_le64(front) & low_mask(extent < 64u ? extent : 64u);
  const uint64_t bits1 = extent > 64u
      ? x_load_le64(front + 8u) & low_mask(extent - 64u) : 0u;
  if (bits0 == 0u && bits1 == 0u)
    return false;
  const uint32_t last = bits1 != 0u
      ? 127u - (uint32_t)__builtin_clzll(bits1)
      : 63u - (uint32_t)__builtin_clzll(bits0);
  if (last < count - 1u)
    return false;
  const uint32_t mini = last - (count - 1u);
  if (mini >= table->geometry.minibuckets)
    return false;
  if (incoming->minibucket > mini) {
    *begin_out = count;
    return true;
  }
  /* Count the trailing ones through the word boundary. The preceding
   * delimiter can be absent when the terminal mini-bucket is zero. */
  const uint64_t zero_hi = last >= 64u ? ~bits1 & low_mask(last - 64u) : 0u;
  const uint64_t zero_lo = ~bits0 & low_mask(last < 64u ? last : 64u);
  const uint32_t first = zero_hi ? 128u - (uint32_t)__builtin_clzll(zero_hi)
      : zero_lo ? 64u - (uint32_t)__builtin_clzll(zero_lo) : 0u;
  const uint32_t begin = first - mini;
  if (begin >= count)
    return false;
  uint32_t extensions = 0u;
  for (uint32_t i = begin; i < count; ++i) {
    const uint32_t length = x_length_get_record(
        front, extent + i * view->length_bits, view->length_bits);
    records[i].length = (uint8_t)length;
    extensions += length;
  }
  const uint32_t low = table->geometry.base_remainder_bits - table->level;
  const uint64_t suffix = (uint64_t)(count - begin) * low + extensions;
  if (view->payload_begin > view->used_bits ||
      suffix > view->used_bits - view->payload_begin)
    return false;
  uint32_t payload = view->used_bits - (uint32_t)suffix;
  for (uint32_t i = begin; i < count; ++i) {
    const uint32_t length = records[i].length;
    const uint32_t packed = x_bits_get_record(front, payload, low + length);
    records[i].minibucket = (uint8_t)mini;
    records[i].low_remainder = (uint16_t)(packed & low_mask(low));
    records[i].extension = (uint8_t)(x_shr_u32(packed, low) & low_mask(length));
    records[i].crumb = 0u;
    payload += low + length;
  }
  *begin_out = begin;
  return true;
}
/* Find a complete local single-overflow plan. This is shared by preflight and
 * staged placement. It exhausts every width-distinct record tied at the
 * structural maximum and both CRUMB destinations; it is not a global
 * repacking search. */
static bcf_err_t x_select_direct_overflow_plan(
    const bcf_x_table_t *table, uint32_t front_index,
    const uint8_t front[64],
    const bcf_x_record_t *incoming, x_direct_overflow_plan_t *plan,
    const vx_front_insert_view_t *view) {
  vx_compact_record_t records[64];
  uint32_t count, front_used, maximum_begin = 0u;
  const uint32_t usable = vx_usable_bits(&table->geometry);
  const uint32_t incoming_bits =
      x_stored_record_bits(table, false, incoming->length);
  if (BCF_X_FAST_MUTATION_ENABLED()) {
    count = view->count;
    front_used = view->used_bits;
  } else if (!vx_decode_records(front, &table->geometry, false, table->level,
                                true, UINT32_MAX, UINT32_MAX, 0u, records,
                                &count, &front_used)) {
    return BCF_ERR_INTEGRITY;
  }
  if (front_used > usable)
    return BCF_ERR_INTEGRITY;
  if (count < 64u && incoming_bits <= usable - front_used) {
    *plan = (x_direct_overflow_plan_t){0};
    return BCF_OK;
  }
  if (BCF_X_FAST_MUTATION_ENABLED() &&
      !x_decode_overflow_suffix(table, front, incoming, view, records,
                                &maximum_begin))
    return BCF_ERR_INTEGRITY;

  bcf_x_record_t maximum = *incoming;
  for (uint32_t i = maximum_begin; i < count; ++i) {
    bcf_x_record_t record = vx_widen_record(&records[i]);
    if (x_pair_less(&maximum, &record))
      maximum = record;
  }

  x_tied_record_t candidates[X_RETAINED_WIDTH_COUNT] = {{0}};
  if (x_pair_equal(incoming, &maximum))
    x_consider_tied_record(candidates, incoming, true);
  for (uint32_t i = maximum_begin; i < count; ++i) {
    bcf_x_record_t record = vx_widen_record(&records[i]);
    if (x_pair_equal(&record, &maximum))
      x_consider_tied_record(candidates, &record, false);
  }

#if defined(__CPROVER__) && defined(BCF_CBMC_MUTATE_X_SINGLE_TIED_VICTIM)
  /* Sensitivity control: restore the former equal-pair behavior by considering
   * only the incoming record when it is tied at the maximum. */
  if (x_pair_equal(incoming, &maximum))
    for (uint32_t length = 0u; length < X_RETAINED_WIDTH_COUNT; ++length)
      if (length != incoming->length)
        candidates[length].present = false;
#endif

  uint32_t buckets[2], crumbs[2];
  x_map_back(table, front_index, buckets, crumbs);
  (void)crumbs;
  uint32_t back_used[2] = {0u, 0u};
  uint32_t back_count[2] = {0u, 0u};
  if (!x_vx_bucket_used_bits(x_back_const(table, buckets[0]), table, true,
                             &back_used[0], &back_count[0]))
    return BCF_ERR_INTEGRITY;
  if (buckets[1] == buckets[0]) {
    back_used[1] = back_used[0];
    back_count[1] = back_count[0];
  } else if (!x_vx_bucket_used_bits(x_back_const(table, buckets[1]), table,
                                    true, &back_used[1], &back_count[1])) {
    return BCF_ERR_INTEGRITY;
  }
  if (front_used > usable || back_used[0] > usable || back_used[1] > usable)
    return BCF_ERR_INTEGRITY;

  const uint32_t first =
      back_count[0] < back_count[1] ? 0u : 1u;
  const uint32_t expanded_bits = front_used + incoming_bits;
  for (uint32_t length = 0u; length < X_RETAINED_WIDTH_COUNT; ++length) {
    const x_tied_record_t *victim = &candidates[length];
    if (!victim->present)
      continue;
    const uint32_t victim_front_bits =
        x_stored_record_bits(table, false, victim->record.length);
    if (expanded_bits < victim_front_bits ||
        expanded_bits - victim_front_bits > usable)
      continue;
    const uint32_t victim_back_bits =
        x_stored_record_bits(table, true, victim->record.length);
    for (uint32_t attempt = 0u; attempt < 2u; ++attempt) {
      const uint32_t choice = attempt == 0u ? first : first ^ 1u;
      if (back_count[choice] < 64u &&
          victim_back_bits <= usable - back_used[choice]) {
        *plan = (x_direct_overflow_plan_t){
            .evicts = true,
            .victim = *victim,
            .destination_choice = choice,
        };
        if (!victim->incoming) {
          /* The rebuild removes the first exact copy in the final run.
           * Recover its payload offset backwards from the known extent. */
          uint32_t bit = front_used;
          plan->victim_index = count;
          for (uint32_t j = count; j > maximum_begin; --j) {
            const bcf_x_record_t r = vx_widen_record(&records[j - 1u]);
            bit -= table->geometry.base_remainder_bits - table->level + r.length;
            if (x_record_equal(&r, &victim->record)) {
              plan->victim_index = j - 1u;
              plan->victim_bit = bit;
            }
          }
        }
        return BCF_OK;
      }
    }
  }
  return BCF_ERR_FULL;
}

/* Select the longest dynamic-X width with a feasible local placement. The
 * direct-overflow decision uses the same tie-complete selector as staging;
 * a width that initially fits in front is admitted conservatively and lets
 * transactional normalization make the complete local decision. Do not retain
 * a decoded full-front snapshot across fallback widths: a paired counter
 * experiment found its stack/materialization cost exceeded the saved decoding.
 */
static bcf_err_t x_table_dynamic_plan_length(const bcf_x_table_t *table,
                                             const bcf_x_decoded_t *decoded,
                                             uint32_t *length_out,
                                             const vx_front_insert_view_t
                                                 *prepared_view,
                                             x_dynamic_insert_plan_t *plan_out) {
  if (table == NULL || decoded == NULL || length_out == NULL ||
      plan_out == NULL)
    return BCF_ERR_INVALID_PARAM;
  *plan_out = (x_dynamic_insert_plan_t){0};
  const uint8_t *front = x_front_const(table, decoded->front_bucket);
  vx_front_insert_view_t local_view;
  const vx_front_insert_view_t *front_view = prepared_view;
  if (front_view == NULL) {
    if (!vx_front_prepare_insert(front, &table->geometry, table->level,
                                 decoded->minibucket, &local_view))
      return BCF_ERR_INTEGRITY;
    front_view = &local_view;
  }
  if (front_view->count < table->front_capacity) {
    *length_out = decoded->length;
    plan_out->length = decoded->length;
    return BCF_OK;
  }

  for (uint32_t length = decoded->length;; --length) {
    bcf_x_record_t incoming = {
        .minibucket = decoded->minibucket,
        .low_remainder = decoded->low_remainder,
        .extension = decoded->extension & (uint32_t)low_mask(length),
        .length = length,
    };
    x_direct_overflow_plan_t plan;
    bcf_err_t status = x_select_direct_overflow_plan(
        table, decoded->front_bucket, front, &incoming, &plan, front_view);
    if (status == BCF_OK) {
      *length_out = length;
      *plan_out = (x_dynamic_insert_plan_t){
          .length = length,
          .has_overflow_plan = true,
          .overflow = plan,
      };
      return BCF_OK;
    }
    if (status != BCF_ERR_FULL)
      return status;
    BCF_X_TEST_EVENT(length_preflight_skipped[length]++);
#if defined(__CPROVER__) && defined(BCF_CBMC_MUTATE_X_SKIP_FALLBACK)
    /* Expected-failure control for the operation qualification: a raw insert
     * may choose the next shorter retained-X width only after this width's
     * local placement alternatives are conclusively impossible. */
    return BCF_ERR_FULL;
#endif
    if (length == 0u)
      break;
  }
  return BCF_ERR_FULL;
}

static bcf_err_t x_select_normalization_plan(
    const bcf_x_table_t *table, const uint8_t front[64],
    const uint8_t back[2][64], uint32_t second, const uint32_t crumbs[2],
    x_normalization_plan_t *plan) {
  vx_compact_record_t front_records[64];
  uint32_t front_count = 0u, front_used = 0u;
  if (!vx_decode_records(front, &table->geometry, false, table->level, true,
                         UINT32_MAX, UINT32_MAX, 0u, front_records,
                         &front_count, &front_used))
    return BCF_ERR_INTEGRITY;
  if (front_count == 0u) {
    *plan = (x_normalization_plan_t){.done = true};
    return BCF_OK;
  }

  bcf_x_record_t maximum = vx_widen_record(&front_records[0]);
  for (uint32_t i = 1u; i < front_count; ++i) {
    bcf_x_record_t record = vx_widen_record(&front_records[i]);
    if (x_pair_less(&maximum, &record))
      maximum = record;
  }
  x_tied_record_t victims[X_RETAINED_WIDTH_COUNT] = {{0}};
  for (uint32_t i = 0u; i < front_count; ++i) {
    bcf_x_record_t record = vx_widen_record(&front_records[i]);
    if (x_pair_equal(&record, &maximum))
      x_consider_tied_record(victims, &record, false);
  }

  vx_compact_record_t back_records[2][64];
  uint32_t back_count[2] = {0u, 0u};
  uint32_t back_used[2] = {0u, 0u};
  const uint32_t image_count = second == 0u ? 1u : 2u;
  for (uint32_t image = 0u; image < image_count; ++image)
    if (!vx_decode_records(back[image], &table->geometry, true, table->level,
                           true, UINT32_MAX, UINT32_MAX, 0u,
                           back_records[image], &back_count[image],
                           &back_used[image]))
      return BCF_ERR_INTEGRITY;

  /* Keep the minimum and tied-candidate passes separate. A fused collector
   * was measured on tied mixed-width normalizations but did not improve cycles
   * consistently across X profiles. */
  bool found_minimum = false;
  bcf_x_record_t minimum = {0};
  for (uint32_t choice = 0u; choice < 2u; ++choice) {
#if defined(__CPROVER__) && defined(BCF_CBMC_MUTATE_X_NORMALIZE_SKIP_SECOND_CHOICE)
    /* Expected-failure control: every exchange must inspect both ownership
     * choices, including when their mappings alias one physical bucket. */
    if (choice == 1u)
      continue;
#endif
    const uint32_t image = choice == 0u ? 0u : second;
    for (uint32_t i = 0u; i < back_count[image]; ++i) {
      bcf_x_record_t record = vx_widen_record(&back_records[image][i]);
      if (record.crumb == crumbs[choice] &&
          (!found_minimum || x_pair_less(&record, &minimum))) {
        minimum = record;
        found_minimum = true;
      }
    }
  }
  if (!found_minimum || !x_pair_less(&minimum, &maximum)) {
    *plan = (x_normalization_plan_t){.done = true};
    return BCF_OK;
  }

  x_tied_record_t promoted[2][X_RETAINED_WIDTH_COUNT] = {{{0}}};
#if defined(__CPROVER__) && \
    defined(BCF_CBMC_MUTATE_X_SINGLE_TIED_NORMALIZATION)
  bool retained_one_tied_minimum = false;
#endif
  for (uint32_t choice = 0u; choice < 2u; ++choice) {
#if defined(__CPROVER__) && defined(BCF_CBMC_MUTATE_X_NORMALIZE_SKIP_SECOND_CHOICE)
    if (choice == 1u)
      continue;
#endif
    const uint32_t image = choice == 0u ? 0u : second;
    for (uint32_t i = 0u; i < back_count[image]; ++i) {
      bcf_x_record_t record = vx_widen_record(&back_records[image][i]);
      if (record.crumb == crumbs[choice] &&
          x_pair_equal(&record, &minimum)) {
#if defined(__CPROVER__) && \
    defined(BCF_CBMC_MUTATE_X_SINGLE_TIED_NORMALIZATION)
        /* Sensitivity control: restore the former physical-order-dependent
         * normalization choice by keeping only the first tied minimum. */
        if (retained_one_tied_minimum)
          continue;
        retained_one_tied_minimum = true;
#endif
        x_consider_tied_record(promoted[choice], &record, false);
      }
    }
  }

  const uint32_t usable = vx_usable_bits(&table->geometry);
  if (front_used > usable || back_used[0] > usable ||
      (second != 0u && back_used[1] > usable))
    return BCF_ERR_INTEGRITY;

  /* Prefer a one-way promotion. Among equal structural minima, moving the
   * longest feasible record releases the most shared-backyard space. */
  for (uint32_t offset = 0u; offset < X_RETAINED_WIDTH_COUNT; ++offset) {
    const uint32_t length = X_RETAINED_WIDTH_COUNT - 1u - offset;
    for (uint32_t source = 0u; source < 2u; ++source) {
      if (!promoted[source][length].present)
        continue;
      const uint32_t promoted_bits =
          x_stored_record_bits(table, false, length);
      if (front_count < 64u && promoted_bits <= usable - front_used) {
        *plan = (x_normalization_plan_t){
            .promoted = promoted[source][length].record,
            .source_choice = source,
            .source_image = source == 0u ? 0u : second,
        };
        return BCF_OK;
      }
    }
  }

  /* Otherwise exchange one tied maximum. Width groups make this exhaustive
   * over local tied representatives without a record-by-record Cartesian
   * search. The source bucket is the first destination because its staged
   * removal has already released space. */
  for (uint32_t promoted_offset = 0u;
       promoted_offset < X_RETAINED_WIDTH_COUNT; ++promoted_offset) {
    const uint32_t promoted_length =
        X_RETAINED_WIDTH_COUNT - 1u - promoted_offset;
    for (uint32_t source = 0u; source < 2u; ++source) {
      const x_tied_record_t *promotion = &promoted[source][promoted_length];
      if (!promotion->present)
        continue;
      const uint32_t source_image = source == 0u ? 0u : second;
      const uint32_t promoted_front_bits =
          x_stored_record_bits(table, false, promoted_length);
      const uint32_t promoted_back_bits =
          x_stored_record_bits(table, true, promoted_length);
      if (back_count[source_image] == 0u ||
          back_used[source_image] < promoted_back_bits)
        return BCF_ERR_INTEGRITY;
      for (uint32_t victim_length = 0u;
           victim_length < X_RETAINED_WIDTH_COUNT; ++victim_length) {
        const x_tied_record_t *victim = &victims[victim_length];
        if (!victim->present)
          continue;
        const uint32_t victim_front_bits =
            x_stored_record_bits(table, false, victim_length);
        const uint32_t expanded_front = front_used + promoted_front_bits;
        if (expanded_front < victim_front_bits ||
            expanded_front - victim_front_bits > usable)
          continue;
        const uint32_t victim_back_bits =
            x_stored_record_bits(table, true, victim_length);
        for (uint32_t attempt = 0u; attempt < 2u; ++attempt) {
          const uint32_t destination =
              attempt == 0u ? source : source ^ 1u;
          const uint32_t destination_image =
              destination == 0u ? 0u : second;
          uint32_t destination_used = back_used[destination_image];
          uint32_t destination_count = back_count[destination_image];
          if (destination_image == source_image) {
            destination_used -= promoted_back_bits;
            --destination_count;
          }
          if (destination_count < 64u &&
              victim_back_bits <= usable - destination_used) {
            *plan = (x_normalization_plan_t){
                .evicts = true,
                .promoted = promotion->record,
                .source_choice = source,
                .source_image = source_image,
                .victim = victim->record,
                .destination_choice = destination,
                .destination_image = destination_image,
            };
            return BCF_OK;
          }
        }
      }
    }
  }
  return BCF_ERR_FULL;
}

static bcf_err_t x_normalize_front_partition(bcf_x_table_t *table,
                                              uint32_t front_index,
                                              uint8_t front_copy[64],
                                              uint32_t *changed_back,
                                              uint8_t back_copy[2][64]) {
  uint32_t buckets[2], crumbs[2];
  x_map_back(table, front_index, buckets, crumbs);
  *changed_back = 0u;
#if defined(__CPROVER__) && defined(BCF_CBMC_MUTATE_X_SKIP_PARTITION_NORMALIZATION)
  /* Expected-failure control for the complete partition proof.  Returning
   * before the staged exchange preserves membership but leaves a smaller
   * CRUMB-owned backyard record behind the exact front frontier. */
  (void)back_copy;
  return BCF_OK;
#endif
  x_copy_bucket(table, back_copy[0], x_back(table, buckets[0]));
  const uint32_t second = buckets[0] == buckets[1] ? 0u : 1u;
  if (second != 0u)
    x_copy_bucket(table, back_copy[1], x_back(table, buckets[1]));
  /* Work only on staged images, sharing one image when both choices alias.
   * Each iteration grows the front or improves its ordered prefix. A one-way
   * promotion can leave more smaller records in either backyard, so continue
   * until the complete boundary holds before publishing any bucket. */
  for (;;) {
#if defined(__CPROVER__) && defined(BCF_CBMC_MUTATE_X_STOP_AFTER_FIRST_NORMALIZATION)
    /* Expected-failure control: a successful first promotion need not
     * restore the boundary. The repeated-normalization proof must reject
     * publishing these otherwise complete staged images too early. */
    if (*changed_back != 0u)
      return BCF_OK;
#endif
    x_normalization_plan_t plan = {0};
    bcf_err_t status = x_select_normalization_plan(
        table, front_copy, (const uint8_t(*)[64])back_copy, second, crumbs,
        &plan);
    if (status != BCF_OK || plan.done)
      return status;

    bcf_x_record_t source_record = plan.promoted;
    if (!vx_bucket_delete_exact(back_copy[plan.source_image],
                                &table->geometry, true, table->level,
                                &source_record))
      return BCF_ERR_INTEGRITY;
    bcf_x_record_t promoted = source_record;
    promoted.crumb = 0u;
    _Alignas(64) uint8_t next_front[64];
    if (plan.evicts) {
      x_tied_record_t victim = {
          .present = true, .incoming = false, .record = plan.victim};
      /* Define the reserved bit that the TX encoder preserves. */
      next_front[63] = 0u;
      if (!x_build_front_with_victim(table, front_copy, &promoted, &victim,
                                     next_front))
        return BCF_ERR_INTEGRITY;
      bcf_x_record_t displaced = plan.victim;
      displaced.crumb = crumbs[plan.destination_choice];
      bcf_x_insert_result_t placed = vx_bucket_insert_impl(
          back_copy[plan.destination_image], &table->geometry, true,
          table->level, true, UINT32_MAX, 0u, &displaced);
      if (!placed.inserted || placed.evicted)
        return BCF_ERR_INTEGRITY;
      *changed_back |= 1u << plan.destination_image;
    } else {
      memcpy(next_front, front_copy, sizeof(next_front));
      bcf_x_insert_result_t moved = vx_bucket_insert_impl(
          next_front, &table->geometry, false, table->level, true, UINT32_MAX,
          0u, &promoted);
      if (!moved.inserted || moved.evicted)
        return BCF_ERR_INTEGRITY;
    }
    memcpy(front_copy, next_front, sizeof(next_front));
    *changed_back |= 1u << plan.source_image;
    BCF_X_TEST_EVENT(normalization_swap[plan.source_choice]++);
  }
}

/* An earlier mini-bucket is strictly below the old maximum. At the end,
 * any resident in the same run with a large enough remainder certifies
 * that insertion cannot raise the cutoff. Walk backwards only in that run. */
static bool x_insert_below_cutoff(const uint8_t front[64],
                                  const vx_front_insert_view_t *view,
                                  uint32_t low, uint32_t remainder) {
  if (view->target_end < view->count)
    return true;
  uint32_t bit = view->used_bits;
  for (uint32_t j = view->count; j != 0u; --j) {
    const uint32_t one = view->target_minibucket + j - 1u;
    if (!(front[one >> 3u] & (1u << (one & 7u))))
      break;
    const uint32_t tag = view->metadata_extent + (j - 1u) * view->length_bits;
    bit -= low + x_length_get_record(front, tag, view->length_bits);
    if (remainder <= x_bits_get_record(front, bit, low))
      return true;
  }
  return false;
}

/* Simulate the complete front/back operation and commit only after every
 * affected bucket fits.  Thus a failed candidate is byte-exactly atomic. */
static bcf_err_t
x_table_try_insert_decoded_unlocked(bcf_x_table_t *table,
                                    const bcf_x_decoded_t *decoded,
                                    uint32_t known_lengths,
                                    uint32_t known_front_count,
                                    const vx_front_insert_view_t *prepared_view,
                                    const x_direct_overflow_plan_t
                                        *prepared_overflow_plan) {
  if (table == NULL || decoded == NULL || decoded->length > table->level)
    return BCF_ERR_INVALID_PARAM;
  bcf_x_record_t record = {.minibucket = decoded->minibucket,
                           .low_remainder = decoded->low_remainder,
                           .extension = decoded->extension,
                           .length = decoded->length};
  uint8_t *front = x_front(table, decoded->front_bucket);

  /* The configured front capacity is derived from maximum-width records, so
   * a canonical bucket below that count cannot overflow its bit budget. The
   * operation locks (if any) are already held by the caller. Mutate that
   * guaranteed-fit case in place and reserve transactional staging for the
   * full bucket path where a backyard placement can still fail. */
  vx_front_insert_view_t local_view;
  const vx_front_insert_view_t *front_view = prepared_view;
  if (front_view == NULL) {
    if (!vx_front_prepare_insert(front, &table->geometry, table->level,
                                 decoded->minibucket, &local_view))
      return BCF_ERR_INTEGRITY;
    front_view = &local_view;
  }
  if (known_lengths != UINT32_MAX &&
      (front_view->metadata_extent != known_lengths ||
       front_view->count != known_front_count))
    return BCF_ERR_INTEGRITY;
  if (front_view->count < table->front_capacity ||
      (BCF_X_FAST_MUTATION_ENABLED() &&
       x_stored_record_bits(table, false, record.length) <=
           vx_usable_bits(&table->geometry) - front_view->used_bits &&
       x_insert_below_cutoff(front, front_view,
                             table->geometry.base_remainder_bits - table->level,
                             record.low_remainder))) {
    if (BCF_X_FAST_MUTATION_ENABLED()) {
      bcf_x_insert_result_t placed = {0};
      if (!vx_front_insert_from_view(front, &table->geometry, table->level,
                                     front_view, &record, &placed) ||
          !placed.inserted || placed.evicted)
        return BCF_ERR_INTEGRITY;
    } else {
      /* Keep the established rebuild control reachable in qualification
       * builds.  It independently exercises the packed record shift that the
       * retained view writer replaces on the common path. */
      _Alignas(64) uint8_t front_copy[64];
      uint8_t *target = front;
      if (table->profile == BCF_X_PROFILE_52T) {
        x_copy_bucket(table, front_copy, front);
        target = front_copy;
      }
      bcf_x_insert_result_t placed = vx_bucket_insert_impl(
          target, &table->geometry, false, table->level, true,
          front_view->metadata_extent, front_view->count, &record);
      if (!placed.inserted || placed.evicted)
        return BCF_ERR_INTEGRITY;
      if (target != front)
        x_commit_bucket(table, front, front_copy);
    }
    return BCF_OK;
  }

  _Alignas(64) uint8_t front_copy[64];
  x_direct_overflow_plan_t overflow_plan;
  bcf_err_t status = BCF_OK;
  if (prepared_overflow_plan != NULL)
    overflow_plan = *prepared_overflow_plan;
  else
    status = x_select_direct_overflow_plan(
        table, decoded->front_bucket, front, &record, &overflow_plan, front_view);
  if (status != BCF_OK)
    return status;
  if (!overflow_plan.evicts) {
    x_copy_bucket(table, front_copy, front);
    bcf_x_insert_result_t placed = {0};
    if (BCF_X_FAST_MUTATION_ENABLED()) {
      if (!vx_front_insert_from_view(front_copy, &table->geometry, table->level,
                                     front_view, &record, &placed))
        return BCF_ERR_INTEGRITY;
    } else {
      placed = vx_bucket_insert_impl(front_copy, &table->geometry, false,
                                     table->level, true, UINT32_MAX, 0u, &record);
    }
    if (!placed.inserted || placed.evicted)
      return BCF_ERR_INTEGRITY;
    /* A later occupied mini-bucket makes this incoming pair strictly smaller
     * than the old front maximum. A fitting insertion leaves that maximum
     * unchanged, so a previously legal partition needs no normalization.
     * Avoiding the no-op map/count/copy/normalizer work saved about 9--12%
     * bounded-insertion and 3% churn cycles for mixed L3 BCF53X in twenty
     * paired AMD 9600X PMU trials. BCF36X controls were approximately neutral;
     * terminal-mini insertions retain the full normalization path. */
    if (front_view->target_end < front_view->count) {
      x_commit_bucket(table, x_front(table, decoded->front_bucket), front_copy);
      return BCF_OK;
    }
    _Alignas(64) uint8_t back_copy[2][64];
    uint32_t changed_back = 0u;
    uint32_t mapped[2], crumbs[2];
    x_map_back(table, decoded->front_bucket, mapped, crumbs);
    (void)crumbs;
    uint32_t mapped_count0 = 0u, mapped_count1 = 0u;
    if (!x_vx_bucket_count(x_back(table, mapped[0]), table, true,
                           &mapped_count0) ||
        !x_vx_bucket_count(x_back(table, mapped[1]), table, true,
                           &mapped_count1))
      return BCF_ERR_INTEGRITY;
    status = BCF_OK;
    if (mapped_count0 != 0u || mapped_count1 != 0u)
      status = x_normalize_front_partition(
          table, decoded->front_bucket, front_copy, &changed_back, back_copy);
    if (status != BCF_OK) {
#if defined(__CPROVER__) && defined(BCF_CBMC_MUTATE_X_PUBLISH_FAILED_NORMALIZATION)
      /* Expected-failure control: unsuccessful normalization must not publish
       * even the images changed by earlier successful staging iterations. */
      x_commit_bucket(table, x_front(table, decoded->front_bucket), front_copy);
      for (uint32_t choice = 0u; choice < 2u; ++choice)
        if ((changed_back & (1u << choice)) != 0u)
          x_commit_bucket(table, x_back(table, mapped[choice]), back_copy[choice]);
#endif
      return status;
    }
    x_commit_bucket(table, x_front(table, decoded->front_bucket), front_copy);
    for (uint32_t choice = 0u; choice < 2u; ++choice)
      if ((changed_back & (1u << choice)) != 0u)
        x_commit_bucket(table, x_back(table, mapped[choice]), back_copy[choice]);
    return BCF_OK;
  }

  uint32_t buckets[2], crumbs[2];
  x_map_back(table, decoded->front_bucket, buckets, crumbs);
  const uint32_t choice = overflow_plan.destination_choice;
  _Alignas(64) uint8_t back_copy[64];
  x_copy_bucket(table, back_copy, x_back(table, buckets[choice]));
  bcf_x_record_t backyard_record = overflow_plan.victim.incoming
                                       ? record
                                       : overflow_plan.victim.record;
  backyard_record.crumb = crumbs[choice];
  bcf_x_insert_result_t placed = vx_bucket_insert_impl(
      back_copy, &table->geometry, true, table->level, true, UINT32_MAX, 0u,
      &backyard_record);
  if (!placed.inserted || placed.evicted)
    return BCF_ERR_INTEGRITY;
  if (!overflow_plan.victim.incoming) {
    if (BCF_X_FAST_MUTATION_ENABLED()) {
      if (!x_replace_front_victim(table, front, front_view, &record,
                                  &overflow_plan, front_copy))
        return BCF_ERR_INTEGRITY;
    } else {
      front_copy[63] = 0u; /* The rebuild preserves the TX lock bit. */
      if (!x_build_front_with_victim(table, front, &record,
                                    &overflow_plan.victim, front_copy))
        return BCF_ERR_INTEGRITY;
    }
    x_commit_bucket(table, x_front(table, decoded->front_bucket), front_copy);
  }
  x_commit_bucket(table, x_back(table, buckets[choice]), back_copy);
  BCF_X_TEST_EVENT(backyard_insert[choice]++);
  return BCF_OK;
}

bool bcf_x_replay_valid(bcf_x_profile_t profile, uint32_t base_front_count,
                        uint64_t canonical, uint32_t retained_x) {
  bcf_x_geometry_t geometry;
  bcf_x_decoded_t decoded;
  uint64_t encoded;
  /* Validate at the minimum representable level, independently of the current
   * generation. This permits a valid replay to request automatic growth. */
  return bcf_x_geometry(profile, &geometry) &&
      retained_x <= geometry.maximum_x &&
      bcf_x_decode(&geometry, base_front_count, retained_x, retained_x,
                    canonical, &decoded) &&
      bcf_x_encode(&geometry, base_front_count, retained_x, &decoded, &encoded) &&
      encoded == canonical;
}

/* Exact replay is allowed only once the current encoding level can represent
 * the supplied retained-X tag. Keep this small policy predicate separate from
 * packed insertion so its boundary has a focused bounded proof. */
static bool x_replay_level_permitted(uint32_t level, uint32_t retained_x) {
#if defined(__CPROVER__) && defined(BCF_CBMC_MUTATE_X_REPLAY_MIN_LEVEL)
  return retained_x < level;
#else
  return retained_x <= level;
#endif
}

/* An unpublished candidate has no concurrent observers. Its record came from
 * a validated compatible table, so insertion needs neither operation locks
 * nor the public replay-validity round trip. A paired AArch64 PMU experiment
 * measured 7--11% fewer cycles for BCF53X/BCF36X reconstruction and 15--19%
 * for BCF52TX; the latter confirms that avoiding private-destination locks is
 * part of the baseline rather than credit for direct front construction. */
static bcf_err_t x_candidate_insert_decoded_exact(
    bcf_x_table_t *target, const bcf_x_decoded_t *decoded) {
  if (target == NULL || decoded == NULL || decoded->length > target->level)
    return BCF_ERR_INVALID_PARAM;
  bcf_err_t status = x_table_try_insert_decoded_unlocked(
      target, decoded, UINT32_MAX, 0u, NULL, NULL);
  if (status == BCF_OK)
    x_count_increment(target);
  return status;
}

bcf_err_t bcf_x_table_replay_private(bcf_x_table_t *target,
                                     uint64_t canonical,
                                     uint32_t retained_x) {
  if (target == NULL || !x_replay_level_permitted(target->level, retained_x))
    return BCF_ERR_FULL;
  bcf_x_decoded_t decoded;
  if (!bcf_x_decode(&target->geometry, target->base_front_count,
                    target->level, retained_x, canonical, &decoded))
    return BCF_ERR_INTEGRITY;
  return x_candidate_insert_decoded_exact(target, &decoded);
}

#ifdef __CBMC__
bool bcf_x_cbmc_replay_level_permitted(uint32_t level, uint32_t retained_x) {
  return x_replay_level_permitted(level, retained_x);
}
#endif

bcf_err_t bcf_x_table_replay(bcf_x_table_t *target, uint64_t canonical,
                            uint32_t retained_x) {
  if (target == NULL ||
      !bcf_x_replay_valid(target->profile, target->base_front_count,
                           canonical, retained_x))
    return BCF_ERR_INVALID_PARAM;
  if (!x_replay_level_permitted(target->level, retained_x))
    return BCF_ERR_FULL;
#if defined(__CPROVER__) && defined(BCF_CBMC_MUTATE_X_REPLAY_SHORTEN_TAG)
  /* Expected-failure control for the operation-level replay proof. Exact
   * replay must preserve an already retained tag; a shorter tag broadens the
   * record's represented matching set and is not a valid fallback. */
  if (retained_x != 0u)
    retained_x--;
#endif
  return bcf_x_table_insert(target, canonical, retained_x);
}

bcf_err_t bcf_x_table_insert(bcf_x_table_t *table, uint64_t fingerprint,
                             uint32_t record_length) {
  if (table == NULL)
    return BCF_ERR_INVALID_PARAM;
#if defined(DRAUGR_BCF_TESTING) && \
    defined(BCF_MUTATE_NORMALIZATION_CAPACITY_ADMISSION)
  /* Mutation control: maximum-X slot capacity is an analysis denominator,
   * not an insertion limit. The focused X0 test must reject this shortcut. */
  if (bcf_x_table_count(table) >= bcf_x_table_max_x_slot_capacity(table))
    return BCF_ERR_FULL;
#endif
  bcf_x_decoded_t decoded;
  if (!bcf_x_decode(&table->geometry, table->base_front_count, table->level,
                    record_length, fingerprint, &decoded))
    return BCF_ERR_INVALID_PARAM;
  uint32_t low = 0u, high = 0u;
  x_lock_operation(table, decoded.front_bucket, &low, &high);
  bcf_err_t result = x_table_try_insert_decoded_unlocked(
      table, &decoded, UINT32_MAX, 0u, NULL, NULL);
#if defined(__CPROVER__) && defined(BCF_CBMC_MUTATE_X_REPLAY_LEAK_FAILURE_LOCK)
  /* Expected-failure control: FULL must release the real operation locks.
   * The rollback fixture checks their bits before attempting another call. */
  if (result == BCF_ERR_FULL)
    return result;
#endif
  x_unlock_operation(table, decoded.front_bucket, low, high);
  if (result == BCF_OK)
    x_count_increment(table);
  return result;
}

/* One-off Cortex-A720 qualification compared the former repeated-analysis X
 * insertion controller with this packed front view and a carried direct-
 * overflow plan.  At 8K fronts, level-three raw inserts improved by about
 * 6--8% at high load (BCF53X/36X/52TX); front-only PMU trials showed 4% fewer
 * cycles and 9% fewer instructions for BCF53X.  Four-thread BCF52TX uniform
 * insertion improved from 3.66 to 4.40 Mops/s.  The compact cross-width
 * summary was not retained: fallback scans are uncommon and a prior decoded
 * snapshot experiment lost to its materialization cost.
 *
 * Below the maximum-width guaranteed-fit threshold, the profile-specialized
 * raw paths parse the front once and do not map or lock backyards.  Above it,
 * only the selected first-width overflow decision is carried into commit; an
 * incoming victim changes only its destination backyard.  Width preference
 * remains longest feasible first, every shorter attempt remasks its extension,
 * and count == c_f(L) is not backyard-free.  The checked reference selector
 * remains in use for later widths; malformed packed images fail before commit. */
bcf_err_t bcf_x_table_insert_dynamic_with_info(bcf_x_table_t *table,
                                               uint64_t fingerprint,
                                               uint32_t *selected_length) {
  if (table == NULL)
    return BCF_ERR_INVALID_PARAM;
  bcf_x_decoded_t decoded;
  if (!bcf_x_decode(&table->geometry, table->base_front_count, table->level,
                    table->level, fingerprint, &decoded))
    return BCF_ERR_INVALID_PARAM;
  uint32_t low = 0u, high = 0u;
  x_lock_operation(table, decoded.front_bucket, &low, &high);
  bcf_err_t result = BCF_ERR_FULL;
  vx_front_insert_view_t front_view;
  if (!vx_front_prepare_insert(x_front_const(table, decoded.front_bucket),
                               &table->geometry, table->level,
                               decoded.minibucket, &front_view)) {
    x_unlock_operation(table, decoded.front_bucket, low, high);
    return BCF_ERR_INTEGRITY;
  }
  uint32_t length = decoded.length;
  x_dynamic_insert_plan_t plan;
  result = x_table_dynamic_plan_length(table, &decoded, &length, &front_view,
                                       &plan);
  if (result != BCF_OK) {
    x_unlock_operation(table, decoded.front_bucket, low, high);
    return result;
  }
  for (;;) {
    decoded.length = length;
    decoded.extension &= (uint32_t)low_mask(length);
    BCF_X_TEST_EVENT(length_attempts[length]++);
    const x_direct_overflow_plan_t *overflow_plan =
        plan.has_overflow_plan && plan.length == length ? &plan.overflow : NULL;
    result = x_table_try_insert_decoded_unlocked(table, &decoded, UINT32_MAX,
                                                 0u, &front_view, overflow_plan);
    if (result == BCF_OK) {
      BCF_X_TEST_EVENT(length_selected[length]++);
      BCF_X_TEST_RECORD_INSERT(table, &decoded);
    }
    if (result != BCF_ERR_FULL || length == 0u)
      break;
    length--;
  }
  x_unlock_operation(table, decoded.front_bucket, low, high);
  if (result == BCF_OK) {
    x_count_increment(table);
    if (selected_length != NULL)
      *selected_length = length;
  }
  return result;
}

bcf_err_t bcf_x_table_insert_dynamic(bcf_x_table_t *table,
                                     uint64_t fingerprint) {
  return bcf_x_table_insert_dynamic_with_info(table, fingerprint, NULL);
}

/* Forcing this controller into the profile wrappers removed mini-bucket
 * divisions, but twenty paired AMD 9600X PMU trials found no reliable fill,
 * insertion-window or churn gain at levels 0/3. Keep the shared controller;
 * the larger packed transaction remains separately compiled. */
static bcf_err_t x_table_insert_dynamic_single_threaded_known(
    bcf_x_table_t *table, uint64_t fingerprint, uint32_t minibuckets,
    uint32_t remainder_bits, uint32_t *selected_length) {
  if (table == NULL)
    return BCF_ERR_INVALID_PARAM;
  bcf_x_decoded_t decoded;
  x_point_route(table, fingerprint, minibuckets, remainder_bits, &decoded);
  bcf_err_t result = BCF_ERR_FULL;
  vx_front_insert_view_t front_view;
  if (!vx_front_prepare_insert_impl(
          x_front_const(table, decoded.front_bucket), &table->geometry,
          table->level, decoded.minibucket, table->front_capacity, &front_view))
    return BCF_ERR_INTEGRITY;
  uint32_t start_length = decoded.length;
  x_dynamic_insert_plan_t plan;
  result = x_table_dynamic_plan_length(table, &decoded, &start_length,
                                       &front_view, &plan);
  if (result != BCF_OK)
    return result;
  uint32_t length = start_length;
  for (;;) {
    decoded.length = length;
    decoded.extension &= (uint32_t)low_mask(length);
    BCF_X_TEST_EVENT(length_attempts[length]++);
    const x_direct_overflow_plan_t *overflow_plan =
        plan.has_overflow_plan && plan.length == length ? &plan.overflow : NULL;
    result = x_table_try_insert_decoded_unlocked(table, &decoded, UINT32_MAX,
                                                 0u, &front_view, overflow_plan);
    if (result == BCF_OK) {
      BCF_X_TEST_EVENT(length_selected[length]++);
      BCF_X_TEST_RECORD_INSERT(table, &decoded);
    }
    if (result != BCF_ERR_FULL || length == 0u) {
      if (result == BCF_OK) {
        x_count_increment(table);
        if (selected_length != NULL)
          *selected_length = length;
      }
      return result;
    }
    --length;
  }
}

bcf_err_t bcf_x_table_insert_dynamic_53_with_info(
    bcf_x_table_t *table, uint64_t fingerprint, uint32_t *selected_length) {
  return x_table_insert_dynamic_single_threaded_known(table, fingerprint, 53u,
                                                       8u, selected_length);
}

bcf_err_t bcf_x_table_insert_dynamic_53(bcf_x_table_t *table,
                                        uint64_t fingerprint) {
  return bcf_x_table_insert_dynamic_53_with_info(table, fingerprint, NULL);
}

bcf_err_t bcf_x_table_insert_dynamic_36_with_info(
    bcf_x_table_t *table, uint64_t fingerprint, uint32_t *selected_length) {
  return x_table_insert_dynamic_single_threaded_known(table, fingerprint, 36u,
                                                       16u, selected_length);
}

bcf_err_t bcf_x_table_insert_dynamic_36(bcf_x_table_t *table,
                                        uint64_t fingerprint) {
  return bcf_x_table_insert_dynamic_36_with_info(table, fingerprint, NULL);
}

__attribute__((noinline)) bcf_err_t
bcf_x_table_insert_dynamic_52t_with_info(bcf_x_table_t *table,
                                          uint64_t fingerprint,
                                          uint32_t *selected_length) {
  if (table == NULL || table->profile != BCF_X_PROFILE_52T)
    return BCF_ERR_INVALID_PARAM;
  bcf_x_decoded_t decoded;
  x_point_route(table, fingerprint, 52u, 8u, &decoded);

  uint8_t *front = x_front(table, decoded.front_bucket);
  x_lock_bucket(front);
  BCF_X_SCHEDULE_POINT(BCF_TEST_SCHEDULE_INSERT,
                       BCF_TEST_SCHEDULE_FRONT_LOCKED, decoded.front_bucket,
                       UINT32_MAX, UINT32_MAX);
  vx_front_insert_view_t front_view;
  if (!vx_front_prepare_insert_impl(
          front, &table->geometry, table->level,
          decoded.minibucket, table->front_capacity, &front_view)) {
    BCF_X_SCHEDULE_POINT(BCF_TEST_SCHEDULE_INSERT,
                         BCF_TEST_SCHEDULE_BEFORE_UNLOCK,
                         decoded.front_bucket, UINT32_MAX, UINT32_MAX);
    x_unlock_bucket(front);
    return BCF_ERR_INTEGRITY;
  }
  const uint32_t lengths = front_view.metadata_extent;
  const uint32_t front_count = front_view.count;

  uint32_t buckets[2] = {0u, 0u};
  uint32_t crumbs[2];
  uint32_t low = 0u, high = 0u;
  bool lock_back = front_count >= table->front_capacity &&
      !(BCF_X_FAST_MUTATION_ENABLED() &&
        x_stored_record_bits(table, false, decoded.length) <=
            vx_usable_bits(&table->geometry) - front_view.used_bits &&
        x_insert_below_cutoff(front, &front_view,
                              table->geometry.base_remainder_bits - table->level,
                              decoded.low_remainder));
  if (lock_back) {
    x_map_back(table, decoded.front_bucket, buckets, crumbs);
    (void)crumbs;
    low = buckets[0] < buckets[1] ? buckets[0] : buckets[1];
    high = buckets[0] < buckets[1] ? buckets[1] : buckets[0];
    x_lock_bucket(x_back(table, low));
    if (high != low)
      x_lock_bucket(x_back(table, high));
    BCF_X_SCHEDULE_POINT(BCF_TEST_SCHEDULE_INSERT,
                         BCF_TEST_SCHEDULE_BACKS_LOCKED,
                         decoded.front_bucket, low, high);
  }

  bcf_err_t result = BCF_ERR_FULL;
  uint32_t start_length = decoded.length;
  x_dynamic_insert_plan_t plan;
  result = x_table_dynamic_plan_length(table, &decoded, &start_length,
                                       &front_view, &plan);
  if (result != BCF_OK) {
    BCF_X_SCHEDULE_POINT(BCF_TEST_SCHEDULE_INSERT,
                         BCF_TEST_SCHEDULE_BEFORE_UNLOCK,
                         decoded.front_bucket,
                         lock_back ? low : UINT32_MAX,
                         lock_back ? high : UINT32_MAX);
    if (lock_back) {
      if (high != low)
        x_unlock_bucket(x_back(table, high));
      x_unlock_bucket(x_back(table, low));
    }
    x_unlock_bucket(front);
    return result;
  }
  uint32_t length = start_length;
  for (;;) {
    decoded.length = length;
    decoded.extension &= (uint32_t)low_mask(length);
    BCF_X_TEST_EVENT(length_attempts[length]++);
    const x_direct_overflow_plan_t *overflow_plan =
        plan.has_overflow_plan && plan.length == length ? &plan.overflow : NULL;
    result = x_table_try_insert_decoded_unlocked(
        table, &decoded, lengths, front_count, &front_view, overflow_plan);
    if (result == BCF_OK) {
      BCF_X_TEST_EVENT(length_selected[length]++);
      BCF_X_TEST_RECORD_INSERT(table, &decoded);
    }
    if (result != BCF_ERR_FULL || length == 0u)
      break;
    --length;
  }

  BCF_X_SCHEDULE_POINT(BCF_TEST_SCHEDULE_INSERT,
                       BCF_TEST_SCHEDULE_BEFORE_UNLOCK, decoded.front_bucket,
                       lock_back ? low : UINT32_MAX,
                       lock_back ? high : UINT32_MAX);
  if (lock_back) {
    if (high != low)
      x_unlock_bucket(x_back(table, high));
    x_unlock_bucket(x_back(table, low));
  }
  x_unlock_bucket(front);
  if (result == BCF_OK) {
    x_count_increment(table);
    if (selected_length != NULL)
      *selected_length = length;
  }
  return result;
}

bcf_err_t bcf_x_table_insert_dynamic_52t(bcf_x_table_t *table,
                                         uint64_t fingerprint) {
  return bcf_x_table_insert_dynamic_52t_with_info(table, fingerprint, NULL);
}

static bool x_table_lookup_mapped_unlocked(const bcf_x_table_t *table,
                                           const bcf_x_decoded_t *decoded,
                                           const uint32_t buckets[2],
                                           const uint32_t crumbs[2]) {
  bcf_x_record_t query = {.minibucket = decoded->minibucket,
                          .low_remainder = decoded->low_remainder,
                          .extension = decoded->extension,
                          .length = decoded->length};
  uint32_t front_count = 0u;
  _Alignas(64) uint8_t front_copy[64];
  const uint8_t *front = x_front_const(table, decoded->front_bucket);
  if (table->profile == BCF_X_PROFILE_52T) {
    x_copy_bucket(table, front_copy, front);
    front = front_copy;
  }
  const vx_front_verdict_t front_verdict = vx_table_front_verdict(
      front, &table->geometry, table->level, table->front_capacity, &query,
      &front_count, false);
  if (front_verdict == VX_FRONT_HIT) {
    BCF_X_TEST_EVENT(query_front_hit++);
    return true;
  }
  if (front_verdict == VX_FRONT_DEFINITIVE_MISS) {
    BCF_X_TEST_EVENT(query_pruned_absent++);
    if (front_count >= table->front_capacity)
      BCF_X_TEST_EVENT(query_pruned_frontier++);
    return false;
  }
  for (uint32_t i = 0u; i < 2u; i++) {
    query.crumb = crumbs[i];
    BCF_X_TEST_EVENT(query_back_probe[i]++);
    _Alignas(64) uint8_t back_copy[64];
    const uint8_t *back = x_back_const(table, buckets[i]);
    if (table->profile == BCF_X_PROFILE_52T) {
      x_copy_bucket(table, back_copy, back);
      back = back_copy;
    }
    if (vx_table_bucket_lookup(back, &table->geometry,
                               true, false, table->level, &query, NULL)) {
      BCF_X_TEST_EVENT(query_back_hit[i]++);
      return true;
    }
  }
  return false;
}

static bool x_table_lookup_decoded_unlocked(const bcf_x_table_t *table,
                                            const bcf_x_decoded_t *decoded) {
  uint32_t buckets[2], crumbs[2];
  x_map_back(table, decoded->front_bucket, buckets, crumbs);
  return x_table_lookup_mapped_unlocked(table, decoded, buckets, crumbs);
}

/* Point and batch lookup share this decoded path. Batch lookup decodes each
 * key once while issuing front-bucket prefetches, then carries that canonical
 * decomposition into the profile-specific query path. */
static inline bool x_table_lookup_single_threaded_decoded(
    const bcf_x_table_t *table, const bcf_x_decoded_t *decoded,
    bool prepare_first_tag) {
  bcf_x_record_t query = {.minibucket = decoded->minibucket,
                          .low_remainder = decoded->low_remainder,
                          .extension = decoded->extension,
                          .length = decoded->length};
  const uint8_t *front = x_front_const(table, decoded->front_bucket);
  uint32_t front_count = 0u;
  const vx_front_verdict_t front_verdict = vx_table_front_verdict(
      front, &table->geometry, table->level, table->front_capacity, &query,
      &front_count, prepare_first_tag);
  if (front_verdict == VX_FRONT_HIT) {
    BCF_X_TEST_EVENT(query_front_hit++);
    return true;
  }
  if (front_verdict == VX_FRONT_DEFINITIVE_MISS) {
    BCF_X_TEST_EVENT(query_pruned_absent++);
    if (front_count >= table->front_capacity)
      BCF_X_TEST_EVENT(query_pruned_frontier++);
    return false;
  }

  /* Single-threaded profiles need neither backyard mapping nor backyard
   * addresses until the front probe proves they can matter. */
  uint32_t buckets[2], crumbs[2];
  x_map_back(table, decoded->front_bucket, buckets, crumbs);
  if (__builtin_expect(buckets[0] == buckets[1] && crumbs[0] != crumbs[1],
                       0)) {
    BCF_X_TEST_EVENT(query_back_probe[0]++);
    uint32_t matched_choice = UINT32_MAX;
    const bool result = vx_table_bucket_lookup_aliased(
        x_back_const(table, buckets[0]), &table->geometry, table->level,
        &query, crumbs[0], crumbs[1], &matched_choice);
    if (matched_choice != 0u)
      BCF_X_TEST_EVENT(query_back_probe[1]++);
    if (result)
      BCF_X_TEST_EVENT(query_back_hit[matched_choice]++);
    return result;
  }
  for (uint32_t i = 0u; i < 2u; ++i) {
    query.crumb = crumbs[i];
    BCF_X_TEST_EVENT(query_back_probe[i]++);
    if (vx_table_bucket_lookup(x_back_const(table, buckets[i]), &table->geometry,
                               true, true, table->level, &query, NULL)) {
      BCF_X_TEST_EVENT(query_back_hit[i]++);
      return true;
    }
  }
  return false;
}

static inline bool x_table_lookup_single_threaded_known(
    const bcf_x_table_t *table, uint64_t fingerprint, uint32_t minibuckets,
    uint32_t remainder_bits) {
  if (table == NULL)
    return false;
  bcf_x_decoded_t decoded;
  /* One-time paired PMU qualification on AMD 9600X retained direct
   * current-level decomposition only for expanded point queries. Across X/TX
   * levels 1--3 it reduced cycles about 4--8%; level zero was neutral, and
   * the direct decoder's record identities were differentially tested. */
  /* A previous L0 bounded /36 trial removed about 1% of query instructions,
   * but paired AMD 9600X trials showed no consistent cycle gain. Keep that
   * path; expanded queries use the separately qualified arithmetic above. */
  if (table->level == 0u)
    x_table_decode_full_known(table, fingerprint, minibuckets, remainder_bits,
                              &decoded);
  else
    x_table_decode_known_direct_expanded(
        table, fingerprint, table->level, minibuckets, remainder_bits,
        &decoded);
  return x_table_lookup_single_threaded_decoded(
      table, &decoded, minibuckets == 36u);
}

bool bcf_x_table_lookup_53(const bcf_x_table_t *table, uint64_t fingerprint) {
  return x_table_lookup_single_threaded_known(table, fingerprint, 53u, 8u);
}

bool bcf_x_table_lookup_36(const bcf_x_table_t *table, uint64_t fingerprint) {
  return x_table_lookup_single_threaded_known(table, fingerprint, 36u, 16u);
}

/* BCF52TX keeps point-operation synchronization per decoded key. In
 * particular, batch lookup intentionally does not retain a lock across keys:
 * each result has the same per-key linearization point as point lookup. */
static bool x_table_lookup_52t_decoded(bcf_x_table_t *table,
                                       const bcf_x_decoded_t *decoded) {
  /* Interpret the front in place under its lock. Three paired AArch64 trials
   * at 8K fronts, level zero and mixed X widths improved absent-query
   * throughput from 10.02 to 12.29 Mops/s versus a locked 64-byte front copy.
   * Backyards still use private snapshots: copy bytes 0..62 and atomically
   * load and mask byte 63 under the backyard lock, then unlock and search.
   *
   * The front lock remains held across every owner-relative backyard decision.
   * Valid fields end before bit 511, and x_bits_get[_record]() performs an
   * atomic terminal-byte read for live buckets. The existing fused/reference
   * verdict fallback remains responsible for unexpected internal images. */
  uint8_t *front = x_front(table, decoded->front_bucket);
  x_lock_bucket(front);
  BCF_X_SCHEDULE_POINT(BCF_TEST_SCHEDULE_LOOKUP,
                       BCF_TEST_SCHEDULE_FRONT_LOCKED, decoded->front_bucket,
                       UINT32_MAX, UINT32_MAX);
  bcf_x_record_t query = {.minibucket = decoded->minibucket,
                          .low_remainder = decoded->low_remainder,
                          .extension = decoded->extension,
                          .length = decoded->length};
  uint32_t front_count = 0u;
  const vx_front_verdict_t front_verdict = vx_table_front_verdict_locked_52tx(
      front, &table->geometry, table->level, table->front_capacity, &query,
      &front_count);
  if (front_verdict == VX_FRONT_HIT) {
    BCF_X_TEST_EVENT(query_front_hit++);
    BCF_X_SCHEDULE_POINT(BCF_TEST_SCHEDULE_LOOKUP,
                         BCF_TEST_SCHEDULE_BEFORE_UNLOCK,
                         decoded->front_bucket, UINT32_MAX, UINT32_MAX);
    x_unlock_bucket(front);
    return true;
  }
  if (front_verdict == VX_FRONT_DEFINITIVE_MISS) {
    BCF_X_TEST_EVENT(query_pruned_absent++);
    if (front_count >= table->front_capacity)
      BCF_X_TEST_EVENT(query_pruned_frontier++);
    BCF_X_SCHEDULE_POINT(BCF_TEST_SCHEDULE_LOOKUP,
                         BCF_TEST_SCHEDULE_BEFORE_UNLOCK,
                         decoded->front_bucket, UINT32_MAX, UINT32_MAX);
    x_unlock_bucket(front);
    return false;
  }
  /* The fused verdict finishes under the front lock, before mapping or
   * locking shared backyards. Its invalid-image route is
   * conservative, so this cannot turn a malformed image into a false miss. */
  uint32_t buckets[2], crumbs[2];
  x_map_back(table, decoded->front_bucket, buckets, crumbs);
  /* Holding the front lock pins records owned by this front.  A backyard
   * snapshot is complete under its own lock, then searched privately after
   * release. Another owner may subsequently rearrange the shared bucket, but
   * cannot change this owner's CRUMB records before the retained front lock
   * is released. The lookup linearizes at snapshot completion.
   * A one-time AMD 9600X PMU experiment searched live backyards under their
   * locks: dense negative queries saved about 4% cycles, but four distinct
   * owners sharing one backyard used 2.9x the aggregate cycles. Keep the short
   * snapshot critical section; same-front traffic hides this contention cost. */
  bool result = false;
  if (buckets[0] == buckets[1] && crumbs[0] != crumbs[1]) {
    uint8_t *back = x_back(table, buckets[0]);
    x_lock_bucket(back);
    BCF_X_SCHEDULE_POINT(BCF_TEST_SCHEDULE_LOOKUP,
                         BCF_TEST_SCHEDULE_BACKS_LOCKED,
                         decoded->front_bucket, buckets[0], buckets[0]);
    _Alignas(64) uint8_t back_copy[64];
    x_snapshot_locked_bucket_52tx(back_copy, back);
    x_unlock_bucket(back);
    BCF_X_TEST_EVENT(query_back_probe[0]++);
    uint32_t matched_choice = UINT32_MAX;
    result = vx_table_bucket_lookup_aliased(
        back_copy, &table->geometry, table->level, &query, crumbs[0],
        crumbs[1], &matched_choice);
    if (matched_choice != 0u)
      BCF_X_TEST_EVENT(query_back_probe[1]++);
    if (result)
      BCF_X_TEST_EVENT(query_back_hit[matched_choice]++);
  } else {
    for (uint32_t i = 0u; i < 2u; ++i) {
      uint8_t *back = x_back(table, buckets[i]);
      x_lock_bucket(back);
      BCF_X_SCHEDULE_POINT(BCF_TEST_SCHEDULE_LOOKUP,
                           BCF_TEST_SCHEDULE_BACKS_LOCKED,
                           decoded->front_bucket, buckets[i], buckets[i]);
      query.crumb = crumbs[i];
      BCF_X_TEST_EVENT(query_back_probe[i]++);
      _Alignas(64) uint8_t back_copy[64];
      x_snapshot_locked_bucket_52tx(back_copy, back);
      x_unlock_bucket(back);
      if (vx_table_bucket_lookup(back_copy, &table->geometry,
                                 true, true, table->level, &query, NULL)) {
        BCF_X_TEST_EVENT(query_back_hit[i]++);
        result = true;
      }
      if (result)
        break;
    }
  }
  BCF_X_SCHEDULE_POINT(BCF_TEST_SCHEDULE_LOOKUP,
                       BCF_TEST_SCHEDULE_BEFORE_UNLOCK, decoded->front_bucket,
                       UINT32_MAX, UINT32_MAX);
  x_unlock_bucket(front);
  return result;
}

bool bcf_x_table_lookup_52t(bcf_x_table_t *table, uint64_t fingerprint) {
  if (table == NULL)
    return false;
  bcf_x_decoded_t decoded;
  if (table->level == 0u)
    x_table_decode_full_known(table, fingerprint, 52u, 8u, &decoded);
  else
    x_table_decode_known_direct_expanded(table, fingerprint, table->level,
                                         52u, 8u, &decoded);
  return x_table_lookup_52t_decoded(table, &decoded);
}

bcf_lookup_trace_t bcf_x_table_trace_lookup(const bcf_x_table_t *table,
                                            uint64_t fingerprint) {
  bcf_lookup_trace_t trace = {0};
  if (table == NULL)
    return trace;
  bcf_x_decoded_t decoded;
  if (!x_table_decode_full(table, fingerprint, &decoded))
    return trace;
  bcf_x_record_t query = {.minibucket = decoded.minibucket,
                          .low_remainder = decoded.low_remainder,
                          .extension = decoded.extension,
                          .length = decoded.length};
  uint32_t front_count = 0u;
  trace.front_bucket_probes = 1u;
  if (vx_table_bucket_lookup(x_front_const(table, decoded.front_bucket),
                             &table->geometry, false, true, table->level,
                             &query, &front_count)) {
    trace.found = true;
    return trace;
  }
  if (front_count < table->front_capacity)
    return trace;
  if (!vx_table_front_may_reach_backyard(
          x_front_const(table, decoded.front_bucket), &table->geometry,
          table->level,
          front_count, &query))
    return trace;

  uint32_t buckets[2], crumbs[2];
  x_map_back(table, decoded.front_bucket, buckets, crumbs);
  /* Trace counts logical CRUMB probes as well as physical backyards. An
   * alias therefore still records a second probe after a first-CRUMB miss,
   * while decoding the shared image only once. */
  if (buckets[0] == buckets[1] && crumbs[0] != crumbs[1]) {
    trace.backyard_queries = 1u;
    trace.distinct_backyard_buckets = 1u;
    uint32_t matched_choice = UINT32_MAX;
    trace.found = vx_table_bucket_lookup_aliased(
        x_back_const(table, buckets[0]), &table->geometry, table->level,
        &query, crumbs[0], crumbs[1], &matched_choice);
    if (matched_choice != 0u)
      trace.backyard_queries++;
    return trace;
  }
  for (uint32_t choice = 0u; choice < 2u; ++choice) {
    query.crumb = crumbs[choice];
    trace.backyard_queries++;
    if (choice == 0u || buckets[choice] != buckets[0])
      trace.distinct_backyard_buckets++;
    if (vx_table_bucket_lookup(x_back_const(table, buckets[choice]),
                               &table->geometry, true, true, table->level,
                               &query, NULL)) {
      trace.found = true;
      return trace;
    }
  }
  return trace;
}

bool bcf_x_table_lookup(bcf_x_table_t *table, uint64_t fingerprint) {
  if (table == NULL)
    return false;
  bcf_x_decoded_t decoded;
  if (!x_table_decode_full(table, fingerprint, &decoded))
    return false;
  uint32_t low = 0u, high = 0u;
  x_lock_operation(table, decoded.front_bucket, &low, &high);
  bool result = x_table_lookup_decoded_unlocked(table, &decoded);
  x_unlock_operation(table, decoded.front_bucket, low, high);
  return result;
}

typedef enum {
  X_PROMOTION_NONE,
  X_PROMOTION_APPLIED,
  X_PROMOTION_DEFERRED,
  X_PROMOTION_INTEGRITY,
} x_promotion_result_t;

/* Prepare, but do not commit, the smallest eligible backyard promotion after
 * a front deletion.  `front_after_delete` is the staged front image and
 * `front_count` is its validated record count.
 *
 * `front_capacity` guarantees that one maximum-width record fits below that
 * count; it is not a hard count limit for a mixed-width front.  Above the
 * threshold, a selected record can legitimately require more bits than the
 * staged front has available.  Leaving that record in the backyard is safe:
 * lookup still probes the backyard for a front at or above the threshold.
 * Below it, the same failure violates the representation invariant and must
 * leave the deletion uncommitted. */
static x_promotion_result_t
x_promote(bcf_x_table_t *table, uint32_t front_index,
          const uint8_t front_after_delete[64], uint32_t front_count,
          uint8_t promoted_front[64], uint32_t *back_index,
          uint32_t *back_choice, uint8_t promoted_back[64]) {
  if (table == NULL || front_after_delete == NULL || promoted_front == NULL ||
      back_index == NULL || back_choice == NULL || promoted_back == NULL)
    return X_PROMOTION_INTEGRITY;
#if defined(__CPROVER__) && defined(BCF_CBMC_MUTATE_X_SKIP_NORMALIZATION)
  /* Expected-failure control: after a front deletion, omitting the
   * promotion/normalization step leaves a reachable backyard record owned by
   * a front below the guaranteed-fit threshold and must violate the compact
   * operation invariant. */
  return X_PROMOTION_NONE;
#endif
  uint32_t buckets[2], crumbs[2];
  x_map_back(table, front_index, buckets, crumbs);
  bcf_x_record_t promoted = {0};
  uint32_t selected_choice = 0u;
  bool found = false;
  if (buckets[0] == buckets[1] && crumbs[0] != crumbs[1]) {
    _Alignas(64) uint8_t candidate_copy[64];
    bcf_x_record_t first = {0}, second = {0};
    bool first_found = false, second_found = false;
    x_copy_bucket(table, candidate_copy, x_back(table, buckets[0]));
    if (!vx_bucket_find_aliased_minima(
            candidate_copy, &table->geometry, table->level, crumbs[0],
            crumbs[1], &first, &first_found, &second, &second_found))
      return X_PROMOTION_INTEGRITY;
    if (first_found) {
      promoted = first;
      selected_choice = 0u;
      found = true;
    }
    if (second_found && (!found || x_pair_less(&second, &promoted))) {
      promoted = second;
      selected_choice = 1u;
      found = true;
    }
  } else {
    for (uint32_t choice = 0u; choice < 2u; choice++) {
      _Alignas(64) uint8_t candidate_copy[64];
      x_copy_bucket(table, candidate_copy, x_back(table, buckets[choice]));
      uint32_t lengths = 0u, count = 0u;
      if (!vx_table_metadata_extent(candidate_copy,
                                    table->geometry.minibuckets, &lengths,
                                    &count))
        return X_PROMOTION_INTEGRITY;
      bcf_x_record_t candidate = {0};
      const uint32_t upper_m =
          found ? promoted.minibucket : table->geometry.minibuckets - 1u;
      /* Reuse the validated extent of this unchanged private copy on ARM
       * nonthreaded profiles. Forty fresh paired scalar/NEON L3 trials after
       * word movement saved another 0.3--0.6% median churn cycles. Broad reuse
       * had a small TX deletion regression, so TX retains its reference parse.
       * The extent must not outlive this copy or survive a packed edit. */
      const bool candidate_found =
#if defined(__aarch64__)
          !table->geometry.concurrent
              ? vx_bucket_find_extreme_known_extent(candidate_copy,
                    &table->geometry, true, table->level, crumbs[choice],
                    false, &candidate, upper_m, lengths, count)
              :
#endif
                vx_bucket_find_extreme(candidate_copy, &table->geometry, true,
                    table->level, crumbs[choice], false, &candidate, upper_m);
      if (candidate_found &&
          (!found || x_pair_less(&candidate, &promoted))) {
        promoted = candidate;
        selected_choice = choice;
        found = true;
      }
    }
  }
  if (!found)
    return X_PROMOTION_NONE;
  memcpy(promoted_front, front_after_delete, 64u);
  x_copy_bucket(table, promoted_back,
                x_back(table, buckets[selected_choice]));
  bcf_x_record_t query = promoted;
  promoted.crumb = 0u;
  /* A fitting-only promotion call is sound, but outlined the shared writer
   * under LTO; a front-view rescue recovered neutrality, not a repeatable
   * whole-delete gain, in paired AMD 9600X screens. Keep the shared fast-fit
   * insertion path rather than another promotion-specific writer. */
  bcf_x_insert_result_t inserted = vx_bucket_insert_impl(
      promoted_front, &table->geometry, false, table->level, true,
      UINT32_MAX, 0u, &promoted);
  if (!inserted.inserted || inserted.evicted)
    return front_count < table->front_capacity ? X_PROMOTION_INTEGRITY
                                               : X_PROMOTION_DEFERRED;
  if (!vx_bucket_delete_exact(promoted_back, &table->geometry, true,
                              table->level,
                              &query))
    return X_PROMOTION_INTEGRITY;
  *back_index = buckets[selected_choice];
  *back_choice = selected_choice;
  return X_PROMOTION_APPLIED;
}

/* One-off Cortex-A720 point-delete screening compared this staged fast path
 * with a plan-first descriptor probe that deferred every packed edit until a
 * front/back global winner was known.  On mixed-width level-three successful
 * deletes at 8K fronts, the planner was 3--6% slower for BCF53X and BCF52TX;
 * its descriptor bookkeeping outweighed avoided unselected copies.  It did
 * not meet the retention bar, so fixed planning and composite front edits
 * were not pursued.  Keep this controller and x_promote as the reference
 * selection/commit path; raw one-off evidence is ignored under
 * build-perf/experiments/raw/point-delete/. */
/* A later AMD 9600X trial deferred only losing backyard edits. Descriptor
 * calls cost about 3--4% complete36X deletion cycles; forcing them inline
 * recovered neutrality but added 3.5KiB of text. Keep staged selection rather
 * than paying that bookkeeping cost merely to avoid an unselected copy. */
#if defined(__CPROVER__) && defined(BCF_CBMC_X_OWNER_SELECTION)
/* These are selection-contract imports, deliberately scoped to this caller.
 * They do not stand in for repair, encoding, commit or lifetime. The cutpoint
 * below checks the actual global comparison and early-stop policy before any
 * publication. See the strictly earlier producer dependencies in CMake. */
extern bool bcf_cbmc_owner_local(uint8_t *, const bcf_x_geometry_t *, bool,
    uint32_t, const bcf_x_record_t *, uint32_t, uint32_t, bcf_x_record_t *);
extern bool bcf_cbmc_owner_alias(uint8_t *, const bcf_x_geometry_t *, uint32_t,
    const bcf_x_record_t *, uint32_t, uint32_t, bcf_x_record_t *, uint32_t *);
extern void bcf_cbmc_owner_map(const bcf_x_table_t *, uint32_t, uint32_t *, uint32_t *);
extern void bcf_cbmc_owner_selected(bool, const bcf_x_record_t *, uint32_t,
    const uint8_t *, const uint8_t *);
#define vx_bucket_delete_private_image bcf_cbmc_owner_local
#define vx_bucket_delete_aliased bcf_cbmc_owner_alias
#define x_map_back bcf_cbmc_owner_map
#endif
static bcf_err_t
x_table_delete_decoded_unlocked(bcf_x_table_t *table,
                                const bcf_x_decoded_t *decoded,
                                uint32_t known_lengths,
                                uint32_t known_front_count) {
  if (table == NULL || decoded == NULL)
    return BCF_ERR_INVALID_PARAM;
  bcf_x_record_t query = {.minibucket = decoded->minibucket,
                          .low_remainder = decoded->low_remainder,
                          .extension = decoded->extension,
                          .length = decoded->length};
  bcf_x_record_t removed = {0};
  uint8_t *front = x_front(table, decoded->front_bucket);
  _Alignas(64) uint8_t front_copy[64];
  x_copy_bucket(table, front_copy, front);
  bool found = vx_bucket_delete_private_image(
      front_copy, &table->geometry, false, table->level, &query,
      known_lengths, known_front_count, &removed);
  /* Prefix matches of different widths can straddle the front/back frontier.
   * Choose globally before committing: removing a broader record while a
   * narrower match survives can lose membership for an undeleted key.
   * Equal widths retain front, then choice-0, then choice-1 precedence.
   * A full-width match cannot be improved, so it needs no further probes. */
  const bool may_have_back = known_lengths == UINT32_MAX ||
                            known_front_count >= table->front_capacity;
  uint32_t buckets[2] = {0u, 0u}, crumbs[2] = {0u, 0u};
  uint32_t selected = UINT32_MAX;
  _Alignas(64) uint8_t selected_back[64];
#if defined(__CPROVER__) && defined(BCF_CBMC_MUTATE_X_DELETE_SKIP_LONGEST_BACK)
  /* Expected-failure control: stopping after a front prefix match can delete
   * a shorter record while a longer compatible backyard record survives. */
  if (may_have_back && !found) {
#else
  if (may_have_back && (!found || removed.length < decoded->length)) {
#endif
    x_map_back(table, decoded->front_bucket, buckets, crumbs);
    if (buckets[0] == buckets[1] && crumbs[0] != crumbs[1]) {
      _Alignas(64) uint8_t candidate_copy[64];
      bcf_x_record_t candidate;
      uint32_t choice = 0u;
      x_copy_bucket(table, candidate_copy, x_back(table, buckets[0]));
      if (vx_bucket_delete_aliased(candidate_copy, &table->geometry,
                                   table->level, &query, crumbs[0], crumbs[1],
                                   &candidate, &choice) &&
          (!found || candidate.length > removed.length)) {
        found = true;
        removed = candidate;
        selected = choice;
        memcpy(selected_back, candidate_copy, sizeof(selected_back));
      }
    } else {
      for (uint32_t choice = 0u; choice < 2u; ++choice) {
        _Alignas(64) uint8_t candidate_copy[64];
        bcf_x_record_t candidate;
        query.crumb = crumbs[choice];
        x_copy_bucket(table, candidate_copy, x_back(table, buckets[choice]));
        if (vx_bucket_delete_private_image(
                candidate_copy, &table->geometry, true, table->level, &query,
                UINT32_MAX, 0u, &candidate) &&
            (!found || candidate.length > removed.length)) {
          found = true;
          removed = candidate;
          selected = choice;
          memcpy(selected_back, candidate_copy, sizeof(selected_back));
        }
        if (found && removed.length == decoded->length)
          break;
      }
    }
  }
#if defined(__CPROVER__) && defined(BCF_CBMC_X_OWNER_SELECTION)
  bcf_cbmc_owner_selected(found, &removed, selected, front_copy, selected_back);
  return found ? BCF_OK : BCF_ERR_NOT_FOUND; /* No commit is modeled here. */
#endif
  if (!found)
    return BCF_ERR_NOT_FOUND;
  if (selected == UINT32_MAX) {
    /* A front known to be below the guaranteed-fit threshold cannot own
     * backyard records. Besides avoiding useless work, keeping this case
     * front-only is required when the caller deliberately holds no backyard
     * locks. */
    if (may_have_back) {
      /* Reusing a validated old count minus one is valid here, but paired
       * AMD 9600X PMU trials saved less than 1% of instructions without a
       * repeatable cycle gain; BCF53X complete deletion was about 1% slower.
       * Keep the common checked scan rather than a known/unknown-count split. */
      uint32_t post_lengths = 0u, post_count = 0u;
      if (!vx_table_metadata_extent(front_copy, table->geometry.minibuckets,
                                    &post_lengths, &post_count))
        return BCF_ERR_INTEGRITY;
      (void)post_lengths;
      _Alignas(64) uint8_t promoted_front[64], promoted_back[64];
      uint32_t promoted_back_index = 0u, promoted_choice = 0u;
      x_promotion_result_t promotion =
          x_promote(table, decoded->front_bucket, front_copy, post_count,
                    promoted_front, &promoted_back_index, &promoted_choice,
                    promoted_back);
      if (promotion == X_PROMOTION_INTEGRITY)
        return BCF_ERR_INTEGRITY;
      if (promotion == X_PROMOTION_APPLIED) {
        x_commit_bucket(table, front, promoted_front);
        x_commit_bucket(table, x_back(table, promoted_back_index),
                        promoted_back);
        BCF_X_TEST_EVENT(promotion[promoted_choice]++);
      } else {
        x_commit_bucket(table, front, front_copy);
      }
    } else {
      x_commit_bucket(table, front, front_copy);
    }
#ifdef DRAUGR_BCF_TESTING
    bcf_x_decoded_t emitted = {.front_bucket = decoded->front_bucket,
                               .minibucket = removed.minibucket,
                               .low_remainder = removed.low_remainder,
                               .extension = removed.extension,
                               .length = removed.length};
    assert(bcf_x_encode(&table->geometry, table->base_front_count, table->level,
                        &emitted, &g_bcf_x_test_events.deleted_fingerprint));
    g_bcf_x_test_events.deleted_length = removed.length;
    g_bcf_x_test_events.delete_events++;
    BCF_X_TEST_RECORD_DELETE(g_bcf_x_test_events.deleted_fingerprint,
                             removed.length);
#endif
    return BCF_OK;
  }
  x_commit_bucket(table, x_back(table, buckets[selected]), selected_back);
  BCF_X_TEST_EVENT(backyard_delete[selected]++);
#ifdef DRAUGR_BCF_TESTING
  bcf_x_decoded_t emitted = {.front_bucket = decoded->front_bucket,
                             .minibucket = removed.minibucket,
                             .low_remainder = removed.low_remainder,
                             .extension = removed.extension,
                             .length = removed.length};
  assert(bcf_x_encode(&table->geometry, table->base_front_count, table->level,
                      &emitted, &g_bcf_x_test_events.deleted_fingerprint));
  g_bcf_x_test_events.deleted_length = removed.length;
  g_bcf_x_test_events.delete_events++;
  BCF_X_TEST_RECORD_DELETE(g_bcf_x_test_events.deleted_fingerprint,
                           removed.length);
#endif
  return BCF_OK;
}

#if defined(__CPROVER__) && defined(BCF_CBMC_X_OWNER_SELECTION)
#undef vx_bucket_delete_private_image
#undef vx_bucket_delete_aliased
#undef x_map_back
#endif
#undef BCF_X_TEST_EVENT
#undef BCF_X_TEST_RECORD_INSERT
#undef BCF_X_TEST_RECORD_DELETE

bcf_err_t bcf_x_table_delete(bcf_x_table_t *table, uint64_t fingerprint) {
  if (table == NULL)
    return BCF_ERR_INVALID_PARAM;
  bcf_x_decoded_t decoded;
  if (!x_table_decode_full(table, fingerprint, &decoded))
    return BCF_ERR_INVALID_PARAM;
  uint32_t low = 0u, high = 0u;
  x_lock_operation(table, decoded.front_bucket, &low, &high);
  bcf_err_t result = x_table_delete_decoded_unlocked(
      table, &decoded, UINT32_MAX, 0u);
  x_unlock_operation(table, decoded.front_bucket, low, high);
  if (result == BCF_OK)
    x_count_decrement(table);
  return result;
}

bcf_err_t bcf_x_table_delete_52t(bcf_x_table_t *table,
                                 uint64_t fingerprint) {
  if (table == NULL || table->profile != BCF_X_PROFILE_52T)
    return BCF_ERR_INVALID_PARAM;
  bcf_x_decoded_t decoded;
  x_table_decode_full_known(table, fingerprint, 52u, 8u, &decoded);

  uint8_t *front = x_front(table, decoded.front_bucket);
  x_lock_bucket(front);
  BCF_X_SCHEDULE_POINT(BCF_TEST_SCHEDULE_DELETE,
                       BCF_TEST_SCHEDULE_FRONT_LOCKED, decoded.front_bucket,
                       UINT32_MAX, UINT32_MAX);
  uint32_t lengths = 0u, front_count = 0u;
  if (!vx_table_metadata_extent(front, table->geometry.minibuckets, &lengths,
                                &front_count)) {
    BCF_X_SCHEDULE_POINT(BCF_TEST_SCHEDULE_DELETE,
                         BCF_TEST_SCHEDULE_BEFORE_UNLOCK,
                         decoded.front_bucket, UINT32_MAX, UINT32_MAX);
    x_unlock_bucket(front);
    return BCF_ERR_INTEGRITY;
  }

  uint32_t buckets[2] = {0u, 0u};
  uint32_t crumbs[2];
  uint32_t low = 0u, high = 0u;
  bool lock_back = front_count >= table->front_capacity;
  if (lock_back) {
    x_map_back(table, decoded.front_bucket, buckets, crumbs);
    (void)crumbs;
    low = buckets[0] < buckets[1] ? buckets[0] : buckets[1];
    high = buckets[0] < buckets[1] ? buckets[1] : buckets[0];
    x_lock_bucket(x_back(table, low));
    if (high != low)
      x_lock_bucket(x_back(table, high));
    BCF_X_SCHEDULE_POINT(BCF_TEST_SCHEDULE_DELETE,
                         BCF_TEST_SCHEDULE_BACKS_LOCKED,
                         decoded.front_bucket, low, high);
  }

  bcf_err_t result =
      x_table_delete_decoded_unlocked(table, &decoded, lengths, front_count);
  BCF_X_SCHEDULE_POINT(BCF_TEST_SCHEDULE_DELETE,
                       BCF_TEST_SCHEDULE_BEFORE_UNLOCK, decoded.front_bucket,
                       lock_back ? low : UINT32_MAX,
                       lock_back ? high : UINT32_MAX);
  if (lock_back) {
    if (high != low)
      x_unlock_bucket(x_back(table, high));
    x_unlock_bucket(x_back(table, low));
  }
  x_unlock_bucket(front);
  if (result == BCF_OK)
    x_count_decrement(table);
  return result;
}

static bcf_err_t x_table_delete_single_threaded_known(
    bcf_x_table_t *table, uint64_t fingerprint, uint32_t minibuckets,
    uint32_t remainder_bits) {
  if (table == NULL)
    return BCF_ERR_INVALID_PARAM;
  bcf_x_decoded_t decoded;
  x_table_decode_full_known(table, fingerprint, minibuckets, remainder_bits,
                            &decoded);
  uint32_t front_lengths = 0u, front_count = 0u;
  if (!vx_table_metadata_extent(x_front(table, decoded.front_bucket),
                                minibuckets, &front_lengths, &front_count))
    return BCF_ERR_INTEGRITY;
  bcf_err_t result = x_table_delete_decoded_unlocked(
      table, &decoded, front_lengths, front_count);
  if (result == BCF_OK)
    x_count_decrement(table);
  return result;
}

bcf_err_t bcf_x_table_delete_53(bcf_x_table_t *table, uint64_t fingerprint) {
  return x_table_delete_single_threaded_known(table, fingerprint, 53u, 8u);
}

bcf_err_t bcf_x_table_delete_36(bcf_x_table_t *table, uint64_t fingerprint) {
  return x_table_delete_single_threaded_known(table, fingerprint, 36u, 16u);
}

#ifdef DRAUGR_BCF_TESTING
#if defined(__aarch64__)
void bcf_x_test_arm_delete_splice_bits(
    uint8_t image[64], uint32_t one, uint32_t tag, uint32_t tag_width,
    uint32_t payload, uint32_t width, uint32_t used) {
  x_private_delete_splice(image, one, tag, tag_width, payload, width, used);
}
#endif

bool bcf_x_test_front_record_window(
    const uint8_t image[64], uint32_t bit, uint32_t width, uint32_t usable,
    uint32_t *window) {
  if (image == NULL || window == NULL ||
      (usable != 511u && usable != 512u) || width > 20u || bit > usable ||
      width > usable - bit)
    return false;
  *window = x_front_record_window(image, bit, width);
  return true;
}

bool bcf_x_test_delete_splice_private(
    uint8_t bucket[64], uint32_t one, uint32_t tag, uint32_t tag_width,
    uint32_t payload, uint32_t payload_width, uint32_t used,
    uint32_t usable) {
  if (bucket == NULL || (usable != 511u && usable != 512u) ||
      used > usable || one >= tag || tag_width > 2u || tag > payload ||
      tag_width > payload - tag || payload_width == 0u ||
      payload_width > 20u || payload > used || payload_width > used - payload)
    return false;
#if defined(__aarch64__)
  x_private_delete_splice(bucket, one, tag, tag_width, payload, payload_width,
                          used);
#else
  x_bits_shift_left_small(bucket, payload + payload_width, used, payload_width);
  if (tag_width != 0u)
    x_bits_shift_left_small(bucket, tag + tag_width, used - payload_width,
                            tag_width);
  x_bits_shift_left_small(bucket, one + 1u, used - payload_width - tag_width,
                          1u);
#endif
  x_bits_zero_private(bucket, used - 1u - tag_width - payload_width, usable);
  return true;
}

void bcf_x_test_shift_private_bits(uint8_t bucket[64], uint32_t first,
                                  uint32_t end, uint32_t distance,
                                  bool right) {
  if (right)
    x_bits_shift_right_small(bucket, first, end, distance);
  else
    x_bits_shift_left_small(bucket, first, end, distance);
}

/* A testing-only checked adapter: callers own the complete private image and
 * record array. No numeric fit certificate or live bucket is accepted. */
bool bcf_x_test_encode_fitted_private(
    uint8_t image[64], bcf_x_profile_t profile, bool backyard,
    uint32_t level, const bcf_x_record_t *records, uint32_t count,
    bool direct_output) {
  bcf_x_geometry_t geometry;
  if (image == NULL || (count != 0u && records == NULL) || count > 64u ||
      !bcf_x_geometry(profile, &geometry) || level > geometry.maximum_x ||
      level >= geometry.base_remainder_bits)
    return false;
  uint32_t used = geometry.minibuckets;
  const uint32_t base_width = 1u + vx_length_bits(level) +
      geometry.base_remainder_bits - level + (backyard ? 4u : 0u);
  vx_compact_record_t packed[64] = {{0}};
  for (uint32_t i = 0u; i < count; ++i) {
    if (!x_record_is_representable(&geometry, backyard, level, &records[i]) ||
        (i != 0u && records[i].minibucket < records[i - 1u].minibucket))
      return false;
    used += base_width + records[i].length;
    if (used > vx_usable_bits(&geometry))
      return false;
    packed[i] = vx_narrow_record(&records[i]);
  }
  return direct_output
      ? vx_encode_records_private_fitted(image, &geometry, backyard, level,
                                         packed, count)
      : vx_encode_records_fitted(image, &geometry, backyard, level, packed,
                                 count);
}

bool bcf_x_test_promotion_minimum_private(
    const uint8_t bucket[64], const bcf_x_geometry_t *geometry,
    uint32_t expansion_level, uint32_t crumb, uint32_t upper_m,
    bcf_x_record_t *selected) {
  uint32_t lengths = 0u, count = 0u;
  if (bucket == NULL || geometry == NULL || selected == NULL ||
      expansion_level > geometry->maximum_x || crumb >= 16u ||
      !vx_table_metadata_extent(bucket, geometry->minibuckets, &lengths, &count))
    return false;
#if defined(__aarch64__)
  if (!geometry->concurrent)
    return vx_bucket_find_extreme_known_extent(bucket, geometry, true,
        expansion_level, crumb, false, selected, upper_m, lengths, count);
#endif
  return vx_bucket_find_extreme(bucket, geometry, true, expansion_level,
      crumb, false, selected, upper_m);
}

void bcf_x_test_clear_private_bits(uint8_t bucket[64], uint32_t first,
                                  uint32_t end) {
  x_bits_zero_private(bucket, first, end);
}

int bcf_x_test_delete_private_result(
    uint8_t image[64], const bcf_x_geometry_t *geometry, bool backyard,
    uint32_t expansion_level, const bcf_x_record_t *query,
    bcf_x_record_t *removed) {
  if (image == NULL || geometry == NULL || query == NULL)
    return VX_DELETE_FALLBACK;
  return vx_bucket_try_delete_fast(image, geometry, backyard, expansion_level,
                                   query, removed, true, UINT32_MAX, 0u);
}

/* Match the controller's validation/copy binding without trusting a supplied
 * numeric extent in the testing interface. The image is still private. */
int bcf_x_test_delete_private_front_extent_result(
    uint8_t image[64], const bcf_x_geometry_t *geometry,
    uint32_t expansion_level, const bcf_x_record_t *query,
    bcf_x_record_t *removed) {
  uint32_t lengths = 0u, count = 0u;
  if (image == NULL || geometry == NULL || query == NULL ||
      !vx_table_metadata_extent(image, geometry->minibuckets, &lengths, &count))
    return VX_DELETE_FALLBACK;
  return vx_bucket_try_delete_fast(image, geometry, false, expansion_level,
                                   query, removed, true, lengths, count);
}

bool bcf_x_test_metadata_extent(const uint8_t bucket[64],
                                uint32_t minibuckets, uint32_t *lengths,
                                uint32_t *count) {
  return vx_table_metadata_extent(bucket, minibuckets, lengths, count);
}

bcf_x_test_front_verdict_t bcf_x_test_front_verdict_reference(
    const uint8_t bucket[64], const bcf_x_geometry_t *geometry,
    uint32_t expansion_level, uint32_t front_capacity,
    const bcf_x_record_t *query,
    uint32_t *front_count_out) {
  return (bcf_x_test_front_verdict_t)vx_table_front_verdict_reference(
      bucket, geometry, expansion_level, front_capacity, query,
      front_count_out);
}

bool bcf_x_test_overflow_suffix(
    const uint8_t front[64], const bcf_x_geometry_t *geometry, uint32_t level,
    const bcf_x_record_t *incoming, bcf_x_record_t output[64],
    uint32_t *begin, uint32_t *count, uint32_t *used) {
  vx_front_insert_view_t view;
  if (front == NULL || output == NULL || begin == NULL || count == NULL ||
      used == NULL ||
      incoming == NULL || geometry == NULL ||
      !x_record_is_representable(geometry, false, level, incoming) ||
      !vx_front_prepare_insert(front, geometry, level, incoming->minibucket,
                               &view))
    return false;
  const bcf_x_table_t table = {.geometry = *geometry, .level = level};
  vx_compact_record_t records[64];
  uint32_t first = 0u;
  if (!x_decode_overflow_suffix(&table, front, incoming, &view, records, &first))
    return false;
  for (uint32_t i = first; i < view.count; ++i)
    output[i] = vx_widen_record(&records[i]);
  *begin = first;
  *count = view.count;
  *used = view.used_bits;
  return true;
}

bcf_x_test_front_verdict_t bcf_x_test_front_verdict_fused(
    const uint8_t bucket[64], const bcf_x_geometry_t *geometry,
    uint32_t expansion_level, uint32_t front_capacity,
    const bcf_x_record_t *query, bool packed_sum,
    uint32_t *front_count_out) {
#if defined(BCF_X_BMI2_DISPATCH)
  if (packed_sum && vx_cpu_has_bmi2())
    return (bcf_x_test_front_verdict_t)vx_table_front_verdict_bmi2(
        bucket, geometry, expansion_level, front_capacity, query,
        front_count_out);
#endif
  return (bcf_x_test_front_verdict_t)vx_table_front_verdict_fused(
      bucket, geometry, expansion_level, front_capacity, query, packed_sum,
      front_count_out, geometry != NULL && geometry->minibuckets != 53u);
}

bool bcf_x_test_front_prefix_sum(const uint8_t bucket[64], uint32_t bit,
                                 uint32_t count, uint32_t length_bits,
                                 uint32_t maximum, bool packed_sum,
                                 uint32_t *sum) {
  /* Exercise the front-bound reader where its contract holds, while keeping
   * this test-only API's historical support for arbitrary bucket ranges. */
  if ((uint64_t)bit + (uint64_t)count * length_bits <= 256u)
    return vx_table_prefix_lengths(bucket, bit, count, length_bits, maximum,
                                   packed_sum, sum);
  return vx_table_prefix_lengths_reference(bucket, bit, count, length_bits,
                                          maximum, packed_sum, sum);
}

bool bcf_x_test_select_set_bit(uint64_t bits, uint32_t ordinal,
                               uint32_t *position) {
  return vx_select_set_bit_checked(bits, ordinal, position);
}

bool bcf_x_test_tiny_encode_bucket(bcf_x_profile_t profile, bool backyard,
                                   uint32_t expansion_level,
                                   const bcf_x_record_t *records,
                                   uint32_t count, uint8_t bucket[64]) {
  bcf_x_geometry_t geometry;
  if (bucket == NULL || (count != 0u && records == NULL) ||
      !bcf_x_geometry(profile, &geometry))
    return false;
  memset(bucket, 0, 64u);
  for (uint32_t i = 0u; i < count; ++i) {
    bcf_x_insert_result_t result = bcf_vx_bucket_insert(
        bucket, &geometry, backyard, expansion_level, &records[i]);
    if (!result.inserted || result.evicted)
      return false;
  }
  return true;
}

static bool x_test_tiny_table(bcf_x_profile_t profile,
                              bcf_x_test_tiny_table_t *fixture,
                              bcf_x_table_t *table) {
  bcf_x_geometry_t geometry;
  if (fixture == NULL || table == NULL || fixture->front_capacity == 0u ||
      !bcf_x_geometry(profile, &geometry))
    return false;
  geometry.front_capacity = fixture->front_capacity;
  geometry.usable_bits_override = fixture->usable_bits;
  if (fixture->level > geometry.maximum_x || fixture->level >= 32u)
    return false;
  const uint32_t front_count = UINT32_C(1) << fixture->level;
  bcf_crumb_geometry_t crumb_geometry;
  if (front_count > 8u ||
      !bcf_crumb_geometry_for_front_count(8u, front_count, &crumb_geometry) ||
      crumb_geometry.allocated_back_buckets > 8u ||
      crumb_geometry.back_scale > UINT32_MAX)
    return false;
  vx_level_layout_t layout;
  if (!vx_level_layout(&geometry, fixture->level, &layout))
    return false;
  *table = (bcf_x_table_t){.profile = profile,
                           .geometry = geometry,
                           .front = &fixture->front[0][0],
                           .back = &fixture->back[0][0],
                           .base_front_count = 1u,
                           .front_count = front_count,
                           .back_count =
                               (uint32_t)crumb_geometry.allocated_back_buckets,
                           .back_scale = (uint32_t)crumb_geometry.back_scale,
                           .level = fixture->level,
                           .front_capacity = fixture->front_capacity,
                           .back_capacity = layout.back_capacity,
                           .count = fixture->count};
  return true;
}

bcf_err_t bcf_x_test_tiny_insert(bcf_x_profile_t profile,
                                 bcf_x_test_tiny_table_t *fixture,
                                 uint64_t fingerprint) {
  bcf_x_table_t table;
  if (!x_test_tiny_table(profile, fixture, &table))
    return BCF_ERR_INVALID_PARAM;
  bcf_err_t result = bcf_x_table_insert_dynamic(&table, fingerprint);
  fixture->count = bcf_x_table_count(&table);
  return result;
}

bcf_err_t bcf_x_test_tiny_replay(bcf_x_profile_t profile,
                                 bcf_x_test_tiny_table_t *fixture,
                                 uint64_t canonical, uint32_t retained_x) {
  bcf_x_table_t table;
  if (!x_test_tiny_table(profile, fixture, &table))
    return BCF_ERR_INVALID_PARAM;
  bcf_err_t result = bcf_x_table_replay(&table, canonical, retained_x);
  fixture->count = bcf_x_table_count(&table);
  return result;
}

bcf_err_t bcf_x_test_tiny_enumerate(bcf_x_profile_t profile,
                                    bcf_x_test_tiny_table_t *fixture,
                                    bcf_x_emit_record_fn callback,
                                    void *context) {
  bcf_x_table_t table;
  if (!x_test_tiny_table(profile, fixture, &table))
    return BCF_ERR_INVALID_PARAM;
  return bcf_x_table_enumerate(&table, callback, context);
}

bcf_err_t bcf_x_test_tiny_enumerate_locations(
    bcf_x_profile_t profile, bcf_x_test_tiny_table_t *fixture,
    bcf_x_test_tiny_emit_location_fn callback, void *context) {
  bcf_x_table_t table;
  if (callback == NULL || !x_test_tiny_table(profile, fixture, &table))
    return BCF_ERR_INVALID_PARAM;
  bcf_x_record_t records[64];
  for (uint32_t front = 0u; front < table.front_count; ++front) {
    uint32_t count = 0u;
    if (!bcf_vx_bucket_enumerate(x_front_const(&table, front), &table.geometry,
                                 false, table.level, records, 64u, &count))
      return BCF_ERR_INTEGRITY;
    for (uint32_t i = 0u; i < count; ++i)
      if (!callback(front, false, front, &records[i], context))
        return BCF_ERR_STOPPED;
  }
  for (uint32_t back = 0u; back < table.back_count; ++back) {
    uint32_t count = 0u;
    if (!bcf_vx_bucket_enumerate(x_back_const(&table, back), &table.geometry,
                                 true, table.level, records, 64u, &count))
      return BCF_ERR_INTEGRITY;
    for (uint32_t i = 0u; i < count; ++i) {
      uint32_t owner = 0u;
      if (!x_backyard_to_front(&table, back, records[i].crumb, &owner))
        return BCF_ERR_INTEGRITY;
      if (!callback(owner, true, back, &records[i], context))
        return BCF_ERR_STOPPED;
    }
  }
  return BCF_OK;
}

bool bcf_x_test_tiny_map_backyards(bcf_x_profile_t profile,
                                   bcf_x_test_tiny_table_t *fixture,
                                   uint32_t front_index,
                                   uint32_t buckets[2], uint32_t crumbs[2]) {
  bcf_x_table_t table;
  if (buckets == NULL || crumbs == NULL || !x_test_tiny_table(profile, fixture,
                                                               &table) ||
      front_index >= table.front_count)
    return false;
  x_map_back(&table, front_index, buckets, crumbs);
  return buckets[0] < table.back_count && buckets[1] < table.back_count;
}

bcf_err_t bcf_x_test_tiny_delete(bcf_x_profile_t profile,
                                 bcf_x_test_tiny_table_t *fixture,
                                 uint64_t fingerprint) {
  bcf_x_table_t table;
  if (!x_test_tiny_table(profile, fixture, &table))
    return BCF_ERR_INVALID_PARAM;
  bcf_err_t result = bcf_x_table_delete(&table, fingerprint);
  fixture->count = bcf_x_table_count(&table);
  return result;
}

bcf_err_t bcf_x_test_tiny_reset(bcf_x_profile_t profile,
                                bcf_x_test_tiny_table_t *fixture) {
  bcf_x_table_t table;
  if (!x_test_tiny_table(profile, fixture, &table))
    return BCF_ERR_INVALID_PARAM;
  bcf_err_t result = bcf_x_table_reset(&table);
  fixture->count = bcf_x_table_count(&table);
  return result;
}

bool bcf_x_test_tiny_lookup(bcf_x_profile_t profile,
                            bcf_x_test_tiny_table_t *fixture,
                            uint64_t fingerprint) {
  bcf_x_table_t table;
  return x_test_tiny_table(profile, fixture, &table) &&
         bcf_x_table_lookup(&table, fingerprint);
}

bool bcf_x_test_tiny_validate(bcf_x_profile_t profile,
                              bcf_x_test_tiny_table_t *fixture) {
  bcf_x_table_t table;
  return x_test_tiny_table(profile, fixture, &table) &&
         bcf_x_table_validate(&table);
}
#endif

typedef struct {
  bcf_x_table_t *destination;
  bcf_err_t error;
} x_expand_context_t;

static bool x_expand_record(uint64_t fingerprint, uint32_t record_length,
                            void *opaque) {
  x_expand_context_t *context = opaque;
#ifdef DRAUGR_BCF_TESTING
  bcf_err_t injected = g_bcf_x_test_force_expand_insert_error;
  g_bcf_x_test_force_expand_insert_error = BCF_OK;
  if (injected != BCF_OK)
    context->error = injected;
  else
#endif
  context->error =
      bcf_x_table_insert(context->destination, fingerprint, record_length);
  /* Enumeration supplies a table-owned canonical record to a compatible
   * next-level table. A rejected derived record is an integrity failure, not
   * invalid public expansion input. */
  if (context->error == BCF_ERR_INVALID_PARAM)
    context->error = BCF_ERR_INTEGRITY;
  return context->error == BCF_OK;
}

bcf_x_table_t *bcf_x_table_expand(const bcf_x_table_t *source,
                                  bcf_err_t *error) {
  if (error != NULL)
    *error = BCF_ERR_INVALID_PARAM;
  if (source == NULL || source->level >= source->geometry.maximum_x)
    return NULL;
  bcf_x_table_t *destination = bcf_x_table_create(
      source->profile, source->base_front_count, source->level + 1u);
  if (destination == NULL) {
    if (error != NULL)
      *error = BCF_ERR_ALLOC;
    return NULL;
  }
  /* Enumerate physical buckets, rather than visiting each backyard through
   * every owning front. This reads each source cache-line bucket once and
   * reconstructs each backyard record's owner through the CRUMB inverse. */
  x_expand_context_t context = {.destination = destination, .error = BCF_OK};
  bcf_err_t status =
      bcf_x_table_enumerate(source, x_expand_record, &context);
  if (status == BCF_ERR_STOPPED)
    status = context.error != BCF_OK ? context.error : BCF_ERR_INTEGRITY;
  /* BCF52TX has no maintained counter; use its quiescent metadata count. */
  if (status != BCF_OK ||
      bcf_x_table_count(destination) != bcf_x_table_count(source)) {
    bcf_x_table_destroy(destination);
    if (error != NULL)
      *error = status != BCF_OK ? status : BCF_ERR_INTEGRITY;
    return NULL;
  }
  if (error != NULL)
    *error = BCF_OK;
  return destination;
}

static bcf_err_t x_emit_record(const bcf_x_table_t *table, uint32_t front_index,
                               const bcf_x_record_t *record,
                               bcf_x_emit_record_fn callback, void *context) {
  bcf_x_decoded_t decoded = {.front_bucket = front_index,
                             .minibucket = record->minibucket,
                             .low_remainder = record->low_remainder,
                             .extension = record->extension,
                             .length = record->length};
  uint64_t fingerprint;
  if (!bcf_x_encode(&table->geometry, table->base_front_count, table->level,
                    &decoded, &fingerprint))
    return BCF_ERR_INTEGRITY;
  return callback(fingerprint, record->length, context) ? BCF_OK
                                                        : BCF_ERR_STOPPED;
}

bcf_err_t bcf_x_table_enumerate(const bcf_x_table_t *table,
                                bcf_x_emit_record_fn callback, void *context) {
  if (table == NULL || callback == NULL)
    return BCF_ERR_INVALID_PARAM;
  bcf_x_record_t records[64];
  for (uint32_t front = 0u; front < table->front_count; front++) {
    uint32_t count = 0u;
    if (!bcf_vx_bucket_enumerate(x_front_const(table, front), &table->geometry,
                                 false, table->level, records, 64u, &count))
      return BCF_ERR_INTEGRITY;
    for (uint32_t i = 0u; i < count; i++) {
      bcf_err_t status =
          x_emit_record(table, front, &records[i], callback, context);
      if (status != BCF_OK)
        return status;
    }
  }
  /* Visit each physical backyard once. Owner-driven traversal would silently
   * omit a corrupt record whose CRUMB maps to no front bucket. */
  for (uint32_t back = 0u; back < table->back_count; ++back) {
    uint32_t count = 0u;
    if (!bcf_vx_bucket_enumerate(x_back_const(table, back), &table->geometry,
                                true, table->level, records, 64u, &count))
      return BCF_ERR_INTEGRITY;
    for (uint32_t i = 0u; i < count; ++i) {
      uint32_t front;
      if (!x_backyard_to_front(table, back, records[i].crumb, &front))
        return BCF_ERR_INTEGRITY;
      bcf_err_t status =
          x_emit_record(table, front, &records[i], callback, context);
      if (status != BCF_OK)
        return status;
    }
  }
  return BCF_OK;
}

typedef struct {
  bcf_x_table_t *destination;
  bcf_err_t error;
  bool private_candidate;
} x_merge_context_t;

/* Exact replay never upgrades/shortens a tag. On failure the caller owns and
 * discards this unpublished partial target; source records remain untouched. */
static bool x_migrate_record(uint64_t fingerprint, uint32_t retained_x,
                              void *opaque) {
  x_merge_context_t *context = opaque;
#ifdef DRAUGR_BCF_TESTING
  if (g_bcf_x_test_generation_migrate_ordinal != 0u &&
      --g_bcf_x_test_generation_migrate_ordinal == 0u) {
    context->error = g_bcf_x_test_generation_migrate_error;
    g_bcf_x_test_generation_migrate_error = BCF_OK;
    return false;
  }
#endif
  context->error = context->private_candidate
                       ? bcf_x_table_replay_private(context->destination,
                                                    fingerprint, retained_x)
                       : bcf_x_table_replay(context->destination, fingerprint,
                                            retained_x);
  if (context->error == BCF_ERR_INVALID_PARAM)
    context->error = BCF_ERR_INTEGRITY;
  return context->error == BCF_OK;
}

bcf_err_t bcf_x_table_migrate(const bcf_x_table_t *source, bcf_x_table_t *target) {
  if (source == NULL || target == NULL || source == target ||
      source->profile != target->profile ||
      source->base_front_count != target->base_front_count ||
      source->level > target->level)
    return BCF_ERR_INVALID_PARAM;
  size_t before = bcf_x_table_count(target);
  size_t incoming = bcf_x_table_count(source);
  if (incoming > SIZE_MAX - before)
    return BCF_ERR_OVERFLOW;
  x_merge_context_t context = {.destination = target};
#if defined(__CPROVER__) && defined(BCF_CBMC_RECON_ENUM_CONTRACT)
  /* Proof-only composition boundary. The singleton enumeration prerequisite
   * establishes the stream and both callback outcomes; the supplied contract
   * asserts its exact source domain. Its frame requires callback writes to
   * stay disjoint from source storage: assert that condition for the actual
   * replay destination, rather than assuming it. Replay and this migration
   * controller remain concrete. No native build includes this branch. */
  const void *source_regions[3] = {source, source->front, source->back};
  const void *target_regions[3] = {target, target->front, target->back};
  for (unsigned i = 0u; i < 3u; ++i)
    for (unsigned j = 0u; j < 3u; ++j)
      assert(!__CPROVER_same_object(source_regions[i], target_regions[j]));
  extern bcf_err_t bcf_cbmc_reconstruction_enumerate(
      const bcf_x_table_t *, bcf_x_emit_record_fn, void *);
  bcf_err_t enumeration =
      bcf_cbmc_reconstruction_enumerate(source, x_migrate_record, &context);
#else
  bcf_err_t enumeration = bcf_x_table_enumerate(source, x_migrate_record, &context);
#endif
  if (context.error != BCF_OK)
    return context.error;
  if (enumeration != BCF_OK)
    return enumeration;
  if (bcf_x_table_count(target) != before + incoming)
    return BCF_ERR_INTEGRITY;
  return BCF_OK;
}

bcf_err_t bcf_x_table_migrate_private(const bcf_x_table_t *source,
                                      bcf_x_table_t *target) {
  if (source == NULL || target == NULL || source == target ||
      source->profile != target->profile ||
      source->base_front_count != target->base_front_count ||
      source->level > target->level)
    return BCF_ERR_INVALID_PARAM;
  size_t before = bcf_x_table_count(target);
  size_t incoming = bcf_x_table_count(source);
  if (incoming > SIZE_MAX - before)
    return BCF_ERR_OVERFLOW;
  x_merge_context_t context = {
      .destination = target, .error = BCF_OK, .private_candidate = true};
  bcf_err_t enumeration =
      bcf_x_table_enumerate(source, x_migrate_record, &context);
  if (context.error != BCF_OK)
    return context.error;
  if (enumeration != BCF_OK)
    return enumeration;
  return bcf_x_table_count(target) == before + incoming ? BCF_OK
                                                        : BCF_ERR_INTEGRITY;
}

/* Apply the existing exact one-level coordinate transform in registers.  A
 * direct growth candidate is always built from the committed source, even
 * when the controller skips levels after a failed attempt. */
static bool x_direct_growth_transform(const bcf_x_table_t *source,
                                      uint32_t target_level,
                                      const bcf_x_decoded_t *before,
                                      bcf_x_decoded_t *after) {
  if (source == NULL || before == NULL || after == NULL ||
      target_level < source->level || target_level > source->geometry.maximum_x)
    return false;
  bcf_x_decoded_t current = *before;
  for (uint32_t level = source->level; level < target_level; ++level) {
    bcf_x_decoded_t next;
    if (!bcf_x_migrate_one_level(&source->geometry, level, &current, &next))
      return false;
    current = next;
  }
  *after = current;
  return true;
}

static bool x_direct_growth_less(const bcf_x_decoded_t *left,
                                 const bcf_x_decoded_t *right) {
  return left->front_bucket < right->front_bucket ||
      (left->front_bucket == right->front_bucket &&
       (left->minibucket < right->minibucket ||
        (left->minibucket == right->minibucket &&
         left->low_remainder < right->low_remainder)));
}

static void x_direct_growth_sort(bcf_x_decoded_t records[64], uint32_t count) {
  for (uint32_t i = 1u; i < count; ++i) {
    bcf_x_decoded_t item = records[i];
    uint32_t j = i;
    while (j != 0u && x_direct_growth_less(&item, &records[j - 1u])) {
      records[j] = records[j - 1u];
      --j;
    }
    records[j] = item;
  }
}

static bool x_direct_growth_front_fits(const bcf_x_table_t *target,
                                       const bcf_x_decoded_t *records,
                                       uint32_t count) {
  if (target == NULL || records == NULL || count > 64u)
    return false;
  const uint32_t length_bits = vx_length_bits(target->level);
  const uint32_t low_bits =
      target->geometry.base_remainder_bits - target->level;
  uint64_t used = target->geometry.minibuckets;
  for (uint32_t i = 0u; i < count; ++i) {
    if (records[i].length > target->level ||
        records[i].minibucket >= target->geometry.minibuckets)
      return false;
    used += UINT64_C(1) + length_bits + low_bits + records[i].length;
  }
  return used <= vx_usable_bits(&target->geometry);
}

static bcf_err_t x_direct_growth_seed_front(
    bcf_x_table_t *target, uint32_t target_front,
    const bcf_x_decoded_t records[64], uint32_t count) {
  if (target == NULL || target_front >= target->front_count ||
      !x_direct_growth_front_fits(target, records, count))
    return BCF_ERR_INTEGRITY;
  /* Cortex-A720 forty-pair scalar/NEON evaluation saved 0.6--1.3% in
   * complete managed-growth calls by removing this scratch's 384-byte clear.
   * vx_narrow_record assigns all six bytes of each active record (size asserted
   * above); encoders read only [0,count). Full output zeroing, fit checks and
   * publication are unchanged. Sparse public merge was neutral. Raw paired
   * evidence is local/ignored and is not retained in the source checkout. */
  vx_compact_record_t packed[64];
  for (uint32_t i = 0u; i < count; ++i) {
    if (records[i].front_bucket != target_front)
      return BCF_ERR_INTEGRITY;
    packed[i] = vx_narrow_record(&(bcf_x_record_t){
        .minibucket = records[i].minibucket,
        .low_remainder = records[i].low_remainder,
        .extension = records[i].extension,
        .length = records[i].length,
        .crumb = 0u});
  }
  /* Every active element is fully assigned above; both fitted encoders read
   * only [0,count), including no scratch read for an empty seed. GCC's IPA
   * clone can nevertheless flag this empty-array call as maybe-uninitialized.
   * Scope that false-positive workaround to the call, not the whole encoder,
   * and retain the independently checked empty/mixed/full image cases. */
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif
#if defined(__aarch64__) && !defined(__CPROVER__)
  if (!vx_encode_records_private_fitted(x_front(target, target_front),
                                &target->geometry, false, target->level,
                                count != 0u ? packed : NULL, count))
    return BCF_ERR_INTEGRITY;
#else
  if (!vx_encode_records_fitted(x_front(target, target_front),
                                &target->geometry, false, target->level,
                                count != 0u ? packed : NULL, count))
    return BCF_ERR_INTEGRITY;
#endif
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
  for (uint32_t i = 0u; i < count; ++i)
    x_count_increment(target);
  return BCF_OK;
}

#ifdef DRAUGR_BCF_TESTING
bool bcf_x_test_seed_front_private(
    uint8_t image[64], bcf_x_profile_t profile, uint32_t level,
    const bcf_x_record_t *records, uint32_t count) {
  bcf_x_geometry_t geometry;
  if (image == NULL || count > 64u || (count != 0u && records == NULL) ||
      !bcf_x_geometry(profile, &geometry) || level > geometry.maximum_x)
    return false;
  bcf_x_decoded_t decoded[64];
  for (uint32_t i = 0u; i < count; ++i) {
    if (!x_record_is_representable(&geometry, false, level, &records[i]) ||
        (i != 0u && records[i].minibucket < records[i - 1u].minibucket))
      return false;
    decoded[i] = (bcf_x_decoded_t){
        .front_bucket = 0u, .minibucket = records[i].minibucket,
        .low_remainder = records[i].low_remainder,
        .extension = records[i].extension, .length = records[i].length};
  }
  bcf_x_table_t target = {
      .profile = profile, .geometry = geometry, .front = image,
      .front_count = 1u, .level = level};
  const bcf_err_t status = x_direct_growth_seed_front(&target, 0u, decoded, count);
  assert(target.count == (profile != BCF_X_PROFILE_52T && status == BCF_OK
                             ? count : 0u));
  if (status == BCF_OK) {
    uint32_t lengths, observed;
    assert(vx_table_metadata_extent(image, geometry.minibuckets,
                                    &lengths, &observed));
    assert(observed == count);
  }
  return status == BCF_OK;
}
#endif

/*
 * One-off Cortex-A720 complete stable owner-grouping control found no
 * retained X benefit.  Tail-heavy BCF36X at 8K fronts reduced isolated PMU
 * cycles 1.9% but increased inclusive time 2.0%, nearly doubled L1D refills,
 * and required 7.3 MiB scratch; BCF53X/BCF52TX and merge cases were neutral
 * or slower.  It missed the 5% bar, so physical source order stays.
 * Raw tail-locality artifacts were kept in an ignored local directory and
 * are not retained in this checkout.
 */
static bcf_err_t x_direct_growth_replay_backyards(
    const bcf_x_table_t *source, bcf_x_table_t *target) {
  bcf_x_record_t records[64];
  for (uint32_t back = 0u; back < source->back_count; ++back) {
    uint32_t count = 0u;
    if (!bcf_vx_bucket_enumerate(x_back_const(source, back),
                                 &source->geometry, true, source->level,
                                 records, 64u, &count))
      return BCF_ERR_INTEGRITY;
    for (uint32_t i = 0u; i < count; ++i) {
      uint32_t owner = 0u;
      if (!x_backyard_to_front(source, back, records[i].crumb, &owner))
        return BCF_ERR_INTEGRITY;
      bcf_x_decoded_t before = {
          .front_bucket = owner,
          .minibucket = records[i].minibucket,
          .low_remainder = records[i].low_remainder,
          .extension = records[i].extension,
          .length = records[i].length,
      };
      bcf_x_decoded_t after;
      if (!x_direct_growth_transform(source, target->level, &before, &after))
        return BCF_ERR_INTEGRITY;
      bcf_err_t status = x_candidate_insert_decoded_exact(target, &after);
      if (status != BCF_OK)
        return status;
    }
  }
  return BCF_OK;
}

/* A single source front contributes to a disjoint target-front range.  Since
 * destination X records are no wider than their source representation, the
 * complete assigned subset fits without the variable-width merge prefix
 * selector.  Shared backyards remain exact private replay by design. */
/* On ARM, consume the complete checked compact front decoder directly.
 * Removing the public 20-byte intermediate saved about 1.8--2.3% cycles and
 * 2.2% instructions in paired complete managed-growth calls on Cortex-A720.
 * Every record is validated before transformation starts; only active compact
 * slots are consumed. Sorting, backyard replay, cleanup and adoption are
 * unchanged. Other architectures retain their qualified enumeration path. */
#if defined(__aarch64__)
/* Cortex-A720 twenty-pair scalar/NEON trials saved 4.7--5.9% in complete
 * managed-growth calls by sorting eight-byte child-relative tuples instead
 * of twenty-byte decoded tuples. A compact seed avoids widening/narrowing
 * them again; the wider reconstruction prototype cost extra instructions.
 * Complete source validation and the checked 64-bit transform precede all
 * narrowing. The sort stays stable by child/mini/remainder, preserving tags
 * and duplicate order. Fit/owner checks, backyard replay, publication and
 * failure cleanup are unchanged. Whole-stream gains are measured separately;
 * raw evidence is local/ignored and not retained in the source checkout. */
typedef struct {
  vx_compact_record_t record;
  uint8_t child;
} x_compact_growth_t;
_Static_assert(sizeof(x_compact_growth_t) == 8u, "compact growth scratch");
static void x_compact_growth_sort(x_compact_growth_t records[64], uint32_t count) {
  for (uint32_t i = 1u; i < count; ++i) {
    x_compact_growth_t item = records[i];
    uint32_t j = i;
    while (j != 0u &&
           (item.child < records[j - 1u].child ||
            (item.child == records[j - 1u].child &&
             (item.record.minibucket < records[j - 1u].record.minibucket ||
              (item.record.minibucket == records[j - 1u].record.minibucket &&
               item.record.low_remainder < records[j - 1u].record.low_remainder))))) {
      records[j] = records[j - 1u];
      --j;
    }
    records[j] = item;
  }
}

static bcf_err_t x_direct_growth_seed_compact(
    bcf_x_table_t *target, uint32_t target_front,
    const x_compact_growth_t *records, uint32_t count, uint32_t child) {
  if (target == NULL || target_front >= target->front_count || count > 64u)
    return BCF_ERR_INTEGRITY;
  const uint32_t length_bits = vx_length_bits(target->level);
  const uint32_t low_bits = target->geometry.base_remainder_bits - target->level;
  uint64_t used = target->geometry.minibuckets;
  vx_compact_record_t packed[64];
  for (uint32_t i = 0u; i < count; ++i) {
    const vx_compact_record_t *record = &records[i].record;
    if (records[i].child != child || record->length > target->level ||
        record->minibucket >= target->geometry.minibuckets)
      return BCF_ERR_INTEGRITY;
    used += UINT64_C(1) + length_bits + low_bits + record->length;
    packed[i] = *record;
  }
  if (used > vx_usable_bits(&target->geometry))
    return BCF_ERR_INTEGRITY;
#if !defined(__CPROVER__)
  if (!vx_encode_records_private_fitted(x_front(target, target_front),
                                       &target->geometry, false, target->level,
                                       packed, count))
#else
  if (!vx_encode_records_fitted(x_front(target, target_front),
                                       &target->geometry, false, target->level,
                                       packed, count))
#endif
    return BCF_ERR_INTEGRITY;
  for (uint32_t i = 0u; i < count; ++i)
    x_count_increment(target);
  return BCF_OK;
}

#endif

bcf_err_t bcf_x_table_migrate_direct(const bcf_x_table_t *source,
                                     bcf_x_table_t *target) {
  if (source == NULL || target == NULL || source == target ||
      source->profile != target->profile ||
      source->base_front_count != target->base_front_count ||
      source->level >= target->level ||
      target->level > source->geometry.maximum_x ||
      bcf_x_table_count(target) != 0u)
    return BCF_ERR_INVALID_PARAM;
#ifdef DRAUGR_BCF_TESTING
  /* Existing migration-fault tests intentionally observe the canonical exact
   * replay callback.  Make the optimized attempt retryable so that oracle
   * remains reachable without weakening its one-shot fault semantics. */
  if (g_bcf_x_test_generation_migrate_ordinal != 0u)
    return BCF_ERR_FULL;
#endif
  const uint32_t delta = target->level - source->level;
  /* A target geometry that cannot be expressed by this bounded local front
   * transform is a retryable fast-path rejection.  Canonical replay, rather
   * than this helper, decides whether the valid union can be represented. */
  if (delta >= 32u || source->front_count > (UINT32_MAX >> delta) ||
      target->front_count != (source->front_count << delta))
    return BCF_ERR_FULL;
  const size_t expected = bcf_x_table_count(source);
#if defined(__aarch64__)
  vx_compact_record_t source_records[64];
#else
  bcf_x_record_t source_records[64];
#endif
#if defined(__aarch64__)
  assert(delta <= 3u);
  x_compact_growth_t transformed[64];
#else
  bcf_x_decoded_t transformed[64];
#endif
  for (uint32_t source_front = 0u; source_front < source->front_count;
       ++source_front) {
    uint32_t count = 0u;
#if defined(__aarch64__)
    if (!vx_decode_records(x_front_const(source, source_front),
                           &source->geometry, false, source->level, false,
                           UINT32_MAX, UINT32_MAX, 0u, source_records, &count,
                           NULL))
#else
    if (!bcf_vx_bucket_enumerate(x_front_const(source, source_front),
                                 &source->geometry, false, source->level,
                                 source_records, 64u, &count))
#endif
      return BCF_ERR_INTEGRITY;
    for (uint32_t i = 0u; i < count; ++i) {
      bcf_x_decoded_t before = {
          .front_bucket = source_front,
          .minibucket = source_records[i].minibucket,
          .low_remainder = source_records[i].low_remainder,
          .extension = source_records[i].extension,
          .length = source_records[i].length,
      };
      bcf_x_decoded_t after;
      if (!x_direct_growth_transform(source, target->level, &before, &after))
        return BCF_ERR_INTEGRITY;
      const uint32_t first = source_front << delta;
      const uint32_t limit = (source_front + 1u) << delta;
      if (after.front_bucket < first || after.front_bucket >= limit)
        return BCF_ERR_INTEGRITY;
#if defined(__aarch64__)
      assert(after.length <= target->level &&
             after.minibucket < target->geometry.minibuckets &&
             after.low_remainder <=
                 low_mask(target->geometry.base_remainder_bits - target->level) &&
             after.extension <= low_mask(after.length));
      assert(after.front_bucket - first < (UINT32_C(1) << delta));
      transformed[i].child = (uint8_t)(after.front_bucket - first);
      transformed[i].record = vx_narrow_record(&(bcf_x_record_t){
          .minibucket = after.minibucket, .low_remainder = after.low_remainder,
          .extension = after.extension, .length = after.length, .crumb = 0u});
#else
      transformed[i] = after;
#endif
    }
#if defined(__aarch64__)
    x_compact_growth_sort(transformed, count);
#else
    x_direct_growth_sort(transformed, count);
#endif
    for (uint32_t cursor = 0u; cursor < count;) {
      uint32_t end = cursor + 1u;
#if defined(__aarch64__)
      const uint32_t target_front =
          (source_front << delta) + transformed[cursor].child;
      while (end < count && transformed[end].child == transformed[cursor].child)
        ++end;
      bcf_err_t status = x_direct_growth_seed_compact(target, target_front,
          &transformed[cursor], end - cursor, transformed[cursor].child);
#else
      const uint32_t target_front = transformed[cursor].front_bucket;
      while (end < count && transformed[end].front_bucket == target_front)
        ++end;
      bcf_err_t status = x_direct_growth_seed_front(
          target, target_front, &transformed[cursor], end - cursor);
#endif
      if (status != BCF_OK)
        return status;
      cursor = end;
    }
  }
  bcf_err_t status = x_direct_growth_replay_backyards(source, target);
  if (status != BCF_OK)
    return status;
  return bcf_x_table_count(target) == expected ? BCF_OK : BCF_ERR_INTEGRITY;
}

#ifndef __CPROVER__
typedef struct {
  bcf_x_decoded_t decoded;
} x_direct_merge_item_t;

static bool x_direct_item_less(const x_direct_merge_item_t *left,
                               const x_direct_merge_item_t *right) {
  return left->decoded.minibucket < right->decoded.minibucket ||
      (left->decoded.minibucket == right->decoded.minibucket &&
       left->decoded.low_remainder < right->decoded.low_remainder);
}

/* Select the largest bit-feasible structural prefix. If the budget ends in an
 * equal-(m,r) group, shortest retained widths maximize its cardinality while
 * source order breaks equal-width ties. A one-off threshold control retained
 * only c_f(L) records. That threshold guarantees that longest-width records
 * fit; it is not a hard front capacity, so the control left usable bits from
 * shorter records idle. It was indistinguishable at 50% reference load but
 * spilled hundreds to thousands more records and was up to 5.7% slower at
 * 60--65% on Cortex-A720, so the maximal selector is retained. */
static bool x_direct_select_prefix(
    const bcf_x_table_t *target, const x_direct_merge_item_t *input,
    uint32_t count, x_direct_merge_item_t *selected, uint32_t *selected_count,
    x_direct_merge_item_t *tail,
    uint32_t *tail_count) {
  bcf_x_record_t records[BCF_X_DIRECT_PREFIX_MAX_INPUT];
  for (uint32_t i = 0u; i < count; ++i)
    records[i] = (bcf_x_record_t){
        .minibucket = input[i].decoded.minibucket,
        .low_remainder = input[i].decoded.low_remainder,
        .extension = input[i].decoded.extension,
        .length = input[i].decoded.length};
  bcf_x_direct_prefix_result_t result;
  if (!bcf_x_direct_prefix_select(
          target->geometry.minibuckets,
          target->geometry.base_remainder_bits, target->level,
          vx_usable_bits(&target->geometry),
          target->front_capacity, records, count, &result))
    return false;
  for (uint32_t i = 0u; i < result.front_count; ++i)
    selected[i] = input[result.front[i]];
  for (uint32_t i = 0u; i < result.tail_count; ++i)
    tail[i] = input[result.tail[i]];
  *selected_count = result.front_count;
  *tail_count = result.tail_count;
  return true;
}

/* Persistence direct restore is independently exercised by native V1
 * differential tests. Arithmetic CBMC harnesses model the established exact
 * replay path; pulling this callback-driven, 160-record private controller
 * into every packed-layout proof exceeds their deliberate bound. */
static bool x_restore_owner_limit(const bcf_x_table_t *target,
                                  uint32_t *limit) {
  if (target == NULL || limit == NULL || target->geometry.minibuckets == 0u ||
      target->level > target->geometry.maximum_x ||
      target->level >= target->geometry.base_remainder_bits)
    return false;
  const uint32_t usable = vx_usable_bits(&target->geometry);
  if (usable < target->geometry.minibuckets)
    return false;
  const uint32_t available = usable - target->geometry.minibuckets;
  const uint32_t length_bits = vx_length_bits(target->level);
  const uint32_t low_bits = target->geometry.base_remainder_bits - target->level;
  const uint32_t front_bits = 1u + length_bits + low_bits;
  const uint32_t back_bits = front_bits + 4u;
  if (front_bits == 0u || back_bits == 0u)
    return false;
  const uint32_t value = available / front_bits +
      2u * (available / back_bits);
  if (value == 0u || value > BCF_X_DIRECT_PREFIX_MAX_INPUT)
    return false;
  *limit = value;
  return true;
}

static bcf_err_t x_restore_sorted_owner(
    bcf_x_table_t *target,
    const x_direct_merge_item_t input[BCF_X_DIRECT_PREFIX_MAX_INPUT],
    uint32_t count) {
  if (target == NULL || input == NULL || count == 0u ||
      count > BCF_X_DIRECT_PREFIX_MAX_INPUT)
    return BCF_ERR_INVALID_PARAM;
  const uint32_t owner = input[0].decoded.front_bucket;
  if (owner >= target->front_count)
    return BCF_ERR_INTEGRITY;
  for (uint32_t i = 0u; i < count; ++i) {
    if (input[i].decoded.front_bucket != owner ||
        input[i].decoded.minibucket >= target->geometry.minibuckets ||
        input[i].decoded.length > target->level ||
        (i != 0u && x_direct_item_less(&input[i], &input[i - 1u])))
      return BCF_ERR_INTEGRITY;
  }
  x_direct_merge_item_t selected[64];
  x_direct_merge_item_t tail[BCF_X_DIRECT_PREFIX_MAX_INPUT];
  uint32_t selected_count = 0u, tail_count = 0u;
  if (!x_direct_select_prefix(target, input, count, selected, &selected_count,
                              tail, &tail_count))
    return BCF_ERR_INTEGRITY;
  vx_compact_record_t packed[64] = {{0}};
  for (uint32_t i = 0u; i < selected_count; ++i) {
    const bcf_x_decoded_t *record = &selected[i].decoded;
    if (record->front_bucket != owner || record->length > target->level)
      return BCF_ERR_INTEGRITY;
    packed[i] = vx_narrow_record(&(bcf_x_record_t){
        .minibucket = record->minibucket,
        .low_remainder = record->low_remainder,
        .extension = record->extension,
        .length = record->length,
        .crumb = 0u});
  }
  if (!vx_encode_records_fitted(x_front(target, owner), &target->geometry,
                                false, target->level, packed, selected_count))
    return BCF_ERR_INTEGRITY;
  for (uint32_t i = 0u; i < selected_count; ++i)
    x_count_increment(target);
  for (uint32_t i = 0u; i < tail_count; ++i) {
    bcf_err_t status = x_candidate_insert_decoded_exact(target, &tail[i].decoded);
    if (status != BCF_OK)
      return status;
  }
  return BCF_OK;
}

bcf_err_t bcf_x_table_restore_sorted(
    bcf_x_table_t *target, bcf_internal_x_record_reader_fn reader,
    void *context, size_t count) {
  if (target == NULL || (count != 0u && reader == NULL) ||
      bcf_x_table_count(target) != 0u)
    return BCF_ERR_INVALID_PARAM;
  uint64_t domain = (uint64_t)target->base_front_count *
      target->geometry.minibuckets;
  if (target->geometry.base_remainder_bits >= 64u ||
      domain > (UINT64_MAX >> target->geometry.base_remainder_bits))
    return BCF_ERR_OVERFLOW;
  domain <<= target->geometry.base_remainder_bits;
  if (domain == 0u)
    return BCF_ERR_OVERFLOW;
  size_t begin[8], end[8], cursor[8];
  bool present[8] = {false};
  for (uint32_t run = 0u; run < 8u; ++run)
    begin[run] = end[run] = cursor[run] = count;
  uint32_t last_extension = 0u;
  bool have_extension = false;
  for (size_t index = 0u; index < count; ++index) {
    bcf_x_fingerprint_t record = {0u, 0u};
    bcf_err_t status = reader(context, index, &record);
    if (status != BCF_OK)
      return status;
    const uint64_t extension = record.canonical_fingerprint / domain;
    if (extension >= 8u ||
        (have_extension && extension < last_extension) ||
        (present[extension] && end[extension] != index))
      return BCF_ERR_INTEGRITY;
    if (!present[extension]) {
      present[extension] = true;
      begin[extension] = index;
    }
    end[extension] = index + 1u;
    last_extension = (uint32_t)extension;
    have_extension = true;
  }
  bcf_x_fingerprint_t head[8] = {{0}};
  for (uint32_t run = 0u; run < 8u; ++run) {
    cursor[run] = begin[run];
    if (cursor[run] < end[run]) {
      bcf_err_t status = reader(context, cursor[run], &head[run]);
      if (status != BCF_OK)
        return status;
    }
  }
  uint32_t limit = 0u;
  if (!x_restore_owner_limit(target, &limit))
    return BCF_ERR_FULL;
  x_direct_merge_item_t group[BCF_X_DIRECT_PREFIX_MAX_INPUT];
  uint32_t group_count = 0u, previous_owner = 0u;
  bool have_owner = false;
  for (;;) {
    uint32_t chosen = 8u;
    uint64_t chosen_h = 0u;
    for (uint32_t run = 0u; run < 8u; ++run) {
      if (cursor[run] == end[run])
        continue;
      const uint64_t h = head[run].canonical_fingerprint % domain;
      if (chosen == 8u || h < chosen_h ||
          (h == chosen_h && (run < chosen ||
           (run == chosen && head[run].retained_x < head[chosen].retained_x)))) {
        chosen = run;
        chosen_h = h;
      }
    }
    if (chosen == 8u)
      break;
    bcf_x_decoded_t decoded;
    if (!bcf_x_decode(&target->geometry, target->base_front_count,
                      target->level, head[chosen].retained_x,
                      head[chosen].canonical_fingerprint, &decoded))
      return BCF_ERR_INTEGRITY;
    if (have_owner && decoded.front_bucket < previous_owner)
      return BCF_ERR_INTEGRITY;
    if (group_count != 0u && decoded.front_bucket != group[0].decoded.front_bucket) {
      bcf_err_t status = x_restore_sorted_owner(target, group, group_count);
      if (status != BCF_OK)
        return status;
      group_count = 0u;
    }
    if (group_count == limit || group_count == BCF_X_DIRECT_PREFIX_MAX_INPUT)
      return BCF_ERR_FULL;
    group[group_count++] = (x_direct_merge_item_t){.decoded = decoded};
    previous_owner = decoded.front_bucket;
    have_owner = true;
    ++cursor[chosen];
    if (cursor[chosen] < end[chosen]) {
      bcf_err_t status = reader(context, cursor[chosen], &head[chosen]);
      if (status != BCF_OK)
        return status;
    }
  }
  if (group_count != 0u) {
    bcf_err_t status = x_restore_sorted_owner(target, group, group_count);
    if (status != BCF_OK)
      return status;
  }
  return bcf_x_table_count(target) == count ? BCF_OK : BCF_ERR_INTEGRITY;
}
#else
bcf_err_t bcf_x_table_restore_sorted(
    bcf_x_table_t *target, bcf_internal_x_record_reader_fn reader,
    void *context, size_t count) {
  (void)target;
  (void)reader;
  (void)context;
  (void)count;
  return BCF_ERR_FULL;
}
#endif

#ifdef DRAUGR_BCF_MERGE_BENCHMARK
#define X_RUN_ADD(field, amount) (bcf_x_merge_benchmark_counters()->field += (amount))
#else
#define X_RUN_ADD(field, amount) ((void)0)
#endif

/* X assigns one spill at a time. On a ring with uniform widths an
 * additional copy fits iff one of its endpoints can reach a free slot
 * by following movable copies. Search both directions once, then push
 * the vacancy back to the blocked owner. Mixed widths need a physical
 * fit at every hop. This bounded search may miss an assignment, so it
 * only supplements the normal candidate and replay policies. */
static bcf_err_t x_merge_make_room(bcf_x_table_t *target,
                                    const bcf_x_decoded_t *item) {
  enum { LIMIT = 16 };
  struct step {
    uint32_t bucket, parent;
    bcf_x_record_t record;
    uint32_t crumb;
  } path[LIMIT];
  uint32_t roots[2], codes[2];
  x_map_back(target, item->front_bucket, roots, codes);
  unsigned start = 1u + (roots[0] != roots[1]), end = start;
  for (unsigned i = 0; i < start; ++i)
    path[i].bucket = roots[i];
  for (unsigned i = 0; i < end; ++i) {
    const uint8_t *bucket = x_back_const(target, path[i].bucket);
    uint32_t used, count;
    if (!x_vx_bucket_used_bits(bucket, target, true, &used, &count))
      return BCF_ERR_INTEGRITY;
    uint32_t room = vx_usable_bits(&target->geometry) - used;
    uint32_t needed = i < start ? 0u :
        x_stored_record_bits(target, true, path[i].record.length);
    if (i >= start && room >= needed) {
      for (unsigned j = i; j >= start; j = path[j].parent) {
        struct step *s = &path[j];
        if (!vx_bucket_delete_exact(x_back(target, path[s->parent].bucket),
                                    &target->geometry, true, target->level,
                                    &s->record))
          return BCF_ERR_INTEGRITY;
        s->record.crumb = s->crumb;
        bcf_x_insert_result_t moved = vx_bucket_insert_impl(
            x_back(target, s->bucket), &target->geometry, true, target->level,
            true, UINT32_MAX, 0u, &s->record);
        if (!moved.inserted || moved.evicted)
          return BCF_ERR_INTEGRITY;
        X_RUN_ADD(x_moves, 1);
#ifdef DRAUGR_BCF_TESTING
        ++g_bcf_x_test_events.merge_moves;
#endif
      }
      return x_candidate_insert_decoded_exact(target, item);
    }
    if (end == LIMIT)
      continue;
    vx_compact_record_t records[64];
    if (!vx_decode_records(bucket, &target->geometry, true, target->level,
                           true, UINT32_MAX, UINT32_MAX, 0, records, &count, NULL))
      return BCF_ERR_INTEGRITY;
    for (unsigned k = 0; k < count && end < LIMIT; ++k) {
      if (room + x_stored_record_bits(target, true, records[k].length) < needed)
        continue;
      uint32_t owner, choices[2], crumbs[2];
      if (!x_backyard_to_front(target, path[i].bucket, records[k].crumb, &owner))
        return BCF_ERR_INTEGRITY;
      x_map_back(target, owner, choices, crumbs);
      unsigned other = 1u - (records[k].crumb & 1u);
      unsigned j = 0;
      while (j < end && path[j].bucket != choices[other])
        ++j;
      if (j == end)
        path[end++] = (struct step){choices[other], i, vx_widen_record(&records[k]),
                                   crumbs[other]};
    }
  }
  return BCF_ERR_FULL;
}

static bcf_err_t x_delta_capped(bcf_x_table_t *t, uint32_t f,
                                const vx_compact_record_t *extra, unsigned n);

static bcf_err_t x_merge_reassign(bcf_x_table_t *t, const bcf_x_decoded_t *item);

static bcf_err_t x_merge_insert(bcf_x_table_t *target,
                                const bcf_x_decoded_t *item) {
  bcf_err_t status = x_candidate_insert_decoded_exact(target, item);
  if (status != BCF_ERR_FULL)
    return status;
  X_RUN_ADD(x_blocked, 1);
  if (target->level) {
    vx_compact_record_t extra = {.minibucket = (uint8_t)item->minibucket,
        .low_remainder = (uint16_t)item->low_remainder,
        .length = (uint8_t)item->length, .extension = (uint8_t)item->extension};
    status = x_delta_capped(target, item->front_bucket, &extra, 1);
    if (status != BCF_ERR_FULL)
      return status;
  }
  status = x_merge_make_room(target, item);
  if (status == BCF_ERR_FULL && target->level)
    return x_merge_reassign(target, item);
  return status;
}

/* A completed prefix already orders the entire tail. Plan the two
 * physical writes before changing either bucket. On a blocked split,
 * leave the standard relocation and retry paths available. */
static bcf_err_t x_merge_seed_tail(bcf_x_table_t *t, uint32_t owner,
                                   const bcf_x_record_t *sorted,
                                   const bcf_x_direct_prefix_result_t *split,
                                   bool cloned, bool balance) {
  uint32_t bucket[2], code[2];
  x_map_back(t, owner, bucket, code);
  unsigned choices = 1u + (bucket[0] != bucket[1]);
  uint32_t used[2] = {0, 0}, count[2] = {0, 0};
  uint32_t budget = vx_usable_bits(&t->geometry);
  for (unsigned j = 0; j < choices; ++j)
    if (!x_vx_bucket_used_bits(x_back_const(t, bucket[j]), t, true,
                               used + j, count + j))
      return BCF_ERR_INTEGRITY;
  if (choices == 1)
    used[1] = budget;
  uint8_t side[BCF_X_DIRECT_PREFIX_MAX_INPUT];
  unsigned added[2] = {0}, load[2] = {0};
  for (unsigned i = 0; i < split->tail_count; ++i) {
    const bcf_x_record_t *r = &sorted[split->tail[i]];
    unsigned cost = x_stored_record_bits(t, true, r->length);
    /* In a dense tile, balancing only accumulated bucket loads can
     * concentrate all early spills on one side of a complete bipartite
     * graph. Split each owner's own charges first in the fused builder. */
    unsigned j = balance ? load[1] < load[0] : used[1] < used[0];
    if (used[j] + cost > budget) {
      j ^= 1;
      if (used[j] + cost > budget)
        return BCF_ERR_FULL;
    }
    load[j] += cost;
    used[j] += cost;
    ++added[j];
    side[i] = (uint8_t)j;
  }
  /* A clone may carry a large unrelated backlog. Splice new copies
   * into the packed images without unpacking that backlog. */
  if (cloned || split->tail_count == 1) {
    for (unsigned i = 0; i < split->tail_count; ++i) {
      unsigned j = side[i];
      bcf_x_record_t r = sorted[split->tail[i]];
      r.crumb = code[j];
      bcf_x_insert_result_t placed = vx_bucket_insert_impl(
          x_back(t, bucket[j]), &t->geometry, true, t->level, true,
          t->geometry.minibuckets + count[j], count[j], &r);
      if (!placed.inserted || placed.evicted)
        return BCF_ERR_INTEGRITY;
      ++count[j];
    }
    return BCF_OK;
  }
  for (unsigned j = 0; j < choices; ++j) {
    if (!added[j])
      continue;
    vx_compact_record_t rows[64];
    uint8_t *dst = x_back(t, bucket[j]);
    unsigned n = count[j], pos = n + added[j];
    if (pos > 64 || (n && !vx_decode_records(dst, &t->geometry, true, t->level, true,
          UINT32_MAX, t->geometry.minibuckets + n, n, rows, &n, NULL)))
      return BCF_ERR_INTEGRITY;
    for (unsigned i = split->tail_count; i; --i) {
      if (side[i - 1] != j)
        continue;
      const bcf_x_record_t *r = &sorted[split->tail[i - 1]];
      while (n && rows[n - 1].minibucket > r->minibucket)
        rows[--pos] = rows[--n];
      rows[--pos] = vx_narrow_record(r);
      rows[pos].crumb = (uint8_t)code[j];
    }
    if (!vx_encode_records_fitted(dst, &t->geometry, true, t->level,
                                  rows, count[j] + added[j]))
      return BCF_ERR_INTEGRITY;
  }
  return BCF_OK;
}

/* Only overflowing children need remainder order. Keep stable order within
 * equal keys so the width selector and subsequent replay see the original
 * left-before-right tie order. */
static bcf_err_t x_merge_overflow(bcf_x_table_t *target, uint32_t owner,
                                  vx_compact_record_t *records, uint32_t n,
                                  bool balance) {
  bcf_x_record_t sorted[BCF_X_DIRECT_PREFIX_MAX_INPUT];
  for (uint32_t i = 0; i < n; ++i) {
    const vx_compact_record_t r = records[i];
    uint32_t j = i;
    while (j && sorted[j - 1].minibucket == r.minibucket &&
           sorted[j - 1].low_remainder > r.low_remainder) {
      sorted[j] = sorted[j - 1];
      --j;
    }
    sorted[j] = (bcf_x_record_t){
        .minibucket = r.minibucket, .low_remainder = r.low_remainder,
        .extension = r.extension, .length = r.length};
  }
  bcf_x_direct_prefix_result_t split;
  if (!bcf_x_direct_prefix_select(target->geometry.minibuckets,
          target->geometry.base_remainder_bits, target->level,
          vx_usable_bits(&target->geometry), target->front_capacity,
          sorted, n, &split))
    return BCF_ERR_INTEGRITY;
  X_RUN_ADD(tail_records, split.tail_count);
  for (uint32_t i = 0; i < split.front_count; ++i)
    records[i] = vx_narrow_record(&sorted[split.front[i]]);
  if (!vx_encode_records_fitted(x_front(target, owner), &target->geometry,
                                false, target->level, records, split.front_count))
    return BCF_ERR_INTEGRITY;
  if (target->profile != BCF_X_PROFILE_52T)
    target->count += split.front_count;
  if (split.tail_count) {
    bcf_err_t status = x_merge_seed_tail(target, owner, sorted, &split, false, balance);
    if (status == BCF_OK && target->profile != BCF_X_PROFILE_52T)
      target->count += split.tail_count;
    if (status != BCF_ERR_FULL)
      return status;
  }
  for (uint32_t i = 0; i < split.tail_count; ++i) {
    const bcf_x_record_t *r = &sorted[split.tail[i]];
    bcf_x_decoded_t item = {
        .front_bucket = owner, .minibucket = r->minibucket,
        .low_remainder = r->low_remainder, .extension = r->extension,
        .length = r->length};
    bcf_err_t status = x_merge_insert(target, &item);
    if (status != BCF_OK)
      return status;
  }
  return BCF_OK;
}

/* Base records have no extension. On the first split each loses one
 * low bit and gains a zero length tag. The child totals therefore fix
 * every payload offset before any record is written. The extra bytes
 * keep a final unaligned 32-bit OR inside scratch even at exact fit. */
static void x_merge_pack_base(bcf_x_table_t *target, uint32_t first,
                              const vx_compact_record_t *input, uint32_t n,
                              uint8_t *offsets, uint32_t left, uint32_t width) {
  uint8_t image[2][68] = {{0}};
  const uint32_t M = target->geometry.minibuckets;
  const uint32_t starts[2] = {M + left * (1u + target->level),
                              M + (n - left) * (1u + target->level)};
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t run = input[i].minibucket;
    uint32_t side = run >= M;
    uint32_t slot = offsets[run]++ - side * left;
    uint32_t pos = run - side * M + slot;
    uint8_t *dst = image[side];
    dst[pos >> 3] |= (uint8_t)(1u << (pos & 7u));
    uint32_t bit = starts[side] + slot * width;
    uint8_t *payload = dst + (bit >> 3);
    x_store_le32(payload, x_load_le32(payload) |
                 ((uint32_t)input[i].low_remainder << (bit & 7u)));
  }
  memcpy(x_front(target, first), image[0], 64);
  if (target->level)
    memcpy(x_front(target, first + 1u), image[1], 64);
  if (target->profile != BCF_X_PROFILE_52T)
    target->count += n;
}

/* Each source run maps to one or two consecutive target runs. Bucket the
 * compact records by that ordinal, preserving source order within a run.
 * When a child fits, its entire front is the prefix, so no remainder
 * comparisons are needed. Source backyards replay after all fronts. */
static bcf_err_t x_merge_runs(bcf_x_table_t *target, uint32_t parent,
                              bool grow, vx_compact_record_t input[128],
                              uint32_t n) {
  vx_compact_record_t ordered[128];
  if (n == 0u)
    return BCF_OK;
  const uint32_t M = target->geometry.minibuckets;
  const uint32_t width = target->geometry.base_remainder_bits - target->level;
  const uint32_t mask = (1u << width) - 1u;
  const uint32_t fixed = 1u + vx_length_bits(target->level) + width;
  uint32_t bits[2] = {M, M};
  /* Two inputs of at most 64 records each. Even the one-past offset
   * fits in a byte, as does the largest ordinal (2 * 53 - 1). */
  uint8_t offsets[2 * BCF53_M] = {0};
  for (uint32_t i = 0; i < n; ++i) {
    const uint32_t run = ((uint32_t)input[i].minibucket << grow) +
                         (input[i].low_remainder >> width);
    input[i].low_remainder &= mask;
    input[i].minibucket = (uint8_t)run;
    ++offsets[run];
    bits[run >= M] += fixed + input[i].length;
  }
  uint32_t starts[3] = {0};
  const uint32_t children = 1u + grow;
  for (uint32_t child = 0; child < children; ++child) {
    uint32_t pos = starts[child];
    for (uint32_t m = child * M; m < (child + 1u) * M; ++m) {
      uint32_t size = offsets[m];
      offsets[m] = (uint8_t)pos;
      pos += size;
    }
    starts[child + 1u] = pos;
  }
  if (target->level == (uint32_t)grow &&
      bits[0] <= vx_usable_bits(&target->geometry) &&
      bits[1] <= vx_usable_bits(&target->geometry)) {
    X_RUN_ADD(packed_parents, 1);
    x_merge_pack_base(target, parent * children, input, n, offsets,
                      starts[1], width);
    return BCF_OK;
  }
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t run = input[i].minibucket;
    input[i].minibucket = (uint8_t)(run - (run >= M) * M);
    ordered[offsets[run]++] = input[i];
  }
  for (uint32_t child = 0; child < children; ++child) {
    uint32_t count = starts[child + 1u] - starts[child];
    if (!count)
      continue;
    uint32_t owner = parent * children + child;
    vx_compact_record_t *records = ordered + starts[child];
    if (bits[child] <= vx_usable_bits(&target->geometry)) {
      if (!vx_encode_records_fitted(x_front(target, owner), &target->geometry,
                                    false, target->level, records, count))
        return BCF_ERR_INTEGRITY;
      if (target->profile != BCF_X_PROFILE_52T)
        target->count += count;
    } else {
      bcf_err_t status = x_merge_overflow(target, owner, records, count, false);
      if (status != BCF_OK)
        return status;
    }
  }
  return BCF_OK;
}

/* Base buckets have no tag stream. Checking the unary extent and
 * the fixed record cost once covers every subsequent payload access.
 * Expanded buckets still require a check for each retained width. */
static bool x_merge_decode(const bcf_x_table_t *source, const uint8_t *bucket,
                           bool back, vx_compact_record_t records[64],
                           uint32_t *count) {
  const bcf_x_geometry_t *g = &source->geometry;
  if (source->level)
    return vx_decode_records(bucket, g, back, source->level, false, UINT32_MAX,
                             UINT32_MAX, 0u, records, count, NULL);
  uint32_t lengths, n;
  if (!vx_table_metadata_extent(bucket, g->minibuckets, &lengths, &n) ||
      lengths + n * (g->base_remainder_bits + (back ? 4u : 0u)) >
          vx_usable_bits(g))
    return false;
  return vx_decode_records(bucket, g, back, 0u, true, UINT32_MAX, lengths,
                           n, records, count, NULL);
}

#if defined(BCF_X_BMI2_DISPATCH) && defined(__SIZEOF_INT128__) && \
    !defined(DRAUGR_BCF_TEST_FORCE_NO_UINT128)
#define X_MERGE_PACK_BMI2 1
/* At level zero the payload starts immediately after the final unary
 * separator. Strip the payload before computing the occupied-run bitmap.
 * At most 51 records fit, so the low word always has a separator. */
typedef struct {
  __uint128_t header;
  uint32_t start, count;
} x_merge_stream_t;

/* Read up to 56 bits without crossing the end of the source bucket.
 * A zero-length slice may start at bit 512. Its caller masks every bit. */
static inline uint64_t x_merge_slice(const uint8_t *p, unsigned bit) {
  unsigned byte = bit / 8 < 56 ? bit / 8 : 56;
  return x_load_le64(p + byte) >> ((bit - byte * 8) & 63);
}

__attribute__((target("bmi2"))) static inline uint64_t
x_merge_marks(__uint128_t header) {
  uint64_t a = (uint64_t)header, b = (uint64_t)(header >> 64);
  uint64_t marks = _pext_u64(a << 1, ~a);
  /* If a is zero the bucket is empty (M < 64). Otherwise the
   * carry can mark the first high delimiter even when b is zero. */
  marks |= _pext_u64((b << 1) | (a >> 63), ~b) <<
           ((64u - (unsigned)__builtin_popcountll(a)) & 63u);
  return marks;
}

/* Level zero to one exchanges one remainder bit for a zero length tag.
 * This keeps the slot cost constant. A fitting pair needs no record array
 * and no tie selection. Full inputs may still own backyards, replayed later. */
__attribute__((target("bmi2"), always_inline)) static inline bool
x_merge_base_pair(const uint8_t *a, const uint8_t *b, uint8_t *dst,
                  unsigned M, unsigned bits, unsigned capacity, unsigned *n) {
  x_merge_stream_t s[2];
  unsigned left = 0;
  const unsigned width = bits - 1;
  for (unsigned k = 0; k < 2; ++k) {
    const uint8_t *p = k ? b : a;
    if (!vx_table_metadata_extent(p, M, &s[k].start, &s[k].count) ||
        s[k].count > capacity)
      return false;
    __uint128_t h = x_load_le64(p);
    if (bits == 8)
      h |= (__uint128_t)x_load_le64(p + 8) << 64;
    h &= (((__uint128_t)1 << s[k].start) - 1);
    s[k].header = h;
    unsigned m = M / 2;
    unsigned zeros = (unsigned)__builtin_popcountll(~(uint64_t)h);
    unsigned sep = bits == 16 || zeros >= m
        ? vx_select_set_bit_bmi2_trusted(~(uint64_t)h, m - 1)
        : 64 + vx_select_set_bit_bmi2_trusted(~(uint64_t)(h >> 64), m - 1 - zeros);
    unsigned before = sep + 1 - m;
    left += before;
    if (M & 1) {
      unsigned length = (unsigned)__builtin_ctzll(~(uint64_t)(h >> (before + m)));
      for (unsigned i = 0; i < length; ++i)
        left += 1 - ((x_merge_slice(p, s[k].start + (before + i) * bits) >> width) & 1);
    }
  }
  *n = s[0].count + s[1].count;
  if (left > capacity || *n - left > capacity)
    return false;
  unsigned starts[2] = {M + 2 * left, M + 2 * (*n - left)};
  uint8_t image[2][72] = {{0}};
  unsigned i = 0, j = 0;
  uint64_t runs;
  if (bits == 16) {
    uint64_t u = (uint64_t)s[0].header, v = (uint64_t)s[1].header;
    runs = _pext_u64(u << 1, ~u) | _pext_u64(v << 1, ~v);
  } else {
    runs = x_merge_marks(s[0].header) | x_merge_marks(s[1].header);
  }
  while (runs) {
    unsigned m = (unsigned)__builtin_ctzll(runs);
    uint64_t x = bits == 16 ? (uint64_t)s[0].header >> (i + m)
                            : (uint64_t)(s[0].header >> (i + m));
    uint64_t y = bits == 16 ? (uint64_t)s[1].header >> (j + m)
                            : (uint64_t)(s[1].header >> (j + m));
    unsigned na = (unsigned)__builtin_ctzll(~x), nb = (unsigned)__builtin_ctzll(~y);
    unsigned ma = (unsigned)__builtin_ctzll(~(x >> (na + 1)));
    unsigned mb = (unsigned)__builtin_ctzll(~(y >> (nb + 1)));
    runs &= runs - 1;
    /* If the pair is too large, keep the first run on the table path
     * when it fits alone. Only an odd middle run can span children. */
    unsigned pair = (na + ma + nb + mb <= 3) &
                    ((m + 1 < M / 2) | (m >= (M + 1) / 2));
    ma *= pair;
    mb *= pair;
    unsigned total = na + ma + nb + mb;
    if (__builtin_expect(total <= 3 && !(M % 2 && m == M / 2), 1)) {
      unsigned shift = (na + ma) * bits;
      uint64_t first = x_merge_slice(a, s[0].start + i * bits);
      uint64_t second = x_merge_slice(b, s[1].start + j * bits);
      uint64_t v = _bzhi_u64(_bzhi_u64(first, shift) | (second << shift), total * bits);
      unsigned routes = (unsigned)_pext_u64(v, bits == 8 ? 0x808080 : UINT64_C(0x800080008000));
      unsigned key = na | (ma << 2) | (nb << 4) | (mb << 6) | (routes << 8);
      unsigned entry = bcf_merge_blocks[key];
      unsigned side = m >= M / 2, slot = i + j - side * left;
      unsigned pos = 2 * m - side * M + slot;
      uint8_t *p = image[side] + pos / 8;
      x_store_le32(p, x_load_le32(p) | ((entry & 127u) << (pos % 8)));
      uint64_t payload = 0;
      for (unsigned t = 0; t < 3; ++t) {
        unsigned src = (entry >> (8 + 2 * t)) & 3u;
        payload |= _bzhi_u64(v >> (src * bits), width) << (width * t);
      }
      unsigned off = starts[side] + slot * width;
      p = image[side] + off / 8;
      x_store_le64(p, x_load_le64(p) | (_bzhi_u64(payload, width * total) << (off % 8)));
      i += na + ma;
      j += nb + mb;
      runs &= ~((uint64_t)pair << (m + 1));
      continue;
    }
    unsigned low = i + j, end = low + na + nb;
    for (unsigned k = 0; k < 2; ++k) {
      unsigned index = k ? j : i;
      for (unsigned t = 0; t < (k ? nb : na); ++t) {
        unsigned v = (unsigned)_bzhi_u64(x_merge_slice(k ? b : a,
            s[k].start + (index + t) * bits), bits);
        unsigned high = v >> width;
        end -= high;
        unsigned rank = high ? end : low;
        low += 1 - high;
        unsigned side = rank >= left, slot = rank - side * left;
        unsigned pos = 2 * m + high - side * M + slot;
        image[side][pos / 8] |= (uint8_t)(1u << (pos % 8));
        unsigned off = starts[side] + slot * width;
        uint8_t *p = image[side] + off / 8;
        x_store_le32(p, x_load_le32(p) | (_bzhi_u32(v, width) << (off % 8)));
      }
    }
    i += na;
    j += nb;
  }
  memcpy(dst, image[0], 64);
  memcpy(dst + 64, image[1], 64);
  return true;
}
__attribute__((target("bmi2"), noinline)) static bool
x_merge_split_pair(const uint8_t *a, const uint8_t *b, uint8_t *dst,
                   unsigned M, unsigned *n) {
  /* BCF36X needs only one word for all 36 separators and 28 slots.
   * The two byte profiles both fit 51 slots, including the TX lock. */
  return M == 36 ? x_merge_base_pair(a, b, dst, 36, 16, 28, n)
                 : x_merge_base_pair(a, b, dst, M, 8, 51, n);
}

/* At the same level each pair of input runs is a single output run.
 * Its payload is the concatenation of the two bit slices. */
__attribute__((target("bmi2"), noinline)) static bool
x_merge_same_pair(const uint8_t *a, const uint8_t *b, uint8_t *dst,
                  unsigned M, unsigned bits, unsigned capacity, unsigned *n) {
  unsigned start[2], na, nb;
  if (!vx_table_metadata_extent(a, M, start, &na) ||
      !vx_table_metadata_extent(b, M, start + 1, &nb) ||
      na + nb > capacity)
    return false;
  *n = na + nb;
  if (!na || !nb) {
    memcpy(dst, na ? a : b, 64);
    return true;
  }
  __uint128_t x = x_load_le64(a) | (__uint128_t)x_load_le64(a + 8) << 64;
  __uint128_t y = x_load_le64(b) | (__uint128_t)x_load_le64(b + 8) << 64;
  x &= ((__uint128_t)1 << start[0]) - 1;
  y &= ((__uint128_t)1 << start[1]) - 1;
  uint8_t image[72] = {0};
  uint64_t runs = x_merge_marks(x) | x_merge_marks(y);
  unsigned i = 0, j = 0;
  while (runs) {
    unsigned m = (unsigned)__builtin_ctzll(runs);
    runs &= runs - 1;
    unsigned u = (unsigned)__builtin_ctzll(~(uint64_t)(x >> (m + i)));
    unsigned v = (unsigned)__builtin_ctzll(~(uint64_t)(y >> (m + j)));
    unsigned pos = m + i + j;
    uint8_t *p = image + pos / 8;
    x_store_le64(p, x_load_le64(p) | (_bzhi_u64(UINT64_MAX, u + v) << (pos % 8)));
    unsigned off = M + *n + (i + j) * bits;
    p = image + off / 8;
    unsigned first = start[0] + i * bits, second = start[1] + j * bits;
    if (__builtin_expect((u + v) * bits <= 56, 1)) {
      uint64_t raw = _bzhi_u64(x_merge_slice(a, first), u * bits) |
                     (x_merge_slice(b, second) << (u * bits));
      x_store_le64(p, x_load_le64(p) | (_bzhi_u64(raw, (u + v) * bits) << (off % 8)));
    } else {
      for (unsigned k = 0; k < u + v; ++k) {
        uint64_t raw = k < u ? x_merge_slice(a, first + k * bits)
                             : x_merge_slice(b, second + (k - u) * bits);
        p = image + off / 8;
        x_store_le32(p, x_load_le32(p) | (_bzhi_u32((uint32_t)raw, bits) << (off % 8)));
        off += bits;
      }
    }
    i += u;
    j += v;
  }
  memcpy(dst, image, 64);
  return true;
}
#endif

static bcf_err_t x_merge_parent(const bcf_x_table_t *left,
                                const bcf_x_table_t *right,
                                bcf_x_table_t *target, uint32_t parent,
                                bool grow) {
#if defined(X_MERGE_PACK_BMI2)
  if (!left->level && vx_cpu_has_bmi2()) {
    unsigned n;
    const uint8_t *a = x_front_const(left, parent), *b = x_front_const(right, parent);
    uint8_t *out = x_front(target, parent << grow);
    if (grow ? x_merge_split_pair(a, b, out, left->geometry.minibuckets, &n)
             : x_merge_same_pair(a, b, out, left->geometry.minibuckets,
                                 left->geometry.base_remainder_bits,
                                 left->front_capacity, &n)) {
      X_RUN_ADD(packed_parents, 1);
      if (target->profile != BCF_X_PROFILE_52T)
        target->count += n;
      return BCF_OK;
    }
  }
#endif
  vx_compact_record_t input[128];
  uint32_t a, b;
  if (!x_merge_decode(left, x_front_const(left, parent), false, input, &a))
    return BCF_ERR_INTEGRITY;
  if (left == right) {
    b = a;
    memcpy(input + a, input, a * sizeof(*input));
  } else if (!x_merge_decode(right, x_front_const(right, parent), false,
                             input + a, &b)) {
    return BCF_ERR_INTEGRITY;
  }
  return x_merge_runs(target, parent, grow, input, a + b);
}

/* Scan physical buckets once per input. The first M unary bits are all
 * zero exactly when every run is empty. Preserve physical replay order. */
static bcf_err_t x_direct_replay_backyards(const bcf_x_table_t *source,
                                           bcf_x_table_t *target) {
  vx_compact_record_t records[64];
  for (uint32_t back = 0u; back < source->back_count; ++back) {
    uint32_t count = 0u;
    const uint8_t *bucket = x_back_const(source, back);
    X_RUN_ADD(source_back_visits, 1);
    if (!(x_load_le64(bucket) & low_mask(source->geometry.minibuckets)))
      continue;
    if (!x_merge_decode(source, bucket, true, records, &count))
      return BCF_ERR_INTEGRITY;
    X_RUN_ADD(source_back_scans, 1);
    X_RUN_ADD(source_back_decoded, count);
    for (uint32_t i = 0u; i < count; ++i) {
      uint32_t owner = 0u;
      if (!x_backyard_to_front(source, back, records[i].crumb, &owner))
        return BCF_ERR_INTEGRITY;
      bcf_x_decoded_t before = {
          .front_bucket = owner,
          .minibucket = records[i].minibucket,
          .low_remainder = records[i].low_remainder,
          .extension = records[i].extension,
          .length = records[i].length,
      };
      bcf_x_decoded_t after = before;
      if (!x_direct_growth_transform(source, target->level, &before, &after))
        return BCF_ERR_INTEGRITY;
      X_RUN_ADD(source_back_records, 1);
      bcf_err_t status = x_merge_insert(target, &after);
      if (status != BCF_OK)
        return status;
    }
  }
  return BCF_OK;
}

#if defined(X_MERGE_PACK_BMI2)
/* Insert only the delta slots into the old unary word. Between successive
 * insertions the base payload is a contiguous bit slice, even if a run
 * crosses the 64-bit header boundary. Both sources stay immutable. */
__attribute__((target("bmi2"))) static bool
x_delta_pack(const uint8_t *base, const uint8_t *delta, uint8_t *dst,
             unsigned M, unsigned bits, unsigned capacity, unsigned *added) {
  unsigned a, b, na, nb;
  if (!vx_table_metadata_extent(delta, M, &b, &nb) ||
      !vx_table_metadata_extent(base, M, &a, &na) || na + nb > capacity)
    return false;
  *added = nb;
  if (!na) {
    memcpy(dst, delta, 64);
    return true;
  }
  __uint128_t header = x_load_le64(base) | (__uint128_t)x_load_le64(base + 8) << 64;
  header &= ((__uint128_t)1 << a) - 1;
  uint64_t zeros = ~(uint64_t)header;
  unsigned first = (unsigned)__builtin_popcountll(zeros);
  uint64_t upper = ~(uint64_t)(header >> 64);
  if (nb == 1) {
    unsigned m = (unsigned)__builtin_ctzll(x_load_le64(delta));
    unsigned sep = m < first
        ? (unsigned)__builtin_ctzll(_pdep_u64(UINT64_C(1) << m, zeros))
        : 64u + (unsigned)__builtin_ctzll(_pdep_u64(UINT64_C(1) << (m - first), upper));
    unsigned pos = a + 1 + (sep - m) * bits;
    uint64_t payload = _bzhi_u64(x_merge_slice(delta, b), bits);
    /* Insert the unary bit and the payload simultaneously. Each word
     * selects an unchanged prefix, a one-bit shift and a full-slot shift. */
    uint64_t prev = 0;
    for (unsigned i = 0; i < 512; i += 64) {
      uint64_t v = x_load_le64(base + i / 8);
      uint64_t low = _bzhi_u64(UINT64_MAX, sep > i ? sep - i : 0);
      uint64_t mid = _bzhi_u64(UINT64_MAX, pos > i ? (pos - i < 64 ? pos - i : 64) : 0);
      unsigned end = pos + bits;
      uint64_t high = _bzhi_u64(UINT64_MAX, end > i ? (end - i < 64 ? end - i : 64) : 0);
      uint64_t w = (v & low) | (((v << 1) | (prev >> 63)) & mid & ~low) |
                   (((v << (1 + bits)) | (prev >> (63 - bits))) & ~high);
      x_store_le64(dst + i / 8, w);
      prev = v;
    }
    dst[sep / 8] |= (uint8_t)(1u << (sep % 8));
    unsigned byte = pos / 8 < 56 ? pos / 8 : 56;
    x_store_le64(dst + byte, x_load_le64(dst + byte) | (payload << (pos - byte * 8)));
    return true;
  }
  uint64_t lo = x_load_le64(delta), hi = x_load_le64(delta + 8);
  uint8_t image[72] = {0};
  unsigned from = a, off = a + nb;
  for (unsigned i = 0; i <= nb; ++i) {
    unsigned stop = a + na * bits;
    if (i < nb) {
      unsigned bit = lo ? (unsigned)__builtin_ctzll(lo)
                        : 64u + (unsigned)__builtin_ctzll(hi);
      if (lo) lo &= lo - 1;
      else hi &= hi - 1;
      unsigned m = bit - i;
      unsigned sep = m < first
          ? (unsigned)__builtin_ctzll(_pdep_u64(UINT64_C(1) << m, zeros))
          : 64u + (unsigned)__builtin_ctzll(_pdep_u64(UINT64_C(1) << (m - first), upper));
      stop = a + (sep - m) * bits;
      __uint128_t mark = (__uint128_t)1 << (sep + i);
      header = (header & (mark - 1)) | mark | ((header & ~(mark - 1)) << 1);
    }
    while (from < stop) {
      unsigned width = stop - from < 56 ? stop - from : 56;
      uint8_t *p = image + off / 8;
      uint64_t value = _bzhi_u64(x_merge_slice(base, from), width);
      x_store_le64(p, x_load_le64(p) | (value << (off % 8)));
      from += width;
      off += width;
    }
    if (i < nb) {
      uint8_t *p = image + off / 8;
      uint64_t value = _bzhi_u64(x_merge_slice(delta, b + i * bits), bits);
      x_store_le64(p, x_load_le64(p) | (value << (off % 8)));
      off += bits;
    }
  }
  x_store_le64(image, x_load_le64(image) | (uint64_t)header);
  x_store_le64(image + 8, x_load_le64(image + 8) | (uint64_t)(header >> 64));
  memcpy(dst, image, 64);
  return true;
}
#endif

static inline uint32_t x_merge_key(vx_compact_record_t r) {
  return ((uint32_t)r.minibucket << 16) | r.low_remainder;
}

static void x_merge_sort(vx_compact_record_t *rows, unsigned n) {
  for (unsigned i = 1; i < n; ++i) {
    vx_compact_record_t r = rows[i];
    unsigned j = i;
    while (j && x_merge_key(rows[j - 1]) > x_merge_key(r)) {
      rows[j] = rows[j - 1];
      --j;
    }
    rows[j] = r;
  }
}

#include "bcfx_merge_frontier.inc"

/* A front at the guaranteed count may have overflow. Never raise its
 * boundary without consulting that overflow. Reserve space for every
 * new spill before writing so a blocked owner can use ordinary insertion. */
static bcf_err_t x_delta_capped(bcf_x_table_t *t, uint32_t f,
                                const vx_compact_record_t *extra, unsigned n) {
  vx_compact_record_t rows[128], front[64];
  unsigned old;
  if (!x_merge_decode(t, x_front_const(t, f), false, rows, &old))
    return BCF_ERR_INTEGRITY;
  if (old + n <= t->front_capacity) {
    unsigned total = old + n, pos = total;
    for (unsigned i = n; i; --i) {
      while (old && rows[old - 1].minibucket > extra[i - 1].minibucket)
        rows[--pos] = rows[--old];
      rows[--pos] = extra[i - 1];
    }
    if (!vx_encode_records_fitted(x_front(t, f), &t->geometry, false, t->level,
                                  rows, total))
      return BCF_ERR_INTEGRITY;
    if (t->profile != BCF_X_PROFILE_52T)
      t->count += n;
    return BCF_OK;
  }
  uint32_t limit = UINT32_MAX;
  if (t->level && old >= t->front_capacity) {
    limit = 0;
    for (unsigned i = 0; i < old; ++i)
      if (x_merge_key(rows[i]) > limit)
        limit = x_merge_key(rows[i]);
  }
  memcpy(rows + old, extra, n * sizeof(*rows));
  unsigned count = old + n;
  x_merge_sort(rows, count);
  bcf_x_record_t sorted[128];
  bcf_x_direct_prefix_result_t split;
  if (!t->level) {
    split.front_count = count < t->front_capacity ? count : t->front_capacity;
    split.tail_count = count - split.front_count;
    for (unsigned i = split.front_count; i < count; ++i) {
      sorted[i] = vx_widen_record(&rows[i]);
      split.tail[i - split.front_count] = (uint8_t)i;
    }
  } else {
    unsigned eligible = count;
    while (eligible && x_merge_key(rows[eligible - 1]) > limit)
      --eligible;
    for (unsigned i = 0; i < count; ++i)
      sorted[i] = vx_widen_record(&rows[i]);
    if (!bcf_x_direct_prefix_select(t->geometry.minibuckets,
            t->geometry.base_remainder_bits, t->level, vx_usable_bits(&t->geometry),
            t->front_capacity, sorted, eligible, &split))
      return BCF_ERR_INTEGRITY;
    for (unsigned i = eligible; i < count; ++i)
      split.tail[split.tail_count++] = (uint8_t)i;
    for (unsigned i = 0; i < split.front_count; ++i)
      front[i] = rows[split.front[i]];
  }
  if (split.tail_count) {
    bcf_err_t status = x_merge_seed_tail(t, f, sorted, &split, true, false);
    if (status != BCF_OK)
      return status;
  }
  if (!vx_encode_records_fitted(x_front(t, f), &t->geometry, false, t->level,
                                t->level ? front : rows, split.front_count))
    return BCF_ERR_INTEGRITY;
  if (t->profile != BCF_X_PROFILE_52T)
    t->count += n;
  X_RUN_ADD(x_capped, 1);
  X_RUN_ADD(tail_records, split.tail_count);
  return BCF_OK;
}

/* Short runs favor the existing packed editor. Larger batches amortize
 * decoding the touched front. Replay incoming backyard copies separately
 * in physical order, including both CRUMBs of aliased buckets. */
static bcf_err_t x_merge_delta(const bcf_x_table_t *base,
                               const bcf_x_table_t *delta,
                               bcf_x_table_t *target) {
  X_RUN_ADD(cloned_bytes, ((uint64_t)base->front_count + base->back_count) * 64u);
  memcpy(target->front, base->front, (size_t)base->front_count * 64u);
  memcpy(target->back, base->back, (size_t)base->back_count * 64u);
  target->count = base->count;
  vx_compact_record_t records[64];
  for (uint32_t owner = 0; owner < delta->front_count; ++owner) {
    const uint8_t *bucket = x_front_const(delta, owner);
    if (!(x_load_le64(bucket) & low_mask(delta->geometry.minibuckets)))
      continue;
    X_RUN_ADD(delta_touched, 1);
#if defined(X_MERGE_PACK_BMI2)
    if (!target->level && vx_cpu_has_bmi2()) {
      unsigned added;
      if (x_delta_pack(x_front_const(base, owner), bucket, x_front(target, owner),
                       target->geometry.minibuckets, target->geometry.base_remainder_bits,
                       target->front_capacity, &added)) {
        if (target->profile != BCF_X_PROFILE_52T)
          target->count += added;
        X_RUN_ADD(delta_packed, 1);
        continue;
      }
    }
#endif
    uint32_t count;
    if (!x_merge_decode(delta, bucket, false, records, &count))
      return BCF_ERR_INTEGRITY;
    if (count >= (target->level ? 4u : 3u)) {
      bcf_err_t status = x_delta_capped(target, owner, records, count);
      if (status == BCF_OK)
        continue;
      if (status != BCF_ERR_FULL)
        return status;
    }
    for (uint32_t i = 0; i < count; ++i) {
      bcf_x_decoded_t item = {
          .front_bucket = owner, .minibucket = records[i].minibucket,
          .low_remainder = records[i].low_remainder,
          .extension = records[i].extension, .length = records[i].length};
      bcf_err_t status = x_merge_insert(target, &item);
      if (status != BCF_OK)
        return status;
    }
  }
  return x_direct_replay_backyards(delta, target);
}

static bcf_err_t x_direct_merge_fronts_impl(
    const bcf_x_table_t *left, const bcf_x_table_t *right,
    bcf_x_table_t *target, bool grow) {
  if (left == NULL || right == NULL || target == NULL ||
      target == left || target == right ||
      left->profile != right->profile || left->profile != target->profile ||
      left->base_front_count != right->base_front_count ||
      left->base_front_count != target->base_front_count ||
      left->level != right->level ||
      target->level != left->level + (grow ? 1u : 0u) ||
      left->front_count != right->front_count ||
      target->front_count != left->front_count * (grow ? 2u : 1u) ||
      bcf_x_table_count(target) != 0u)
    return BCF_ERR_INVALID_PARAM;
#ifdef DRAUGR_BCF_TESTING
  bcf_err_t injected = bcf_x_test_exchange_direct_merge_error(BCF_OK);
  if (injected != BCF_OK)
    return injected;
  /* Preserve the managed migration fault-injection contract: force the
   * optimized attempt to fall back so the requested replay ordinal remains
   * observable in the reference path. */
  if (g_bcf_x_test_generation_migrate_ordinal != 0u)
    return BCF_ERR_FULL;
#endif
  size_t expected = bcf_x_table_count(left);
  size_t right_count = bcf_x_table_count(right);
  if (right_count > SIZE_MAX - expected)
    return BCF_ERR_OVERFLOW;
  /* At level zero every slot has the same cost within its tier.
   * Avoid a futile relocation search when even all allocated buckets
   * together could not hold the two populations. */
  if (!target->level && expected + right_count >
          (uint64_t)target->front_count * target->front_capacity +
          (uint64_t)target->back_count * target->back_capacity)
    return BCF_ERR_FULL;
  const bool swap = expected < right_count;
  const size_t smaller = swap ? expected : right_count;
  const size_t larger = swap ? right_count : expected;
  if (!grow && larger && smaller <= larger / 8) {
    X_RUN_ADD(delta_attempts, 1);
    bcf_err_t attempt = x_merge_delta(swap ? right : left,
                                      swap ? left : right, target);
    if (attempt == BCF_OK) {
      if (bcf_x_table_count(target) != expected + right_count)
        return BCF_ERR_INTEGRITY;
#if !defined(NDEBUG)
      if (!bcf_x_table_validate(target))
        return BCF_ERR_INTEGRITY;
#endif
      return BCF_OK;
    }
    if (attempt != BCF_ERR_FULL)
      return attempt;
    X_RUN_ADD(delta_rebuilds, 1);
    memset(target->front, 0, (size_t)target->front_count * 64u);
    memset(target->back, 0, (size_t)target->back_count * 64u);
    target->count = 0;
  }
  expected += right_count;
  for (uint32_t front = 0u; front < left->front_count; ++front) {
    bcf_err_t result = x_merge_parent(left, right, target, front, grow);
    if (result != BCF_OK)
      return result;
  }
  bcf_err_t status = x_direct_replay_backyards(left, target);
  if (status == BCF_OK)
    status = x_direct_replay_backyards(right, target);
  if (status == BCF_OK && bcf_x_table_count(target) != expected)
    status = BCF_ERR_INTEGRITY;
#if !defined(NDEBUG)
  /* The builder establishes the partition; a full rescan is a debug audit. */
  if (status == BCF_OK && !bcf_x_table_validate(target))
    status = BCF_ERR_INTEGRITY;
#endif
  return status;
}

#undef X_RUN_ADD

bcf_err_t bcf_x_table_merge_direct(const bcf_x_table_t *left,
                                   const bcf_x_table_t *right,
                                   bcf_x_table_t *target) {
  if (left == NULL || right == NULL || target == NULL)
    return BCF_ERR_INVALID_PARAM;
  bool grow = target->level == left->level + 1u;
  if (!grow && target->level != left->level)
    return BCF_ERR_INVALID_PARAM;
  return x_direct_merge_fronts_impl(left, right, target, grow);
}

/* Sparse arbitrary-level source-front iterator for generalized merge. A
 * source front is decoded into bounded local scratch, then
 * emits only its nonempty destination groups.  Successive source fronts own
 * disjoint ordered destination ranges, so the full stream is monotone. */
typedef struct {
  const bcf_x_table_t *source;
  uint32_t target_level;
  uint32_t next_source_front;
  uint32_t count;
  uint32_t cursor;
  bcf_x_decoded_t records[64];
} x_sparse_front_iter_t;

typedef struct {
  uint32_t target_front;
  uint32_t count;
  bcf_x_decoded_t records[64];
} x_sparse_front_group_t;

static bool x_sparse_front_iter_next(x_sparse_front_iter_t *iter,
                                     x_sparse_front_group_t *out,
                                     bcf_err_t *error) {
  if (iter == NULL || out == NULL || error == NULL || iter->source == NULL) {
    if (error != NULL)
      *error = BCF_ERR_INVALID_PARAM;
    return false;
  }
  *error = BCF_OK;
  for (;;) {
    if (iter->cursor < iter->count) {
      const uint32_t begin = iter->cursor;
      const uint32_t target_front = iter->records[begin].front_bucket;
      uint32_t end = begin + 1u;
      while (end < iter->count &&
             iter->records[end].front_bucket == target_front)
        ++end;
      *out = (x_sparse_front_group_t){.target_front = target_front,
                                       .count = end - begin};
      memcpy(out->records, &iter->records[begin],
             (size_t)out->count * sizeof(*out->records));
      iter->cursor = end;
      return true;
    }
    if (iter->next_source_front >= iter->source->front_count)
      return false;
    vx_compact_record_t source_records[64];
    const bcf_x_table_t *source = iter->source;
    if (!x_merge_decode(source, x_front_const(source, iter->next_source_front),
                        false, source_records, &iter->count)) {
      *error = BCF_ERR_INTEGRITY;
      return false;
    }
    iter->cursor = 0u;
    /* Borrow all delta high bits in one step. A parent has at most eight
     * children, and each transformed ordinal fits in 32 bits. */
    const uint32_t delta = iter->target_level - source->level;
    const uint32_t width =
        source->geometry.base_remainder_bits - iter->target_level;
    const uint32_t M = source->geometry.minibuckets;
    for (uint32_t i = 0; i < iter->count; ++i) {
      const vx_compact_record_t r = source_records[i];
      uint32_t u = ((uint32_t)r.minibucket << delta) +
                   (r.low_remainder >> width);
      iter->records[i] = (bcf_x_decoded_t){
          .front_bucket = (iter->next_source_front << delta) + u / M,
          .minibucket = u % M, .low_remainder = r.low_remainder & ((1u << width) - 1u),
          .extension = r.extension, .length = r.length};
    }
    ++iter->next_source_front;
    x_direct_growth_sort(iter->records, iter->count);
  }
}

static bool x_sparse_target_compatible(const bcf_x_table_t *source,
                                       const bcf_x_table_t *target) {
  if (source == NULL || target == NULL || source->profile != target->profile ||
      source->base_front_count != target->base_front_count ||
      source->level > target->level ||
      target->level > source->geometry.maximum_x)
    return false;
  const uint32_t delta = target->level - source->level;
  return delta < 32u && source->front_count <= (UINT32_MAX >> delta) &&
         target->front_count == (source->front_count << delta);
}

/* Quiescent, equal-level sources. Borrow the final geometry's high bits
 * directly. Keep each occurrence's original extension and length. */
bcf_err_t bcf_x_table_merge_many(const bcf_x_table_t *const *inputs, unsigned n,
                                  bcf_x_table_t *out) {
  if (!inputs || n < 2 || n > 16 || !out || bcf_x_table_count(out))
    return BCF_ERR_INVALID_PARAM;
  for (unsigned j = 0; j < n; ++j)
    if (inputs[j] == out || !x_sparse_target_compatible(inputs[j], out) ||
        inputs[j]->level != inputs[0]->level)
      return BCF_ERR_INVALID_PARAM;
  unsigned delta = out->level - inputs[0]->level;
  unsigned width = out->geometry.base_remainder_bits - out->level;
  unsigned M = out->geometry.minibuckets;
  for (uint32_t p = 0; p < inputs[0]->front_count; ++p) {
    vx_compact_record_t rows[8][BCF_X_DIRECT_PREFIX_MAX_INPUT];
    unsigned count[8] = {0};
    for (unsigned j = 0; j < n; ++j) {
      const bcf_x_table_t *s = inputs[j];
      uint32_t back[2], codes[2];
      unsigned tiers = 1;
      for (unsigned tier = 0; tier < tiers; ++tier) {
        const uint8_t *src = tier ? x_back_const(s, back[tier - 1]) : x_front_const(s, p);
        vx_compact_record_t batch[64];
        unsigned size;
        if (!x_merge_decode(s, src, tier != 0, batch, &size))
          return BCF_ERR_INTEGRITY;
        if (!tier && size >= s->front_capacity) {
          x_map_back(s, p, back, codes);
          tiers = 2u + (back[0] != back[1]);
        }
        for (unsigned i = 0; i < size; ++i) {
          vx_compact_record_t r = batch[i];
          if (tier && (r.crumb != codes[r.crumb & 1] ||
                       back[r.crumb & 1] != back[tier - 1]))
            continue;
          unsigned u = ((unsigned)r.minibucket << delta) + (r.low_remainder >> width);
          unsigned child = M == 36 ? u / 36 : M == 53 ? u / 53 : u / 52;
          if (count[child] == BCF_X_DIRECT_PREFIX_MAX_INPUT)
            return BCF_ERR_FULL;
          r.crumb = 0;
          r.minibucket = (uint8_t)(u - child * M);
          r.low_remainder &= (1u << width) - 1;
          rows[child][count[child]++] = r;
        }
      }
    }
    for (unsigned c = 0; c < (1u << delta); ++c) {
      if (!count[c])
        continue;
      uint32_t owner = (p << delta) + c;
      unsigned copies = count[c], used = M + copies * x_stored_record_bits(out, false, 0);
      uint8_t offsets[BCF53_M] = {0};
      for (unsigned i = 0; i < copies; ++i) {
        ++offsets[rows[c][i].minibucket];
        used += rows[c][i].length;
      }
      unsigned next = 0;
      for (unsigned i = 0; i < M; ++i) {
        unsigned len = offsets[i];
        offsets[i] = (uint8_t)next;
        next += len;
      }
      if (!inputs[0]->level && used <= vx_usable_bits(&out->geometry)) {
        uint8_t image[68] = {0};
        unsigned start = M + copies * (1 + vx_length_bits(out->level));
        for (unsigned i = 0; i < copies; ++i) {
          vx_compact_record_t r = rows[c][i];
          unsigned slot = offsets[r.minibucket]++;
          unsigned pos = slot + r.minibucket;
          image[pos / 8] |= (uint8_t)(1u << (pos % 8));
          unsigned bit = start + slot * width;
          uint8_t *dst = image + bit / 8;
          x_store_le32(dst, x_load_le32(dst) | ((uint32_t)r.low_remainder << (bit % 8)));
        }
        memcpy(x_front(out, owner), image, 64);
        if (out->profile != BCF_X_PROFILE_52T)
          out->count += copies;
        continue;
      }
      vx_compact_record_t ordered[BCF_X_DIRECT_PREFIX_MAX_INPUT];
      for (unsigned i = 0; i < copies; ++i)
        ordered[offsets[rows[c][i].minibucket]++] = rows[c][i];
      if (used <= vx_usable_bits(&out->geometry)) {
        if (!vx_encode_records_fitted(x_front(out, owner), &out->geometry,
                                      false, out->level, ordered, copies))
          return BCF_ERR_INTEGRITY;
        if (out->profile != BCF_X_PROFILE_52T)
          out->count += copies;
        continue;
      }
      bcf_err_t status = x_merge_overflow(out, owner, ordered, copies, true);
      if (status != BCF_OK)
        return status;
    }
  }
  return BCF_OK;
}

static bcf_err_t x_sparse_target_front_empty(const bcf_x_table_t *target,
                                              uint32_t target_front) {
  if (target == NULL || target_front >= target->front_count)
    return BCF_ERR_INVALID_PARAM;
  bcf_x_record_t records[64];
  uint32_t count = 0u;
  if (!bcf_vx_bucket_enumerate(x_front_const(target, target_front),
                               &target->geometry, false, target->level,
                               records, 64u, &count))
    return BCF_ERR_INTEGRITY;
  return count == 0u ? BCF_OK : BCF_ERR_INTEGRITY;
}

static bcf_err_t x_sparse_seed_two(
    bcf_x_table_t *target, uint32_t target_front,
    const bcf_x_decoded_t left[64], uint32_t left_count,
    const bcf_x_decoded_t right[64], uint32_t right_count) {
  if (left_count > 64u || right_count > 64u)
    return BCF_ERR_INTEGRITY;
  vx_compact_record_t records[128];
  for (uint32_t i = 0; i < left_count + right_count; ++i) {
    const bcf_x_decoded_t *r = i < left_count ? &left[i] : &right[i - left_count];
    if (r->front_bucket != target_front)
      return BCF_ERR_INTEGRITY;
    records[i] = (vx_compact_record_t){
        .minibucket = (uint8_t)r->minibucket,
        .low_remainder = (uint16_t)r->low_remainder,
        .extension = (uint8_t)r->extension, .length = (uint8_t)r->length};
  }
  return x_merge_runs(target, target_front, false, records,
                      left_count + right_count);
}

/* Arbitrary compatible source levels and a common target. The management
 * policy keeps the smaller relation-specific X builder for its original
 * same/next-level cases and selects this sparse stream elsewhere. */
bcf_err_t bcf_x_table_merge_direct_sparse(const bcf_x_table_t *left,
                                          const bcf_x_table_t *right,
                                          bcf_x_table_t *target) {
  if (left == NULL || right == NULL || target == NULL || target == left ||
      target == right || !x_sparse_target_compatible(left, target) ||
      !x_sparse_target_compatible(right, target) ||
      bcf_x_table_count(target) != 0u)
    return BCF_ERR_INVALID_PARAM;
#ifdef DRAUGR_BCF_TESTING
  /* Share the one-shot direct-merge reject with the relation-specific path,
   * so its existing managed fallback test also covers sparse construction. */
  bcf_err_t injected = bcf_x_test_exchange_direct_merge_error(BCF_OK);
  if (injected != BCF_OK)
    return injected;
#endif
  size_t expected = bcf_x_table_count(left);
  const size_t right_count = bcf_x_table_count(right);
  if (right_count > SIZE_MAX - expected)
    return BCF_ERR_OVERFLOW;
  expected += right_count;
  x_sparse_front_iter_t left_iter = {.source = left,
                                      .target_level = target->level};
  x_sparse_front_iter_t right_iter = {.source = right,
                                       .target_level = target->level};
  x_sparse_front_group_t left_group = {0}, right_group = {0};
  bcf_err_t status = BCF_OK;
  bool have_left = x_sparse_front_iter_next(&left_iter, &left_group, &status);
  if (status != BCF_OK)
    return status;
  bool have_right =
      x_sparse_front_iter_next(&right_iter, &right_group, &status);
  if (status != BCF_OK)
    return status;
  while (have_left || have_right) {
    const bool only_left = have_left &&
        (!have_right || left_group.target_front < right_group.target_front);
    const bool only_right = have_right &&
        (!have_left || right_group.target_front < left_group.target_front);
    uint32_t target_front;
    if (only_left) {
      target_front = left_group.target_front;
      status = x_sparse_target_front_empty(target, target_front);
      if (status == BCF_OK)
        status = x_direct_growth_seed_front(target, target_front,
                                            left_group.records,
                                            left_group.count);
      if (status == BCF_OK)
        have_left =
            x_sparse_front_iter_next(&left_iter, &left_group, &status);
    } else if (only_right) {
      target_front = right_group.target_front;
      status = x_sparse_target_front_empty(target, target_front);
      if (status == BCF_OK)
        status = x_direct_growth_seed_front(target, target_front,
                                            right_group.records,
                                            right_group.count);
      if (status == BCF_OK)
        have_right =
            x_sparse_front_iter_next(&right_iter, &right_group, &status);
    } else {
      if (left_group.target_front != right_group.target_front)
        return BCF_ERR_INTEGRITY;
      target_front = left_group.target_front;
      status = x_sparse_target_front_empty(target, target_front);
      if (status == BCF_OK)
        status = x_sparse_seed_two(target, target_front, left_group.records,
                                   left_group.count, right_group.records,
                                   right_group.count);
      if (status == BCF_OK)
        have_left =
            x_sparse_front_iter_next(&left_iter, &left_group, &status);
      if (status == BCF_OK)
        have_right =
            x_sparse_front_iter_next(&right_iter, &right_group, &status);
    }
    if (status != BCF_OK)
      return status;
  }
  status = x_direct_replay_backyards(left, target);
  if (status == BCF_OK)
    status = x_direct_replay_backyards(right, target);
  if (status != BCF_OK)
    return status;
  return bcf_x_table_count(target) == expected ? BCF_OK : BCF_ERR_INTEGRITY;
}

static bool x_merge_record(uint64_t fingerprint, uint32_t record_length,
                           void *opaque) {
  x_merge_context_t *context = opaque;
#ifdef DRAUGR_BCF_TESTING
  bcf_err_t injected = g_bcf_x_test_force_merge_insert_error;
  g_bcf_x_test_force_merge_insert_error = BCF_OK;
  if (injected != BCF_OK) {
    context->error = injected;
    return false;
  }
#endif
  context->error =
      bcf_x_table_insert(context->destination, fingerprint, record_length);
  /* Enumeration supplies a table-owned canonical record to a destination
   * created from compatible geometry. A rejected derived record is an
   * integrity failure, never invalid public merge input. */
  if (context->error == BCF_ERR_INVALID_PARAM)
    context->error = BCF_ERR_INTEGRITY;
  return context->error == BCF_OK;
}

bcf_x_table_t *bcf_x_table_merge(const bcf_x_table_t *left,
                                 const bcf_x_table_t *right, bcf_err_t *error) {
  if (error != NULL)
    *error = BCF_ERR_INVALID_PARAM;
  if (left == NULL || right == NULL || left->profile != right->profile ||
      left->base_front_count != right->base_front_count ||
      left->level != right->level || left->level >= left->geometry.maximum_x)
    return NULL;

  const size_t left_count = bcf_x_table_count(left);
  const size_t right_count = bcf_x_table_count(right);
  /* A merged cardinality must remain representable before creating the
   * destination.  This is unreachable for normally constructible tables,
   * but keeps the transform's postcondition well-defined on every platform. */
  if (right_count > SIZE_MAX - left_count) {
    if (error != NULL)
      *error = BCF_ERR_INTEGRITY;
    return NULL;
  }
  const size_t expected_count = left_count + right_count;

  bcf_x_table_t *merged = bcf_x_table_create(
      left->profile, left->base_front_count, left->level + 1u);
  if (merged == NULL) {
    if (error != NULL)
      *error = BCF_ERR_ALLOC;
    return NULL;
  }
  /* Direct construction can exhaust a placement that replay can still
   * fill. Reuse the unpublished allocation for that independent attempt. */
#ifdef DRAUGR_BCF_TESTING
  if (g_bcf_x_test_force_merge_insert_error == BCF_OK)
#endif
  {
    bcf_err_t direct = bcf_x_table_merge_direct(left, right, merged);
    if (direct == BCF_OK) {
      if (error != NULL)
        *error = BCF_OK;
      return merged;
    }
    if (direct != BCF_ERR_FULL) {
      bcf_x_table_destroy(merged);
      if (error != NULL)
        *error = direct;
      return NULL;
    }
    memset(merged->front, 0, (size_t)merged->front_count * 64u);
    memset(merged->back, 0, (size_t)merged->back_count * 64u);
    merged->count = 0u;
  }
  x_merge_context_t context = {.destination = merged, .error = BCF_OK};
  bcf_err_t status = bcf_x_table_enumerate(left, x_merge_record, &context);
  if (status == BCF_OK)
    status = bcf_x_table_enumerate(right, x_merge_record, &context);
  if (status != BCF_OK) {
    bcf_x_table_destroy(merged);
    if (error != NULL)
      *error = context.error != BCF_OK ? context.error : status;
    return NULL;
  }
  /* Enumeration/reinsertion must preserve every copy from both inputs. */
  if (bcf_x_table_count(merged) != expected_count) {
    bcf_x_table_destroy(merged);
    if (error != NULL)
      *error = BCF_ERR_INTEGRITY;
    return NULL;
  }
  if (error != NULL)
    *error = BCF_OK;
  return merged;
}

size_t bcf_x_table_count(const bcf_x_table_t *table) {
  if (table == NULL)
    return 0u;
  if (table->profile == BCF_X_PROFILE_52T) {
    /* vx_table_metadata_extent reads only the unary metadata.  Because
     * BCF52TX count is quiescent-only, each bucket has a stable extent and
     * the sum is exact without decoding variable-width record payloads. */
    size_t count = 0u;
    for (uint32_t i = 0u; i < table->front_count; ++i) {
      uint32_t lengths = 0u, n = 0u;
      if (!vx_table_metadata_extent(x_front_const(table, i),
                                    table->geometry.minibuckets, &lengths,
                                    &n))
        return 0u;
      (void)lengths;
      count += n;
    }
    for (uint32_t i = 0u; i < table->back_count; ++i) {
      uint32_t lengths = 0u, n = 0u;
      if (!vx_table_metadata_extent(x_back_const(table, i),
                                    table->geometry.minibuckets, &lengths,
                                    &n))
        return 0u;
      (void)lengths;
      count += n;
    }
    return count;
  }
  return table->count;
}

size_t bcf_x_table_max_x_slot_capacity(const bcf_x_table_t *table) {
  if (table == NULL)
    return 0u;
  bcf_crumb_geometry_t crumb_geometry;
  if (!bcf_crumb_geometry_for_front_count(8u, table->front_count,
                                           &crumb_geometry))
    return 0u;
  /* CRUMB-addressable slots at the longest representable X. Shorter records
   * can fit beyond this normalization denominator; encoded widths and
   * placement determine admission for a particular workload. */
  return (size_t)table->front_count * table->front_capacity +
         crumb_geometry.addressable_back_buckets * table->back_capacity;
}

size_t bcf_x_table_logical_bytes(const bcf_x_table_t *table) {
  return table == NULL ? 0u
                       : ((size_t)table->front_count + table->back_count) * 64u;
}

size_t bcf_x_table_allocated_bytes(const bcf_x_table_t *table) {
  return table == NULL ? 0u : sizeof(*table) + bcf_x_table_logical_bytes(table);
}

bcf_err_t bcf_x_table_bit_usage(const bcf_x_table_t *table,
                                size_t *used_bits, size_t *available_bits) {
  if (table == NULL || used_bits == NULL || available_bits == NULL)
    return BCF_ERR_INVALID_PARAM;
  const size_t bucket_count = (size_t)table->front_count + table->back_count;
  const size_t usable = vx_usable_bits(&table->geometry);
  if (usable != 0u && bucket_count > SIZE_MAX / usable)
    return BCF_ERR_OVERFLOW;
  size_t used = 0u;
  for (uint32_t i = 0u; i < table->front_count; ++i) {
    uint32_t bucket_used = 0u, count = 0u;
    if (!x_vx_bucket_used_bits(x_front_const(table, i), table, false,
                               &bucket_used, &count) ||
        used > SIZE_MAX - bucket_used)
      return BCF_ERR_INTEGRITY;
    used += bucket_used;
  }
  for (uint32_t i = 0u; i < table->back_count; ++i) {
    uint32_t bucket_used = 0u, count = 0u;
    if (!x_vx_bucket_used_bits(x_back_const(table, i), table, true,
                               &bucket_used, &count) ||
        used > SIZE_MAX - bucket_used)
      return BCF_ERR_INTEGRITY;
    used += bucket_used;
  }
  *used_bits = used;
  *available_bits = bucket_count * usable;
  return BCF_OK;
}

uint32_t bcf_x_table_expansion_level(const bcf_x_table_t *table) {
  return table == NULL ? 0u : table->level;
}

/* Validate the variable-X counterpart of the front-prefix invariant.  Packed
 * bucket enumeration establishes each record's canonical tag/width validity.
 * Ordering remains lexicographic in (mini-bucket, low remainder): retained-X
 * bits extend matching semantics, not the front-prefix order. Thus every
 * CRUMB-owned backyard record must belong to a front at or above the
 * guaranteed-fit threshold and compare no earlier than that front's decoded
 * maximum pair. */
/* Keep complete checked decoding in its six-byte representation instead of
 * widening three scratch arrays to public records. Twenty paired A720
 * scalar/NEON common-prefix managed-insert streams, stopped at first FULL,
 * saved 0.2--0.8% with the bounded front reader above. The outlined prefix
 * frame fell from 2720 to 912 bytes. This is whole-stream evidence, not an
 * exclusive validation timing. Preserve the original outlined boundary,
 * every checked tag/extent/owner/frontier test and the public enumeration API. */
__attribute__((noinline)) static bool
x_table_validate_front_prefix(const bcf_x_table_t *table, size_t *out_count) {
  size_t count = 0u;
  vx_compact_record_t records[64];
  for (uint32_t i = 0u; i < table->front_count; i++) {
    if (table->geometry.concurrent &&
        (__atomic_load_n(x_front_const(table, i) + 63u, __ATOMIC_RELAXED) &
         BCF_X_LOCK_MASK) != 0u)
      return false;
    uint32_t n = 0u;
    if (!vx_decode_records(x_front_const(table, i), &table->geometry, false,
                           table->level, false, UINT32_MAX, UINT32_MAX, 0u,
                           records, &n, NULL))
      return false;
    count += n;
  }
  for (uint32_t i = 0u; i < table->back_count; i++) {
    if (table->geometry.concurrent &&
        (__atomic_load_n(x_back_const(table, i) + 63u, __ATOMIC_RELAXED) &
         BCF_X_LOCK_MASK) != 0u)
      return false;
    uint32_t n = 0u;
    if (!vx_decode_records(x_back_const(table, i), &table->geometry, true,
                           table->level, false, UINT32_MAX, UINT32_MAX, 0u,
                           records, &n, NULL))
      return false;
    count += n;
    for (uint32_t record_index = 0u; record_index < n; record_index++) {
      uint32_t owner;
      if (!x_backyard_to_front(table, i, records[record_index].crumb,
                               &owner))
        return false;
      vx_compact_record_t front_records[64];
      uint32_t front_n = 0u;
      if (!vx_decode_records(x_front_const(table, owner), &table->geometry,
                             false, table->level, false, UINT32_MAX, UINT32_MAX,
                             0u, front_records, &front_n, NULL))
        return false;
      if (front_n < table->front_capacity)
        return false;
      vx_compact_record_t maximum = front_records[0];
      for (uint32_t j = 1u; j < front_n; j++)
        if (maximum.minibucket < front_records[j].minibucket ||
            (maximum.minibucket == front_records[j].minibucket &&
             maximum.low_remainder < front_records[j].low_remainder))
          maximum = front_records[j];
      if (records[record_index].minibucket < maximum.minibucket ||
          (records[record_index].minibucket == maximum.minibucket &&
           records[record_index].low_remainder < maximum.low_remainder))
        return false;
    }
  }
  *out_count = count;
  return true;
}

bool bcf_x_table_validate(const bcf_x_table_t *table) {
  if (table == NULL)
    return false;
  bool production_layout = true;
#ifdef DRAUGR_BCF_TESTING
  production_layout = table->geometry.usable_bits_override == 0u;
#endif
  x_table_dimensions_t expected;
  if (!x_table_dimensions(table->profile, table->base_front_count,
                          table->level, SIZE_MAX, &expected) ||
      table->front_count != expected.front_count ||
      table->back_count != expected.back_count ||
      table->back_scale != expected.back_scale ||
      (production_layout &&
       (table->front_capacity != expected.layout.front_capacity ||
        table->back_capacity != expected.layout.back_capacity)))
    return false;

  size_t count = 0u;
  if (!x_table_validate_front_prefix(table, &count))
    return false;
  return table->profile == BCF_X_PROFILE_52T || count == table->count;
}

/* Public dynamic-X adapters. They intentionally share the translation unit
 * with the packed variable-width core so optimized builds see through the
 * wrapper without runtime variant dispatch. */

typedef struct {
  uint64_t *counts;
  bool invalid_length;
} x_retained_x_histogram_context_t;

static bool x_count_retained_x(uint64_t fingerprint, uint32_t retained_x,
                               void *opaque) {
  (void)fingerprint;
  x_retained_x_histogram_context_t *context = opaque;
  if (retained_x > 3u)
    context->invalid_length = true;
  else
    context->counts[retained_x]++;
  return true;
}

static bcf_err_t x_table_retained_x_histogram(const bcf_x_table_t *table,
                                               uint64_t counts[4]) {
  if (table == NULL || counts == NULL)
    return BCF_ERR_INVALID_PARAM;
  memset(counts, 0, 4u * sizeof(*counts));
  x_retained_x_histogram_context_t context = {.counts = counts,
                                              .invalid_length = false};
  bcf_err_t status =
      bcf_x_table_enumerate(table, x_count_retained_x, &context);
  return status == BCF_OK && context.invalid_length ? BCF_ERR_INTEGRITY
                                                     : status;
}

/* Batch queries decode and prefetch the front cache lines before issuing the
 * individual queries. The bounded decoded array avoids recomputing each key's
 * canonical decomposition after its prefetch. An AArch64 screen of a decoded
 * ring with distances 2, 4, 8, 12, and 16 had no cross-core winner: all five
 * regressed on Cortex-A520 batch-64 medians. Keep whole-batch prefetching. */
static bool x_table_batch_decode(const bcf_x_table_t *table,
                                 const uint64_t *keys, size_t count,
                                 bcf_x_decoded_t decoded[64]) {
  if (table == NULL || keys == NULL || count == 0u || count > 64u)
    return false;
  for (size_t i = 0u; i < count; ++i) {
    if (!x_table_decode_full(table, keys[i], &decoded[i]))
      return false;
    __builtin_prefetch(x_front_const(table, decoded[i].front_bucket), 0, 3);
  }
  return true;
}

/* Called only from the coordinator's validated 36X branch. Reuse the
 * qualified point formula without charging a second profile selector to
 * 53X/TX. Twenty fresh paired Zen 5 trials saved about 5--6% complete L3
 * batch-64 query cycles and 6--8% instructions. L0 keeps its decoder; one
 * batch-64 guard measured about 2% more cycles with only 0.03% more
 * instructions. Outlining restored the coordinator's smaller frame but
 * offered no clear batch gain and added about 4% batch-1 instructions.
 * Keep this inline producer, decoded array, whole-batch prefetching,
 * admission and per-key query semantics. */
static bool x_table_batch_decode_36(const bcf_x_table_t *table,
                                   const uint64_t *keys, size_t count,
                                   bcf_x_decoded_t decoded[64]) {
  if (table->level == 0u)
    return x_table_batch_decode(table, keys, count, decoded);
  if (keys == NULL || count == 0u || count > 64u)
    return false;
  for (size_t i = 0u; i < count; ++i) {
    x_table_decode_known_direct_expanded(table, keys[i], table->level,
                                        36u, 16u, &decoded[i]);
    __builtin_prefetch(x_front_const(table, decoded[i].front_bucket), 0, 3);
  }
  return true;
}

uint64_t bcf_x_table_batch_lookup_unlocked(
    const bcf_x_table_t *table, const uint64_t *keys, size_t count) {
  bcf_x_decoded_t decoded[64];
  if (table == NULL || (table->profile != BCF_X_PROFILE_53 &&
                        table->profile != BCF_X_PROFILE_36))
    return 0u;
  uint64_t result = 0u;
  if (table->profile == BCF_X_PROFILE_36) {
    if (!x_table_batch_decode_36(table, keys, count, decoded))
      return 0u;
    for (size_t i = 0u; i < count; ++i)
      if (x_table_lookup_single_threaded_decoded(table, &decoded[i], true))
        result |= UINT64_C(1) << i;
  } else {
    if (!x_table_batch_decode(table, keys, count, decoded))
      return 0u;
    for (size_t i = 0u; i < count; ++i)
      if (x_table_lookup_single_threaded_decoded(table, &decoded[i], false))
        result |= UINT64_C(1) << i;
  }
  return result;
}

/* BCF52TX acquires one or more embedded bucket locks per key, so its batch
 * query requires writable table storage even though it does not alter filter
 * membership. Each iteration retains the point-query linearization point. */
uint64_t bcf_x_table_batch_lookup_52t(bcf_x_table_t *table,
                                         const uint64_t *keys, size_t count) {
  bcf_x_decoded_t decoded[64];
  if (table == NULL || table->profile != BCF_X_PROFILE_52T ||
      !x_table_batch_decode(table, keys, count, decoded))
    return 0u;
  uint64_t result = 0u;
  for (size_t i = 0u; i < count; ++i)
    if (x_table_lookup_52t_decoded(table, &decoded[i]))
      result |= UINT64_C(1) << i;
  return result;
}

static inline bcf_gate_t *bcf53x_gate(const struct bcf53x_t *f) {
  (void)f;
  return NULL;
}
static inline bcf_gate_t *bcf36x_gate(const struct bcf36x_t *f) {
  (void)f;
  return NULL;
}
static inline bcf_gate_t *bcf52tx_gate(struct bcf52tx_t *f) { return &f->gate; }
static bcf_gate_t *bcf52tx_gate_from_handle(void *handle) {
  return bcf52tx_gate(handle);
}

static inline bool x_release_attempt_lease(bcf_err_t status) {
#if defined(DRAUGR_BCF_TESTING) && defined(BCF_MUTATE_GROW_HOLD_LEASE)
  /* Mutation control: public growth may acquire writer serialization only
   * after the current point-operation lease has been released. */
  return status != BCF_ERR_FULL;
#else
  (void)status;
  return true;
#endif
}

static void x_exclusive_enter(bcf_gate_t *gate) {
  if (gate != NULL) {
    bcf_gate_writer_lock(gate);
    bcf_gate_close_and_drain(gate);
  }
}
static void x_exclusive_leave(bcf_gate_t *gate) {
  if (gate != NULL) {
    bcf_gate_reopen(gate);
    bcf_gate_writer_unlock(gate);
  }
}

#define X_DESCRIPTOR(prefix, id_, profile_, gate_accessor_)                 \
  static const bcf_x_descriptor_t prefix##_descriptor = {(id_), (profile_), \
      sizeof(struct prefix##_t), _Alignof(struct prefix##_t),               \
      (gate_accessor_)}
X_DESCRIPTOR(bcf53x, BCF_PROFILE_53X, BCF_X_PROFILE_53, NULL);
X_DESCRIPTOR(bcf36x, BCF_PROFILE_36X, BCF_X_PROFILE_36, NULL);
X_DESCRIPTOR(bcf52tx, BCF_PROFILE_52TX, BCF_X_PROFILE_52T,
             bcf52tx_gate_from_handle);
#undef X_DESCRIPTOR

/* Coalesce only a contiguous, certified prefix. Every scalar insertion
 * would append to its mini-bucket at full width without raising an existing
 * overflow cutoff. Stable scatter preserves that order and all old tags. */
static size_t x_batch_fit_owner(bcf_x_table_t *t, const uint64_t *keys,
                                size_t count, uint32_t owner) {
  const bcf_x_geometry_t *g = &t->geometry;
  uint8_t *front = x_front(t, owner);
  vx_compact_record_t records[64], sorted[64] = {0};
  uint32_t n, used;
  if (!vx_decode_records(front, g, false, t->level, true, UINT32_MAX,
                         UINT32_MAX, 0u, records, &n, &used))
    return 0u;
  const uint32_t room = (vx_usable_bits(g) - used) /
                        x_stored_record_bits(t, false, t->level);
  if (room < 8u)
    return 0u;
  bcf_x_record_t maximum = {0};
  if (n >= t->front_capacity) {
    for (uint32_t j = 0u; j < n; ++j) {
      bcf_x_record_t r = vx_widen_record(&records[j]);
      if (x_pair_less(&maximum, &r))
        maximum = r;
    }
  }
  uint32_t added = 0u;
  while (added < count && added < room) {
    bcf_x_decoded_t d;
    x_table_decode_full_known(t, keys[added], g->minibuckets,
                              g->base_remainder_bits, &d);
    if (d.front_bucket != owner)
      break;
    bcf_x_record_t r = {.minibucket = d.minibucket,
                        .low_remainder = d.low_remainder,
                        .length = d.length, .extension = d.extension};
    if (n >= t->front_capacity && x_pair_less(&maximum, &r))
      break;
    records[n + added++] = vx_narrow_record(&r);
  }
  if (added < 8u)
    return 0u;
  uint8_t offsets[54] = {0};
  for (uint32_t i = 0; i < n + added; ++i)
    ++offsets[records[i].minibucket + 1u];
  for (uint32_t i = 1; i < g->minibuckets; ++i)
    offsets[i] += offsets[i - 1u];
  for (uint32_t i = 0; i < n + added; ++i)
    sorted[offsets[records[i].minibucket]++] = records[i];
  _Alignas(64) uint8_t image[64] = {0};
  vx_encode_records_zeroed_fitted(image, g, false, t->level, sorted, n + added);
  x_commit_bucket(t, front, image);
  if (!g->concurrent)
    t->count += added;
  return added;
}

static size_t x_batch_try_group(bcf_x_state_t *state, bcf_gate_t *gate,
                                const uint64_t *keys, size_t count) {
  uint32_t lease = gate ? bcf_gate_enter(gate) : 0u;
  bcf_x_table_t *t = state->table;
  const bcf_x_geometry_t *g = &t->geometry;
  bcf_x_decoded_t first, last;
  x_table_decode_full_known(t, keys[0], g->minibuckets, g->base_remainder_bits,
                            &first);
  x_table_decode_full_known(t, keys[7], g->minibuckets, g->base_remainder_bits,
                            &last);
  size_t added = 0u;
  if (first.front_bucket == last.front_bucket) {
    uint8_t *front = x_front(t, first.front_bucket);
    if (gate)
      x_lock_bucket(front);
    added = x_batch_fit_owner(t, keys, count, first.front_bucket);
    if (gate)
      x_unlock_bucket(front);
  }
  if (gate)
    bcf_gate_leave(gate, lease);
  return added;
}

/* Keep lookahead under the current lease. A subsequent insert may
 * replace the table, so compute the actual route again when its turn comes. */
static inline void x_prefetch_insert(const bcf_x_table_t *t, uint64_t key) {
  const bcf_x_geometry_t *g = &t->geometry;
  uint64_t q, unused;
  x_divmod_minibuckets(key >> (g->base_remainder_bits - t->level),
                       g->minibuckets, &q, &unused);
  uint32_t n = t->front_count;
  uint32_t owner = (n & (n - 1u)) == 0u ? q & (n - 1u) : q % n;
  __builtin_prefetch(x_front_const(t, owner), 1, 3);
}

/* Issue hints in bounded groups. Only addresses are computed under
 * this lease. Each insertion independently acquires the current generation,
 * including after growth or a concurrent publication. */
static inline void x_prefetch_group(bcf_x_state_t *state, bcf_gate_t *gate,
                                    const uint64_t *keys, size_t remaining) {
  uint32_t lease = gate == NULL ? 0u : bcf_gate_enter(gate);
  const bcf_x_table_t *t = state->table;
  if (t->front_count >= (1u << 19)) {
    size_t n = remaining < 16u ? remaining : 16u;
    for (size_t j = 0u; j < n; ++j)
      x_prefetch_insert(t, keys[j]);
  }
  if (gate != NULL)
    bcf_gate_leave(gate, lease);
}

#define X_BATCH_INSERT(prefix)                                         \
  bcf_batch_result_t prefix##_batch_insert(                            \
      struct prefix##_t *f, const uint64_t *keys, size_t count) {      \
    bcf_batch_result_t result = {0u, BCF_OK};                          \
    if (f == NULL || (count != 0u && keys == NULL)) {                  \
      result.error = BCF_ERR_INVALID_PARAM;                            \
      return result;                                                   \
    }                                                                  \
    while (count - result.completed >= 8u && BCF_X_FAST_MUTATION_ENABLED()) {\
      size_t n = x_batch_try_group(&f->state, prefix##_gate(f),         \
                                   keys + result.completed,             \
                                   count - result.completed);           \
      if (n == 0u)                                                      \
        break;                                                          \
      result.completed += n;                                            \
    }                                                                   \
    for (; result.completed < count; ++result.completed) {              \
      if ((result.completed & 15u) == 0u && count - result.completed >= 4u)\
        x_prefetch_group(&f->state, prefix##_gate(f),                  \
                         keys + result.completed, count - result.completed);\
      result.error = prefix##_insert(f, keys[result.completed], NULL);  \
      if (result.error != BCF_OK)                                       \
        break;                                                          \
    }                                                                   \
    return result;                                                     \
  }

#define X_BATCH_DELETE(prefix)                                    \
  bcf_batch_result_t prefix##_batch_delete(                       \
      struct prefix##_t *f, const uint64_t *keys, size_t count) { \
    bcf_batch_result_t result = {0u, BCF_OK};                     \
    if (f == NULL || (count != 0u && keys == NULL)) {             \
      result.error = BCF_ERR_INVALID_PARAM;                       \
      return result;                                              \
    }                                                             \
    for (; result.completed < count; ++result.completed) {        \
      result.error = prefix##_delete(f, keys[result.completed]);  \
      if (result.error != BCF_OK)                                 \
        break;                                                    \
    }                                                             \
    return result;                                                \
  }

#define X_SIZE_METRIC(prefix, qualifier_, name_, expression_, drain_) \
  size_t prefix##_##name_(qualifier_ struct prefix##_t *f) {          \
    if (f == NULL)                                                    \
      return 0u;                                                      \
    bcf_gate_t *gate = prefix##_gate(f);                              \
    if (gate != NULL) {                                               \
      bcf_gate_writer_lock(gate);                                     \
      if (drain_)                                                     \
        bcf_gate_close_and_drain(gate);                               \
    }                                                                 \
    size_t value = (expression_);                                     \
    if (gate != NULL) {                                               \
      if (drain_)                                                     \
        bcf_gate_reopen(gate);                                        \
      bcf_gate_writer_unlock(gate);                                   \
    }                                                                 \
    return value;                                                     \
  }

static inline void x_insert_info_clear(bcf_x_insert_info_t *info) {
  if (info != NULL)
    *info = (bcf_x_insert_info_t){0};
}

static inline void x_insert_info_commit(bcf_x_insert_info_t *info,
                                        uint32_t retained_x,
                                        uint32_t preferred_x) {
  if (info != NULL) {
    info->retained_x = retained_x;
    info->preferred_x = preferred_x;
    info->fell_back = retained_x < preferred_x;
  }
}

#define DEFINE_PUBLIC_X_VARIANT(                                               \
    prefix, insert_, lookup_, batch_lookup_, delete_, qualifier_)              \
  bcf_err_t prefix##_plan(const bcf_options_t *options, bcf_plan_t *out) {     \
    return bcf_policy_plan(                                                    \
        prefix##_descriptor.profile, options, sizeof(struct prefix##_t), out); \
  }                                                                            \
  struct prefix##_t *prefix##_create(                                          \
      const bcf_options_t *options, bcf_err_t *error) {                        \
    return bcf_x_managed_create(&prefix##_descriptor, options, 0u, error);     \
  }                                                                            \
  void prefix##_destroy(struct prefix##_t *f) {                                \
    if (f != NULL)                                                             \
      bcf_x_managed_destroy(&f->state, prefix##_gate(f));                      \
  }                                                                            \
  bcf_err_t prefix##_reset(struct prefix##_t *f) {                             \
    if (f == NULL)                                                             \
      return BCF_ERR_INVALID_PARAM;                                            \
    bcf_gate_t *gate = prefix##_gate(f);                                       \
    x_exclusive_enter(gate);                                                   \
    bcf_err_t error = bcf_x_table_reset(f->state.table);                       \
    x_exclusive_leave(gate);                                                   \
    return error;                                                              \
  }                                                                            \
  bcf_err_t prefix##_insert(                                                   \
      struct prefix##_t *f, uint64_t key, bcf_x_insert_info_t *info) {         \
    x_insert_info_clear(info);                                                 \
    if (f == NULL)                                                             \
      return BCF_ERR_INVALID_PARAM;                                            \
    bcf_gate_t *gate = prefix##_gate(f);                                       \
    uint32_t lease = gate == NULL ? 0u : bcf_gate_enter(gate);                 \
    uint32_t retained_x = 0u, preferred_x = 0u;                                \
    uint32_t *retained_out = info == NULL ? NULL : &retained_x;                \
    bcf_err_t status = insert_(f->state.table, key, retained_out);             \
    if (status == BCF_OK && info != NULL)                                      \
      preferred_x = f->state.table->level;                                     \
    if (gate != NULL && x_release_attempt_lease(status))                       \
      bcf_gate_leave(gate, lease);                                             \
    if (status != BCF_ERR_FULL) {                                              \
      if (status == BCF_OK)                                                    \
        x_insert_info_commit(info, retained_x, preferred_x);                   \
      return status;                                                           \
    }                                                                          \
    bcf_x_pending_t pending = {BCF_X_PENDING_RAW, key, 0u};                    \
    status = bcf_x_managed_grow(&f->state, gate, insert_, &pending,            \
        retained_out, info == NULL ? NULL : &preferred_x);                     \
    if (status == BCF_OK)                                                      \
      x_insert_info_commit(info, retained_x, preferred_x);                     \
    return status;                                                             \
  }                                                                            \
  bcf_err_t prefix##_reinsert(                                                 \
      struct prefix##_t *f, uint64_t canonical, uint32_t retained_x) {         \
    if (f == NULL ||                                                           \
        !bcf_x_replay_valid(prefix##_descriptor.x_profile,                     \
            (uint32_t)f->state.policy.options.initial_front_buckets,           \
            canonical, retained_x))                                            \
      return BCF_ERR_INVALID_PARAM;                                            \
    bcf_gate_t *gate = prefix##_gate(f);                                       \
    uint32_t lease = gate == NULL ? 0u : bcf_gate_enter(gate);                 \
    bcf_err_t status =                                                         \
        bcf_x_table_replay(f->state.table, canonical, retained_x);             \
    if (gate != NULL && x_release_attempt_lease(status))                       \
      bcf_gate_leave(gate, lease);                                             \
    if (status != BCF_ERR_FULL)                                                \
      return status;                                                           \
    bcf_x_pending_t pending = {BCF_X_PENDING_REPLAY, canonical, retained_x};   \
    return bcf_x_managed_grow(&f->state, gate, insert_, &pending, NULL, NULL); \
  }                                                                            \
  bool prefix##_lookup(qualifier_ struct prefix##_t *f, uint64_t key) {        \
    if (f == NULL)                                                             \
      return false;                                                            \
    bcf_gate_t *gate = prefix##_gate(f);                                       \
    uint32_t lease = gate == NULL ? 0u : bcf_gate_enter(gate);                 \
    bool found = lookup_(f->state.table, key);                                 \
    if (gate != NULL)                                                          \
      bcf_gate_leave(gate, lease);                                             \
    return found;                                                              \
  }                                                                            \
  bcf_err_t prefix##_delete(struct prefix##_t *f, uint64_t key) {              \
    if (f == NULL)                                                             \
      return BCF_ERR_INVALID_PARAM;                                            \
    bcf_gate_t *gate = prefix##_gate(f);                                       \
    uint32_t lease = gate == NULL ? 0u : bcf_gate_enter(gate);                 \
    bcf_err_t status = delete_(f->state.table, key);                           \
    if (gate != NULL)                                                          \
      bcf_gate_leave(gate, lease);                                             \
    return status;                                                             \
  }                                                                            \
  uint64_t prefix##_batch_query(                                               \
      qualifier_ struct prefix##_t *f, const uint64_t *keys, size_t count) {   \
    if (f == NULL || keys == NULL || count == 0u || count > 64u)               \
      return 0u;                                                               \
    bcf_gate_t *gate = prefix##_gate(f);                                       \
    uint32_t lease = gate == NULL ? 0u : bcf_gate_enter(gate);                 \
    uint64_t result = batch_lookup_(f->state.table, keys, count);              \
    if (gate != NULL)                                                          \
      bcf_gate_leave(gate, lease);                                             \
    return result;                                                             \
  }                                                                            \
  bool prefix##_validate(qualifier_ struct prefix##_t *f) {                    \
    if (f == NULL)                                                             \
      return false;                                                            \
    bcf_gate_t *gate = prefix##_gate(f);                                       \
    x_exclusive_enter(gate);                                                   \
    bool result = bcf_x_table_validate(f->state.table);                        \
    x_exclusive_leave(gate);                                                   \
    return result;                                                             \
  }                                                                            \
  double prefix##_load_factor(qualifier_ struct prefix##_t *f) {               \
    if (f == NULL)                                                             \
      return 0.0;                                                              \
    bcf_gate_t *gate = prefix##_gate(f);                                       \
    x_exclusive_enter(gate);                                                   \
    size_t capacity = bcf_x_table_max_x_slot_capacity(f->state.table);         \
    double result =                                                            \
        capacity == 0u                                                         \
            ? 0.0                                                              \
            : (double)bcf_x_table_count(f->state.table) / (double)capacity;    \
    x_exclusive_leave(gate);                                                   \
    return result;                                                             \
  }                                                                            \
  bcf_err_t prefix##_get_info(                                                 \
      qualifier_ struct prefix##_t *f, bcf_info_t *out) {                      \
    if (out == NULL)                                                           \
      return BCF_ERR_INVALID_PARAM;                                            \
    memset(out, 0, sizeof(*out));                                              \
    if (f == NULL)                                                             \
      return BCF_ERR_INVALID_PARAM;                                            \
    bcf_gate_t *gate = prefix##_gate(f);                                       \
    x_exclusive_enter(gate);                                                   \
    bcf_x_managed_info(&f->state, prefix##_descriptor.profile,                 \
        gate == NULL ? 0u : gate->slot_count, out);                            \
    x_exclusive_leave(gate);                                                   \
    return BCF_OK;                                                             \
  }                                                                            \
  bcf_err_t prefix##_enumerate(                                                \
      const struct prefix##_t *f, bcf_x_fingerprint_fn fn, void *context) {    \
    return f == NULL ? BCF_ERR_INVALID_PARAM                                   \
                     : bcf_x_table_enumerate(f->state.table, fn, context);     \
  }                                                                            \
  struct prefix##_t *prefix##_merge(const struct prefix##_t *a,                \
      const struct prefix##_t *b, const bcf_options_t *options,                \
      bcf_err_t *err) {                                                        \
    return bcf_x_managed_merge(&prefix##_descriptor,                           \
        a == NULL ? NULL : &a->state, b == NULL ? NULL : &b->state, options,   \
        err);                                                                  \
  }                                                                            \
  struct prefix##_t *prefix##_restore(const bcf_record_stream_info_t *stream,  \
      const bcf_x_fingerprint_t *records, size_t count,                        \
      const bcf_options_t *options, bcf_err_t *err) {                          \
    return bcf_x_managed_restore(                                              \
        &prefix##_descriptor, stream, records, count, options, err);           \
  }                                                                            \
  struct prefix##_t *prefix##_internal_restore_reader(                         \
      const bcf_record_stream_info_t *stream, bcf_x_record_reader_fn reader,   \
      void *context, size_t count, const bcf_options_t *options,               \
      bcf_err_t *err) {                                                        \
    return bcf_x_managed_restore_reader_trusted_sorted(                        \
        &prefix##_descriptor, stream, reader, context, count, options, err);   \
  }                                                                            \
  bcf_lookup_trace_t prefix##_trace_lookup(                                    \
      const struct prefix##_t *f, uint64_t key) {                              \
    return f == NULL ? (bcf_lookup_trace_t){0}                                 \
                     : bcf_x_table_trace_lookup(f->state.table, key);          \
  }                                                                            \
  bcf_err_t prefix##_retained_x_histogram(                                     \
      qualifier_ struct prefix##_t *f, uint64_t counts[4]) {                   \
    if (counts == NULL)                                                        \
      return BCF_ERR_INVALID_PARAM;                                            \
    memset(counts, 0, 4u * sizeof(*counts));                                   \
    if (f == NULL)                                                             \
      return BCF_ERR_INVALID_PARAM;                                            \
    bcf_gate_t *gate = prefix##_gate(f);                                       \
    x_exclusive_enter(gate);                                                   \
    bcf_err_t status = x_table_retained_x_histogram(f->state.table, counts);   \
    x_exclusive_leave(gate);                                                   \
    return status;                                                             \
  }                                                                            \
  bcf_x_table_t *prefix##_internal_table(struct prefix##_t *f) {               \
    return f == NULL ? NULL : f->state.table;                                  \
  }                                                                            \
  X_SIZE_METRIC(                                                               \
      prefix, qualifier_, count, bcf_x_table_count(f->state.table), true)      \
  X_SIZE_METRIC(prefix, qualifier_, max_x_slot_capacity,                       \
      bcf_x_table_max_x_slot_capacity(f->state.table), false)                  \
  X_SIZE_METRIC(prefix, qualifier_, allocated_bytes,                           \
      bcf_x_managed_owned(&f->state), false)                                   \
  X_SIZE_METRIC(prefix, qualifier_, logical_bytes,                             \
      bcf_x_table_logical_bytes(f->state.table), false)                        \
  X_BATCH_INSERT(prefix)                                                       \
  X_BATCH_DELETE(prefix)

DEFINE_PUBLIC_X_VARIANT(bcf53x, bcf_x_table_insert_dynamic_53_with_info, bcf_x_table_lookup_53,
                        bcf_x_table_batch_lookup_unlocked, bcf_x_table_delete_53, const)
DEFINE_PUBLIC_X_VARIANT(bcf36x, bcf_x_table_insert_dynamic_36_with_info, bcf_x_table_lookup_36,
                        bcf_x_table_batch_lookup_unlocked, bcf_x_table_delete_36, const)
DEFINE_PUBLIC_X_VARIANT(bcf52tx, bcf_x_table_insert_dynamic_52t_with_info, bcf_x_table_lookup_52t,
                        bcf_x_table_batch_lookup_52t, bcf_x_table_delete_52t, )
#undef DEFINE_PUBLIC_X_VARIANT
#undef X_SIZE_METRIC
#undef X_BATCH_DELETE
#undef X_BATCH_INSERT

#ifdef DRAUGR_BCF_TESTING
bcf_x_table_t *bcf_test_bcf53x_table(struct bcf53x_t *f) {
  return bcf53x_internal_table(f);
}
bcf_x_table_t *bcf_test_bcf36x_table(struct bcf36x_t *f) {
  return bcf36x_internal_table(f);
}
bcf_x_table_t *bcf_test_bcf52tx_table(struct bcf52tx_t *f) {
  return bcf52tx_internal_table(f);
}
#endif
