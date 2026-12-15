/**
 * bcf_filter.h — Breadcrumb Filters
 *
 * An approximate-membership filter with insertion, lookup, deletion,
 * enumeration, automatic dynamic sizing, and merge. Fixed BCF53, BCF36, and
 * BCF52T implement the published BCF profiles with Draugr's documented
 * lexicographic-frontier refinement. BCF53X, BCF36X, and BCF52TX are
 * Draugr's variable-X extension motivated by the paper's
 * post-expansion-fingerprint suggestion. The paper is:
 *
 *   Krapivin, Rangarajan, Conway, Farach-Colton, Johnson, and Pandey,
 *   "Breadcrumb Filters: Fast Fully Featured Filters," Proc. ACM Manag.
 *   Data 4, 1, Article 15 (SIGMOD 2026).
 *   https://doi.org/10.1145/3786629
 *
 * Variant names describe their bucket geometry and capabilities:
 *
 *   BCF53    Paper configuration with 53 mini-buckets and 8-bit remainders.
 *            It favors capacity (51 front / 35 backyard slots per bucket);
 *            Table 1 of the paper reports a 0.39% false-positive rate.
 *   BCF36    Paper configuration with 36 mini-buckets and 16-bit remainders.
 *            It favors accuracy (28 / 22 slots); the reported FPR is 0.0018%.
 *   BCF52T   Published threaded profile: 52 mini-buckets, 51 / 35 slots,
 *            and an in-bucket lock bit. Bucket synchronization adds work to
 *            point operations.
 *   ...X     Draugr's variable-X realization of the paper's suggestion to
 *            retain longer fingerprints for post-expansion insertions. X is
 *            selected per record from X0 through X3. Their longest-X
 *            normalization slot count is level-dependent because the code
 *            storing retained-X width grows only when that width becomes
 *            representable. They trade
 *            capacity and fixed-width simplicity for lower FPR growth across
 *            expansions. New records try the longest representable X and
 *            fall back only after its local placement alternatives are
 *            exhausted; equal structural boundary records are considered by
 *            retained width rather than physical order. Retained X is
 *            preserved by expansion and merge. X variants support levels 0
 *            through 3, or at most three expansions.
 *
 * All variants use 64-byte buckets. The fixed variants maintain the
 * lexicographically smallest (mini-bucket, remainder) front prefix. This
 * refines the paper implementation's coarser mini-bucket boundary while
 * preserving its smallest-fingerprint-prefix property and enabling additional
 * negative-query pruning. Callers hash keys uniformly to uint64_t, pass the
 * same fingerprint to every operation, check insertion status, and destroy
 * the returned opaque object. Construction options specify the initial
 * front-bucket count, not an item capacity. CRUMB uses the paper's
 * recoverable integer construction. Draugr supports arbitrary front-bucket
 * counts with its ceiling-padded extension for a partial final C-group;
 * exact per-backyard preimage uniformity is not promised.
 * Fixed `*_slot_capacity()` reports CRUMB-addressable fixed-record slots. X
 * `*_max_x_slot_capacity()` reports CRUMB-addressable slots when every record
 * uses the longest retained-X width representable at the current level. It is
 * normalization denominator for `*_load_factor()`, not an admission bound:
 * shorter records can fit beyond it, so X load factor can exceed 1. X
 * admission remains constrained by encoded record widths, placement, and the
 * workload; as with any bounded-choice filter, no capacity measure guarantees
 * that every insertion is feasible. `*_logical_bytes()`,
 * `*_allocated_bytes()`, and bcf_info_t front/back bucket counts describe
 * physical storage; small CRUMB geometries can retain unreachable interior
 * buckets to preserve direct mapping. Successful duplicate insertions retain
 * multiplicity, and one successful deletion removes one copy. Only delete a
 * fingerprint for which at least one successfully inserted copy has not
 * already been deleted: an approximate-membership collision can otherwise
 * remove another record.
 * X deletion removes a longest retained-X match across the front and both
 * candidate backyards; promotion preserves the exact retained-X record.
 * Insertion manages expansion within immutable construction limits; the public
 * handle stays at the same address. Growth policy and admission coordination
 * are Draugr mechanisms, not paper-specified application APIs. Managed merges
 * of compatible, equal-level fixed profiles can construct next-level
 * prefixes from owner-local runs and assign the overflow by bucket capacity.
 * Byte-capped merges retain bounded front construction or replay. X fronts
 * select a feasible variable-width structural prefix. Source-front spill
 * and both backyards are replayed exactly. Canonical replay at the same
 * destination level is the semantic fallback. This differs from the paper's
 * merge in prefix ordering, backyard handling, retained-X semantics and
 * transactional fallback. Merge and logical restore allocate independent
 * objects. Their optional error output reports BCF_OK on success or the
 * precise failure category.
 */

#ifndef DRAUGR_BCF_FILTER_H
#define DRAUGR_BCF_FILTER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DRAUGR_BCF_API_VERSION 2u
#define BCF_RECORD_STREAM_FORMAT_VERSION 1u

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * Error codes
 * ============================================================================
 */

typedef enum {
  BCF_OK = 0,
  BCF_ERR_INVALID_PARAM, /* Caller input is invalid. */
  BCF_ERR_FULL,      /* Insertion was not committed. */
  BCF_ERR_NOT_FOUND, /* Deletion found no matching fingerprint. */
  BCF_ERR_ALLOC,
  BCF_ERR_INTEGRITY, /* Stored state or an internal invariant is invalid. */
  BCF_ERR_STOPPED,   /* Enumeration callback requested termination. */
  BCF_ERR_OVERFLOW,  /* Required arithmetic is not representable. */
  BCF_ERR_BUFFER_TOO_SMALL, /* Caller output buffer cannot hold the result. */
} bcf_err_t;

/* Required options: struct_size must equal sizeof(bcf_options_t).
 * max_expansions is the absolute level ceiling from the initial geometry:
 * 0 disables growth; ceilings are 7 (53/52T), 15 (36), and 3 (X).
 * Every requested level must have representable index/allocation arithmetic.
 * max_owned_bytes includes the handle, admission slots, live storage, and one
 * unpublished managed candidate/scratch allocation; it excludes allocator
 * overhead, stacks, caller buffers, and optional serialization work. Zero
 * disables only the byte cap.
 * T/TX concurrency_slots bounds admitted operations, not application threads.
 * Zero selects 64 slots; excess callers wait. Nonconcurrent profiles require 0. */
typedef struct {
  size_t struct_size;
  size_t initial_front_buckets;
  uint32_t max_expansions;
  uint32_t concurrency_slots; /* T/TX: zero selects 64; other profiles: zero. */
  size_t max_owned_bytes;
} bcf_options_t;
#define BCF_OPTIONS_INIT(fronts, levels) \
  { sizeof(bcf_options_t), (fronts), (levels), 0u, 0u }

typedef enum {
  BCF_PROFILE_53 = 1, BCF_PROFILE_36, BCF_PROFILE_52T,
  BCF_PROFILE_53X, BCF_PROFILE_36X, BCF_PROFILE_52TX
} bcf_profile_id_t;

typedef enum {
  BCF_CAPACITY_FIXED_SLOTS = 1, /* CRUMB-addressable fixed-width slots. */
  BCF_CAPACITY_MAX_X_NORMALIZATION /* Addressable slots at max X width. */
} bcf_capacity_kind_t;

typedef struct {
  /* Number of successfully committed inputs. On operation failure, input
   * completed was attempted and failed; later inputs were not attempted. */
  size_t completed;
  bcf_err_t error;
} bcf_batch_result_t;

typedef struct {
  uint64_t canonical_fingerprint;
  uint32_t retained_x;
} bcf_x_fingerprint_t;

/* Optional result from a successful raw X insertion. `retained_x` is the
 * actual stored tag. `preferred_x` is the longest tag representable by the
 * generation that committed this record; `fell_back` is true exactly when the
 * stored tag is shorter. An insert() caller may pass NULL. The structure is
 * cleared before every attempt, and its fields are meaningful only when the
 * function returns BCF_OK. */
typedef struct {
  uint32_t retained_x;
  uint32_t preferred_x;
  bool fell_back;
} bcf_x_insert_info_t;

/* Logical stream metadata, not a byte-serializable native structure. Form it
 * from one externally quiescent get_info()/enumerate() snapshot: copy profile,
 * base_front_buckets, base_remainder_bits, level, and count from bcf_info_t,
 * then set format_version to BCF_RECORD_STREAM_FORMAT_VERSION. An application
 * persistence format must encode these fields and the enumerated records
 * explicitly. See bcf_filter_persistence.h for Draugr's optional compact
 * byte-buffer format. */
typedef struct {
  uint32_t format_version; /* BCF_RECORD_STREAM_FORMAT_VERSION. */
  bcf_profile_id_t profile;
  uint64_t base_front_buckets;
  uint32_t base_remainder_bits;
  uint32_t saved_level;
  uint64_t record_count;
} bcf_record_stream_info_t;

typedef struct {
  bcf_profile_id_t profile;
  bcf_capacity_kind_t capacity_kind;
  size_t base_front_buckets, front_buckets, back_buckets;
  uint32_t base_remainder_bits, remainder_bits, level, max_expansions;
  uint32_t front_capacity, back_capacity, concurrency_slots;
  size_t count;
  /* Matches capacity_kind and is addressable normalization, not an admission
   * guarantee. front_buckets/back_buckets and byte fields are physical. */
  size_t capacity;
  size_t logical_bytes, allocated_bytes, peak_allocated_bytes;
  size_t max_owned_bytes;
  double load_factor;
} bcf_info_t;

#define BCF_PLAN_MAX_LEVELS 16u
/* Checked sizes, not a promise of placement feasibility. normalized_capacity
 * uses CRUMB-addressable slots (and longest-width X records), while byte
 * fields describe physical storage. */
typedef struct {
  uint32_t level_count;
  size_t control_bytes;
  size_t active_owned_bytes[BCF_PLAN_MAX_LEVELS];
  size_t candidate_owned_bytes[BCF_PLAN_MAX_LEVELS];
  size_t logical_bytes[BCF_PLAN_MAX_LEVELS];
  size_t normalized_capacity[BCF_PLAN_MAX_LEVELS];
  size_t initial_total_bytes;
  size_t maximum_steady_total_bytes;
  size_t maximum_growth_peak_bytes;
} bcf_plan_t;

/* Each variant has a distinct opaque type and symbol prefix. Choosing a
 * variant is a source-level decision; objects are not interchangeable between
 * variants, and the library performs no runtime variant dispatch. */
struct bcf53_t;
struct bcf36_t;
struct bcf52t_t;
struct bcf53x_t;
struct bcf36x_t;
struct bcf52tx_t;
typedef bool (*bcf_fingerprint_fn)(uint64_t fingerprint, void *ctx);
typedef bool (*bcf_x_fingerprint_fn)(uint64_t canonical_fingerprint,
                                     uint32_t retained_x, void *ctx);

/* When multiple independent argument preconditions are violated, the reported
 * error category is unspecified. A failed scalar insertion/reinsertion commits
 * no record and publishes no replacement generation. Single-threaded storage is
 * unchanged; other T/TX
 * operations may independently change the object. Diagnostic peak allocation
 * counters may change on failure. FULL means this placement/build procedure
 * exhausted its limits, not that every possible packing is impossible.
 *
 * Raw X insertion exhausts shorter-tag fallback before requesting growth. A
 * raw duplicate is another raw insertion and independently selects the
 * generation's preferred tag or fallback; only reinsert preserves a supplied
 * tag.
 * Its optional bcf_x_insert_info_t output reports the tag selected by the
 * committed generation; a NULL output requests no per-insertion observation.
 * retained_x_histogram() scans the current X table into four physical-record
 * counts for X0 through X3. It is an observational snapshot of retained-tag
 * mix, not a maintained counter or an FPR estimate.
 * Enumeration exposes each stored copy as a canonical fingerprint, plus a
 * retained-X tag for X filters; it does not recover the original 64-bit hash.
 * Reinsert an X pair into the same X variant and base geometry to copy its
 * matching set. reinsert preserves the tag and grows to its required level if
 * permitted. An invalid tag/noncanonical value returns INVALID_PARAM; a valid
 * tag excluded by the level limit returns FULL. Variant provenance is external
 * and unchecked. A false callback stops enumeration with BCF_ERR_STOPPED.
 *
 * The caller must ensure that both merge inputs were populated from the same
 * external hash/fingerprint domain. Merge also requires compatible
 * variant/base geometry, permits unequal current levels, and preserves
 * duplicates. It preserves logical records and X tags, not a canonical
 * physical bucket layout. Explicit output options establish an independent
 * policy with the same base geometry. Construction starts at the larger input
 * level and may retry higher permitted levels. It need not add a level, and
 * can succeed at a terminal level.
 *
 * Restore consumes logical stream metadata and a record array, not a binary
 * file format; the optional persistence module decodes its byte stream into
 * this same logical form. Validate version/profile/base/saved level/count and every record;
 * malformed streams return INTEGRITY, incompatible output options INVALID_PARAM,
 * and a saved level excluded by policy FULL. It starts at the saved level and
 * may retry higher levels. Success preserves records/tags, not physical packing.
 * A NULL record array is permitted only for an empty stream; a nonempty NULL
 * array returns INVALID_PARAM. No partial object is returned.
 *
 * Mutation batches process in order and stop at the first error (including
 * NOT_FOUND on deletion). completed counts successfully committed inputs; if
 * an operation fails, input completed was attempted and later inputs are
 * unattempted. Validation failure occurs before any input is attempted. A
 * zero-length mutation batch permits a NULL array but still requires an
 * object. Query batches accept 1..64 fingerprints and return a bitmask;
 * invalid object/array/count returns zero.
 *
 * Reset retains current geometry, level, and original policy. It never shrinks
 * or replenishes the expansion allowance. validate is an exhaustive structural
 * check, not a constant-time health probe. plan allocates nothing and reports
 * checked geometry/costs for all configured levels, even if the byte cap excludes
 * future growth. plan fails with FULL if initial storage exceeds the cap.
 * Failed plan/get_info outputs are cleared when an output pointer is supplied.
 */

#define DRAUGR_BCF_DECLARE_FIXED_VARIANT(prefix, qualifier_)                   \
  bcf_err_t prefix##_plan(const bcf_options_t *, bcf_plan_t *);                \
  struct prefix##_t *prefix##_create(const bcf_options_t *, bcf_err_t *);      \
  void prefix##_destroy(struct prefix##_t *);                                \
  bcf_err_t prefix##_reset(struct prefix##_t *);                              \
  bcf_err_t prefix##_insert(struct prefix##_t *, uint64_t);                   \
  bool prefix##_lookup(qualifier_ struct prefix##_t *, uint64_t);             \
  bcf_err_t prefix##_delete(struct prefix##_t *, uint64_t);                   \
  size_t prefix##_count(qualifier_ struct prefix##_t *);                      \
  bool prefix##_validate(qualifier_ struct prefix##_t *);                     \
  size_t prefix##_slot_capacity(qualifier_ struct prefix##_t *);              \
  double prefix##_load_factor(qualifier_ struct prefix##_t *);                \
  size_t prefix##_allocated_bytes(qualifier_ struct prefix##_t *);            \
  size_t prefix##_logical_bytes(qualifier_ struct prefix##_t *);              \
  bcf_err_t prefix##_get_info(qualifier_ struct prefix##_t *, bcf_info_t *);   \
  bcf_batch_result_t prefix##_batch_insert(struct prefix##_t *,               \
                                           const uint64_t *, size_t);         \
  uint64_t prefix##_batch_query(qualifier_ struct prefix##_t *,               \
                                 const uint64_t *, size_t);                  \
  bcf_batch_result_t prefix##_batch_delete(struct prefix##_t *,               \
                                           const uint64_t *, size_t);         \
  bcf_err_t prefix##_enumerate(const struct prefix##_t *,                     \
                                bcf_fingerprint_fn, void *);                \
  struct prefix##_t *prefix##_merge(const struct prefix##_t *,                \
      const struct prefix##_t *, const bcf_options_t *, bcf_err_t *);         \
  struct prefix##_t *prefix##_restore(const bcf_record_stream_info_t *,       \
      const uint64_t *, size_t, const bcf_options_t *, bcf_err_t *)

DRAUGR_BCF_DECLARE_FIXED_VARIANT(bcf53, const);
DRAUGR_BCF_DECLARE_FIXED_VARIANT(bcf36, const);
DRAUGR_BCF_DECLARE_FIXED_VARIANT(bcf52t, );
#undef DRAUGR_BCF_DECLARE_FIXED_VARIANT

#define DRAUGR_BCF_DECLARE_X_VARIANT(prefix, qualifier_)                   \
  bcf_err_t prefix##_plan(const bcf_options_t *, bcf_plan_t *);                \
  struct prefix##_t *prefix##_create(const bcf_options_t *, bcf_err_t *);      \
  void prefix##_destroy(struct prefix##_t *);                                \
  bcf_err_t prefix##_reset(struct prefix##_t *);                              \
  bcf_err_t prefix##_insert(struct prefix##_t *, uint64_t,                    \
                             bcf_x_insert_info_t *);                          \
  bcf_err_t prefix##_reinsert(struct prefix##_t *, uint64_t, uint32_t);       \
  bool prefix##_lookup(qualifier_ struct prefix##_t *, uint64_t);             \
  bcf_err_t prefix##_delete(struct prefix##_t *, uint64_t);                   \
  size_t prefix##_count(qualifier_ struct prefix##_t *);                      \
  bool prefix##_validate(qualifier_ struct prefix##_t *);                     \
  size_t prefix##_max_x_slot_capacity(qualifier_ struct prefix##_t *);       \
  double prefix##_load_factor(qualifier_ struct prefix##_t *);                \
  size_t prefix##_allocated_bytes(qualifier_ struct prefix##_t *);            \
  size_t prefix##_logical_bytes(qualifier_ struct prefix##_t *);              \
  bcf_err_t prefix##_get_info(qualifier_ struct prefix##_t *, bcf_info_t *);   \
  bcf_batch_result_t prefix##_batch_insert(struct prefix##_t *,               \
                                           const uint64_t *, size_t);         \
  uint64_t prefix##_batch_query(qualifier_ struct prefix##_t *,               \
                                 const uint64_t *, size_t);                  \
  bcf_batch_result_t prefix##_batch_delete(struct prefix##_t *,               \
                                           const uint64_t *, size_t);         \
  bcf_err_t prefix##_enumerate(const struct prefix##_t *,                     \
                                bcf_x_fingerprint_fn, void *);                \
  bcf_err_t prefix##_retained_x_histogram(qualifier_ struct prefix##_t *,     \
                                          uint64_t counts[4]);                 \
  struct prefix##_t *prefix##_merge(const struct prefix##_t *,                \
      const struct prefix##_t *, const bcf_options_t *, bcf_err_t *);         \
  struct prefix##_t *prefix##_restore(const bcf_record_stream_info_t *,       \
      const bcf_x_fingerprint_t *, size_t, const bcf_options_t *, bcf_err_t *)

DRAUGR_BCF_DECLARE_X_VARIANT(bcf53x, const);
DRAUGR_BCF_DECLARE_X_VARIANT(bcf36x, const);
DRAUGR_BCF_DECLARE_X_VARIANT(bcf52tx, );
#undef DRAUGR_BCF_DECLARE_X_VARIANT

/* BCF52T/BCF52TX point operations and batches may run concurrently. Admission
 * protects generation lifetime before decoding or prefetch; bucket locks still
 * protect membership operations. Even lookup requires writable memory. Query
 * batches are not simultaneous snapshots. Reset/count/load/validate/get_info
 * block admission and drain active operations; geometry/byte getters serialize
 * with replacement without scanning buckets. These are blocking mechanisms:
 * stalled admitted callers can delay growth, and a stalled grower can delay
 * admission. No fairness or lock-free progress guarantee is made.
 *
 * Enumeration and merge require external quiescence throughout; admission does
 * not make them concurrent. Destruction requires no active, queued, or future
 * callers. Reentry, signal use, cancellation, and nonlocal exit while holding
 * synchronization are unsupported; the application owns handle lifetime.
 * Other variants are single-threaded per object. Fixed profiles and BCF52TX
 * derive count/load from metadata in O(bucket count); BCF53X/36X cache count. */

#ifdef __cplusplus
}
#endif

#endif /* DRAUGR_BCF_FILTER_H */
