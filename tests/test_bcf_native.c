/* Run a group or a single case. Keep cold-start races, allocator wrappers
 * and deliberately mutated implementations in separate executables. */
#include "bcf_native_cases.h"
#include <stdio.h>
#include <string.h>

static const struct {
  const char *group;
  const char *name;
  int (*run)(void);
} cases[] = {
    {"native", "tx_direct_component_movement", bcf_case_tx_direct_component_movement},
    {"native", "tx_direct_empty_boundary", bcf_case_tx_direct_empty_boundary},
    {"native", "tx_direct_randomized", bcf_case_tx_direct_randomized},
    {"native", "tx_fallback_tagged_bag", bcf_case_tx_fallback_tagged_bag},
    {"native", "tx_frontier_growth", bcf_case_tx_frontier_growth},
    {"native", "tx_pending_randomized", bcf_case_tx_pending_randomized},
    {"native", "arm_fixed_full_failure_native", bcf_case_arm_fixed_full_failure_native},
    {"transforms", "x_direct_merge", bcf_case_x_direct_merge},
    {"transforms", "direct_growth", bcf_case_direct_growth},
    {"transforms", "merge_algebra", bcf_case_merge_algebra},
    {"concurrency", "lock_retry_counter", bcf_case_lock_retry_counter},
    {"concurrency", "managed_schedule", bcf_case_managed_schedule},
    {"extended", "merge_chain", bcf_case_merge_chain},
    {"extended", "extended_history", bcf_case_extended_history},
};

int main(int argc, char **argv) {
  const char *selector = argc == 1 ? "fast" : argv[1];
  int matched = 0;
  if (argc <= 2) {
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
      if (!strcmp(selector, "fast")) {
        if (!strcmp(cases[i].group, "extended"))
          continue;
      } else if (strcmp(selector, cases[i].group) && strcmp(selector, cases[i].name))
        continue;
      fprintf(stderr, "BCF case: %s\n", cases[i].name);
      int result = cases[i].run();
      if (result != 0)
        return result;
      ++matched;
    }
  }
  if (matched)
    return 0;
  fprintf(stderr, "Usage: %s [fast|group|case]\n", argv[0]);
  for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); ++i)
    fprintf(stderr, "  %s: %s\n", cases[i].group, cases[i].name);
  return 2;
}
