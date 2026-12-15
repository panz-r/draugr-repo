#include "PartitionQuotientFilter.hpp"
#include "bcf_benchmark_pmu.h"
#include "bcf_reference_schedule.h"

#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

struct Options {
  std::string variant = "bcf53";
  std::string operation = "lookup";
  std::string query_set = "present";
  std::size_t slots = 1u << 22;
  std::size_t items = 1u << 20;
  std::size_t operations = 1u << 20;
  std::size_t trials = 1u;
  std::size_t trial_offset = 0u;
  std::uint64_t seed = 42u;
  bool stream_insert = false;
  std::string pmu = "none";
};

std::uint64_t mix64(std::uint64_t value) {
  value = (value ^ (value >> 30u)) * UINT64_C(0xbf58476d1ce4e5b9);
  value = (value ^ (value >> 27u)) * UINT64_C(0x94d049bb133111eb);
  return value ^ (value >> 31u);
}

std::uint64_t digest(const std::vector<std::uint64_t> &values) {
  std::uint64_t result = UINT64_C(1469598103934665603);
  for (const std::uint64_t value : values) {
    result ^= value;
    result *= UINT64_C(1099511628211);
  }
  return result;
}

std::uint64_t trial_seed(std::uint64_t master, std::size_t trial) {
  return mix64(master + UINT64_C(0x243f6a8885a308d3) +
               static_cast<std::uint64_t>(trial) *
                   UINT64_C(0xd1342543de82ef95));
}

std::uint64_t parse_u64(const char *text) {
  char *end = nullptr;
  const unsigned long long value = std::strtoull(text, &end, 0);
  if (end == text || *end != '\0')
    throw std::invalid_argument("invalid integer");
  return static_cast<std::uint64_t>(value);
}

Options parse(int argc, char **argv) {
  Options out;
  for (int i = 1; i < argc; ++i) {
    if (i + 1 == argc)
      throw std::invalid_argument("option without value");
    const std::string name(argv[i++]);
    const char *value = argv[i];
    if (name == "--variant") out.variant = value;
    else if (name == "--operation") out.operation = value;
    else if (name == "--query-set") out.query_set = value;
    else if (name == "--slots") out.slots = parse_u64(value);
    else if (name == "--items") out.items = parse_u64(value);
    else if (name == "--operations") out.operations = parse_u64(value);
    else if (name == "--trials") out.trials = parse_u64(value);
    else if (name == "--trial-offset") out.trial_offset = parse_u64(value);
    else if (name == "--seed") out.seed = parse_u64(value);
    else if (name == "--stream-insert") out.stream_insert = parse_u64(value) != 0u;
    else if (name == "--pmu") out.pmu = value;
    else throw std::invalid_argument("unknown option: " + name);
  }
  const bool valid_variant = out.variant == "bcf53" || out.variant == "bcf36";
  if (!valid_variant ||
      (out.operation != "insert" && out.operation != "lookup" &&
       out.operation != "delete" && out.operation != "merge" &&
       out.operation != "fpr") ||
      (out.query_set != "present" && out.query_set != "absent") ||
      out.slots == 0u || out.items == 0u || out.operations == 0u ||
      out.trials == 0u || (out.stream_insert && out.operation != "insert") ||
      (out.pmu != "none" && out.pmu != "core" && out.pmu != "cache" &&
       out.pmu != "frontend"))
    throw std::invalid_argument("invalid benchmark options");
  return out;
}

class CanonicalSchedule {
 public:
  CanonicalSchedule(std::uint64_t seed, std::uint64_t range)
      : seed_(seed), range_(range) {
    if (range_ < 2u) throw std::invalid_argument("reference range too small");
  }
  std::uint64_t operator()(std::uint64_t index) const {
    return bcf_reference_schedule_key(seed_, index, range_);
  }

 private:
  std::uint64_t seed_, range_;
};

template <typename Filter>
int one(const Options &options, std::size_t trial) {
  Filter filter(options.slots, true);
  const std::uint64_t seed = trial_seed(options.seed, options.trial_offset + trial);
  const std::uint64_t population_seed =
      mix64(seed + UINT64_C(0x13198a2e03707344));
  CanonicalSchedule schedule(population_seed, filter.range);
  std::vector<std::uint64_t> population(options.items);
  for (std::size_t i = 0; i < population.size(); ++i)
    population[i] = schedule(i);
  std::size_t initial = 0u;
  if (options.operation != "insert") {
    for (std::uint64_t key : population)
      initial += filter.insert(key);
    if (initial != population.size())
      return 3;
  }

  std::vector<std::uint64_t> operation_keys;
  std::unique_ptr<Filter> right;
  if (options.operation != "merge") {
    if (!options.stream_insert)
      operation_keys.resize(options.operations);
    const std::uint64_t query_domain =
        options.operation == "fpr" ? UINT64_C(0xc0ac29b7c97c50dd)
                                   : UINT64_C(0xa4093822299f31d0);
    std::uint64_t query_state = mix64(seed + query_domain);
    CanonicalSchedule absent_schedule(query_state, filter.range);
    for (std::size_t i = 0u; i < operation_keys.size(); ++i) {
      if (options.operation == "insert")
        operation_keys[i] = schedule(i);
      else if (options.operation == "delete")
        operation_keys[i] = population[i % population.size()];
      else if (options.operation == "fpr" || options.query_set == "absent") {
        operation_keys[i] = absent_schedule(i % filter.range);
      } else {
        query_state += UINT64_C(0x9e3779b97f4a7c15);
        operation_keys[i] = population[mix64(query_state) % population.size()];
      }
    }
  } else {
    if (options.items > std::numeric_limits<std::size_t>::max() / 2u)
      throw std::invalid_argument("merge population is not representable");
    right = std::make_unique<Filter>(options.slots, true);
    operation_keys.resize(options.items);
    for (std::size_t i = 0; i < options.items; ++i) {
      operation_keys[i] = schedule(options.items + i);
      if (!right->insert(operation_keys[i])) return 3;
    }
  }

  std::uint64_t completed = 0u, successes = 0u, false_positives = 0u;
  std::optional<Filter> merged;
  bcf_benchmark_pmu_t pmu;
  bcf_benchmark_pmu_result_t pmu_result;
  if (!bcf_benchmark_pmu_open(&pmu, options.pmu.c_str()))
    throw std::runtime_error("PMU unavailable for timed region");
  if (!bcf_benchmark_pmu_begin(&pmu)) {
    bcf_benchmark_pmu_close(&pmu);
    throw std::runtime_error("PMU unavailable for timed region");
  }
  const auto begin = std::chrono::steady_clock::now();
  if (options.operation == "insert") {
    for (std::size_t i = 0; i < options.operations; ++i) {
      ++completed;
      /* Untimed calibration streams keys to avoid an operations-sized array.
       * Timed insertion still uses the precomputed schedule. */
      const std::uint64_t key =
          options.stream_insert ? schedule(i) : operation_keys[i];
      if (!filter.insert(key))
        break;
      ++successes;
    }
  } else if (options.operation == "lookup" || options.operation == "fpr") {
    for (std::size_t i = 0; i < options.operations; ++i) {
      const bool found = filter.query(operation_keys[i]);
      ++completed;
      successes += found;
      false_positives +=
          (options.operation == "fpr" || options.query_set == "absent") && found;
    }
  } else if (options.operation == "delete") {
    const std::size_t count = std::min(options.operations, options.items);
    for (std::size_t i = 0; i < count; ++i) {
      ++completed;
      successes += filter.remove(operation_keys[i]);
    }
  } else {
#ifdef BCF_REFERENCE_DETERMINISTIC_MERGE
    PQF::benchmarkMergeSeed = seed;
#endif
    merged.emplace(filter, *right);
    completed = successes = 2u * options.items;
  }
  const auto end = std::chrono::steady_clock::now();
  if (!bcf_benchmark_pmu_end(&pmu, &pmu_result)) {
    bcf_benchmark_pmu_close(&pmu);
    throw std::runtime_error("PMU measurement was multiplexed or unavailable");
  }
  bcf_benchmark_pmu_close(&pmu);
  const double seconds = std::chrono::duration<double>(end - begin).count();
  Filter &reported = merged.has_value() ? *merged : filter;
  const std::size_t stored =
      options.operation == "insert"
          ? successes
          : options.operation == "delete"
                ? initial - successes
                : options.operation == "merge" ? 2u * options.items : initial;
  std::printf(
      "bcf_result schema=1 implementation=reference variant=%s operation=%s "
      "query_set=%s slots=%zu items=%zu operations=%zu completed=%" PRIu64
      " successes=%" PRIu64 " seconds=%.17g attempt_mops=%.17g "
      "successful_mops=%.17g stored=%zu normalization_capacity=%zu range=%zu "
      "allocated_bytes=%" PRIu64 " false_positives=%" PRIu64
      " population_digest=%" PRIu64 " operation_digest=%" PRIu64
      " master_seed=%" PRIu64 " trial_seed=%" PRIu64
      " trial=%zu stream_insert=%u\n",
      options.variant.c_str(), options.operation.c_str(), options.query_set.c_str(),
      options.slots, options.items, options.operations, completed, successes,
      seconds, completed / seconds / 1e6, successes / seconds / 1e6, stored,
      reported.capacity, reported.range, reported.sizeFilter(), false_positives,
      digest(population), digest(operation_keys),
      options.seed, seed,
      trial + 1u, options.stream_insert ? 1u : 0u);
  for (std::size_t i = 0u; i < pmu_result.count; ++i)
    std::printf("bcf_pmu schema=1 implementation=reference variant=%s "
                "operation=%s trial=%zu event=%s value=%" PRIu64 "\n",
                options.variant.c_str(), options.operation.c_str(), trial + 1u,
                pmu_result.names[i], pmu_result.values[i]);
  return 0;
}

}  // namespace

int main(int argc, char **argv) {
  try {
    const Options options = parse(argc, argv);
    for (std::size_t trial = 0; trial < options.trials; ++trial) {
      const int status = options.variant == "bcf53"
                             ? one<PQF::PQF_8_53>(options, trial)
                             : one<PQF::PQF_16_36>(options, trial);
      if (status != 0) return status;
    }
    return 0;
  } catch (const std::exception &error) {
    std::fprintf(stderr, "bcf_reference_benchmark: %s\n", error.what());
    return 2;
  }
}
