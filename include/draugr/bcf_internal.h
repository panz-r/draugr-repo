/* Private BCF layouts, implementation declarations, and verification hooks. */
#ifndef DRAUGR_BCF_INTERNAL_H
#define DRAUGR_BCF_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The bounded reciprocal fast path is size-neutral on LP64 x86: its shift
 * byte occupies existing alignment padding. Other targets retain the
 * established arithmetic and coefficient convention. */
#if defined(__x86_64__) && defined(__SIZEOF_INT128__) &&                    \
    __SIZEOF_INT128__ >= 16 && !defined(DRAUGR_BCF_TEST_FORCE_NO_UINT128)
#define BCF_BOUNDED_FRONT_RECIPROCAL 1
#endif

/* The byte-packed BCF36 remainder representation is little-endian. AArch64
 * NEON u16 loads are therefore valid only on little-endian targets; big-endian
 * targets use the scalar decoder, which explicitly reconstructs values.
 * CBMC proves the scalar path because it cannot parse the native NEON header. */
#if !defined(__CBMC__) &&                                                     \
    (defined(__aarch64__) || defined(_M_ARM64)) &&                              \
    (!defined(__BYTE_ORDER__) || !defined(__ORDER_BIG_ENDIAN__) ||             \
     __BYTE_ORDER__ != __ORDER_BIG_ENDIAN__)
#define BCF_AARCH64_LE_NEON 1
#endif

/* The SVE query leaves are separately target-attributed and selected with the
 * Linux HWCAP at process startup.  Keep the ordinary translation unit at the
 * NEON baseline so one binary also runs on AArch64 CPUs without SVE. */
#if defined(BCF_AARCH64_LE_NEON) && defined(__linux__) &&                       \
    (defined(__GNUC__) || defined(__clang__))
#define BCF_AARCH64_SVE_DISPATCH 1
#endif

/* Fixed paper-profile geometry. These values define the layouts and are not
 * public configuration knobs. BCF53 and BCF36 follow Table 1 of the paper. */
#define BCF53_FRONT_BACK_RATIO 8
#define BCF53_M 53
#define BCF53_FRONT_CAPACITY 51
#define BCF53_BACK_CAPACITY 35
#define BCF53_REM_BITS 8
#define BCF53_CRUMB_BITS 4
#define BCF53_BUCKET_BYTES 64
#define BCF53_META_BITS (BCF53_M + BCF53_FRONT_CAPACITY)
#define BCF53_FRONT_ELEMBITS BCF53_REM_BITS
#define BCF53_BACK_ELEMENT_BITS (BCF53_REM_BITS + BCF53_CRUMB_BITS)

#define BCF36_FRONT_BACK_RATIO 8
#define BCF36_M 36
#define BCF36_FRONT_CAPACITY 28
#define BCF36_BACK_CAPACITY 22
#define BCF36_REM_BITS 16
#define BCF36_CRUMB_BITS 4
#define BCF36_BUCKET_BYTES 64
#define BCF36_META_BITS (BCF36_M + BCF36_FRONT_CAPACITY)
#define BCF36_FRONT_ELEMBITS BCF36_REM_BITS
#define BCF36_BACK_ELEMENT_BITS (BCF36_REM_BITS + BCF36_CRUMB_BITS)
#define BCF36_COMBINED_REM_BITS BCF36_BACK_ELEMENT_BITS
#define BCF36_BACK_LOGICAL_BITS                                                \
  (BCF36_BACK_CAPACITY * BCF36_COMBINED_REM_BITS)
#define BCF36_BACK_PAYLOAD_BYTES ((BCF36_BACK_LOGICAL_BITS + 7) / 8)

#define BCF52T_FRONT_BACK_RATIO 8
#define BCF52T_M 52
#define BCF52T_FRONT_CAPACITY (BCF52T_M - 1)
#define BCF52T_BACK_CAPACITY 35
#define BCF52T_CRUMB_BITS 4
#define BCF52T_REM_BITS 8
#define BCF52T_META_BITS (BCF52T_M + BCF52T_FRONT_CAPACITY)
#define BCF52T_FRONT_ELEMBITS BCF52T_REM_BITS
#define BCF52T_BUCKET_BYTES 64

#define BCF_COMBINED_REM_BITS BCF53_BACK_ELEMENT_BITS
#define BCF_MAX_FRONT_CAPACITY BCF53_FRONT_CAPACITY
#define BCF_MAX_FRONT_BUCKETS (1UL << 30)

#include "draugr/bcf_filter.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * Fingerprint query result
 * ============================================================================
 */

typedef enum {
  BCF_PRESENT,            /* Fingerprint found in front-yard */
  BCF_POTENTIAL_BACKYARD, /* May be in backyard (full bucket, large m) */
  BCF_ABSENT,             /* Definitely not in filter */
} bcf_query_result_t;

/* ===========================================================================
 * Structural constant accessors — available in all builds.
 * Return the hardcoded element width used by each specialized back-query
 * scalar helper. BCF36 reports the paper's 20-bit combined remainder. */
uint32_t bcf_bcf53_back_query_element_bits(void);
uint32_t bcf_bcf36_back_query_element_bits(void);

/* ============================================================================
 * Internal structural configuration
 * ============================================================================
 */

typedef struct {
  uint32_t num_front_buckets; /* M_f: number of front-yard buckets */
  uint32_t num_back_buckets;  /* allocated contiguous backyard bucket range */
  uint32_t front_capacity;    /* C_f: max remainders per front bucket */
  uint32_t back_capacity;     /* C_b: max remainders per back bucket */
  uint32_t minibuckets;       /* M: number of mini-buckets per bucket */
  uint8_t rem_bits;           /* Width of remainder field */
  uint8_t crumb_bits;         /* Width of crumb field (1 + log2(ratio)) */
  uint8_t front_back_ratio;   /* Front/back ratio (always a power of two) */
  uint32_t bucket_bytes;      /* Bucket size in bytes */
} bcf_config_t;

/* Unary front metadata contains one separator per mini-bucket and one bit per
 * physical front slot. Use 64 bits so invalid oversized geometries cannot
 * wrap before validation rejects them. */
static inline uint64_t bcf_config_front_meta_bits(const bcf_config_t *cfg) {
  return cfg == NULL ? 0u : (uint64_t)cfg->minibuckets + cfg->front_capacity;
}

/* Shift corresponding to the power-of-two front/back ratio. Configuration
 * validation rejects zero and non-power-of-two ratios before use. */
static inline uint32_t bcf_config_log2_ratio(const bcf_config_t *cfg) {
  if (cfg == NULL || cfg->front_back_ratio == 0)
    return 0;
  uint32_t shift = 0;
  uint32_t ratio = cfg->front_back_ratio;
  while (ratio > 1u) {
    ratio >>= 1u;
    shift++;
  }
  return shift;
}

/* Backyard elements store the remainder and CRUMB token contiguously.  Their
 * width is a consequence of those two independently meaningful fields. */
static inline uint32_t bcf_config_back_element_bits(const bcf_config_t *cfg) {
  return cfg == NULL ? 0u : (uint32_t)cfg->rem_bits + (uint32_t)cfg->crumb_bits;
}

/* Pre-defined configurations */
extern const bcf_config_t bcf53_config;
extern const bcf_config_t bcf36_config;
extern const bcf_config_t bcf52t_config;

/* CRUMB geometry for a front-bucket count. `nominal_back_buckets` is the
 * ceiling-sized first-choice group count used to derive Algorithm 1's scale.
 * `allocated_back_buckets` is the contiguous range ending at the greatest
 * possible mapped backyard index. `addressable_back_buckets` counts the
 * distinct buckets in the image of either CRUMB choice. Some small geometries
 * have unreachable holes below that greatest index; retaining those holes
 * preserves direct CRUMB indexing without an indirection.
 *
 * This is constructor/planning arithmetic only. The loop is bounded by the
 * uint8_t ratio (8 for every shipped profile), never by table size. */
typedef struct {
  size_t nominal_back_buckets;
  size_t back_scale;
  size_t allocated_back_buckets;
  size_t addressable_back_buckets;
} bcf_crumb_geometry_t;

static inline bool bcf_crumb_geometry_for_front_count(
    uint8_t front_back_ratio, size_t num_front,
    bcf_crumb_geometry_t *out) {
  if (out == NULL)
    return false;
  *out = (bcf_crumb_geometry_t){0};
  if (front_back_ratio == 0u ||
      (front_back_ratio & (front_back_ratio - 1u)) != 0u || num_front == 0u)
    return false;

  const size_t ratio = front_back_ratio;
#if defined(__CBMC__) && defined(BCF_CBMC_ILP32_MUTATE_ROUNDING)
  const size_t padding = ratio - 2u;
#else
  const size_t padding = ratio - 1u;
#endif
  if (num_front > SIZE_MAX - padding)
    return false;
  const size_t nominal_back_buckets = (num_front + padding) / ratio;
  const size_t back_scale = nominal_back_buckets / ratio;
  if (back_scale == SIZE_MAX)
    return false;
  const size_t span = back_scale + 1u;

  /* Choice 0 reaches the contiguous [0, nominal_back_buckets) range. For a
   * low base-C digit d, choice 1 reaches the contiguous interval
   * d*(scale+1) + [0, floor((last_f_with_digit_d/C)/C)]. The intervals for
   * distinct d do not overlap above the choice-0 range. */
  size_t highest = nominal_back_buckets - 1u;
  size_t addressable = nominal_back_buckets;
  const size_t digits = num_front < ratio ? num_front : ratio;
  for (size_t digit = 0u; digit < digits; ++digit) {
    const size_t last_quotient = (num_front - 1u - digit) / ratio;
    const size_t interval_length_minus_one = last_quotient / ratio;
    if (digit != 0u && span > SIZE_MAX / digit)
      return false;
    const size_t first = digit * span;
    if (first > SIZE_MAX - interval_length_minus_one)
      return false;
    const size_t last = first + interval_length_minus_one;
    if (last > highest)
      highest = last;
    if (last >= nominal_back_buckets) {
      const size_t first_extra =
          first > nominal_back_buckets ? first : nominal_back_buckets;
      const size_t extra_minus_one = last - first_extra;
      if (extra_minus_one == SIZE_MAX)
        return false;
      const size_t extra = extra_minus_one + 1u;
      if (addressable > SIZE_MAX - extra)
        return false;
      addressable += extra;
    }
  }
  if (highest == SIZE_MAX)
    return false;
  *out = (bcf_crumb_geometry_t){
      .nominal_back_buckets = nominal_back_buckets,
      .back_scale = back_scale,
      .allocated_back_buckets = highest + 1u,
      .addressable_back_buckets = addressable,
  };
  return true;
}

/* Exact CRUMB-addressable fingerprint-slot capacity for a proposed geometry.
 * Physical bytes and bucket counts are reported separately. This is the shared
 * source of truth for public load normalization, sizing tests, and benchmarks
 * before a filter instance exists. */
static inline bool bcf_slot_capacity_for_geometry(const bcf_config_t *cfg,
                                                  size_t num_front,
                                                  size_t *out) {
  if (out == NULL)
    return false;
#if !defined(__CBMC__) || !defined(BCF_CBMC_ILP32_MUTATE_ZERO)
  *out = 0;
#endif
  if (cfg == NULL || num_front == 0)
    return false;
  bcf_crumb_geometry_t geometry;
#if defined(__CBMC__) && defined(BCF_CBMC_ILP32_CAPACITY_SUMMARY)
  /* The conditional ILP32 arithmetic theorem checks this actual caller.
   * Its geometry provider is bound explicitly by the harness; the earlier
   * exhaustive geometry slices supply the exact relation for composition. */
  extern bool bcf_cbmc_ilp32_geometry(uint8_t, size_t, bcf_crumb_geometry_t *);
  if (!bcf_cbmc_ilp32_geometry(cfg->front_back_ratio, num_front, &geometry))
#else
  if (!bcf_crumb_geometry_for_front_count(cfg->front_back_ratio, num_front,
                                           &geometry))
#endif
    return false;
#if defined(__CBMC__) && defined(BCF_CBMC_ILP32_CAPACITY_PRODUCT)
  /* Local guard/product proof: bind arbitrary operands at this cutpoint.
   * The later caller proofs establish the preceding control-flow contract. */
  extern void bcf_cbmc_ilp32_product_inputs(
      const bcf_config_t *, size_t *, bcf_crumb_geometry_t *, size_t *);
  bcf_cbmc_ilp32_product_inputs(cfg, &num_front, &geometry, out);
#endif
  if (cfg->front_capacity != 0 &&
#if defined(__CBMC__) && defined(BCF_CBMC_ILP32_MUTATE_FRONT_GUARD)
      num_front > SIZE_MAX / ((size_t)cfg->front_capacity + 1u))
#else
      num_front > SIZE_MAX / (size_t)cfg->front_capacity)
#endif
    return false;
  if (cfg->back_capacity != 0 &&
#if defined(__CBMC__) && defined(BCF_CBMC_ILP32_MUTATE_BACK_GUARD)
      geometry.addressable_back_buckets >
          SIZE_MAX / ((size_t)cfg->back_capacity + 1u))
#else
      geometry.addressable_back_buckets > SIZE_MAX / (size_t)cfg->back_capacity)
#endif
    return false;
#if defined(__CBMC__) && defined(BCF_CBMC_ILP32_CAPACITY_CONSUMER)
  /* Only the products are summarized. Their real guards and the final
   * addition remain above/below these calls. Earlier factor-specific leaves
   * qualify each substitution; the providers assert operand/frame binding. */
  extern size_t bcf_cbmc_ilp32_front_product(size_t, uint32_t, size_t *);
  extern size_t bcf_cbmc_ilp32_back_product(size_t, uint32_t, size_t *);
  size_t front = bcf_cbmc_ilp32_front_product(
      num_front, cfg->front_capacity, out);
  size_t back = bcf_cbmc_ilp32_back_product(
#if defined(BCF_CBMC_ILP32_MUTATE_SPAN)
      geometry.allocated_back_buckets,
#else
      geometry.addressable_back_buckets,
#endif
      cfg->back_capacity, out);
#else
#if defined(__CBMC__) && defined(BCF_CBMC_ILP32_MUTATE_FRONT_FACTOR)
  size_t front = num_front * ((size_t)cfg->front_capacity - 1u);
#else
  size_t front = num_front * (size_t)cfg->front_capacity;
#endif
  size_t back =
#if defined(__CBMC__) && defined(BCF_CBMC_ILP32_MUTATE_SPAN)
                geometry.allocated_back_buckets *
#else
                geometry.addressable_back_buckets *
#endif
#if defined(__CBMC__) && defined(BCF_CBMC_ILP32_MUTATE_BACK_FACTOR)
                ((size_t)cfg->back_capacity - 1u);
#else
                (size_t)cfg->back_capacity;
#endif
#endif
#if defined(__CBMC__) && defined(BCF_CBMC_ILP32_CAPACITY_PRODUCT)
  extern void bcf_cbmc_ilp32_product_capture(
      const bcf_config_t *, size_t, const bcf_crumb_geometry_t *,
      size_t, size_t, const size_t *);
  bcf_cbmc_ilp32_product_capture(cfg, num_front, &geometry, front, back, out);
  return true;
#endif
#if defined(__CBMC__) && defined(BCF_CBMC_ILP32_CAPACITY_ADD)
  /* Local add/store proof: the caller proves initialization and both product
   * preconditions before this arbitrary-product cutpoint is reached. */
  extern void bcf_cbmc_ilp32_add_inputs(
      const bcf_config_t *, size_t, const bcf_crumb_geometry_t *,
      size_t *, size_t *, size_t *);
  bcf_cbmc_ilp32_add_inputs(cfg, num_front, &geometry, &front, &back, out);
#endif
#if !defined(__CBMC__) || !defined(BCF_CBMC_ILP32_MUTATE_SUM)
  if (front > SIZE_MAX - back)
    return false;
#endif
  *out = front + back;
  return true;
}

/* ===========================================================================
 * Geometry helpers — compute required bytes for front/back bucket layouts.
 *
 * These are available when DRAUGR_BCF_TESTING is defined (set by benchmark
 * headers and test suites). They compute the minimum byte count needed to
 * store metadata plus element data without padding.
 *
 * front_required = ceil(meta_bits/8) + ceil(front_capacity * rem_bits / 8)
 * back_required  = ceil((minibuckets + back_capacity)/8)
 *                + ceil(back_capacity * (rem_bits + crumb_bits) / 8)
 * ===========================================================================
 */
/* Byte-exact stride for a front bucket given its element-slot count.
 * Bucket-local locking uses metadata padding and adds no physical slot.
 *
 * Returns false for invalid arguments or if the result is not representable.
 */
static inline bool bcf_required_front_bytes_size(const bcf_config_t *cfg,
                                                 uint32_t phys_slots,
                                                 size_t *out) {
  if (out == NULL)
    return false;
  *out = 0;
  if (cfg == NULL)
    return false;
#if SIZE_MAX < UINT64_MAX
  uint64_t front_meta_bits = bcf_config_front_meta_bits(cfg);
  if (front_meta_bits + 7u > (uint64_t)SIZE_MAX)
    return false;
#endif
  size_t meta_bytes = ((size_t)bcf_config_front_meta_bits(cfg) + 7u) / 8u;
  if (cfg->rem_bits != 0 &&
      (size_t)phys_slots > SIZE_MAX / (size_t)cfg->rem_bits)
    return false;
  size_t elem_bits = (size_t)phys_slots * (size_t)cfg->rem_bits;
  if (elem_bits > SIZE_MAX - 7u)
    return false;
  size_t elem_bytes = (elem_bits + 7u) / 8u;
  if (elem_bytes > SIZE_MAX - meta_bytes)
    return false;
  *out = meta_bytes + elem_bytes;
  return true;
}

static inline uint32_t bcf_required_front_bytes(const bcf_config_t *cfg) {
  size_t sz = 0;
  if (cfg == NULL ||
      !bcf_required_front_bytes_size(cfg, cfg->front_capacity, &sz) ||
      sz > UINT32_MAX)
    return 0;
  return (uint32_t)sz;
}

/* Byte-exact stride for backyard bucket given its *physical* element-slot
 * count.
 *
 * Same semantics as above but back elements contain both remainder and CRUMB
 * bits. The caller passes the physical element-slot count; the BCF52T lock
 * occupies metadata padding and never consumes an element slot.
 */
static inline bool bcf_required_back_bytes_size(const bcf_config_t *cfg,
                                                uint32_t phys_slots,
                                                size_t *out) {
  if (out == NULL)
    return false;
  *out = 0;
  if (cfg == NULL)
    return false;
#if SIZE_MAX < UINT64_MAX
  if ((uint64_t)cfg->minibuckets + cfg->back_capacity > (uint64_t)SIZE_MAX)
    return false;
#endif
  size_t back_meta_bits = (size_t)cfg->minibuckets + (size_t)cfg->back_capacity;
  if (back_meta_bits > SIZE_MAX - 7u)
    return false;
  size_t meta_bytes = (back_meta_bits + 7u) / 8u;
  uint32_t element_bits = bcf_config_back_element_bits(cfg);
  if (element_bits != 0 && (size_t)phys_slots > SIZE_MAX / (size_t)element_bits)
    return false;
  size_t elem_bits = (size_t)phys_slots * (size_t)element_bits;
  if (elem_bits > SIZE_MAX - 7u)
    return false;
  size_t elem_bytes = (elem_bits + 7u) / 8u;
  if (elem_bytes > SIZE_MAX - meta_bytes)
    return false;
  *out = meta_bytes + elem_bytes;
  return true;
}

static inline uint32_t bcf_required_back_bytes(const bcf_config_t *cfg) {
  size_t sz = 0;
  if (cfg == NULL ||
      !bcf_required_back_bytes_size(cfg, cfg->back_capacity, &sz) ||
      sz > UINT32_MAX)
    return 0;
  return (uint32_t)sz;
}

/* Shared allocation-region preflight used by fixed/variable-X constructors
 * and direct-merge scratch allocation. Keeping the calculation in uint64_t
 * makes the same logic directly provable against an explicit 32-bit
 * address-space limit. */
static inline bool bcf_region_bytes_for_limit(uint64_t bucket_count,
                                              uint32_t bucket_bytes,
                                              uint64_t byte_limit,
                                              uint64_t *out) {
  if (out == NULL || bucket_bytes == 0u)
    return false;
  *out = 0u;
  if (bucket_count > byte_limit / bucket_bytes)
    return false;
  *out = bucket_count * bucket_bytes;
  return true;
}

/* ============================================================================
 * BCF filter structure
 * ============================================================================
 */

struct bcf_filter;
typedef bool (*bcf_fixed_lookup_key_fn)(const struct bcf_filter *, uint64_t);
typedef bcf_err_t (*bcf_fixed_mutation_key_fn)(struct bcf_filter *, uint64_t);

typedef struct bcf_filter {
  bcf_config_t cfg;
  uint64_t num_front_buckets;
  uint64_t num_back_buckets;
  /* Immutable level-zero fingerprint layout plus current expansion depth. */
  uint32_t base_num_front_buckets;
#if defined(__x86_64__)
  uint8_t base_front_reciprocal_shift;
#endif
  /* Bounded x86: ceil(2^(64+shift)/(base_fronts*M)); other targets use
   * ceil(2^64/base_fronts).
   * Zero for one base front. Power-of-two reduction does not use this field. */
  uint64_t base_front_reciprocal;
  uint8_t base_rem_bits;
  uint8_t expansion_level;
  /* Current layouts store payload at bit zero. Keep these explicit bytes so
   * validation rejects corrupted geometry without wasting the alignment gap
   * before nb. */
  uint8_t front_data_bit_offset;
  uint8_t back_data_bit_offset;
  uint32_t nb;            /* ceil(nf / C): nominal groups plus partial tail */
  uint8_t *front_buckets; /* M_f * front_bucket_bytes */
  uint8_t *back_buckets;  /* M_b * back_bucket_bytes */
  /* Precomputed runtime constants (computed in bcf_internal_configured_create)
   */
  uint32_t front_meta_bits;    /* minibuckets + front_capacity */
  uint32_t back_meta_bits;     /* minibuckets + back_capacity */
  uint32_t front_element_bits; /* stored remainder width */
  uint32_t back_element_bits;  /* stored remainder + crumb width */
  uint32_t scale;              /* nb / C, used in backyard hash */
  /* Separate front/back bucket strides — avoids wasting front memory
   * or underallocating backyard storage when requirements differ. */
  uint32_t front_bucket_bytes;   /* actual stride for front buckets */
  uint32_t back_bucket_bytes;    /* actual stride for back buckets */
  size_t front_allocation_bytes; /* region rounded to 64-byte alignment */
  size_t back_allocation_bytes;  /* region rounded to 64-byte alignment */

  /* Construction-bound whole-key lookup leaf for optimized fixed-profile
   * generations. The BCF52T leaf may update bucket locks, but never changes
   * generation representation. Portable, testing, and proof builds retain
   * the common dispatcher. Reordering the zero-valued offset bytes above
   * keeps this pointer size-neutral. */
  bcf_fixed_lookup_key_fn fixed_lookup_key;
  /* Immutable whole-key mutation bindings for optimized BCF53/36 generations.
   * Construction installs ordinary fallbacks before selecting profile/level
   * leaves; adoption carries them with the candidate's representation. */
  bcf_fixed_mutation_key_fn fixed_insert_key;
  bcf_fixed_mutation_key_fn fixed_delete_key;

} bcf_filter_t;

/* Prevalidated geometry only: d > 0, 0 < rem_bits < 32, minibuckets > 0.
 * Every shifted base ordinal is below 2^n, n = 64-rem_bits. For D=d*M,
 * k >= n + ceil(log2 D) makes ceil(2^k/D) exact for that bound, without
 * an overestimate correction. D fits uint64; n <= 63 makes k <= 127 and
 * the coefficient representable in uint64. The two quotient operations
 * can therefore start independently from the shifted hash.
 * Power-of-two geometries retain their historical unused reciprocal. */
static inline uint64_t bcf_fixed_front_reciprocal_plan(
    const bcf_config_t *cfg, uint32_t d, uint8_t *shift) {
  *shift = 0u;
  if (d == 1u)
    return 0u;
#if defined(BCF_BOUNDED_FRONT_RECIPROCAL)
  if ((d & (d - 1u)) != 0u) {
    const uint64_t maximum = UINT64_MAX >> cfg->rem_bits;
    const uint64_t combined = (uint64_t)d * cfg->minibuckets;
    const uint32_t n = maximum == 0u
                           ? 0u
                           : 64u - (uint32_t)__builtin_clzll(maximum);
    const uint32_t d_bits = 64u - (uint32_t)__builtin_clzll(combined - 1u);
    const uint32_t k = n + d_bits < 64u ? 64u : n + d_bits;
    const __uint128_t basis = (__uint128_t)1u << k;
    *shift = (uint8_t)(k - 64u);
    return (uint64_t)((basis + combined - 1u) / combined);
  }
#else
  (void)cfg;
#endif
  return UINT64_MAX / d + UINT64_C(1);
}

/* base_front_count must be non-power-of-two, and front_quotient must lie in
 * the decoded base-front domain, not the full uint64_t range. Expanded
 * decoding reduces its ordinal to that same domain before calling. */
static inline uint64_t bcf_fixed_reduce_front_nonpower2(
    const bcf_filter_t *filter, uint64_t front_quotient) {
  const uint64_t base_front_count = filter->base_num_front_buckets;
#if defined(BCF_BOUNDED_FRONT_RECIPROCAL)
  const uint64_t domain_quotient =
      (uint64_t)(((__uint128_t)(front_quotient * filter->cfg.minibuckets) *
                  filter->base_front_reciprocal) >> 64u) >>
      filter->base_front_reciprocal_shift;
  return front_quotient - domain_quotient * base_front_count;
#elif defined(__SIZEOF_INT128__) && __SIZEOF_INT128__ >= 16 &&              \
      !defined(DRAUGR_BCF_TEST_FORCE_NO_UINT128)
  const uint64_t domain_quotient =
      (uint64_t)(((__uint128_t)front_quotient * filter->base_front_reciprocal)
                 >> 64u);
  uint64_t quotient_product = domain_quotient * base_front_count;
  if (quotient_product > front_quotient)
    quotient_product -= base_front_count;
  return front_quotient - quotient_product;
#else
  return front_quotient % base_front_count;
#endif
}

/* front_quotient = floor(base_ordinal/M). Since floor(base_ordinal/(M*F))
 * equals floor(front_quotient/F), reduction can start before that quotient
 * is available; F is the immutable base-front count.
 * Twenty paired AMD 9600X trials saved 2--3.5% dense fixed lookup cycles;
 * BCF36 retired the same instructions, with a shorter address dependency. */
static inline uint64_t bcf_fixed_reduce_ordinal_nonpower2(
    const bcf_filter_t *filter, uint64_t base_ordinal,
    uint64_t front_quotient) {
#if defined(BCF_BOUNDED_FRONT_RECIPROCAL)
  const uint64_t domain_quotient =
      (uint64_t)(((__uint128_t)base_ordinal * filter->base_front_reciprocal)
                 >> 64u) >>
      filter->base_front_reciprocal_shift;
  return front_quotient - domain_quotient * filter->base_num_front_buckets;
#else
  (void)base_ordinal;
  return bcf_fixed_reduce_front_nonpower2(filter, front_quotient);
#endif
}

static inline uint64_t bcf_fixed_reduce_ordinal(
    const bcf_filter_t *filter, uint64_t base_ordinal,
    uint64_t front_quotient) {
  const uint64_t base_front_count = filter->base_num_front_buckets;
  if ((base_front_count & (base_front_count - 1u)) == 0u)
    return front_quotient & (base_front_count - 1u);
  return bcf_fixed_reduce_ordinal_nonpower2(filter, base_ordinal,
                                           front_quotient);
}

typedef struct {
  bool found;
  uint8_t front_bucket_probes;
  uint8_t backyard_queries;
  uint8_t distinct_backyard_buckets;
} bcf_lookup_trace_t;

/* Quiescent characterization helper used by the consolidated benchmark.
 * It follows the production lookup classification outside the timed path. */
bcf_lookup_trace_t bcf_internal_trace_lookup(const bcf_filter_t *bf,
                                             uint64_t fingerprint);

/* Exhaustively validate geometry, unary metadata, counts, CRUMB
 * reconstruction, non-full-front isolation, and the prefix-tail invariant.
 * Runtime is linear in buckets plus stored fingerprints.
 *
 * WARNING: Validation requires quiescence — no concurrent inserts, deletes,
 * or lookups may be in progress. Concurrent mutation invalidates all
 * structural invariants mid-traversal and produces false negatives. */
bool bcf_filter_validate(const bcf_filter_t *bf);

/* Layout detection helpers for specialized implementations. */
static inline bool bcf_is_bcf53_front_layout(const bcf_filter_t *bf) {
  return bf != NULL && bf->cfg.minibuckets == BCF53_M &&
         bf->cfg.front_capacity == BCF53_FRONT_CAPACITY &&
         bf->front_element_bits == BCF53_REM_BITS &&
         bf->front_meta_bits == BCF53_META_BITS &&
         bf->front_data_bit_offset == 0;
}

static inline bool bcf_is_bcf36_front_layout(const bcf_filter_t *bf) {
  return bf != NULL && bf->cfg.minibuckets == BCF36_M &&
         bf->cfg.front_capacity == BCF36_FRONT_CAPACITY &&
         bf->front_element_bits == BCF36_REM_BITS &&
         bf->front_meta_bits == BCF36_META_BITS &&
         bf->front_data_bit_offset == 0;
}

/*
 * BCF53 specialized backyard layout:
 *   M             = 53
 *   element width = rem_bits + crumb_bits = 12
 *   back capacity = 35
 *   metadata      = M + back_capacity = 88 bits
 *
 * This is the published BCF53 backyard geometry. The predicate deliberately
 * checks every constant consumed by the fixed-width scalar kernel.
 */
static inline bool bcf_is_bcf53_back_layout(const bcf_filter_t *bf) {
  return bf != NULL && bf->cfg.minibuckets == BCF53_M &&
         bf->back_element_bits == BCF53_REM_BITS + BCF53_CRUMB_BITS &&
         bf->back_meta_bits == BCF53_M + BCF53_BACK_CAPACITY &&
         bf->cfg.back_capacity == BCF53_BACK_CAPACITY &&
         bf->back_data_bit_offset == 0;
}

static inline bool bcf_is_bcf36_back_layout(const bcf_filter_t *bf) {
  return bf != NULL && bf->cfg.minibuckets == BCF36_M &&
         bf->cfg.back_capacity == BCF36_BACK_CAPACITY &&
         bf->back_element_bits == BCF36_COMBINED_REM_BITS &&
         bf->back_meta_bits == BCF36_M + BCF36_BACK_CAPACITY &&
         bf->back_data_bit_offset == 0;
}

#ifdef DRAUGR_BCF_TESTING
/* Scalar reference for the selected BCF36 AVX-512 metadata edit. */
uint64_t bcf_test_fixed_delete_metadata_bit64(uint64_t metadata,
                                             uint32_t position);
/* Pure production count/mask helpers; native tests bind their ISA consumers. */
uint32_t bcf_test_fixed_delete_zero_count64(uint32_t ones);
uint32_t bcf_test_fixed_delete_second_delimiter64(uint64_t pair);
uint32_t bcf_test_fixed_partial36_payload_mask(uint32_t count);
uint64_t bcf_test_fixed_partial53_payload_mask(uint32_t start, uint32_t end);
uint64_t bcf_test_fixed_delete_metadata_hi_mask(void);
uint64_t bcf_test_fixed_insert_metadata_bit64(uint64_t metadata,
                                             uint32_t position);
/* Production insertion-table index; native byte tests bind the SIMD leaf. */
uint32_t bcf_test_fixed_insert53_shuffle_lane(uint32_t position,
                                              uint32_t lane);
uint32_t bcf_test_fixed36_full_count(uint32_t front_count);
/* Native BMI2 binding for the portable insertion formula above. */
uint64_t bcf_test_fixed_insert_metadata_pdep64(uint64_t metadata,
                                              uint32_t position);
uint64_t bcf_test_fixed_back_delete_byte_suffix(uint32_t byte);
uint64_t bcf_test_fixed_back_delete_half_byte(uint32_t index, uint32_t byte);
void bcf_test_metadata_insert_fixed(uint8_t metadata[16], uint32_t bits,
                                    uint32_t position);
/* Actual 103/87-bit writers; frame checks include the shared lock bit. */
void bcf_test_metadata_insert_threaded(uint8_t metadata[16], uint32_t bits,
                                       uint32_t position);
/* Proof hooks for the packed backyard overlap-safe movement primitive. */
void bcf_test_packed_shift_right(uint8_t *payload, uint32_t payload_bits,
                                 uint32_t first_bit, uint32_t used_bits,
                                 uint32_t distance);
void bcf_test_packed_shift_left(uint8_t *payload, uint32_t payload_bits,
                                uint32_t first_bit, uint32_t used_bits,
                                uint32_t distance);
bool bcf_test_bcf52t_lookup_scalar(bcf_filter_t *bf,
                                   uint64_t fingerprint);
bcf_query_result_t mini_filter_query_bcf52t_front_scalar(const uint8_t *bucket,
                                                         uint32_t m,
                                                         uint32_t remainder,
                                                         uint32_t bucket_bytes);
bool bcf_test_delete_bcf52t_front_scalar(
    uint8_t bucket[BCF52T_BUCKET_BYTES], uint32_t m, uint32_t remainder);
bool bcf_test_delete_bcf52t_front_selected(
    uint8_t bucket[BCF52T_BUCKET_BYTES], uint32_t m, uint32_t remainder);
bool bcf_test_delete_two_word_front(uint8_t bucket[64], uint32_t minis,
                                    uint32_t m, uint32_t remainder);
uint32_t bcf_test_find_bcf52t_front_match(const uint8_t bucket[64], uint32_t m,
                                         uint32_t remainder);

/* Wrapper: expose generic mini_filter_query with full parameter list. */
bcf_query_result_t
mini_filter_query_public(const uint8_t *bucket, uint32_t meta_bits, uint32_t M,
                         uint32_t capacity, uint32_t element_bits,
                         uint32_t rem_bits, uint32_t m, uint32_t remainder,
                         uint32_t bucket_bytes);

/* Diagnostic-only: returns true if both filters have empty backyards. */
bool bcf_backyards_empty(const bcf_filter_t *a, const bcf_filter_t *b);

/* Test-only: BCF53-specialized scalar front query for differential testing. */
bcf_query_result_t
mini_filter_query_bcf53_front_scalar(const uint8_t *bucket, uint32_t m,
                                     uint32_t remainder, uint32_t bucket_bytes,
                                     uint32_t data_bit_offset);

/* Test-only: BCF36-specialized scalar front query for differential testing.
 * data_bit_offset supports layouts with an element-region prefix; current
 * paper layouts pass zero. */
bcf_query_result_t
mini_filter_query_bcf36_front_scalar(const uint8_t *bucket, uint32_t m,
                                     uint32_t remainder, uint32_t bucket_bytes,
                                     uint32_t data_bit_offset);

#if defined(BCF_AARCH64_LE_NEON)
/* Paper-width AArch64 NEON BCF36 query, exposed for differential tests. */
bcf_query_result_t mini_filter_query_bcf36_front_neon(const uint8_t *bucket,
                                                      uint32_t m,
                                                      uint32_t remainder,
                                                      uint32_t bucket_bytes,
                                                      uint32_t data_bit_offset);
#endif

#if defined(DRAUGR_BCF_AVX2)
/* Test-visible paper-width AVX2 BCF36 query. The implementation has an AVX2
 * target attribute, so its callers need not be compiled globally for AVX2. */
bcf_query_result_t mini_filter_query_bcf36_front_avx2(const uint8_t *bucket,
                                                      uint32_t m,
                                                      uint32_t remainder,
                                                      uint32_t bucket_bytes,
                                                      uint32_t data_bit_offset);
#endif /* DRAUGR_BCF_AVX2 */

/* Test-only: BCF53/BCF36 specialized scalar backyard query for differential
 * testing. Scans published 12-bit/20-bit combined remainders in packed format.
 * Accepts back_bucket_bytes as the authoritative runtime stride, including
 * constructor-selected padding beyond the logical packed width.
 */
#if defined(DRAUGR_BCF_TESTING)
bcf_query_result_t
mini_filter_query_bcf53_back_scalar(const uint8_t *bucket, uint32_t m,
                                    uint32_t combined_remainder,
                                    uint32_t back_bucket_bytes);

bcf_query_result_t
mini_filter_query_bcf36_back_scalar(const uint8_t *bucket, uint32_t m,
                                    uint32_t combined_remainder,
                                    uint32_t back_bucket_bytes);

bcf_query_result_t
mini_filter_query_bcf52t_back_scalar(const uint8_t *bucket, uint32_t m,
                                     uint32_t combined_remainder,
                                     uint32_t back_bucket_bytes);

/* Test-only: Exhaustive metadata fast-path differential test.
 * Compares optimized meta_insert_one/meta_remove_one against bit-by-bit
 * independent scalar specifications for all supported metadata widths and
 * occupancies.
 * Runs 100,000 randomized operations to verify consistency. */
void test_meta_insert_remove_differential(void);
#endif
#endif /* DRAUGR_BCF_TESTING */

/* Result of a mini-bucket insert operation. */
typedef struct mini_insert_result mini_insert_result_t;
struct mini_insert_result {
  int evict_m;      /* Evicted mini-bucket index (-1 = none) */
  uint32_t evict_r; /* Evicted remainder (valid if evict_m >= 0) */
};

typedef mini_insert_result_t (*bcf53_partial_insert_fn)(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint32_t front_count, uint64_t metadata_lo, uint64_t metadata_hi);

mini_insert_result_t bcf53_front_partial_insert_portable(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint32_t front_count, uint64_t metadata_lo, uint64_t metadata_hi);
#if defined(__x86_64__) && defined(__GNUC__) && !defined(BCF_NO_BMI2)
mini_insert_result_t bcf53_front_partial_insert_bmi2(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint32_t front_count, uint64_t metadata_lo, uint64_t metadata_hi);
#endif

/* Selected level-zero fixed mutations own key decomposition through the
 * common partial-front commit. Their private leaf contract requires a
 * nonnull core: public wrappers validate handles, and the generation router
 * necessarily dereferences the core before dispatch. Full-front transactions
 * re-enter bcf_filter.c through the continuation declarations below so their
 * established transactional preflight remains the single source of truth.
 * BCF53 omits the redundant fixed-capacity count from that private boundary:
 * keeping its two-word metadata continuation within the six register
 * arguments avoids a stack argument on every ordinary mutation. */
typedef bcf_err_t (*bcf_fixed_base_insert_key_fn)(bcf_filter_t *bf,
                                                   uint64_t key);

bcf_err_t bcf53_base_insert_key_portable(bcf_filter_t *bf, uint64_t key);
bcf_err_t bcf36_base_insert_key_portable(bcf_filter_t *bf, uint64_t key);
#if defined(__x86_64__) && defined(__GNUC__) && !defined(BCF_NO_BMI2)
bcf_err_t bcf53_base_insert_key_bmi2(bcf_filter_t *bf, uint64_t key);
bcf_err_t bcf36_base_insert_key_bmi2(bcf_filter_t *bf, uint64_t key);
#if defined(DRAUGR_BCF_AVX2)
bcf_err_t bcf53_base_insert_key_avx2(bcf_filter_t *bf, uint64_t key);
bcf_err_t bcf36_base_insert_key_avx2(bcf_filter_t *bf, uint64_t key);
#endif
#if defined(DRAUGR_BCF_AVX512)
void bcf_fixed_hot_prepare_avx512(void);
void bcf53_replace_insert_avx512(uint8_t *bucket, uint32_t pos,
                                 uint32_t victim, uint32_t r);
void bcf36_replace_insert_avx512(uint8_t *bucket, uint32_t pos,
                                 uint32_t victim, uint32_t r);
void bcf53_front_replace_payload_avx512(bcf_filter_t *bf, uint32_t f,
                                        uint32_t removed_index,
                                        uint32_t insert_index,
                                        uint32_t promoted_remainder);
void bcf36_front_replace_payload_avx512(bcf_filter_t *bf, uint32_t f,
                                        uint32_t removed_index,
                                        uint32_t insert_index,
                                        uint32_t promoted_remainder);
void bcf36_back_remove_payload_avx512(bcf_filter_t *bf, uint32_t b,
                                      uint32_t removed_index);
void bcf53_back_remove_payload_avx512(bcf_filter_t *bf, uint32_t b,
                                      uint32_t removed_index);
bcf_err_t bcf53_base_insert_key_avx512(bcf_filter_t *bf, uint64_t key);
bcf_err_t bcf36_base_insert_key_avx512(bcf_filter_t *bf, uint64_t key);
/* Private ordered-batch entry: bf is a stable BCF36 level-zero generation;
 * f, m and r are canonical coordinates within its geometry. This raw entry
 * does not grow the generation; the caller handles FULL with the original key. */
bcf_err_t bcf36_base_insert_decoded_avx512(bcf_filter_t *bf,
                                         uint32_t f, uint32_t m, uint32_t r);
#endif
#endif

bcf_err_t bcf53_base_insert_full_continuation(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint64_t metadata_lo, uint64_t metadata_hi);
/* Selected legal level-zero front: front_count must be exactly 28. */
bcf_err_t bcf36_base_insert_full_continuation(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint32_t front_count, uint64_t metadata);

typedef mini_insert_result_t (*bcf36_partial_insert_fn)(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint32_t front_count, uint64_t metadata);

mini_insert_result_t bcf36_front_partial_insert_portable(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint32_t front_count, uint64_t metadata);
#if defined(__x86_64__) && defined(__GNUC__) && !defined(BCF_NO_BMI2)
mini_insert_result_t bcf36_front_partial_insert_bmi2(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint32_t front_count, uint64_t metadata);
#endif

typedef bool (*bcf36_partial_delete_fn)(bcf_filter_t *bf, uint32_t f,
                                        uint32_t m, uint32_t r,
                                        uint32_t front_count,
                                        uint64_t metadata);

bool bcf36_front_partial_delete_portable(bcf_filter_t *bf, uint32_t f,
                                         uint32_t m, uint32_t r,
                                         uint32_t front_count,
                                         uint64_t metadata);
#if defined(__x86_64__) && defined(__GNUC__) && !defined(BCF_NO_BMI2)
bool bcf36_front_partial_delete_bmi2(bcf_filter_t *bf, uint32_t f,
                                     uint32_t m, uint32_t r,
                                     uint32_t front_count,
                                     uint64_t metadata);
#endif

typedef bcf_err_t (*bcf_fixed_base_delete_key_fn)(bcf_filter_t *bf,
                                                   uint64_t key);
bcf_err_t bcf53_base_delete_key_portable(bcf_filter_t *bf, uint64_t key);
bcf_err_t bcf36_base_delete_key_portable(bcf_filter_t *bf, uint64_t key);
#if defined(__x86_64__) && defined(__GNUC__) && !defined(BCF_NO_BMI2)
bcf_err_t bcf53_base_delete_key_bmi2(bcf_filter_t *bf, uint64_t key);
bcf_err_t bcf36_base_delete_key_bmi2(bcf_filter_t *bf, uint64_t key);
#if defined(DRAUGR_BCF_AVX2)
bcf_err_t bcf53_base_delete_key_avx2(bcf_filter_t *bf, uint64_t key);
bcf_err_t bcf36_base_delete_key_avx2(bcf_filter_t *bf, uint64_t key);
#endif
#if defined(DRAUGR_BCF_AVX512)
bcf_err_t bcf53_base_delete_key_avx512(bcf_filter_t *bf, uint64_t key);
bcf_err_t bcf36_base_delete_key_avx512(bcf_filter_t *bf, uint64_t key);
bcf_err_t bcf36_base_delete_key_general_avx512(bcf_filter_t *bf, uint64_t key);
/* Private ordered-batch entry: bf is a stable BCF36 level-zero generation;
 * f, m and r are canonical coordinates within its geometry. */
bcf_err_t bcf36_base_delete_decoded_avx512(bcf_filter_t *bf,
                                         uint32_t f, uint32_t m, uint32_t r);
#ifdef DRAUGR_BCF_TESTING
bcf_err_t bcf_test_bcf53_insert_start_avx512(bcf_filter_t *bf, uint64_t key);
#endif
#endif
#endif
bcf_err_t bcf53_base_delete_full_continuation(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint64_t metadata_lo, uint64_t metadata_hi);
bcf_err_t bcf36_base_delete_full_continuation(
    bcf_filter_t *bf, uint32_t f, uint32_t m, uint32_t r,
    uint32_t front_count, uint64_t metadata);

/* BCF52T's locked level-zero deletion uses this compact promotion scan.
 * UINT64_MAX means absent; successful results pack m, remainder, physical
 * index, bucket count, and unary zero position into one internal word. */
uint64_t bcf52t_base_promotion_candidate_packed(const bcf_filter_t *bf,
                                                uint32_t back_bucket,
                                                uint32_t crumb);

#ifdef DRAUGR_BCF_TESTING
/* Test-only: BCF53/BCF36 specialized scalar helpers for insert/delete.
 * Exported only when DRAUGR_BCF_TESTING is defined for differential testing.
 */

/* Generic insert helper for differential testing. data_bit_offset is the
 * runtime element-region offset. */
mini_insert_result_t
mini_filter_insert(uint8_t *bucket, uint32_t meta_bits, uint32_t minibuckets,
                   uint32_t front_capacity, uint32_t element_bits,
                   uint32_t rem_bits, uint32_t m, uint32_t r,
                   uint32_t bucket_bytes, uint32_t front_count,
                   uint32_t data_bit_offset);

mini_insert_result_t mini_filter_insert_bcf53_front_scalar(
    uint8_t *bucket, uint32_t m, uint32_t r, uint32_t front_count,
    uint32_t bucket_bytes, uint32_t data_bit_offset);
mini_insert_result_t mini_filter_insert_bcf36_front_scalar(
    uint8_t *bucket, uint32_t m, uint32_t r, uint32_t front_count,
    uint32_t bucket_bytes, uint32_t data_bit_offset);
mini_insert_result_t bcf_test_insert_bcf52t_front_scalar(
    uint8_t bucket[BCF52T_BUCKET_BYTES], uint32_t m, uint32_t remainder,
    uint32_t count);
bool mini_filter_delete_bcf53_front_scalar(uint8_t *bucket, uint32_t m,
                                           uint32_t r, uint32_t bucket_bytes,
                                           uint32_t data_bit_offset);
bool mini_filter_delete_bcf36_front_scalar(uint8_t *bucket, uint32_t m,
                                           uint32_t r, uint32_t bucket_bytes,
                                           uint32_t data_bit_offset);

/* Generic mini-filter delete with data_bit_offset — dispatches based on config
 * at runtime. Used for differential testing against specialized
 * implementations. data_bit_offset supports an optional element-region
 * prefix; current paper layouts pass zero. */
bool mini_filter_delete(uint8_t *bucket, uint32_t meta_bits, uint32_t M,
                        uint32_t capacity, uint32_t element_bits,
                        uint32_t rem_bits, uint32_t m, uint32_t remainder,
                        uint32_t bucket_bytes, uint32_t data_bit_offset);
#endif

/* CRUMB inverse helper - recover front bucket from backyard element.
 *
 * Given a backyard element's crumb (digit << 1 | choice) and back_bucket index,
 * recover the corresponding front bucket index f.
 *
 * Validation performed:
 *   - bf != NULL
 *   - front_bucket_out != NULL
 *   - back_bucket < num_back_buckets
 *   - crumb digit < C (the front/back ratio)
 *
 * Verification performed:
 *   - For choice == 0: forward hash from recovered f must return same b0, c0
 *   - For choice == 1: iterate c0 and verify forward hash returns same b1, c1
 *
 * Returns:
 *   - Valid front bucket index on success
 *   - UINT32_MAX on validation failure (invalid inputs or failed verification)
 *
 * Used for:
 *   - Testing CRUMB hash correctness
 *   - Direct-shuffled merge implementation
 *   - Deep validation of backyard entries
 */
#ifdef DRAUGR_BCF_TESTING
bool bcf_backyard_to_front_bucket(const bcf_filter_t *bf, uint32_t back_bucket,
                                  uint32_t crumb, uint32_t *front_bucket_out);
#endif

/* Exact multiset cardinality derived from the unary bucket metadata.
 *
 * This is a global O(number-of-buckets) operation. The filter must be
 * quiescent while it runs; in particular, bcf52t_count() must not overlap
 * inserts, deletes, queries, reset, expansion, merge, or destruction. Keeping
 * cardinality derived avoids a shared counter cache line on every mutation. */
size_t bcf_filter_count(const bcf_filter_t *bf);
static inline size_t bcf_filter_front_bucket_count(const bcf_filter_t *bf) {
  return bf != NULL ? (size_t)bf->num_front_buckets : 0;
}

/* Total number of CRUMB-addressable fingerprint slots. Physical allocation
 * can include unreachable interior buckets to preserve direct CRUMB indices;
 * use logical_bytes()/allocated_bytes() for memory accounting. */
static inline size_t bcf_filter_slot_capacity(const bcf_filter_t *bf) {
  if (bf == NULL)
    return 0;
  size_t capacity = 0u;
  return bcf_slot_capacity_for_geometry(&bf->cfg,
                                        (size_t)bf->num_front_buckets,
                                        &capacity)
             ? capacity
             : 0u;
}

/* Load factor: multiset cardinality divided by CRUMB-addressable fixed-record
 * slots. It is a normalization metric, not a bounded-choice admission
 * guarantee. */
static inline double bcf_filter_load_factor(const bcf_filter_t *bf) {
  size_t slots = bcf_filter_slot_capacity(bf);
  if (slots == 0)
    return 0.0;
  return (double)bcf_filter_count(bf) / (double)slots;
}
/* ============================================================================
 * Memory accounting — two complementary views
 *
 * 1. Allocated (engineering): total bytes actually reserved from the OS,
 *    including the filter struct and aligned front/back bucket allocations.
 *
 * 2. Logical (paper): the complete fixed bucket strides, including unused
 *    bits inside the paper's cache-line buckets, but excluding the filter
 *    object and allocator alignment rounding.
 *
 * ===========================================================================
 */

/* Total allocated bytes (includes filter object and bucket allocations). */
size_t bcf_filter_allocated_bytes(const bcf_filter_t *bf);

/* Logical front+back bucket bytes (includes fixed bucket padding, excludes the
 * filter object and allocator rounding). */
size_t bcf_filter_logical_bytes(const bcf_filter_t *bf);

/* ============================================================================
 * Bits per item and paper space efficiency
 *
 * Two orthogonal metrics are available:
 *
 *   bcf_filter_logical_bits_per_item(bf, count)
 *     = logical_bytes × 8 ÷ item_count
 *
 *   bcf_filter_allocated_bits_per_item(bf, count)
 *     = allocated_bytes × 8 ÷ item_count  (engineering overhead)
 *
 * Both return 0.0 when item_count == 0 or bf == NULL.
 *
 * For geometry-based "bits per slot" before any population, callers should
 * compute it directly:
 *   logical_bytes * 8 / ((uint64_t)num_front_buckets * cfg.front_capacity)
 *
 * ===========================================================================
 */

/* Logical bits per stored item: logical bytes × 8 ÷ item_count.
 * Empty filter → 0.0. */
double bcf_filter_logical_bits_per_item(const bcf_filter_t *bf,
                                        size_t item_count);

/* Engineering metric: total allocated bytes × 8 ÷ item_count.
 * Empty filter → 0.0. */
double bcf_filter_allocated_bits_per_item(const bcf_filter_t *bf,
                                          size_t item_count);

/* Breadcrumb Filters paper space efficiency:
 * item_count × log2(1 / false_positive_rate) ÷ (logical bytes × 8).
 * The caller supplies the false-positive rate used for the comparison.
 * Invalid inputs (NULL, zero items, or a rate outside (0, 1)) return 0.0. */
double bcf_filter_paper_space_efficiency(const bcf_filter_t *bf,
                                         size_t item_count,
                                         double false_positive_rate);

/* ============================================================================
 * Enumeration
 * ============================================================================
 * Enumerate all stored fingerprints. The caller provides a callback that is
 * invoked for each fingerprint. The callback receives the fingerprint value
 * and a user-provided context pointer.
 *
 * Returns BCF_OK on success. The filter must not be modified during
 * enumeration.
 */
bcf_err_t bcf_filter_enumerate(const bcf_filter_t *bf, bcf_fingerprint_fn fn,
                               void *ctx);
bcf_err_t bcf53_enumerate(const struct bcf53_t *bf, bcf_fingerprint_fn fn, void *ctx);
bcf_err_t bcf36_enumerate(const struct bcf36_t *bf, bcf_fingerprint_fn fn, void *ctx);
bcf_err_t bcf52t_enumerate(const struct bcf52t_t *bf, bcf_fingerprint_fn fn,
                           void *ctx);

/* ============================================================================
 * Merge
 * ============================================================================
 * Merge two BCFs into a new filter. Both input filters must have the same
 * level, base fingerprint lineage, and configuration. Neither is modified.
 * The output is the next expansion level: twice as many front mini-filters,
 * the same M and bucket capacities, and one fewer remainder bit.
 *
 * Returns the merged filter, or NULL on failure.
 * The caller is responsible for destroying the result.
 *
 * CONCURRENCY: BCF52T global operations (merge, expand, enumerate) require a
 * quiescent filter. They allocate or traverse whole bucket arrays and are not
 * concurrent operations. BCF53 and BCF36 are single-threaded per object.
 * ===========================================================================
 */
/* The retained fixed-core merge defaults to canonical enumeration/reinsertion.
 * A successful result contains the exact input multiset union, including
 * duplicate multiplicity.
 * This is the conservative construction, not the direct local-front merge;
 * the policy comparison is recorded beside bcf_filter_merge's definition. */
bcf_filter_t *bcf_filter_merge(const bcf_filter_t *bf1,
                               const bcf_filter_t *bf2, bcf_err_t *err);

/* Merge mode selector — choose which merge algorithm to use. */
typedef enum {
  BCF_MERGE_REINSERT = 0,       /* Enumerate and insert in source order */
  BCF_MERGE_DIRECT_ORDERED = 1, /* Direct transform; exact fixed tail assignment */
  BCF_MERGE_DIRECT_SHUFFLED = 2 /* Direct transform; shuffled tail replay */
} bcf_merge_mode_t;

/* Explicit merge with mode selection.
 *
 * Allows benchmarks and tests to choose a specific merge algorithm without
 * changing the public enumeration-and-reinsertion default.
 *
 * Parameters:
 *   a: first input filter (must not be NULL)
 *   b: second input filter (must not be NULL)
 *   mode: which merge algorithm to use
 *
 * Returns:
 *   New merged filter on success, NULL on failure. `err`, when non-NULL,
 *   receives BCF_OK on success or the failure category.
 *   Caller is responsible for destroying the returned filter.
 *
 * Mode behavior:
 *   BCF_MERGE_REINSERT — calls bcf_filter_merge_reinsert()
 *   BCF_MERGE_DIRECT_ORDERED — calls bcf_filter_merge_direct_ordered()
 *   BCF_MERGE_DIRECT_SHUFFLED — calls bcf_filter_merge_direct_shuffled()
 *   Any other value — returns NULL without modifying inputs
 */
bcf_filter_t *bcf_filter_merge_ex(const bcf_filter_t *a, const bcf_filter_t *b,
                                  bcf_merge_mode_t mode, bcf_err_t *err);

#ifdef DRAUGR_BCF_TESTING
size_t bcf_test_merge_source_scans(void);
unsigned bcf_test_merge_block_entry(unsigned key);
bcf_err_t bcf_test_merge_run_assignment(size_t count, size_t capacity,
                                        const size_t *demand,
                                        const uint32_t *a, const uint32_t *b,
                                        size_t *take0);

/* Diagnostic backyard record and enumeration helper. */

/* Backyard record: one entry from a backyard bucket with reconstructed front
 * bucket. Used by direct-shuffled merge to group entries before merging.
 *
 * Layout:
 *   f            — reconstructed front-yard bucket index
 *   m            — mini-bucket index (0..minibuckets-1)
 *   r            — remainder value
 *   source_back  — which back bucket this came from (for debugging)
 *   combined     — crumb << rem_bits | r (the raw packed element value)
 */
typedef struct {
  uint32_t f;
  uint32_t m;
  uint32_t r;
  uint32_t source_back;
  uint32_t combined;
} bcf_back_record_t;

/* Collect all backyard entries from a filter into an array of
 * bcf_back_record_t.
 *
 * Scans all backyard buckets, decodes each element, reconstructs the front
 * bucket via bcf_backyard_to_front_bucket(), and appends a record.
 *
 * Returns BCF_OK on success, BCF_ERR_INTEGRITY if any crumb is invalid,
 * BCF_ERR_ALLOC if memory allocation fails.
 *
 * Caller must free *out_records when done.
 */
bcf_err_t collect_backyard_records(const bcf_filter_t *bf,
                                   bcf_back_record_t **out_records,
                                   size_t *out_count);
#endif

#ifdef DRAUGR_BCF_TESTING
/* White-box representation used by direct front-bucket writer tests. */
typedef struct {
  uint32_t m;
  uint32_t r;
} bcf_front_pair_t;

/* Testing-only wrapper that writes sorted (m,r) pairs directly into a front
 * bucket with correct metadata.
 *
 * Precondition: pairs must be sorted by (m,r) ascending, n <= front_capacity,
 * all pairs[i].m < cfg->minibuckets.
 *
 * Postcondition: bucket contains exactly n elements with correct unary
 * metadata.
 */
void write_front_pairs_direct(bcf_filter_t *out, uint32_t f,
                              const bcf_front_pair_t *pairs, size_t n);
#endif

/* BCF36 query-kind tracker — reports which execution kernel was last used
 * for a BCF36 front-yard query.  Always visible; accessor function is
 * gated by DRAUGR_BCF_TESTING.                                         */
typedef enum {
  BCF36_QUERY_UNKNOWN = -1,
  BCF36_QUERY_GENERIC,
  BCF36_QUERY_SCALAR_SPECIALIZED,
  BCF36_QUERY_AVX2,
  BCF36_QUERY_AVX512,
  BCF36_QUERY_NEON
} bcf36_query_kernel_t;

/* ============================================================================
 * Testing helpers (only visible when DRAUGR_BCF_TESTING is defined)
 * ===========================================================================
 */
#ifdef DRAUGR_BCF_TESTING
typedef struct {
  uint64_t front_insert;
  uint64_t direct_overflow;
  uint64_t eviction;
  uint64_t choose_b0;
  uint64_t choose_b1;
  uint64_t one_choice_full;
  uint64_t both_choices_full;
  uint64_t promotion_b0;
  uint64_t promotion_b1;
  uint64_t backyard_delete_b0;
  uint64_t backyard_delete_b1;
  uint64_t query_front_hit;
  uint64_t query_pruned_absent;
  uint64_t query_max_r_scan;
  uint64_t query_back_probe;
  uint64_t query_back_hit;
  uint64_t query_back_miss;
  uint64_t query_back_probe_b0;
  uint64_t query_back_probe_b1;
  uint64_t query_back_hit_b0;
  uint64_t query_back_hit_b1;
} bcf_test_operation_events_t;

typedef enum {
  BCF_TEST_QUERY_FAMILY_53,
  BCF_TEST_QUERY_FAMILY_36,
  BCF_TEST_QUERY_FAMILY_52T,
  BCF_TEST_QUERY_FAMILY_COUNT
} bcf_test_query_family_t;

typedef enum {
  BCF_TEST_QUERY_KERNEL_SCALAR,
  BCF_TEST_QUERY_KERNEL_AVX2,
  BCF_TEST_QUERY_KERNEL_AVX512,
  BCF_TEST_QUERY_KERNEL_NEON,
  BCF_TEST_QUERY_KERNEL_COUNT
} bcf_test_query_kernel_t;

typedef struct {
  uint64_t calls[BCF_TEST_QUERY_FAMILY_COUNT][BCF_TEST_QUERY_KERNEL_COUNT];
} bcf_test_query_kernel_counts_t;

/* Thread-local branch evidence for the current operation. Instrumentation is
 * absent from production builds. */
void bcf_test_operation_events_reset(void);
bcf_test_operation_events_t bcf_test_operation_events_get(void);
void bcf_test_query_kernel_counts_reset(void);
bcf_test_query_kernel_counts_t bcf_test_query_kernel_counts_get(void);

/* Deterministic concurrency scheduling.  A test installs the callback before
 * creating workers and removes it after joining them.  The callback executes
 * while the indicated bucket locks are held; it may therefore wait on a test
 * condition variable to force otherwise rare schedules.  This interface and
 * every call site are absent when DRAUGR_BCF_TESTING is not defined. */
typedef enum {
  BCF_TEST_SCHEDULE_INSERT,
  BCF_TEST_SCHEDULE_LOOKUP,
  BCF_TEST_SCHEDULE_DELETE
} bcf_test_schedule_operation_t;

typedef enum {
  BCF_TEST_SCHEDULE_FRONT_LOCKED,
  BCF_TEST_SCHEDULE_BACKS_LOCKED,
  BCF_TEST_SCHEDULE_BEFORE_UNLOCK
} bcf_test_schedule_phase_t;

typedef void (*bcf_test_schedule_hook_t)(
    bcf_test_schedule_operation_t operation, bcf_test_schedule_phase_t phase,
    bool dynamic_x, uint32_t front, uint32_t back_low, uint32_t back_high,
    uint32_t thread_tag, void *context);

void bcf_test_schedule_install(bcf_test_schedule_hook_t hook, void *context);
void bcf_test_schedule_remove(void);
void bcf_test_schedule_set_thread_tag(uint32_t tag);
void bcf_test_schedule_point(bcf_test_schedule_operation_t operation,
                             bcf_test_schedule_phase_t phase, bool dynamic_x,
                             uint32_t front, uint32_t back_low,
                             uint32_t back_high);

/* Fixed level-zero orchestration entry points used only for differential
 * refinement checks against the generic decoded core. */
bcf_err_t bcf_test_insert_bcf53_base(bcf_filter_t *bf, uint32_t f, uint32_t m,
                                     uint32_t r);
bcf_err_t bcf_test_insert_bcf36_base(bcf_filter_t *bf, uint32_t f, uint32_t m,
                                     uint32_t r);
bcf_err_t bcf_test_insert_bcf52t_base(bcf_filter_t *bf, uint32_t f, uint32_t m,
                                      uint32_t r);
bcf_err_t bcf_test_delete_bcf53_base(bcf_filter_t *bf, uint32_t f, uint32_t m,
                                     uint32_t r);
bcf_err_t bcf_test_delete_bcf36_base(bcf_filter_t *bf, uint32_t f, uint32_t m,
                                     uint32_t r);
bcf_err_t bcf_test_delete_bcf52t_base(bcf_filter_t *bf, uint32_t f, uint32_t m,
                                      uint32_t r);

/* Return last BCF36 query kernel (DRAUGR_BCF_TESTING).                  */
bcf36_query_kernel_t bcf_test_bcf36_last_query_kernel(void);

/* Quiescent test-only dispatch override. -1 restores host auto-detection;
 * 0 selects scalar, 1 AVX2, and 2 AVX-512. Unsupported selections fail. */
bool bcf_test_runtime_dispatch_select(int kernel);
/* Same selection, but model a CPU without BMI2; never enables an ISA. */
bool bcf_test_runtime_dispatch_select_without_bmi2(int kernel);
/* Same selection, but model AVX-512BW without the optional VBMI extension. */
bool bcf_test_runtime_dispatch_select_without_avx512vbmi(int kernel);
void bcf_test_bcf53_vbmi_promotion_calls_reset(void);
uint64_t bcf_test_bcf53_vbmi_promotion_calls_get(void);

/* Selected production fixed level-zero front verdict, before backyard
 * orchestration. Requires valid unary metadata and, for BCF52T, either an
 * isolated test image or ownership of its front lock. */
bcf_query_result_t bcf_test_query_fixed_base(const bcf_filter_t *bf,
                                             uint32_t m, uint32_t r);
/* Same contract for the packed front of an expanded fixed profile. */
bcf_query_result_t bcf_test_query_fixed_expanded(const bcf_filter_t *bf,
                                                uint32_t m, uint32_t r);

/* --- BCF36 kernel-kind tracking — present/absent/backyard tri-state ----- */
/* set / get last-query kernel kind (BCF36 front-yard path only).           */
void bcf_test_set_bcf36_last_kernel(bcf36_query_kernel_t kind);
/* --- Element access via test helpers ---
 *
 * Each helper resolves the per-bucket pointer, applies the runtime
 * data_bit_offset, and delegates to the offset-aware element reader.
 *
 * bcf_test_read/write_front_element — operate on front_bucket[f]
 *   using bf->front_data_bit_offset.
 * bcf_test_read/write_back_element  — operate on back_bucket[b]
 *   using bf->back_data_bit_offset.
 */
uint32_t bcf_test_read_front_element(const bcf_filter_t *bf,
                                     uint32_t f, /* front-bucket index */
                                     uint32_t logical_slot);
void bcf_test_write_front_element(bcf_filter_t *bf, uint32_t f,
                                  uint32_t logical_slot, uint32_t value);
uint32_t bcf_test_read_back_element(const bcf_filter_t *bf,
                                    uint32_t b, /* back-bucket index */
                                    uint32_t logical_slot);
void bcf_test_write_back_element(bcf_filter_t *bf, uint32_t b,
                                 uint32_t logical_slot, uint32_t value);

/* Read the metadata-padding lock bit of a front or back bucket.
 * Uses __atomic_load_n for controlled concurrent observations.
 * Returns 0xFF on out-of-bounds indices. */
uint8_t bcf_test_lock_byte(const bcf_filter_t *bf,
                           uint32_t is_front, /* 1 = front, 0 = back */
                           uint32_t index);

/* ── Bucket-count accessors (testing-only) ─────────────────────────
 *
 * These expose the production unary-meta-reader that counts total
 * elements from the unified M+C-bit metadata layout, so benchmarks
 * never maintain their own parser.
 *
 * Parameters:
 *   bf    — filter instance  (front or back bucket bytes)
 *   addr  — base pointer of the bucket memory
 *   meta_bits — metadata width in bits
 *   M     — number of mini-buckets
 *
 * Returns element count consistent with bcf_filter_count(). */
uint32_t bcf_test_bucket_count(const void *addr, uint32_t meta_bits,
                               uint32_t M);
bool bcf_test_metadata_view(const uint8_t *metadata, uint32_t meta_bits,
                            uint32_t zero_index, uint32_t *count,
                            uint32_t *zero_position);
bool bcf_test_metadata_descriptor(const uint8_t *metadata, uint32_t meta_bits,
                                  uint32_t mini_buckets, uint32_t mini_bucket,
                                  uint32_t *count, uint32_t *start,
                                  uint32_t *length, uint32_t *max_m);
/* Width-masked adjacent separators; missing ranks leave outputs unchanged. */
bool bcf_test_bcf36_residual_pair(const uint8_t metadata[8], uint32_t bits,
                                 uint32_t rank, uint32_t *previous,
                                 uint32_t *current);
/* Valid BCF36 unary image and m < 36: exercise the actual fixed-width
 * selectors used by full-front match discovery and promotion commit. */
bool bcf_test_bcf36_metadata_selection(const uint8_t metadata[8], uint32_t m,
                                      uint32_t *zero, uint32_t *start,
                                      uint32_t *length);
/* Exact 103/104-bit front-query range, including legacy malformed sentinels. */
bool bcf_test_two_word_lookup_range(const uint8_t metadata[13], uint32_t bits,
                                   uint32_t m, uint32_t *start,
                                   uint32_t *length);
/* Legal BCF36 unary image: exercise the AArch64 lookup range selector. */
bool bcf_test_bcf36_lookup_range(const uint8_t metadata[8], uint32_t m,
                                uint32_t *start, uint32_t *length);
/* Nonempty legal BCF36 unary image: exercise insertion's terminal selector. */
bool bcf_test_bcf36_metadata_terminal(const uint8_t metadata[8], uint32_t count,
                                     uint32_t *m, uint32_t *start,
                                     uint32_t *length, uint32_t *zero);
/* Legal full BCF53 front, and legal BCF53 backyard respectively. These use
 * the same terminal expression / snapshot selector as the fixed insert path. */
bool bcf_test_bcf53_metadata_terminal(const uint8_t metadata[13],
                                     uint32_t *m, uint32_t *start,
                                     uint32_t *length, uint32_t *zero);
bool bcf_test_bcf53_back_metadata_selection(const uint8_t metadata[11],
                                            uint32_t m, uint32_t *zero,
                                            uint32_t *start);
/* Actual AVX-512 ownership projection, masked to count live records.
 * Requires a readable nonconcurrent64-byte image and count in [0,35].
 * Returns false without changing slots for invalid input/unsupported ISA. */
bool bcf_test_bcf53_owned_slots(const uint8_t bucket[64], uint32_t crumb,
                               uint32_t count, uint64_t *slots);
/* Exact AVX2 and AVX-512 packed12/20 equality bitmap in physical slot order, including
 * inactive slots. Requires a readable nonconcurrent 64-byte image. The actual
 * query intersects its unary run; this seam tests the predicate independently. */
bool bcf_test_fixed_backyard_matches(const uint8_t bucket[64], bool wide,
                                     uint32_t value, uint64_t *slots);
/* Actual selected exact-mask/unary-run consumer on a legal bucket image. */
bool bcf_test_fixed_backyard_query(const uint8_t bucket[64], bool wide,
                                  uint32_t m, uint32_t value,
                                  bcf_query_result_t *result);
#ifdef __CBMC__
/* Proof-only access to the concrete scalar selector, without endian loading. */
uint32_t bcf_test_select_set_portable(uint64_t word, uint32_t rank);
bool bcf_test_metadata_zero104(uint64_t lo, uint64_t hi, uint32_t rank,
                                uint32_t *position);
bool bcf_test_metadata_zero103(uint64_t lo, uint64_t hi, uint32_t rank,
                               uint32_t *position);
#ifdef BCF_CBMC_TERMINAL_SCAN
void bcf_test_terminal_scan(uint8_t bucket[64], bool threaded);
#endif
bool bcf_test_metadata_zero88(uint64_t lo, uint32_t hi, uint32_t rank,
                               uint32_t *position);
void bcf_test_metadata_transfer_fixed(uint8_t metadata[16], uint32_t profile,
                                      uint32_t remove_pos, uint32_t insert_pos);
void bcf_test_scalar_storage(uint8_t *dst, const uint8_t *src,
                              uint32_t meta_bits, bool commit);
void bcf_test_scalar_edit(uint8_t *meta, uint32_t meta_bits, uint32_t pos,
                           bool insert);
#endif
static inline uint32_t bcf_test_front_bucket_count(const bcf_filter_t *bf,
                                                   uint32_t f_idx) {
  return bcf_test_bucket_count(bf->front_buckets +
                                   f_idx * bf->front_bucket_bytes,
                               bf->front_meta_bits, bf->cfg.minibuckets);
}
static inline uint32_t bcf_test_back_bucket_count(const bcf_filter_t *bf,
                                                  uint32_t b_idx) {
  return bcf_test_bucket_count(bf->back_buckets +
                                   (size_t)b_idx * bf->back_bucket_bytes,
                               bf->back_meta_bits, bf->cfg.minibuckets);
}

/* Test accessor for per-mini-bucket front count.
 *
 * Wraps the internal front_mini_bucket_count() so benchmarks and tests can
 * inspect mini-bucket occupancy without knowing internal byte offsets.
 * Only available when DRAUGR_BCF_TESTING is enabled.                 */
#ifdef DRAUGR_BCF_TESTING
extern uint32_t bcf_test_front_mini_bucket_count(const bcf_filter_t *bf,
                                                 uint32_t f_idx,
                                                 uint32_t m_idx);
extern uint32_t bcf_test_back_mini_bucket_count(const bcf_filter_t *bf,
                                                uint32_t b_idx, uint32_t m_idx);
/* Bind the actual threaded L0 lookup arithmetic for tuple qualification. */
bool bcf_test_fixed_lookup_base_52t(const bcf_filter_t *core, uint64_t key,
                                    uint32_t tuple[3]);
bool bcf_test_fixed_decode_pair(bcf_profile_id_t profile,
                                const bcf_filter_t *bf, uint64_t fingerprint,
                                uint32_t reference[3], uint32_t direct[3]);
#endif

/* Test accessor for front-yard max_m/max_r pair.
 *
 * Reads the highest non-empty mini-bucket (max_m) and the maximum
 * remainder found inside that mini-bucket (max_r), mirroring
 * front_max_pair_with_offset() internals.  Uses bf->front_data_bit_offset
 * so it works correctly for every published layout.
 *
 * Returns true iff the bucket has at least one element;
 * sets *out_max_m = *out_max_r = 0 when empty.
 */
bool bcf_test_front_max_pair(const bcf_filter_t *bf, uint32_t f_idx,
                             uint32_t *out_max_m, uint32_t *out_max_r);

/* Testing-only reachability gate.
 *
 * Enumerates every stored fingerprint, then queries each unique fingerprint.
 * Returns false on the first lookup miss, printing:
 *   - the missed fingerprint (hex)
 *   - decoded (f, m, r) components
 *   - multiplicity of that key in the enumeration
 *
 * Intended for CI / regression gates: zero stored-but-unreachable
 * fingerprints required. Slower than bcf_filter_validate() because
 * it performs O(n) lookups; call only at quiescent checkpoints.
 */
bool bcf_filter_validate_reachability(const bcf_filter_t *bf);

/* Direct backyard-tail trace (DRAUGR_BCF_TESTING only). */
typedef struct {
  size_t placement_attempts;
  size_t placement_successes;
  size_t source_groups;
  size_t scratch_records;
  size_t staged_tail_records;
} bcf_merge_tail_trace_t;

void bcf_test_reset_merge_tail_trace(void);
bool bcf_test_get_merge_tail_trace(bcf_merge_tail_trace_t *out);

/* Testing-only force hook: makes a direct-shuffled merge fail before placing
 * its staged backyard records, before either greedy or exact placement.
 *
 * QUIESCENT-ONLY: callers must set this only while no merge is in
 * progress; no locking is performed.                                 */
void bcf_test_force_merge_tail_failure(int enabled);
/* Skip the greedy tail replay and exercise the production exact fallback. */
void bcf_test_force_merge_exact_fallback(int enabled);
/* Inject one callback reinsertion error into expansion or the public
 * reinsertion merge; BCF_OK disables it. QUIESCENT-ONLY test infrastructure. */
void bcf_test_force_expand_insert_error(bcf_err_t error);
void bcf_test_force_merge_insert_error(bcf_err_t error);
/* Exchange the one-shot front-only merge failure. Returning BCF_OK after a
 * merge confirms that the injected value was consumed by the fast path. */
bcf_err_t bcf_test_exchange_direct_front_merge_error(bcf_err_t error);
/* Fail the selected managed-generation migration callback once. `ordinal` is
 * one-based; zero disables the hook. It is thread-local and quiescent-only. */
void bcf_test_force_generation_migrate_error(size_t ordinal, bcf_err_t error);
bcf_err_t bcf_test_expand_error_precedence(bcf_err_t enumeration_error,
                                           bcf_err_t callback_error);
#endif /* DRAUGR_BCF_TESTING */

/* Explicit fallback merge: enumerate both inputs and reinsert into output.
 *
 * This is the simple, correct merge implementation that:
 *   - Rejects NULL inputs
 *   - Rejects incompatible configurations
 *   - Allocates the next paper expansion level
 *   - Enumerates all elements from both inputs into the output
 *   - Preserves duplicates (if key exists in both inputs, it's inserted twice)
 *   - Returns NULL on any enumeration or insertion failure
 *
 * On success:
 *   - derived output cardinality equals the sum of both inputs
 *   - exhaustive validation passes
 */
bcf_filter_t *bcf_filter_merge_reinsert(const bcf_filter_t *a,
                                        const bcf_filter_t *b);

/* Deterministic direct next-level merge. Canonical fingerprints from both
 * inputs form each child's exact prefix by merging source runs. Fixed
 * profiles assign overflow by owner demand before encoding backyards. */
bcf_filter_t *bcf_filter_merge_direct_ordered(const bcf_filter_t *a,
                                              const bcf_filter_t *b);

/* Direct-shuffled next-level merge. It uses the same canonical partition as
 * the deterministic mode and content-seeded shuffling for the staged
 * backyard tail before paper-style greedy placement. Normal work is linear
 * in the input size. If greedy placement fails, an exact two-choice assignment
 * is attempted; that exceptional recovery can be superlinear. */
bcf_filter_t *bcf_filter_merge_direct_shuffled(const bcf_filter_t *bf1,
                                               const bcf_filter_t *bf2);

#ifdef DRAUGR_BCF_TESTING
/* Test/proof boundary for the direct merge's level transition. It invokes the
 * production tuple transform without exposing its private record layout. */
bool bcf_test_direct_merge_transform_tuple(const bcf_config_t *cfg,
                                           uint32_t front, uint32_t minibucket,
                                           uint32_t remainder,
                                           uint32_t *next_front,
                                           uint32_t *next_minibucket,
                                           uint32_t *next_remainder);
/* Test/proof boundary for the generic direct-growth transform.  `delta`
 * applies the production register-only map without constructing buckets. */
bool bcf_test_direct_growth_transform_tuple(const bcf_config_t *cfg,
                                            uint32_t delta, uint32_t front,
                                            uint32_t minibucket,
                                            uint32_t remainder,
                                            uint32_t *target_front,
                                            uint32_t *target_minibucket,
                                            uint32_t *target_remainder);
#endif

/* Expand by doubling the number of front mini-filters and borrowing one
 * remainder bit. This is Draugr's enumerate-and-reinsert implementation of
 * the BCF expansion transform; direct partitioning is retained as a
 * differential oracle.
 *
 * CONCURRENCY: See merge; expansion requires a quiescent source filter.
 * ===========================================================================
 */
/* Expand from (nf,M,r) to (2*nf,M,r-1). Canonical mixed-radix fingerprints
 * remain unchanged; only their current-level decomposition changes.
 *
 * Returns a NEW expanded filter; the source is unmodified.
 * Returns NULL with err set on failure (allocation, geometry limits,
 * or rem_bits ≤ 1).
 *
 * Repeated expansion is supported until rem_bits reaches one.
 */
bcf_filter_t *bcf_filter_expand(const bcf_filter_t *bf, bcf_err_t *err);
/* Draugr's enumerate-and-reinsert implementation of the BCF expansion
 * transform. */
bcf_filter_t *bcf_filter_expand_reinsert(const bcf_filter_t *bf,
                                         bcf_err_t *err);
/* Direct next-level partition candidate retained for differential testing. */
bcf_filter_t *bcf_filter_expand_direct(const bcf_filter_t *bf, bcf_err_t *err);

/* ============================================================================
 * Hash helpers (exposed for testing)
 *
 * These decompose a fingerprint into (front_bucket, mini_bucket, remainder)
 * according to the BCF configuration.
 * ============================================================================
 */

/* Level-aware mixed-radix conversion. Decode canonicalizes arbitrary input
 * fingerprints to this filter's immutable base domain and then applies the
 * current expansion split. Encode returns the canonical representative of a
 * validated current-level tuple. */
bool bcf_filter_decode_fingerprint(const bcf_filter_t *bf, uint64_t fingerprint,
                                   uint32_t *front, uint32_t *mini,
                                   uint32_t *remainder);
bool bcf_filter_encode_fingerprint(const bcf_filter_t *bf, uint32_t front,
                                   uint32_t mini, uint32_t remainder,
                                   uint64_t *fingerprint);

/* Compute front-yard bucket index from fingerprint. Returns 0 for NULL or
 * incomplete/invalid decomposition geometry. */
uint32_t bcf_front_bucket(const bcf_config_t *cfg, uint64_t fingerprint);

/* Compute mini-bucket index from fingerprint. Returns 0 for invalid geometry.
 */
uint32_t bcf_mini_bucket(const bcf_config_t *cfg, uint64_t fingerprint);

/* Compute remainder from fingerprint. Returns 0 for invalid geometry. */
uint32_t bcf_remainder(const bcf_config_t *cfg, uint64_t fingerprint);

/* CRUMB hashing: map front-yard bucket to two backyard buckets and crumbs.
 * Returns (b0, b1, c0, c1) where b0/b1 are backyard bucket indices and
 * c0/c1 are crumb values encoded as (digit << 1) | choice.
 *   c0 = (last_digit_of_f_in_base_C << 1) | 0   (for h1)
 *   c1 = (first_digit_of_b0_in_base_C << 1) | 1 (for h2)
 * Invalid geometry or arithmetic overflow zeroes all outputs. If any output
 * pointer is NULL, the function returns without writing any output. */
void bcf_frontyard_to_backyard_hash(
    const bcf_config_t *cfg, uint32_t front_bucket,
    uint32_t scale, /* precomputed: floor(B/C); callers MUST pass bf->scale */
    uint32_t *b0, uint32_t *b1, uint32_t *c0, uint32_t *c1);

/* Extract the digit (log2(C) bits) from a crumb value. */
static inline uint32_t bcf_crumb_digit(uint32_t crumb) {
  (void)crumb; /* Crumb digit = crumb >> 1; */
  return crumb >> 1;
}

/* Extract the choice (1 bit) from a crumb value: 0 = h1, 1 = h2. */
static inline uint32_t bcf_crumb_choice(uint32_t crumb) { return crumb & 1u; }

/* ============================================================================
 * Low-level bit I/O helpers (used internally by the filter, exported for
 * testing)
 * ============================================================================
 */
extern uint64_t bits_get(const uint8_t *src, uint32_t pos, uint32_t n,
                         uint32_t max_bits);
extern void bits_set(uint8_t *dst, uint32_t pos, uint32_t n, uint64_t val,
                     uint32_t max_bits);

/* ============================================================================
 * BCF52T: Concurrent BCF variant with per-bucket locking
 * ===========================================================================
 * Published geometry:
 *   C  = 8,  log2(C) = 3 (front/back ratio),
 *   M  = 52 (mini-buckets),
 *   rem_bits = 8 (frontend element width),
 *   crumb_bits = 4 (combined backyard element width = 12 bits),
 *   BCF52T_BUCKET_BYTES = 64 (one cache line).
 *
 * The bcf52t_* API always uses its metadata-padding lock inside the bucket.
 *
 * Bucket geometry:
 *     Front:  M + 51   = 103 bits metadata → 13 B
 *     Elems:  51 × 8   = 408 bits          → 51 B
 *     Back :  M + 35   =  87 bits metadata → 11 B
 *     Elems:  35 × 12  =  420 bits        → 53 B
 *     Stride  = max(13+51, 11+53) = 64 bytes.
 *
 * The first padding bit after each tier's unary
 *     metadata is the lock. No element slot is reserved.
 *
 * The cfg.front_capacity / cfg.back_capacity fields are set to the
 * logical values so that public-facing APIs always
 * return consistent counts regardless of lock variant.
 *
 * The runtime derives the actual stride from cfg.bucket_bytes, not from
 * capacity-plus-lock-slot arithmetic. No silent enlargement occurs.
 * ===========================================================================
 */
/* ---- Fixed bucket stride (bytes) ----
 *
 * This value is computed once for correctness and then used verbatim by
 * every code path. No path may add or subtract bytes.
 *
 * Front: ceil(103/8) + 51 = 13 + 51 = 64 B.
 *
 * Backyard:
 *   meta_back = ceil(87 / 8)  = 11 B
 *   elements  = ceil(35 × 12 / 8) = 53 B
 *   stride    = 11 + 53 = 64 B.
 * ============================================================================
 */
/* ---- Static geometry assertions ---- */
#ifdef __cplusplus
#define DRAUGR_BCF_STATIC_ASSERT static_assert
#else
#define DRAUGR_BCF_STATIC_ASSERT _Static_assert
#endif
DRAUGR_BCF_STATIC_ASSERT(((BCF52T_M + BCF52T_FRONT_CAPACITY) + 7) / 8 +
                       ((BCF52T_FRONT_CAPACITY * BCF52T_REM_BITS) + 7) / 8 <=
                   BCF52T_BUCKET_BYTES,
               "BCF52T front-yard must fit in fixed bucket");
DRAUGR_BCF_STATIC_ASSERT(((BCF52T_M + BCF52T_BACK_CAPACITY) + 7) / 8 +
                       ((BCF52T_BACK_CAPACITY *
                         (BCF52T_REM_BITS + BCF52T_CRUMB_BITS)) +
                        7) /
                           8 <=
                   BCF52T_BUCKET_BYTES,
               "BCF52T backyard must fit in fixed bucket");
#undef DRAUGR_BCF_STATIC_ASSERT

/* ============================================================================
 * BCF52T: Padding-bit bucket-local locking
 * ===========================================================================
 */

/* Bucket-local lock helpers for BCF52T.
 *
 * These functions manipulate the first unused padding bit in the final
 * unary-metadata byte. Metadata shifts preserve all padding bits.
 *
 * Lock state occupies metadata padding and is disjoint from element data.
 */
extern void bcf52t_lock_front_bucket(bcf_filter_t *bf, uint32_t f);
extern void bcf52t_unlock_front_bucket(bcf_filter_t *bf, uint32_t f);
extern void bcf52t_lock_back_bucket(bcf_filter_t *bf, uint32_t b);
extern void bcf52t_unlock_back_bucket(bcf_filter_t *bf, uint32_t b);

/* Private, thread-local accounting used only by the lock-contention benchmark
 * configuration. Production builds compile no accounting into either lock
 * acquisition path. */
typedef struct {
  uint64_t acquisitions;
  uint64_t failed_acquisitions;
  uint64_t maximum_failures;
} bcf_lock_benchmark_stats_t;
#ifdef DRAUGR_BCF_LOCK_BENCHMARK
void bcf_fixed_lock_benchmark_reset(void);
void bcf_fixed_lock_benchmark_read(bcf_lock_benchmark_stats_t *out);
void bcf_x_lock_benchmark_reset(void);
void bcf_x_lock_benchmark_read(bcf_lock_benchmark_stats_t *out);
#endif

/* Managed growth is cold, but its trigger-to-return latency is an important
 * public-interface cost.  These counters are enabled only by
 * DRAUGR_BCF_GROWTH_BENCHMARK; ordinary builds expose zeroed snapshots without
 * adding timing work to the growth transaction.  All durations are sums for
 * the most recently reset calling thread, so a retry across candidate levels
 * remains observable without pretending that it was one allocation. */
typedef struct {
  uint64_t writer_wait_ns;
  uint64_t allocation_ns;
  uint64_t drain_ns;
  uint64_t retry_ns;
  uint64_t migration_ns;
  uint64_t validation_ns; /* Full debug audit; zero in NDEBUG builds. */
  uint64_t pending_insert_ns;
  uint64_t commit_reclaim_ns;
  uint64_t discard_ns;
  /* From the first close request through the matching reopen. This includes
   * drain, reconstruction, the debug audit when enabled, pending insertion,
   * and adoption. */
  uint64_t closed_admission_ns;
  uint64_t candidate_count;
  uint64_t discarded_candidate_count;
} bcf_growth_benchmark_stats_t;
void bcf_fixed_growth_benchmark_reset(void);
void bcf_fixed_growth_benchmark_read(bcf_growth_benchmark_stats_t *out);
void bcf_x_growth_benchmark_reset(void);
void bcf_x_growth_benchmark_read(bcf_growth_benchmark_stats_t *out);

/* Optional managed-merge path accounting. `replay_records_submitted` is the
 * logical input size presented to replay across all attempts, not a claim
 * that each attempt committed that many records. */
typedef struct {
  uint64_t levels_attempted;
  uint64_t candidates_allocated;
  uint64_t delta_attempts, delta_rebuilds;
  uint64_t delta_touched, cloned_bytes, delta_packed, base_back_decoded;
  uint64_t delta_examined, delta_moves;
  uint64_t active_buckets, max_cycle_rank, certified_cores, flow_calls;
  uint64_t infeasible_tails, assign_ns, flow_ns;
  uint64_t x_blocked, x_moves, x_capped, x_searches, x_reassigned, x_max_tie, x_pairs;
  uint64_t x_compile_ns;
  uint64_t run_attempts, front_attempts, sparse_attempts, x_current_attempts;
  uint64_t packed_parents, source_back_visits, source_back_scans, source_back_decoded;
  uint64_t source_back_records, tail_records, split_runs;
  uint64_t alias_groups, combined_groups, peeled_edges, cyclic_components, simple_cycles;
  uint64_t direct_attempts;
  uint64_t direct_successes;
  uint64_t direct_full_failures;
  uint64_t replay_attempts;
  uint64_t replay_full_failures;
  uint64_t target_full_failures;
  uint64_t direct_records_committed;
  uint64_t replay_records_submitted;
  uint64_t peak_candidate_owned_bytes;
} bcf_merge_benchmark_stats_t;

/* Shared adjacent-run permutations for the BMI2 fixed and X packers. */
extern const uint16_t bcf_merge_blocks[2048];
#ifdef DRAUGR_BCF_MERGE_BENCHMARK
bcf_merge_benchmark_stats_t *bcf_fixed_merge_benchmark_counters(void);
bcf_merge_benchmark_stats_t *bcf_x_merge_benchmark_counters(void);
#endif
void bcf_fixed_merge_benchmark_reset(void);
void bcf_fixed_merge_benchmark_read(bcf_merge_benchmark_stats_t *out);
void bcf_x_merge_benchmark_reset(void);
void bcf_x_merge_benchmark_read(bcf_merge_benchmark_stats_t *out);
#ifdef DRAUGR_BCF_TESTING
int bcf_test_bcf52t_retry_increment(int retries);
bool bcf_test_bcf52t_try_lock_byte(uint8_t *lock, uint8_t mask);
void bcf_test_bcf52t_unlock_byte(uint8_t *lock, uint8_t mask);
#endif

/* ============================================================================
 * Physical geometry helpers — config & filter-instance slot accounting
 * ===========================================================================
 */

/* Compute the number of physical element-slots that fit inside a front
 * bucket with given cfg and stride. Bucket-local BCF52T locking occupies a
 * metadata padding bit and therefore does not consume an element slot.
 *
 *   remaining = bucket_bytes − ceil(meta_bits / 8)
 *   phys      = floor(remaining × 8 / element_bits)
 *
 * Returns zero on arithmetic overflow.
 */
static inline uint32_t
bcf_physical_front_slots_that_fit(const bcf_config_t *cfg,
                                  uint32_t bucket_bytes) {
  if (cfg == NULL)
    return 0;
#if SIZE_MAX < UINT64_MAX
  uint64_t front_meta_bits = bcf_config_front_meta_bits(cfg);
  if (front_meta_bits + 7u > (uint64_t)SIZE_MAX)
    return 0;
#endif
  size_t meta_b = ((size_t)bcf_config_front_meta_bits(cfg) + 7u) / 8u;
  if (meta_b >= bucket_bytes)
    return 0;
  size_t remaining = (size_t)bucket_bytes - meta_b;
  if (remaining > SIZE_MAX / 8u)
    return 0;
  size_t avail = remaining * 8u;
  /* Avoid division by zero and shift saturation. */
  if (cfg->rem_bits == 0)
    return 0;
  size_t slots = avail / cfg->rem_bits;
  return slots <= UINT32_MAX ? (uint32_t)slots : 0;
}

/* Same calculation for backyard buckets. */
static inline uint32_t bcf_physical_back_slots_that_fit(const bcf_config_t *cfg,
                                                        uint32_t bucket_bytes) {
  if (cfg == NULL)
    return 0;
#if SIZE_MAX < UINT64_MAX
  if ((uint64_t)cfg->minibuckets + cfg->back_capacity > (uint64_t)SIZE_MAX)
    return 0;
#endif
  size_t back_meta = (size_t)cfg->minibuckets + cfg->back_capacity;
  if (back_meta > SIZE_MAX - 7u)
    return 0;
  size_t meta_b = (back_meta + 7u) / 8u;
  if (meta_b >= bucket_bytes)
    return 0;
  size_t remaining = (size_t)bucket_bytes - meta_b;
  if (remaining > SIZE_MAX / 8u)
    return 0;
  size_t avail = remaining * 8u;
  uint32_t element_bits = bcf_config_back_element_bits(cfg);
  if (element_bits == 0)
    return 0;
  size_t slots = avail / element_bits;
  return slots <= UINT32_MAX ? (uint32_t)slots : 0;
}

/* Lock state occupies a padding bit in the metadata byte, never an element
 * slot. Physical and logical element-slot counts are therefore identical. */
static inline uint32_t bcf_front_physical_slots(const bcf_filter_t *bf) {
  if (bf == NULL)
    return 0;
  return bf->cfg.front_capacity;
}

static inline uint32_t bcf_back_physical_slots(const bcf_filter_t *bf) {
  if (bf == NULL)
    return 0;
  return bf->cfg.back_capacity;
}


#if defined(DRAUGR_BCF_CORE_IMPLEMENTATION) && !defined(DRAUGR_BCF_TESTING)
#define DRAUGR_BCF_INTERNAL_LINKAGE static __attribute__((unused))
#else
#define DRAUGR_BCF_INTERNAL_LINKAGE
#endif

DRAUGR_BCF_INTERNAL_LINKAGE bcf_filter_t *
bcf_internal_configured_create(const bcf_config_t *cfg, size_t capacity);

/* Allocation-free generation dimensions. Output contains no owned pointers;
 * allocation sizes include cache-line rounding. Failure clears the output. */
bcf_err_t bcf_internal_configured_plan(const bcf_config_t *cfg, size_t capacity,
                                     bcf_filter_t *out);
/* Construct any representable level directly from immutable base geometry.
 * No intermediate generation is built, and no records are inserted. */
bcf_err_t bcf_internal_target_plan(const bcf_config_t *base, size_t fronts,
                                 uint32_t level, bcf_filter_t *out);
bcf_filter_t *bcf_internal_target_create(const bcf_config_t *base, size_t fronts,
                                       uint32_t level, bcf_err_t *err);
bcf_filter_t *bcf_internal_target_create_tracked(const bcf_config_t *base,
    size_t fronts, uint32_t level, bcf_err_t *err, size_t *peak_bytes);
bcf_err_t bcf_internal_generation_init(bcf_filter_t *out,
                                      const bcf_config_t *base, size_t fronts,
                                      uint32_t level);
/* Private generation ownership. adopt requires an exclusively owned candidate
 * shell and quiescence of the embedded live core; it consumes the candidate. */
void bcf_internal_generation_dispose(bcf_filter_t *core);
void bcf_internal_generation_destroy(bcf_filter_t *core);
void bcf_internal_generation_adopt(bcf_filter_t *live, bcf_filter_t *candidate);
/* Quiescent private accessors for kernel tests/diagnostics, not public API. */
bcf_filter_t *bcf53_internal_core(struct bcf53_t *);
bcf_filter_t *bcf36_internal_core(struct bcf36_t *);
bcf_filter_t *bcf52t_internal_core(struct bcf52t_t *);
const bcf_filter_t *bcf53_internal_core_const(const struct bcf53_t *);
const bcf_filter_t *bcf36_internal_core_const(const struct bcf36_t *);
const bcf_filter_t *bcf52t_internal_core_const(const struct bcf52t_t *);
/* Fixed-generation benchmark/test entry points: no managed admission, growth,
 * or generation ownership. The matching profile and a stable core lifetime are
 * caller preconditions. BCF52T retains its embedded bucket locks. */
#define BCF_DECLARE_STATIC_KERNELS(prefix, qualifier_)                        \
  bcf_err_t prefix##_internal_insert_static(bcf_filter_t *, uint64_t);        \
  bool prefix##_internal_lookup_static(qualifier_ bcf_filter_t *, uint64_t);  \
  bcf_err_t prefix##_internal_delete_static(bcf_filter_t *, uint64_t);        \
  uint64_t prefix##_internal_batch_query_static(qualifier_ bcf_filter_t *,   \
                                                const uint64_t *, size_t)
BCF_DECLARE_STATIC_KERNELS(bcf53, const);
BCF_DECLARE_STATIC_KERNELS(bcf36, const);
BCF_DECLARE_STATIC_KERNELS(bcf52t, );
#undef BCF_DECLARE_STATIC_KERNELS
bcf_err_t bcf_internal_generation_replay(bcf_filter_t *target,
                                       uint64_t canonical);
/* V1 parsing has already established canonical validity and monotonic order.
 * These private reconstruction leaves consume a reader without allocating a
 * stream-sized staging array.  A retryable FULL leaves target private. */
typedef bcf_err_t (*bcf_internal_fixed_record_reader_fn)(void *, size_t,
                                                          uint64_t *);
typedef bcf_err_t (*bcf_internal_x_record_reader_fn)(
    void *, size_t, bcf_x_fingerprint_t *);
bcf_err_t bcf_internal_restore_sorted_fixed(
    bcf_filter_t *target, bcf_internal_fixed_record_reader_fn reader,
    void *context, size_t count);
/* May partially populate an unpublished target on error. Source is unchanged;
 * caller discards the failed candidate, never publishes or reuses its prefix. */
bcf_err_t bcf_internal_generation_migrate(const bcf_filter_t *source,
                                        bcf_filter_t *target);
/* Direct single-source growth reconstruction.  It seeds an empty, higher
 * private target from source fronts, then replays source backyards through
 * the ordinary placement path.  A retryable BCF_ERR_FULL leaves target
 * private and may be followed by canonical replay after reset. */
bcf_err_t bcf_internal_generation_migrate_direct(const bcf_filter_t *source,
                                                 bcf_filter_t *target);
/* Quiescent compatible generations at one level, private destination.
 * Use the caller's delta count to budget local relocation. On an
 * unresolved spill, reassign the complete tail in the same allocation. */
bcf_err_t bcf_internal_generation_merge_delta(const bcf_filter_t *base,
                                             const bcf_filter_t *delta,
                                             size_t delta_count,
                                             bcf_filter_t *out);
/* Paper-inspired fixed merge primitive. Both sources must be at the same
 * level and target must be their private, empty next-level generation.
 * Fixed profiles recover owned overflow before choosing child prefixes.
 * The caller discards the candidate on error and owns fallback policy. */
bcf_err_t bcf_internal_generation_merge_runs(
    const bcf_filter_t *left, const bcf_filter_t *right,
    bcf_filter_t *target);
/* Experimental fused construction for 2..16 compatible, equal-level,
 * quiescent inputs. The caller supplies an empty private target up to
 * four levels higher and discards it on failure. Repeated inputs count. */
bcf_err_t bcf_internal_merge_many(const bcf_filter_t *const *inputs, unsigned n,
                                  bcf_filter_t *out);
/* Same target relation, with bounded stack scratch. Seed from source
 * fronts and replay the residual records for byte-capped construction. */
bcf_err_t bcf_internal_generation_merge_direct_fronts(
    const bcf_filter_t *left, const bcf_filter_t *right,
    bcf_filter_t *target);
/* Generalized fixed merge. Unlike the relation-specific next-level
 * fast path, sources may have different levels and target may be any valid
 * common later level. It uses bounded sparse source-front groups, then
 * replays physical source backyards through the established placement path. */
bcf_err_t bcf_internal_generation_merge_direct_sparse(
    const bcf_filter_t *left, const bcf_filter_t *right,
    bcf_filter_t *target);
DRAUGR_BCF_INTERNAL_LINKAGE void
bcf_internal_configured_destroy(bcf_filter_t *bf);
/* Private candidate reset is shared by the managed controller's same-level
 * replay fallback.  It is allocation-free and clears every bucket byte. */
bcf_err_t bcf_internal_configured_reset(bcf_filter_t *bf);
DRAUGR_BCF_INTERNAL_LINKAGE bcf_err_t
bcf_internal_insert_unlocked(bcf_filter_t *bf, uint64_t fingerprint);
DRAUGR_BCF_INTERNAL_LINKAGE bool
bcf_internal_lookup_unlocked(const bcf_filter_t *bf, uint64_t fingerprint);
DRAUGR_BCF_INTERNAL_LINKAGE bcf_err_t
bcf_internal_delete_unlocked(bcf_filter_t *bf, uint64_t fingerprint);

DRAUGR_BCF_INTERNAL_LINKAGE bcf_err_t bcf_internal_insert_decoded(
    bcf_filter_t *bf, uint32_t front, uint32_t mini, uint32_t remainder);
DRAUGR_BCF_INTERNAL_LINKAGE bool bcf_internal_lookup_decoded(
    const bcf_filter_t *bf, uint32_t front, uint32_t mini, uint32_t remainder);
DRAUGR_BCF_INTERNAL_LINKAGE bcf_err_t bcf_internal_delete_decoded(
    bcf_filter_t *bf, uint32_t front, uint32_t mini, uint32_t remainder);

DRAUGR_BCF_INTERNAL_LINKAGE bcf_err_t
bcf_internal_insert_bcf52t(bcf_filter_t *bf, uint64_t fingerprint);
DRAUGR_BCF_INTERNAL_LINKAGE bool
bcf_internal_lookup_bcf52t(bcf_filter_t *bf, uint64_t fingerprint);
DRAUGR_BCF_INTERNAL_LINKAGE bcf_err_t
bcf_internal_delete_bcf52t(bcf_filter_t *bf, uint64_t fingerprint);
DRAUGR_BCF_INTERNAL_LINKAGE bcf_err_t bcf_internal_insert_bcf52t_decoded(
    bcf_filter_t *bf, uint32_t front, uint32_t mini, uint32_t remainder);
DRAUGR_BCF_INTERNAL_LINKAGE bool bcf_internal_lookup_bcf52t_decoded(
    bcf_filter_t *bf, uint32_t front, uint32_t mini, uint32_t remainder);
DRAUGR_BCF_INTERNAL_LINKAGE bcf_err_t bcf_internal_delete_bcf52t_decoded(
    bcf_filter_t *bf, uint32_t front, uint32_t mini, uint32_t remainder);

#undef DRAUGR_BCF_INTERNAL_LINKAGE

#if defined(DRAUGR_BCF_TESTING) && defined(DRAUGR_BCF_RUNTIME_DISPATCH)
/* Quiescent-only controls for deterministically exercising the one-time
 * dispatch publication race. These are internal test hooks, never public API. */
void bcf_internal_test_dispatch_race_arm(void);
void bcf_internal_test_dispatch_spurious_once(void);
bool bcf_internal_test_dispatch_race_claimed(void);
uint32_t bcf_internal_test_dispatch_race_waiters(void);
void bcf_internal_test_dispatch_race_release(void);
int bcf_runtime_dispatch_get_selected_kernel(void);
#endif

/* Two-choice backyard capacity-assignment solver.
 *
 * Models the exact max-flow problem used by the standalone Python checker
 * (scripts/check_bcf_merge_assignment.py): n_left demand nodes each with a
 * demand and two candidate bucket choices; n_right bucket nodes sharing a
 * single uniform capacity.  Solves with Dinic and reports per-demand-node
 * take0 amounts plus aggregate statistics.
 */
#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    BCF_MERGE_ASSIGN_OK = 0,      /* valid graph, fully satisfied demand   */
    BCF_MERGE_ASSIGN_INFEASIBLE,  /* valid graph, max flow < total demand  */
    BCF_MERGE_ASSIGN_INVALID,     /* malformed arguments / index out of range */
    BCF_MERGE_ASSIGN_ALLOC        /* memory allocation failure             */
} bcf_merge_assign_status_t;

typedef struct {
    size_t total_demand;
    size_t max_flow;
    size_t min_bucket_load;
    size_t max_bucket_load;
    size_t full_bucket_count;
    size_t unused_bucket_count;
} bcf_merge_assign_stats_t;

/*
 * Solve the two-choice assignment problem.
 *
 * Parameters:
 *   n_left       number of demand nodes (f rows)
 *   n_right      number of bucket nodes (backyard buckets)
 *   right_capacity   uniform capacity of every bucket node
 *   demand[f]    demand of f-th left node (n_left entries)
 *   choice0[f]   first candidate bucket (n_left entries, < n_right)
 *   choice1[f]   second candidate bucket (n_left entries, < n_right)
 *   take0[f]     OUT: units routed to choice0[f] (n_left entries);
 *                implied choice1 amount is demand[f] - take0[f].
 *   stats        OUT: required aggregate statistics, populated on success and
 *                infeasibility so callers can diagnose achieved max flow.
 *
 * When choice0[f] == choice1[f], a single left->right edge is created.
 *
 * Returns BCF_MERGE_ASSIGN_OK when total flow equals total demand and all
 * bucket loads respect right_capacity; BCF_MERGE_ASSIGN_INFEASIBLE when
 * the graph is valid but max flow < total demand; BCF_MERGE_ASSIGN_INVALID
 * for bad arguments or invariant violations; BCF_MERGE_ASSIGN_ALLOC on
 * allocation failure. On infeasibility, take0 is zeroed and stats describe
 * the maximum partial flow. On invalid arguments or allocation failure, both
 * supplied outputs are zeroed whenever they are valid and writable.
 *
 * This function never prints.
 */
bcf_merge_assign_status_t
bcf_solve_two_choice_assignment(
    size_t n_left,
    size_t n_right,
    size_t right_capacity,
    const size_t *demand,
    const uint32_t *choice0,
    const uint32_t *choice1,
    size_t *take0,
    bcf_merge_assign_stats_t *stats);

#ifdef __cplusplus
}
#endif

/* Architecture-specific query-kernel declarations.
 *
 * Declares the ISA-specific scan kernels that live in separate
 * translation units so their object-code stays confined to the
 * appropriate SIMD instruction sets.  Also exposes tiny geometry
 * helpers (meta_byte_width, remainder_region_base_const) that the
 * AVX kernels need without pulling in all of bcf_filter.c.
 *
 * These symbols are private to the implementation, benchmarks, and tests.
 */

/* Fixed-profile query-kernel geometry.
 * Fixed-profile whole-bucket kernels: BCF53 compares byte remainders and
 * BCF36 compares aligned 16-bit remainders. */

#if defined(__x86_64__) || defined(__i386__)
bool bcf53_scan_avx2_whole(const uint8_t *bucket, uint32_t start,
                           uint32_t count, uint32_t target);
uint32_t bcf53_find_avx2_whole(const uint8_t *bucket, uint32_t start,
                               uint32_t count, uint32_t target);
bool bcf36_scan_avx2_whole(const uint8_t *bucket, uint32_t start,
                           uint32_t count, uint32_t target);
uint32_t bcf36_find_avx2_whole(const uint8_t *bucket, uint32_t start,
                               uint32_t count, uint32_t target);
bool bcf52t_scan_avx2_remainders(const uint8_t *bucket, uint32_t start,
                                 uint32_t count, uint32_t target);
bool bcf53_scan_avx512_whole(const uint8_t *bucket, uint32_t start,
                             uint32_t count, uint32_t target);
uint32_t bcf53_find_avx512_whole(const uint8_t *bucket, uint32_t start,
                                 uint32_t count, uint32_t target);
bool bcf36_scan_avx512_whole(const uint8_t *bucket, uint32_t start,
                             uint32_t count, uint32_t target);
uint32_t bcf36_find_avx512_whole(const uint8_t *bucket, uint32_t start,
                                 uint32_t count, uint32_t target);
bool bcf52t_scan_avx512_remainders(const uint8_t *bucket, uint32_t start,
                                   uint32_t count, uint32_t target);
void bcf_shift_u8_right_avx512(uint8_t *elements, uint32_t start,
                              uint32_t count);
void bcf_shift_u8_left_avx512(uint8_t *elements, uint32_t start,
                             uint32_t count);
#endif

#if defined(BCF_AARCH64_LE_NEON)
bool bcf53_scan_neon(const uint8_t *remainder_region,
                     uint32_t remainder_bytes, uint32_t capacity,
                     uint32_t idx_start, uint32_t count, uint32_t target_r);
bool bcf36_scan_neon(const uint8_t *remainder_region,
                     uint32_t remainder_bytes, uint32_t capacity,
                     uint32_t idx_start, uint32_t count, uint32_t target_r);
#if defined(BCF_AARCH64_SVE_DISPATCH)
/* Set once before application threads begin. Its false default leaves the
 * ordinary NEON calls unchanged on AArch64 CPUs without SVE. */
extern bool bcf_aarch64_sve_selected;
bool bcf53_scan_sve_trusted(const uint8_t *remainder_region, uint32_t count,
                            uint8_t target_r);
bool bcf36_scan_sve_trusted(const uint16_t *remainder_region, uint32_t count,
                            uint16_t target_r);
#endif
#endif

/* ─── Geometry helpers used by AVX kernels ───────────────────
 * Small, standalone inlines so the AVX objects compile without
 * depending on bcf_filter.c's static-inline namespace.            */
static inline size_t bcf_meta_byte_width(uint32_t meta_bits) {
    return (meta_bits + 7) / 8;
}

static inline const uint8_t *bcf_remainder_region_base_const(const uint8_t *bucket,
                                                              uint32_t meta_bits) {
    return bucket + bcf_meta_byte_width(meta_bits);
}

/* Fixed-profile SIMD scan kernels.
 * Raw intrinsic scan.  Used by mini_filter_query_bcf36_front_avx2()
 * which STAYS in bcf_filter.c as the dispatch wrapper.
 *
 * Returns true if target_r is found in [idx_start .. idx_start+count). */

/* ─── Runtime CPU dispatch for BCF36 query kernels ────────────
 * Produced by the GCC/Clang __builtin_cpu_* probe.  Only available
 * when DRAUGR_BCF_RUNTIME_DISPATCH is defined (normally on x86-64).
 *
 * When the runtime dispatcher is OFF, bcf_filter.c falls back to
 * compile-time ISA guards. */
/* Returns: 0 = scalar, 1 = AVX2, 2 = AVX-512BW. */
int bcf_runtime_dispatch_get_selected_kernel(void);
/* Quiescent benchmark control. -1 restores host selection; 0, 1, and 2
 * request scalar, AVX2, and AVX-512 respectively. Unsupported requests fail.
 * This is an internal measurement seam, not a public runtime tuning API. */
bool bcf_runtime_dispatch_select_for_benchmark(int kernel);
#if defined(DRAUGR_BCF_RUNTIME_DISPATCH)

typedef struct {
    bool has_avx2;
    bool has_avx512bw;
    bool has_avx512vbmi;
    bool has_bmi2;
} bcf_cpu_features_t;

void       bcf_runtime_dispatch_init(void);
bool       bcf_runtime_dispatch_has_bmi2(void);
bool       bcf_runtime_dispatch_has_avx512vbmi(void);
#endif

/* Dynamic-X core declarations and white-box test hooks, shared by the
 * white-box verification programs. This is not part of the public API. */
static inline bool bcf_x_region_bytes_for_limit(uint64_t bucket_count,
                                                uint32_t bucket_bytes,
                                                uint64_t byte_limit,
                                                uint64_t *out) {
  if (out == NULL || bucket_bytes == 0u)
    return false;
  *out = 0u;
  if (bucket_count > byte_limit / bucket_bytes)
    return false;
  *out = bucket_count * bucket_bytes;
  return true;
}

typedef enum {
  BCF_X_PROFILE_53,
  BCF_X_PROFILE_36,
  BCF_X_PROFILE_52T,
} bcf_x_profile_t;

typedef struct {
  uint32_t minibuckets;
  /* Level-2/3 guaranteed capacities when every resident uses maximum_x bits.
   * Table instances derive their current-level capacities separately. */
  uint32_t front_capacity;
  uint32_t back_capacity;
  uint32_t base_remainder_bits;
  uint32_t maximum_x;
  uint32_t length_bits; /* Maximum code width; level 0/1 use 0/1 bits. */
  bool concurrent;
#ifdef DRAUGR_BCF_TESTING
  /* Proof-only physical bucket limit. Zero retains the production width. */
  uint32_t usable_bits_override;
#endif
} bcf_x_geometry_t;

typedef struct {
  uint32_t front_bucket;
  uint32_t minibucket;
  uint32_t low_remainder;
  uint32_t extension;
  uint32_t length;
} bcf_x_decoded_t;

typedef struct {
  uint32_t minibucket;
  uint32_t low_remainder;
  uint32_t extension;
  uint32_t length;
  uint32_t crumb;
} bcf_x_record_t;

typedef struct {
  bool inserted;
  bool evicted;
  /* Occupancy decoded before this insertion attempt. */
  uint32_t previous_count;
  bcf_x_record_t record;
} bcf_x_insert_result_t;

/* The variable-X layout uses the minimum length-code width for its expansion
 * level: zero bits at level 0, one at level 1, and two for X0..X3 thereafter. */
bool bcf_x_geometry(bcf_x_profile_t profile, bcf_x_geometry_t *geometry);

/* Decode a raw 64-bit fingerprint at expansion_level 0..3. record_length is
 * the retained extension width (possibly shortened on insertion) and must
 * not exceed the level. Decode, encode and migration require a base remainder
 * width of 1..32 bits to fit the decoded uint32_t field (profiles use 8/16).
 * The design note by bcf_x_decode in bcfx_filter.c
 * defines the immutable domain, extension matching and migration semantics. */
bool bcf_x_decode(const bcf_x_geometry_t *geometry, uint32_t base_front_count,
                  uint32_t expansion_level, uint32_t record_length,
                  uint64_t fingerprint, bcf_x_decoded_t *decoded);

/* Construct the smallest canonical fingerprint that decodes to `record`.
 * Hash bits not represented by the record's retained extension are zero. */
bool bcf_x_encode(const bcf_x_geometry_t *geometry, uint32_t base_front_count,
                  uint32_t expansion_level, const bcf_x_decoded_t *record,
                  uint64_t *fingerprint);

/* Losslessly move a decoded record to the next expansion level. The retained
 * extension and its length are unchanged; the highest current remainder bit
 * moves into the (front,minibucket) index. */
bool bcf_x_migrate_one_level(const bcf_x_geometry_t *geometry,
                             uint32_t expansion_level,
                             const bcf_x_decoded_t *source,
                             bcf_x_decoded_t *destination);

/* Prefix matching used by the variable-X query kernels. */
bool bcf_x_extension_matches(uint32_t stored_extension, uint32_t stored_length,
                             uint32_t query_extension);

/* Variable-width bucket representation with the current MAX_X=3. Each record
 * consumes its retained extension width plus the level-dependent length code.
 * Raw insert/delete reject NULL bucket, geometry, or record/query pointers
 * without modifying the bucket or the optional removed-record output. */
bool bcf_vx_bucket_enumerate(const uint8_t bucket[64],
                             const bcf_x_geometry_t *geometry, bool backyard,
                             uint32_t expansion_level, bcf_x_record_t *records,
                             uint32_t records_capacity, uint32_t *count);
bool bcf_vx_bucket_lookup(const uint8_t bucket[64],
                          const bcf_x_geometry_t *geometry, bool backyard,
                          uint32_t expansion_level,
                          const bcf_x_record_t *query);
bcf_x_insert_result_t bcf_vx_bucket_insert(uint8_t bucket[64],
                                           const bcf_x_geometry_t *geometry,
                                           bool backyard,
                                           uint32_t expansion_level,
                                           const bcf_x_record_t *record);
bool bcf_vx_bucket_delete(uint8_t bucket[64], const bcf_x_geometry_t *geometry,
                          bool backyard, uint32_t expansion_level,
                          const bcf_x_record_t *query, bcf_x_record_t *removed);

typedef struct bcf_x_table bcf_x_table_t;
bcf_x_table_t *bcf53x_internal_table(struct bcf53x_t *);
bcf_x_table_t *bcf36x_internal_table(struct bcf36x_t *);
bcf_x_table_t *bcf52tx_internal_table(struct bcf52tx_t *);
typedef struct {
  uint32_t front_count, back_count;
  uint32_t front_capacity, back_capacity;
  size_t logical_bytes, allocated_bytes, normalization_capacity;
} bcf_x_generation_plan_t;

bcf_err_t bcf_x_table_plan(bcf_x_profile_t profile, uint32_t base_front_count,
                          uint32_t level, bcf_x_generation_plan_t *out);
bcf_x_table_t *bcf_x_table_create_checked(bcf_x_profile_t profile,
                                        uint32_t base_front_count,
                                        uint32_t level, bcf_err_t *err);
bcf_x_table_t *bcf_x_table_create_tracked(bcf_x_profile_t profile,
    uint32_t fronts, uint32_t level, bcf_err_t *err, size_t *peak_bytes);
bcf_err_t bcf_x_table_migrate(const bcf_x_table_t *source, bcf_x_table_t *target);
/* Unpublished-candidate reconstruction skips public-operation locking and
 * repeated canonical validation while preserving exact retained-X records. */
bcf_err_t bcf_x_table_migrate_private(const bcf_x_table_t *source,
                                      bcf_x_table_t *target);
/* Private single-source direct growth reconstruction.  Exact (h, ex, x)
 * records from source fronts are encoded directly; source backyards retain
 * the established exact private replay/normalization path. */
bcf_err_t bcf_x_table_migrate_direct(const bcf_x_table_t *source,
                                     bcf_x_table_t *target);
/* Paper-inspired bulk front seeding for equal-level inputs. The target may
 * be at the source level or exactly one level higher. */
bcf_err_t bcf_x_table_merge_direct(const bcf_x_table_t *left,
                                   const bcf_x_table_t *right,
                                   bcf_x_table_t *target);
/* As above for 2..16 equal-level inputs at any legal nondecreasing
 * target level. Discard the private target on failure. */
bcf_err_t bcf_x_table_merge_many(const bcf_x_table_t *const *inputs, unsigned n,
                                  bcf_x_table_t *out);
/* Arbitrary-level counterpart of bcf_x_table_merge_direct().
 * It preserves exact retained tags and has no public API or semantic
 * authority; callers retain canonical exact replay as fallback. */
bcf_err_t bcf_x_table_merge_direct_sparse(const bcf_x_table_t *left,
                                          const bcf_x_table_t *right,
                                          bcf_x_table_t *target);
bool bcf_x_replay_valid(bcf_x_profile_t profile, uint32_t base_front_count,
                        uint64_t canonical, uint32_t retained_x);
#ifdef __CBMC__
bool bcf_x_cbmc_replay_level_permitted(uint32_t level, uint32_t retained_x);
#endif
bcf_err_t bcf_x_table_replay(bcf_x_table_t *target, uint64_t canonical,
                            uint32_t retained_x);
/* Parsed V1 and validated private reconstruction only: preserves exact tags
 * while omitting public replay validation and bucket locking. */
bcf_err_t bcf_x_table_replay_private(bcf_x_table_t *target,
                                     uint64_t canonical, uint32_t retained_x);
bcf_err_t bcf_x_table_restore_sorted(
    bcf_x_table_t *target, bcf_internal_x_record_reader_fn reader,
    void *context, size_t count);
typedef bool (*bcf_x_emit_record_fn)(uint64_t fingerprint,
                                     uint32_t record_length, void *context);

/* Internal variable-width whole-filter core. BCF52TX point operations use the
 * lock byte selected by its geometry; whole-filter operations are quiescent. */
bcf_x_table_t *bcf_x_table_create(bcf_x_profile_t profile,
                                  uint32_t base_front_count,
                                  uint32_t expansion_level);
void bcf_x_table_destroy(bcf_x_table_t *table);
bcf_err_t bcf_x_table_reset(bcf_x_table_t *table);
bcf_err_t bcf_x_table_insert(bcf_x_table_t *table, uint64_t fingerprint,
                             uint32_t record_length);
bcf_err_t bcf_x_table_insert_dynamic(bcf_x_table_t *table,
                                     uint64_t fingerprint);
/* Internal observability form used by the managed public X API. On success,
 * writes the selected retained-X length when selected_length is non-NULL. */
bcf_err_t bcf_x_table_insert_dynamic_with_info(bcf_x_table_t *table,
                                               uint64_t fingerprint,
                                               uint32_t *selected_length);
bcf_err_t bcf_x_table_insert_dynamic_53(bcf_x_table_t *table,
                                        uint64_t fingerprint);
bcf_err_t bcf_x_table_insert_dynamic_53_with_info(bcf_x_table_t *table,
                                                  uint64_t fingerprint,
                                                  uint32_t *selected_length);
bcf_err_t bcf_x_table_insert_dynamic_36(bcf_x_table_t *table,
                                        uint64_t fingerprint);
bcf_err_t bcf_x_table_insert_dynamic_36_with_info(bcf_x_table_t *table,
                                                  uint64_t fingerprint,
                                                  uint32_t *selected_length);
bcf_err_t bcf_x_table_insert_dynamic_52t(bcf_x_table_t *table,
                                         uint64_t fingerprint);
bcf_err_t bcf_x_table_insert_dynamic_52t_with_info(bcf_x_table_t *table,
                                                   uint64_t fingerprint,
                                                   uint32_t *selected_length);
bool bcf_x_table_lookup(bcf_x_table_t *table, uint64_t fingerprint);
bool bcf_x_table_lookup_53(const bcf_x_table_t *table, uint64_t fingerprint);
bool bcf_x_table_lookup_36(const bcf_x_table_t *table, uint64_t fingerprint);
bool bcf_x_table_lookup_52t(bcf_x_table_t *table, uint64_t fingerprint);
/* Static-generation batch kernels; caller owns the table lifetime. The 52T
 * kernel takes bucket locks but does not enter a managed admission gate. */
uint64_t bcf_x_table_batch_lookup_unlocked(const bcf_x_table_t *,
                                          const uint64_t *, size_t);
uint64_t bcf_x_table_batch_lookup_52t(bcf_x_table_t *, const uint64_t *, size_t);
/* Quiescent lookup-path characterization for the benchmark. Like the fixed
 * trace helper, this follows production classification outside timed code. */
bcf_lookup_trace_t bcf_x_table_trace_lookup(const bcf_x_table_t *table,
                                            uint64_t fingerprint);
bcf_lookup_trace_t bcf53x_trace_lookup(const struct bcf53x_t *filter,
                                       uint64_t fingerprint);
bcf_lookup_trace_t bcf36x_trace_lookup(const struct bcf36x_t *filter,
                                       uint64_t fingerprint);
bcf_lookup_trace_t bcf52tx_trace_lookup(const struct bcf52tx_t *filter,
                                        uint64_t fingerprint);
/* Public retained-X histogram entry points. The implementation scans stored
 * records rather than maintaining hot-path counters. */
bcf_err_t bcf53x_retained_x_histogram(const struct bcf53x_t *filter,
                                      uint64_t counts[4]);
bcf_err_t bcf36x_retained_x_histogram(const struct bcf36x_t *filter,
                                      uint64_t counts[4]);
bcf_err_t bcf52tx_retained_x_histogram(struct bcf52tx_t *filter,
                                       uint64_t counts[4]);
bcf_err_t bcf_x_table_delete(bcf_x_table_t *table, uint64_t fingerprint);
bcf_err_t bcf_x_table_delete_52t(bcf_x_table_t *table,
                                 uint64_t fingerprint);
bcf_err_t bcf_x_table_delete_53(bcf_x_table_t *table, uint64_t fingerprint);
bcf_err_t bcf_x_table_delete_36(bcf_x_table_t *table, uint64_t fingerprint);
bcf_x_table_t *bcf_x_table_expand(const bcf_x_table_t *source,
                                  bcf_err_t *error);
bcf_err_t bcf_x_table_enumerate(const bcf_x_table_t *table,
                                bcf_x_emit_record_fn callback, void *context);
bcf_x_table_t *bcf_x_table_merge(const bcf_x_table_t *left,
                                 const bcf_x_table_t *right, bcf_err_t *error);
size_t bcf_x_table_count(const bcf_x_table_t *table);
/* Slot normalization at the longest retained-X width legal for `table`.
 * It is not a workload-independent admission limit. */
size_t bcf_x_table_max_x_slot_capacity(const bcf_x_table_t *table);
size_t bcf_x_table_logical_bytes(const bcf_x_table_t *table);
size_t bcf_x_table_allocated_bytes(const bcf_x_table_t *table);
/* Benchmark/report observability for packed X storage. `used_bits` includes
 * unary metadata, length tags, and record payloads; `available_bits` is the
 * payload-bit budget of every physically allocated bucket. Threaded callers
 * provide external quiescence, as for full validation/enumeration. */
bcf_err_t bcf_x_table_bit_usage(const bcf_x_table_t *table,
                                size_t *used_bits, size_t *available_bits);
uint32_t bcf_x_table_expansion_level(const bcf_x_table_t *table);
bool bcf_x_table_validate(const bcf_x_table_t *table);

#ifdef DRAUGR_BCF_TESTING
#define BCF_X_TEST_EVENT_LOG_CAPACITY 128u
typedef struct {
  uint64_t length_attempts[4];
  /* Widths rejected by the local placement planner before a transactional
   * bucket rebuild. A candidate is counted only after every width-distinct
   * maximum-pair victim and both possible backyards have been considered. */
  uint64_t length_preflight_skipped[4];
  uint64_t length_selected[4];
  uint64_t backyard_insert[2];
  uint64_t backyard_delete[2];
  uint64_t promotion[2];
  uint64_t normalization_swap[2];
  uint64_t query_front_hit;
  uint64_t query_pruned_absent;
  /* Full-front misses rejected by the lexicographic X frontier before either
   * backyard is mapped or probed. */
  uint64_t query_pruned_frontier;
  uint64_t query_back_probe[2];
  uint64_t query_back_hit[2];
  uint64_t query_hit_length[4];
  uint64_t merge_moves, merge_reassigned;
  uint64_t fast_insert;
  uint64_t fast_delete;
  uint64_t rebuild_insert;
  uint64_t rebuild_delete;
  uint64_t deleted_fingerprint;
  uint32_t deleted_length;
  uint32_t delete_events;
  uint64_t inserted_fingerprints[BCF_X_TEST_EVENT_LOG_CAPACITY];
  uint8_t inserted_lengths[BCF_X_TEST_EVENT_LOG_CAPACITY];
  uint64_t deleted_fingerprints[BCF_X_TEST_EVENT_LOG_CAPACITY];
  uint8_t deleted_lengths[BCF_X_TEST_EVENT_LOG_CAPACITY];
  uint32_t inserted_event_count;
  uint32_t deleted_event_count;
  bool event_log_overflow;
} bcf_x_test_events_t;

/* Read-only geometry plus byte-copy access for independent test oracles.
 * Tests deliberately do not receive pointers into a live table: corruption
 * cases replace one complete bucket and restore it before continuing. */
typedef struct {
  bcf_x_profile_t profile;
  bcf_x_geometry_t geometry;
  uintptr_t front_address;
  uintptr_t back_address;
  uint32_t base_front_count;
  uint32_t front_count;
  uint32_t back_count;
  uint32_t back_scale;
  uint32_t expansion_level;
  uint32_t front_capacity;
  uint32_t back_capacity;
  size_t count;
} bcf_x_test_layout_t;

/* Allocation-free constructor arithmetic for the focused CBMC oracle.  The
 * byte limit models the active size_t domain; production passes SIZE_MAX.
 * These values describe the longest-X normalization layout, not an admission
 * guarantee for workloads containing shorter records. */
typedef struct {
  bcf_x_geometry_t geometry;
  uint32_t front_count;
  uint32_t back_count;
  uint32_t addressable_back_count;
  uint32_t back_scale;
  uint32_t length_bits;
  uint32_t low_remainder_bits;
  uint32_t usable_bits;
  uint32_t front_record_bits;
  uint32_t back_record_bits;
  uint32_t front_capacity;
  uint32_t back_capacity;
  uint64_t front_bytes;
  uint64_t back_bytes;
  uint64_t logical_bytes;
  uint64_t table_bytes;
  uint64_t allocated_bytes;
} bcf_x_test_dimensions_t;

bool bcf_x_test_merge_tie(const bcf_x_table_t *t, unsigned before,
                          const uint8_t *widths, unsigned n, uint16_t *right);
bool bcf_x_test_merge_graph(unsigned n, const uint8_t *ends, const uint8_t *limits,
                            const uint8_t *options, uint8_t *chosen);
void bcf_x_test_events_reset(void);
bcf_x_test_events_t bcf_x_test_events_get(void);
/* Select the full decode/re-encode mutation path for byte-exact differential
 * tests of the staged fast path. Test-only, thread-local, and quiescent. */
void bcf_x_test_force_rebuild_mutation(bool enabled);
/* White-box private-image clearing: 0 <= first <= end <= 512. No live bucket
 * or synchronization access; bits outside [first,end) must remain exact. */
void bcf_x_test_clear_private_bits(uint8_t bucket[64], uint32_t first,
                                  uint32_t end);
/* Front-only consumed-field reader on a caller-owned private image. The
 * result may retain neighboring high bits: only the requested low `width`
 * bits are meaningful. Invalid bounds leave output unchanged. TX fixtures
 * use usable=511 and may set their lock bit; no live bucket is accepted. */
bool bcf_x_test_front_record_window(
    const uint8_t image[64], uint32_t bit, uint32_t width, uint32_t usable,
    uint32_t *window);
/* Checked private-image deletion of one unary bit, one length tag and one
 * payload field. The intervals must be ordered and disjoint; tail clearing
 * ends at usable (511 or 512), preserving any terminal lock bit. */
bool bcf_x_test_delete_splice_private(
    uint8_t bucket[64], uint32_t one, uint32_t tag, uint32_t tag_width,
    uint32_t payload, uint32_t payload_width, uint32_t used, uint32_t usable);
#if defined(__aarch64__)
/* Actual ARM primitive, without caller tail clearing. Private 64-byte image;
 * one < tag, tag + tag_width <= payload, payload + width <= used <= 512,
 * tag_width <= 2, 1 <= width <= 20. Bits outside the edited span are exact. */
void bcf_x_test_arm_delete_splice_bits(
    uint8_t image[64], uint32_t one, uint32_t tag, uint32_t tag_width,
    uint32_t payload, uint32_t width, uint32_t used);
#endif
/* Private-image movement: first <= end <= 512, distance <= 20;
 * left requires first >= distance, right requires end + distance <= 512.
 * The vacated gap/tail is cleared; all other bits remain exact. */
void bcf_x_test_shift_private_bits(uint8_t bucket[64], uint32_t first,
                                  uint32_t end, uint32_t distance,
                                  bool right);
/* Select promotion's first pair minimum from a committed private backyard.
 * Validate the extent here, so the test API never trusts a numeric certificate.
 * Missing/invalid metadata leaves `selected` unchanged. No live bucket access. */
bool bcf_x_test_promotion_minimum_private(
    const uint8_t bucket[64], const bcf_x_geometry_t *geometry,
    uint32_t expansion_level, uint32_t crumb, uint32_t upper_m,
    bcf_x_record_t *selected);
/* Inject one X expansion callback insertion error. Test-only and quiescent. */
void bcf_x_test_force_expand_insert_error(bcf_err_t error);
/* Inject one X merge callback insertion error. Test-only and quiescent. */
void bcf_x_test_force_merge_insert_error(bcf_err_t error);
/* Exchange a one-shot direct-X merge failure. A successful managed merge
 * after injection proves same-level exact-replay fallback was used. */
bcf_err_t bcf_x_test_exchange_direct_merge_error(bcf_err_t error);
/* Fail the selected exact-record managed migration callback once. `ordinal`
 * is one-based; zero disables the hook. It is thread-local and quiescent-only. */
void bcf_x_test_force_generation_migrate_error(size_t ordinal, bcf_err_t error);

/* Checked private front-seeding adapter for the active-record scratch
 * contract. Records must be ordered by mini-bucket and must not overlap image.
 * No live bucket may be supplied; absent from production builds. */
bool bcf_x_test_seed_front_private(
    uint8_t image[64], bcf_x_profile_t profile, uint32_t level,
    const bcf_x_record_t *records, uint32_t count);

/* Checked test adapter for fitted encoding into caller-owned private storage.
 * Records/image must not overlap. Invalid geometry, fields, order or fit leave
 * all bytes unchanged. `direct_output` selects private versus staged encoding;
 * this is not a raw/live bucket API and is absent from production builds. */
bool bcf_x_test_encode_fitted_private(
    uint8_t image[64], bcf_x_profile_t profile, bool backyard,
    uint32_t level, const bcf_x_record_t *records, uint32_t count,
    bool direct_output);

/* Fast deletion of a caller-owned private image with valid profile geometry
 * and level. Query/output must not overlap the image. No live bucket may be
 * passed. Returns 1 for an applied edit, 0 for metadata-certified empty-run
 * absence or a validated nonempty miss, or -1 for reference fallback. Empty
 * absence does not validate unrelated length tags/payload. Non-applied results
 * leave the complete image and removed output unchanged. */
int bcf_x_test_delete_private_result(
    uint8_t image[64], const bcf_x_geometry_t *geometry, bool backyard,
    uint32_t expansion_level, const bcf_x_record_t *query,
    bcf_x_record_t *removed);

/* Same result/ownership contract, binding the pre-delete front extent exactly
 * as the table controller does. Validate metadata before passing its extent
 * to the private fast path; no numeric extent supplied by the test is trusted. */
int bcf_x_test_delete_private_front_extent_result(
    uint8_t image[64], const bcf_x_geometry_t *geometry,
    uint32_t expansion_level, const bcf_x_record_t *query,
    bcf_x_record_t *removed);

/* White-box X lookup verdicts. These expose the packed-front classification
 * only to differential tests; production lookup keeps the representation
 * private and returns a boolean after any required backyard probes. */
typedef enum {
  BCF_X_TEST_FRONT_HIT,
  BCF_X_TEST_FRONT_DEFINITIVE_MISS,
  BCF_X_TEST_FRONT_REQUIRES_BACKYARD,
  BCF_X_TEST_FRONT_INVALID,
} bcf_x_test_front_verdict_t;
bcf_x_test_front_verdict_t bcf_x_test_front_verdict_reference(
    const uint8_t bucket[64], const bcf_x_geometry_t *geometry,
    uint32_t expansion_level, uint32_t front_capacity,
    const bcf_x_record_t *query,
    uint32_t *front_count_out);
/* Prepare a checked view of an unchanged private front, then materialize
 * only its final occupied run (or none if incoming is structurally larger).
 * Entries below *begin and all outputs on rejection remain unchanged. */
bool bcf_x_test_overflow_suffix(
    const uint8_t front[64], const bcf_x_geometry_t *geometry, uint32_t level,
    const bcf_x_record_t *incoming, bcf_x_record_t output[64],
    uint32_t *begin, uint32_t *count, uint32_t *used);

bcf_x_test_front_verdict_t bcf_x_test_front_verdict_fused(
    const uint8_t bucket[64], const bcf_x_geometry_t *geometry,
    uint32_t expansion_level, uint32_t front_capacity,
    const bcf_x_record_t *query, bool packed_sum,
    uint32_t *front_count_out);
bool bcf_x_test_front_prefix_sum(const uint8_t bucket[64], uint32_t bit,
                                 uint32_t count, uint32_t length_bits,
                                 uint32_t maximum, bool packed_sum,
                                 uint32_t *sum);
bool bcf_x_test_decode_direct(const bcf_x_table_t *table,
                              uint64_t fingerprint, uint32_t record_length,
                              bcf_x_decoded_t *decoded);
bool bcf_x_test_layout(const bcf_x_table_t *table, bcf_x_test_layout_t *layout);
bool bcf_x_test_dimensions(bcf_x_profile_t profile, uint32_t base_front_count,
                           uint32_t expansion_level, uint64_t byte_limit,
                           bcf_x_test_dimensions_t *dimensions);
bool bcf_x_test_copy_bucket(const bcf_x_table_t *table, bool backyard,
                            uint32_t index, uint8_t bucket[64]);
bool bcf_x_test_backyard_to_front(const bcf_x_table_t *table,
                                  uint32_t back_bucket, uint32_t crumb,
                                  uint32_t *front_out);
bool bcf_x_test_try_lock_bucket(uint8_t bucket[64]);
void bcf_x_test_unlock_bucket(uint8_t bucket[64]);
bool bcf_x_test_replace_bucket(bcf_x_table_t *table, bool backyard,
                               uint32_t index, const uint8_t bucket[64]);
/* Corruption-facing unary metadata helpers used by sanitizer and CBMC tests.
 * They neither modify nor expose a live table. */
bool bcf_x_test_metadata_extent(const uint8_t bucket[64], uint32_t minibuckets,
                                uint32_t *lengths, uint32_t *count);
bool bcf_x_test_select_set_bit(uint64_t bits, uint32_t ordinal,
                               uint32_t *position);

/* Allocation-free bounded table view for CBMC orchestration proofs. Bucket
 * encoding and mutation remain the production implementations. Compact
 * fixtures may reduce the front-count threshold or payload budget;
 * production-boundary fixtures retain the configured threshold and budget. */
typedef struct {
  uint8_t front[8][64];
  uint8_t back[8][64];
  size_t count;
  uint32_t front_capacity;
  uint32_t usable_bits;
  /* Explicit bounded-generation level for CBMC orchestration fixtures. The
   * fixture owns at most eight front/back buckets, so the test adapter
   * rejects levels whose checked geometry exceeds that storage. */
  uint32_t level;
} bcf_x_test_tiny_table_t;
bool bcf_x_test_tiny_encode_bucket(bcf_x_profile_t profile, bool backyard,
                                   uint32_t expansion_level,
                                   const bcf_x_record_t *records,
                                   uint32_t count, uint8_t bucket[64]);
bcf_err_t bcf_x_test_tiny_insert(bcf_x_profile_t profile,
                                 bcf_x_test_tiny_table_t *fixture,
                                 uint64_t fingerprint);
/* Exact replay and enumeration are test-only bridges to the production table
 * operations. They permit operation-level proofs to preserve retained-X tags
 * without creating a second packed-record implementation. */
bcf_err_t bcf_x_test_tiny_replay(bcf_x_profile_t profile,
                                 bcf_x_test_tiny_table_t *fixture,
                                 uint64_t canonical, uint32_t retained_x);
bcf_err_t bcf_x_test_tiny_enumerate(bcf_x_profile_t profile,
                                    bcf_x_test_tiny_table_t *fixture,
                                    bcf_x_emit_record_fn callback,
                                    void *context);
/* Location-aware companion for bounded operation proofs.  It exposes copied
 * decoded records rather than a live bucket pointer, so the independent test
 * oracle can check owner, yard, byte-budget, and prefix placement without
 * duplicating the production packed representation. */
typedef bool (*bcf_x_test_tiny_emit_location_fn)(uint32_t owner,
                                                 bool backyard,
                                                 uint32_t bucket_index,
                                                 const bcf_x_record_t *record,
                                                 void *context);
bcf_err_t bcf_x_test_tiny_enumerate_locations(
    bcf_x_profile_t profile, bcf_x_test_tiny_table_t *fixture,
    bcf_x_test_tiny_emit_location_fn callback, void *context);
/* Checked forward CRUMB map for bounded fixtures. It keeps operation proofs
 * from hard-coding a profile's physical backyard indices. */
bool bcf_x_test_tiny_map_backyards(bcf_x_profile_t profile,
                                   bcf_x_test_tiny_table_t *fixture,
                                   uint32_t front_index,
                                   uint32_t buckets[2], uint32_t crumbs[2]);
bcf_err_t bcf_x_test_tiny_delete(bcf_x_profile_t profile,
                                 bcf_x_test_tiny_table_t *fixture,
                                 uint64_t fingerprint);
bcf_err_t bcf_x_test_tiny_reset(bcf_x_profile_t profile,
                                bcf_x_test_tiny_table_t *fixture);
bool bcf_x_test_tiny_lookup(bcf_x_profile_t profile,
                            bcf_x_test_tiny_table_t *fixture,
                            uint64_t fingerprint);
bool bcf_x_test_tiny_validate(bcf_x_profile_t profile,
                              bcf_x_test_tiny_table_t *fixture);

bcf_x_table_t *bcf_test_bcf53x_table(struct bcf53x_t *filter);
bcf_x_table_t *bcf_test_bcf36x_table(struct bcf36x_t *filter);
bcf_x_table_t *bcf_test_bcf52tx_table(struct bcf52tx_t *filter);
#endif

#ifdef __cplusplus
}
#endif

#endif /* DRAUGR_BCF_INTERNAL_H */
