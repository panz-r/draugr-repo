#ifndef DRAUGR_BCF_REFERENCE_SCHEDULE_H
#define DRAUGR_BCF_REFERENCE_SCHEDULE_H

#include <assert.h>
#include <stdint.h>

/* A cycle-walked balanced Feistel permutation over the next even power-of-two
 * domain. Each index below domain maps to one unique canonical value, while
 * nearby indices do not form the correlated arithmetic progression produced
 * by an affine map. Both benchmark adapters consume this exact implementation.
 * Schedule construction is outside every timed operation region. */
static inline uint64_t bcf_reference_schedule_mix64(uint64_t value) {
  value = (value ^ (value >> 30u)) * UINT64_C(0xbf58476d1ce4e5b9);
  value = (value ^ (value >> 27u)) * UINT64_C(0x94d049bb133111eb);
  return value ^ (value >> 31u);
}

static inline uint64_t bcf_reference_schedule_permute(uint64_t value,
                                                       uint64_t seed,
                                                       unsigned half_bits) {
  const uint64_t mask = (UINT64_C(1) << half_bits) - 1u;
  uint64_t left = (value >> half_bits) & mask;
  uint64_t right = value & mask;
  for (unsigned round = 0u; round < 6u; ++round) {
    const uint64_t key = seed +
        UINT64_C(0x9e3779b97f4a7c15) * (uint64_t)(round + 1u);
    const uint64_t next = left ^
        (bcf_reference_schedule_mix64(right ^ key) & mask);
    left = right;
    right = next;
  }
  return (left << half_bits) | right;
}

static inline uint64_t bcf_reference_schedule_key(uint64_t seed,
                                                   uint64_t index,
                                                   uint64_t domain) {
  assert(domain != 0u && index < domain);
  if (domain == 1u)
    return 0u;
  unsigned bits = 0u;
#if defined(__GNUC__) || defined(__clang__)
  bits = 64u - (unsigned)__builtin_clzll(domain - 1u);
#else
  for (uint64_t limit = domain - 1u; limit != 0u; limit >>= 1u)
    ++bits;
#endif
  if (bits & 1u)
    ++bits;
  const unsigned half_bits = bits / 2u;
  uint64_t value = index;
  do {
    value = bcf_reference_schedule_permute(value, seed, half_bits);
  } while (value >= domain);
  return value;
}

#endif
