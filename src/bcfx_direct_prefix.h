#ifndef DRAUGR_BCFX_DIRECT_PREFIX_H
#define DRAUGR_BCFX_DIRECT_PREFIX_H

#include "draugr/bcf_internal.h"

/* The native restore owner bound is 160.  The standalone CBMC selector
 * harness remains intentionally at its established 128-record bound: its
 * partition/order obligations are unchanged above that value, while widening
 * every arithmetic proof causes avoidable state growth. Native tests cover
 * the 160-record owner scratch and the production helper checks its bound. */
#ifdef __CPROVER__
#define BCF_X_DIRECT_PREFIX_MAX_INPUT 128u
#else
#define BCF_X_DIRECT_PREFIX_MAX_INPUT 160u
#endif

typedef struct {
  uint8_t front[64];
  uint8_t tail[BCF_X_DIRECT_PREFIX_MAX_INPUT];
  uint32_t front_count;
  uint32_t tail_count;
  uint32_t used_bits;
} bcf_x_direct_prefix_result_t;

/* Restore may collect every record owned by one front: at level three the
 * checked X0 bit budget reaches 133 records for 53/52T.  160 is the fixed
 * source bound above that proven profile maximum; it is not stream staging. */

/* Pure local prefix selector: it allocates nothing, reads no global filter
 * state, takes no locks, and returns only indices into input. Keep coordinate
 * transformation, packed encoding, tail placement, and merge control in the
 * caller.
 *
 * Preconditions: input contains at most BCF_X_DIRECT_PREFIX_MAX_INPUT exact
 * legal records for the given
 * geometry and level, including length <= level, and is sorted by
 * (minibucket, low_remainder). guaranteed_fit is the longest-width guaranteed
 * fit count for the same usable_bits budget and is at most 64.
 *
 * On success, front and tail partition every input occurrence exactly once.
 * Front is a maximum-cardinality bit-feasible structural prefix: complete
 * smaller-key groups precede the boundary, shortest retained widths win
 * within a split equal-key group, and source order breaks equal-width ties.
 * A nonempty tail implies front_count >= guaranteed_fit. */
static inline bool bcf_x_direct_prefix_select(
    uint32_t minibuckets, uint32_t base_remainder_bits, uint32_t level,
    uint32_t usable_bits, uint32_t guaranteed_fit,
    const bcf_x_record_t *input, uint32_t count,
    bcf_x_direct_prefix_result_t *result) {
  if (result == NULL || input == NULL || minibuckets == 0u ||
      base_remainder_bits <= level || count > BCF_X_DIRECT_PREFIX_MAX_INPUT ||
      guaranteed_fit > 64u || usable_bits < minibuckets)
    return false;
  *result = (bcf_x_direct_prefix_result_t){.used_bits = minibuckets};
  const uint32_t length_bits = level < 2u ? level : 2u;
  const uint32_t base_bits =
      1u + length_bits + base_remainder_bits - level;
  uint32_t begin = 0u;
  while (begin < count) {
    uint32_t end = begin + 1u;
    uint32_t group_bits = base_bits + input[begin].length;
    while (end < count &&
           input[begin].minibucket == input[end].minibucket &&
           input[begin].low_remainder == input[end].low_remainder) {
      group_bits += base_bits + input[end].length;
      ++end;
    }
    uint32_t group_count = end - begin;
    if (result->front_count + group_count <= 64u &&
        group_bits <= usable_bits - result->used_bits) {
      for (uint32_t i = begin; i < end; ++i)
        result->front[result->front_count++] = (uint8_t)i;
      result->used_bits += group_bits;
      begin = end;
      continue;
    }

    /* Only an equal structural-key boundary may be split. Shortest retained
     * widths first maximize cardinality; source order is the stable tie rule. */
    for (uint32_t pass = 0u; pass <= level; ++pass) {
#ifdef BCF_CBMC_MUTATE_X_DIRECT_EXPENSIVE_TIE
      uint32_t length = level - pass;
#else
      uint32_t length = pass;
#endif
      for (uint32_t i = begin; i < end; ++i) {
        if (input[i].length != length)
          continue;
        uint32_t bits = base_bits + input[i].length;
        if (result->front_count < 64u &&
#ifdef BCF_CBMC_MUTATE_X_DIRECT_BUDGET
            true) {
#else
            bits <= usable_bits - result->used_bits) {
#endif
          result->front[result->front_count++] = (uint8_t)i;
          result->used_bits += bits;
        } else {
          result->tail[result->tail_count++] = (uint8_t)i;
        }
      }
    }
    for (uint32_t i = end; i < count; ++i) {
#ifdef BCF_CBMC_MUTATE_X_DIRECT_LATER_GROUP
      if (i == end && result->front_count < 64u) {
        result->front[result->front_count++] = (uint8_t)i;
        continue;
      }
#endif
#ifdef BCF_CBMC_MUTATE_X_DIRECT_DROP_RECORD
      if (i + 1u == count)
        continue;
#endif
      result->tail[result->tail_count++] = (uint8_t)i;
    }
    break;
  }
  return result->tail_count == 0u || result->front_count >= guaranteed_fit;
}

#endif
