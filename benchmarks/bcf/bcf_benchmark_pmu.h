#ifndef DRAUGR_BCF_BENCHMARK_PMU_H
#define DRAUGR_BCF_BENCHMARK_PMU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { BCF_BENCHMARK_PMU_MAX_EVENTS = 5 };

typedef struct {
  int leader;
  int fds[BCF_BENCHMARK_PMU_MAX_EVENTS];
  size_t count;
  const char *names[BCF_BENCHMARK_PMU_MAX_EVENTS];
  bool requested;
} bcf_benchmark_pmu_t;

typedef struct {
  uint64_t values[BCF_BENCHMARK_PMU_MAX_EVENTS];
  const char *names[BCF_BENCHMARK_PMU_MAX_EVENTS];
  size_t count;
} bcf_benchmark_pmu_result_t;

/* `none` is a successful no-op. Requested groups fail when unavailable or
 * multiplexed; report measurements never silently scale partial PMU time. */
bool bcf_benchmark_pmu_open(bcf_benchmark_pmu_t *group, const char *mode);
bool bcf_benchmark_pmu_begin(bcf_benchmark_pmu_t *group);
bool bcf_benchmark_pmu_end(bcf_benchmark_pmu_t *group,
                           bcf_benchmark_pmu_result_t *result);
void bcf_benchmark_pmu_close(bcf_benchmark_pmu_t *group);

#ifdef __cplusplus
}
#endif

#endif
