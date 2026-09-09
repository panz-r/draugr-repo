#if defined(HT_ECRD_CBMC_PROVE_ADMISSION)

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A deliberately tiny executable specification for the two-level admission
 * objective.  It does not model ht_bare or cache mutation; it exhaustively
 * checks every final placement of one visible MAIN and one visible VICTIM
 * residents, which keeps the proof about policy arithmetic and feasibility. */
enum { DROP = 0, MAIN = 1, VICTIM = 2, RESIDENTS = 2 };

typedef struct {
  uint8_t present[RESIDENTS];
  uint8_t rate[RESIDENTS];
  uint8_t bytes[RESIDENTS];
  uint8_t candidate_rate;
  uint8_t candidate_bytes;
  uint8_t main_capacity;
  uint8_t victim_capacity;
  uint8_t total_capacity;
  uint8_t external_budget;
  uint8_t victim_byte_budget;
  uint8_t maximum_affected;
} tiny_input_t;

typedef struct {
  bool feasible;
  int16_t resident_gain;
  int16_t main_gain;
  uint8_t drops;
  uint8_t affected;
  uint16_t code;
} tiny_plan_t;

extern uint8_t nondet_uint8_t(void);

static bool plan_better(const tiny_plan_t *left, const tiny_plan_t *right) {
  if (!right->feasible)
    return left->feasible;
  if (!left->feasible)
    return false;
  if (left->resident_gain != right->resident_gain)
    return left->resident_gain > right->resident_gain;
#ifdef HT_ECRD_CBMC_MUTATE_ADMISSION_OBJECTIVE
  if (left->main_gain != right->main_gain)
    return left->main_gain < right->main_gain;
#else
  if (left->main_gain != right->main_gain)
    return left->main_gain > right->main_gain;
#endif
  if (left->drops != right->drops)
    return left->drops < right->drops;
  if (left->affected != right->affected)
    return left->affected < right->affected;
  return left->code < right->code;
}

static bool objective_better(const tiny_plan_t *left,
                             const tiny_plan_t *right) {
  if (!right->feasible)
    return left->feasible;
  if (!left->feasible)
    return false;
  if (left->resident_gain != right->resident_gain)
    return left->resident_gain > right->resident_gain;
  if (left->main_gain != right->main_gain)
    return left->main_gain > right->main_gain;
  if (left->drops != right->drops)
    return left->drops < right->drops;
  if (left->affected != right->affected)
    return left->affected < right->affected;
  return left->code < right->code;
}

static tiny_plan_t evaluate(const tiny_input_t *in, uint16_t code,
                            uint8_t target) {
  tiny_plan_t plan = {.code = (uint16_t)(code * 2U + target)};
  uint16_t work = code;
  uint8_t main_count = target == MAIN ? 1U : 0U;
  uint8_t victim_count = target == VICTIM ? 1U : 0U;
  uint16_t external = in->candidate_bytes;
  uint16_t victim_external = target == VICTIM ? in->candidate_bytes : 0U;
  uint16_t loss = 0;
  uint16_t displaced_main = 0;

  for (uint8_t i = 0; i < RESIDENTS; ++i) {
    uint8_t placement = (uint8_t)(work % 3U);
    work = (uint16_t)(work / 3U);
    if (!in->present[i]) {
      if (placement != DROP)
        return plan;
      continue;
    }
    uint8_t old_tier = i < 1 ? MAIN : VICTIM;
    if (placement == MAIN) {
      main_count++;
      external += in->bytes[i];
    } else if (placement == VICTIM) {
      victim_count++;
      external += in->bytes[i];
      victim_external += in->bytes[i];
    } else {
      loss += in->rate[i];
      plan.drops++;
    }
    if (placement != old_tier)
      plan.affected++;
    if (old_tier == MAIN && placement != MAIN)
      displaced_main += in->rate[i];
  }

  if (main_count > in->main_capacity ||
      victim_count > in->victim_capacity ||
      main_count + victim_count > in->total_capacity ||
      external > in->external_budget ||
      victim_external > in->victim_byte_budget ||
      plan.affected > in->maximum_affected)
    return plan;
  if ((uint16_t)in->candidate_rate * 16U <= loss * 17U)
    return plan;
  if (target == MAIN && displaced_main != 0 &&
      (uint16_t)in->candidate_rate * 16U <= displaced_main * 17U)
    return plan;

  plan.feasible = true;
  plan.resident_gain = (int16_t)in->candidate_rate - (int16_t)loss;
  plan.main_gain =
      (target == MAIN ? (int16_t)in->candidate_rate : 0) -
      (int16_t)displaced_main;
  return plan;
}

int main(void) {
  tiny_input_t in;
  for (uint8_t i = 0; i < RESIDENTS; ++i) {
    in.present[i] = nondet_uint8_t() & 1U;
    in.rate[i] = nondet_uint8_t() & 15U;
    in.bytes[i] = nondet_uint8_t() & 15U;
  }
  in.candidate_rate = nondet_uint8_t() & 15U;
  in.candidate_bytes = nondet_uint8_t() & 15U;
  in.main_capacity = nondet_uint8_t() % 3U;
  in.victim_capacity = nondet_uint8_t() % 3U;
  in.total_capacity = nondet_uint8_t() % 5U;
  in.external_budget = nondet_uint8_t() & 63U;
  in.victim_byte_budget = nondet_uint8_t() & 31U;
  in.maximum_affected = nondet_uint8_t() % 3U;

  tiny_plan_t best = {0};
  tiny_plan_t best_one_drop = {0};
  for (uint16_t code = 0; code < 9U; ++code) {
    for (uint8_t target = MAIN; target <= VICTIM; ++target) {
      tiny_plan_t candidate = evaluate(&in, code, target);
      if (plan_better(&candidate, &best))
        best = candidate;
      if (candidate.drops <= 1U &&
          plan_better(&candidate, &best_one_drop))
        best_one_drop = candidate;
    }
  }

  /* The selected plan dominates every feasible transaction under the exact
   * policy objective, including the MAIN-protection secondary objective. */
  uint16_t witness_code = nondet_uint8_t();
  uint8_t witness_target = nondet_uint8_t();
  __CPROVER_assume(witness_code < 9U);
  __CPROVER_assume(witness_target == MAIN || witness_target == VICTIM);
  tiny_plan_t witness = evaluate(&in, witness_code, witness_target);
  assert(!objective_better(&witness, &best));
  /* The planner's zero/one-drop class is independently exhaustive for
   * zero- and one-drop transactions. Prove that restricting the witness to
   * that class cannot reveal a better transaction. */
  if (witness.drops <= 1U)
    assert(!objective_better(&witness, &best_one_drop));
  if (best.feasible) {
    assert(best.resident_gain > 0);
    assert(best.drops <= best.affected);
    assert(best.affected <= in.maximum_affected);
  }
  return 0;
}

#else

#include "../src/ht_ecrd_math.h"

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ECRD_EVENT_UNIT 256U
#define ECRD_EVENT_MASS_MAX UINT32_C(0x03ffffff)

extern uint8_t nondet_uint8_t(void);
extern uint16_t nondet_uint16_t(void);
extern uint32_t nondet_uint32_t(void);
extern uint64_t nondet_uint64_t(void);
extern size_t nondet_size_t(void);

#if defined(HT_ECRD_CBMC_PROVE_SATURATION)
int main(void) {
  uint32_t left = nondet_uint32_t(), right = nondet_uint32_t();
  __CPROVER_assume(left <= ECRD_EVENT_MASS_MAX);
  __CPROVER_assume(right <= ECRD_EVENT_MASS_MAX);
  uint32_t result = ecrd_math_mass_add_saturating(
      left, right, ECRD_EVENT_MASS_MAX);
  uint64_t sum = (uint64_t)left + right;
  assert(result >= left && result >= right);
  assert(result <= ECRD_EVENT_MASS_MAX);
  assert(result == (sum > ECRD_EVENT_MASS_MAX ? ECRD_EVENT_MASS_MAX : sum));
  return 0;
}
#elif defined(HT_ECRD_CBMC_PROVE_PLANNING_LIMITS)
int main(void) {
  size_t main_capacity = nondet_uint32_t();
  size_t capacity = nondet_uint32_t();
  uint64_t steps = nondet_uint64_t(), scores = nondet_uint64_t();
  uint32_t requested_affected = nondet_uint32_t(), affected;
  size_t selection;
  bool ok = ecrd_math_planning_limits(main_capacity, capacity, steps,
                                     scores, requested_affected, 64, 64,
                                     &selection, &affected);
  assert(selection <= main_capacity && selection <= steps && selection <= scores);
  assert(selection == main_capacity || selection == steps || selection == scores);
  assert(affected <= capacity && affected <= requested_affected);
  assert(affected == capacity || affected == requested_affected);
  assert(ok == (selection <= 64 && affected <= 64));
  return 0;
}
#elif defined(HT_ECRD_CBMC_PROVE_CHECKED_ADD)
int main(void) {
  size_t left = nondet_size_t();
  size_t right = nondet_size_t();
  size_t result = (size_t)UINT8_C(0xa5);
  size_t sentinel = result;
  bool ok = ecrd_math_checked_add(left, right, &result);

  assert(ok == (left <= SIZE_MAX - right));
  if (ok) {
    assert(result == left + right);
    assert(result >= left && result >= right);
  } else {
    assert(result == sentinel);
  }
  return 0;
}
#elif defined(HT_ECRD_CBMC_PROVE_CHECKED_MUL)
int main(void) {
  /* The bounded proof uses representative symbolic factors. Exact
   * machine-width fit and overflow boundaries are asserted separately. */
  const size_t factors[] = {0, 1, 2, 3};
  size_t left = factors[nondet_uint8_t() & 3U];
  size_t right = nondet_uint8_t();
  size_t result = (size_t)UINT8_C(0x5a);
  size_t sentinel = result;
  bool ok = ecrd_math_checked_mul(left, right, &result);

  assert(ok);
  if (left == 0)
    assert(result == 0);
  else if (left == 1)
    assert(result == right);
  else if (left == 2)
    assert(result == right + right);
  else
    assert(result == right + right + right);
  (void)sentinel;
  assert(ecrd_math_checked_mul(SIZE_MAX, 1, &result));
  assert(result == SIZE_MAX);
  assert(ecrd_math_checked_mul(1, SIZE_MAX, &result));
  assert(result == SIZE_MAX);
  assert(!ecrd_math_checked_mul(SIZE_MAX, 2, &result));
  assert(result == SIZE_MAX);
  assert(ecrd_math_checked_mul(0, SIZE_MAX, &result));
  assert(result == 0);
  return 0;
}
#elif defined(HT_ECRD_CBMC_PROVE_EVIDENCE)
int main(void) {
  uint64_t request_epoch = nondet_uint64_t();
  uint64_t current_epoch = nondet_uint64_t();
  uint32_t request_mass = nondet_uint32_t();
  uint64_t request_start = nondet_uint64_t();
  uint64_t current_start = nondet_uint64_t();
  uint32_t mass = 0;
  uint64_t start = 0;

  ecrd_math_current_evidence(request_epoch, current_epoch, request_mass,
                             request_start, ECRD_EVENT_UNIT, current_start,
                             &mass, &start);
  if (request_epoch == current_epoch) {
    assert(mass == request_mass);
    assert(start == request_start);
  } else {
    assert(mass == ECRD_EVENT_UNIT);
    assert(start == current_start);
  }
  return 0;
}
#elif defined(HT_ECRD_CBMC_PROVE_COMMON_DECAY)
int main(void) {
  uint32_t mass = nondet_uint32_t();
  uint16_t last_small = nondet_uint16_t();
  uint16_t delta = nondet_uint16_t();
  uint32_t half_life = 16;
  uint64_t last = last_small;
  uint64_t now = last + delta;
  uint64_t elapsed = now / half_life - last / half_life;
  uint32_t decayed = ecrd_math_common_decay_mass(
      mass, now, last, half_life);
  assert(decayed <= mass);
  if (elapsed >= 32)
    assert(decayed == 0);
  else
    assert(decayed == mass >> elapsed);
  if (now / half_life == last / half_life)
    assert(decayed == mass);
  assert(ecrd_math_common_decay_mass(
             UINT32_MAX, UINT64_MAX, 0, half_life) == 0);
  return 0;
}
#elif defined(HT_ECRD_CBMC_PROVE_HYSTERESIS)
int main(void) {
  uint32_t challenger_integer = nondet_uint16_t();
  uint32_t incumbent_integer = nondet_uint16_t();
  double challenger = (double)challenger_integer;
  double incumbent = (double)incumbent_integer;
  bool actual = ecrd_math_rate_beats_hysteresis(challenger, incumbent);
  bool exact =
      (uint64_t)challenger_integer * 16U > (uint64_t)incumbent_integer * 17U;
  assert(actual == exact);
  assert(!ecrd_math_rate_beats_hysteresis(incumbent, incumbent));
  assert(!ecrd_math_rate_beats_hysteresis(17.0, 16.0));
  assert(ecrd_math_rate_beats_hysteresis(17.0009765625, 16.0));
  return 0;
}
#else
#error "select one E-CRD CBMC proof"
#endif

#endif
