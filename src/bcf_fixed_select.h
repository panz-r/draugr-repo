/* Private BMI2 coordinate primitive shared by fixed query and deletion.
 * Include only in the native x86 BMI2 implementation region. */
#ifndef DRAUGR_BCF_FIXED_SELECT_H
#define DRAUGR_BCF_FIXED_SELECT_H

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <immintrin.h>

typedef struct {
  uint64_t mask, upper;
} bcf_fixed_run_mask_t;

typedef struct {
  uint64_t range, ending;
} bcf36_physical_front_run_t;

/* Unary groups are 1^count 0, low bit first. Depositing a payload predicate
 * into the record bits and adding it to metadata sets a group's separator
 * exactly when that group contains a match; the carry cannot leave the group.
 * A legal BCF36 front has metadata < 2^63 and deposited <= metadata, so the
 * addition is representable even when the selected separator is bit 63. */
static inline __attribute__((target("bmi2"), always_inline)) bool
bcf36_unary_run_any(uint64_t metadata, uint64_t payload_predicate,
                   uint64_t ending_separator_mask) {
  assert((metadata >> 63u) == 0u);
  return ((metadata + _pdep_u64(payload_predicate, metadata)) &
          ending_separator_mask) != 0u;
}

/* Canonical BCF36 front: minibucket < 36 and count <= 28. A virtual leading
 * separator supplies mini zero's predecessor. Subtract the separator masks
 * before aligning the exact run to payload lanes 4..31; keep the ending mask
 * for the lazy capacity test after a miss.
 * Paired AMD 9600X PMU trials saved about 4% AVX-512 present-query cycles and
 * 1.3% AVX2 batch-64 present cycles, with no established absent-query gain.
 * A one-PDEP virtual-pair alternative passed mask/frontier checks but its
 * isolate/alignment chain cost about 5% present and 9--11% absent cycles.
 * Sharing the complemented metadata through NOT/LEA retired about 3% fewer
 * instructions in twenty paired AMD 9600X seeds, but present/absent cycles
 * were neutral. A 1% AVX-512 negative-mix gain did not resolve sparse guards.
 * Keep the current producer and its independent selections. */
static inline __attribute__((target("bmi2"), always_inline))
bcf36_physical_front_run_t bcf36_front_physical_run(uint64_t metadata,
                                                 uint32_t minibucket) {
  assert(minibucket < 36u);
  const uint64_t separator_rank_mask = UINT64_C(1) << minibucket;
  const uint64_t ending_separator_mask =
      _pdep_u64(separator_rank_mask, ~metadata);
  const uint64_t preceding_separator_mask =
      _pdep_u64(separator_rank_mask, ~(metadata << 1u));
  const uint64_t unary_run_mask =
      ending_separator_mask - preceding_separator_mask;
  const uint64_t payload_lane_mask = (unary_run_mask >> minibucket) << 4u;
  return (bcf36_physical_front_run_t){payload_lane_mask,
                                     ending_separator_mask};
}

/* Legal 51-slot unary front, two adjacent separators in the same word.
 * Mini zero and the cross-word pair are handled by the caller. In the low
 * word a separator at p maps to payload bit p-m; in the high word it maps
 * to p+64-m. A modulo-64 rotation expresses both, since each legal payload
 * endpoint lies in [0,51]. The preceding separator uses ordinal m-1.
 * Selecting the word first removes an unpredictable low/high branch without
 * weakening the exact run or assuming sorted remainders.
 * A native-LTO BCF53 query-only virtual-endpoint variant used two independent
 * PDEPs and shrank the query leaf, but added about 1.5 KiB of whole-program
 * text after both rescues. It passed mask oracles but was not timed. */
static inline __attribute__((target("bmi2"), always_inline))
bcf_fixed_run_mask_t bcf_fixed_local_run(uint64_t separator_bits,
                                       uint32_t separator_rank,
                                       uint32_t minibucket) {
  assert(minibucket != 0u && minibucket < 53u && separator_rank != 0u &&
         separator_rank < 64u);
  const uint64_t pair = _pdep_u64(UINT64_C(3) << (separator_rank - 1u),
                                separator_bits);
  const uint64_t preceding_separator_mask = pair & (UINT64_C(0) - pair);
  const uint64_t ending_separator_mask = pair ^ preceding_separator_mask;
  const uint64_t payload_begin_mask =
      (preceding_separator_mask >> (minibucket - 1u)) |
      (preceding_separator_mask << ((65u - minibucket) & 63u));
  const uint64_t payload_end_mask =
      (ending_separator_mask >> minibucket) |
      (ending_separator_mask << (64u - minibucket));
  return (bcf_fixed_run_mask_t){payload_end_mask - payload_begin_mask,
                               payload_end_mask};
}

static inline __attribute__((target("bmi2"), always_inline))
bcf_fixed_run_mask_t bcf_fixed_same_word_run(
    uint64_t low_separator_mask, uint64_t high_separator_mask,
    uint32_t low_separator_count, uint32_t minibucket) {
  assert(minibucket != 0u && minibucket < 53u &&
         minibucket != low_separator_count);
  const bool in_high_word = minibucket > low_separator_count;
  return bcf_fixed_local_run(
      in_high_word ? high_separator_mask : low_separator_mask,
      minibucket - (in_high_word ? low_separator_count : 0u), minibucket);
}

#endif
