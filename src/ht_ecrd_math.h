#ifndef DRAUGR_HT_ECRD_MATH_H
#define DRAUGR_HT_ECRD_MATH_H

/* Private, side-effect-free E-CRD arithmetic shared by the cache and
 * bounded-model harnesses. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ECRD_MATH_HYSTERESIS_DENOMINATOR 16.0

/* Inputs are bounded evidence. Positive evidence never causes local decay. */
static inline uint32_t ecrd_math_mass_add_saturating(
    uint32_t left, uint32_t right, uint32_t maximum) {
  uint64_t sum = (uint64_t)left + right;
#ifdef HT_ECRD_CBMC_MUTATE_SATURATION
  return sum > maximum ? (uint32_t)(sum >> 1) : (uint32_t)sum;
#else
  return sum > maximum ? maximum : (uint32_t)sum;
#endif
}

/* Budgets are widened before multiplication by the caller. */
static inline bool ecrd_math_planning_limits(
    size_t main_capacity, size_t capacity, uint64_t step_budget,
    uint64_t score_budget, uint32_t requested_affected,
    size_t selection_ceiling, uint32_t affected_ceiling,
    size_t *selection, uint32_t *affected) {
  *selection = main_capacity;
  if (*selection > step_budget) *selection = (size_t)step_budget;
  if (*selection > score_budget) *selection = (size_t)score_budget;
  *affected = requested_affected;
  if (*affected > capacity) *affected = (uint32_t)capacity;
#ifdef HT_ECRD_CBMC_MUTATE_PLANNING_LIMITS
  return true;
#else
  return *selection <= selection_ceiling && *affected <= affected_ceiling;
#endif
}

static inline bool ecrd_math_checked_add(size_t left, size_t right,
                                         size_t *result) {
#ifdef HT_ECRD_CBMC_MUTATE_CHECKED_ADD
  if (left >= SIZE_MAX - right)
    return false;
#else
  if (left > SIZE_MAX - right)
    return false;
#endif
  *result = left + right;
  return true;
}

static inline bool ecrd_math_checked_mul(size_t left, size_t right,
                                         size_t *result) {
#ifdef HT_ECRD_CBMC_MUTATE_CHECKED_MUL
  if (left != 0 && right >= SIZE_MAX / left)
    return false;
#else
  if (left != 0 && right > SIZE_MAX / left)
    return false;
#endif
  *result = left * right;
  return true;
}

static inline uint32_t ecrd_math_common_decay_mass(
    uint32_t event_mass, uint64_t now_window, uint64_t last_window,
    uint32_t half_life_windows) {
  uint64_t now_epoch = now_window / half_life_windows;
  uint64_t last_epoch = last_window / half_life_windows;
  uint64_t elapsed = now_epoch - last_epoch;
#ifdef HT_ECRD_CBMC_MUTATE_COMMON_DECAY
  return elapsed >= 32 ? event_mass : event_mass >> (uint32_t)elapsed;
#else
  return elapsed >= 32 ? 0U : event_mass >> (uint32_t)elapsed;
#endif
}

/* Rebase checked-out evidence after a demand-model epoch change. The request
 * itself remains a real observation, but its older prior no longer belongs to
 * the active model. */
static inline void ecrd_math_current_evidence(
    uint64_t request_epoch, uint64_t current_epoch,
    uint32_t request_mass, uint64_t request_start,
    uint32_t event_unit, uint64_t current_start,
    uint32_t *event_mass, uint64_t *observation_start) {
  if (request_epoch == current_epoch) {
    *event_mass = request_mass;
    *observation_start = request_start;
    return;
  }
#ifdef HT_ECRD_CBMC_MUTATE_EVIDENCE_REBASE
  *event_mass = request_mass;
  *observation_start = request_start;
#else
  *event_mass = event_unit;
  *observation_start = current_start;
#endif
}

static inline bool ecrd_math_rate_beats_hysteresis(double challenger,
                                                   double incumbent) {
#ifdef HT_ECRD_CBMC_MUTATE_HYSTERESIS
  return challenger >= incumbent + incumbent / ECRD_MATH_HYSTERESIS_DENOMINATOR;
#else
  return challenger > incumbent + incumbent / ECRD_MATH_HYSTERESIS_DENOMINATOR;
#endif
}

#endif
