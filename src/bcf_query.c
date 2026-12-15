#include "draugr/bcf_internal.h"

#if defined(__x86_64__) || defined(__i386__)
#include "bcf_query_x86.h"

static inline uint64_t low_bits(unsigned count) {
  return count >= 64u ? UINT64_MAX : ((UINT64_C(1) << count) - 1u);
}

__attribute__((target("avx2"))) bool
bcf53_scan_avx2_whole(const uint8_t *bucket, uint32_t start, uint32_t count,
                      uint32_t target) {
  if (bucket == NULL || count == 0 || target > UINT8_MAX || start > 51u ||
      count > 51u - start)
    return false;
  uint64_t matches = bcf_query_avx2_equal8(bcf_query_avx2_load(bucket), target);
  uint64_t range = low_bits(count) << (13u + start);
  return (matches & range) != 0;
}

__attribute__((target("avx2"))) uint32_t
bcf53_find_avx2_whole(const uint8_t *bucket, uint32_t start, uint32_t count,
                      uint32_t target) {
  if (bucket == NULL || count == 0 || target > UINT8_MAX || start > 51u ||
      count > 51u - start)
    return UINT32_MAX;
  const uint64_t matches =
      bcf_query_avx2_equal8(bcf_query_avx2_load(bucket), target) &
      (low_bits(count) << (13u + start));
  return matches == 0u ? UINT32_MAX
                       : (uint32_t)__builtin_ctzll(matches) - 13u;
}

__attribute__((target("avx2"))) bool
bcf36_scan_avx2_whole(const uint8_t *bucket, uint32_t start, uint32_t count,
                      uint32_t target) {
  if (bucket == NULL || count == 0 || target > UINT16_MAX || start > 28u ||
      count > 28u - start)
    return false;
  uint64_t matches = bcf_query_avx2_equal16(bcf_query_avx2_load(bucket), target);
  uint64_t range = low_bits(count * 2u) << (8u + start * 2u);
  return (matches & range) != 0;
}

__attribute__((target("avx2"))) uint32_t
bcf36_find_avx2_whole(const uint8_t *bucket, uint32_t start, uint32_t count,
                      uint32_t target) {
  if (bucket == NULL || count == 0 || target > UINT16_MAX || start > 28u ||
      count > 28u - start)
    return UINT32_MAX;
  const uint64_t matches =
      bcf_query_avx2_equal16(bcf_query_avx2_load(bucket), target) &
      (low_bits(count * 2u) << (8u + start * 2u));
  return matches == 0u
             ? UINT32_MAX
             : ((uint32_t)__builtin_ctzll(matches) - 8u) / 2u;
}

/* The BCF52T lock is bit 103 in byte 12. Concurrent queries must never include
 * that byte in a non-atomic vector load, even while owning the lock, because a
 * waiter may atomically modify it. Read only the 51-byte remainder region. */
__attribute__((target("avx2"))) bool
bcf52t_scan_avx2_remainders(const uint8_t *bucket, uint32_t start,
                            uint32_t count, uint32_t target) {
  if (bucket == NULL || count == 0 || target > UINT8_MAX || start > 51u ||
      count > 51u - start)
    return false;
  const uint8_t *rem = bucket + 13u;
  const __m256i needle256 = _mm256_set1_epi8((char)target);
  const __m128i needle128 = _mm_set1_epi8((char)target);
  const __m256i lo = _mm256_loadu_si256((const __m256i *)(const void *)rem);
  const __m128i mid =
      _mm_loadu_si128((const __m128i *)(const void *)(rem + 32u));
  uint64_t matches =
      (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(lo, needle256)) |
      ((uint64_t)(uint32_t)_mm_movemask_epi8(_mm_cmpeq_epi8(mid, needle128))
       << 32u);
  matches |= (uint64_t)(rem[48] == (uint8_t)target) << 48u;
  matches |= (uint64_t)(rem[49] == (uint8_t)target) << 49u;
  matches |= (uint64_t)(rem[50] == (uint8_t)target) << 50u;
  return (matches & (low_bits(count) << start)) != 0;
}

__attribute__((target("avx512f,avx512bw"))) bool
bcf53_scan_avx512_whole(const uint8_t *bucket, uint32_t start, uint32_t count,
                        uint32_t target) {
  if (bucket == NULL || count == 0 || target > UINT8_MAX || start > 51u ||
      count > 51u - start)
    return false;
  const __m512i line = _mm512_loadu_si512((const void *)bucket);
  const uint64_t matches = bcf_query_avx512_equal8(line, target);
  const uint64_t range = low_bits(count) << (13u + start);
  return ((uint64_t)matches & range) != 0;
}

__attribute__((target("avx512f,avx512bw"))) uint32_t
bcf53_find_avx512_whole(const uint8_t *bucket, uint32_t start, uint32_t count,
                        uint32_t target) {
  if (bucket == NULL || count == 0 || target > UINT8_MAX || start > 51u ||
      count > 51u - start)
    return UINT32_MAX;
  const uint64_t matches =
      (uint64_t)bcf_query_avx512_equal8(
          _mm512_loadu_si512((const void *)bucket), target) &
      (low_bits(count) << (13u + start));
  return matches == 0u ? UINT32_MAX
                       : (uint32_t)__builtin_ctzll(matches) - 13u;
}

__attribute__((target("avx512f,avx512bw"))) bool
bcf36_scan_avx512_whole(const uint8_t *bucket, uint32_t start, uint32_t count,
                        uint32_t target) {
  if (bucket == NULL || count == 0 || target > UINT16_MAX || start > 28u ||
      count > 28u - start)
    return false;
  const __m512i line = _mm512_loadu_si512((const void *)bucket);
  const uint64_t matches = bcf_query_avx512_equal16(line, target);
  const uint64_t range = low_bits(count) << (4u + start);
  return ((uint32_t)matches & (uint32_t)range) != 0;
}

__attribute__((target("avx512f,avx512bw"))) uint32_t
bcf36_find_avx512_whole(const uint8_t *bucket, uint32_t start, uint32_t count,
                        uint32_t target) {
  if (bucket == NULL || count == 0 || target > UINT16_MAX || start > 28u ||
      count > 28u - start)
    return UINT32_MAX;
  const uint32_t matches =
      (uint32_t)bcf_query_avx512_equal16(
          _mm512_loadu_si512((const void *)bucket), target) &
      (uint32_t)(low_bits(count) << (4u + start));
  return matches == 0u ? UINT32_MAX
                       : (uint32_t)__builtin_ctz(matches) - 4u;
}

__attribute__((target("avx512f,avx512bw"))) bool
bcf52t_scan_avx512_remainders(const uint8_t *bucket, uint32_t start,
                              uint32_t count, uint32_t target) {
  if (bucket == NULL || count == 0 || target > UINT8_MAX || start > 51u ||
      count > 51u - start)
    return false;
  const __mmask64 valid = (__mmask64)low_bits(51u);
  const __m512i data =
      _mm512_maskz_loadu_epi8(valid, (const void *)(bucket + 13u));
  const __mmask64 matches =
      _mm512_cmpeq_epi8_mask(data, _mm512_set1_epi8((char)target));
  return ((uint64_t)matches & (low_bits(count) << start)) != 0;
}

/* Fixed-profile mutation kernels.  Stores are masked to the moved range, so
 * metadata, padding locks, inactive slots, and adjacent buckets are untouched.
 * count is the number of source elements to move. */
static const uint8_t bcf_lanes_u8[64] __attribute__((aligned(64))) = {
    0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15,
    16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31,
    32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47,
    48, 49, 50, 51, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, 62, 63};

__attribute__((target("avx512f,avx512bw,avx512vbmi"))) void
bcf_shift_u8_right_avx512(uint8_t *elements, uint32_t start, uint32_t count) {
  if (elements == NULL || count == 0 || start >= 51u || count > 50u - start)
    return;
  const __m512i data = _mm512_maskz_loadu_epi8((__mmask64)low_bits(51u), elements);
  const __m512i lanes = _mm512_load_si512((const void *)bcf_lanes_u8);
  const __mmask64 moved = (__mmask64)(low_bits(count) << (start + 1u));
  const __m512i indices =
      _mm512_mask_sub_epi8(lanes, moved, lanes, _mm512_set1_epi8(1));
  const __m512i shifted = _mm512_permutexvar_epi8(indices, data);
  _mm512_mask_storeu_epi8(elements, moved, shifted);
}

__attribute__((target("avx512f,avx512bw,avx512vbmi"))) void
bcf_shift_u8_left_avx512(uint8_t *elements, uint32_t start, uint32_t count) {
  if (elements == NULL || count == 0 || start >= 51u || count > 50u - start)
    return;
  const __m512i data = _mm512_maskz_loadu_epi8((__mmask64)low_bits(51u), elements);
  const __m512i lanes = _mm512_load_si512((const void *)bcf_lanes_u8);
  const __mmask64 moved = (__mmask64)(low_bits(count) << start);
  const __m512i indices =
      _mm512_mask_add_epi8(lanes, moved, lanes, _mm512_set1_epi8(1));
  const __m512i shifted = _mm512_permutexvar_epi8(indices, data);
  _mm512_mask_storeu_epi8(elements, moved, shifted);
}

#endif

#if defined(BCF_AARCH64_LE_NEON)
#include <arm_neon.h>
#if defined(BCF_AARCH64_SVE_DISPATCH)
#include <arm_sve.h>
#include <asm/hwcap.h>
#include <sys/auxv.h>
#endif

/* Keep the final vector load range-masked.  A one-off AArch64 query screen
 * rejected a generic tiny-run scalar route and a full-vector/scalar-tail
 * split: the latter improved isolated scans but regressed paired BCF53
 * public lookups on Cortex-A720. */
/* These checked functions are also the differential-test boundary.  A
 * forced-NEON trusted-leaf screen gained only 1.41% aggregate median, below
 * the retention threshold, so keep the validation here. */
/* Scan a selected range with one or more masked NEON loads. Loads remain
 * inside the fixed payload even when the range ends at the final slot. */
bool bcf53_scan_neon(const uint8_t *remainder_region,
                     uint32_t remainder_bytes, uint32_t capacity,
                     uint32_t idx_start, uint32_t count, uint32_t target_r) {
  if (count == 0 || target_r > UINT8_MAX || capacity < 16 ||
      remainder_bytes < capacity || idx_start > capacity ||
      count > capacity - idx_start)
    return false;

  const uint32_t end = idx_start + count;
  uint32_t pos = idx_start;
  const uint8x16_t lanes = {0, 1, 2, 3, 4, 5, 6, 7,
                            8, 9, 10, 11, 12, 13, 14, 15};
  const uint8x16_t target = vdupq_n_u8((uint8_t)target_r);
  while (pos < end) {
    uint32_t load_at = pos > capacity - 16 ? capacity - 16 : pos;
    uint8x16_t absolute = vaddq_u8(lanes, vdupq_n_u8((uint8_t)load_at));
    uint8x16_t in_range =
        vandq_u8(vcgeq_u8(absolute, vdupq_n_u8((uint8_t)pos)),
                  vcltq_u8(absolute, vdupq_n_u8((uint8_t)end)));
    uint8x16_t equal =
        vceqq_u8(vld1q_u8(remainder_region + load_at), target);
    if (vmaxvq_u8(vandq_u8(equal, in_range)) != 0)
      return true;
    uint32_t next = load_at + 16;
    pos = next > pos ? next : end;
  }
  return false;
}

bool bcf36_scan_neon(const uint8_t *remainder_region,
                     uint32_t remainder_bytes, uint32_t capacity,
                     uint32_t idx_start, uint32_t count, uint32_t target_r) {
  if (count == 0 || target_r > UINT16_MAX)
    return false;
  if (idx_start > capacity || count > capacity - idx_start ||
      (idx_start + count) * sizeof(uint16_t) > remainder_bytes)
    return false;
  if (capacity < 8)
    return false;

  const uint32_t end = idx_start + count;
  uint32_t pos = idx_start;
  const uint16x8_t lanes = {0, 1, 2, 3, 4, 5, 6, 7};
  const uint16x8_t target = vdupq_n_u16((uint16_t)target_r);
  while (pos < end) {
    uint32_t load_at = pos > capacity - 8 ? capacity - 8 : pos;
    uint16x8_t absolute =
        vaddq_u16(lanes, vdupq_n_u16((uint16_t)load_at));
    uint16x8_t in_range =
        vandq_u16(vcgeq_u16(absolute, vdupq_n_u16((uint16_t)pos)),
                   vcltq_u16(absolute, vdupq_n_u16((uint16_t)end)));
    const uint16x8_t values = vld1q_u16(
        (const uint16_t *)(const void *)(remainder_region +
                                        load_at * sizeof(uint16_t)));
    if (vmaxvq_u16(vandq_u16(vceqq_u16(values, target), in_range)) != 0)
      return true;
    uint32_t next = load_at + 8;
    pos = next > pos ? next : end;
  }
  return false;
}

#if defined(BCF_AARCH64_SVE_DISPATCH)
bool bcf_aarch64_sve_selected;

/* The caller has already derived an in-payload run from validated metadata.
 * A one-off 128-bit-SVE screen on Cortex-A720 and Cortex-A520 retained this
 * predicated leaf: +5.34% aggregate median across BCF53, BCF36, and BCF52T
 * after charging runtime selection, with no confirmed median regression.
 * Later PMU attribution at 256- and 4096-front working sets placed the gain
 * in front-only paths; backyard cases are dominated by later probes.
 * Predication makes the final load exact without the NEON range-mask setup. */
__attribute__((target("+sve"))) bool
bcf53_scan_sve_trusted(const uint8_t *remainder_region, uint32_t count,
                       uint8_t target_r) {
  while (count != 0u) {
    const uint64_t lanes = svcntb();
    const svbool_t active = svwhilelt_b8((uint64_t)0u, (uint64_t)count);
    const svuint8_t values = svld1_u8(active, remainder_region);
    if (svptest_any(active, svcmpeq_n_u8(active, values, target_r)))
      return true;
    if (count <= lanes)
      return false;
    remainder_region += lanes;
    count -= (uint32_t)lanes;
  }
  return false;
}

__attribute__((target("+sve"))) bool
bcf36_scan_sve_trusted(const uint16_t *remainder_region, uint32_t count,
                       uint16_t target_r) {
  while (count != 0u) {
    const uint64_t lanes = svcnth();
    const svbool_t active = svwhilelt_b16((uint64_t)0u, (uint64_t)count);
    const svuint16_t values = svld1_u16(active, remainder_region);
    if (svptest_any(active, svcmpeq_n_u16(active, values, target_r)))
      return true;
    if (count <= lanes)
      return false;
    remainder_region += lanes;
    count -= (uint32_t)lanes;
  }
  return false;
}

static bool bcf_aarch64_has_sve(void) {
#if defined(DRAUGR_BCF_TEST_FORCE_NO_SVE)
  return false;
#else
  return (getauxval(AT_HWCAP) & HWCAP_SVE) != 0u;
#endif
}

/* Constructors run before application threads, so this immutable selection
 * has no synchronization cost and remains safe for AArch64 systems without
 * SVE. The false static initializer is also a safe fallback if a nonstandard
 * loader does not run constructors. A720 PMU screening found neither an
 * indirect selected-leaf call nor an SVE-only build improved this cached
 * conditional, so queries retain the direct cached branch. */
__attribute__((constructor)) static void bcf_aarch64_select_query_leaves(void) {
  bcf_aarch64_sve_selected = bcf_aarch64_has_sve();
}
#endif
#endif
