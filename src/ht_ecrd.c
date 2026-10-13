#include "draugr/ht_ecrd.h"
#ifdef HT_ECRD_BENCH
#include "ht_ecrd_bench.h"
#endif

#include "draugr/ht_internal.h"
#include "ht_ecrd_math.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#ifdef HT_ECRD_TELEMETRY
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#endif

#if defined(HT_ECRD_BENCH) && !defined(HT_ECRD_TELEMETRY)
#error "HT_ECRD_BENCH requires HT_ECRD_TELEMETRY"
#endif

#define ECRD_NONE UINT32_MAX
#define ECRD_HASH_MASK UINT64_C(0x0000FFFFFFFFFFFF)
#define ECRD_DEFAULT_SAMPLE_STEPS 16U
#define ECRD_DEFAULT_SAMPLE_SCORES 16U
#define ECRD_DEFAULT_SELECTION_BATCHES 4U
#define ECRD_DEFAULT_AFFECTED_ENTRIES 8U
#define ECRD_LOCAL_MAIN_LIMIT 64U
#define ECRD_VICTIM_ENTRY_DIVISOR 8U
#define ECRD_VICTIM_BYTE_DIVISOR 8U
#define ECRD_RESCUE_QUEUE_CAPACITY 8U
#define ECRD_COMMON_DECAY_HALF_LIFE_WINDOWS 16U
#define ECRD_DIRECTORY_MAINTENANCE_FRACTION 0.30
#define ECRD_PLAN_DEMOTION 1U
#define ECRD_PLAN_DROP 2U
#define ECRD_BUCKET_UNMAPPED UINT64_C(0x8000000000000000)
/* demand_state packs a saturating 26-bit Q8 common-decay mass,
 * two persistent victim-policy bits, two residency-state bits,
 * and two transaction-plan bits. */
#define ECRD_DEMAND_MASS_MASK UINT32_C(0x03FFFFFF)
#define ECRD_VICTIM_RENEWED UINT32_C(0x04000000)
#define ECRD_RESCUE_PENDING UINT32_C(0x08000000)
#define ECRD_STATE_SHIFT 28U
#define ECRD_STATE_MASK UINT32_C(0x30000000)
#define ECRD_PLAN_SHIFT 30U
#define ECRD_PLAN_MASK UINT32_C(0xC0000000)
#define ECRD_BLOCK_ALIGNMENT 64U

_Static_assert(HT_ECRD_DEMAND_EVENT_UNIT != 0 &&
                   (HT_ECRD_DEMAND_EVENT_UNIT &
                    (HT_ECRD_DEMAND_EVENT_UNIT - 1U)) == 0,
               "E-CRD demand event unit must be a power of two");

#ifdef HT_ECRD_TELEMETRY
#define ECRD_ORIGIN_PARAMETER(name) , ht_ecrd_history_origin_t name
#define ECRD_ORIGIN_ARGUMENT(value) , (value)
#define ECRD_HISTORY_TAKE_PARAMETERS(origin, credit)                         \
    , ht_ecrd_history_origin_t *origin, bool credit
#define ECRD_HISTORY_TAKE_ARGUMENTS(origin, credit) , (origin), (credit)
#else
#define ECRD_ORIGIN_PARAMETER(name)
#define ECRD_ORIGIN_ARGUMENT(value)
#define ECRD_HISTORY_TAKE_PARAMETERS(origin, credit)
#define ECRD_HISTORY_TAKE_ARGUMENTS(origin, credit)
#endif

typedef enum {
    ECRD_FREE = 0,
    ECRD_MAIN,
    ECRD_VICTIM
} ecrd_state_t;

typedef enum {
    ECRD_HISTORY_NOT_FOUND = 0,
    ECRD_HISTORY_TAKEN,
    ECRD_HISTORY_ERROR
} ecrd_history_take_result_t;

typedef struct {
    uint64_t hash_flags;
    uint32_t head_or_next_free;
    uint32_t live_count;
} ecrd_bucket_t;

typedef struct {
    uint64_t hash;
    uint64_t estimated_cost_reduction_ns;
    uint64_t observation_start_window;
    size_t external_bytes;
    uint32_t demand_state;
    uint32_t hash_next;
    uint32_t prev;
    uint32_t next;
    uint32_t bucket_id;
    uint32_t hash_prev;
} ecrd_resident_t;

typedef struct {
    uint64_t hash;
    uint64_t observation_start_window;
    uint32_t prev;
    uint32_t next;
    uint32_t bucket_id;
    uint32_t hash_prev;
    uint32_t hash_next;
    uint32_t event_mass;
} ecrd_history_t;

typedef struct {
    double estimated_reduction_rate;
    size_t external_bytes;
    uint32_t index;
} ecrd_selection_t;

typedef struct {
    uint64_t observation_start_window;
    uint32_t event_mass;
#ifdef HT_ECRD_TELEMETRY
    ht_ecrd_history_origin_t origin;
#endif
} ecrd_demand_evidence_t;

typedef struct {
    uint64_t hash;
    uint64_t observation_start_window;
    uint32_t event_mass;
#ifdef HT_ECRD_TELEMETRY
    ht_ecrd_history_origin_t origin;
#endif
} generation_demand_candidate_t;

_Static_assert(sizeof(size_t) != 8 || sizeof(ecrd_resident_t) == 56,
               "E-CRD resident metadata must remain compact");
_Static_assert(sizeof(ecrd_bucket_t) == 16,
               "E-CRD directory bucket must remain compact");
_Static_assert(sizeof(size_t) != 8 || sizeof(ecrd_selection_t) == 24,
               "E-CRD selection records must remain bounded");

struct ht_ecrd {
    ht_bare_t *index;
    ht_bare_t *history_index;
    uint8_t *block_allocation;
    uint8_t *block;

    uint8_t *entries;
    ecrd_resident_t *residents;
    uint32_t *planned_demotions;
    uint32_t *planned_drops;
    uint32_t *victim_planned_drops;
    ecrd_selection_t *victim_selection_scratch;
    uint32_t *planned_bucket_ids;
    uint32_t *planned_bucket_drop_counts;
    ecrd_selection_t *selection_scratch;
    ecrd_bucket_t *buckets;

    ecrd_history_t *history;
    ecrd_bucket_t *history_buckets;
    uint32_t *generation_heap;
    uint32_t resident_free_head;
    uint32_t history_free_head;
    uint32_t main_head;
    uint32_t main_tail;
    uint32_t main_hand;
    uint32_t victim_head;
    uint32_t victim_tail;
    uint32_t history_head;
    uint32_t history_tail;
    size_t main_capacity;
    size_t victim_capacity;
    size_t total_capacity;
    size_t slot_capacity;
    size_t history_capacity;
    size_t bucket_capacity;
    size_t history_bucket_capacity;
    size_t main_size;
    size_t victim_size;
    size_t history_size;
    size_t selection_capacity;
    size_t planned_bucket_capacity;
    size_t entry_size;
    size_t fixed_reserved_bytes;
    size_t live_external_bytes;
    size_t max_bytes;
    uint32_t eviction_sample_steps;
    uint32_t eviction_sample_scores;
    uint32_t max_selection_batches;
    uint32_t max_affected_entries_per_admission;
    uint64_t demand_exposure_window_requests;
    uint64_t request_epoch;
    uint64_t demand_epoch;
    uint64_t request_clock;
    uint64_t demand_window;
    uint64_t requests_in_window;
    uint64_t generation;
    uint32_t bucket_free_head;
    uint32_t history_bucket_free_head;
    uint32_t rescue_queue[ECRD_RESCUE_QUEUE_CAPACITY];
    uint8_t rescue_queue_head;
    uint8_t rescue_queue_count;
    size_t victim_external_bytes;
    size_t victim_external_byte_target;
    size_t resident_removals_since_maintenance;
    size_t history_removals_since_maintenance;
    bool resident_maintenance_pending;
    bool history_maintenance_pending;
    bool planned_bucket_map_active;
    bool generation_set;
    ht_cache_hash_fn hash_fn;
    ht_cache_eq_fn eq_fn;
    ht_ecrd_dispose_fn dispose_fn;
    void *user_ctx;

#if defined(HT_ECRD_TELEMETRY) || defined(HT_ECRD_DEBUG)
    size_t block_allocation_bytes;
#endif
#ifdef HT_ECRD_TELEMETRY
    uint8_t *history_origins;
    uint8_t *resident_telemetry_flags;
    uint64_t hits;
    uint64_t main_hits;
    uint64_t victim_hits;
    uint64_t misses;
    uint64_t stale_matches;
    uint64_t insertions;
    uint64_t victim_target_admissions;
    uint64_t victim_target_lineage_hits;
    uint64_t evictions;
    uint64_t victim_demotions;
    uint64_t victim_rescues;
    uint64_t victim_rescue_misses;
    uint64_t victim_renewals;
    uint64_t rescue_requests;
    uint64_t rescue_queue_full;
    uint64_t rescue_attempts;
    uint64_t rescue_no_fit;
    uint64_t rescue_rate_rejections;
    uint64_t pending_rescue_final_drops;
    uint64_t victim_final_drops;
    uint64_t admission_rejections;
    uint64_t main_protection_rejections;
    uint64_t final_loss_rejections;
    uint64_t work_bound_rejections;
    uint64_t no_feasible_plan_rejections;
    uint64_t zero_value_rejections;
    uint64_t too_large_rejections;
    uint64_t internal_errors;
    uint64_t nonresident_history_hits;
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
    uint64_t generation_retirements;
    uint64_t bytes_rejected;
#endif
#ifdef HT_ECRD_BENCH
    uint32_t bench_disabled_features;
    ht_ecrd_bench_rescue_policy_t bench_rescue_policy;
    ht_ecrd_bench_generation_demand_policy_t
        bench_generation_demand_policy;
    uint32_t bench_planner_fault_mask;
#endif
#ifdef HT_ECRD_DEBUG
    bool callback_active;
#endif
};

#if !defined(HT_ECRD_TELEMETRY) && !defined(HT_ECRD_DEBUG)
_Static_assert(sizeof(size_t) != 8 || sizeof(ht_ecrd_t) == 496,
               "release cache layout unexpectedly gained state");
_Static_assert(sizeof(size_t) != 8 || sizeof(ht_ecrd_request_t) == 72,
               "release request layout unexpectedly gained state");
_Static_assert(sizeof(size_t) != 8 || sizeof(ecrd_history_t) == 40,
               "release history layout unexpectedly gained state");
#else
_Static_assert(sizeof(size_t) != 8 ||
                   offsetof(ht_ecrd_t, block_allocation_bytes) == 496,
               "diagnostic state changed the E-CRD policy layout");
#endif

typedef struct {
    size_t block_bytes;
    size_t allocation_bytes;
    size_t bucket_capacity;
    size_t history_bucket_capacity;
    size_t resident_index_capacity;
    size_t history_index_capacity;
    size_t planned_bucket_capacity;
    size_t fixed_bytes;
} ecrd_layout_t;

static size_t policy_struct_bytes(void) {
#if defined(HT_ECRD_TELEMETRY) || defined(HT_ECRD_DEBUG)
    return offsetof(ht_ecrd_t, block_allocation_bytes);
#else
    return sizeof(ht_ecrd_t);
#endif
}

static void reset_residents(ht_ecrd_t *cache,
                            ht_ecrd_remove_reason_t reason);
static void reset_residents_after_failure(ht_ecrd_t *cache);
static bool rebuild_resident_directory(ht_ecrd_t *cache);
static bool rebuild_history_directory(ht_ecrd_t *cache);
static void history_clear(ht_ecrd_t *cache);
static void reset_demand_evidence_after_failure(ht_ecrd_t *cache);
static void *entry_at(const ht_ecrd_t *cache, uint32_t index);

#ifdef HT_ECRD_DEBUG
static void reject_callback_reentry(const ht_ecrd_t *cache) {
    if (cache && cache->callback_active) abort();
}

#define ECRD_CALLBACK_BEGIN(cache)                                             \
    do {                                                                        \
        reject_callback_reentry(cache);                                         \
        (cache)->callback_active = true;                                        \
    } while (0)
#define ECRD_CALLBACK_END(cache) ((cache)->callback_active = false)
#else
#define reject_callback_reentry(cache) ((void)(cache))
#define ECRD_CALLBACK_BEGIN(cache) ((void)(cache))
#define ECRD_CALLBACK_END(cache) ((void)(cache))
#endif

static uint64_t call_hash(ht_ecrd_t *cache, const void *key,
                          size_t key_len) {
    ECRD_CALLBACK_BEGIN(cache);
    uint64_t hash = cache->hash_fn(key, key_len, cache->user_ctx);
    ECRD_CALLBACK_END(cache);
    return hash;
}

static bool call_equal(ht_ecrd_t *cache, const void *key, size_t key_len,
                       const void *entry) {
    if (!cache->eq_fn) return true;
    ECRD_CALLBACK_BEGIN(cache);
    bool equal = cache->eq_fn(key, key_len, entry, cache->entry_size,
                              cache->user_ctx);
    ECRD_CALLBACK_END(cache);
    return equal;
}

static ht_ecrd_hit_status_t call_hit_status(
    ht_ecrd_t *cache, ht_ecrd_hit_status_fn status_fn,
    const void *entry, void *status_ctx) {
    if (!status_fn) return HT_ECRD_HIT_USABLE;
    ECRD_CALLBACK_BEGIN(cache);
    ht_ecrd_hit_status_t status =
        status_fn(entry, cache->entry_size, status_ctx);
    ECRD_CALLBACK_END(cache);
    if (status < HT_ECRD_HIT_USABLE ||
        status > HT_ECRD_HIT_INCOMPATIBLE_KEEP) {
#ifdef HT_ECRD_DEBUG
        abort();
#else
        return HT_ECRD_HIT_INCOMPATIBLE_KEEP;
#endif
    }
    return status;
}

static void call_dispose(ht_ecrd_t *cache, uint32_t index,
                         ht_ecrd_remove_reason_t reason) {
    if (!cache->dispose_fn) return;
    ECRD_CALLBACK_BEGIN(cache);
    cache->dispose_fn(entry_at(cache, index), cache->entry_size, reason,
                      cache->user_ctx);
    ECRD_CALLBACK_END(cache);
}

#ifdef HT_ECRD_TELEMETRY
static void stat_add_u64(uint64_t *value, uint64_t increment) {
    *value = *value > UINT64_MAX - increment
        ? UINT64_MAX : *value + increment;
}
#ifdef HT_ECRD_DEBUG
static uint64_t stat_sum_u64(uint64_t left, uint64_t right) {
    return left > UINT64_MAX - right ? UINT64_MAX : left + right;
}
#endif
#define ECRD_TELEMETRY_ADD(cache, field, increment)                                  \
    stat_add_u64(&(cache)->field, (increment))
#else
#define ECRD_TELEMETRY_ADD(cache, field, increment)                                  \
    do {                                                                        \
        (void)(cache);                                                          \
    } while (0)
#endif

static void advance_request_epoch(ht_ecrd_t *cache) {
    cache->request_epoch++;
    if (cache->request_epoch == 0) cache->request_epoch = 1;
}

static void advance_demand_epoch(ht_ecrd_t *cache) {
    cache->demand_epoch++;
    if (cache->demand_epoch == 0) cache->demand_epoch = 1;
}

static uint32_t resident_event_mass(const ecrd_resident_t *resident) {
    return resident->demand_state & ECRD_DEMAND_MASS_MASK;
}

static ecrd_state_t resident_state(const ecrd_resident_t *resident) {
    return (ecrd_state_t)((resident->demand_state & ECRD_STATE_MASK) >>
                          ECRD_STATE_SHIFT);
}

static uint8_t resident_plan_mark(const ecrd_resident_t *resident) {
    return (uint8_t)((resident->demand_state & ECRD_PLAN_MASK) >>
                     ECRD_PLAN_SHIFT);
}

static void resident_set_event_mass(ecrd_resident_t *resident,
                                    uint32_t event_mass) {
    resident->demand_state =
        (resident->demand_state & ~ECRD_DEMAND_MASS_MASK) |
        (event_mass & ECRD_DEMAND_MASS_MASK);
}

static void resident_set_state(ecrd_resident_t *resident,
                               ecrd_state_t state) {
    resident->demand_state =
        (resident->demand_state & ~ECRD_STATE_MASK) |
        ((uint32_t)state << ECRD_STATE_SHIFT);
}

static void resident_set_plan_mark(ecrd_resident_t *resident, uint8_t mark) {
    resident->demand_state =
        (resident->demand_state & ~ECRD_PLAN_MASK) |
        ((uint32_t)mark << ECRD_PLAN_SHIFT);
}

static bool resident_victim_renewed(const ecrd_resident_t *resident) {
    return (resident->demand_state & ECRD_VICTIM_RENEWED) != 0;
}

static bool resident_rescue_pending(const ecrd_resident_t *resident) {
    return (resident->demand_state & ECRD_RESCUE_PENDING) != 0;
}

static void resident_set_victim_renewed(ecrd_resident_t *resident,
                                        bool value) {
    if (value) resident->demand_state |= ECRD_VICTIM_RENEWED;
    else resident->demand_state &= ~ECRD_VICTIM_RENEWED;
}

static void resident_set_rescue_pending(ecrd_resident_t *resident,
                                        bool value) {
    if (value) resident->demand_state |= ECRD_RESCUE_PENDING;
    else resident->demand_state &= ~ECRD_RESCUE_PENDING;
}

static uint64_t bucket_hash(const ecrd_bucket_t *bucket) {
    return bucket->hash_flags & ECRD_HASH_MASK;
}

static uint32_t bucket_head(const ecrd_bucket_t *bucket) {
    return bucket->head_or_next_free;
}

static bool checked_add(size_t a, size_t b, size_t *out) {
    return ecrd_math_checked_add(a, b, out);
}

static bool checked_mul(size_t a, size_t b, size_t *out) {
    return ecrd_math_checked_mul(a, b, out);
}

#ifdef HT_ECRD_TELEMETRY
static size_t telemetry_overhead_bytes(const ht_ecrd_t *cache) {
    size_t bytes = sizeof(*cache) - policy_struct_bytes();
    if (!checked_add(bytes, cache->history_capacity, &bytes) ||
        !checked_add(bytes, cache->slot_capacity, &bytes))
        return SIZE_MAX;
    return bytes;
}
#endif

static bool append_region(size_t *offset, size_t alignment, size_t bytes,
                          size_t *region_offset) {
    size_t aligned = *offset;
    size_t remainder = aligned % alignment;
    if (remainder != 0 &&
        !checked_add(aligned, alignment - remainder, &aligned))
        return false;
    *region_offset = aligned;
    return checked_add(aligned, bytes, offset);
}

static uint64_t directory_hash(uint64_t hash) {
    uint64_t mixed = hash ^ (hash >> 32);
    mixed *= UINT64_C(0xd6e8feb86659fd93);
    mixed ^= mixed >> 32;
    /* Preserve short caller-local runs while dispersing their containing
     * blocks, avoiding capacity-sized clusters under FIFO turnover. */
    mixed = (mixed & ~UINT64_C(63)) | (hash & UINT64_C(63));
    mixed &= ECRD_HASH_MASK;
    return mixed < 2 ? mixed + 2 : mixed;
}

static bool ceil_divide_by_load_high_watermark(size_t count,
                                                size_t *result) {
    size_t scaled;
    if (!checked_mul(count, 20, &scaled) ||
        !checked_add(scaled, 16, &scaled))
        return false;
    *result = scaled / 17;
    return true;
}

static bool index_capacity_for(size_t entries, size_t *capacity) {
    size_t requested;
    if (!ceil_divide_by_load_high_watermark(entries, &requested)) return false;
    if (requested < 4) requested = 4;
    *capacity = next_pow2(requested);
    return *capacity >= requested &&
        *capacity <= (size_t)HT_BARE_MAX_CAPACITY;
}

/* E-CRD directory_hash() never emits the two bare-table sentinel hashes, so
 * each index retains only its always-present spill lane. Its bounded-probe
 * stash remains reachable under an extreme cluster and must be charged to
 * preserve the hard max_bytes limit. */
static bool bare_reserved_bytes_for(size_t capacity, size_t *bytes) {
    size_t main_bytes, spill_bytes, overflow_bytes, total;
    if (!checked_mul(capacity, sizeof(uint64_t) + sizeof(uint32_t),
                     &main_bytes) ||
        !checked_mul(SPILL_INITIAL,
                     sizeof(uint64_t) + sizeof(uint32_t),
                     &spill_bytes) ||
        !checked_mul(HT_OVERFLOW_STASH_CAP,
                     sizeof(uint64_t) + sizeof(uint32_t),
                     &overflow_bytes) ||
        !checked_add(sizeof(ht_bare_t), main_bytes, &total) ||
        !checked_add(total, spill_bytes, &total) ||
        !checked_add(total, overflow_bytes, &total))
        return false;
    *bytes = total;
    return true;
}

static bool layout_for(size_t main_capacity, size_t victim_capacity,
                       size_t history_capacity, size_t entry_size,
                       uint32_t max_affected_entries,
                       size_t selection_capacity,
                       ecrd_layout_t *layout) {
    size_t total_capacity;
    if (!checked_add(main_capacity, victim_capacity, &total_capacity) ||
        total_capacity >= UINT32_MAX)
        return false;
    size_t slot_capacity = total_capacity + 1;
    size_t bucket_capacity = slot_capacity;
    size_t history_bucket_capacity;
    if (!checked_add(history_capacity, 1, &history_bucket_capacity) ||
        bucket_capacity >= UINT32_MAX ||
        history_bucket_capacity >= UINT32_MAX)
        return false;

    size_t offset = 0;
    size_t bytes;
    size_t ignored;
    if (!checked_mul(slot_capacity, entry_size, &bytes) ||
        !append_region(&offset, _Alignof(max_align_t), bytes, &ignored))
        return false;
#define LAYOUT_ARRAY(count, type)                                              \
    do {                                                                        \
        if (!checked_mul((count), sizeof(type), &bytes) ||                      \
            !append_region(&offset, _Alignof(type), bytes, &ignored))           \
            return false;                                                       \
    } while (0)
    if (!checked_mul(slot_capacity, sizeof(ecrd_resident_t), &bytes) ||
        !append_region(&offset, ECRD_BLOCK_ALIGNMENT, bytes, &ignored))
        return false;
    LAYOUT_ARRAY((size_t)max_affected_entries, uint32_t);
    LAYOUT_ARRAY((size_t)max_affected_entries, uint32_t);
    LAYOUT_ARRAY((size_t)max_affected_entries, uint32_t);
    size_t victim_selection_capacity;
    if (!checked_mul((size_t)max_affected_entries, 2,
                     &victim_selection_capacity) ||
        !checked_add(victim_selection_capacity,
                     ECRD_RESCUE_QUEUE_CAPACITY,
                     &victim_selection_capacity))
        return false;
    LAYOUT_ARRAY(victim_selection_capacity, ecrd_selection_t);
    size_t planned_bucket_capacity;
    if (!checked_mul((size_t)max_affected_entries, 2,
                     &planned_bucket_capacity))
        return false;
    planned_bucket_capacity = next_pow2(planned_bucket_capacity);
    if (planned_bucket_capacity == 0) return false;
    LAYOUT_ARRAY(planned_bucket_capacity, uint32_t);
    LAYOUT_ARRAY(planned_bucket_capacity, uint32_t);
    LAYOUT_ARRAY(selection_capacity, ecrd_selection_t);
    LAYOUT_ARRAY(bucket_capacity, ecrd_bucket_t);

    LAYOUT_ARRAY(history_capacity, ecrd_history_t);
    LAYOUT_ARRAY(history_bucket_capacity, ecrd_bucket_t);
    if (slot_capacity > UINT32_MAX - history_capacity) return false;
    LAYOUT_ARRAY(history_capacity, uint32_t);
#undef LAYOUT_ARRAY

    size_t allocation_bytes;
    if (!checked_add(offset, ECRD_BLOCK_ALIGNMENT - 1,
                     &allocation_bytes))
        return false;
    size_t resident_index_capacity, history_index_capacity;
    size_t resident_index_bytes, history_index_bytes, fixed;
    if (!index_capacity_for(bucket_capacity, &resident_index_capacity) ||
        !index_capacity_for(history_bucket_capacity,
                            &history_index_capacity) ||
        !bare_reserved_bytes_for(resident_index_capacity,
                                 &resident_index_bytes) ||
        !bare_reserved_bytes_for(history_index_capacity,
                                 &history_index_bytes) ||
        !checked_add(policy_struct_bytes(), allocation_bytes, &fixed) ||
        !checked_add(fixed, resident_index_bytes, &fixed) ||
        !checked_add(fixed, history_index_bytes, &fixed))
        return false;
    *layout = (ecrd_layout_t){
        .block_bytes = offset,
        .allocation_bytes = allocation_bytes,
        .bucket_capacity = bucket_capacity,
        .history_bucket_capacity = history_bucket_capacity,
        .resident_index_capacity = resident_index_capacity,
        .history_index_capacity = history_index_capacity,
        .planned_bucket_capacity = planned_bucket_capacity,
        .fixed_bytes = fixed,
    };
    return true;
}

/* Replay the same immutable layout that supplied malloc's requested length in
 * release builds. Do not add an accounting field to the policy struct: that
 * would change fixed_reserved_bytes and therefore admission decisions. */
static bool policy_internal_retained_bytes(const ht_ecrd_t *cache,
                                           size_t *bytes) {
    size_t block_bytes;
#if defined(HT_ECRD_TELEMETRY) || defined(HT_ECRD_DEBUG)
    block_bytes = cache->block_allocation_bytes;
#else
    ecrd_layout_t layout;
    if (!layout_for(cache->main_capacity, cache->victim_capacity,
                    cache->history_capacity, cache->entry_size,
                    cache->max_affected_entries_per_admission,
                    cache->selection_capacity, &layout))
        return false;
    block_bytes = layout.allocation_bytes;
#endif
    return checked_add(policy_struct_bytes(), block_bytes, bytes) &&
        checked_add(*bytes, ht_bare_resident_bytes(cache->index), bytes) &&
        checked_add(*bytes, ht_bare_resident_bytes(cache->history_index), bytes);
}

#ifdef HT_ECRD_DEBUG
static size_t policy_retained_bytes(const ht_ecrd_t *cache) {
    size_t bytes;
    if (!policy_internal_retained_bytes(cache, &bytes) ||
        !checked_add(bytes, cache->live_external_bytes, &bytes))
        return SIZE_MAX;
    return bytes;
}
#endif

bool ht_ecrd_accounting(const ht_ecrd_t *cache,
                        ht_ecrd_accounting_t *accounting) {
    if (!cache || !accounting) return false;
    reject_callback_reentry(cache);
    ht_ecrd_accounting_t result = {0};
    if (!checked_add(cache->main_size, cache->victim_size, &result.entries) ||
        !policy_internal_retained_bytes(cache, &result.internal_retained_bytes))
        return false;
    /* The remainder of the cache struct is optional diagnostic storage even
     * in DEBUG-only builds. Telemetry also owns two byte-per-slot sidecars. */
    size_t overhead = sizeof(*cache) - policy_struct_bytes();
#ifdef HT_ECRD_TELEMETRY
    overhead = telemetry_overhead_bytes(cache);
    if (overhead == SIZE_MAX) return false;
#endif
    result.external_resident_bytes = cache->live_external_bytes;
    if (!checked_add(result.internal_retained_bytes, overhead,
                     &result.internal_retained_bytes) ||
        !checked_add(cache->fixed_reserved_bytes, result.external_resident_bytes,
                     &result.policy_charged_bytes) ||
        !checked_add(result.internal_retained_bytes,
                     result.external_resident_bytes,
                     &result.total_accounted_retained_bytes))
        return false;
    *accounting = result;
    return true;
}

static void *entry_at(const ht_ecrd_t *cache, uint32_t index) {
    return cache->entries + (size_t)index * cache->entry_size;
}

static void resident_list_link_head(ht_ecrd_t *cache, uint32_t *head,
                                    uint32_t *tail, uint32_t index) {
    cache->residents[index].prev = ECRD_NONE;
    cache->residents[index].next = *head;
    if (*head != ECRD_NONE) cache->residents[*head].prev = index;
    *head = index;
    if (*tail == ECRD_NONE) *tail = index;
}

static void resident_list_unlink(ht_ecrd_t *cache, uint32_t *head,
                                 uint32_t *tail, uint32_t index) {
    uint32_t before = cache->residents[index].prev;
    uint32_t after = cache->residents[index].next;
    if (before == ECRD_NONE) *head = after;
    else cache->residents[before].next = after;
    if (after == ECRD_NONE) *tail = before;
    else cache->residents[after].prev = before;
    cache->residents[index].prev = ECRD_NONE;
    cache->residents[index].next = ECRD_NONE;
}

static void main_link_head(ht_ecrd_t *cache, uint32_t index) {
    resident_list_link_head(cache, &cache->main_head, &cache->main_tail,
                            index);
    if (cache->main_hand == ECRD_NONE) cache->main_hand = index;
}

static void main_unlink(ht_ecrd_t *cache, uint32_t index) {
    uint32_t replacement = cache->residents[index].prev != ECRD_NONE
        ? cache->residents[index].prev : cache->main_tail;
    resident_list_unlink(cache, &cache->main_head, &cache->main_tail, index);
    if (cache->main_hand == index)
        cache->main_hand = cache->main_size > 1 ? replacement : ECRD_NONE;
}

static void victim_link_head(ht_ecrd_t *cache, uint32_t index) {
    resident_list_link_head(cache, &cache->victim_head, &cache->victim_tail,
                            index);
}

static void victim_unlink(ht_ecrd_t *cache, uint32_t index) {
    resident_list_unlink(cache, &cache->victim_head, &cache->victim_tail,
                         index);
}

static void victim_renew(ht_ecrd_t *cache, uint32_t index) {
    if (cache->victim_head == index) return;
    victim_unlink(cache, index);
    victim_link_head(cache, index);
}

static size_t rescue_queue_slot(const ht_ecrd_t *cache, size_t offset) {
    return (cache->rescue_queue_head + offset) % ECRD_RESCUE_QUEUE_CAPACITY;
}

static bool rescue_queue_add(ht_ecrd_t *cache, uint32_t index) {
    ECRD_TELEMETRY_ADD(cache, rescue_requests, 1);
    if (cache->rescue_queue_count == ECRD_RESCUE_QUEUE_CAPACITY) {
        ECRD_TELEMETRY_ADD(cache, rescue_queue_full, 1);
        return false;
    }
    size_t slot = rescue_queue_slot(cache, cache->rescue_queue_count);
    cache->rescue_queue[slot] = index;
    cache->rescue_queue_count++;
    resident_set_rescue_pending(&cache->residents[index], true);
    return true;
}

static uint32_t rescue_queue_take(ht_ecrd_t *cache) {
    if (cache->rescue_queue_count == 0) return ECRD_NONE;
    size_t slot = cache->rescue_queue_head;
    uint32_t index = cache->rescue_queue[slot];
    cache->rescue_queue[slot] = ECRD_NONE;
    cache->rescue_queue_head =
        (uint8_t)((slot + 1) % ECRD_RESCUE_QUEUE_CAPACITY);
    cache->rescue_queue_count--;
    if (index < cache->slot_capacity)
        resident_set_rescue_pending(&cache->residents[index], false);
    return index;
}

static void rescue_queue_remove(ht_ecrd_t *cache, uint32_t index) {
    size_t offset;
    for (offset = 0; offset < cache->rescue_queue_count; ++offset) {
        if (cache->rescue_queue[rescue_queue_slot(cache, offset)] == index)
            break;
    }
    if (offset == cache->rescue_queue_count) {
        if (index < cache->slot_capacity)
            resident_set_rescue_pending(&cache->residents[index], false);
        return;
    }
    for (; offset + 1 < cache->rescue_queue_count; ++offset) {
        size_t slot = rescue_queue_slot(cache, offset);
        size_t next = rescue_queue_slot(cache, offset + 1);
        cache->rescue_queue[slot] = cache->rescue_queue[next];
    }
    size_t last = rescue_queue_slot(cache, cache->rescue_queue_count - 1);
    cache->rescue_queue[last] = ECRD_NONE;
    cache->rescue_queue_count--;
    if (index < cache->slot_capacity)
        resident_set_rescue_pending(&cache->residents[index], false);
}

static void note_victim_request(ht_ecrd_t *cache, uint32_t index) {
    ecrd_resident_t *resident = &cache->residents[index];
    if (!resident_victim_renewed(resident)) {
        resident_set_victim_renewed(resident, true);
        victim_renew(cache, index);
        ECRD_TELEMETRY_ADD(cache, victim_renewals, 1);
        return;
    }
    if (!resident_rescue_pending(resident))
        (void)rescue_queue_add(cache, index);
}

static void align_common_decay_evidence(
    uint32_t *event_mass,
    uint64_t *observation_start_window, uint64_t now_window) {
    *event_mass = ecrd_math_common_decay_mass(
        *event_mass, now_window, *observation_start_window,
        ECRD_COMMON_DECAY_HALF_LIFE_WINDOWS);
    *observation_start_window = now_window;
}

static void record_request(uint32_t *event_mass,
                           uint64_t *observation_start_window,
                           uint64_t now_window, uint32_t maximum) {
    align_common_decay_evidence(event_mass,
                                observation_start_window, now_window);
    *event_mass = ecrd_math_mass_add_saturating(
        *event_mass, HT_ECRD_DEMAND_EVENT_UNIT, maximum);
}

static void merge_evidence(uint32_t *event_mass,
                           uint64_t *observation_start_window,
                           uint32_t incoming_mass,
                           uint64_t incoming_start_window,
                           uint64_t now_window, uint32_t maximum) {
    align_common_decay_evidence(event_mass,
                                observation_start_window, now_window);
    align_common_decay_evidence(&incoming_mass,
                                &incoming_start_window, now_window);
    *event_mass = ecrd_math_mass_add_saturating(
        *event_mass, incoming_mass, maximum);
    *observation_start_window = now_window;
}

static void align_history_evidence(uint32_t *event_mass,
                                     uint64_t *observation_start_window,
                                     uint64_t now_window) {
    align_common_decay_evidence(event_mass,
                                observation_start_window, now_window);
}

static void advance_request_clock(ht_ecrd_t *cache) {
    if (cache->request_clock != UINT64_MAX) cache->request_clock++;
    if (cache->requests_in_window ==
        cache->demand_exposure_window_requests) {
        cache->requests_in_window = 1;
        if (cache->demand_window != UINT64_MAX) cache->demand_window++;
    } else {
        cache->requests_in_window++;
    }
}

static uint32_t lookup_bucket(const ht_bare_t *index,
                              const ecrd_bucket_t *buckets,
                              size_t capacity, uint64_t indexed_hash) {
    uint32_t bucket;
    if (!ht_bare_find(index, indexed_hash, &bucket) || bucket >= capacity ||
        bucket_hash(&buckets[bucket]) != indexed_hash)
        return ECRD_NONE;
    return bucket;
}

static uint32_t lookup_resident(ht_ecrd_t *cache, const void *key,
                                size_t key_len, uint64_t hash,
                                uint32_t *bucket_out) {
    uint32_t bucket = lookup_bucket(cache->index, cache->buckets,
                                    cache->bucket_capacity,
                                    directory_hash(hash));
    if (bucket_out) *bucket_out = bucket;
    if (bucket == ECRD_NONE) return ECRD_NONE;
    uint32_t slot = bucket_head(&cache->buckets[bucket]);
    while (slot != ECRD_NONE) {
        if (cache->residents[slot].hash == hash) {
            void *entry = entry_at(cache, slot);
            if (call_equal(cache, key, key_len, entry))
                return slot;
        }
        slot = cache->residents[slot].hash_next;
    }
    return ECRD_NONE;
}

static uint32_t lookup_history(ht_ecrd_t *cache, uint64_t hash,
                               uint32_t *bucket_out) {
    uint32_t bucket = lookup_bucket(
        cache->history_index, cache->history_buckets,
        cache->history_bucket_capacity, directory_hash(hash));
    if (bucket_out) *bucket_out = bucket;
    if (bucket == ECRD_NONE) return ECRD_NONE;
    uint32_t slot = bucket_head(&cache->history_buckets[bucket]);
    while (slot != ECRD_NONE) {
        if (cache->history[slot].hash == hash)
            return slot;
        slot = cache->history[slot].hash_next;
    }
    return ECRD_NONE;
}

static void history_unlink(ht_ecrd_t *cache, uint32_t index) {
    uint32_t before = cache->history[index].prev;
    uint32_t after = cache->history[index].next;
    if (before == ECRD_NONE) cache->history_head = after;
    else cache->history[before].next = after;
    if (after == ECRD_NONE) cache->history_tail = before;
    else cache->history[after].prev = before;
    cache->history[index].prev = ECRD_NONE;
    cache->history[index].next = ECRD_NONE;
}

static void history_link_head(ht_ecrd_t *cache, uint32_t index) {
    cache->history[index].prev = ECRD_NONE;
    cache->history[index].next = cache->history_head;
    if (cache->history_head != ECRD_NONE)
        cache->history[cache->history_head].prev = index;
    cache->history_head = index;
    if (cache->history_tail == ECRD_NONE) cache->history_tail = index;
}

static bool rebuild_bucket_directory(ht_bare_t *index,
                                     ecrd_bucket_t *buckets,
                                     size_t bucket_capacity,
                                     uint32_t *free_head) {
    ht_bare_clear(index);
    *free_head = ECRD_NONE;
    for (size_t i = bucket_capacity; i-- != 0;) {
        ecrd_bucket_t *bucket = &buckets[i];
        if (bucket_hash(bucket) == 0 || bucket_head(bucket) == ECRD_NONE) {
            *bucket = (ecrd_bucket_t){
                .head_or_next_free = *free_head,
            };
            *free_head = (uint32_t)i;
            continue;
        }
        bucket->hash_flags = bucket_hash(bucket);
        if (!ht_bare_insert(index, bucket_hash(bucket), (uint32_t)i))
            return false;
    }
    return true;
}

static bool rebuild_resident_directory(ht_ecrd_t *cache) {
    bool rebuilt = rebuild_bucket_directory(
        cache->index, cache->buckets, cache->bucket_capacity,
        &cache->bucket_free_head);
    if (rebuilt) {
        cache->resident_removals_since_maintenance = 0;
        cache->resident_maintenance_pending = false;
    }
    return rebuilt;
}

static bool rebuild_history_directory(ht_ecrd_t *cache) {
    bool rebuilt = rebuild_bucket_directory(
        cache->history_index, cache->history_buckets,
        cache->history_bucket_capacity,
        &cache->history_bucket_free_head);
    if (rebuilt) {
        cache->history_removals_since_maintenance = 0;
        cache->history_maintenance_pending = false;
    }
    return rebuilt;
}

static size_t directory_maintenance_threshold(const ht_bare_t *index) {
    double scaled = (double)index->capacity *
        ECRD_DIRECTORY_MAINTENANCE_FRACTION;
    size_t threshold = (size_t)scaled;
    if ((double)threshold < scaled) threshold++;
    return threshold == 0 ? 1 : threshold;
}

static bool directory_is_dense(const ht_bare_t *index) {
    size_t threshold = directory_maintenance_threshold(index);
    return index->size >= threshold || index->tombstone_cnt >= threshold;
}

static void note_resident_directory_removal(ht_ecrd_t *cache) {
    size_t threshold = directory_maintenance_threshold(cache->index);
    size_t interval = threshold / 4;
    if (interval == 0) interval = 1;
    if (++cache->resident_removals_since_maintenance < interval) return;
    cache->resident_removals_since_maintenance = 0;
    if (cache->index->tombstone_cnt < threshold) return;
    cache->resident_maintenance_pending = true;
}

static void note_history_directory_removal(ht_ecrd_t *cache) {
    size_t threshold = directory_maintenance_threshold(cache->history_index);
    size_t interval = threshold / 4;
    if (interval == 0) interval = 1;
    if (++cache->history_removals_since_maintenance < interval) return;
    cache->history_removals_since_maintenance = 0;
    if (cache->history_index->tombstone_cnt < threshold) return;
    cache->history_maintenance_pending = true;
}

static bool repack_directory_at_current_scale(ht_bare_t *index) {
    if (index->size == 0) {
        /* E-CRD directories are fixed-scale indexes. Avoid the public empty
         * repack floor and discard tombstones without an allocation. */
        ht_bare_clear(index);
        return true;
    }
    /* Match the present capacity when the configured maximum permits it.
     * As with every explicit repack, auxiliary membership may require growth. */
    return ht_bare_repack(index,
        (double)index->size / (double)index->capacity);
}

static void service_directory_maintenance(ht_ecrd_t *cache) {
    if (cache->resident_maintenance_pending) {
        cache->resident_maintenance_pending = false;
        if (repack_directory_at_current_scale(cache->index))
            ECRD_TELEMETRY_ADD(cache, resident_directory_maintenance_runs, 1);
    }
    if (cache->history_maintenance_pending) {
        cache->history_maintenance_pending = false;
        if (repack_directory_at_current_scale(cache->history_index))
            ECRD_TELEMETRY_ADD(cache, history_directory_maintenance_runs, 1);
    }
}

static bool create_bucket(ht_bare_t *index, ecrd_bucket_t *buckets,
                          uint32_t *free_head, uint64_t indexed_hash,
                          uint32_t *bucket_index) {
    uint32_t bucket = *free_head;
    if (bucket == ECRD_NONE) return false;
    *free_head = buckets[bucket].head_or_next_free;
    buckets[bucket] = (ecrd_bucket_t){
        .hash_flags = indexed_hash,
        .head_or_next_free = ECRD_NONE,
    };
    if (!ht_bare_insert(index, bucket_hash(&buckets[bucket]), bucket)) {
        buckets[bucket] = (ecrd_bucket_t){
            .head_or_next_free = *free_head,
        };
        *free_head = bucket;
        return false;
    }
    *bucket_index = bucket;
    return true;
}

static bool remove_bucket_mapping(ht_bare_t *index, uint64_t hash,
                                  uint32_t bucket) {
    return ht_bare_remove_val(index, hash, bucket);
}

static size_t planned_bucket_slot(const ht_ecrd_t *cache,
                                  uint32_t bucket) {
    size_t mask = cache->planned_bucket_capacity - 1;
    size_t slot = ((size_t)bucket * UINT32_C(2654435761)) & mask;
    while (cache->planned_bucket_ids[slot] != ECRD_NONE &&
           cache->planned_bucket_ids[slot] != bucket)
        slot = (slot + 1) & mask;
    return slot;
}

static void planned_bucket_add_drop(ht_ecrd_t *cache, uint32_t bucket) {
    size_t slot = planned_bucket_slot(cache, bucket);
    if (cache->planned_bucket_ids[slot] == ECRD_NONE) {
        cache->planned_bucket_ids[slot] = bucket;
        cache->planned_bucket_drop_counts[slot] = 0;
    }
    cache->planned_bucket_drop_counts[slot]++;
}

static uint32_t planned_bucket_drop_count(const ht_ecrd_t *cache,
                                          uint32_t bucket) {
    if (!cache->planned_bucket_map_active) return 0;
    size_t slot = planned_bucket_slot(cache, bucket);
    return cache->planned_bucket_ids[slot] == bucket
        ? cache->planned_bucket_drop_counts[slot] : 0;
}

static void resident_hash_link(ht_ecrd_t *cache, uint32_t bucket,
                               uint32_t slot) {
    ecrd_bucket_t *owner = &cache->buckets[bucket];
    cache->residents[slot].bucket_id = bucket;
    cache->residents[slot].hash_prev = ECRD_NONE;
    cache->residents[slot].hash_next = bucket_head(owner);
    if (bucket_head(owner) != ECRD_NONE)
        cache->residents[bucket_head(owner)].hash_prev = slot;
    owner->head_or_next_free = slot;
    owner->live_count++;
}

static bool resident_hash_unlink(ht_ecrd_t *cache, uint32_t slot) {
    uint32_t bucket = cache->residents[slot].bucket_id;
    ecrd_bucket_t *owner = &cache->buckets[bucket];
    if (owner->live_count == 1 &&
        (owner->hash_flags & ECRD_BUCKET_UNMAPPED) == 0) {
        if (!remove_bucket_mapping(cache->index, bucket_hash(owner), bucket)) {
            if (!rebuild_resident_directory(cache) ||
                !remove_bucket_mapping(cache->index, bucket_hash(owner),
                                       bucket))
                return false;
        }
        note_resident_directory_removal(cache);
    }
    uint32_t previous = cache->residents[slot].hash_prev;
    uint32_t next = cache->residents[slot].hash_next;
    if (previous == ECRD_NONE) owner->head_or_next_free = next;
    else cache->residents[previous].hash_next = next;
    if (next != ECRD_NONE) cache->residents[next].hash_prev = previous;
    cache->residents[slot].bucket_id = ECRD_NONE;
    cache->residents[slot].hash_prev = ECRD_NONE;
    cache->residents[slot].hash_next = ECRD_NONE;
    owner->live_count--;
    if (bucket_head(owner) == ECRD_NONE) {
        *owner = (ecrd_bucket_t){
            .head_or_next_free = cache->bucket_free_head,
        };
        cache->bucket_free_head = bucket;
    }
    return true;
}

static void history_hash_link(ht_ecrd_t *cache, uint32_t bucket,
                              uint32_t slot) {
    ecrd_bucket_t *owner = &cache->history_buckets[bucket];
    cache->history[slot].bucket_id = bucket;
    cache->history[slot].hash_prev = ECRD_NONE;
    cache->history[slot].hash_next = bucket_head(owner);
    if (bucket_head(owner) != ECRD_NONE)
        cache->history[bucket_head(owner)].hash_prev = slot;
    owner->head_or_next_free = slot;
    owner->live_count++;
}

static bool history_hash_unlink(ht_ecrd_t *cache, uint32_t slot,
                                bool keep_bucket) {
    uint32_t bucket = cache->history[slot].bucket_id;
    ecrd_bucket_t *owner = &cache->history_buckets[bucket];
    if (owner->live_count == 1 && !keep_bucket) {
        if (!remove_bucket_mapping(cache->history_index, bucket_hash(owner),
                                   bucket)) {
            if (!rebuild_history_directory(cache) ||
                !remove_bucket_mapping(cache->history_index,
                                       bucket_hash(owner), bucket)) {
                history_clear(cache);
                return false;
            }
        }
        note_history_directory_removal(cache);
    }
    uint32_t previous = cache->history[slot].hash_prev;
    uint32_t next = cache->history[slot].hash_next;
    if (previous == ECRD_NONE) owner->head_or_next_free = next;
    else cache->history[previous].hash_next = next;
    if (next != ECRD_NONE) cache->history[next].hash_prev = previous;
    cache->history[slot].bucket_id = ECRD_NONE;
    cache->history[slot].hash_prev = ECRD_NONE;
    cache->history[slot].hash_next = ECRD_NONE;
    owner->live_count--;
    if (bucket_head(owner) == ECRD_NONE && !keep_bucket) {
        *owner = (ecrd_bucket_t){
            .head_or_next_free = cache->history_bucket_free_head,
        };
        cache->history_bucket_free_head = bucket;
    }
    return true;
}

static bool history_remove_slot(ht_ecrd_t *cache, uint32_t index) {
    if (index >= cache->history_capacity ||
        cache->history[index].bucket_id == ECRD_NONE)
        return false;
    if (!history_hash_unlink(cache, index, false)) return false;
    history_unlink(cache, index);
    cache->history[index] = (ecrd_history_t){
        .prev = ECRD_NONE, .next = cache->history_free_head,
        .bucket_id = ECRD_NONE,
        .hash_prev = ECRD_NONE, .hash_next = ECRD_NONE,
    };
#ifdef HT_ECRD_TELEMETRY
    cache->history_origins[index] = HT_ECRD_HISTORY_NONE;
#endif
    cache->history_free_head = index;
    cache->history_size--;
    return true;
}

static bool history_remember(ht_ecrd_t *cache, uint64_t hash,
                             uint32_t event_mass,
                             uint64_t observation_start_window
                             ECRD_ORIGIN_PARAMETER(origin)) {
#ifdef HT_ECRD_BENCH
    if ((cache->bench_planner_fault_mask &
         HT_ECRD_BENCH_FAULT_HISTORY_REMEMBER) != 0)
        return false;
    if ((cache->bench_disabled_features &
         HT_ECRD_BENCH_DISABLE_HISTORY) != 0)
        return true;
#endif
    align_history_evidence(&event_mass, &observation_start_window,
                           cache->demand_window);
    if (event_mass == 0) return true;
    uint32_t original_event_mass = event_mass;
    uint64_t original_observation_start = observation_start_window;
    bool create_retried = false;

retry_lookup:;
    uint32_t target_bucket;
    uint32_t existing = lookup_history(cache, hash, &target_bucket);
    if (existing != ECRD_NONE) {
        uint32_t mass = cache->history[existing].event_mass;
        uint64_t start =
            cache->history[existing].observation_start_window;
        merge_evidence(&mass, &start, event_mass,
                       observation_start_window, cache->demand_window,
                       ECRD_DEMAND_MASS_MASK);
        if (mass == 0) return history_remove_slot(cache, existing);
        cache->history[existing].event_mass = mass;
        cache->history[existing].observation_start_window = start;
#ifdef HT_ECRD_TELEMETRY
        cache->history_origins[existing] = (uint8_t)origin;
#endif
        history_unlink(cache, existing);
        history_link_head(cache, existing);
        return true;
    }
    if (target_bucket == ECRD_NONE &&
        !create_bucket(cache->history_index, cache->history_buckets,
                       &cache->history_bucket_free_head,
                       directory_hash(hash),
                       &target_bucket)) {
        if (!rebuild_history_directory(cache)) {
            history_clear(cache);
            return false;
        }
        if (create_retried) return false;
        create_retried = true;
        event_mass = original_event_mass;
        observation_start_window = original_observation_start;
        goto retry_lookup;
    }
    if (cache->history_free_head == ECRD_NONE) {
        uint32_t slot = cache->history_tail;
        if (slot == ECRD_NONE) return false;
        bool keep_bucket = cache->history[slot].bucket_id == target_bucket;
        if (!history_hash_unlink(cache, slot, keep_bucket)) {
            (void)rebuild_history_directory(cache);
            return false;
        }
        /* An unlink retry rebuilds the directory and recycles empty buckets,
         * including a destination reserved above. Reacquire it before linking
         * the replacement; its former index may now be on the free list. */
        if (bucket_hash(&cache->history_buckets[target_bucket]) !=
                directory_hash(hash) &&
            !create_bucket(cache->history_index, cache->history_buckets,
                           &cache->history_bucket_free_head,
                           directory_hash(hash), &target_bucket)) {
            /* The old record is detached from its hash chain. Do not leave
             * a partially replaced history model for the caller to reuse. */
            history_clear(cache);
            return false;
        }
        ECRD_TELEMETRY_ADD(cache, history_evictions, 1);
        cache->history[slot].hash = hash;
        cache->history[slot].observation_start_window =
            observation_start_window;
        cache->history[slot].event_mass = event_mass;
#ifdef HT_ECRD_TELEMETRY
        cache->history_origins[slot] = (uint8_t)origin;
#endif
        history_hash_link(cache, target_bucket, slot);
        history_unlink(cache, slot);
        history_link_head(cache, slot);
        return true;
    }
    uint32_t slot = cache->history_free_head;
    cache->history_free_head = cache->history[slot].next;
    cache->history[slot] = (ecrd_history_t){
        .prev = ECRD_NONE, .next = ECRD_NONE,
        .bucket_id = ECRD_NONE,
        .hash_prev = ECRD_NONE, .hash_next = ECRD_NONE,
    };
    cache->history[slot].hash = hash;
    cache->history[slot].observation_start_window = observation_start_window;
    cache->history[slot].event_mass = event_mass;
#ifdef HT_ECRD_TELEMETRY
    cache->history_origins[slot] = (uint8_t)origin;
#endif
    cache->history_size++;
    history_hash_link(cache, target_bucket, slot);
    history_link_head(cache, slot);
    return true;
}

#ifdef HT_ECRD_TELEMETRY
static void credit_history_hit(ht_ecrd_t *cache,
                               ht_ecrd_history_origin_t origin) {
    ECRD_TELEMETRY_ADD(cache, nonresident_history_hits, 1);
    if (origin == HT_ECRD_HISTORY_VICTIM_DROP)
        ECRD_TELEMETRY_ADD(cache, history_victim_drop_hits, 1);
    else if (origin == HT_ECRD_HISTORY_MAIN_PROTECTION_REJECT)
        ECRD_TELEMETRY_ADD(cache, history_main_protection_reject_hits, 1);
    else if (origin == HT_ECRD_HISTORY_MAIN_DROP)
        ECRD_TELEMETRY_ADD(cache, history_main_drop_hits, 1);
    else if (origin == HT_ECRD_HISTORY_UNRETAINED_MISS)
        ECRD_TELEMETRY_ADD(cache, history_unretained_miss_hits, 1);
    else if (origin == HT_ECRD_HISTORY_STALE_RETIRE)
        ECRD_TELEMETRY_ADD(cache, history_stale_retire_hits, 1);
    else if (origin == HT_ECRD_HISTORY_GENERATION_RETIRE)
        ECRD_TELEMETRY_ADD(cache, history_generation_retire_hits, 1);
    else if (origin == HT_ECRD_HISTORY_FINAL_LOSS_REJECT)
        ECRD_TELEMETRY_ADD(cache, history_final_loss_reject_hits, 1);
    else if (origin == HT_ECRD_HISTORY_WORK_BOUND_REJECT)
        ECRD_TELEMETRY_ADD(cache, history_work_bound_reject_hits, 1);
    else if (origin == HT_ECRD_HISTORY_NO_FEASIBLE_PLAN_REJECT)
        ECRD_TELEMETRY_ADD(cache, history_no_feasible_plan_reject_hits, 1);
    else if (origin == HT_ECRD_HISTORY_ZERO_VALUE_REJECT)
        ECRD_TELEMETRY_ADD(cache, history_zero_value_reject_hits, 1);
    else if (origin == HT_ECRD_HISTORY_TOO_LARGE)
        ECRD_TELEMETRY_ADD(cache, history_too_large_hits, 1);
}
#endif

static ecrd_history_take_result_t history_take(
    ht_ecrd_t *cache, uint64_t hash, uint32_t *event_mass,
    uint64_t *observation_start
    ECRD_HISTORY_TAKE_PARAMETERS(origin, credit_hit)) {
#ifdef HT_ECRD_BENCH
    if ((cache->bench_disabled_features &
         HT_ECRD_BENCH_DISABLE_HISTORY) != 0)
        return ECRD_HISTORY_NOT_FOUND;
#endif
    uint32_t index = lookup_history(cache, hash, NULL);
    if (index == ECRD_NONE) return ECRD_HISTORY_NOT_FOUND;
    uint32_t saved_mass = cache->history[index].event_mass;
    uint64_t saved_start = cache->history[index].observation_start_window;
    align_history_evidence(&saved_mass, &saved_start, cache->demand_window);
#ifdef HT_ECRD_TELEMETRY
    ht_ecrd_history_origin_t saved_origin =
        (ht_ecrd_history_origin_t)cache->history_origins[index];
#endif
#ifdef HT_ECRD_BENCH
    if ((cache->bench_planner_fault_mask &
         HT_ECRD_BENCH_FAULT_HISTORY_TAKE_REMOVE) != 0)
        return ECRD_HISTORY_ERROR;
#endif
    if (!history_remove_slot(cache, index)) return ECRD_HISTORY_ERROR;
    if (saved_mass == 0) return ECRD_HISTORY_NOT_FOUND;
    *event_mass = saved_mass;
    *observation_start = saved_start;
#ifdef HT_ECRD_TELEMETRY
    *origin = saved_origin;
    if (credit_hit) credit_history_hit(cache, saved_origin);
#endif
    return ECRD_HISTORY_TAKEN;
}

static void history_note_unretained_request(ht_ecrd_t *cache,
                                            uint64_t hash) {
#ifdef HT_ECRD_BENCH
    if ((cache->bench_disabled_features &
         HT_ECRD_BENCH_DISABLE_HISTORY) != 0)
        return;
#endif
    uint32_t index = lookup_history(cache, hash, NULL);
    if (index == ECRD_NONE) {
        if (!history_remember(
            cache, hash, HT_ECRD_DEMAND_EVENT_UNIT, cache->demand_window
            ECRD_ORIGIN_ARGUMENT(HT_ECRD_HISTORY_UNRETAINED_MISS))) {
            reset_demand_evidence_after_failure(cache);
            ECRD_TELEMETRY_ADD(cache, internal_errors, 1);
        }
        return;
    }
    uint32_t mass = cache->history[index].event_mass;
    uint64_t start = cache->history[index].observation_start_window;
    align_history_evidence(&mass, &start, cache->demand_window);
#ifdef HT_ECRD_TELEMETRY
    ht_ecrd_history_origin_t origin =
        (ht_ecrd_history_origin_t)cache->history_origins[index];
#endif
    if (mass == 0) {
        mass = HT_ECRD_DEMAND_EVENT_UNIT;
        start = cache->demand_window;
#ifdef HT_ECRD_TELEMETRY
        origin = HT_ECRD_HISTORY_UNRETAINED_MISS;
#endif
    } else {
#ifdef HT_ECRD_TELEMETRY
        credit_history_hit(cache, origin);
#endif
        record_request(&mass, &start, cache->demand_window,
                       ECRD_DEMAND_MASS_MASK);
    }
    cache->history[index].event_mass = mass;
    cache->history[index].observation_start_window = start;
#ifdef HT_ECRD_TELEMETRY
    cache->history_origins[index] = (uint8_t)origin;
#endif
    history_unlink(cache, index);
    history_link_head(cache, index);
}

static void history_clear(ht_ecrd_t *cache) {
    ht_bare_clear(cache->history_index);
    cache->history_head = cache->history_tail = ECRD_NONE;
    cache->history_size = 0;
    cache->history_removals_since_maintenance = 0;
    cache->history_maintenance_pending = false;
    for (size_t i = 0; i < cache->history_capacity; ++i) {
        cache->history[i] = (ecrd_history_t){
            .prev = ECRD_NONE,
            .next = i + 1 < cache->history_capacity
                ? (uint32_t)(i + 1) : ECRD_NONE,
            .bucket_id = ECRD_NONE,
            .hash_prev = ECRD_NONE,
            .hash_next = ECRD_NONE,
        };
#ifdef HT_ECRD_TELEMETRY
        cache->history_origins[i] = HT_ECRD_HISTORY_NONE;
#endif
    }
    cache->history_free_head = cache->history_capacity == 0
        ? ECRD_NONE : 0;
    cache->history_bucket_free_head = 0;
    for (size_t i = 0; i < cache->history_bucket_capacity; ++i) {
        cache->history_buckets[i] = (ecrd_bucket_t){
            .head_or_next_free = i + 1 < cache->history_bucket_capacity
                ? (uint32_t)(i + 1) : ECRD_NONE,
        };
    }
}

/* Directory failure must not discard one owner of demand evidence while
 * leaving the rest of the model looking authoritative.  Reset all cached
 * demand state as one explicit epoch transition; payload and cost state stay
 * resident and begin learning again on their next request. */
static void reset_demand_evidence_after_failure(ht_ecrd_t *cache) {
    advance_demand_epoch(cache);
    history_clear(cache);
    for (uint32_t index = cache->main_head; index != ECRD_NONE;
         index = cache->residents[index].next) {
        resident_set_event_mass(&cache->residents[index], 0);
        cache->residents[index].observation_start_window =
            cache->demand_window;
    }
    for (uint32_t index = cache->victim_head; index != ECRD_NONE;
         index = cache->residents[index].next) {
        resident_set_event_mass(&cache->residents[index], 0);
        cache->residents[index].observation_start_window =
            cache->demand_window;
    }
}

static ecrd_selection_t score_estimate(
    const ht_ecrd_t *cache, uint32_t index,
    uint64_t estimated_cost_reduction_ns, uint32_t event_mass,
    uint64_t observation_start_window, size_t external_bytes) {
    uint64_t scoring_mass = ecrd_math_common_decay_mass(
        event_mass, cache->demand_window, observation_start_window,
        ECRD_COMMON_DECAY_HALF_LIFE_WINDOWS);
    const uint64_t exposure =
        2U * ECRD_COMMON_DECAY_HALF_LIFE_WINDOWS;
    double reduction_rate = (double)estimated_cost_reduction_ns *
        (((double)scoring_mass / (double)HT_ECRD_DEMAND_EVENT_UNIT) /
         (double)exposure);
    ecrd_selection_t result = {
        .index = index,
        .estimated_reduction_rate = reduction_rate,
        .external_bytes = external_bytes,
    };
    return result;
}

static ecrd_selection_t resident_score(const ht_ecrd_t *cache,
                                        uint32_t index) {
    const ecrd_resident_t *resident = &cache->residents[index];
    return score_estimate(
        cache, index, resident->estimated_cost_reduction_ns,
        resident_event_mass(resident),
        resident->observation_start_window, resident->external_bytes);
}

static double score_reduction_rate(const ecrd_selection_t *score) {
    return score->estimated_reduction_rate;
}

typedef enum {
    ECRD_SELECT_REDUCTION_RATE = 0,
    ECRD_SELECT_EXTERNAL_BYTES,
    ECRD_SELECT_EXTERNAL_BYTE_DENSITY,
    ECRD_SELECT_MIXED_PROGRESS
} ecrd_selection_mode_t;

static int selection_compare(const ecrd_selection_t *left,
                             const ecrd_selection_t *right,
                             ecrd_selection_mode_t mode) {
    if (mode == ECRD_SELECT_MIXED_PROGRESS) {
        bool left_releases_bytes = left->external_bytes != 0;
        bool right_releases_bytes = right->external_bytes != 0;
        if (left_releases_bytes != right_releases_bytes)
            return left_releases_bytes ? -1 : 1;
        mode = left_releases_bytes
            ? ECRD_SELECT_EXTERNAL_BYTE_DENSITY
            : ECRD_SELECT_REDUCTION_RATE;
    }
    if (mode == ECRD_SELECT_EXTERNAL_BYTE_DENSITY) {
        if (left->external_bytes == 0)
            return right->external_bytes == 0 ? 0 : 1;
        if (right->external_bytes == 0) return -1;
        long double left_value =
            (long double)left->estimated_reduction_rate *
            (long double)right->external_bytes;
        long double right_value =
            (long double)right->estimated_reduction_rate *
            (long double)left->external_bytes;
        if (left_value < right_value) return -1;
        if (left_value > right_value) return 1;
        return 0;
    }
    if (mode == ECRD_SELECT_EXTERNAL_BYTES) {
        if (left->external_bytes < right->external_bytes) return -1;
        if (left->external_bytes > right->external_bytes) return 1;
        if (left->estimated_reduction_rate < right->estimated_reduction_rate)
            return -1;
        if (left->estimated_reduction_rate > right->estimated_reduction_rate)
            return 1;
        return 0;
    }
    if (left->estimated_reduction_rate < right->estimated_reduction_rate)
        return -1;
    if (left->estimated_reduction_rate > right->estimated_reduction_rate)
        return 1;
    return 0;
}

static bool rate_improves_with_hysteresis(double challenger,
                                          double incumbent) {
    return ecrd_math_rate_beats_hysteresis(challenger, incumbent);
}

static bool selection_improves_with_hysteresis(
    const ecrd_selection_t *challenger,
    const ecrd_selection_t *incumbent) {
    return rate_improves_with_hysteresis(
        challenger->estimated_reduction_rate,
        incumbent->estimated_reduction_rate);
}

static bool selection_less(const ecrd_selection_t *left,
                           const ecrd_selection_t *right,
                           ecrd_selection_mode_t mode) {
    int comparison = selection_compare(left, right, mode);
    if (comparison != 0) return comparison < 0;
    return left->index < right->index;
}

static ecrd_selection_t select_main_for_rescue(
    ht_ecrd_t *cache, size_t maximum_external_bytes) {
    ecrd_selection_t selected = {.index = ECRD_NONE};
    if (cache->main_size == 0) return selected;
    uint32_t cursor = cache->main_hand != ECRD_NONE
        ? cache->main_hand : cache->main_tail;
    uint32_t steps = 0;
    uint32_t scores = 0;
    size_t step_limit = cache->main_size;
    if (step_limit > cache->eviction_sample_steps)
        step_limit = cache->eviction_sample_steps;
    if (step_limit > HT_ECRD_MAX_SELECTION_CANDIDATES)
        step_limit = HT_ECRD_MAX_SELECTION_CANDIDATES;
    /* Count ineligible entries too: a score limit does not bound scans, and
     * revisiting an immutable resident cannot produce another candidate. */
    while (cursor != ECRD_NONE &&
           steps < step_limit &&
           scores < cache->eviction_sample_scores) {
        uint32_t current = cursor;
        cursor = cache->residents[current].prev != ECRD_NONE
            ? cache->residents[current].prev : cache->main_tail;
        steps++;
        ECRD_TELEMETRY_ADD(cache, selection_steps, 1);
        if (resident_state(&cache->residents[current]) != ECRD_MAIN ||
            (resident_plan_mark(&cache->residents[current]) &
             ECRD_PLAN_DEMOTION) != 0 ||
            cache->residents[current].external_bytes >
                maximum_external_bytes)
            continue;
        scores++;
        ECRD_TELEMETRY_ADD(cache, selection_scores, 1);
        ecrd_selection_t score = resident_score(cache, current);
        if (selected.index == ECRD_NONE ||
            selection_less(&score, &selected,
                           ECRD_SELECT_REDUCTION_RATE))
            selected = score;
    }
    cache->main_hand = cursor;
    return selected;
}

typedef struct {
    const ecrd_selection_t *main;
    const ecrd_selection_t *victim_tail_prefix;
    ecrd_selection_t *victim_promotion_order;
    size_t main_count;
    size_t victim_visible_count;
    size_t victim_promotion_count;
    size_t victim_rescue_count;
    size_t main_size;
    size_t victim_size;
    size_t total_capacity;
    size_t main_capacity;
    size_t victim_capacity;
    size_t live_external_bytes;
    size_t victim_external_bytes;
    size_t external_budget;
    size_t victim_external_byte_target;
    size_t maximum_affected;
    uint32_t current_main_hand;
    uint32_t next_main_hand;
    bool victim_prefix_complete;
    bool victim_target_enabled;
} admission_candidate_snapshot_t;

static admission_candidate_snapshot_t collect_admission_candidates(
    ht_ecrd_t *cache, bool record_telemetry) {
    admission_candidate_snapshot_t snapshot = {
        .main = cache->selection_scratch,
        .victim_tail_prefix = cache->victim_selection_scratch,
        .victim_promotion_order = cache->victim_selection_scratch +
            cache->max_affected_entries_per_admission,
        .main_size = cache->main_size,
        .victim_size = cache->victim_size,
        .total_capacity = cache->total_capacity,
        .main_capacity = cache->main_capacity,
        .victim_capacity = cache->victim_capacity,
        .live_external_bytes = cache->live_external_bytes,
        .victim_external_bytes = cache->victim_external_bytes,
        .external_budget = cache->max_bytes - cache->fixed_reserved_bytes,
        .victim_external_byte_target =
            cache->victim_external_byte_target,
        .maximum_affected = cache->max_affected_entries_per_admission,
        .current_main_hand = cache->main_hand,
        .next_main_hand = cache->main_hand,
        .victim_target_enabled = true,
    };
#ifdef HT_ECRD_BENCH
    snapshot.victim_target_enabled =
        (cache->bench_disabled_features &
         HT_ECRD_BENCH_DISABLE_VICTIM_TARGET) == 0;
#endif
    if (cache->main_size != 0) {
        uint32_t cursor = cache->main_hand != ECRD_NONE
            ? cache->main_hand : cache->main_tail;
        uint64_t step_limit =
            (uint64_t)cache->eviction_sample_steps *
            cache->max_selection_batches;
        uint64_t score_limit =
            (uint64_t)cache->eviction_sample_scores *
            cache->max_selection_batches;
        size_t scores = 0;
        while (cursor != ECRD_NONE &&
               (uint64_t)scores < step_limit &&
               (uint64_t)scores < score_limit &&
               scores < cache->selection_capacity) {
            uint32_t current = cursor;
            cursor = cache->residents[current].prev != ECRD_NONE
                ? cache->residents[current].prev : cache->main_tail;
            if (record_telemetry)
                ECRD_TELEMETRY_ADD(cache, selection_steps, 1);
            if (resident_state(&cache->residents[current]) != ECRD_MAIN)
                break;
            if (record_telemetry)
                ECRD_TELEMETRY_ADD(cache, selection_scores, 1);
            cache->selection_scratch[scores++] = resident_score(
                cache, current);
            if (scores >= cache->main_size) break;
        }
        snapshot.main_count = scores;
        snapshot.next_main_hand = cursor;
    }

    uint32_t victim = cache->victim_tail;
    while (victim != ECRD_NONE &&
           snapshot.victim_visible_count <
               cache->max_affected_entries_per_admission) {
        cache->victim_selection_scratch[
            snapshot.victim_visible_count++] = resident_score(cache, victim);
        victim = cache->residents[victim].prev;
    }
    snapshot.victim_prefix_complete = victim == ECRD_NONE;

    size_t promotion_capacity =
        (size_t)cache->max_affected_entries_per_admission +
        ECRD_RESCUE_QUEUE_CAPACITY;
    for (size_t i = 0; i < cache->rescue_queue_count &&
                       snapshot.victim_promotion_count < promotion_capacity;
         ++i) {
        size_t position = (cache->rescue_queue_head + i) %
            ECRD_RESCUE_QUEUE_CAPACITY;
        uint32_t index = cache->rescue_queue[position];
        if (index >= cache->slot_capacity ||
            resident_state(&cache->residents[index]) != ECRD_VICTIM)
            continue;
        snapshot.victim_promotion_order[
            snapshot.victim_promotion_count++] = resident_score(cache, index);
        snapshot.victim_rescue_count++;
    }
    for (uint32_t index = cache->victim_head;
         index != ECRD_NONE &&
         snapshot.victim_promotion_count < promotion_capacity;
         index = cache->residents[index].next) {
        bool queued = false;
        for (size_t i = 0; i < snapshot.victim_rescue_count; ++i)
            if (snapshot.victim_promotion_order[i].index == index)
                queued = true;
        if (!queued)
            snapshot.victim_promotion_order[
                snapshot.victim_promotion_count++] =
                    resident_score(cache, index);
    }
    return snapshot;
}

static void demote_to_victim(ht_ecrd_t *cache, uint32_t index) {
    main_unlink(cache, index);
    cache->main_size--;
    resident_set_victim_renewed(&cache->residents[index], false);
    resident_set_rescue_pending(&cache->residents[index], false);
    resident_set_state(&cache->residents[index], ECRD_VICTIM);
    victim_link_head(cache, index);
    cache->victim_size++;
    cache->victim_external_bytes += cache->residents[index].external_bytes;
    ECRD_TELEMETRY_ADD(cache, victim_demotions, 1);
}

static void promote_to_main(ht_ecrd_t *cache, uint32_t index) {
    rescue_queue_remove(cache, index);
    victim_unlink(cache, index);
    cache->victim_size--;
    cache->victim_external_bytes -= cache->residents[index].external_bytes;
    resident_set_victim_renewed(&cache->residents[index], false);
    resident_set_rescue_pending(&cache->residents[index], false);
    resident_set_state(&cache->residents[index], ECRD_MAIN);
    main_link_head(cache, index);
    cache->main_size++;
}

/* MAIN is the stronger-protection tier.  Leaving it idle while a payload is
 * resident in VICTIM is dominated: promotion changes neither the resident set
 * nor total external bytes.  Prefer the oldest queued rescue; otherwise use
 * the victim head deterministically. */
static void fill_main_from_victim(ht_ecrd_t *cache) {
    while (cache->main_size < cache->main_capacity &&
           cache->victim_head != ECRD_NONE) {
        uint32_t index = rescue_queue_take(cache);
        bool queued = index != ECRD_NONE;
        if (!queued) index = cache->victim_head;
        if (index >= cache->slot_capacity ||
            resident_state(&cache->residents[index]) != ECRD_VICTIM) {
#ifdef HT_ECRD_DEBUG
            abort();
#else
            /* A queue element must name a live VICTIM resident. Recover by
             * filling the hole normally, but never call that a rescue. */
            ECRD_TELEMETRY_ADD(cache, internal_errors, 1);
            queued = false;
            index = cache->victim_head;
#endif
        }
        promote_to_main(cache, index);
        if (queued) {
            ECRD_TELEMETRY_ADD(cache, rescue_attempts, 1);
            ECRD_TELEMETRY_ADD(cache, victim_rescues, 1);
        }
    }
}

static bool process_pending_rescue(ht_ecrd_t *cache);

static void clear_resident_slot(ht_ecrd_t *cache, uint32_t index) {
    rescue_queue_remove(cache, index);
#ifdef HT_ECRD_TELEMETRY
    cache->resident_telemetry_flags[index] = 0;
#endif
    cache->residents[index] = (ecrd_resident_t){
        .prev = ECRD_NONE, .next = ECRD_NONE,
        .bucket_id = ECRD_NONE,
        .hash_prev = ECRD_NONE, .hash_next = ECRD_NONE,
    };
}

static bool finalize_unindexed_resident(ht_ecrd_t *cache, uint32_t index,
                                        ht_ecrd_remove_reason_t reason,
                                        bool preserve_history
                                        ECRD_ORIGIN_PARAMETER(origin)) {
    bool history_preserved = !preserve_history || history_remember(
            cache, cache->residents[index].hash,
            resident_event_mass(&cache->residents[index]),
            cache->residents[index].observation_start_window
            ECRD_ORIGIN_ARGUMENT(origin));
    if (resident_state(&cache->residents[index]) == ECRD_MAIN) {
        main_unlink(cache, index);
        cache->main_size--;
    } else {
        victim_unlink(cache, index);
        cache->victim_size--;
        cache->victim_external_bytes -=
            cache->residents[index].external_bytes;
    }
    resident_set_state(&cache->residents[index], ECRD_FREE);
    cache->live_external_bytes -= cache->residents[index].external_bytes;
    if (reason == HT_ECRD_REMOVE_EVICT)
        ECRD_TELEMETRY_ADD(cache, evictions, 1);
    call_dispose(cache, index, reason);
    clear_resident_slot(cache, index);
    cache->residents[index].next = cache->resident_free_head;
    cache->resident_free_head = index;
    return history_preserved;
}

static bool remove_resident_with_history(
    ht_ecrd_t *cache, uint32_t index, ht_ecrd_remove_reason_t reason,
    bool preserve_history ECRD_ORIGIN_PARAMETER(origin)) {
    if (index >= cache->slot_capacity ||
        resident_state(&cache->residents[index]) == ECRD_FREE)
        return false;
    if (!resident_hash_unlink(cache, index)) {
        reset_residents_after_failure(cache);
        return false;
    }
    bool history_preserved = finalize_unindexed_resident(
        cache, index, reason, preserve_history ECRD_ORIGIN_ARGUMENT(origin));
    if (!history_preserved) {
        reset_demand_evidence_after_failure(cache);
        ECRD_TELEMETRY_ADD(cache, internal_errors, 1);
    }
    return true;
}

static bool remove_resident(ht_ecrd_t *cache, uint32_t index,
                            ht_ecrd_remove_reason_t reason) {
    return remove_resident_with_history(cache, index, reason, false
                                        ECRD_ORIGIN_ARGUMENT(
                                            HT_ECRD_HISTORY_NONE));
}

static bool process_rescue_index(ht_ecrd_t *cache, uint32_t index) {
    ECRD_TELEMETRY_ADD(cache, rescue_attempts, 1);
    if (index >= cache->slot_capacity ||
        resident_state(&cache->residents[index]) != ECRD_VICTIM)
        return false;
    if (cache->main_size < cache->main_capacity) {
        promote_to_main(cache, index);
        ECRD_TELEMETRY_ADD(cache, victim_rescues, 1);
        return true;
    }
    size_t after_promotion = cache->victim_external_bytes -
        cache->residents[index].external_bytes;
    size_t available_victim_bytes =
        cache->victim_external_byte_target - after_promotion;
    ecrd_selection_t demotion = select_main_for_rescue(
        cache, available_victim_bytes);
    ecrd_selection_t victim = resident_score(cache, index);
    if (demotion.index == ECRD_NONE ||
        !selection_improves_with_hysteresis(
            &victim, &demotion)) {
        if (demotion.index == ECRD_NONE)
            ECRD_TELEMETRY_ADD(cache, rescue_no_fit, 1);
        else
            ECRD_TELEMETRY_ADD(cache, rescue_rate_rejections, 1);
        ECRD_TELEMETRY_ADD(cache, victim_rescue_misses, 1);
        return true;
    }

    demote_to_victim(cache, demotion.index);
    promote_to_main(cache, index);
    ECRD_TELEMETRY_ADD(cache, victim_rescues, 1);
    return true;
}

static bool process_pending_rescue(ht_ecrd_t *cache) {
    uint32_t index = rescue_queue_take(cache);
    return index == ECRD_NONE || process_rescue_index(cache, index);
}

typedef enum {
    ECRD_TARGET_MAIN = 0,
    ECRD_TARGET_VICTIM
} ecrd_target_t;

typedef struct {
    ecrd_target_t target;
    uint32_t *demotions;
    uint32_t *drops;
    size_t demotion_count;
    size_t drop_count;
    size_t affected_count;
    double irreversible_loss_rate;
    double irreversible_loss_correction;
    double net_gain_rate;
    double main_protection_gain_rate;
    bool materialized;
} admission_plan_t;

typedef enum {
    ECRD_ADMISSION_OK = 0,
    ECRD_ADMISSION_REJECT_MAIN_PROTECTION,
    ECRD_ADMISSION_REJECT_FINAL_LOSS,
    ECRD_ADMISSION_REJECT_WORK_BOUND,
    ECRD_ADMISSION_REJECT_NO_FEASIBLE_PLAN,
    ECRD_ADMISSION_INTERNAL_ERROR
} ecrd_admission_outcome_t;

typedef struct {
    size_t main;
    size_t victim;
    size_t total;
    size_t external;
    size_t victim_external;
    size_t victim_cursor;
    size_t demotion_cursor;
} admission_simulation_t;

typedef struct {
    bool main_slot;
    bool victim_slot;
    bool total_slot;
    bool external_bytes;
    bool victim_bytes;
    size_t external_bytes_needed;
    size_t victim_bytes_needed;
} admission_pressure_t;

typedef struct {
    uint32_t index;
    enum {
        ECRD_BUFFER_DROP_VICTIM,
        ECRD_BUFFER_DROP_DEMOTION,
        ECRD_BUFFER_DROP_MAIN
    } source;
} buffer_drop_candidate_t;

typedef struct {
    buffer_drop_candidate_t drops[2];
    uint8_t count;
} buffer_drop_choice_t;

static void add_irreversible_loss(admission_plan_t *plan, double loss) {
    double corrected = loss - plan->irreversible_loss_correction;
    double total = plan->irreversible_loss_rate + corrected;
    plan->irreversible_loss_correction =
        (total - plan->irreversible_loss_rate) - corrected;
    plan->irreversible_loss_rate = total;
}

static void clear_plan_marks(ht_ecrd_t *cache,
                             const admission_plan_t *plan) {
    if (!plan->materialized) return;
    for (size_t i = 0; i < plan->demotion_count; ++i)
        resident_set_plan_mark(
            &cache->residents[plan->demotions[i]], 0);
    for (size_t i = 0; i < plan->drop_count; ++i) {
        uint32_t drop = plan->drops[i];
        resident_set_plan_mark(&cache->residents[drop], 0);
    }
    cache->planned_bucket_map_active = false;
}

static ecrd_admission_outcome_t reject_plan(
    const admission_plan_t *plan, ecrd_admission_outcome_t outcome) {
#ifdef HT_ECRD_DEBUG
    if (plan->materialized) abort();
#else
    (void)plan;
#endif
    return outcome;
}

static bool plan_has_demotion(const admission_plan_t *plan,
                              uint32_t index);
static bool plan_has_drop(const admission_plan_t *plan,
                          uint32_t index);

static bool plan_drop(size_t maximum_affected, admission_plan_t *plan,
                      uint32_t index, bool newly_affected) {
    if (plan->drop_count >= maximum_affected ||
        (newly_affected &&
         plan->affected_count >= maximum_affected)) {
        return false;
    }
    if (plan_has_drop(plan, index)) return false;
    plan->drops[plan->drop_count++] = index;
    if (newly_affected) plan->affected_count++;
    return true;
}

static admission_pressure_t admission_pressure(
    const admission_candidate_snapshot_t *snapshot,
    const admission_simulation_t *simulation,
    size_t candidate_external) {
    size_t external_limit = snapshot->external_budget - candidate_external;
    return (admission_pressure_t){
        .main_slot = simulation->main >= snapshot->main_capacity,
        .victim_slot = simulation->victim > snapshot->victim_capacity,
        .total_slot = simulation->total >= snapshot->total_capacity,
        .external_bytes = simulation->external > external_limit,
        .victim_bytes = simulation->victim_external >
            snapshot->victim_external_byte_target,
        .external_bytes_needed = simulation->external > external_limit
            ? simulation->external - external_limit : 0,
        .victim_bytes_needed = simulation->victim_external >
            snapshot->victim_external_byte_target
            ? simulation->victim_external -
                  snapshot->victim_external_byte_target
            : 0,
    };
}

static bool pressure_needs_drop(const admission_pressure_t *pressure) {
    return pressure->victim_slot || pressure->total_slot ||
        pressure->external_bytes || pressure->victim_bytes;
}

static bool plan_has_demotion(const admission_plan_t *plan,
                              uint32_t index) {
    for (size_t i = 0; i < plan->demotion_count; ++i)
        if (plan->demotions[i] == index) return true;
    return false;
}

static bool plan_has_drop(const admission_plan_t *plan,
                          uint32_t index) {
    for (size_t i = 0; i < plan->drop_count; ++i)
        if (plan->drops[i] == index) return true;
    return false;
}

static bool next_main_selection(
    const admission_candidate_snapshot_t *snapshot,
                                const admission_plan_t *plan,
                                ecrd_selection_mode_t mode,
                                bool positive_external_only,
                                ecrd_selection_t *result) {
    result->index = ECRD_NONE;
    for (size_t i = 0; i < snapshot->main_count; ++i) {
        ecrd_selection_t candidate = snapshot->main[i];
        if (plan_has_demotion(plan, candidate.index) ||
            plan_has_drop(plan, candidate.index) ||
            (positive_external_only && candidate.external_bytes == 0))
            continue;
        if (result->index == ECRD_NONE ||
            selection_less(&candidate, result, mode))
            *result = candidate;
    }
    return result->index != ECRD_NONE;
}

static size_t next_planned_demotion(const admission_plan_t *plan,
                                    size_t cursor) {
    while (cursor < plan->demotion_count &&
           plan_has_drop(plan,
                         plan->demotions[cursor]))
        cursor++;
    return cursor;
}

static const ecrd_selection_t *snapshot_victim(
    const admission_candidate_snapshot_t *snapshot, size_t cursor) {
    return cursor < snapshot->victim_visible_count
        ? &snapshot->victim_tail_prefix[cursor] : NULL;
}

static const ecrd_selection_t *snapshot_selection(
    const admission_candidate_snapshot_t *snapshot, uint32_t index) {
    for (size_t i = 0; i < snapshot->main_count; ++i)
        if (snapshot->main[i].index == index) return &snapshot->main[i];
    for (size_t i = 0; i < snapshot->victim_visible_count; ++i)
        if (snapshot->victim_tail_prefix[i].index == index)
            return &snapshot->victim_tail_prefix[i];
    return NULL;
}

static bool snapshot_main_contains(
    const admission_candidate_snapshot_t *snapshot, uint32_t index) {
    for (size_t i = 0; i < snapshot->main_count; ++i)
        if (snapshot->main[i].index == index) return true;
    return false;
}

static double main_protection_gain(
    const admission_candidate_snapshot_t *snapshot,
    const admission_plan_t *plan, double candidate_rate) {
    double gain = candidate_rate;
    double correction = 0.0;
    for (size_t i = 0; i < plan->demotion_count; ++i) {
        const ecrd_selection_t *entry = snapshot_selection(
            snapshot, plan->demotions[i]);
        if (!entry) continue;
        double loss = score_reduction_rate(entry);
        double corrected = -loss - correction;
        double total = gain + corrected;
        correction = (total - gain) - corrected;
        gain = total;
    }
    for (size_t i = 0; i < plan->drop_count; ++i) {
        uint32_t index = plan->drops[i];
        if (!snapshot_main_contains(snapshot, index) ||
            plan_has_demotion(plan, index))
            continue;
        const ecrd_selection_t *entry = snapshot_selection(snapshot, index);
        if (!entry) continue;
        double loss = score_reduction_rate(entry);
        double corrected = -loss - correction;
        double total = gain + corrected;
        correction = (total - gain) - corrected;
        gain = total;
    }

    /* Admission commit fills every resulting MAIN hole from the oldest
     * queued rescue and then from the victim head.  Include those promotions
     * so the secondary objective describes the final protected set rather
     * than a transient demotion/drop sequence. */
    size_t direct_main_drops = 0;
    for (size_t i = 0; i < plan->drop_count; ++i)
        if (snapshot_main_contains(snapshot, plan->drops[i]) &&
            !plan_has_demotion(plan, plan->drops[i]))
            direct_main_drops++;
    size_t main_after = snapshot->main_size + 1;
    if (main_after >= plan->demotion_count)
        main_after -= plan->demotion_count;
    else
        main_after = 0;
    if (main_after >= direct_main_drops)
        main_after -= direct_main_drops;
    else
        main_after = 0;
    size_t holes = main_after < snapshot->main_capacity
        ? snapshot->main_capacity - main_after : 0;
    uint32_t promoted[ECRD_LOCAL_MAIN_LIMIT] = {0};
    size_t promoted_count = 0;
#define ECRD_ADD_PROMOTION(index_value, rate_value)                           \
    do {                                                                      \
        uint32_t promotion_index = (index_value);                              \
        if (holes == 0 || plan_has_drop(plan, promotion_index)) break;         \
        bool already_promoted = false;                                         \
        for (size_t promotion_i = 0; promotion_i < promoted_count;             \
             ++promotion_i)                                                    \
            if (promoted[promotion_i] == promotion_index)                      \
                already_promoted = true;                                       \
        if (already_promoted) break;                                           \
        double promotion_rate = (rate_value);                                  \
        double promotion_corrected = promotion_rate - correction;              \
        double promotion_total = gain + promotion_corrected;                   \
        correction = (promotion_total - gain) - promotion_corrected;           \
        gain = promotion_total;                                                \
        if (promoted_count < ECRD_LOCAL_MAIN_LIMIT)                            \
            promoted[promoted_count++] = promotion_index;                      \
        holes--;                                                               \
    } while (0)
    for (size_t i = 0; i < snapshot->victim_rescue_count && holes; ++i)
        ECRD_ADD_PROMOTION(
            snapshot->victim_promotion_order[i].index,
            score_reduction_rate(&snapshot->victim_promotion_order[i]));
    for (size_t i = plan->demotion_count; i != 0 && holes; --i) {
        uint32_t index = plan->demotions[i - 1];
        const ecrd_selection_t *entry = snapshot_selection(snapshot, index);
        if (!plan_has_drop(plan, index) && entry)
            ECRD_ADD_PROMOTION(index, score_reduction_rate(entry));
    }
    for (size_t i = snapshot->victim_rescue_count;
         i < snapshot->victim_promotion_count && holes; ++i)
        ECRD_ADD_PROMOTION(
            snapshot->victim_promotion_order[i].index,
            score_reduction_rate(&snapshot->victim_promotion_order[i]));
#undef ECRD_ADD_PROMOTION
    return gain;
}

static void consume_buffer_drop(admission_simulation_t *simulation,
                                buffer_drop_candidate_t candidate) {
    if (candidate.source == ECRD_BUFFER_DROP_VICTIM)
        simulation->victim_cursor++;
    else if (candidate.source == ECRD_BUFFER_DROP_DEMOTION)
        simulation->demotion_cursor++;
}

static bool buffer_drop_newly_affected(buffer_drop_candidate_t candidate) {
    return candidate.source != ECRD_BUFFER_DROP_DEMOTION;
}

static bool buffer_drop_from_victim(buffer_drop_candidate_t candidate) {
    return candidate.source != ECRD_BUFFER_DROP_MAIN;
}

static buffer_drop_candidate_t lower_density_positive_buffer_drop(
    const admission_candidate_snapshot_t *snapshot,
    const admission_plan_t *plan, size_t victim_cursor,
    size_t demotion_cursor) {
    buffer_drop_candidate_t best = {
        ECRD_NONE, ECRD_BUFFER_DROP_DEMOTION};
    const ecrd_selection_t *victim_tail =
        snapshot_victim(snapshot, victim_cursor);
    if (victim_tail && victim_tail->external_bytes != 0)
        best = (buffer_drop_candidate_t){
            victim_tail->index, ECRD_BUFFER_DROP_VICTIM};

    demotion_cursor = next_planned_demotion(plan, demotion_cursor);
    if (demotion_cursor < plan->demotion_count) {
        uint32_t demotion = plan->demotions[demotion_cursor];
        const ecrd_selection_t *demotion_score =
            snapshot_selection(snapshot, demotion);
        if (demotion_score && demotion_score->external_bytes != 0) {
            if (best.index == ECRD_NONE) {
                best = (buffer_drop_candidate_t){
                    demotion, ECRD_BUFFER_DROP_DEMOTION};
            } else {
                const ecrd_selection_t *best_score =
                    snapshot_selection(snapshot, best.index);
                if (!best_score) return (buffer_drop_candidate_t){
                    ECRD_NONE, ECRD_BUFFER_DROP_DEMOTION};
                if (selection_compare(
                        demotion_score, best_score,
                        ECRD_SELECT_EXTERNAL_BYTE_DENSITY) < 0)
                    best = (buffer_drop_candidate_t){
                        demotion, ECRD_BUFFER_DROP_DEMOTION};
            }
        }
    }
    return best;
}

static bool one_step_mixed_fallback(
    const admission_candidate_snapshot_t *snapshot,
    const admission_plan_t *plan,
    const admission_simulation_t *simulation,
    const admission_pressure_t *pressure,
    buffer_drop_candidate_t zero,
    buffer_drop_candidate_t visible_positive,
    double candidate_reduction_rate,
    buffer_drop_choice_t *choice) {
    size_t victim_cursor = simulation->victim_cursor;
    size_t demotion_cursor = simulation->demotion_cursor;
    if (zero.source == ECRD_BUFFER_DROP_VICTIM)
        victim_cursor++;
    else if (zero.source == ECRD_BUFFER_DROP_DEMOTION)
        demotion_cursor++;

    buffer_drop_candidate_t follow = lower_density_positive_buffer_drop(
        snapshot, plan, victim_cursor, demotion_cursor);
    if (follow.index == ECRD_NONE) return false;
    const ecrd_selection_t *follow_score =
        snapshot_selection(snapshot, follow.index);
    const ecrd_selection_t *zero_score =
        snapshot_selection(snapshot, zero.index);
    const ecrd_selection_t *visible_score =
        snapshot_selection(snapshot, visible_positive.index);
    if (!follow_score || !zero_score || !visible_score) return false;

    size_t required_bytes = pressure->external_bytes_needed >
        pressure->victim_bytes_needed
        ? pressure->external_bytes_needed : pressure->victim_bytes_needed;
    if (follow_score->external_bytes < required_bytes)
        return false;

    size_t added_affected =
        (buffer_drop_newly_affected(zero) ? 1U : 0U) +
        (buffer_drop_newly_affected(follow) ? 1U : 0U);
    size_t affected_limit = snapshot->maximum_affected;
    if (plan->drop_count > affected_limit ||
        affected_limit - plan->drop_count < 2 ||
        plan->affected_count > affected_limit ||
        affected_limit - plan->affected_count < added_affected)
        return false;

    admission_plan_t fallback = *plan;
    add_irreversible_loss(
        &fallback, score_reduction_rate(zero_score));
    add_irreversible_loss(
        &fallback, score_reduction_rate(follow_score));
    if (!rate_improves_with_hysteresis(
            candidate_reduction_rate, fallback.irreversible_loss_rate))
        return false;

    admission_plan_t visible = *plan;
    add_irreversible_loss(
        &visible, score_reduction_rate(visible_score));
    bool visible_completes =
        visible_score->external_bytes >= required_bytes;
    bool visible_wins = rate_improves_with_hysteresis(
        candidate_reduction_rate, visible.irreversible_loss_rate);
    if (visible_completes && visible_wins &&
        visible.irreversible_loss_rate <= fallback.irreversible_loss_rate)
        return false;

    choice->drops[0] = zero;
    choice->drops[1] = follow;
    choice->count = 2;
    return true;
}

static buffer_drop_choice_t choose_buffer_drops(
    const admission_candidate_snapshot_t *snapshot,
    const admission_plan_t *plan,
    admission_simulation_t *simulation,
    const admission_pressure_t *pressure,
    double candidate_reduction_rate) {
    buffer_drop_choice_t choice = {0};
    simulation->demotion_cursor = next_planned_demotion(
        plan, simulation->demotion_cursor);

    bool slot_pressure = pressure->victim_slot || pressure->total_slot;
    bool byte_pressure = pressure->external_bytes || pressure->victim_bytes;
    uint32_t demotion = simulation->demotion_cursor < plan->demotion_count
        ? plan->demotions[simulation->demotion_cursor]
        : ECRD_NONE;
    const ecrd_selection_t *victim_tail = snapshot_victim(
        snapshot, simulation->victim_cursor);
    bool drop_room = plan->drop_count < snapshot->maximum_affected;
    bool new_affected_room =
        plan->affected_count < snapshot->maximum_affected;
    bool tail_feasible = drop_room && new_affected_room && victim_tail &&
        (slot_pressure ||
         (byte_pressure && victim_tail->external_bytes != 0));
    const ecrd_selection_t *demotion_score = demotion != ECRD_NONE
        ? snapshot_selection(snapshot, demotion) : NULL;
    bool demotion_feasible = drop_room && demotion_score &&
        (slot_pressure ||
         (byte_pressure && demotion_score->external_bytes != 0));

    ecrd_selection_mode_t mode = slot_pressure && byte_pressure
        ? ECRD_SELECT_MIXED_PROGRESS
        : byte_pressure ? ECRD_SELECT_EXTERNAL_BYTE_DENSITY
                        : ECRD_SELECT_REDUCTION_RATE;
    ecrd_selection_t direct_main = {.index = ECRD_NONE};
    bool main_feasible = drop_room && new_affected_room &&
        !pressure->victim_slot && !pressure->victim_bytes &&
        next_main_selection(snapshot, plan, mode, byte_pressure,
                            &direct_main);

    if (tail_feasible && demotion_feasible) {
        buffer_drop_candidate_t selected;
        bool selected_pair = false;
        bool tail_zero = victim_tail->external_bytes == 0;
        bool demotion_zero = demotion_score->external_bytes == 0;
        if (mode == ECRD_SELECT_MIXED_PROGRESS &&
            tail_zero != demotion_zero) {
            buffer_drop_candidate_t zero = tail_zero
                ? (buffer_drop_candidate_t){victim_tail->index,
                                             ECRD_BUFFER_DROP_VICTIM}
                : (buffer_drop_candidate_t){demotion,
                                             ECRD_BUFFER_DROP_DEMOTION};
            buffer_drop_candidate_t positive = tail_zero
                ? (buffer_drop_candidate_t){demotion,
                                             ECRD_BUFFER_DROP_DEMOTION}
                : (buffer_drop_candidate_t){victim_tail->index,
                                             ECRD_BUFFER_DROP_VICTIM};
            if (!one_step_mixed_fallback(
                    snapshot, plan, simulation, pressure, zero,
                    positive, candidate_reduction_rate, &choice))
                selected = positive;
            else
                selected_pair = true;
        } else if (selection_compare(
                       victim_tail, demotion_score, mode) <= 0) {
            selected = (buffer_drop_candidate_t){
                victim_tail->index, ECRD_BUFFER_DROP_VICTIM};
        } else {
            selected = (buffer_drop_candidate_t){
                demotion, ECRD_BUFFER_DROP_DEMOTION};
        }
        if (!selected_pair) {
            choice.drops[0] = selected;
            choice.count = 1;
        }
    } else if (tail_feasible) {
        choice.drops[0] = (buffer_drop_candidate_t){
            victim_tail->index, ECRD_BUFFER_DROP_VICTIM};
        choice.count = 1;
    } else if (demotion_feasible) {
        choice.drops[0] = (buffer_drop_candidate_t){
            demotion, ECRD_BUFFER_DROP_DEMOTION};
        choice.count = 1;
    }

    /* A MAIN-target plan may reclaim total slots/bytes directly from a
     * visible MAIN resident.  Victim-only pressure cannot be relieved this
     * way, but under total pressure this alternative must compete with the
     * FIFO tail and any planned demotion. */
    if (main_feasible) {
        const ecrd_selection_t *chosen = choice.count == 1
            ? snapshot_selection(snapshot, choice.drops[0].index) : NULL;
        bool replace_pair = false;
        if (choice.count == 2) {
            const ecrd_selection_t *first = snapshot_selection(
                snapshot, choice.drops[0].index);
            const ecrd_selection_t *second = snapshot_selection(
                snapshot, choice.drops[1].index);
            size_t required_bytes = pressure->external_bytes_needed >
                pressure->victim_bytes_needed
                ? pressure->external_bytes_needed
                : pressure->victim_bytes_needed;
            replace_pair = first && second &&
                direct_main.external_bytes >= required_bytes &&
                score_reduction_rate(&direct_main) <=
                    score_reduction_rate(first) +
                        score_reduction_rate(second);
        }
        if (choice.count == 0 || replace_pair ||
            (chosen && selection_compare(&direct_main, chosen, mode) < 0)) {
            choice.drops[0] = (buffer_drop_candidate_t){
                direct_main.index, ECRD_BUFFER_DROP_MAIN};
            choice.count = 1;
        }
    }
    return choice;
}

static ecrd_admission_outcome_t account_final_drop(
    const admission_candidate_snapshot_t *snapshot,
    admission_plan_t *plan, admission_simulation_t *simulation,
    const ecrd_selection_t *drop,
    bool newly_affected, bool from_simulated_victim,
    double candidate_reduction_rate) {
    if (!drop ||
        !plan_drop(snapshot->maximum_affected, plan, drop->index,
                   newly_affected))
        return ECRD_ADMISSION_REJECT_WORK_BOUND;
    add_irreversible_loss(plan, score_reduction_rate(drop));
    if (!rate_improves_with_hysteresis(
            candidate_reduction_rate, plan->irreversible_loss_rate))
        return ECRD_ADMISSION_REJECT_FINAL_LOSS;

    size_t external = drop->external_bytes;
    if (simulation->total == 0 || simulation->external < external ||
        (from_simulated_victim &&
         (simulation->victim == 0 ||
          simulation->victim_external < external)) ||
        (!from_simulated_victim && simulation->main == 0))
        return ECRD_ADMISSION_INTERNAL_ERROR;
    simulation->total--;
    simulation->external -= external;
    if (from_simulated_victim) {
        simulation->victim--;
        simulation->victim_external -= external;
    } else {
        simulation->main--;
    }
    return ECRD_ADMISSION_OK;
}

#ifdef HT_ECRD_DEBUG
static bool admission_simulation_valid(
    const admission_candidate_snapshot_t *snapshot,
    const admission_plan_t *plan,
    const admission_simulation_t *simulation) {
    if (simulation->main > simulation->total ||
        simulation->victim > simulation->total ||
        simulation->main + simulation->victim != simulation->total ||
        simulation->victim_external > simulation->external ||
        simulation->victim_cursor > snapshot->victim_visible_count ||
        simulation->demotion_cursor > plan->demotion_count ||
        plan->demotion_count > snapshot->maximum_affected ||
        plan->drop_count > snapshot->maximum_affected ||
        plan->affected_count > snapshot->maximum_affected)
        return false;

    size_t unique = 0;
    for (size_t i = 0; i < plan->demotion_count; ++i) {
        uint32_t index = plan->demotions[i];
        if (!snapshot_selection(snapshot, index)) return false;
        for (size_t j = 0; j < i; ++j)
            if (plan->demotions[j] == index) return false;
        unique++;
    }
    for (size_t i = 0; i < plan->drop_count; ++i) {
        uint32_t index = plan->drops[i];
        if (!snapshot_selection(snapshot, index)) return false;
        for (size_t j = 0; j < i; ++j)
            if (plan->drops[j] == index) return false;
        bool already_counted = false;
        for (size_t j = 0; j < plan->demotion_count; ++j)
            if (plan->demotions[j] == index) {
                already_counted = true;
                break;
            }
        if (!already_counted) unique++;
    }
    if (unique != plan->affected_count) return false;
    for (size_t i = 0; i < simulation->demotion_cursor; ++i) {
        uint32_t index = plan->demotions[i];
        if (!plan_has_drop(plan, index)) return false;
    }
    const ecrd_selection_t *tail =
        snapshot_victim(snapshot, simulation->victim_cursor);
    if (tail && plan_has_drop(plan, tail->index)) return false;
    return true;
}

#define ECRD_REQUIRE_ADMISSION_VALID(snapshot, plan, simulation)               \
    do {                                                                        \
        if (!admission_simulation_valid(                                        \
                (snapshot), (plan), (simulation)))                              \
            abort();                                                            \
    } while (0)
#else
#define ECRD_REQUIRE_ADMISSION_VALID(snapshot, plan, simulation)               \
    do {                                                                        \
        (void)(snapshot);                                                       \
        (void)(plan);                                                           \
        (void)(simulation);                                                     \
    } while (0)
#endif

static ecrd_admission_outcome_t solve_candidate_to_main(
    size_t candidate_external,
    const ecrd_selection_t *candidate,
    const admission_candidate_snapshot_t *snapshot,
    const ecrd_selection_t *forced_demotion,
    admission_plan_t *plan) {
    admission_simulation_t simulation = {
        .main = snapshot->main_size,
        .victim = snapshot->victim_size,
        .total = snapshot->main_size + snapshot->victim_size,
        .external = snapshot->live_external_bytes,
        .victim_external = snapshot->victim_external_bytes,
    };
    double candidate_reduction_rate = score_reduction_rate(candidate);

    for (;;) {
        ECRD_REQUIRE_ADMISSION_VALID(snapshot, plan, &simulation);
        admission_pressure_t pressure = admission_pressure(
            snapshot, &simulation, candidate_external);
        bool needs_drop = pressure_needs_drop(&pressure);
        if (!pressure.main_slot && !needs_drop) {
            plan->net_gain_rate = candidate_reduction_rate -
                plan->irreversible_loss_rate;
            plan->main_protection_gain_rate = main_protection_gain(
                snapshot, plan, candidate_reduction_rate);
            return ECRD_ADMISSION_OK;
        }

        if (!pressure.main_slot && needs_drop && simulation.victim != 0) {
            buffer_drop_choice_t choice = choose_buffer_drops(
                snapshot, plan, &simulation, &pressure,
                candidate_reduction_rate);
            if (choice.count != 0) {
                for (uint8_t i = 0; i < choice.count; ++i) {
                    buffer_drop_candidate_t drop = choice.drops[i];
                    consume_buffer_drop(&simulation, drop);
                    const ecrd_selection_t *drop_score =
                        snapshot_selection(snapshot, drop.index);
                    ecrd_admission_outcome_t outcome = account_final_drop(
                        snapshot, plan, &simulation, drop_score,
                        buffer_drop_newly_affected(drop),
                        buffer_drop_from_victim(drop),
                        candidate_reduction_rate);
                    if (outcome != ECRD_ADMISSION_OK)
                        return reject_plan(plan, outcome);
                    ECRD_REQUIRE_ADMISSION_VALID(
                        snapshot, plan, &simulation);
                }
                continue;
            }
        }
        if (!pressure.main_slot &&
            (pressure.victim_slot || pressure.victim_bytes)) {
            if (simulation.victim_cursor >=
                    snapshot->victim_visible_count &&
                !snapshot->victim_prefix_complete)
                return reject_plan(
                    plan, ECRD_ADMISSION_REJECT_WORK_BOUND);
            return reject_plan(
                plan,
                ECRD_ADMISSION_REJECT_NO_FEASIBLE_PLAN);
        }

        if (plan->affected_count >= snapshot->maximum_affected ||
            (pressure.main_slot &&
             plan->demotion_count >= snapshot->maximum_affected)) {
            return reject_plan(
                plan, ECRD_ADMISSION_REJECT_WORK_BOUND);
        }
        ecrd_selection_mode_t needed_mode = ECRD_SELECT_REDUCTION_RATE;
        if (!pressure.main_slot && pressure.external_bytes) {
            needed_mode = pressure.total_slot
                ? ECRD_SELECT_MIXED_PROGRESS
                : ECRD_SELECT_EXTERNAL_BYTE_DENSITY;
        }
        ecrd_selection_t demotion = {.index = ECRD_NONE};
        if (pressure.main_slot && forced_demotion) {
            if (plan->demotion_count != 0)
                return reject_plan(plan, ECRD_ADMISSION_INTERNAL_ERROR);
            demotion = *forced_demotion;
        } else if (!next_main_selection(
                       snapshot, plan, needed_mode,
                       needed_mode == ECRD_SELECT_EXTERNAL_BYTE_DENSITY,
                       &demotion)) {
            return reject_plan(plan, ECRD_ADMISSION_REJECT_WORK_BOUND);
        }
        if (pressure.main_slot &&
            !selection_improves_with_hysteresis(
                candidate, &demotion))
            return reject_plan(
                plan,
                ECRD_ADMISSION_REJECT_MAIN_PROTECTION);
        size_t demotion_external = demotion.external_bytes;
        if (!pressure.main_slot) {
            ecrd_admission_outcome_t outcome = account_final_drop(
                snapshot, plan, &simulation, &demotion, true,
                false, candidate_reduction_rate);
            if (outcome != ECRD_ADMISSION_OK)
                return reject_plan(plan, outcome);
            ECRD_REQUIRE_ADMISSION_VALID(
                snapshot, plan, &simulation);
            continue;
        }

        size_t planned = plan->demotion_count++;
        plan->demotions[planned] = demotion.index;
        plan->affected_count++;
        simulation.main--;
        simulation.victim++;
        simulation.victim_external += demotion_external;
        ECRD_REQUIRE_ADMISSION_VALID(snapshot, plan, &simulation);
    }
}

static int admission_outcome_priority(ecrd_admission_outcome_t outcome) {
    switch (outcome) {
    case ECRD_ADMISSION_INTERNAL_ERROR: return 5;
    case ECRD_ADMISSION_REJECT_WORK_BOUND: return 4;
    case ECRD_ADMISSION_REJECT_FINAL_LOSS: return 3;
    case ECRD_ADMISSION_REJECT_NO_FEASIBLE_PLAN: return 2;
    case ECRD_ADMISSION_REJECT_MAIN_PROTECTION: return 1;
    case ECRD_ADMISSION_OK: return 0;
    }
    return 5;
}

static bool main_plan_better(const admission_plan_t *challenger,
                             uint32_t challenger_demotion,
                             const admission_plan_t *incumbent,
                             uint32_t incumbent_demotion) {
    if (challenger->net_gain_rate != incumbent->net_gain_rate)
        return challenger->net_gain_rate > incumbent->net_gain_rate;
    if (challenger->main_protection_gain_rate !=
        incumbent->main_protection_gain_rate)
        return challenger->main_protection_gain_rate >
            incumbent->main_protection_gain_rate;
    if (challenger->drop_count != incumbent->drop_count)
        return challenger->drop_count < incumbent->drop_count;
    if (challenger->affected_count != incumbent->affected_count)
        return challenger->affected_count < incumbent->affected_count;
    return challenger_demotion < incumbent_demotion;
}

/* MAIN placement evaluates every eligible entry in the immutable bounded
 * snapshot. The winning choice is solved once more into caller-owned
 * transaction arrays, so evaluating losing alternatives leaves no state. */
static ecrd_admission_outcome_t plan_candidate_to_main_bounded_multi_drop(
    size_t candidate_external,
    const ecrd_selection_t *candidate,
    const admission_candidate_snapshot_t *snapshot,
    admission_plan_t *plan) {
    if (score_reduction_rate(candidate) <= 0.0)
        return ECRD_ADMISSION_REJECT_FINAL_LOSS;

    if (snapshot->main_size < snapshot->main_capacity)
        return solve_candidate_to_main(
            candidate_external, candidate, snapshot, NULL, plan);

    bool found = false;
    ecrd_selection_t winner = {.index = ECRD_NONE};
    admission_plan_t best_summary = {0};
    ecrd_admission_outcome_t failure =
        ECRD_ADMISSION_REJECT_MAIN_PROTECTION;
    for (size_t i = 0; i < snapshot->main_count; ++i) {
        const ecrd_selection_t *demotion = &snapshot->main[i];
        if (!selection_improves_with_hysteresis(candidate, demotion))
            continue;
        uint32_t demotion_storage = ECRD_NONE;
        admission_plan_t trial = {
            .target = ECRD_TARGET_MAIN,
            .demotions = &demotion_storage,
            .drops = plan->drops,
        };
        ecrd_admission_outcome_t outcome = solve_candidate_to_main(
            candidate_external, candidate, snapshot, demotion, &trial);
        if (outcome == ECRD_ADMISSION_INTERNAL_ERROR)
            return outcome;
        if (outcome != ECRD_ADMISSION_OK) {
            if (admission_outcome_priority(outcome) >
                admission_outcome_priority(failure))
                failure = outcome;
            continue;
        }
        if (!found || main_plan_better(
                &trial, demotion->index, &best_summary, winner.index)) {
            found = true;
            winner = *demotion;
            best_summary = trial;
            best_summary.demotions = NULL;
            best_summary.drops = NULL;
        }
    }
    if (!found) return failure;

    uint32_t *demotions = plan->demotions;
    uint32_t *drops = plan->drops;
    *plan = (admission_plan_t){
        .target = ECRD_TARGET_MAIN,
        .demotions = demotions,
        .drops = drops,
    };
    ecrd_admission_outcome_t outcome = solve_candidate_to_main(
        candidate_external, candidate, snapshot, &winner, plan);
    if (outcome != ECRD_ADMISSION_OK ||
        plan->net_gain_rate != best_summary.net_gain_rate ||
        plan->main_protection_gain_rate !=
            best_summary.main_protection_gain_rate ||
        plan->irreversible_loss_rate !=
            best_summary.irreversible_loss_rate ||
        plan->drop_count != best_summary.drop_count ||
        plan->affected_count != best_summary.affected_count)
        return ECRD_ADMISSION_INTERNAL_ERROR;
    return ECRD_ADMISSION_OK;
}

static bool main_one_drop_plan_better(const admission_plan_t *challenger,
                                      const admission_plan_t *incumbent) {
    if (challenger->net_gain_rate != incumbent->net_gain_rate)
        return challenger->net_gain_rate > incumbent->net_gain_rate;
    if (challenger->main_protection_gain_rate !=
        incumbent->main_protection_gain_rate)
        return challenger->main_protection_gain_rate >
            incumbent->main_protection_gain_rate;
    if (challenger->drop_count != incumbent->drop_count)
        return challenger->drop_count < incumbent->drop_count;
    if (challenger->affected_count != incumbent->affected_count)
        return challenger->affected_count < incumbent->affected_count;
    /* Preserve discovery order on an exact tie. */
    return false;
}

static void write_main_one_drop_plan(
    admission_plan_t *plan, const admission_candidate_snapshot_t *snapshot,
    const ecrd_selection_t *demotion, bool drop_demotion,
    size_t victim_prefix, const ecrd_selection_t *direct_main_drop,
    size_t affected_count, double loss_rate, double candidate_rate) {
    plan->demotion_count = demotion ? 1U : 0U;
    if (demotion) plan->demotions[0] = demotion->index;
    plan->drop_count = 0;
    for (size_t i = 0; i < victim_prefix; ++i)
        plan->drops[plan->drop_count++] =
            snapshot->victim_tail_prefix[i].index;
    if (drop_demotion)
        plan->drops[plan->drop_count++] = demotion->index;
    if (direct_main_drop)
        plan->drops[plan->drop_count++] = direct_main_drop->index;
    plan->affected_count = affected_count;
    plan->irreversible_loss_rate = loss_rate;
    plan->irreversible_loss_correction = 0.0;
    plan->net_gain_rate = candidate_rate - loss_rate;
    plan->main_protection_gain_rate = main_protection_gain(
        snapshot, plan, candidate_rate);
}

static void consider_main_one_drop_base(
    size_t candidate_external, const ecrd_selection_t *candidate,
    const admission_candidate_snapshot_t *snapshot,
    const ecrd_selection_t *demotion, size_t victim_prefix,
    bool drop_demotion, const ecrd_selection_t *direct_main_drop,
    admission_plan_t *best, bool *found) {
    double candidate_rate = score_reduction_rate(candidate);
    size_t main = snapshot->main_size + 1U - (demotion ? 1U : 0U);
    size_t victim = snapshot->victim_size + (demotion ? 1U : 0U);
    size_t total = snapshot->main_size + snapshot->victim_size + 1U;
    size_t external;
    size_t victim_external = snapshot->victim_external_bytes;
    if (!checked_add(snapshot->live_external_bytes, candidate_external,
                     &external))
        return;
    if (demotion && !checked_add(victim_external,
                                 demotion->external_bytes,
                                 &victim_external))
        return;
    double base_loss = 0.0;
    size_t released = 0;
    for (size_t i = 0; i < victim_prefix; ++i) {
        const ecrd_selection_t *entry = &snapshot->victim_tail_prefix[i];
        base_loss += score_reduction_rate(entry);
        released += entry->external_bytes;
    }
    if (victim < victim_prefix || total < victim_prefix ||
        external < released || victim_external < released)
        return;
    victim -= victim_prefix;
    total -= victim_prefix;
    external -= released;
    victim_external -= released;
    size_t affected = victim_prefix + (demotion ? 1U : 0U);
    size_t drops = victim_prefix;
    if (drop_demotion) {
        if (!demotion || victim == 0 || total == 0 ||
            external < demotion->external_bytes ||
            victim_external < demotion->external_bytes)
            return;
        victim--;
        total--;
        external -= demotion->external_bytes;
        victim_external -= demotion->external_bytes;
        base_loss += score_reduction_rate(demotion);
        drops++;
    }
    if (affected > snapshot->maximum_affected ||
        drops > snapshot->maximum_affected ||
        victim > snapshot->victim_capacity ||
        victim_external > snapshot->victim_external_byte_target)
        return;

    if (direct_main_drop) {
        if ((demotion && direct_main_drop->index == demotion->index) ||
            main == 0 || total == 0 ||
            external < direct_main_drop->external_bytes ||
            affected >= snapshot->maximum_affected ||
            drops >= snapshot->maximum_affected)
            return;
        main--;
        total--;
        external -= direct_main_drop->external_bytes;
        affected++;
        drops++;
        base_loss += score_reduction_rate(direct_main_drop);
    }
    if (main > snapshot->main_capacity || total > snapshot->total_capacity ||
        external > snapshot->external_budget)
        return;
    if (!rate_improves_with_hysteresis(candidate_rate, base_loss)) return;
    if (*found && candidate_rate - base_loss < best->net_gain_rate) return;
    uint32_t trial_demotions[1];
    uint32_t trial_drops[3];
    admission_plan_t trial = {
        .target = ECRD_TARGET_MAIN,
        .demotions = trial_demotions,
        .drops = trial_drops,
    };
    write_main_one_drop_plan(&trial, snapshot, demotion, drop_demotion,
                             victim_prefix, direct_main_drop, affected,
                             base_loss, candidate_rate);
    if (!*found || main_one_drop_plan_better(&trial, best)) {
        uint32_t *demotions = best->demotions;
        uint32_t *drops_storage = best->drops;
        *best = trial;
        best->demotions = demotions;
        best->drops = drops_storage;
        if (trial.demotion_count != 0)
            memcpy(best->demotions, trial.demotions,
                   trial.demotion_count * sizeof(*best->demotions));
        if (trial.drop_count != 0)
            memcpy(best->drops, trial.drops,
                   trial.drop_count * sizeof(*best->drops));
        *found = true;
    }
}

static bool plan_candidate_to_main_zero_loss(
    size_t candidate_external, const ecrd_selection_t *candidate,
    const admission_candidate_snapshot_t *snapshot,
    admission_plan_t *plan) {
    double candidate_rate = score_reduction_rate(candidate);
    if (candidate_rate <= 0.0 ||
        candidate_external > snapshot->external_budget ||
        snapshot->live_external_bytes >
            snapshot->external_budget - candidate_external ||
        snapshot->main_size + snapshot->victim_size >=
            snapshot->total_capacity)
        return false;

    uint32_t *demotions = plan->demotions;
    uint32_t *drops = plan->drops;
    if (snapshot->main_size < snapshot->main_capacity) {
        *plan = (admission_plan_t){
            .target = ECRD_TARGET_MAIN,
            .demotions = demotions,
            .drops = drops,
            .net_gain_rate = candidate_rate,
            .main_protection_gain_rate = candidate_rate,
        };
        return true;
    }
    if (snapshot->maximum_affected == 0 ||
        snapshot->victim_size >= snapshot->victim_capacity)
        return false;

    const ecrd_selection_t *best = NULL;
    for (size_t i = 0; i < snapshot->main_count; ++i) {
        const ecrd_selection_t *demotion = &snapshot->main[i];
        if (!selection_improves_with_hysteresis(
                candidate, demotion) ||
            demotion->external_bytes >
                snapshot->victim_external_byte_target ||
            snapshot->victim_external_bytes >
                snapshot->victim_external_byte_target -
                    demotion->external_bytes)
            continue;
        if (!best || score_reduction_rate(demotion) <
                         score_reduction_rate(best) ||
            (score_reduction_rate(demotion) ==
                 score_reduction_rate(best) &&
             demotion->index < best->index))
            best = demotion;
    }
    if (!best) return false;
    *plan = (admission_plan_t){
        .target = ECRD_TARGET_MAIN,
        .demotions = demotions,
        .drops = drops,
        .demotion_count = 1,
        .affected_count = 1,
        .net_gain_rate = candidate_rate,
        .main_protection_gain_rate =
            candidate_rate - score_reduction_rate(best),
    };
    plan->demotions[0] = best->index;
    return true;
}

/* Find the best feasible MAIN transaction with at most one irreversible
 * drop. This common pressure path scans the complete bounded snapshot. */
static bool plan_candidate_to_main_one_drop(
    size_t candidate_external, const ecrd_selection_t *candidate,
    const admission_candidate_snapshot_t *snapshot,
    admission_plan_t *plan) {
    bool found = false;

    size_t alternative_count = snapshot->main_size < snapshot->main_capacity
        ? 1 : snapshot->main_count;
    for (size_t alternative = 0; alternative < alternative_count;
         ++alternative) {
        const ecrd_selection_t *demotion =
            snapshot->main_size < snapshot->main_capacity
                ? NULL : &snapshot->main[alternative];
        if (demotion && !selection_improves_with_hysteresis(
                candidate, demotion))
            continue;
        consider_main_one_drop_base(
            candidate_external, candidate, snapshot, demotion, 0, false,
            NULL, plan, &found);

        if (snapshot->victim_visible_count != 0)
            consider_main_one_drop_base(
                candidate_external, candidate, snapshot, demotion, 1,
                false, NULL, plan, &found);

        if (demotion)
            consider_main_one_drop_base(
                candidate_external, candidate, snapshot, demotion, 0, true,
                NULL, plan, &found);

        /* A separate MAIN drop cannot release VICTIM slots or VICTIM bytes.
         * Hoist the same pre-direct-drop feasibility checks performed by
         * consider_main_one_drop_base(), while retaining the victim-tail and
         * immediate-drop-demotion alternatives evaluated above. */
        if (demotion &&
            (snapshot->maximum_affected < 2 ||
             snapshot->victim_size >= snapshot->victim_capacity ||
             demotion->external_bytes >
                 snapshot->victim_external_byte_target ||
             snapshot->victim_external_bytes >
                 snapshot->victim_external_byte_target -
                     demotion->external_bytes))
            continue;

        for (size_t i = 0; i < snapshot->main_count; ++i) {
            const ecrd_selection_t *direct = &snapshot->main[i];
            if (demotion && direct->index == demotion->index) continue;
            consider_main_one_drop_base(
                candidate_external, candidate, snapshot, demotion, 0,
                false, direct, plan, &found);
        }
    }
    return found;
}

static ecrd_admission_outcome_t plan_candidate_to_main(
    size_t candidate_external, const ecrd_selection_t *candidate,
    const admission_candidate_snapshot_t *snapshot,
    admission_plan_t *plan) {
    if (score_reduction_rate(candidate) <= 0.0)
        return ECRD_ADMISSION_REJECT_FINAL_LOSS;
    if (plan_candidate_to_main_zero_loss(
            candidate_external, candidate, snapshot, plan))
        return ECRD_ADMISSION_OK;

    uint32_t *demotions = plan->demotions;
    uint32_t *drops = plan->drops;
    *plan = (admission_plan_t){
        .target = ECRD_TARGET_MAIN,
        .demotions = demotions,
        .drops = drops,
    };
    if (plan_candidate_to_main_one_drop(
            candidate_external, candidate, snapshot, plan))
        return ECRD_ADMISSION_OK;

    *plan = (admission_plan_t){
        .target = ECRD_TARGET_MAIN,
        .demotions = demotions,
        .drops = drops,
    };
    return plan_candidate_to_main_bounded_multi_drop(
        candidate_external, candidate, snapshot, plan);
}

static bool victim_target_needs_drop(
    const admission_candidate_snapshot_t *snapshot,
    const admission_simulation_t *simulation) {
    return simulation->victim > snapshot->victim_capacity ||
        simulation->total > snapshot->total_capacity ||
        simulation->external > snapshot->external_budget ||
        simulation->victim_external >
            snapshot->victim_external_byte_target;
}

/* A VICTIM-target plan is deliberately limited to a FIFO tail prefix. It is
 * evaluated without touching the shared transaction arrays, then materialized
 * only if it wins against the main-target plan. */
static ecrd_admission_outcome_t plan_candidate_to_victim(
    size_t candidate_external,
    const ecrd_selection_t *candidate,
    const admission_candidate_snapshot_t *snapshot,
    admission_plan_t *plan) {
    if (!snapshot->victim_target_enabled)
        return ECRD_ADMISSION_REJECT_NO_FEASIBLE_PLAN;
    double candidate_rate = score_reduction_rate(candidate);
    if (snapshot->victim_capacity == 0 || candidate_rate <= 0.0 ||
        candidate_external > snapshot->victim_external_byte_target)
        return ECRD_ADMISSION_REJECT_NO_FEASIBLE_PLAN;

    size_t total, external, victim_external;
    if (!checked_add(snapshot->main_size + snapshot->victim_size, 1,
                     &total) ||
        !checked_add(snapshot->live_external_bytes, candidate_external,
                     &external) ||
        !checked_add(snapshot->victim_external_bytes, candidate_external,
                     &victim_external))
        return ECRD_ADMISSION_REJECT_NO_FEASIBLE_PLAN;
    admission_simulation_t simulation = {
        .main = snapshot->main_size,
        .victim = snapshot->victim_size + 1,
        .total = total,
        .external = external,
        .victim_external = victim_external,
    };
    while (victim_target_needs_drop(snapshot, &simulation)) {
        if (simulation.victim_cursor >= snapshot->victim_visible_count)
            return snapshot->victim_prefix_complete
                ? ECRD_ADMISSION_REJECT_NO_FEASIBLE_PLAN
                : ECRD_ADMISSION_REJECT_WORK_BOUND;
        const ecrd_selection_t *drop =
            snapshot_victim(snapshot, simulation.victim_cursor);
        if (!drop) return ECRD_ADMISSION_INTERNAL_ERROR;
        add_irreversible_loss(plan, score_reduction_rate(drop));
        plan->drops[plan->drop_count] = drop->index;
        plan->drop_count++;
        plan->affected_count++;
        if (!rate_improves_with_hysteresis(
                candidate_rate, plan->irreversible_loss_rate))
            return ECRD_ADMISSION_REJECT_FINAL_LOSS;
        if (simulation.victim == 0 || simulation.total == 0 ||
            simulation.external < drop->external_bytes ||
            simulation.victim_external < drop->external_bytes)
            return ECRD_ADMISSION_INTERNAL_ERROR;
        simulation.victim--;
        simulation.total--;
        simulation.external -= drop->external_bytes;
        simulation.victim_external -= drop->external_bytes;
        simulation.victim_cursor++;
    }
    plan->net_gain_rate = candidate_rate - plan->irreversible_loss_rate;
    plan->main_protection_gain_rate = 0.0;
    return ECRD_ADMISSION_OK;
}

static bool victim_plan_preferred(const admission_plan_t *victim,
                                  const admission_plan_t *main) {
    if (victim->net_gain_rate != main->net_gain_rate)
        return victim->net_gain_rate > main->net_gain_rate;
    if (victim->main_protection_gain_rate !=
        main->main_protection_gain_rate)
        return victim->main_protection_gain_rate >
            main->main_protection_gain_rate;
    if (victim->drop_count != main->drop_count)
        return victim->drop_count < main->drop_count;
    if (victim->affected_count != main->affected_count)
        return victim->affected_count < main->affected_count;
    return false;
}

static bool materialize_plan(ht_ecrd_t *cache, admission_plan_t *plan) {
#ifdef HT_ECRD_BENCH
    if ((cache->bench_planner_fault_mask &
         HT_ECRD_BENCH_FAULT_MATERIALIZE_VALIDATE) != 0)
        return false;
#endif
    if ((plan->target != ECRD_TARGET_MAIN &&
         plan->target != ECRD_TARGET_VICTIM) ||
        !(plan->net_gain_rate > 0.0) ||
        (plan->demotion_count != 0 && !plan->demotions) ||
        (plan->drop_count != 0 && !plan->drops) ||
        plan->demotion_count > cache->max_affected_entries_per_admission ||
        plan->drop_count > cache->max_affected_entries_per_admission ||
        plan->affected_count > cache->max_affected_entries_per_admission)
        return false;
    /* Validate the whole transaction without changing resident or bucket
     * state. Rollback must never traverse an unvalidated action index. */
    if (plan->materialized || cache->planned_bucket_map_active ||
        (plan->target == ECRD_TARGET_VICTIM && plan->demotion_count != 0))
        return false;
    size_t affected = plan->demotion_count;
    for (size_t i = 0; i < plan->demotion_count; ++i) {
        uint32_t index = plan->demotions[i];
        if (index >= cache->slot_capacity ||
            resident_state(&cache->residents[index]) != ECRD_MAIN ||
            resident_plan_mark(&cache->residents[index]) != 0)
            return false;
        for (size_t j = 0; j < i; ++j)
            if (plan->demotions[j] == index) return false;
    }
    for (size_t i = 0; i < plan->drop_count; ++i) {
        uint32_t index = plan->drops[i];
        if (index >= cache->slot_capacity) return false;
        const ecrd_resident_t *resident = &cache->residents[index];
        if ((resident_state(resident) != ECRD_MAIN &&
             resident_state(resident) != ECRD_VICTIM) ||
            resident_plan_mark(resident) != 0 ||
            resident->bucket_id >= cache->bucket_capacity ||
            (plan->target == ECRD_TARGET_VICTIM &&
             resident_state(resident) != ECRD_VICTIM))
            return false;
        for (size_t j = 0; j < i; ++j)
            if (plan->drops[j] == index) return false;
        if (!plan_has_demotion(plan, index)) affected++;
    }
    if (affected != plan->affected_count) return false;

    memset(cache->planned_bucket_ids, 0xFF,
           cache->planned_bucket_capacity *
               sizeof(*cache->planned_bucket_ids));
    cache->planned_bucket_map_active = true;
    for (size_t i = 0; i < plan->demotion_count; ++i) {
        uint32_t index = plan->demotions[i];
        resident_set_plan_mark(
            &cache->residents[index],
            resident_plan_mark(&cache->residents[index]) |
                ECRD_PLAN_DEMOTION);
#ifdef HT_ECRD_BENCH
        if ((cache->bench_planner_fault_mask &
             HT_ECRD_BENCH_FAULT_MATERIALIZE_AFTER_MARK) != 0)
            goto fail;
#endif
    }
    for (size_t i = 0; i < plan->drop_count; ++i) {
        uint32_t index = plan->drops[i];
        uint32_t existing_mark =
            resident_plan_mark(&cache->residents[index]);
        resident_set_plan_mark(
            &cache->residents[index],
            (uint8_t)(existing_mark | ECRD_PLAN_DROP));
        planned_bucket_add_drop(cache, cache->residents[index].bucket_id);
#ifdef HT_ECRD_BENCH
        if ((cache->bench_planner_fault_mask &
             HT_ECRD_BENCH_FAULT_MATERIALIZE_AFTER_MARK) != 0)
            goto fail;
#endif
    }
    plan->materialized = true;
    return true;

#ifdef HT_ECRD_BENCH
fail:
    plan->materialized = true;
    clear_plan_marks(cache, plan);
    plan->materialized = false;
    return false;
#endif
}

static ecrd_admission_outcome_t rejected_target_outcome(
    ecrd_admission_outcome_t main,
    ecrd_admission_outcome_t victim) {
    if (main == ECRD_ADMISSION_INTERNAL_ERROR ||
        victim == ECRD_ADMISSION_INTERNAL_ERROR)
        return ECRD_ADMISSION_INTERNAL_ERROR;
    if (main == ECRD_ADMISSION_REJECT_WORK_BOUND ||
        victim == ECRD_ADMISSION_REJECT_WORK_BOUND)
        return ECRD_ADMISSION_REJECT_WORK_BOUND;
    if (main == ECRD_ADMISSION_REJECT_FINAL_LOSS ||
        victim == ECRD_ADMISSION_REJECT_FINAL_LOSS)
        return ECRD_ADMISSION_REJECT_FINAL_LOSS;
    if (main == ECRD_ADMISSION_REJECT_MAIN_PROTECTION)
        return ECRD_ADMISSION_REJECT_MAIN_PROTECTION;
    return ECRD_ADMISSION_REJECT_NO_FEASIBLE_PLAN;
}

static ecrd_admission_outcome_t plan_admission(
    ht_ecrd_t *cache, size_t candidate_external,
    const ecrd_selection_t *candidate, admission_plan_t *selected) {
#ifdef HT_ECRD_BENCH
    if ((cache->bench_planner_fault_mask &
         (HT_ECRD_BENCH_FAULT_MAIN_PLANNER |
          HT_ECRD_BENCH_FAULT_VICTIM_PLANNER)) != 0) {
        *selected = (admission_plan_t){0};
        return ECRD_ADMISSION_INTERNAL_ERROR;
    }
#endif
    /* A free MAIN slot is globally optimal when no resident must leave.
     * Avoid scoring or walking resident candidates on this common path. */
    size_t external_budget = cache->max_bytes - cache->fixed_reserved_bytes;
    double candidate_rate = score_reduction_rate(candidate);
    if (candidate_rate > 0.0 &&
        cache->main_size < cache->main_capacity &&
        cache->main_size + cache->victim_size < cache->total_capacity &&
        candidate_external <= external_budget &&
        cache->live_external_bytes <= external_budget - candidate_external) {
        *selected = (admission_plan_t){
            .target = ECRD_TARGET_MAIN,
            .demotions = cache->planned_demotions,
            .drops = cache->planned_drops,
            .net_gain_rate = candidate_rate,
            .main_protection_gain_rate = candidate_rate,
        };
        return materialize_plan(cache, selected)
            ? ECRD_ADMISSION_OK : ECRD_ADMISSION_INTERNAL_ERROR;
    }
    admission_candidate_snapshot_t snapshot =
        collect_admission_candidates(cache, true);
    admission_plan_t main = {
        .target = ECRD_TARGET_MAIN,
        .demotions = cache->planned_demotions,
        .drops = cache->planned_drops,
    };
    ecrd_admission_outcome_t main_outcome = plan_candidate_to_main(
        candidate_external, candidate, &snapshot, &main);
    if (main_outcome == ECRD_ADMISSION_INTERNAL_ERROR) {
        *selected = (admission_plan_t){0};
        return ECRD_ADMISSION_INTERNAL_ERROR;
    }
    if (main_outcome == ECRD_ADMISSION_OK &&
        main.irreversible_loss_rate == 0.0) {
        cache->main_hand = snapshot.next_main_hand;
        *selected = main;
        if (materialize_plan(cache, selected)) return ECRD_ADMISSION_OK;
        cache->main_hand = snapshot.current_main_hand;
        return ECRD_ADMISSION_INTERNAL_ERROR;
    }

    admission_plan_t victim = {
        .target = ECRD_TARGET_VICTIM,
        .drops = cache->victim_planned_drops,
    };
    ecrd_admission_outcome_t victim_outcome = plan_candidate_to_victim(
        candidate_external, candidate, &snapshot, &victim);

    if (victim_outcome == ECRD_ADMISSION_INTERNAL_ERROR) {
        *selected = (admission_plan_t){0};
        return ECRD_ADMISSION_INTERNAL_ERROR;
    }

    /* Sampling rotation is an admission-attempt rule, not an incidental side
     * effect of evaluating either target. Faulted attempts commit no cursor. */
    cache->main_hand = snapshot.next_main_hand;

    bool choose_victim = victim_outcome == ECRD_ADMISSION_OK &&
        (main_outcome != ECRD_ADMISSION_OK ||
         victim_plan_preferred(&victim, &main));
    if (choose_victim) {
        if (main_outcome == ECRD_ADMISSION_OK) clear_plan_marks(cache, &main);
        *selected = victim;
        if (!materialize_plan(cache, selected)) {
            cache->main_hand = snapshot.current_main_hand;
            return ECRD_ADMISSION_INTERNAL_ERROR;
        }
        return ECRD_ADMISSION_OK;
    }
    if (main_outcome == ECRD_ADMISSION_OK) {
        *selected = main;
        if (materialize_plan(cache, selected)) return ECRD_ADMISSION_OK;
        cache->main_hand = snapshot.current_main_hand;
        return ECRD_ADMISSION_INTERNAL_ERROR;
    }
    *selected = (admission_plan_t){0};
    return rejected_target_outcome(main_outcome, victim_outcome);
}

#undef ECRD_REQUIRE_ADMISSION_VALID

static bool preflight_drop_mappings(ht_ecrd_t *cache,
                                    const admission_plan_t *plan,
                                    uint32_t candidate_bucket) {
    for (unsigned pass = 0; pass < 2; ++pass) {
        bool restart = false;
        for (size_t i = 0; i < plan->drop_count; ++i) {
            uint32_t bucket =
                cache->residents[plan->drops[i]].bucket_id;
            ecrd_bucket_t *owner = &cache->buckets[bucket];
            uint32_t planned = planned_bucket_drop_count(cache, bucket);
            if (bucket == candidate_bucket || planned != owner->live_count ||
                (owner->hash_flags & ECRD_BUCKET_UNMAPPED) != 0)
                continue;
            if (!remove_bucket_mapping(cache->index, bucket_hash(owner),
                                       bucket)) {
                if (pass != 0 || !rebuild_resident_directory(cache)) {
                    (void)rebuild_resident_directory(cache);
                    return false;
                }
                restart = true;
                break;
            }
            note_resident_directory_removal(cache);
            owner->hash_flags |= ECRD_BUCKET_UNMAPPED;
        }
        if (!restart) return true;
    }
    return false;
}

static ecrd_demand_evidence_t request_evidence(
    const ht_ecrd_request_t *request) {
    ecrd_demand_evidence_t evidence = {
        .observation_start_window =
            request->demand_observation_start_window,
        .event_mass = request->demand_event_mass,
    };
#ifdef HT_ECRD_TELEMETRY
    evidence.origin = request->history_origin;
#endif
    return evidence;
}

static ecrd_demand_evidence_t fresh_demand_evidence(
    const ht_ecrd_t *cache) {
    ecrd_demand_evidence_t evidence = {
        .observation_start_window = cache->demand_window,
        .event_mass = HT_ECRD_DEMAND_EVENT_UNIT,
    };
#ifdef HT_ECRD_TELEMETRY
    evidence.origin = HT_ECRD_HISTORY_UNRETAINED_MISS;
#endif
    return evidence;
}

static ecrd_demand_evidence_t current_request_evidence(
    const ht_ecrd_t *cache, const ht_ecrd_request_t *request) {
    ecrd_demand_evidence_t evidence = request_evidence(request);
    ecrd_math_current_evidence(
        request->demand_epoch, cache->demand_epoch,
        request->demand_event_mass,
        request->demand_observation_start_window,
        HT_ECRD_DEMAND_EVENT_UNIT, cache->demand_window,
        &evidence.event_mass, &evidence.observation_start_window);
#ifdef HT_ECRD_TELEMETRY
    if (request->demand_epoch != cache->demand_epoch)
        evidence.origin = HT_ECRD_HISTORY_UNRETAINED_MISS;
#endif
    return evidence;
}

static bool request_is_open(const ht_ecrd_request_t *request) {
    return request->kind == HT_ECRD_REQUEST_OPEN_ABSENT ||
        request->kind == HT_ECRD_REQUEST_OPEN_STALE;
}

static bool request_shape_valid(const ht_ecrd_request_t *request) {
    bool valid = request->request_epoch != 0 && request->demand_epoch != 0 &&
        request->request_sequence != 0 && request->demand_event_mass != 0 &&
        request->demand_event_mass <= ECRD_DEMAND_MASS_MASK;
#ifdef HT_ECRD_TELEMETRY
    valid = valid && request->history_origin <=
        HT_ECRD_HISTORY_GENERATION_RETIRE;
#endif
    return valid;
}

static bool request_storage_available(const ht_ecrd_request_t *request) {
    return request->kind == HT_ECRD_REQUEST_INVALID ||
        request->kind == HT_ECRD_REQUEST_CONSUMED;
}

static void consume_request(ht_ecrd_request_t *request) {
    memset(request, 0, sizeof(*request));
    request->kind = HT_ECRD_REQUEST_CONSUMED;
}

static bool restore_demand_history(ht_ecrd_t *cache, uint64_t hash,
                                   const ecrd_demand_evidence_t *evidence) {
    if (evidence->observation_start_window > cache->demand_window)
        return false;
#ifdef HT_ECRD_TELEMETRY
    ht_ecrd_history_origin_t origin = evidence->origin;
    if (origin == HT_ECRD_HISTORY_NONE)
        origin = HT_ECRD_HISTORY_UNRETAINED_MISS;
#endif
    if (history_remember(
        cache, hash, evidence->event_mass,
        evidence->observation_start_window
        ECRD_ORIGIN_ARGUMENT(origin)))
        return true;
    reset_demand_evidence_after_failure(cache);
    return false;
}

static bool restore_owned_demand_history(
    ht_ecrd_t *cache, uint64_t hash,
    const ecrd_demand_evidence_t *evidence, uint64_t evidence_epoch) {
    ecrd_demand_evidence_t current = evidence_epoch == cache->demand_epoch
        ? *evidence : fresh_demand_evidence(cache);
    return restore_demand_history(cache, hash, &current);
}

static bool restore_stale_request_demand(
    ht_ecrd_t *cache, const ht_ecrd_request_t *request) {
    if (request->demand_epoch != cache->demand_epoch ||
        request->demand_event_mass == 0 ||
        request->demand_event_mass > ECRD_DEMAND_MASS_MASK ||
        request->demand_observation_start_window > cache->demand_window)
        return true;
    service_directory_maintenance(cache);
    ecrd_demand_evidence_t evidence = request_evidence(request);
    return restore_demand_history(cache, request->key_hash, &evidence);
}

static bool merge_late_history(ht_ecrd_t *cache, uint64_t hash,
                               ecrd_demand_evidence_t *evidence) {
    uint32_t index = lookup_history(cache, hash, NULL);
    if (index == ECRD_NONE) return true;
    uint32_t late_mass;
    uint64_t start;
#ifdef HT_ECRD_TELEMETRY
    ht_ecrd_history_origin_t origin =
        (ht_ecrd_history_origin_t)cache->history_origins[index];
#endif
    ecrd_history_take_result_t result = history_take(
        cache, hash, &late_mass, &start
        ECRD_HISTORY_TAKE_ARGUMENTS(&origin, false));
    if (result == ECRD_HISTORY_ERROR) return false;
    if (result == ECRD_HISTORY_NOT_FOUND) return true;
    merge_evidence(&evidence->event_mass,
                   &evidence->observation_start_window,
                   late_mass, start, cache->demand_window,
                   ECRD_DEMAND_MASS_MASK);
#ifdef HT_ECRD_TELEMETRY
    evidence->origin = origin;
#endif
    return true;
}

#ifdef HT_ECRD_TELEMETRY
static ht_ecrd_history_origin_t rejection_history_origin(
    ecrd_admission_outcome_t outcome) {
    switch (outcome) {
    case ECRD_ADMISSION_REJECT_MAIN_PROTECTION:
        return HT_ECRD_HISTORY_MAIN_PROTECTION_REJECT;
    case ECRD_ADMISSION_REJECT_FINAL_LOSS:
        return HT_ECRD_HISTORY_FINAL_LOSS_REJECT;
    case ECRD_ADMISSION_REJECT_WORK_BOUND:
        return HT_ECRD_HISTORY_WORK_BOUND_REJECT;
    case ECRD_ADMISSION_REJECT_NO_FEASIBLE_PLAN:
        return HT_ECRD_HISTORY_NO_FEASIBLE_PLAN_REJECT;
    default:
        return HT_ECRD_HISTORY_NONE;
    }
}
#endif

static ht_ecrd_put_result_t rejection_put_result(
    ecrd_admission_outcome_t outcome) {
    switch (outcome) {
    case ECRD_ADMISSION_REJECT_MAIN_PROTECTION:
        return HT_ECRD_PUT_REJECTED_MAIN_PROTECTION;
    case ECRD_ADMISSION_REJECT_FINAL_LOSS:
        return HT_ECRD_PUT_REJECTED_FINAL_LOSS;
    case ECRD_ADMISSION_REJECT_WORK_BOUND:
        return HT_ECRD_PUT_REJECTED_WORK_BOUND;
    case ECRD_ADMISSION_REJECT_NO_FEASIBLE_PLAN:
        return HT_ECRD_PUT_REJECTED_NO_FEASIBLE_PLAN;
    default:
        return HT_ECRD_PUT_INTERNAL_ERROR;
    }
}

static void note_admission_rejection(ht_ecrd_t *cache,
                                     ecrd_admission_outcome_t outcome) {
    ECRD_TELEMETRY_ADD(cache, admission_rejections, 1);
    if (outcome == ECRD_ADMISSION_REJECT_MAIN_PROTECTION)
        ECRD_TELEMETRY_ADD(cache, main_protection_rejections, 1);
    else if (outcome == ECRD_ADMISSION_REJECT_FINAL_LOSS)
        ECRD_TELEMETRY_ADD(cache, final_loss_rejections, 1);
    else if (outcome == ECRD_ADMISSION_REJECT_WORK_BOUND)
        ECRD_TELEMETRY_ADD(cache, work_bound_rejections, 1);
    else if (outcome == ECRD_ADMISSION_REJECT_NO_FEASIBLE_PLAN)
        ECRD_TELEMETRY_ADD(cache, no_feasible_plan_rejections, 1);
}

static bool stage_candidate_data(ht_ecrd_t *cache,
                                 uint64_t hash,
                                 const ecrd_demand_evidence_t *evidence,
                                 const void *entry, size_t entry_size,
                                 const ht_ecrd_value_t *value,
                                 uint32_t *staged_index) {
#ifdef HT_ECRD_BENCH
    if ((cache->bench_planner_fault_mask &
         HT_ECRD_BENCH_FAULT_STAGE_CANDIDATE) != 0)
        return false;
#endif
    if (cache->resident_free_head == ECRD_NONE) {
#ifdef HT_ECRD_DEBUG
        abort();
#else
        return false;
#endif
    }
    uint32_t slot = cache->resident_free_head;
    cache->resident_free_head = cache->residents[slot].next;
    clear_resident_slot(cache, slot);
    memcpy(entry_at(cache, slot), entry, entry_size);
    cache->residents[slot].hash = hash;
    cache->residents[slot].external_bytes = value->external_bytes;
    cache->residents[slot].estimated_cost_reduction_ns =
        value->estimated_cost_reduction_ns;
    cache->residents[slot].observation_start_window =
        evidence->observation_start_window;
    resident_set_event_mass(&cache->residents[slot],
                               evidence->event_mass);
    *staged_index = slot;
    return true;
}

static void release_staged_candidate(ht_ecrd_t *cache,
                                     uint32_t staged_index) {
    clear_resident_slot(cache, staged_index);
    cache->residents[staged_index].next = cache->resident_free_head;
    cache->resident_free_head = staged_index;
}

static bool prepare_admission_commit(ht_ecrd_t *cache,
                                     uint32_t staged_index,
                                     uint32_t bucket) {
    uint64_t indexed_hash = directory_hash(
        cache->residents[staged_index].hash);
    if (bucket == ECRD_NONE &&
        !create_bucket(cache->index, cache->buckets,
                       &cache->bucket_free_head, indexed_hash, &bucket)) {
        if (!rebuild_resident_directory(cache)) {
            reset_residents_after_failure(cache);
            return false;
        }
        bucket = lookup_bucket(cache->index, cache->buckets,
                               cache->bucket_capacity, indexed_hash);
        if (bucket == ECRD_NONE &&
            !create_bucket(cache->index, cache->buckets,
                           &cache->bucket_free_head, indexed_hash, &bucket)) {
            if (!rebuild_resident_directory(cache)) {
                reset_residents_after_failure(cache);
                return false;
            }
            release_staged_candidate(cache, staged_index);
            return false;
        }
    }
    resident_hash_link(cache, bucket, staged_index);
    return true;
}

static bool finish_admission_commit(ht_ecrd_t *cache,
                                    const admission_plan_t *plan,
                                    uint32_t staged_index) {
    /* Read demotion/drop marks before finalizing any drop: finalization clears
     * the resident slot, including its plan bits. */
    for (size_t i = 0; i < plan->demotion_count; ++i) {
        uint32_t demotion = plan->demotions[i];
        if ((resident_plan_mark(&cache->residents[demotion]) &
             ECRD_PLAN_DROP) == 0)
            demote_to_victim(cache, demotion);
    }
    bool demand_reset_needed = false;
    for (size_t i = 0; i < plan->drop_count; ++i) {
        uint32_t drop = plan->drops[i];
        if (!resident_hash_unlink(cache, drop)) {
            reset_residents_after_failure(cache);
            return false;
        }
        bool was_main = resident_state(&cache->residents[drop]) == ECRD_MAIN;
#ifdef HT_ECRD_TELEMETRY
        if (!was_main && resident_rescue_pending(&cache->residents[drop]))
            ECRD_TELEMETRY_ADD(cache, pending_rescue_final_drops, 1);
#endif
        if (was_main) ECRD_TELEMETRY_ADD(cache, direct_main_drops, 1);
        else ECRD_TELEMETRY_ADD(cache, victim_final_drops, 1);
        ECRD_TELEMETRY_ADD(cache, admission_final_drops, 1);
        bool history_preserved = finalize_unindexed_resident(
            cache, drop, HT_ECRD_REMOVE_EVICT, !demand_reset_needed
            ECRD_ORIGIN_ARGUMENT(
                was_main ? HT_ECRD_HISTORY_MAIN_DROP
                         : HT_ECRD_HISTORY_VICTIM_DROP));
        if (!history_preserved) demand_reset_needed = true;
    }
    cache->live_external_bytes += cache->residents[staged_index].external_bytes;
    ECRD_TELEMETRY_ADD(cache, insertions, 1);
    if (plan->target == ECRD_TARGET_MAIN) {
        resident_set_state(&cache->residents[staged_index], ECRD_MAIN);
        cache->main_size++;
        main_link_head(cache, staged_index);
    } else {
        resident_set_state(&cache->residents[staged_index], ECRD_VICTIM);
        resident_set_victim_renewed(&cache->residents[staged_index], false);
        resident_set_rescue_pending(&cache->residents[staged_index], false);
        cache->victim_size++;
        cache->victim_external_bytes +=
            cache->residents[staged_index].external_bytes;
        victim_link_head(cache, staged_index);
#ifdef HT_ECRD_TELEMETRY
        cache->resident_telemetry_flags[staged_index] = 1;
#endif
        ECRD_TELEMETRY_ADD(cache, victim_target_admissions, 1);
    }
    clear_plan_marks(cache, plan);
    fill_main_from_victim(cache);
    if (demand_reset_needed) {
        reset_demand_evidence_after_failure(cache);
        ECRD_TELEMETRY_ADD(cache, internal_errors, 1);
    }
    return true;
}

static ht_ecrd_t *ecrd_create_internal(
    const ht_ecrd_config_t *config, uint32_t disabled_features,
    uint32_t rescue_policy, uint32_t generation_demand_policy,
    uint32_t planner_fault_mask) {
    if (!config || config->capacity == 0 || config->entry_size == 0 ||
        config->max_bytes == 0 || !config->hash_fn ||
        config->capacity > HT_ECRD_MAX_CAPACITY)
        return NULL;

    uint32_t steps = config->eviction_sample_steps
        ? config->eviction_sample_steps : ECRD_DEFAULT_SAMPLE_STEPS;
    uint32_t scores = config->eviction_sample_scores
        ? config->eviction_sample_scores : ECRD_DEFAULT_SAMPLE_SCORES;
    uint32_t batches = config->max_selection_batches
        ? config->max_selection_batches : ECRD_DEFAULT_SELECTION_BATCHES;
    uint32_t max_affected_entries =
        config->max_affected_entries_per_admission
            ? config->max_affected_entries_per_admission
            : ECRD_DEFAULT_AFFECTED_ENTRIES;
    if (steps == 0 || scores == 0 || batches == 0 ||
        max_affected_entries == 0)
        return NULL;
    size_t history_capacity = config->capacity / 2 +
        (config->capacity & 1U);
    size_t desired_victim = config->capacity / ECRD_VICTIM_ENTRY_DIVISOR +
        (config->capacity % ECRD_VICTIM_ENTRY_DIVISOR != 0);
#ifdef HT_ECRD_BENCH
    if ((disabled_features & HT_ECRD_BENCH_DISABLE_VICTIM) != 0)
        desired_victim = 0;
#else
    (void)disabled_features;
    (void)rescue_policy;
    (void)generation_demand_policy;
    (void)planner_fault_mask;
#endif
    if (desired_victim >= config->capacity)
        desired_victim = config->capacity - 1;
    size_t main_capacity = config->capacity - desired_victim;
    uint64_t selection_step_limit = (uint64_t)steps * batches;
    uint64_t selection_score_limit = (uint64_t)scores * batches;
    size_t selection_capacity;
    uint32_t chosen_max_affected_entries;
    if (!ecrd_math_planning_limits(
            main_capacity, config->capacity, selection_step_limit,
            selection_score_limit, max_affected_entries,
            HT_ECRD_MAX_SELECTION_CANDIDATES,
            HT_ECRD_MAX_AFFECTED_ENTRIES_PER_ADMISSION,
            &selection_capacity, &chosen_max_affected_entries))
        return NULL;
    ecrd_layout_t chosen_layout;
    if (!layout_for(main_capacity, desired_victim, history_capacity,
                    config->entry_size, chosen_max_affected_entries,
                    selection_capacity, &chosen_layout) ||
        chosen_layout.fixed_bytes > config->max_bytes)
        return NULL;

    ht_ecrd_t *cache = calloc(1, sizeof(*cache));
    if (!cache) return NULL;
    cache->main_capacity = main_capacity;
    cache->victim_capacity = desired_victim;
    cache->total_capacity = config->capacity;
    cache->slot_capacity = cache->total_capacity + 1;
    cache->history_capacity = history_capacity;
    cache->bucket_capacity = chosen_layout.bucket_capacity;
    cache->history_bucket_capacity = chosen_layout.history_bucket_capacity;
    cache->entry_size = config->entry_size;
    cache->max_bytes = config->max_bytes;
    cache->hash_fn = config->hash_fn;
    cache->eq_fn = config->eq_fn;
    cache->dispose_fn = config->dispose_fn;
    cache->user_ctx = config->user_ctx;
    cache->eviction_sample_steps = steps;
    cache->eviction_sample_scores = scores;
    cache->max_selection_batches = batches;
    cache->max_affected_entries_per_admission =
        chosen_max_affected_entries;
    cache->selection_capacity = selection_capacity;
    cache->planned_bucket_capacity =
        chosen_layout.planned_bucket_capacity;
    cache->demand_exposure_window_requests =
        config->demand_exposure_window_requests
            ? config->demand_exposure_window_requests : config->capacity;
#ifdef HT_ECRD_BENCH
    cache->bench_disabled_features = disabled_features;
    cache->bench_rescue_policy =
        (ht_ecrd_bench_rescue_policy_t)rescue_policy;
    cache->bench_generation_demand_policy =
        (ht_ecrd_bench_generation_demand_policy_t)
            generation_demand_policy;
    cache->bench_planner_fault_mask = planner_fault_mask;
#endif
    cache->request_epoch = 1;
    cache->demand_epoch = 1;
    cache->main_head = cache->main_tail = cache->main_hand = ECRD_NONE;
    cache->victim_head = cache->victim_tail = ECRD_NONE;
    cache->history_head = cache->history_tail = ECRD_NONE;
    for (size_t i = 0; i < ECRD_RESCUE_QUEUE_CAPACITY; ++i)
        cache->rescue_queue[i] = ECRD_NONE;

    cache->block_allocation = malloc(chosen_layout.allocation_bytes);
    if (!cache->block_allocation) { free(cache); return NULL; }
    uintptr_t raw_block = (uintptr_t)cache->block_allocation;
    cache->block = (uint8_t *)((raw_block + ECRD_BLOCK_ALIGNMENT - 1) &
                               ~(uintptr_t)(ECRD_BLOCK_ALIGNMENT - 1));
#if defined(HT_ECRD_TELEMETRY) || defined(HT_ECRD_DEBUG)
    cache->block_allocation_bytes = chosen_layout.allocation_bytes;
#endif
    size_t offset = 0, region;
#define REGION(field, count, type)                                              \
    do {                                                                        \
        size_t region_bytes;                                                     \
        if (!checked_mul((count), sizeof(type), &region_bytes) ||               \
            !append_region(&offset, _Alignof(type), region_bytes, &region))     \
            goto create_fail;                                                    \
        cache->field = (type *)(cache->block + region);                         \
    } while (0)
    {
        size_t entry_bytes;
        if (!checked_mul(cache->slot_capacity, cache->entry_size,
                         &entry_bytes) ||
            !append_region(&offset, _Alignof(max_align_t), entry_bytes,
                           &region))
            goto create_fail;
        cache->entries = cache->block + region;
    }
    {
        size_t resident_bytes;
        if (!checked_mul(cache->slot_capacity, sizeof(ecrd_resident_t),
                         &resident_bytes) ||
            !append_region(&offset, ECRD_BLOCK_ALIGNMENT, resident_bytes,
                           &region))
            goto create_fail;
        cache->residents = (ecrd_resident_t *)(cache->block + region);
    }
    REGION(planned_demotions, cache->max_affected_entries_per_admission,
           uint32_t);
    REGION(planned_drops, cache->max_affected_entries_per_admission,
           uint32_t);
    REGION(victim_planned_drops, cache->max_affected_entries_per_admission,
           uint32_t);
    size_t victim_selection_capacity;
    if (!checked_mul((size_t)cache->max_affected_entries_per_admission, 2,
                     &victim_selection_capacity) ||
        !checked_add(victim_selection_capacity,
                     ECRD_RESCUE_QUEUE_CAPACITY,
                     &victim_selection_capacity))
        goto create_fail;
    REGION(victim_selection_scratch, victim_selection_capacity,
           ecrd_selection_t);
    REGION(planned_bucket_ids, cache->planned_bucket_capacity, uint32_t);
    REGION(planned_bucket_drop_counts, cache->planned_bucket_capacity,
           uint32_t);
    REGION(selection_scratch, cache->selection_capacity, ecrd_selection_t);
    REGION(buckets, cache->bucket_capacity, ecrd_bucket_t);
    REGION(history, cache->history_capacity, ecrd_history_t);
    REGION(history_buckets, cache->history_bucket_capacity, ecrd_bucket_t);
    REGION(generation_heap, cache->history_capacity, uint32_t);
#undef REGION
    if (offset != chosen_layout.block_bytes) goto create_fail;
#ifdef HT_ECRD_TELEMETRY
    cache->history_origins = calloc(cache->history_capacity, sizeof(uint8_t));
    cache->resident_telemetry_flags =
        calloc(cache->slot_capacity, sizeof(uint8_t));
    if (!cache->history_origins || !cache->resident_telemetry_flags)
        goto create_fail;
#endif
    for (size_t i = 0; i < cache->slot_capacity; ++i) {
        cache->residents[i] = (ecrd_resident_t){
            .prev = ECRD_NONE,
            .next = i + 1 < cache->slot_capacity
                ? (uint32_t)(i + 1) : ECRD_NONE,
            .bucket_id = ECRD_NONE,
            .hash_prev = ECRD_NONE,
            .hash_next = ECRD_NONE,
        };
    }
    cache->resident_free_head = 0;
    for (size_t i = 0; i < cache->history_capacity; ++i) {
        cache->history[i] = (ecrd_history_t){
            .prev = ECRD_NONE,
            .next = i + 1 < cache->history_capacity
                ? (uint32_t)(i + 1) : ECRD_NONE,
            .bucket_id = ECRD_NONE,
            .hash_prev = ECRD_NONE,
            .hash_next = ECRD_NONE,
        };
    }
    cache->history_free_head = 0;
    cache->bucket_free_head = 0;
    for (size_t i = 0; i < cache->bucket_capacity; ++i) {
        cache->buckets[i] = (ecrd_bucket_t){
            .head_or_next_free = i + 1 < cache->bucket_capacity
                ? (uint32_t)(i + 1) : ECRD_NONE,
        };
    }
    cache->history_bucket_free_head = 0;
    for (size_t i = 0; i < cache->history_bucket_capacity; ++i) {
        cache->history_buckets[i] = (ecrd_bucket_t){
            .head_or_next_free = i + 1 < cache->history_bucket_capacity
                ? (uint32_t)(i + 1) : ECRD_NONE,
        };
    }

    ht_config_t resident_config = {
        .initial_capacity = chosen_layout.resident_index_capacity,
        .max_load_factor = 0.85, .min_load_factor = 0,
        .max_probe_dist = UINT16_MAX,
    };
    ht_config_t history_config = resident_config;
    history_config.initial_capacity = chosen_layout.history_index_capacity;
    cache->index = ht_bare_create(&resident_config, NULL);
    cache->history_index = ht_bare_create(&history_config, NULL);
    if (!cache->index || !cache->history_index) goto create_fail;
    cache->fixed_reserved_bytes = chosen_layout.fixed_bytes;
    size_t external_budget = cache->max_bytes - cache->fixed_reserved_bytes;
    cache->victim_external_byte_target =
        external_budget / ECRD_VICTIM_BYTE_DIVISOR +
        (external_budget % ECRD_VICTIM_BYTE_DIVISOR != 0);
    return cache;

create_fail:
    ht_bare_destroy(cache->history_index);
    ht_bare_destroy(cache->index);
#ifdef HT_ECRD_TELEMETRY
    free(cache->resident_telemetry_flags);
    free(cache->history_origins);
#endif
    free(cache->block_allocation);
    free(cache);
    return NULL;
}

ht_ecrd_t *ht_ecrd_create(const ht_ecrd_config_t *config) {
    return ecrd_create_internal(config, 0, 0, 0, 0);
}

#ifdef HT_ECRD_BENCH
ht_ecrd_t *ht_ecrd_create_bench(
    const ht_ecrd_config_t *config,
    const ht_ecrd_bench_options_t *options) {
    ht_ecrd_bench_options_t defaults = {0};
    if (!options) options = &defaults;
    uint32_t known = HT_ECRD_BENCH_DISABLE_VICTIM |
        HT_ECRD_BENCH_DISABLE_HISTORY |
        HT_ECRD_BENCH_DISABLE_VICTIM_TARGET;
    const uint32_t known_faults = HT_ECRD_BENCH_FAULT_MAIN_PLANNER |
        HT_ECRD_BENCH_FAULT_VICTIM_PLANNER |
        HT_ECRD_BENCH_FAULT_MATERIALIZE_VALIDATE |
        HT_ECRD_BENCH_FAULT_MATERIALIZE_AFTER_MARK |
        HT_ECRD_BENCH_FAULT_HISTORY_TAKE_REMOVE |
        HT_ECRD_BENCH_FAULT_HISTORY_REMEMBER |
        HT_ECRD_BENCH_FAULT_STAGE_CANDIDATE;
    if ((options->disabled_features & ~known) != 0 ||
        options->rescue_policy >
            HT_ECRD_BENCH_RESCUE_GUARANTEED_ONCE ||
        options->generation_demand_policy >
            HT_ECRD_BENCH_GENERATION_RESET_DEMAND ||
        (options->planner_fault_mask & ~known_faults) != 0)
        return NULL;
    return ecrd_create_internal(
        config, options->disabled_features,
        (uint32_t)options->rescue_policy,
        (uint32_t)options->generation_demand_policy,
        options->planner_fault_mask);
}

bool ht_ecrd_bench_set_planner_faults(ht_ecrd_t *cache,
                                      uint32_t planner_fault_mask) {
    uint32_t known = HT_ECRD_BENCH_FAULT_MAIN_PLANNER |
        HT_ECRD_BENCH_FAULT_VICTIM_PLANNER |
        HT_ECRD_BENCH_FAULT_MATERIALIZE_VALIDATE |
        HT_ECRD_BENCH_FAULT_MATERIALIZE_AFTER_MARK |
        HT_ECRD_BENCH_FAULT_HISTORY_TAKE_REMOVE |
        HT_ECRD_BENCH_FAULT_HISTORY_REMEMBER |
        HT_ECRD_BENCH_FAULT_STAGE_CANDIDATE;
    if (!cache || (planner_fault_mask & ~known) != 0) return false;
    reject_callback_reentry(cache);
    cache->bench_planner_fault_mask = planner_fault_mask;
    return true;
}

#endif

static void reset_residents(ht_ecrd_t *cache,
                            ht_ecrd_remove_reason_t reason) {
    if (cache->dispose_fn) {
        for (uint32_t index = cache->main_head; index != ECRD_NONE;
             index = cache->residents[index].next)
            call_dispose(cache, index, reason);
        for (uint32_t index = cache->victim_head; index != ECRD_NONE;
             index = cache->residents[index].next)
            call_dispose(cache, index, reason);
    }
    ht_bare_clear(cache->index);
    cache->main_head = cache->main_tail = cache->main_hand = ECRD_NONE;
    cache->victim_head = cache->victim_tail = ECRD_NONE;
    cache->rescue_queue_head = 0;
    cache->rescue_queue_count = 0;
    for (size_t i = 0; i < ECRD_RESCUE_QUEUE_CAPACITY; ++i)
        cache->rescue_queue[i] = ECRD_NONE;
    cache->planned_bucket_map_active = false;
    cache->main_size = cache->victim_size = 0;
    cache->live_external_bytes = 0;
    cache->victim_external_bytes = 0;
    cache->resident_removals_since_maintenance = 0;
    cache->resident_maintenance_pending = false;
    for (size_t i = 0; i < cache->slot_capacity; ++i) {
        cache->residents[i] = (ecrd_resident_t){
            .prev = ECRD_NONE,
            .next = i + 1 < cache->slot_capacity
                ? (uint32_t)(i + 1) : ECRD_NONE,
            .bucket_id = ECRD_NONE,
            .hash_prev = ECRD_NONE,
            .hash_next = ECRD_NONE,
        };
    }
    cache->resident_free_head = 0;
    cache->bucket_free_head = 0;
    for (size_t i = 0; i < cache->bucket_capacity; ++i) {
        cache->buckets[i] = (ecrd_bucket_t){
            .head_or_next_free = i + 1 < cache->bucket_capacity
                ? (uint32_t)(i + 1) : ECRD_NONE,
        };
    }
}

static void reset_residents_after_failure(ht_ecrd_t *cache) {
    ECRD_TELEMETRY_ADD(cache, internal_errors, 1);
    advance_request_epoch(cache);
    reset_residents(cache, HT_ECRD_REMOVE_INTERNAL_RESET);
    reset_demand_evidence_after_failure(cache);
}

static void retire_residents(ht_ecrd_t *cache,
                             ht_ecrd_remove_reason_t reason) {
    if (directory_is_dense(cache->index)) {
        reset_residents(cache, reason);
        return;
    }
    while (cache->main_head != ECRD_NONE) {
        uint32_t index = cache->main_head;
        if (!resident_hash_unlink(cache, index)) {
            reset_residents_after_failure(cache);
            return;
        }
        finalize_unindexed_resident(
            cache, index, reason, false
            ECRD_ORIGIN_ARGUMENT(HT_ECRD_HISTORY_NONE));
    }
    while (cache->victim_head != ECRD_NONE) {
        uint32_t index = cache->victim_head;
        if (!resident_hash_unlink(cache, index)) {
            reset_residents_after_failure(cache);
            return;
        }
        finalize_unindexed_resident(
            cache, index, reason, false
            ECRD_ORIGIN_ARGUMENT(HT_ECRD_HISTORY_NONE));
    }
    if (cache->index->tombstone_cnt >=
        directory_maintenance_threshold(cache->index)) {
        ht_bare_clear(cache->index);
        cache->resident_removals_since_maintenance = 0;
        cache->resident_maintenance_pending = false;
    }
}

static bool retire_history(ht_ecrd_t *cache) {
    if (directory_is_dense(cache->history_index)) {
        history_clear(cache);
        return true;
    }
    while (cache->history_head != ECRD_NONE) {
        if (!history_remove_slot(cache, cache->history_head)) {
            if (cache->history_size != 0) history_clear(cache);
            return false;
        }
    }
    if (cache->history_index->tombstone_cnt >=
        directory_maintenance_threshold(cache->history_index)) {
        ht_bare_clear(cache->history_index);
        cache->history_removals_since_maintenance = 0;
        cache->history_maintenance_pending = false;
    }
    return true;
}

static int generation_demand_compare(
    const ht_ecrd_t *cache,
    const generation_demand_candidate_t *left,
    const generation_demand_candidate_t *right) {
    uint64_t left_mass = ecrd_math_common_decay_mass(
        left->event_mass, cache->demand_window,
        left->observation_start_window,
        ECRD_COMMON_DECAY_HALF_LIFE_WINDOWS);
    uint64_t right_mass = ecrd_math_common_decay_mass(
        right->event_mass, cache->demand_window,
        right->observation_start_window,
        ECRD_COMMON_DECAY_HALF_LIFE_WINDOWS);
    if (left_mass != right_mass)
        return left_mass > right_mass ? -1 : 1;
    return left->hash < right->hash ? -1 : left->hash > right->hash;
}

static generation_demand_candidate_t generation_history_candidate(
    const ht_ecrd_t *cache, uint32_t index) {
    const ecrd_history_t *history = &cache->history[index];
    return (generation_demand_candidate_t){
        .hash = history->hash,
        .observation_start_window = history->observation_start_window,
        .event_mass = history->event_mass,
#ifdef HT_ECRD_TELEMETRY
        .origin = (ht_ecrd_history_origin_t)cache->history_origins[index],
#endif
    };
}

static generation_demand_candidate_t generation_resident_candidate(
    ht_ecrd_t *cache, uint32_t index) {
    ecrd_resident_t *resident = &cache->residents[index];
    uint32_t mass = resident_event_mass(resident);
    uint64_t start = resident->observation_start_window;
    align_history_evidence(&mass, &start,
                             cache->demand_window);
    return (generation_demand_candidate_t){
        .hash = resident->hash,
        .observation_start_window = start,
        .event_mass = mass,
#ifdef HT_ECRD_TELEMETRY
        .origin = HT_ECRD_HISTORY_GENERATION_RETIRE,
#endif
    };
}

static bool generation_heap_index_weaker(const ht_ecrd_t *cache,
                                         uint32_t left, uint32_t right) {
    generation_demand_candidate_t left_candidate =
        generation_history_candidate(cache, left);
    generation_demand_candidate_t right_candidate =
        generation_history_candidate(cache, right);
    return generation_demand_compare(cache,
        &left_candidate, &right_candidate) > 0;
}

static void generation_heap_sift_down(ht_ecrd_t *cache, size_t root,
                                      size_t count) {
    for (;;) {
        size_t child = root * 2 + 1;
        if (child >= count) return;
        size_t weaker = child;
        if (child + 1 < count && generation_heap_index_weaker(
                cache, cache->generation_heap[child + 1],
                cache->generation_heap[child]))
            weaker = child + 1;
        if (!generation_heap_index_weaker(
                cache, cache->generation_heap[weaker],
                cache->generation_heap[root]))
            return;
        uint32_t swap = cache->generation_heap[root];
        cache->generation_heap[root] = cache->generation_heap[weaker];
        cache->generation_heap[weaker] = swap;
        root = weaker;
    }
}

static void generation_heap_sift_up(ht_ecrd_t *cache, size_t child) {
    while (child != 0) {
        size_t parent = (child - 1) / 2;
        if (!generation_heap_index_weaker(
                cache, cache->generation_heap[child],
                cache->generation_heap[parent]))
            return;
        uint32_t swap = cache->generation_heap[parent];
        cache->generation_heap[parent] = cache->generation_heap[child];
        cache->generation_heap[child] = swap;
        child = parent;
    }
}

static void write_generation_history_candidate(
    ht_ecrd_t *cache, uint32_t index,
    const generation_demand_candidate_t *candidate) {
    cache->history[index].hash = candidate->hash;
    cache->history[index].observation_start_window =
        candidate->observation_start_window;
    cache->history[index].event_mass = candidate->event_mass;
#ifdef HT_ECRD_TELEMETRY
    cache->history_origins[index] = (uint8_t)candidate->origin;
#endif
}

static void retain_generation_candidate(
    ht_ecrd_t *cache, size_t *heap_count,
    const generation_demand_candidate_t *candidate) {
    if (candidate->event_mass == 0) return;
    if (*heap_count < cache->history_capacity) {
        uint32_t slot = cache->history_free_head;
        if (slot == ECRD_NONE) return;
        cache->history_free_head = cache->history[slot].next;
        write_generation_history_candidate(cache, slot, candidate);
        cache->generation_heap[*heap_count] = slot;
        generation_heap_sift_up(cache, *heap_count);
        (*heap_count)++;
        cache->history_size++;
        return;
    }
    generation_demand_candidate_t weakest =
        generation_history_candidate(cache, cache->generation_heap[0]);
    if (generation_demand_compare(cache, candidate, &weakest) >= 0) return;
    write_generation_history_candidate(
        cache, cache->generation_heap[0], candidate);
    generation_heap_sift_down(cache, 0, *heap_count);
}

static void sort_generation_heap_strongest_first(ht_ecrd_t *cache,
                                                  size_t count) {
    for (size_t i = count / 2; i != 0; --i)
        generation_heap_sift_down(cache, i - 1, count);
    for (size_t end = count; end > 1; --end) {
        uint32_t swap = cache->generation_heap[0];
        cache->generation_heap[0] = cache->generation_heap[end - 1];
        cache->generation_heap[end - 1] = swap;
        generation_heap_sift_down(cache, 0, end - 1);
    }
}

static bool rebuild_selected_generation_history(ht_ecrd_t *cache,
                                                size_t survivor_count) {
    const uint32_t survivor_mark = ECRD_NONE - 1U;
    for (size_t i = 0; i < survivor_count; ++i)
        cache->history[cache->generation_heap[i]].bucket_id = survivor_mark;

    cache->history_head = cache->history_tail = ECRD_NONE;
    cache->history_size = survivor_count;
    cache->history_free_head = ECRD_NONE;
    for (size_t i = cache->history_capacity; i-- != 0;) {
        ecrd_history_t *history = &cache->history[i];
        if (history->bucket_id == survivor_mark) {
            history->prev = history->next = ECRD_NONE;
            history->bucket_id = ECRD_NONE;
            history->hash_prev = history->hash_next = ECRD_NONE;
            continue;
        }
        *history = (ecrd_history_t){
            .prev = ECRD_NONE,
            .next = cache->history_free_head,
            .bucket_id = ECRD_NONE,
            .hash_prev = ECRD_NONE,
            .hash_next = ECRD_NONE,
        };
#ifdef HT_ECRD_TELEMETRY
        cache->history_origins[i] = HT_ECRD_HISTORY_NONE;
#endif
        cache->history_free_head = (uint32_t)i;
    }

    ht_bare_clear(cache->history_index);
    cache->history_bucket_free_head = 0;
    for (size_t i = 0; i < cache->history_bucket_capacity; ++i)
        cache->history_buckets[i] = (ecrd_bucket_t){
            .head_or_next_free = i + 1 < cache->history_bucket_capacity
                ? (uint32_t)(i + 1) : ECRD_NONE,
        };
    cache->history_removals_since_maintenance = 0;
    cache->history_maintenance_pending = false;

    for (size_t i = 0; i < survivor_count; ++i) {
        uint32_t slot = cache->generation_heap[i];
        ecrd_history_t *history = &cache->history[slot];
        history->prev = i == 0 ? ECRD_NONE : cache->generation_heap[i - 1];
        history->next = i + 1 == survivor_count
            ? ECRD_NONE : cache->generation_heap[i + 1];
        uint32_t bucket = lookup_bucket(
            cache->history_index, cache->history_buckets,
            cache->history_bucket_capacity, directory_hash(history->hash));
        if (bucket == ECRD_NONE && !create_bucket(
                cache->history_index, cache->history_buckets,
                &cache->history_bucket_free_head,
                directory_hash(history->hash), &bucket)) {
            history_clear(cache);
            return false;
        }
        history_hash_link(cache, bucket, slot);
    }
    if (survivor_count != 0) {
        cache->history_head = cache->generation_heap[0];
        cache->history_tail = cache->generation_heap[survivor_count - 1];
    }
    return true;
}

/* Survivor records live in the already charged history array.  The only
 * generation-ranking scratch is one uint32_t heap slot per history record. */
static bool rebuild_generation_demand_history(ht_ecrd_t *cache) {
#ifdef HT_ECRD_BENCH
    if ((cache->bench_disabled_features &
         HT_ECRD_BENCH_DISABLE_HISTORY) != 0) {
        history_clear(cache);
        return true;
    }
#endif
    if (cache->history_size + cache->main_size + cache->victim_size == 0) {
        history_clear(cache);
        return true;
    }

    /* Coalesce complete-hash identities across history and both resident
     * tiers before selecting survivors or reusing their history slots.
     * The temporary plan bit is safe because generation transition cannot
     * overlap an admission and retirement clears every resident slot. */
    for (unsigned tier = 0; tier < 2; ++tier) {
        uint32_t index = tier == 0 ? cache->main_head : cache->victim_head;
        for (; index != ECRD_NONE; index = cache->residents[index].next) {
            uint32_t history_index = lookup_history(
                cache, cache->residents[index].hash, NULL);
            if (history_index == ECRD_NONE) continue;
            uint32_t mass = cache->history[history_index].event_mass;
            uint64_t start =
                cache->history[history_index].observation_start_window;
            merge_evidence(&mass, &start,
                resident_event_mass(&cache->residents[index]),
                cache->residents[index].observation_start_window,
                cache->demand_window, ECRD_DEMAND_MASS_MASK);
            if (mass == 0) {
                if (!history_remove_slot(cache, history_index)) return false;
                continue;
            }
            cache->history[history_index].event_mass = mass;
            cache->history[history_index].observation_start_window = start;
#ifdef HT_ECRD_TELEMETRY
            cache->history_origins[history_index] =
                HT_ECRD_HISTORY_GENERATION_RETIRE;
#endif
            resident_set_plan_mark(&cache->residents[index],
                                   ECRD_PLAN_DEMOTION);
        }
    }

    size_t survivor_count = 0;
    for (uint32_t index = cache->history_head; index != ECRD_NONE;
         index = cache->history[index].next)
        cache->generation_heap[survivor_count++] = index;
    for (size_t i = survivor_count / 2; i != 0; --i)
        generation_heap_sift_down(cache, i - 1, survivor_count);

    for (unsigned tier = 0; tier < 2; ++tier) {
        uint32_t index = tier == 0 ? cache->main_head : cache->victim_head;
        for (; index != ECRD_NONE; index = cache->residents[index].next) {
            if (resident_plan_mark(&cache->residents[index]) != 0) continue;
            generation_demand_candidate_t candidate =
                generation_resident_candidate(cache, index);
            resident_set_plan_mark(&cache->residents[index],
                                   ECRD_PLAN_DEMOTION);
            uint32_t bucket = cache->residents[index].bucket_id;
            for (uint32_t peer = bucket_head(&cache->buckets[bucket]);
                 peer != ECRD_NONE; peer = cache->residents[peer].hash_next) {
                ecrd_resident_t *resident = &cache->residents[peer];
                if (resident->hash != candidate.hash ||
                    resident_plan_mark(resident) != 0)
                    continue;
                merge_evidence(&candidate.event_mass,
                               &candidate.observation_start_window,
                               resident_event_mass(resident),
                               resident->observation_start_window,
                               cache->demand_window, ECRD_DEMAND_MASS_MASK);
                resident_set_plan_mark(resident, ECRD_PLAN_DEMOTION);
            }
            retain_generation_candidate(cache, &survivor_count, &candidate);
        }
    }
    sort_generation_heap_strongest_first(cache, survivor_count);
    return rebuild_selected_generation_history(cache, survivor_count);
}

void ht_ecrd_clear(ht_ecrd_t *cache) {
    if (!cache) return;
    reject_callback_reentry(cache);
    advance_request_epoch(cache);
    advance_demand_epoch(cache);
    retire_residents(cache, HT_ECRD_REMOVE_CLEAR);
    if (!retire_history(cache))
        ECRD_TELEMETRY_ADD(cache, internal_errors, 1);
    cache->request_clock = 0;
    cache->demand_window = 0;
    cache->requests_in_window = 0;
    cache->generation_set = false;
}

void ht_ecrd_request_init(ht_ecrd_request_t *request) {
    if (!request) return;
    memset(request, 0, sizeof(*request));
}

void ht_ecrd_destroy(ht_ecrd_t *cache) {
    if (!cache) return;
    reject_callback_reentry(cache);
    if (cache->dispose_fn) {
        for (uint32_t index = cache->main_head; index != ECRD_NONE;
             index = cache->residents[index].next)
            call_dispose(cache, index, HT_ECRD_REMOVE_DESTROY);
        for (uint32_t index = cache->victim_head; index != ECRD_NONE;
             index = cache->residents[index].next)
            call_dispose(cache, index, HT_ECRD_REMOVE_DESTROY);
    }
    ht_bare_destroy(cache->history_index);
    ht_bare_destroy(cache->index);
#ifdef HT_ECRD_TELEMETRY
    free(cache->resident_telemetry_flags);
    free(cache->history_origins);
#endif
    free(cache->block_allocation);
    free(cache);
}

bool ht_ecrd_advance_generation(ht_ecrd_t *cache, uint64_t generation) {
    if (!cache) return false;
    reject_callback_reentry(cache);
    if (!cache->generation_set) {
        cache->generation = generation;
        cache->generation_set = true;
        return true;
    }
    if (cache->generation_set && generation < cache->generation) return false;
    if (cache->generation_set && generation == cache->generation) return true;
    advance_request_epoch(cache);
    size_t retired = cache->main_size + cache->victim_size;
#ifdef HT_ECRD_BENCH
    bool reset_demand = cache->bench_generation_demand_policy ==
        HT_ECRD_BENCH_GENERATION_RESET_DEMAND;
#else
    bool reset_demand = false;
#endif
    bool demand_carried = reset_demand
        ? true : rebuild_generation_demand_history(cache);
    retire_residents(cache, HT_ECRD_REMOVE_GENERATION);
    if (reset_demand) {
        advance_demand_epoch(cache);
        if (!retire_history(cache))
            ECRD_TELEMETRY_ADD(cache, internal_errors, 1);
        cache->demand_window = 0;
        cache->requests_in_window = 0;
    } else if (!demand_carried) {
        /* A partial carry would bias the next generation toward whichever
         * residents happened to be visited before the failure.  Payload
         * validity and request ownership must still advance, so discard the
         * incomplete demand model and begin a fresh exposure domain. */
        advance_demand_epoch(cache);
        if (!retire_history(cache))
            ECRD_TELEMETRY_ADD(cache, internal_errors, 1);
        cache->demand_window = 0;
        cache->requests_in_window = 0;
        ECRD_TELEMETRY_ADD(cache, internal_errors, 1);
    }
    cache->generation = generation;
    cache->generation_set = true;
    cache->request_clock = 0;
    if (retired != 0)
        ECRD_TELEMETRY_ADD(cache, generation_retirements, retired);
    return true;
}

void *ht_ecrd_get_if(ht_ecrd_t *cache, const void *key, size_t key_len,
                     uint64_t generation,
                     ht_ecrd_hit_status_fn status_fn, void *status_ctx,
                     ht_ecrd_request_t *request) {
    if (request && !request_storage_available(request)) return NULL;
    if (request) ht_ecrd_request_init(request);
    if (!cache || !key) return NULL;
    reject_callback_reentry(cache);
    if (!cache->generation_set) {
        cache->generation = generation;
        cache->generation_set = true;
    } else if (generation != cache->generation) {
        return NULL;
    }
    advance_request_clock(cache);
    uint64_t hash = call_hash(cache, key, key_len);
    uint32_t index = lookup_resident(cache, key, key_len, hash, NULL);
    if (index == ECRD_NONE) {
        ECRD_TELEMETRY_ADD(cache, misses, 1);
        if (request) {
            uint32_t mass = 0;
            uint64_t start = cache->demand_window;
#ifdef HT_ECRD_TELEMETRY
            ht_ecrd_history_origin_t origin = HT_ECRD_HISTORY_NONE;
#endif
            ecrd_history_take_result_t take = history_take(
                cache, hash, &mass, &start
                ECRD_HISTORY_TAKE_ARGUMENTS(&origin, true));
            if (take != ECRD_HISTORY_TAKEN) {
                if (take == ECRD_HISTORY_ERROR) {
                    reset_demand_evidence_after_failure(cache);
                    ECRD_TELEMETRY_ADD(cache, internal_errors, 1);
                }
                mass = 0;
                start = cache->demand_window;
#ifdef HT_ECRD_TELEMETRY
                origin = HT_ECRD_HISTORY_NONE;
#endif
            }
            record_request(&mass, &start, cache->demand_window,
                           ECRD_DEMAND_MASS_MASK);
            request->owner = cache;
            request->request_epoch = cache->request_epoch;
            request->demand_epoch = cache->demand_epoch;
            request->request_sequence = cache->request_clock;
            request->generation = generation;
            request->key_hash = hash;
            request->demand_observation_start_window = start;
            request->demand_event_mass = mass;
#ifdef HT_ECRD_TELEMETRY
            request->history_origin = origin;
#endif
            request->kind = HT_ECRD_REQUEST_OPEN_ABSENT;
        } else {
            history_note_unretained_request(cache, hash);
        }
        return NULL;
    }
    void *entry = entry_at(cache, index);
    ht_ecrd_hit_status_t status = call_hit_status(
        cache, status_fn, entry, status_ctx);
    if (status == HT_ECRD_HIT_INCOMPATIBLE_KEEP)
        return NULL;
    if (status == HT_ECRD_HIT_STALE_RETIRE) {
        ECRD_TELEMETRY_ADD(cache, misses, 1);
        ECRD_TELEMETRY_ADD(cache, stale_matches, 1);
        uint32_t mass = resident_event_mass(&cache->residents[index]);
        uint64_t start =
            cache->residents[index].observation_start_window;
        record_request(&mass, &start, cache->demand_window,
                       ECRD_DEMAND_MASS_MASK);
        bool retired = remove_resident(
            cache, index, HT_ECRD_REMOVE_STALE);
        if (!retired) {
            /* Catastrophic retirement recovery reset the demand epoch. The
             * triggering lookup is the only evidence owned by the new one. */
            mass = HT_ECRD_DEMAND_EVENT_UNIT;
            start = cache->demand_window;
        }
        fill_main_from_victim(cache);
        if (request) {
            request->owner = cache;
            request->request_epoch = cache->request_epoch;
            request->demand_epoch = cache->demand_epoch;
            request->request_sequence = cache->request_clock;
            request->generation = generation;
            request->key_hash = hash;
            request->demand_observation_start_window = start;
            request->demand_event_mass = mass;
#ifdef HT_ECRD_TELEMETRY
            request->history_origin = HT_ECRD_HISTORY_STALE_RETIRE;
#endif
            request->kind = HT_ECRD_REQUEST_OPEN_STALE;
        } else {
            if (!history_remember(
                cache, hash, mass, start
                ECRD_ORIGIN_ARGUMENT(HT_ECRD_HISTORY_STALE_RETIRE))) {
                reset_demand_evidence_after_failure(cache);
                ECRD_TELEMETRY_ADD(cache, internal_errors, 1);
            }
        }
        return NULL;
    }
    ECRD_TELEMETRY_ADD(cache, hits, 1);
#ifdef HT_ECRD_TELEMETRY
    /* This tracks the value of an admission lineage, not only the tier that
     * happened to satisfy a particular hit. */
    if (cache->resident_telemetry_flags[index] != 0)
        ECRD_TELEMETRY_ADD(cache, victim_target_lineage_hits, 1);
#endif
    uint32_t mass = resident_event_mass(&cache->residents[index]);
    record_request(&mass,
                   &cache->residents[index].observation_start_window,
                   cache->demand_window, ECRD_DEMAND_MASS_MASK);
    resident_set_event_mass(&cache->residents[index], mass);
    if (resident_state(&cache->residents[index]) == ECRD_MAIN) {
        ECRD_TELEMETRY_ADD(cache, main_hits, 1);
    } else {
        ECRD_TELEMETRY_ADD(cache, victim_hits, 1);
        note_victim_request(cache, index);
    }
    return entry;
}

void *ht_ecrd_get(ht_ecrd_t *cache, const void *key, size_t key_len,
                  uint64_t generation, ht_ecrd_request_t *request) {
    return ht_ecrd_get_if(cache, key, key_len, generation, NULL, NULL,
                          request);
}

bool ht_ecrd_put_result_is_admission_rejection(
    ht_ecrd_put_result_t result) {
    return result == HT_ECRD_PUT_REJECTED_MAIN_PROTECTION ||
        result == HT_ECRD_PUT_REJECTED_FINAL_LOSS ||
        result == HT_ECRD_PUT_REJECTED_WORK_BOUND ||
        result == HT_ECRD_PUT_REJECTED_NO_FEASIBLE_PLAN ||
        result == HT_ECRD_PUT_REJECTED_ZERO_VALUE ||
        result == HT_ECRD_PUT_TOO_LARGE;
}

bool ht_ecrd_abandon(ht_ecrd_t *cache, ht_ecrd_request_t *request) {
    if (cache) reject_callback_reentry(cache);
    if (!cache || !request || request->owner != cache ||
        !request_is_open(request) || !request_shape_valid(request))
        return false;
    if (request->demand_epoch == cache->demand_epoch &&
        request->demand_observation_start_window > cache->demand_window)
        return false;
    if (request->request_epoch != cache->request_epoch ||
        !cache->generation_set || request->generation != cache->generation) {
        if (!restore_stale_request_demand(cache, request))
            ECRD_TELEMETRY_ADD(cache, internal_errors, 1);
        consume_request(request);
        return true;
    }
    if (request->request_sequence > cache->request_clock)
        return false;
    service_directory_maintenance(cache);
    ecrd_demand_evidence_t evidence = current_request_evidence(
        cache, request);
#ifdef HT_ECRD_TELEMETRY
    if (evidence.origin == HT_ECRD_HISTORY_NONE)
        evidence.origin = HT_ECRD_HISTORY_UNRETAINED_MISS;
#endif
    if (!history_remember(
        cache, request->key_hash, evidence.event_mass,
        evidence.observation_start_window
        ECRD_ORIGIN_ARGUMENT(evidence.origin))) {
        reset_demand_evidence_after_failure(cache);
        ECRD_TELEMETRY_ADD(cache, internal_errors, 1);
    }
    consume_request(request);
    return true;
}

ht_ecrd_put_result_t ht_ecrd_put(ht_ecrd_t *cache,
                                 ht_ecrd_request_t *request,
                                 const void *entry, size_t entry_size,
                                 const ht_ecrd_value_t *value,
                                 void **stored_entry) {
    if (stored_entry) *stored_entry = NULL;
    if (cache) reject_callback_reentry(cache);
    if (!cache || !request || request->owner != cache ||
        !request_is_open(request) || !request_shape_valid(request))
        return HT_ECRD_PUT_INVALID;
    if (request->demand_epoch == cache->demand_epoch &&
        request->demand_observation_start_window > cache->demand_window)
        return HT_ECRD_PUT_INVALID;
    if (request->request_epoch != cache->request_epoch) {
        bool generation_changed = !cache->generation_set ||
            request->generation != cache->generation;
        bool restored = restore_stale_request_demand(cache, request);
        consume_request(request);
        if (!restored) {
            ECRD_TELEMETRY_ADD(cache, internal_errors, 1);
            return HT_ECRD_PUT_INTERNAL_ERROR;
        }
        return generation_changed ? HT_ECRD_PUT_STALE_GENERATION
                                  : HT_ECRD_PUT_STALE_REQUEST;
    }
    if (!cache->generation_set || request->generation != cache->generation) {
        bool restored = restore_stale_request_demand(cache, request);
        consume_request(request);
        if (!restored) {
            ECRD_TELEMETRY_ADD(cache, internal_errors, 1);
            return HT_ECRD_PUT_INTERNAL_ERROR;
        }
        return HT_ECRD_PUT_STALE_GENERATION;
    }
    if (!entry || !value || entry_size != cache->entry_size)
        return HT_ECRD_PUT_INVALID;
    if (request->request_sequence > cache->request_clock)
        return HT_ECRD_PUT_INVALID;
    uint64_t hash = call_hash(cache, entry, entry_size);
    if (hash != request->key_hash) return HT_ECRD_PUT_INVALID;
    service_directory_maintenance(cache);

    ecrd_demand_evidence_t evidence = current_request_evidence(
        cache, request);
    uint64_t evidence_epoch = cache->demand_epoch;
    if (!process_pending_rescue(cache)) {
        restore_owned_demand_history(
            cache, hash, &evidence, evidence_epoch);
        ECRD_TELEMETRY_ADD(cache, internal_errors, 1);
        consume_request(request);
        return HT_ECRD_PUT_INTERNAL_ERROR;
    }
    if (!merge_late_history(cache, hash, &evidence)) {
        reset_demand_evidence_after_failure(cache);
        evidence = fresh_demand_evidence(cache);
        evidence_epoch = cache->demand_epoch;
        ECRD_TELEMETRY_ADD(cache, internal_errors, 1);
    }
    uint32_t candidate_bucket;
    uint32_t existing = lookup_resident(cache, entry, entry_size, hash,
                                        &candidate_bucket);
    if (existing != ECRD_NONE) {
        uint32_t mass =
            resident_event_mass(&cache->residents[existing]);
        merge_evidence(&mass,
                       &cache->residents[existing]
                            .observation_start_window,
                       evidence.event_mass,
                       evidence.observation_start_window,
                       cache->demand_window, ECRD_DEMAND_MASS_MASK);
        resident_set_event_mass(&cache->residents[existing], mass);
        if (resident_state(&cache->residents[existing]) == ECRD_VICTIM)
            note_victim_request(cache, existing);
        if (stored_entry) *stored_entry = entry_at(cache, existing);
        consume_request(request);
        return HT_ECRD_PUT_EXISTS;
    }

    size_t external_budget =
        cache->max_bytes - cache->fixed_reserved_bytes;
    if (value->external_bytes > external_budget) {
        if (!history_remember(
            cache, hash, evidence.event_mass,
            evidence.observation_start_window
            ECRD_ORIGIN_ARGUMENT(HT_ECRD_HISTORY_TOO_LARGE))) {
            reset_demand_evidence_after_failure(cache);
            ECRD_TELEMETRY_ADD(cache, internal_errors, 1);
            consume_request(request);
            return HT_ECRD_PUT_INTERNAL_ERROR;
        }
        ECRD_TELEMETRY_ADD(cache, too_large_rejections, 1);
        ECRD_TELEMETRY_ADD(cache, bytes_rejected, value->external_bytes);
        consume_request(request);
        return HT_ECRD_PUT_TOO_LARGE;
    }
    if (value->estimated_cost_reduction_ns == 0) {
        if (!history_remember(
            cache, hash, evidence.event_mass,
            evidence.observation_start_window
            ECRD_ORIGIN_ARGUMENT(HT_ECRD_HISTORY_ZERO_VALUE_REJECT))) {
            reset_demand_evidence_after_failure(cache);
            ECRD_TELEMETRY_ADD(cache, internal_errors, 1);
            consume_request(request);
            return HT_ECRD_PUT_INTERNAL_ERROR;
        }
        ECRD_TELEMETRY_ADD(cache, admission_rejections, 1);
        ECRD_TELEMETRY_ADD(cache, zero_value_rejections, 1);
        ECRD_TELEMETRY_ADD(cache, bytes_rejected, value->external_bytes);
        consume_request(request);
        return HT_ECRD_PUT_REJECTED_ZERO_VALUE;
    }

    ecrd_selection_t candidate = score_estimate(
        cache, ECRD_NONE, value->estimated_cost_reduction_ns,
        evidence.event_mass, evidence.observation_start_window,
        value->external_bytes);
    admission_plan_t plan;
    ecrd_admission_outcome_t outcome = plan_admission(
        cache, value->external_bytes, &candidate, &plan);
#ifdef HT_ECRD_BENCH
    if (outcome == ECRD_ADMISSION_OK &&
        cache->bench_rescue_policy ==
            HT_ECRD_BENCH_RESCUE_GUARANTEED_ONCE) {
        uint32_t pending_drop = ECRD_NONE;
        for (size_t i = 0; i < plan.drop_count; ++i) {
            uint32_t drop = plan.drops[i];
            if (resident_rescue_pending(&cache->residents[drop])) {
                pending_drop = drop;
                break;
            }
        }
        if (pending_drop != ECRD_NONE) {
            clear_plan_marks(cache, &plan);
            rescue_queue_remove(cache, pending_drop);
            if (!process_rescue_index(cache, pending_drop)) {
                restore_owned_demand_history(
                    cache, hash, &evidence, evidence_epoch);
                ECRD_TELEMETRY_ADD(cache, internal_errors, 1);
                consume_request(request);
                return HT_ECRD_PUT_INTERNAL_ERROR;
            }
            outcome = plan_admission(
                cache, value->external_bytes, &candidate, &plan);
        }
    }
#endif
    if (outcome != ECRD_ADMISSION_OK) {
        if (outcome == ECRD_ADMISSION_INTERNAL_ERROR) {
            restore_owned_demand_history(
                cache, hash, &evidence, evidence_epoch);
            ECRD_TELEMETRY_ADD(cache, internal_errors, 1);
            consume_request(request);
            return HT_ECRD_PUT_INTERNAL_ERROR;
        }
        if (!history_remember(
            cache, hash, evidence.event_mass,
            evidence.observation_start_window
            ECRD_ORIGIN_ARGUMENT(rejection_history_origin(outcome)))) {
            reset_demand_evidence_after_failure(cache);
            ECRD_TELEMETRY_ADD(cache, internal_errors, 1);
            consume_request(request);
            return HT_ECRD_PUT_INTERNAL_ERROR;
        }
        note_admission_rejection(cache, outcome);
        ECRD_TELEMETRY_ADD(cache, bytes_rejected, value->external_bytes);
        consume_request(request);
        return rejection_put_result(outcome);
    }
    if (!preflight_drop_mappings(cache, &plan, candidate_bucket)) {
        clear_plan_marks(cache, &plan);
        if (!rebuild_resident_directory(cache))
            reset_residents_after_failure(cache);
        restore_owned_demand_history(
            cache, hash, &evidence, evidence_epoch);
        if (request->request_epoch == cache->request_epoch)
            ECRD_TELEMETRY_ADD(cache, internal_errors, 1);
        consume_request(request);
        return HT_ECRD_PUT_INTERNAL_ERROR;
    }
    uint32_t staged_index;
    if (!stage_candidate_data(cache, hash, &evidence, entry, entry_size,
                              value, &staged_index)) {
        if (!rebuild_resident_directory(cache))
            reset_residents_after_failure(cache);
        clear_plan_marks(cache, &plan);
        restore_owned_demand_history(
            cache, hash, &evidence, evidence_epoch);
        if (request->request_epoch == cache->request_epoch)
            ECRD_TELEMETRY_ADD(cache, internal_errors, 1);
        consume_request(request);
        return HT_ECRD_PUT_INTERNAL_ERROR;
    }
    if (!prepare_admission_commit(cache, staged_index, candidate_bucket)) {
        clear_plan_marks(cache, &plan);
        restore_owned_demand_history(
            cache, hash, &evidence, evidence_epoch);
        if (request->request_epoch == cache->request_epoch)
            ECRD_TELEMETRY_ADD(cache, internal_errors, 1);
        consume_request(request);
        return HT_ECRD_PUT_INTERNAL_ERROR;
    }
    if (!finish_admission_commit(cache, &plan, staged_index)) {
        restore_owned_demand_history(
            cache, hash, &evidence, evidence_epoch);
        consume_request(request);
        return HT_ECRD_PUT_INTERNAL_ERROR;
    }
    if (stored_entry) *stored_entry = entry_at(cache, staged_index);
    consume_request(request);
    return HT_ECRD_PUT_OK;
}

bool ht_ecrd_remove(ht_ecrd_t *cache, const void *key, size_t key_len,
                    uint64_t generation) {
    if (cache) reject_callback_reentry(cache);
    if (!cache || !key || !cache->generation_set ||
        generation != cache->generation)
        return false;
    service_directory_maintenance(cache);
    uint64_t hash = call_hash(cache, key, key_len);
    uint32_t index = lookup_resident(cache, key, key_len, hash, NULL);
    if (index == ECRD_NONE ||
        !remove_resident(cache, index, HT_ECRD_REMOVE_EXPLICIT))
        return false;
    fill_main_from_victim(cache);
    return true;
}

#ifdef HT_ECRD_DEBUG
bool ht_ecrd_debug_snapshot(
    const ht_ecrd_t *cache,
    ht_ecrd_debug_resident_t *residents, size_t resident_capacity,
    size_t *resident_count,
    ht_ecrd_debug_history_t *history, size_t history_capacity,
    size_t *history_count) {
    reject_callback_reentry(cache);
    if (!resident_count || !history_count ||
        !ht_ecrd_debug_validate(cache))
        return false;
    size_t required_residents = cache->main_size + cache->victim_size;
    size_t required_history = cache->history_size;
    *resident_count = required_residents;
    *history_count = required_history;
    if (resident_capacity < required_residents ||
        history_capacity < required_history ||
        (required_residents != 0 && !residents) ||
        (required_history != 0 && !history))
        return false;

    size_t output = 0;
    size_t position = 0;
    for (uint32_t index = cache->main_head; index != ECRD_NONE;
         index = cache->residents[index].next, ++position) {
        const ecrd_resident_t *resident = &cache->residents[index];
        ecrd_selection_t score = resident_score(cache, index);
        residents[output++] = (ht_ecrd_debug_resident_t){
            .entry = entry_at(cache, index),
            .resident_slot = index,
            .hash = resident->hash,
            .estimated_cost_reduction_ns =
                resident->estimated_cost_reduction_ns,
            .estimated_reduction_rate = score_reduction_rate(&score),
            .demand_observation_start_window =
                resident->observation_start_window,
            .external_bytes = resident->external_bytes,
            .tier_position = position,
            .rescue_queue_position = SIZE_MAX,
            .demand_event_mass = resident_event_mass(resident),
            .tier = HT_ECRD_DEBUG_MAIN,
            .is_main_hand = index == cache->main_hand,
        };
    }
    position = 0;
    for (uint32_t index = cache->victim_head; index != ECRD_NONE;
         index = cache->residents[index].next, ++position) {
        const ecrd_resident_t *resident = &cache->residents[index];
        ecrd_selection_t score = resident_score(cache, index);
        size_t rescue_position = SIZE_MAX;
        for (size_t offset = 0; offset < cache->rescue_queue_count; ++offset) {
            if (cache->rescue_queue[rescue_queue_slot(cache, offset)] ==
                index) {
                rescue_position = offset;
                break;
            }
        }
        residents[output++] = (ht_ecrd_debug_resident_t){
            .entry = entry_at(cache, index),
            .resident_slot = index,
            .hash = resident->hash,
            .estimated_cost_reduction_ns =
                resident->estimated_cost_reduction_ns,
            .estimated_reduction_rate = score_reduction_rate(&score),
            .demand_observation_start_window =
                resident->observation_start_window,
            .external_bytes = resident->external_bytes,
            .tier_position = position,
            .rescue_queue_position = rescue_position,
            .demand_event_mass = resident_event_mass(resident),
            .tier = HT_ECRD_DEBUG_VICTIM,
            .victim_renewed = resident_victim_renewed(resident),
            .rescue_pending = resident_rescue_pending(resident),
            .is_main_hand = false,
        };
    }

    output = 0;
    position = 0;
    for (uint32_t index = cache->history_head; index != ECRD_NONE;
         index = cache->history[index].next, ++position) {
        const ecrd_history_t *record = &cache->history[index];
        history[output++] = (ht_ecrd_debug_history_t){
            .hash = record->hash,
            .demand_observation_start_window =
                record->observation_start_window,
            .history_position = position,
            .demand_event_mass = record->event_mass,
#ifdef HT_ECRD_TELEMETRY
            .origin = (ht_ecrd_history_origin_t)
                cache->history_origins[index],
#endif
        };
    }
    return true;
}

bool ht_ecrd_debug_admission_snapshot(
    ht_ecrd_t *cache,
    ht_ecrd_debug_plan_candidate_t *main_candidates,
    size_t main_capacity, size_t *main_count,
    ht_ecrd_debug_plan_candidate_t *victim_candidates,
    size_t victim_capacity, size_t *victim_count,
    ht_ecrd_debug_plan_cursor_t *cursor) {
    reject_callback_reentry(cache);
    if (!cache || !main_count || !victim_count || !cursor ||
        !ht_ecrd_debug_validate(cache) || cache->planned_bucket_map_active)
        return false;

    admission_candidate_snapshot_t snapshot =
        collect_admission_candidates(cache, false);
    *main_count = snapshot.main_count;
    *victim_count = snapshot.victim_visible_count;
    cursor->current_main_hand_slot =
        snapshot.current_main_hand == ECRD_NONE
            ? SIZE_MAX : snapshot.current_main_hand;
    cursor->next_main_hand_slot = snapshot.next_main_hand == ECRD_NONE
        ? SIZE_MAX : snapshot.next_main_hand;
    cursor->main_size = snapshot.main_size;
    cursor->victim_size = snapshot.victim_size;
    cursor->main_capacity = snapshot.main_capacity;
    cursor->victim_capacity = snapshot.victim_capacity;
    cursor->total_capacity = snapshot.total_capacity;
    cursor->live_external_bytes = snapshot.live_external_bytes;
    cursor->victim_external_bytes = snapshot.victim_external_bytes;
    cursor->external_budget = snapshot.external_budget;
    cursor->victim_external_byte_target =
        snapshot.victim_external_byte_target;
    cursor->maximum_affected = snapshot.maximum_affected;
    cursor->victim_prefix_complete = snapshot.victim_prefix_complete;
    if (main_capacity < snapshot.main_count ||
        victim_capacity < snapshot.victim_visible_count ||
        (snapshot.main_count != 0 && !main_candidates) ||
        (snapshot.victim_visible_count != 0 && !victim_candidates))
        return false;

    for (size_t i = 0; i < snapshot.main_count; ++i) {
        const ecrd_selection_t *candidate = &snapshot.main[i];
        main_candidates[i] = (ht_ecrd_debug_plan_candidate_t){
            .resident_slot = candidate->index,
            .hash = cache->residents[candidate->index].hash,
            .estimated_reduction_rate =
                candidate->estimated_reduction_rate,
            .external_bytes = candidate->external_bytes,
            .tier = HT_ECRD_DEBUG_MAIN,
        };
    }
    for (size_t i = 0; i < snapshot.victim_visible_count; ++i) {
        const ecrd_selection_t *candidate =
            &snapshot.victim_tail_prefix[i];
        uint32_t index = candidate->index;
        victim_candidates[i] = (ht_ecrd_debug_plan_candidate_t){
            .resident_slot = index,
            .hash = cache->residents[index].hash,
            .estimated_reduction_rate =
                candidate->estimated_reduction_rate,
            .external_bytes = candidate->external_bytes,
            .tier = HT_ECRD_DEBUG_VICTIM,
        };
    }
    return true;
}

static ht_ecrd_debug_plan_outcome_t debug_plan_outcome(
    ecrd_admission_outcome_t outcome) {
    switch (outcome) {
    case ECRD_ADMISSION_OK:
        return HT_ECRD_DEBUG_PLAN_OK;
    case ECRD_ADMISSION_REJECT_MAIN_PROTECTION:
        return HT_ECRD_DEBUG_PLAN_REJECT_MAIN_PROTECTION;
    case ECRD_ADMISSION_REJECT_FINAL_LOSS:
        return HT_ECRD_DEBUG_PLAN_REJECT_FINAL_LOSS;
    case ECRD_ADMISSION_REJECT_WORK_BOUND:
        return HT_ECRD_DEBUG_PLAN_REJECT_WORK_BOUND;
    case ECRD_ADMISSION_REJECT_NO_FEASIBLE_PLAN:
        return HT_ECRD_DEBUG_PLAN_REJECT_NO_FEASIBLE_PLAN;
    case ECRD_ADMISSION_INTERNAL_ERROR:
        return HT_ECRD_DEBUG_PLAN_INTERNAL_ERROR;
    }
    abort();
}

static ht_ecrd_debug_target_plan_t debug_target_plan(
    ecrd_admission_outcome_t outcome, const admission_plan_t *plan) {
    return (ht_ecrd_debug_target_plan_t){
        .outcome = debug_plan_outcome(outcome),
        .irreversible_loss_rate = plan->irreversible_loss_rate,
        .net_gain_rate = plan->net_gain_rate,
        .main_protection_gain_rate = plan->main_protection_gain_rate,
        .demotion_count = plan->demotion_count,
        .drop_count = plan->drop_count,
        .affected_count = plan->affected_count,
    };
}

bool ht_ecrd_debug_plan_preview(
    ht_ecrd_t *cache, size_t candidate_external,
    double candidate_reduction_rate, ht_ecrd_debug_plan_order_t order,
    ht_ecrd_debug_plan_preview_t *preview,
    size_t *main_demotions, size_t main_demotion_capacity,
    size_t *main_drops, size_t main_drop_capacity,
    size_t *victim_drops, size_t victim_drop_capacity) {
    reject_callback_reentry(cache);
    if (!cache || !preview ||
        (order != HT_ECRD_DEBUG_PLAN_MAIN_FIRST &&
         order != HT_ECRD_DEBUG_PLAN_VICTIM_FIRST) ||
        !isfinite(candidate_reduction_rate) ||
        candidate_reduction_rate < 0.0 ||
        !ht_ecrd_debug_validate(cache) || cache->planned_bucket_map_active)
        return false;

    admission_candidate_snapshot_t snapshot =
        collect_admission_candidates(cache, false);
    if (candidate_external > snapshot.external_budget) return false;
    ecrd_selection_t candidate = {
        .estimated_reduction_rate = candidate_reduction_rate,
        .external_bytes = candidate_external,
        .index = ECRD_NONE,
    };
    admission_plan_t main = {
        .target = ECRD_TARGET_MAIN,
        .demotions = cache->planned_demotions,
        .drops = cache->planned_drops,
    };
    admission_plan_t victim = {
        .target = ECRD_TARGET_VICTIM,
        .drops = cache->victim_planned_drops,
    };
    ecrd_admission_outcome_t main_outcome;
    ecrd_admission_outcome_t victim_outcome;
    if (order == HT_ECRD_DEBUG_PLAN_MAIN_FIRST) {
        main_outcome = plan_candidate_to_main(
            candidate_external, &candidate, &snapshot, &main);
        victim_outcome = plan_candidate_to_victim(
            candidate_external, &candidate, &snapshot, &victim);
    } else {
        victim_outcome = plan_candidate_to_victim(
            candidate_external, &candidate, &snapshot, &victim);
        main_outcome = plan_candidate_to_main(
            candidate_external, &candidate, &snapshot, &main);
    }

    *preview = (ht_ecrd_debug_plan_preview_t){
        .main = debug_target_plan(main_outcome, &main),
        .victim = debug_target_plan(victim_outcome, &victim),
        .selected_outcome = debug_plan_outcome(
            rejected_target_outcome(main_outcome, victim_outcome)),
        .current_main_hand_slot = snapshot.current_main_hand == ECRD_NONE
            ? SIZE_MAX : snapshot.current_main_hand,
        .next_main_hand_slot = snapshot.next_main_hand == ECRD_NONE
            ? SIZE_MAX : snapshot.next_main_hand,
    };
    if (main_outcome != ECRD_ADMISSION_INTERNAL_ERROR &&
        victim_outcome != ECRD_ADMISSION_INTERNAL_ERROR &&
        (main_outcome == ECRD_ADMISSION_OK ||
         victim_outcome == ECRD_ADMISSION_OK)) {
        bool choose_victim = victim_outcome == ECRD_ADMISSION_OK &&
            (main_outcome != ECRD_ADMISSION_OK ||
             victim_plan_preferred(&victim, &main));
        preview->selected_outcome = HT_ECRD_DEBUG_PLAN_OK;
        preview->selected_target = choose_victim
            ? HT_ECRD_DEBUG_VICTIM : HT_ECRD_DEBUG_MAIN;
    }

    bool enough = main_demotion_capacity >= main.demotion_count &&
        main_drop_capacity >= main.drop_count &&
        victim_drop_capacity >= victim.drop_count &&
        (main.demotion_count == 0 || main_demotions) &&
        (main.drop_count == 0 || main_drops) &&
        (victim.drop_count == 0 || victim_drops);
    if (!enough) return false;
    for (size_t i = 0; i < main.demotion_count; ++i)
        main_demotions[i] = main.demotions[i];
    for (size_t i = 0; i < main.drop_count; ++i)
        main_drops[i] = main.drops[i];
    for (size_t i = 0; i < victim.drop_count; ++i)
        victim_drops[i] = victim.drops[i];
    return true;
}

static bool resident_list_contains(const ht_ecrd_t *cache, uint32_t head,
                                   uint32_t target) {
    size_t steps = 0;
    for (uint32_t index = head; index != ECRD_NONE;
         index = cache->residents[index].next) {
        if (index >= cache->slot_capacity || steps++ >= cache->slot_capacity)
            return false;
        if (index == target) return true;
    }
    return false;
}

static bool history_list_contains(const ht_ecrd_t *cache, uint32_t head,
                                  uint32_t target) {
    size_t steps = 0;
    for (uint32_t index = head; index != ECRD_NONE;
         index = cache->history[index].next) {
        if (index >= cache->history_capacity ||
            steps++ >= cache->history_capacity)
            return false;
        if (index == target) return true;
    }
    return false;
}

static bool bucket_free_list_contains(const ecrd_bucket_t *buckets,
                                      size_t capacity, uint32_t head,
                                      uint32_t target) {
    size_t steps = 0;
    for (uint32_t index = head; index != ECRD_NONE;
         index = buckets[index].head_or_next_free) {
        if (index >= capacity || steps++ >= capacity) return false;
        if (index == target) return true;
    }
    return false;
}

bool ht_ecrd_debug_validate(const ht_ecrd_t *cache) {
    reject_callback_reentry(cache);
    if (!cache || !cache->index || !cache->history_index ||
        cache->main_capacity + cache->victim_capacity !=
            cache->total_capacity ||
        cache->slot_capacity != cache->total_capacity + 1 ||
        cache->main_size > cache->main_capacity ||
        cache->victim_size > cache->victim_capacity ||
        cache->main_size + cache->victim_size > cache->total_capacity ||
        (cache->main_size < cache->main_capacity &&
         cache->victim_size != 0) ||
        cache->planned_bucket_map_active)
        return false;
    if (cache->fixed_reserved_bytes > cache->max_bytes ||
        cache->live_external_bytes >
            cache->max_bytes - cache->fixed_reserved_bytes ||
        policy_retained_bytes(cache) >
            cache->fixed_reserved_bytes + cache->live_external_bytes)
        return false;
#ifdef HT_ECRD_TELEMETRY
    uint64_t rejection_sum = stat_sum_u64(
        cache->main_protection_rejections,
        cache->final_loss_rejections);
    rejection_sum = stat_sum_u64(
        rejection_sum, cache->work_bound_rejections);
    rejection_sum = stat_sum_u64(
        rejection_sum, cache->no_feasible_plan_rejections);
    rejection_sum = stat_sum_u64(
        rejection_sum, cache->zero_value_rejections);
    if (cache->admission_rejections != rejection_sum)
        return false;
    if (cache->victim_target_admissions > cache->insertions)
        return false;
    uint64_t history_hit_sum = stat_sum_u64(
        cache->history_victim_drop_hits,
        cache->history_main_protection_reject_hits);
    history_hit_sum = stat_sum_u64(
        history_hit_sum, cache->history_final_loss_reject_hits);
    history_hit_sum = stat_sum_u64(
        history_hit_sum, cache->history_work_bound_reject_hits);
    history_hit_sum = stat_sum_u64(
        history_hit_sum, cache->history_no_feasible_plan_reject_hits);
    history_hit_sum = stat_sum_u64(
        history_hit_sum, cache->history_too_large_hits);
    history_hit_sum = stat_sum_u64(
        history_hit_sum, cache->history_main_drop_hits);
    history_hit_sum = stat_sum_u64(
        history_hit_sum, cache->history_unretained_miss_hits);
    history_hit_sum = stat_sum_u64(
        history_hit_sum, cache->history_stale_retire_hits);
    history_hit_sum = stat_sum_u64(
        history_hit_sum, cache->history_zero_value_reject_hits);
    history_hit_sum = stat_sum_u64(
        history_hit_sum, cache->history_generation_retire_hits);
    if (cache->nonresident_history_hits != history_hit_sum)
        return false;
#endif

    size_t main_count = 0, victim_count = 0, free_count = 0;
    size_t external_bytes = 0, victim_external_bytes = 0;
    uint32_t previous = ECRD_NONE;
    for (uint32_t index = cache->main_head; index != ECRD_NONE;
         index = cache->residents[index].next) {
        if (index >= cache->slot_capacity ||
            main_count++ >= cache->slot_capacity ||
            resident_state(&cache->residents[index]) != ECRD_MAIN ||
            cache->residents[index].prev != previous)
            return false;
        previous = index;
    }
    if (previous != cache->main_tail || main_count != cache->main_size)
        return false;
    previous = ECRD_NONE;
    for (uint32_t index = cache->victim_head; index != ECRD_NONE;
         index = cache->residents[index].next) {
        if (index >= cache->slot_capacity ||
            victim_count++ >= cache->slot_capacity ||
            resident_state(&cache->residents[index]) != ECRD_VICTIM ||
            cache->residents[index].prev != previous)
            return false;
        previous = index;
    }
    if (previous != cache->victim_tail ||
        victim_count != cache->victim_size)
        return false;
    for (uint32_t index = cache->resident_free_head; index != ECRD_NONE;
         index = cache->residents[index].next) {
        if (index >= cache->slot_capacity ||
            free_count++ >= cache->slot_capacity ||
            resident_state(&cache->residents[index]) != ECRD_FREE)
            return false;
    }
    if (main_count + victim_count + free_count != cache->slot_capacity)
        return false;
    for (uint32_t index = 0; index < cache->slot_capacity; ++index) {
        const ecrd_resident_t *resident = &cache->residents[index];
        bool in_main = resident_list_contains(cache, cache->main_head, index);
        bool in_victim = resident_list_contains(
            cache, cache->victim_head, index);
        bool in_free = resident_list_contains(
            cache, cache->resident_free_head, index);
        if ((unsigned)in_main + (unsigned)in_victim + (unsigned)in_free != 1)
            return false;
        if (resident_plan_mark(resident) != 0) return false;
        if (in_main || in_victim) {
            if (resident->bucket_id >= cache->bucket_capacity ||
                resident->observation_start_window > cache->demand_window ||
                external_bytes > SIZE_MAX - resident->external_bytes)
                return false;
            external_bytes += resident->external_bytes;
            if (in_victim) {
                if (victim_external_bytes >
                    SIZE_MAX - resident->external_bytes)
                    return false;
                victim_external_bytes += resident->external_bytes;
            } else if (resident_victim_renewed(resident) ||
                       resident_rescue_pending(resident)) {
                return false;
            }
        } else if (resident->bucket_id != ECRD_NONE) {
            return false;
        } else if (resident_victim_renewed(resident) ||
                   resident_rescue_pending(resident)) {
            return false;
        }
    }
    if (external_bytes != cache->live_external_bytes) return false;
    if (victim_external_bytes != cache->victim_external_bytes ||
        victim_external_bytes > cache->victim_external_byte_target ||
        cache->rescue_queue_count > ECRD_RESCUE_QUEUE_CAPACITY ||
        cache->rescue_queue_head >= ECRD_RESCUE_QUEUE_CAPACITY)
        return false;
    if (cache->main_hand != ECRD_NONE &&
        !resident_list_contains(cache, cache->main_head, cache->main_hand))
        return false;
    for (size_t offset = 0; offset < cache->rescue_queue_count; ++offset) {
        uint32_t queued = cache->rescue_queue[
            rescue_queue_slot(cache, offset)];
        if (queued >= cache->slot_capacity ||
            !resident_list_contains(cache, cache->victim_head, queued) ||
            !resident_rescue_pending(&cache->residents[queued]))
            return false;
        for (size_t earlier = 0; earlier < offset; ++earlier) {
            if (cache->rescue_queue[rescue_queue_slot(cache, earlier)] ==
                queued)
                return false;
        }
    }
    for (uint32_t index = cache->victim_head; index != ECRD_NONE;
         index = cache->residents[index].next) {
        bool queued = false;
        for (size_t offset = 0; offset < cache->rescue_queue_count;
             ++offset) {
            if (cache->rescue_queue[rescue_queue_slot(cache, offset)] ==
                index) {
                queued = true;
                break;
            }
        }
        if (resident_rescue_pending(&cache->residents[index]) != queued)
            return false;
    }

    size_t resident_hash_count = 0;
    for (uint32_t bucket = 0; bucket < cache->bucket_capacity; ++bucket) {
        const ecrd_bucket_t *owner = &cache->buckets[bucket];
        bool free = bucket_free_list_contains(
            cache->buckets, cache->bucket_capacity,
            cache->bucket_free_head, bucket);
        if (free) {
            if (owner->live_count != 0) return false;
            continue;
        }
        if (owner->live_count == 0 ||
            (owner->hash_flags & ECRD_BUCKET_UNMAPPED) != 0 ||
            lookup_bucket(cache->index, cache->buckets,
                          cache->bucket_capacity,
                          bucket_hash(owner)) != bucket)
            return false;
        size_t count = 0;
        uint32_t hash_previous = ECRD_NONE;
        for (uint32_t index = bucket_head(owner); index != ECRD_NONE;
             index = cache->residents[index].hash_next) {
            if (index >= cache->slot_capacity ||
                count++ >= cache->slot_capacity ||
                cache->residents[index].bucket_id != bucket ||
                cache->residents[index].hash_prev != hash_previous ||
                directory_hash(cache->residents[index].hash) !=
                    bucket_hash(owner))
                return false;
            hash_previous = index;
        }
        if (count != owner->live_count) return false;
        resident_hash_count += count;
    }
    if (resident_hash_count != main_count + victim_count) return false;

    size_t history_count = 0, history_free_count = 0;
    previous = ECRD_NONE;
    for (uint32_t index = cache->history_head; index != ECRD_NONE;
         index = cache->history[index].next) {
        if (index >= cache->history_capacity ||
            history_count++ >= cache->history_capacity ||
            cache->history[index].prev != previous ||
            cache->history[index].bucket_id >=
                cache->history_bucket_capacity ||
            cache->history[index].event_mass == 0 ||
            cache->history[index].event_mass > ECRD_DEMAND_MASS_MASK ||
            cache->history[index].observation_start_window >
                cache->demand_window)
            return false;
#ifdef HT_ECRD_TELEMETRY
        if (cache->history_origins[index] <= HT_ECRD_HISTORY_NONE ||
            cache->history_origins[index] >
                HT_ECRD_HISTORY_GENERATION_RETIRE)
            return false;
#endif
        previous = index;
    }
    if (previous != cache->history_tail ||
        history_count != cache->history_size)
        return false;
    for (uint32_t index = cache->history_free_head; index != ECRD_NONE;
         index = cache->history[index].next) {
        if (index >= cache->history_capacity ||
            history_free_count++ >= cache->history_capacity ||
            cache->history[index].bucket_id != ECRD_NONE)
            return false;
    }
    if (history_count + history_free_count != cache->history_capacity)
        return false;
    for (uint32_t index = 0; index < cache->history_capacity; ++index) {
        bool live = history_list_contains(cache, cache->history_head, index);
        bool free = history_list_contains(
            cache, cache->history_free_head, index);
        if (live == free) return false;
    }
    size_t history_hash_count = 0;
    for (uint32_t bucket = 0; bucket < cache->history_bucket_capacity;
         ++bucket) {
        const ecrd_bucket_t *owner = &cache->history_buckets[bucket];
        bool free = bucket_free_list_contains(
            cache->history_buckets, cache->history_bucket_capacity,
            cache->history_bucket_free_head, bucket);
        if (free) {
            if (owner->live_count != 0) return false;
            continue;
        }
        if (owner->live_count == 0 ||
            lookup_bucket(cache->history_index, cache->history_buckets,
                          cache->history_bucket_capacity,
                          bucket_hash(owner)) != bucket)
            return false;
        size_t count = 0;
        uint32_t hash_previous = ECRD_NONE;
        for (uint32_t index = bucket_head(owner); index != ECRD_NONE;
             index = cache->history[index].hash_next) {
            if (index >= cache->history_capacity ||
                count++ >= cache->history_capacity ||
                cache->history[index].bucket_id != bucket ||
                cache->history[index].hash_prev != hash_previous ||
                directory_hash(cache->history[index].hash) !=
                    bucket_hash(owner))
                return false;
            /* Earlier chain nodes have already been bounds-checked. */
            for (uint32_t peer = bucket_head(owner); peer != index;
                 peer = cache->history[peer].hash_next)
                if (cache->history[peer].hash == cache->history[index].hash)
                    return false;
            hash_previous = index;
        }
        if (count != owner->live_count) return false;
        history_hash_count += count;
    }
    return history_hash_count == history_count;
}
#endif

#ifdef HT_ECRD_TELEMETRY
bool ht_ecrd_telemetry_snapshot(const ht_ecrd_t *cache,
                                ht_ecrd_telemetry_snapshot_t *stats) {
    if (!stats) return false;
    memset(stats, 0, sizeof(*stats));
    if (!cache) return false;
    ht_ecrd_accounting_t accounting;
    if (!ht_ecrd_accounting(cache, &accounting)) return false;
    stats->schema_version = HT_ECRD_TELEMETRY_SCHEMA_VERSION;
    stats->entries = accounting.entries;
    stats->main_entries = cache->main_size;
    stats->victim_entries = cache->victim_size;
    stats->main_capacity = cache->main_capacity;
    stats->victim_capacity = cache->victim_capacity;
    stats->victim_external_bytes = cache->victim_external_bytes;
    stats->victim_external_byte_target =
        cache->victim_external_byte_target;
    stats->unused_victim_slots =
        cache->victim_capacity - cache->victim_size;
    stats->policy_charged_bytes = accounting.policy_charged_bytes;
    stats->telemetry_overhead_bytes = telemetry_overhead_bytes(cache);
    stats->policy_retained_bytes = accounting.total_accounted_retained_bytes -
        stats->telemetry_overhead_bytes;
    stats->total_accounted_retained_bytes =
        accounting.total_accounted_retained_bytes;
    stats->byte_limit = cache->max_bytes;
    stats->nonresident_history_entries = cache->history_size;
    stats->nonresident_history_capacity = cache->history_capacity;
    stats->generation = cache->generation;
    stats->generation_bound = cache->generation_set;
    stats->hits = cache->hits;
    stats->main_hits = cache->main_hits;
    stats->victim_hits = cache->victim_hits;
    stats->misses = cache->misses;
    stats->stale_matches = cache->stale_matches;
    stats->insertions = cache->insertions;
    stats->victim_target_admissions = cache->victim_target_admissions;
    stats->victim_target_lineage_hits = cache->victim_target_lineage_hits;
    stats->evictions = cache->evictions;
    stats->victim_demotions = cache->victim_demotions;
    stats->victim_rescues = cache->victim_rescues;
    stats->victim_rescue_misses = cache->victim_rescue_misses;
    stats->victim_renewals = cache->victim_renewals;
    stats->rescue_requests = cache->rescue_requests;
    stats->rescue_queue_full = cache->rescue_queue_full;
    stats->rescue_attempts = cache->rescue_attempts;
    stats->rescue_no_fit = cache->rescue_no_fit;
    stats->rescue_rate_rejections = cache->rescue_rate_rejections;
    stats->pending_rescue_final_drops =
        cache->pending_rescue_final_drops;
    stats->victim_final_drops = cache->victim_final_drops;
    stats->admission_rejections = cache->admission_rejections;
    stats->main_protection_rejections =
        cache->main_protection_rejections;
    stats->final_loss_rejections = cache->final_loss_rejections;
    stats->work_bound_rejections = cache->work_bound_rejections;
    stats->no_feasible_plan_rejections =
        cache->no_feasible_plan_rejections;
    stats->zero_value_rejections = cache->zero_value_rejections;
    stats->too_large_rejections = cache->too_large_rejections;
    stats->internal_errors = cache->internal_errors;
    stats->nonresident_history_hits = cache->nonresident_history_hits;
    stats->history_victim_drop_hits = cache->history_victim_drop_hits;
    stats->history_main_protection_reject_hits =
        cache->history_main_protection_reject_hits;
    stats->history_final_loss_reject_hits =
        cache->history_final_loss_reject_hits;
    stats->history_work_bound_reject_hits =
        cache->history_work_bound_reject_hits;
    stats->history_no_feasible_plan_reject_hits =
        cache->history_no_feasible_plan_reject_hits;
    stats->history_zero_value_reject_hits =
        cache->history_zero_value_reject_hits;
    stats->history_too_large_hits = cache->history_too_large_hits;
    stats->history_main_drop_hits = cache->history_main_drop_hits;
    stats->history_unretained_miss_hits =
        cache->history_unretained_miss_hits;
    stats->history_stale_retire_hits =
        cache->history_stale_retire_hits;
    stats->history_generation_retire_hits =
        cache->history_generation_retire_hits;
    stats->direct_main_drops = cache->direct_main_drops;
    stats->history_evictions = cache->history_evictions;
    stats->admission_final_drops = cache->admission_final_drops;
    stats->selection_steps = cache->selection_steps;
    stats->selection_scores = cache->selection_scores;
    stats->resident_directory_maintenance_runs =
        cache->resident_directory_maintenance_runs;
    stats->history_directory_maintenance_runs =
        cache->history_directory_maintenance_runs;
    stats->generation_retirements = cache->generation_retirements;
    stats->bytes_rejected = cache->bytes_rejected;
    return true;
}

typedef struct {
    char *buffer;
    size_t capacity;
    size_t required;
    bool failed;
} ecrd_format_buffer_t;

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 2, 3)))
#endif
static void telemetry_appendf(ecrd_format_buffer_t *output,
                              const char *format, ...) {
    if (output->failed) return;
    size_t available = output->required < output->capacity
        ? output->capacity - output->required : 0;
    char *destination = available != 0
        ? output->buffer + output->required : NULL;
    va_list arguments;
    va_start(arguments, format);
    int written = vsnprintf(destination, available, format, arguments);
    va_end(arguments);
    if (written < 0 || (size_t)written > SIZE_MAX - output->required) {
        output->failed = true;
        return;
    }
    output->required += (size_t)written;
}

static void telemetry_json_field(ecrd_format_buffer_t *output,
                                 bool *first, const char *name,
                                 uintmax_t value) {
    telemetry_appendf(output, "%s\"%s\":%" PRIuMAX,
                      *first ? "" : ",", name, value);
    *first = false;
}

static void telemetry_markdown_field(ecrd_format_buffer_t *output,
                                     const char *name, uintmax_t value) {
    telemetry_appendf(output, "| `%s` | %" PRIuMAX " |\n", name, value);
}

#define ECRD_TELEMETRY_STATE_FIELDS(X)                                        \
    X(entries)                                                                 \
    X(main_entries)                                                            \
    X(victim_entries)                                                          \
    X(main_capacity)                                                           \
    X(victim_capacity)                                                         \
    X(victim_external_bytes)                                                   \
    X(victim_external_byte_target)                                             \
    X(unused_victim_slots)                                                     \
    X(policy_charged_bytes)                                                    \
    X(policy_retained_bytes)                                                   \
    X(telemetry_overhead_bytes)                                                \
    X(total_accounted_retained_bytes)                                         \
    X(byte_limit)                                                              \
    X(nonresident_history_entries)                                             \
    X(nonresident_history_capacity)                                            \
    X(generation)

#define ECRD_TELEMETRY_COUNTER_FIELDS(X)                                      \
    X(hits)                                                                    \
    X(main_hits)                                                               \
    X(victim_hits)                                                             \
    X(misses)                                                                  \
    X(stale_matches)                                                           \
    X(insertions)                                                              \
    X(victim_target_admissions)                                                \
    X(victim_target_lineage_hits)                                              \
    X(evictions)                                                               \
    X(victim_demotions)                                                        \
    X(victim_rescues)                                                          \
    X(victim_rescue_misses)                                                    \
    X(victim_renewals)                                                         \
    X(rescue_requests)                                                         \
    X(rescue_queue_full)                                                       \
    X(rescue_attempts)                                                         \
    X(rescue_no_fit)                                                           \
    X(rescue_rate_rejections)                                                  \
    X(pending_rescue_final_drops)                                              \
    X(victim_final_drops)                                                      \
    X(admission_rejections)                                                    \
    X(main_protection_rejections)                                              \
    X(final_loss_rejections)                                                   \
    X(work_bound_rejections)                                                   \
    X(no_feasible_plan_rejections)                                             \
    X(zero_value_rejections)                                                   \
    X(too_large_rejections)                                                    \
    X(internal_errors)                                                         \
    X(nonresident_history_hits)                                                \
    X(history_victim_drop_hits)                                                \
    X(history_main_protection_reject_hits)                                     \
    X(history_final_loss_reject_hits)                                          \
    X(history_work_bound_reject_hits)                                          \
    X(history_no_feasible_plan_reject_hits)                                    \
    X(history_zero_value_reject_hits)                                          \
    X(history_too_large_hits)                                                  \
    X(history_main_drop_hits)                                                  \
    X(history_unretained_miss_hits)                                            \
    X(history_stale_retire_hits)                                               \
    X(history_generation_retire_hits)                                          \
    X(direct_main_drops)                                                       \
    X(history_evictions)                                                       \
    X(admission_final_drops)                                                   \
    X(selection_steps)                                                         \
    X(selection_scores)                                                        \
    X(resident_directory_maintenance_runs)                                     \
    X(history_directory_maintenance_runs)                                      \
    X(generation_retirements)                                                  \
    X(bytes_rejected)

size_t ht_ecrd_telemetry_format(
    const ht_ecrd_telemetry_snapshot_t *snapshot,
    ht_ecrd_telemetry_format_t format,
    char *buffer, size_t capacity) {
    if (buffer && capacity != 0) buffer[capacity - 1] = '\0';
    if (!snapshot || (!buffer && capacity != 0) ||
        (format != HT_ECRD_TELEMETRY_JSON &&
         format != HT_ECRD_TELEMETRY_MARKDOWN))
        return SIZE_MAX;
    ecrd_format_buffer_t output = {
        .buffer = buffer,
        .capacity = capacity,
    };
    if (capacity != 0) buffer[0] = '\0';
    if (format == HT_ECRD_TELEMETRY_JSON) {
        telemetry_appendf(&output, "{\"schema_version\":%u,\"state\":{",
                          snapshot->schema_version);
        bool first = true;
#define JSON_STATE_FIELD(name)                                                \
        telemetry_json_field(&output, &first, #name,                          \
                             (uintmax_t)snapshot->name);
        ECRD_TELEMETRY_STATE_FIELDS(JSON_STATE_FIELD)
#undef JSON_STATE_FIELD
        telemetry_appendf(&output, ",\"generation_bound\":%s",
                          snapshot->generation_bound ? "true" : "false");
        telemetry_appendf(&output, "},\"counters\":{");
        first = true;
#define JSON_COUNTER_FIELD(name)                                              \
        telemetry_json_field(&output, &first, #name,                          \
                             (uintmax_t)snapshot->name);
        ECRD_TELEMETRY_COUNTER_FIELDS(JSON_COUNTER_FIELD)
#undef JSON_COUNTER_FIELD
        telemetry_appendf(&output, "}}\n");
    } else {
        telemetry_appendf(
            &output, "# E-CRD telemetry\n\nSchema version: %u\n\n"
                     "## State\n\n| Metric | Value |\n|---|---:|\n",
            snapshot->schema_version);
#define MARKDOWN_STATE_FIELD(name)                                            \
        telemetry_markdown_field(&output, #name,                              \
                                 (uintmax_t)snapshot->name);
        ECRD_TELEMETRY_STATE_FIELDS(MARKDOWN_STATE_FIELD)
#undef MARKDOWN_STATE_FIELD
        telemetry_appendf(&output, "| `generation_bound` | %s |\n",
                          snapshot->generation_bound ? "true" : "false");
        telemetry_appendf(
            &output, "\n## Cumulative counters\n\n"
                     "| Metric | Value |\n|---|---:|\n");
#define MARKDOWN_COUNTER_FIELD(name)                                          \
        telemetry_markdown_field(&output, #name,                              \
                                 (uintmax_t)snapshot->name);
        ECRD_TELEMETRY_COUNTER_FIELDS(MARKDOWN_COUNTER_FIELD)
#undef MARKDOWN_COUNTER_FIELD
    }
    if (capacity != 0) buffer[capacity - 1] = '\0';
    if (output.failed) return SIZE_MAX;
    return output.required;
}

#undef ECRD_TELEMETRY_COUNTER_FIELDS
#undef ECRD_TELEMETRY_STATE_FIELDS
#endif
