#ifndef DRAUGR_HT_ECRD_BENCH_H
#define DRAUGR_HT_ECRD_BENCH_H

#include "draugr/ht_ecrd.h"

#ifndef HT_ECRD_BENCH
#error "ht_ecrd_bench.h requires HT_ECRD_BENCH"
#endif

typedef enum {
    HT_ECRD_BENCH_RESCUE_ADVISORY = 0,
    HT_ECRD_BENCH_RESCUE_GUARANTEED_ONCE
} ht_ecrd_bench_rescue_policy_t;

typedef enum {
    HT_ECRD_BENCH_GENERATION_PRESERVE_DEMAND = 0,
    HT_ECRD_BENCH_GENERATION_RESET_DEMAND
} ht_ecrd_bench_generation_demand_policy_t;

enum {
    HT_ECRD_BENCH_DISABLE_VICTIM = 1U << 0,
    HT_ECRD_BENCH_DISABLE_HISTORY = 1U << 1,
    HT_ECRD_BENCH_DISABLE_VICTIM_TARGET = 1U << 2
};

enum {
    HT_ECRD_BENCH_FAULT_MAIN_PLANNER = 1U << 0,
    HT_ECRD_BENCH_FAULT_VICTIM_PLANNER = 1U << 1,
    HT_ECRD_BENCH_FAULT_MATERIALIZE_VALIDATE = 1U << 2,
    HT_ECRD_BENCH_FAULT_MATERIALIZE_AFTER_MARK = 1U << 3,
    HT_ECRD_BENCH_FAULT_HISTORY_TAKE_REMOVE = 1U << 4,
    HT_ECRD_BENCH_FAULT_HISTORY_REMEMBER = 1U << 5,
    HT_ECRD_BENCH_FAULT_STAGE_CANDIDATE = 1U << 6
};

typedef struct {
    uint32_t disabled_features;
    ht_ecrd_bench_rescue_policy_t rescue_policy;
    ht_ecrd_bench_generation_demand_policy_t generation_demand_policy;
    uint32_t planner_fault_mask;
} ht_ecrd_bench_options_t;

ht_ecrd_t *ht_ecrd_create_bench(
    const ht_ecrd_config_t *config,
    const ht_ecrd_bench_options_t *options);

bool ht_ecrd_bench_set_planner_faults(ht_ecrd_t *cache,
                                      uint32_t planner_fault_mask);

#endif
