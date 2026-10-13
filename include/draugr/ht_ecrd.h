#ifndef DRAUGR_HT_ECRD_H
#define DRAUGR_HT_ECRD_H

#include "draugr/ht.h"
#include "draugr/ht_cache.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Creation rejects effective limits above these ceilings, without clamping.
 * Zero configuration fields still select defaults. Capacity may reduce the
 * effective limits. These bound policy search, not directory maintenance,
 * collision traversal, or generation transitions. */
#define HT_ECRD_MAX_SELECTION_CANDIDATES 64U
#define HT_ECRD_MAX_AFFECTED_ENTRIES_PER_ADMISSION 64U
/* Reserve a staging slot and directory sentinel. The resulting bucket
 * directories must also fit HT_BARE_MAX_CAPACITY at their 0.85 high-water
 * mark; allocation can impose a lower practical capacity. */
#define HT_ECRD_MAX_CAPACITY \
    ((((size_t)HT_BARE_MAX_CAPACITY / 20U) * 17U) + \
     (((size_t)HT_BARE_MAX_CAPACITY % 20U) * 17U / 20U) - 1U)

#ifdef __cplusplus
extern "C" {
#endif

/*
 * E-CRD — Expected Cost-Reduction Density
 *
 * A byte-bounded, generation-scoped cache policy that seeks to maximize
 * estimated future valid application cost avoided by the resident set,
 * subject to resident-count and external-byte limits.
 *
 * Entry validity is externally determined. Elapsed age carries no
 * intrinsic penalty; temporal or request-exposure metadata matters only
 * insofar as it helps estimate future valid use. An invalidation event
 * makes an entry's prospective cost reduction zero.
 *
 * Ranking assumes the active generation supplies a common future-validity
 * horizon. Key-specific stale retirement is handled reactively, not predicted
 * by the score. The implementation estimates demand as
 * Q8 event mass under one common block-epoch decay clock and multiplies it by
 * a static per-residency estimate of the application cost reduction from one
 * future valid hit. One epoch spans 16 demand windows; at an
 * epoch boundary inherited mass is halved with downward rounding. A demand
 * window contains demand_exposure_window_requests logical requests, defaulting
 * to capacity. Evidence is aligned to the same current epoch before it is
 * compared or merged. Time since the latest hit is not an independent score,
 * and decay never increases inherited evidence. Weak evidence eventually
 * reaches zero after long inactivity. Positive observations and aligned merges
 * saturate at the representation ceiling; they never cause local forgetting.
 *
 * The public capacity bounds all resident payloads. It is partitioned into a
 * protected main tier and a small internal victim tier, which retains recently
 * demoted payloads and makes sampled replacement decisions temporarily
 * reversible. Admission evaluates both main and victim placement. A candidate
 * that does not deserve main protection may enter the victim tier, replacing
 * a bounded FIFO tail prefix when its rate exceeds the aggregate final loss.
 * Among evaluated feasible plans, the planner prefers greater resident-set
 * gain, then greater MAIN-protection gain, then fewer drops and affected
 * entries. After a mutation, an idle MAIN slot is filled from the oldest queued
 * rescue or otherwise from the victim head. A victim's first hit grants one FIFO
 * renewal; its second hit may enter a fixed eight-entry rescue queue without
 * further renewal. The request is advisory:
 * a pending victim may still be selected by an improving admission before its
 * queue turn. Each put performs at most one sampled queued-rescue attempt
 * before admission. Filling MAIN slots made vacant by a completed transaction
 * may additionally promote queued victims without sampling, bounded by the
 * rescue-queue and transaction limits. Rescue only exchanges MAIN and VICTIM
 * protection; it never removes a resident payload. A failed rescue leaves the
 * victim resident, and a later victim hit may request another bounded attempt
 * using the updated evidence.
 *
 * The victim tier is limited to approximately one eighth of total resident
 * slots and one eighth of the dynamic external-byte budget. Both are internal
 * compile-time policy constants. Existing victims are normally drained from
 * the FIFO tail. During admission, an already-planned main demotion may instead
 * be dropped when it is the feasible lower-loss choice; a main entry larger
 * than the whole victim byte target likewise bypasses grace when selected.
 *
 * Main-tier placement and victim rescue compare total estimated reduction
 * rate. External-byte reclamation uses estimated reduction density and
 * only considers entries that actually release external bytes. Under combined
 * slot and byte pressure, a zero-byte drop may first relieve the slot deficit;
 * a one-step bounded comparison may choose it when the immediately exposed
 * victim tail or planned demotion completes byte reclamation at lower
 * aggregate loss. Both drops are selected together, so this lookahead does
 * not introduce another resident scan. Candidates and rescues must improve
 * the relevant quantity by more than an internal 1/16 hysteresis margin.
 * Admission is also approved only when the candidate's total rate exceeds the
 * aggregate rate of entries that the complete transaction finally makes
 * nonresident by that margin.
 * A free-capacity MAIN admission bypasses candidate collection. Under
 * pressure, the planner first checks every visible zero/one-drop transaction
 * and then uses a deterministic bounded multi-drop heuristic.
 * This avoids policy churn from estimator noise and preserves main-tier
 * ordering even while victim grace is available. Selection steps, score
 * evaluations, batches, and affected resident entries are explicitly bounded.
 * Collection is linear in the bounded MAIN sample, victim prefix, and rescue
 * queue. The zero/one-drop stage may compare each eligible MAIN demotion with
 * every visible direct-MAIN drop; the sample is limited to 64 entries.
 * Multi-drop work is bounded by the configured transaction limit. Hash lookup
 * retains the expected probing complexity of ht_bare plus traversal of live
 * entries sharing the same 48-bit directory hash. Both directories
 * defensively mix their placement bits to prevent turnover from clustering
 * sequential caller hashes while preserving short low-bit runs for locality.
 * A mixed 48-bit projection selects the directory bucket. The complete
 * 64-bit hash identifies records within that bucket and is the identity used
 * by nonresident history. Resident matches additionally apply eq_fn when
 * supplied.
 *
 * Resident and history lookups use separate preallocated ht_bare directories.
 * Each directory maps a 48-bit projection to one stable, E-CRD-owned bucket
 * whose chain contains only current authoritative slots. Empty mappings
 * are removed through the public ht_bare API and their buckets are recycled
 * immediately. Tombstone compaction is amortized across removals, deferred off
 * get, and serviced by a later mutation; one such mutation may therefore do
 * O(directory capacity) work. Full directory reconstruction remains
 * exceptional recovery from a reported insertion or removal failure.
 *
 * Fixed-byte accounting reserves each internal ht_bare directory's
 * always-present spill lane and bounded-probe overflow stash. Directory hashes
 * avoid bare-table sentinel values, so spill growth is unreachable. The
 * max_bytes limit includes fixed generation-ranking scratch, retained cache
 * allocations, and charged external payload bytes. Generation transitions do
 * not allocate. Temporary overlap internal to ht_bare rebuild/compaction is
 * still outside that bound. When HT_ECRD_TELEMETRY is enabled, diagnostic
 * counters and sidecars are deliberately outside max_bytes so observation
 * cannot change policy decisions; snapshots report that overhead separately.
 *
 * A bounded metadata-only nonresident history retains demand-estimator state
 * after final eviction or any demand that does not remain resident. Matching
 * state is consumed by a later miss and transferred into its request token.
 * If another serialized miss creates matching history before that token is
 * submitted, put merges the late evidence before scoring or insertion.
 * Generation changes retire both resident tiers, align and merge their
 * demand-only evidence with existing history, and retain the strongest
 * common-decay demand priors without applying a generation-specific discount.
 * Clear remains the explicit full demand-model reset.
 * History identity is the complete 64-bit hash within the demand-model
 * lifetime, even when resident equality also uses eq_fn. With eq_fn, a hash
 * collision may mix policy evidence but cannot return a mismatched resident
 * payload. Without eq_fn, the caller promises that the 64-bit hash itself is
 * the unique key identity, so equal hashes intentionally identify one key.
 */
typedef struct ht_ecrd ht_ecrd_t;

/* Demand evidence uses unsigned Q8 event mass. One observed request contributes
 * this many units. Exposed request/debug evidence fields use the same units. */
#define HT_ECRD_DEMAND_EVENT_UNIT UINT32_C(256)

/* E-CRD is not thread-safe. Callers must serialize every operation,
 * including access to a borrowed entry returned by ht_ecrd_get(). While an
 * entry is resident, callers must not modify bytes observed by hash_fn or
 * eq_fn, ownership represented by external_bytes, or data required by
 * dispose_fn. Remove and reinsert to change identity or charged ownership.
 * Other value fields may be modified while the borrowed pointer remains valid,
 * under the same external synchronization as cache operations.
 * Equal keys under eq_fn must have equal hashes. Stored entries support
 * alignment up to _Alignof(max_align_t); entry_size must preserve the entry
 * type's alignment in an array, as sizeof(type) does for supported types.
 * Over-aligned types are not supported, regardless of internal block alignment. */

typedef enum {
    HT_ECRD_REMOVE_EVICT = 0,
    HT_ECRD_REMOVE_EXPLICIT,
    HT_ECRD_REMOVE_GENERATION,
    HT_ECRD_REMOVE_CLEAR,
    HT_ECRD_REMOVE_DESTROY,
    HT_ECRD_REMOVE_STALE,
    HT_ECRD_REMOVE_INTERNAL_RESET
} ht_ecrd_remove_reason_t;

/* Called synchronously while removing an entry. The entry is valid only for
 * the duration of the callback. The callback must not reenter the cache. */
typedef void (*ht_ecrd_dispose_fn)(void *entry, size_t entry_size,
                                    ht_ecrd_remove_reason_t reason,
                                    void *ctx);

typedef enum {
    HT_ECRD_HIT_USABLE = 0,
    HT_ECRD_HIT_STALE_RETIRE,
    HT_ECRD_HIT_INCOMPATIBLE_KEEP
} ht_ecrd_hit_status_t;

/* Classify a matching resident for the current request. STALE_RETIRE means
 * globally stale for this key. INCOMPATIBLE_KEEP is a request-specific miss:
 * the resident remains intact and no completion token is returned. The
 * callback is read-only and must not reenter or mutate the cache. */
typedef ht_ecrd_hit_status_t (*ht_ecrd_hit_status_fn)(
    const void *entry, size_t entry_size, void *ctx);

typedef enum {
    HT_ECRD_REQUEST_INVALID = 0,
    HT_ECRD_REQUEST_OPEN_ABSENT,
    HT_ECRD_REQUEST_OPEN_STALE,
    HT_ECRD_REQUEST_CONSUMED
} ht_ecrd_request_kind_t;

#ifdef HT_ECRD_TELEMETRY
typedef enum {
    HT_ECRD_HISTORY_NONE = 0,
    HT_ECRD_HISTORY_VICTIM_DROP,
    HT_ECRD_HISTORY_MAIN_PROTECTION_REJECT,
    HT_ECRD_HISTORY_MAIN_DROP,
    HT_ECRD_HISTORY_UNRETAINED_MISS,
    HT_ECRD_HISTORY_STALE_RETIRE,
    HT_ECRD_HISTORY_FINAL_LOSS_REJECT,
    HT_ECRD_HISTORY_WORK_BOUND_REJECT,
    HT_ECRD_HISTORY_NO_FEASIBLE_PLAN_REJECT,
    HT_ECRD_HISTORY_ZERO_VALUE_REJECT,
    HT_ECRD_HISTORY_TOO_LARGE,
    HT_ECRD_HISTORY_GENERATION_RETIRE
} ht_ecrd_history_origin_t;
#endif

/* A miss token associates later recomputation with observed demand and any
 * matching nonresident evidence. Initialize storage with HT_ECRD_REQUEST_INIT
 * or ht_ecrd_request_init() before its first get. A get accepts INVALID or
 * CONSUMED storage and rejects an OPEN token without modifying cache state.
 * Exactly one put or abandon consumes an OPEN token. An OPEN token is
 * move-only by contract: copying its bytes or reinitializing it instead of
 * completing it is unsupported and can duplicate or discard demand evidence.
 * Runtime checks cannot detect independently copied OPEN tokens; keep one
 * owner for each outstanding miss and complete it with put or abandon.
 * On a hit or generation mismatch, only kind is defined; the remaining fields
 * are populated only for a miss. The demand_event_mass field is an internal
 * policy numerator expressed in HT_ECRD_DEMAND_EVENT_UNIT units per observed
 * request; callers must carry it unchanged as part of the move-only token. */
typedef struct {
    const ht_ecrd_t *owner;
    uint64_t request_epoch;
    uint64_t demand_epoch;
    uint64_t request_sequence;
    uint64_t generation;
    uint64_t key_hash;
    uint64_t demand_observation_start_window;
    uint32_t demand_event_mass;
    /* Private diagnostic origin/reserved word: identical ABI in all builds.
     * Builds without HT_ECRD_TELEMETRY ignore it; callers must not interpret
     * or modify it. */
    uint32_t history_origin;
    ht_ecrd_request_kind_t kind;
} ht_ecrd_request_t;

#ifdef __cplusplus
#define HT_ECRD_REQUEST_INIT {}
#else
#define HT_ECRD_REQUEST_INIT {0}
#endif

void ht_ecrd_request_init(ht_ecrd_request_t *request);

typedef struct {
    /* Maximum total resident payload count. The implementation partitions it
     * between main and victim tiers. One further byte-accounted inactive
     * staging slot prepares admission before activation. */
    size_t capacity;
    size_t entry_size;
    size_t max_bytes;
    /* Zero selects the internal defaults: 16 steps, 16 scores, 4 batches,
     * and 8 affected resident entries per admission transaction. Creation
     * rejects min(MAIN capacity, steps*batches, scores*batches) > 64 or
     * min(capacity, affected entries) > 64, after resolving defaults.
     * Products are evaluated in 64 bits; neither limit is clamped to 64.
     * A rescue attempt scans at most min(MAIN size, steps, 64) entries,
     * including entries that do not fit the available VICTIM bytes. */
    uint32_t eviction_sample_steps;
    uint32_t eviction_sample_scores;
    uint32_t max_selection_batches;
    /* Bounds all affected resident entries, including MAIN demotions, direct
     * MAIN drops, and VICTIM drops. */
    uint32_t max_affected_entries_per_admission;
    /* Logical requests per common-decay window. Zero selects capacity. */
    uint64_t demand_exposure_window_requests;
    /* hash_fn must accept both get's lookup-key representation and put's
     * stored-entry representation, yielding the same hash for one logical
     * key. eq_fn must likewise accept a candidate entry as its key-side input
     * during duplicate put detection. Callbacks must return normally: they
     * must not reenter or mutate the cache, longjmp, or let a C++ exception
     * cross the C callback boundary. */
    ht_cache_hash_fn hash_fn;
    /* When NULL, the caller guarantees that the complete 64-bit hash is the
     * unique key identity. Distinct generic keys require an equality callback. */
    ht_cache_eq_fn eq_fn;
    ht_ecrd_dispose_fn dispose_fn;
    void *user_ctx;
} ht_ecrd_config_t;

typedef struct {
    /* Bytes owned exclusively through the entry. Inline entry and policy
     * metadata are included in fixed cache storage. These bytes and the cost
     * estimate below initialize a new residency; PUT_EXISTS retains the
     * incumbent residency's original values. */
    size_t external_bytes;
    /* Estimated application cost reduction from one future valid hit, in
     * nanoseconds. Observed recomputation duration is an appropriate proxy
     * when resident-hit cost is negligible. Zero is a measured absence of
     * benefit, not an unknown estimate, and is rejected without planning. */
    uint64_t estimated_cost_reduction_ns;
} ht_ecrd_value_t;

typedef enum {
    HT_ECRD_PUT_OK = 0,
    HT_ECRD_PUT_EXISTS,
    HT_ECRD_PUT_REJECTED_MAIN_PROTECTION,
    HT_ECRD_PUT_REJECTED_FINAL_LOSS,
    HT_ECRD_PUT_REJECTED_WORK_BOUND,
    HT_ECRD_PUT_REJECTED_NO_FEASIBLE_PLAN,
    HT_ECRD_PUT_REJECTED_ZERO_VALUE,
    HT_ECRD_PUT_STALE_GENERATION,
    HT_ECRD_PUT_STALE_REQUEST,
    HT_ECRD_PUT_TOO_LARGE,
    HT_ECRD_PUT_INVALID,
    HT_ECRD_PUT_INTERNAL_ERROR
} ht_ecrd_put_result_t;

/* True for every policy, work-bound, feasibility, or size rejection. */
bool ht_ecrd_put_result_is_admission_rejection(
    ht_ecrd_put_result_t result);

typedef struct {
    size_t entries;
    /* Exact requested bytes of all currently retained cache-owned allocations,
     * including optional telemetry/debug storage when enabled. */
    size_t internal_retained_bytes;
    /* Sum of resident entries' caller-supplied external_bytes charges. This
     * is ownership accounting, not evidence of physical allocation. */
    size_t external_resident_bytes;
    /* Existing conservative policy budget: reserved internal storage (including
     * scratch and directory spill/stash) plus external resident charges.
     * Optional diagnostic overhead remains excluded from this budget. */
    size_t policy_charged_bytes;
    /* Checked sum of internal_retained_bytes and external_resident_bytes. */
    size_t total_accounted_retained_bytes;
} ht_ecrd_accounting_t;

/* Serialized read-only query: requires the same external synchronization as
 * every cache operation, and must not be called from a cache callback. Does not
 * allocate, record demand, change counters/tokens, or mutate the cache. Reports
 * exact accounted requested bytes, excluding allocator overhead, RSS, and
 * transient overlap during ht_bare maintenance. Returns false for NULL arguments
 * or unrepresentable byte sums, leaving *accounting unchanged on failure.
 * Only a live cache may be queried; no access is valid after destroy. */
bool ht_ecrd_accounting(const ht_ecrd_t *cache,
                        ht_ecrd_accounting_t *accounting);

#ifdef HT_ECRD_TELEMETRY
#define HT_ECRD_TELEMETRY_SCHEMA_VERSION 1U

typedef struct {
    uint32_t schema_version;
    size_t entries;
    size_t main_entries;
    size_t victim_entries;
    size_t main_capacity;
    size_t victim_capacity;
    size_t victim_external_bytes;
    size_t victim_external_byte_target;
    size_t unused_victim_slots;
    /* Conservative budget charge, including maximum reserved index spill. */
    size_t policy_charged_bytes;
    /* Current policy allocations plus charged external payload bytes. */
    size_t policy_retained_bytes;
    /* Optional diagnostic storage excluded from the policy byte budget. */
    size_t telemetry_overhead_bytes;
    /* Total E-CRD-owned retained bytes accounted by the implementation.
     * Excludes allocator metadata, transient maintenance overlap, and RSS. */
    size_t total_accounted_retained_bytes;
    size_t byte_limit;
    size_t nonresident_history_entries;
    size_t nonresident_history_capacity;
    uint64_t generation;
    /* The numeric generation is not active when this is false. */
    bool generation_bound;
    uint64_t hits;
    uint64_t main_hits;
    uint64_t victim_hits;
    uint64_t misses;
    /* Key and generation matched, but the global-staleness predicate
     * retired the resident. Included in misses, not hits. */
    uint64_t stale_matches;
    uint64_t insertions;
    /* VICTIM-target admissions, including bounded
     * replacements of a lower-value victim-tail prefix. */
    uint64_t victim_target_admissions;
    /* Usable hits by residents originally admitted through the VICTIM target,
     * including hits after later promotion to MAIN. */
    uint64_t victim_target_lineage_hits;
    uint64_t evictions;
    uint64_t victim_demotions;
    uint64_t victim_rescues;
    /* Unsuccessful rescue attempts, not lookup misses. */
    uint64_t victim_rescue_misses;
    uint64_t victim_renewals;
    uint64_t rescue_requests;
    uint64_t rescue_queue_full;
    uint64_t rescue_attempts;
    uint64_t rescue_no_fit;
    uint64_t rescue_rate_rejections;
    uint64_t pending_rescue_final_drops;
    uint64_t victim_final_drops;
    /* Sum of planner and zero-value policy rejections below. Too-large values
     * are counted separately because no admission plan can retain them. */
    uint64_t admission_rejections;
    uint64_t main_protection_rejections;
    uint64_t final_loss_rejections;
    uint64_t work_bound_rejections;
    uint64_t no_feasible_plan_rejections;
    uint64_t zero_value_rejections;
    uint64_t too_large_rejections;
    uint64_t internal_errors;
    /* Misses supplied with positive aligned nonresident demand evidence. */
    uint64_t nonresident_history_hits;
    /* Each origin counter classifies the matching record's latest stored
     * lineage; merged evidence may have additional prior provenance. */
    uint64_t history_victim_drop_hits;
    uint64_t history_main_protection_reject_hits;
    uint64_t history_final_loss_reject_hits;
    uint64_t history_work_bound_reject_hits;
    uint64_t history_no_feasible_plan_reject_hits;
    uint64_t history_zero_value_reject_hits;
    uint64_t history_too_large_hits;
    uint64_t history_main_drop_hits;
    uint64_t history_unretained_miss_hits;
    uint64_t history_stale_retire_hits;
    uint64_t history_generation_retire_hits;
    uint64_t direct_main_drops;
    uint64_t history_evictions;
    uint64_t admission_final_drops;
    uint64_t selection_steps;
    uint64_t selection_scores;
    uint64_t resident_directory_maintenance_runs;
    uint64_t history_directory_maintenance_runs;
    /* Retired resident entries, not generation-transition events. */
    uint64_t generation_retirements;
    uint64_t bytes_rejected;
} ht_ecrd_telemetry_snapshot_t;

typedef enum {
    HT_ECRD_TELEMETRY_JSON = 0,
    HT_ECRD_TELEMETRY_MARKDOWN
} ht_ecrd_telemetry_format_t;
#endif

ht_ecrd_t *ht_ecrd_create(const ht_ecrd_config_t *config);
void ht_ecrd_destroy(ht_ecrd_t *cache);
/* Invalidates all outstanding miss tokens. After the cache is rebound to the
 * same generation, a put reports HT_ECRD_PUT_STALE_REQUEST and consumes the
 * token; before rebinding it reports HT_ECRD_PUT_STALE_GENERATION. */
void ht_ecrd_clear(ht_ecrd_t *cache);

/* Advance the active generation and retire older entries. Demand-only evidence
 * is transferred to nonresident history without changing its estimated rate;
 * resident cost estimates are never carried across the boundary. When more
 * priors exist than history can hold, the highest demand-rate priors survive,
 * with lower hashes breaking ties in aligned event mass. The
 * demand-exposure clock remains monotonic when the complete transfer succeeds.
 * Outstanding old-generation tokens cannot publish payload or cost state, but
 * their demand is restored when the demand-model epoch still matches. If the
 * transfer encounters a directory failure, the generation still advances and
 * invalidates outstanding tokens, but all partially carried history is
 * discarded and demand exposure restarts rather than retaining a biased
 * subset. A lower generation is rejected, making completion of an
 * old request unable to roll the cache back. Equal generations are a no-op.
 * The first get may bind an uninitialized cache in O(1); every later generation
 * change must use this function before get. Retirement is synchronous and may
 * invoke one callback per resident. Key and hash identity must remain stable
 * across generations for the carried demand evidence to be meaningful. */
bool ht_ecrd_advance_generation(ht_ecrd_t *cache, uint64_t generation);

/* One call represents one demand and advances the request clock exactly once.
 * A usable hit updates demand evidence and returns a pointer borrowed until
 * mutation. A miss initializes request for a later put or abandon. request
 * may be NULL when the caller will not insert after a miss. It must be
 * initialized and must not already hold an open miss token. An OPEN request
 * is left untouched and the lookup records no demand. A generation different
 * from the bound generation returns NULL with an invalid request and records
 * no demand; call ht_ecrd_advance_generation() explicitly, then retry. */
void *ht_ecrd_get(ht_ecrd_t *cache, const void *key, size_t key_len,
                   uint64_t generation, ht_ecrd_request_t *request);

/* Like ht_ecrd_get, but a matching entry is credited as a hit only when
 * status_fn is NULL or returns HT_ECRD_HIT_USABLE. STALE_RETIRE removes the
 * globally stale resident and returns a completion token. INCOMPATIBLE_KEEP
 * leaves the resident unchanged, returns NULL, and leaves request invalid;
 * cacheable request variants must use distinct keys. Incompatible-kept lookups
 * advance global demand exposure but receive no per-item demand credit and
 * are excluded from both telemetry hits and misses. */
void *ht_ecrd_get_if(ht_ecrd_t *cache, const void *key, size_t key_len,
                     uint64_t generation,
                     ht_ecrd_hit_status_fn status_fn, void *status_ctx,
                     ht_ecrd_request_t *request);

/* A put completes the miss represented by request and does not advance the
 * request clock. Correctable argument errors return PUT_INVALID and leave an
 * OPEN token available for correction. Every other result consumes an OPEN
 * token. Entry ownership transfers only on PUT_OK. PUT_EXISTS merges the
 * token's demand evidence into the incumbent and returns its existing borrowed
 * entry through stored_entry; it does not replace the payload or revise the
 * incumbent's external-byte charge or first accepted cost estimate. A victim
 * incumbent still receives the same request credit as an ordinary victim hit.
 * If only the demand-model epoch changed while this request remained eligible
 * to publish, the checked-out prior is discarded and this request is rebased
 * to one fresh demand event before scoring or merging.
 * A stale generation never publishes its payload or cost observation; if its
 * demand epoch remains current, put restores only the token's demand evidence
 * before consuming it. The supplied entry must represent the same logical key
 * that created the miss token. Only its hash can be checked: the token does
 * not retain the original lookup key for an equality comparison.
 * PUT_INTERNAL_ERROR never transfers ownership of the supplied candidate,
 * but fail-safe recovery may dispose existing residents and reset demand
 * history. Even ordinary rejection may service a pending rescue, changing
 * tier protection without changing the resident payload set. */
ht_ecrd_put_result_t ht_ecrd_put(ht_ecrd_t *cache,
                                 ht_ecrd_request_t *request,
                                 const void *entry,
                                 size_t entry_size,
                                 const ht_ecrd_value_t *value,
                                 void **stored_entry);

/* Abandon an absent or globally stale miss without attempting admission. This
 * preserves its demand as nonresident evidence. A current insertion token from
 * an older demand epoch is rebased to one fresh event; its old prior is not
 * allowed into the new model. A stale insertion epoch never
 * permits payload publication; its demand is still restored when demand_epoch
 * matches (generation-preserving transitions), and discarded after clear or a
 * demand reset. Returns true when an OPEN token owned by cache was consumed,
 * and false for invalid, malformed, foreign, or already-consumed tokens. */
bool ht_ecrd_abandon(ht_ecrd_t *cache, ht_ecrd_request_t *request);

/* Remove a resident payload, not the key's demand history or outstanding miss
 * tokens. Returns true when the matching resident was removed. False means
 * absent key, generation mismatch, invalid arguments, OR an internal directory
 * failure. Such a failure performs a fail-safe reset and may dispose ALL other
 * resident entries as well; false does not guarantee that nothing changed. */
bool ht_ecrd_remove(ht_ecrd_t *cache, const void *key, size_t key_len,
                     uint64_t generation);
#ifdef HT_ECRD_TELEMETRY
bool ht_ecrd_telemetry_snapshot(
    const ht_ecrd_t *cache, ht_ecrd_telemetry_snapshot_t *snapshot);

/* Snapshotting requires the same external synchronization as cache operations.
 * Formatting a copied snapshot does not access the cache. Format a stable
 * schema without allocating. The return value is the required
 * byte count excluding the terminating NUL. Passing NULL with zero capacity
 * performs sizing. A nonzero-capacity buffer is always NUL-terminated, even
 * when truncated. SIZE_MAX reports invalid arguments or formatting failure. */
size_t ht_ecrd_telemetry_format(
    const ht_ecrd_telemetry_snapshot_t *snapshot,
    ht_ecrd_telemetry_format_t format,
    char *buffer, size_t capacity);
#endif

#ifdef HT_ECRD_DEBUG
typedef enum {
    HT_ECRD_DEBUG_MAIN = 1,
    HT_ECRD_DEBUG_VICTIM
} ht_ecrd_debug_tier_t;

typedef struct {
    /* Borrowed until the next mutation of cache. */
    const void *entry;
    size_t resident_slot;
    uint64_t hash;
    uint64_t estimated_cost_reduction_ns;
    double estimated_reduction_rate;
    uint64_t demand_observation_start_window;
    size_t external_bytes;
    size_t tier_position;
    size_t rescue_queue_position;
    /* Q8 numerator; divide by HT_ECRD_DEMAND_EVENT_UNIT for event units. */
    uint32_t demand_event_mass;
    ht_ecrd_debug_tier_t tier;
    bool victim_renewed;
    bool rescue_pending;
    bool is_main_hand;
} ht_ecrd_debug_resident_t;

typedef struct {
    size_t resident_slot;
    uint64_t hash;
    double estimated_reduction_rate;
    size_t external_bytes;
    ht_ecrd_debug_tier_t tier;
} ht_ecrd_debug_plan_candidate_t;

typedef struct {
    size_t current_main_hand_slot;
    size_t next_main_hand_slot;
    size_t main_size;
    size_t victim_size;
    size_t main_capacity;
    size_t victim_capacity;
    size_t total_capacity;
    size_t live_external_bytes;
    size_t victim_external_bytes;
    size_t external_budget;
    size_t victim_external_byte_target;
    size_t maximum_affected;
    bool victim_prefix_complete;
} ht_ecrd_debug_plan_cursor_t;

typedef enum {
    HT_ECRD_DEBUG_PLAN_MAIN_FIRST = 0,
    HT_ECRD_DEBUG_PLAN_VICTIM_FIRST
} ht_ecrd_debug_plan_order_t;

typedef enum {
    HT_ECRD_DEBUG_PLAN_OK = 0,
    HT_ECRD_DEBUG_PLAN_REJECT_MAIN_PROTECTION,
    HT_ECRD_DEBUG_PLAN_REJECT_FINAL_LOSS,
    HT_ECRD_DEBUG_PLAN_REJECT_WORK_BOUND,
    HT_ECRD_DEBUG_PLAN_REJECT_NO_FEASIBLE_PLAN,
    HT_ECRD_DEBUG_PLAN_INTERNAL_ERROR
} ht_ecrd_debug_plan_outcome_t;

typedef struct {
    ht_ecrd_debug_plan_outcome_t outcome;
    double irreversible_loss_rate;
    double net_gain_rate;
    double main_protection_gain_rate;
    size_t demotion_count;
    size_t drop_count;
    size_t affected_count;
} ht_ecrd_debug_target_plan_t;

typedef struct {
    ht_ecrd_debug_target_plan_t main;
    ht_ecrd_debug_target_plan_t victim;
    ht_ecrd_debug_plan_outcome_t selected_outcome;
    ht_ecrd_debug_tier_t selected_target;
    size_t current_main_hand_slot;
    size_t next_main_hand_slot;
} ht_ecrd_debug_plan_preview_t;

typedef struct {
    uint64_t hash;
    uint64_t demand_observation_start_window;
    size_t history_position;
    /* Q8 numerator; divide by HT_ECRD_DEMAND_EVENT_UNIT for event units. */
    uint32_t demand_event_mass;
#ifdef HT_ECRD_TELEMETRY
    ht_ecrd_history_origin_t origin;
#endif
} ht_ecrd_debug_history_t;

/* Snapshot policy-visible state without recording demand. Residents are
 * emitted main head-to-tail, then victim head-to-tail; history is emitted
 * head-to-tail. On insufficient storage, the required counts are returned and
 * no records are written. */
bool ht_ecrd_debug_snapshot(
    const ht_ecrd_t *cache,
    ht_ecrd_debug_resident_t *residents, size_t resident_capacity,
    size_t *resident_count,
    ht_ecrd_debug_history_t *history, size_t history_capacity,
    size_t *history_count);

/* Return the exact bounded candidate set that the next admission attempt
 * would expose to both target planners. Victims are emitted FIFO tail-first.
 * This does not advance policy state or telemetry. SIZE_MAX denotes no hand.
 * On insufficient storage, required counts are returned and no records are
 * written. */
bool ht_ecrd_debug_admission_snapshot(
    ht_ecrd_t *cache,
    ht_ecrd_debug_plan_candidate_t *main_candidates,
    size_t main_capacity, size_t *main_count,
    ht_ecrd_debug_plan_candidate_t *victim_candidates,
    size_t victim_capacity, size_t *victim_count,
    ht_ecrd_debug_plan_cursor_t *cursor);

/* Solve both target plans from one immutable candidate snapshot without
 * materializing either plan. The order argument exists only to verify that
 * solver order is observationally irrelevant. Action arrays receive resident
 * slots; required counts are always returned in preview. */
bool ht_ecrd_debug_plan_preview(
    ht_ecrd_t *cache, size_t candidate_external,
    double candidate_reduction_rate, ht_ecrd_debug_plan_order_t order,
    ht_ecrd_debug_plan_preview_t *preview,
    size_t *main_demotions, size_t main_demotion_capacity,
    size_t *main_drops, size_t main_drop_capacity,
    size_t *victim_drops, size_t victim_drop_capacity);

/* Expensive structural validation intended for tests and debug builds. */
bool ht_ecrd_debug_validate(const ht_ecrd_t *cache);
#endif

#ifdef __cplusplus
}
#endif

#endif /* DRAUGR_HT_ECRD_H */
