/* Shared packed-backyard coordinates and predicate algebra. The native
 * consumer instantiates these expressions with AVX-512 mask operations;
 * qualification uses their scalar bit-vector semantics, not an ISA emulator. */
#ifndef DRAUGR_BCF_PACKED_MATCH_H
#define DRAUGR_BCF_PACKED_MATCH_H

#include <stdint.h>

#define BCF_PACKED20_PHASE_BYTES { \
    2, 3, 4, 0, 1, 2, 3, 4, 0, 1, 2, 3, 4, 0, 1, 2, \
    3, 4, 0, 1, 2, 3, 4, 0, 1, 2, 3, 4, 0, 1, 2, 3, \
    4, 0, 1, 2, 3, 4, 0, 1, 2, 3, 4, 0, 1, 2, 3, 4, \
    0, 1, 2, 3, 4, 0, 1, 2, 3, 4, 0, 1, 2, 3, 4, 0 }
#define BCF_PACKED12_PHASE_BYTES { \
    1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, \
    2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, \
    0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, \
    1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1 }

#define BCF_PACKED20_EVEN_STARTS UINT64_C(0x421084210842100)
#define BCF_PACKED20_ODD_STARTS UINT64_C(0x1084210842108400)
#define BCF_PACKED20_STARTS (BCF_PACKED20_EVEN_STARTS | BCF_PACKED20_ODD_STARTS)
#define BCF_PACKED12_EVEN_STARTS UINT64_C(0x4924924924924800)
#define BCF_PACKED12_ODD_STARTS UINT64_C(0x1249249249249000)
#define BCF_PACKED12_STARTS (BCF_PACKED12_EVEN_STARTS | BCF_PACKED12_ODD_STARTS)

/* AND/SHR are pure bit-vector operators supplied by the consumer. Keeping
 * the native mask operations explicit preserves their register-domain path. */
#define BCF_PACKED20_ADJACENT(whole, AND, SHR) AND((whole), SHR((whole), 1))
#define BCF_PACKED20_EVEN_MATCH(adjacent, low, AND, SHR) \
    AND(AND((adjacent), SHR((low), 2)), BCF_PACKED20_EVEN_STARTS)
#define BCF_PACKED20_ODD_MATCH(high, adjacent, AND, SHR) \
    AND(AND((high), SHR((adjacent), 1)), BCF_PACKED20_ODD_STARTS)
#define BCF_PACKED12_EVEN_MATCH(whole, low, AND, SHR) \
    AND(AND((whole), SHR((low), 1)), BCF_PACKED12_EVEN_STARTS)
#define BCF_PACKED12_ODD_MATCH(high, whole, AND, SHR) \
    AND(AND((high), SHR((whole), 1)), BCF_PACKED12_ODD_STARTS)

/* Behavioral sensitivity control: omit the terminating low-nibble test.
 * Native code never enables this mutation. The independent tagged-value
 * oracle must reject it, not a synthetic failing boundary assertion. */
#if defined(__CBMC__) && defined(BCF_CBMC_PACKED_MUTATE_FRAGMENT)
#undef BCF_PACKED20_EVEN_MATCH
#define BCF_PACKED20_EVEN_MATCH(adjacent, low, AND, SHR) \
    AND((adjacent), BCF_PACKED20_EVEN_STARTS)
#undef BCF_PACKED12_EVEN_MATCH
#define BCF_PACKED12_EVEN_MATCH(whole, low, AND, SHR) \
    AND((whole), BCF_PACKED12_EVEN_STARTS)
#endif

#endif
