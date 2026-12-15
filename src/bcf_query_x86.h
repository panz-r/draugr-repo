#ifndef DRAUGR_BCF_QUERY_X86_H
#define DRAUGR_BCF_QUERY_X86_H

/* Private, unchecked match-mask primitives. Callers mask inactive payload.
 * Whole-line loads require a readable 64-byte nonconcurrent bucket; BCF52T
 * instead uses the explicitly payload-only load below while holding its lock. */
#include <immintrin.h>
#include <stdint.h>
#include "bcf_packed_match.h"

#define BCF_QUERY_INLINE(isa) \
  static inline __attribute__((target(isa), always_inline))

typedef struct {
  __m256i lo, hi;
} bcf_query_avx2_line_t;

BCF_QUERY_INLINE("avx2") bcf_query_avx2_line_t
bcf_query_avx2_load(const uint8_t *bucket) {
  return (bcf_query_avx2_line_t){
      _mm256_loadu_si256((const __m256i *)(const void *)bucket),
      _mm256_loadu_si256((const __m256i *)(const void *)(bucket + 32u))};
}

/* Overlapping payload loads cover bytes 13..63 without touching the atomic
 * metadata/lock byte at 12. Both masks use payload-relative bit positions. */
BCF_QUERY_INLINE("avx2") bcf_query_avx2_line_t
bcf_query_avx2_load52t(const uint8_t *bucket) {
  return (bcf_query_avx2_line_t){
      _mm256_loadu_si256((const __m256i *)(const void *)(bucket + 13u)),
      _mm256_loadu_si256((const __m256i *)(const void *)(bucket + 32u))};
}

BCF_QUERY_INLINE("avx2") uint64_t
bcf_query_avx2_equal52t(bcf_query_avx2_line_t line, uint32_t target) {
  const __m256i needle = _mm256_set1_epi8((char)target);
  return (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(line.lo, needle)) |
      ((uint64_t)(uint32_t)_mm256_movemask_epi8(
          _mm256_cmpeq_epi8(line.hi, needle)) << 19u);
}

BCF_QUERY_INLINE("avx2") uint64_t
bcf_query_avx2_greater52t(bcf_query_avx2_line_t line, uint32_t target) {
  const __m256i sign = _mm256_set1_epi8((char)0x80);
  const __m256i needle = _mm256_set1_epi8((char)(target ^ 0x80u));
  return (uint32_t)_mm256_movemask_epi8(
      _mm256_cmpgt_epi8(_mm256_xor_si256(line.lo, sign), needle)) |
      ((uint64_t)(uint32_t)_mm256_movemask_epi8(
          _mm256_cmpgt_epi8(_mm256_xor_si256(line.hi, sign), needle)) << 19u);
}

BCF_QUERY_INLINE("avx2") uint64_t
bcf_query_avx2_mask(__m256i lo, __m256i hi) {
  return (uint32_t)_mm256_movemask_epi8(lo) |
         ((uint64_t)(uint32_t)_mm256_movemask_epi8(hi) << 32u);
}

BCF_QUERY_INLINE("avx2") uint64_t
bcf_query_avx2_equal8(bcf_query_avx2_line_t line, uint32_t target) {
  const __m256i needle = _mm256_set1_epi8((char)target);
  return bcf_query_avx2_mask(_mm256_cmpeq_epi8(line.lo, needle),
                             _mm256_cmpeq_epi8(line.hi, needle));
}

BCF_QUERY_INLINE("avx2") uint64_t
bcf_query_avx2_equal16(bcf_query_avx2_line_t line, uint32_t target) {
  const __m256i needle = _mm256_set1_epi16((short)target);
  return bcf_query_avx2_mask(_mm256_cmpeq_epi16(line.lo, needle),
                             _mm256_cmpeq_epi16(line.hi, needle));
}

/* Compact one comparison bit per 16-bit lane. packs_epi16 operates within
 * 128-bit halves, so reorder its 64-bit quarters from 0,2,1,3 before taking
 * the byte sign mask. This lets the BCF36 AVX2 leaf intersect its unary run
 * mask directly instead of expanding that mask to byte lanes. A one-time AMD
 * 9600X PMU comparison (15 paired seeds) reduced present/absent cycles by
 * 3.1%/3.9% and retired about 1% fewer instructions. Replacing this with
 * movemasks plus PEXT lost an AMD 9600X PMU screen. Testing two compacted
 * halves without merging did not rescue it: twenty paired trials cost
 * about 10%/12% present/absent cycles and 19% more instructions. Moving
 * the quarter permutation into the scalar eligibility mask also lost:
 * an AMD 9600X five-pair screen cost 19%/18% present/absent cycles. Its
 * eight scalar mask instructions extended the selector dependency chain,
 * rather than replacing only one independent vector permutation. */
BCF_QUERY_INLINE("avx2") uint32_t
bcf_query_avx2_compact16(__m256i lo, __m256i hi) {
  __m256i packed = _mm256_packs_epi16(lo, hi);
  packed = _mm256_permute4x64_epi64(packed, _MM_SHUFFLE(3, 1, 2, 0));
  return (uint32_t)_mm256_movemask_epi8(packed);
}

BCF_QUERY_INLINE("avx2") uint64_t
bcf_query_avx2_equal16_compact(bcf_query_avx2_line_t line, uint32_t target) {
  const __m256i needle = _mm256_set1_epi16((short)target);
  return bcf_query_avx2_compact16(_mm256_cmpeq_epi16(line.lo, needle),
                                  _mm256_cmpeq_epi16(line.hi, needle));
}

BCF_QUERY_INLINE("avx2") uint64_t
bcf_query_avx2_greater8(bcf_query_avx2_line_t line, uint32_t target) {
  const __m256i sign = _mm256_set1_epi8((char)0x80);
  const __m256i needle = _mm256_set1_epi8((char)(target ^ 0x80u));
  return bcf_query_avx2_mask(
      _mm256_cmpgt_epi8(_mm256_xor_si256(line.lo, sign), needle),
      _mm256_cmpgt_epi8(_mm256_xor_si256(line.hi, sign), needle));
}

BCF_QUERY_INLINE("avx2") uint64_t
bcf_query_avx2_greater16(bcf_query_avx2_line_t line, uint32_t target) {
  const __m256i sign = _mm256_set1_epi16((short)0x8000);
  const __m256i needle = _mm256_set1_epi16((short)(target ^ 0x8000u));
  return bcf_query_avx2_mask(
      _mm256_cmpgt_epi16(_mm256_xor_si256(line.lo, sign), needle),
      _mm256_cmpgt_epi16(_mm256_xor_si256(line.hi, sign), needle));
}

BCF_QUERY_INLINE("avx2") uint64_t
bcf_query_avx2_greater16_compact(bcf_query_avx2_line_t line,
                                 uint32_t target) {
  /* Unsigned max plus inverted equality removed a few terminal-path
   * instructions, but gave no established whole-query cycle gain in an
   * AMD 9600X PMU screen. Keep this continuation-only signed-bias scan. */
  const __m256i sign = _mm256_set1_epi16((short)0x8000);
  const __m256i needle = _mm256_set1_epi16((short)(target ^ 0x8000u));
  return bcf_query_avx2_compact16(
      _mm256_cmpgt_epi16(_mm256_xor_si256(line.lo, sign), needle),
      _mm256_cmpgt_epi16(_mm256_xor_si256(line.hi, sign), needle));
}

BCF_QUERY_INLINE("avx512f,avx512bw") uint64_t
bcf_query_avx512_equal8(__m512i line, uint32_t target) {
  return _mm512_cmpeq_epi8_mask(line, _mm512_set1_epi8((char)target));
}

BCF_QUERY_INLINE("avx512f,avx512bw") uint64_t
bcf_query_avx512_equal16(__m512i line, uint32_t target) {
  /* Moving BCF36 masks to payload coordinates gave no clear AMD 9600X
   * cycle gain; explicit uint32_t transfers did not help. Loading only the 28
   * payload words instead cost about 5%/3% present/absent lookup cycles. */
  return _mm512_cmpeq_epi16_mask(line, _mm512_set1_epi16((short)target));
}

BCF_QUERY_INLINE("avx512f,avx512bw") uint64_t
bcf_query_avx512_greater8(__m512i line, uint32_t target) {
  return _mm512_cmp_epu8_mask(line, _mm512_set1_epi8((char)target),
                             _MM_CMPINT_GT);
}

BCF_QUERY_INLINE("avx512f,avx512bw") uint64_t
bcf_query_avx512_greater16(__m512i line, uint32_t target) {
  return _mm512_cmp_epu16_mask(line, _mm512_set1_epi16((short)target),
                              _MM_CMPINT_GT);
}

/* Lane-carried vector errors removed mask shifts and reduced instructions,
 * but paired AMD 9600X screens did not establish a complete-query gain for
 * either packed format. Keep the exact mask-domain producer below. */
/* Exact packed20 physical-start predicates. The caller supplies the unary
 * live/run domain; inactive payload may conservatively match this bitmap.
 * Unlike a projected-byte rejection test, this replaces the scalar exact
 * scan on hits too. Twenty paired AMD 9600X PMU trials saved about 16% absent
 * and 9% present complete-query cycles at the certified level-zero state.
 * Keep AVX2's independently selected packed continuation separate. */
BCF_QUERY_INLINE("avx512f,avx512bw") __mmask64
bcf_query_avx512_equal_packed20(const uint8_t *bucket, uint32_t target) {
  /* Direct nibble TESTN removed two ANDs per bucket, but a paired AMD 9600X
   * L0 full-query screen and longer follow-up did not resolve a cycle gain.
   * Keep the explicit masks; the remaining mask-domain chain still matters. */
  static const uint8_t phase[64] = BCF_PACKED20_PHASE_BYTES;
  const uint64_t pair = (uint64_t)target | ((uint64_t)target << 20u);
  const __m512i needle = _mm512_shuffle_epi8(
      _mm512_set1_epi64((long long)pair),
      _mm512_loadu_si512((const void *)phase));
  const __m512i difference = _mm512_xor_si512(
      _mm512_loadu_si512((const void *)bucket), needle);
  const __m512i zero = _mm512_setzero_si512();
  const __mmask64 whole = _mm512_cmpeq_epi8_mask(difference, zero);
  const __mmask64 low = _mm512_cmpeq_epi8_mask(
      _mm512_and_si512(difference, _mm512_set1_epi8(15)), zero);
  const __mmask64 high = _mm512_cmpeq_epi8_mask(
      _mm512_and_si512(difference, _mm512_set1_epi8((char)0xf0)), zero);
  const __mmask64 adjacent = BCF_PACKED20_ADJACENT(
      whole, _kand_mask64, _kshiftri_mask64);
  const __mmask64 even = BCF_PACKED20_EVEN_MATCH(
      adjacent, low, _kand_mask64, _kshiftri_mask64);
  const __mmask64 odd = BCF_PACKED20_ODD_MATCH(
      high, adjacent, _kand_mask64, _kshiftri_mask64);
  return _kor_mask64(even, odd);
}

/* Packed12 uses two fragments per record, sharing the middle byte's nibbles.
 * Byte 63's high nibble is padding, not a 36th record. The corresponding
 * twenty-pair AMD 9600X PMU screen saved about 17% absent and 7% present
 * complete-query cycles; no whole-line transfer is safe for T's lock byte. */
BCF_QUERY_INLINE("avx512f,avx512bw") __mmask64
bcf_query_avx512_equal_packed12(const uint8_t *bucket, uint32_t target) {
  static const uint8_t phase[64] = BCF_PACKED12_PHASE_BYTES;
  const uint32_t pair = target | (target << 12u);
  const __m512i needle = _mm512_shuffle_epi8(
      _mm512_set1_epi32((int)pair),
      _mm512_loadu_si512((const void *)phase));
  const __m512i difference = _mm512_xor_si512(
      _mm512_loadu_si512((const void *)bucket), needle);
  const __m512i zero = _mm512_setzero_si512();
  const __mmask64 whole = _mm512_cmpeq_epi8_mask(difference, zero);
  const __mmask64 low = _mm512_cmpeq_epi8_mask(
      _mm512_and_si512(difference, _mm512_set1_epi8(15)), zero);
  const __mmask64 high = _mm512_cmpeq_epi8_mask(
      _mm512_and_si512(difference, _mm512_set1_epi8((char)0xf0)), zero);
  const __mmask64 even = BCF_PACKED12_EVEN_MATCH(
      whole, low, _kand_mask64, _kshiftri_mask64);
  const __mmask64 odd = BCF_PACKED12_ODD_MATCH(
      high, whole, _kand_mask64, _kshiftri_mask64);
  return _kor_mask64(even, odd);
}

#undef BCF_QUERY_INLINE
#endif
