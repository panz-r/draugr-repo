#define _GNU_SOURCE
#include "bcf_benchmark_pmu.h"

#include <string.h>

#if defined(__linux__)
#include <asm/unistd.h>
#include <errno.h>
#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int pmu_open_event(struct perf_event_attr *attribute, int group_fd) {
  return (int)syscall(__NR_perf_event_open, attribute, 0, -1, group_fd, 0);
}

static bool add_event(bcf_benchmark_pmu_t *group, uint32_t type,
                      uint64_t config, const char *name) {
  if (group->count == BCF_BENCHMARK_PMU_MAX_EVENTS)
    return false;
  struct perf_event_attr attribute;
  memset(&attribute, 0, sizeof(attribute));
  attribute.type = type;
  attribute.size = sizeof(attribute);
  attribute.config = config;
  attribute.disabled = group->count == 0u;
  attribute.exclude_kernel = 1u;
  attribute.exclude_hv = 1u;
  attribute.read_format = PERF_FORMAT_GROUP | PERF_FORMAT_TOTAL_TIME_ENABLED |
                          PERF_FORMAT_TOTAL_TIME_RUNNING;
  const int fd = pmu_open_event(&attribute, group->leader);
  if (fd < 0)
    return false;
  if (group->count == 0u)
    group->leader = fd;
  group->fds[group->count] = fd;
  group->names[group->count] = name;
  ++group->count;
  return true;
}
#endif

bool bcf_benchmark_pmu_open(bcf_benchmark_pmu_t *group, const char *mode) {
  if (group == NULL || mode == NULL)
    return false;
  *group = (bcf_benchmark_pmu_t){.leader = -1};
  for (size_t i = 0u; i < BCF_BENCHMARK_PMU_MAX_EVENTS; ++i)
    group->fds[i] = -1;
  if (!strcmp(mode, "none"))
    return true;
  group->requested = true;
#if defined(__linux__)
  bool ok = false;
  if (!strcmp(mode, "core")) {
    ok = add_event(group, PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES,
                   "cycles") &&
         add_event(group, PERF_TYPE_HARDWARE, PERF_COUNT_HW_REF_CPU_CYCLES,
                   "ref_cycles") &&
         add_event(group, PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS,
                   "instructions") &&
         add_event(group, PERF_TYPE_HARDWARE, PERF_COUNT_HW_BRANCH_INSTRUCTIONS,
                   "branches") &&
         add_event(group, PERF_TYPE_HARDWARE, PERF_COUNT_HW_BRANCH_MISSES,
                   "branch_misses");
  } else if (!strcmp(mode, "cache")) {
    const uint64_t l1d_read_miss =
        PERF_COUNT_HW_CACHE_L1D |
        ((uint64_t)PERF_COUNT_HW_CACHE_OP_READ << 8u) |
        ((uint64_t)PERF_COUNT_HW_CACHE_RESULT_MISS << 16u);
    ok = add_event(group, PERF_TYPE_HARDWARE, PERF_COUNT_HW_CACHE_REFERENCES,
                   "cache_references") &&
         add_event(group, PERF_TYPE_HARDWARE, PERF_COUNT_HW_CACHE_MISSES,
                   "cache_misses") &&
         add_event(group, PERF_TYPE_HW_CACHE, l1d_read_miss,
                   "l1d_read_misses");
  } else if (!strcmp(mode, "frontend")) {
    const uint64_t l1i_read_access =
        PERF_COUNT_HW_CACHE_L1I |
        ((uint64_t)PERF_COUNT_HW_CACHE_OP_READ << 8u) |
        ((uint64_t)PERF_COUNT_HW_CACHE_RESULT_ACCESS << 16u);
    const uint64_t l1i_read_miss =
        PERF_COUNT_HW_CACHE_L1I |
        ((uint64_t)PERF_COUNT_HW_CACHE_OP_READ << 8u) |
        ((uint64_t)PERF_COUNT_HW_CACHE_RESULT_MISS << 16u);
    const uint64_t itlb_read_miss =
        PERF_COUNT_HW_CACHE_ITLB |
        ((uint64_t)PERF_COUNT_HW_CACHE_OP_READ << 8u) |
        ((uint64_t)PERF_COUNT_HW_CACHE_RESULT_MISS << 16u);
    ok = add_event(group, PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS,
                   "instructions") &&
         add_event(group, PERF_TYPE_HW_CACHE, l1i_read_access,
                   "l1i_read_accesses") &&
         add_event(group, PERF_TYPE_HW_CACHE, l1i_read_miss,
                   "l1i_read_misses") &&
         add_event(group, PERF_TYPE_HW_CACHE, itlb_read_miss,
                   "itlb_read_misses") &&
         add_event(group, PERF_TYPE_HARDWARE,
                   PERF_COUNT_HW_STALLED_CYCLES_FRONTEND,
                   "frontend_stall_cycles");
  }
  if (ok)
    return true;
  bcf_benchmark_pmu_close(group);
  return false;
#else
  (void)mode;
  return false;
#endif
}

bool bcf_benchmark_pmu_begin(bcf_benchmark_pmu_t *group) {
  if (group == NULL || !group->requested)
    return group != NULL;
#if defined(__linux__)
  return ioctl(group->leader, PERF_EVENT_IOC_RESET, PERF_IOC_FLAG_GROUP) == 0 &&
         ioctl(group->leader, PERF_EVENT_IOC_ENABLE, PERF_IOC_FLAG_GROUP) == 0;
#else
  return false;
#endif
}

bool bcf_benchmark_pmu_end(bcf_benchmark_pmu_t *group,
                           bcf_benchmark_pmu_result_t *result) {
  if (group == NULL || result == NULL)
    return false;
  *result = (bcf_benchmark_pmu_result_t){0};
  if (!group->requested)
    return true;
#if defined(__linux__)
  if (ioctl(group->leader, PERF_EVENT_IOC_DISABLE, PERF_IOC_FLAG_GROUP) != 0)
    return false;
  struct {
    uint64_t count;
    uint64_t time_enabled;
    uint64_t time_running;
    uint64_t values[BCF_BENCHMARK_PMU_MAX_EVENTS];
  } reading;
  const size_t bytes = (3u + group->count) * sizeof(uint64_t);
  if (read(group->leader, &reading, bytes) != (ssize_t)bytes ||
      reading.count != group->count || reading.time_enabled == 0u ||
      reading.time_running != reading.time_enabled)
    return false;
  result->count = group->count;
  for (size_t i = 0u; i < group->count; ++i) {
    result->values[i] = reading.values[i];
    result->names[i] = group->names[i];
  }
  return true;
#else
  return false;
#endif
}

void bcf_benchmark_pmu_close(bcf_benchmark_pmu_t *group) {
  if (group == NULL)
    return;
#if defined(__linux__)
  for (size_t i = 0u; i < group->count; ++i)
    if (group->fds[i] >= 0)
      close(group->fds[i]);
#endif
  *group = (bcf_benchmark_pmu_t){.leader = -1};
}
