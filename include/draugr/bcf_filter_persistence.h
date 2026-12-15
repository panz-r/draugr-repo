/**
 * bcf_filter_persistence.h -- optional compact binary BCF record streams.
 *
 * This module is built only when DRAUGR_BCF_PERSISTENCE is enabled. It stores
 * logical records and managed construction policy, never native bucket images,
 * pointers, locks, or C structure padding. The format is little-endian,
 * versioned, and protected by CRC-64/ECMA-182. CRC detects accidental
 * corruption; it is not authentication. Input is trusted with respect to the
 * stored policy's allocation demand, although byte parsing is bounded and
 * malformed encodings are rejected. Draugr preserves the documented V1
 * interpretation for V1 streams. Readers reject unknown later versions and
 * fields unless an explicit future compatibility implementation adds support.
 *
 * This is logical-record serialization, not a physical-placement checkpoint.
 * A successful store writes a complete validated stream, but does not promise
 * that later allocation or canonical replay can reconstruct a filter within
 * the saved policy. Load either returns a complete filter preserving every
 * record and X tag, or returns NULL with an error; in particular, BCF_ERR_FULL
 * can be returned for a stream stored from a valid filter. The caller owns
 * durable I/O, association with the corresponding application-data generation,
 * and recovery after a failed load. An application using BCF as an accelerator
 * must bypass it or rebuild from authoritative data after load failure, never
 * replace it with an empty filter.
 */
#ifndef DRAUGR_BCF_FILTER_PERSISTENCE_H
#define DRAUGR_BCF_FILTER_PERSISTENCE_H

#include "draugr/bcf_filter.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BCF_PERSISTENCE_FORMAT_VERSION 1u
#define BCF_PERSISTENCE_HEADER_BYTES 88u

/* V1 header, exactly 88 bytes, with every integer little-endian:
 *  0: "DRAUGBCF"; 8: u16 version; 10: u16 header bytes; 12: u32 profile;
 * 16: u32 encoding; 20: u32 base remainder bits; 24: u32 saved level;
 * 28: u32 record bytes; 32: u32 max expansions; 36: u32 concurrency slots;
 * 40: u32 flags=0; 44: u32 reserved=0; 48: u64 max owned bytes;
 * 56: u64 base front buckets; 64: u64 record count; 72: u64 hash domain id;
 * 80: u64 CRC-64/ECMA-182 over the complete stream with bytes 80..87 zero.
 * Fixed payload records are canonical u64 values; X records append one u8
 * retained-X tag. An X canonical value is interpreted together with its tag:
 * it can contain retained extension bits and is not a fixed-profile canonical
 * value on its own. Records are sorted by canonical value, then tag, and every
 * duplicate copy is represented. Unknown fields/versions are rejected. */

typedef enum {
  BCF_PERSISTENCE_ENCODING_FIXED = 1,
  BCF_PERSISTENCE_ENCODING_X0_X3 = 2
} bcf_persistence_encoding_t;

typedef struct {
  uint32_t format_version;
  bcf_profile_id_t profile;
  bcf_persistence_encoding_t encoding;
  uint64_t base_front_buckets;
  uint32_t base_remainder_bits;
  uint32_t saved_level;
  uint32_t max_expansions;
  uint32_t concurrency_slots;
  uint64_t max_owned_bytes;
  uint64_t record_count;
  uint64_t hash_domain_id;
  size_t serialized_bytes;
} bcf_persistence_info_t;

/* `hash_domain_id` is an opaque caller value identifying the hash/seed domain;
 * the library stores and compares it but does not interpret it. Inspect
 * validates stream framing, record canonicality, and every declared geometry
 * without allocation or replay. It cannot establish replay placement or
 * allocation success during load. */
bcf_err_t bcf_persistence_inspect(const uint8_t *bytes, size_t byte_count,
                                  bcf_persistence_info_t *out);

/* Store requires an externally quiescent source for BCF52T/BCF52TX. `written`
 * is required and receives the required size on BUFFER_TOO_SMALL; in that case
 * no byte is written. After output-size preflight, store validates the complete
 * structural and logical source state before it writes, so an integrity error
 * writes no stream bytes and reports zero written bytes. It sorts records in
 * place in that buffer with constant auxiliary storage and performs no
 * allocation. This external operation does not consume or alter
 * max_owned_bytes, allocated_bytes, or peak_allocated_bytes. Load
 * checks `expected_hash_domain_id` exactly, restores the stream's construction
 * policy, preserves logical records/tags, and may use a higher permitted level
 * if replay cannot place the canonical stream at its saved level. Load
 * reconstructs logical records rather than source placement, so a stream from
 * a valid filter can return `BCF_ERR_FULL` when canonical replay cannot fit
 * within its saved policy; that does not imply malformed input. */
#define DRAUGR_BCF_DECLARE_PERSISTENCE_FIXED(prefix, qualifier_)              \
  bcf_err_t prefix##_persistence_size(qualifier_ struct prefix##_t *,        \
                                      size_t *);                               \
  bcf_err_t prefix##_persistence_store(qualifier_ struct prefix##_t *,       \
      uint64_t hash_domain_id, uint8_t *, size_t, size_t *);                  \
  struct prefix##_t *prefix##_persistence_load(const uint8_t *, size_t,      \
      uint64_t expected_hash_domain_id, bcf_err_t *)

DRAUGR_BCF_DECLARE_PERSISTENCE_FIXED(bcf53, const);
DRAUGR_BCF_DECLARE_PERSISTENCE_FIXED(bcf36, const);
DRAUGR_BCF_DECLARE_PERSISTENCE_FIXED(bcf52t, );
#undef DRAUGR_BCF_DECLARE_PERSISTENCE_FIXED

#define DRAUGR_BCF_DECLARE_PERSISTENCE_X(prefix, qualifier_)                 \
  bcf_err_t prefix##_persistence_size(qualifier_ struct prefix##_t *,        \
                                      size_t *);                               \
  bcf_err_t prefix##_persistence_store(qualifier_ struct prefix##_t *,       \
      uint64_t hash_domain_id, uint8_t *, size_t, size_t *);                  \
  struct prefix##_t *prefix##_persistence_load(const uint8_t *, size_t,      \
      uint64_t expected_hash_domain_id, bcf_err_t *)

DRAUGR_BCF_DECLARE_PERSISTENCE_X(bcf53x, const);
DRAUGR_BCF_DECLARE_PERSISTENCE_X(bcf36x, const);
DRAUGR_BCF_DECLARE_PERSISTENCE_X(bcf52tx, );
#undef DRAUGR_BCF_DECLARE_PERSISTENCE_X

#ifdef __cplusplus
}
#endif
#endif /* DRAUGR_BCF_FILTER_PERSISTENCE_H */
