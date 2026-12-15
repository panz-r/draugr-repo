#!/usr/bin/env python3
"""Opt-in orchestration for the BCF engineering-report measurements.

The benchmark executables remain responsible for timing.  This program owns
experimental policy: independent seed families, conservative load
qualification, paired randomized execution order, adaptive FPR sample sizing,
and stdout-only summaries.  It is intentionally not registered with CTest.
"""

from __future__ import annotations

import argparse
import contextlib
import hashlib
import math
import os
import platform
import random
import shlex
import statistics
import subprocess
import sys
from dataclasses import dataclass
from functools import lru_cache
from pathlib import Path
from typing import Iterable

REFERENCE_COMMIT = "01e651db5bfd8478c28be62247bb58d7b82386c6"
SEED_CALIBRATION = 0x43414C4942524154
SEED_CERTIFY = 0x4345525449465921
SEED_TIMED = 0x54494D45445F4243
SEED_FPR_PILOT = 0x4650525F50494C4F
SEED_FPR_MEASURE = 0x4650525F4D454153
# Keep the default campaign bounded while retaining a 300-trial, <1% safe-load
# certification. The much larger reference point is a separate opt-in run.
REPORT_SLOTS = 1 << 20
REPORT_GROWTH_SLOTS = 1 << 18
REPORT_BATCH_SLOTS = 1 << 16
REPORT_TRIALS = 5
REPORT_THREADED_TRIALS = 3
REPORT_DISCOVERY_TRIALS = 24
FPR_MAX_QUERIES = 10_000_000
PMU_MODE = "none"
PRIMARY_CPU: int | None = None


def mix64(value: int) -> int:
    value &= (1 << 64) - 1
    value = ((value ^ (value >> 30)) * 0xBF58476D1CE4E5B9) & ((1 << 64) - 1)
    value = ((value ^ (value >> 27)) * 0x94D049BB133111EB) & ((1 << 64) - 1)
    return value ^ (value >> 31)


def family_seed(master: int, family: int) -> int:
    return mix64(master ^ family)


def parse_kv(output: str, prefix: str = "bcf_result") -> list[dict[str, str]]:
    rows: list[dict[str, str]] = []
    for line in output.splitlines():
        fields = line.split()
        if not fields or fields[0] != prefix:
            continue
        row: dict[str, str] = {}
        for field in fields[1:]:
            key, separator, value = field.partition("=")
            if not separator:
                raise RuntimeError(f"malformed benchmark field: {field!r}")
            row[key] = value
        rows.append(row)
    return rows


def run(command: list[str], *, echo: bool = True) -> str:
    if echo:
        print("$ " + shlex.join(command), flush=True)
    pin = None
    if PRIMARY_CPU is not None and hasattr(os, "sched_setaffinity"):
        def pin() -> None:
            os.sched_setaffinity(0, {PRIMARY_CPU})
    completed = subprocess.run(command, text=True, stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE, preexec_fn=pin)
    print(completed.stdout, end="")
    if completed.stderr:
        print(completed.stderr, end="", file=sys.stderr)
        if completed.returncode:
            print(completed.stderr, end="")
    if completed.returncode != 0:
        raise RuntimeError(f"command exited {completed.returncode}: {shlex.join(command)}")
    return completed.stdout


def command_row(executable: Path, arguments: Iterable[str]) -> dict[str, str]:
    output = run([str(executable), *arguments, "--output", "kv"])
    rows = [row for row in parse_kv(output) if row.get("trial") != "0"]
    if len(rows) != 1:
        raise RuntimeError(f"expected one trial row, found {len(rows)}")
    schedules = [row for row in parse_kv(output, "bcf_schedule")
                 if row.get("trial") == rows[0].get("trial")]
    if len(schedules) == 1:
        rows[0].update({key: value for key, value in schedules[0].items()
                        if key.endswith("_digest")})
    for prefix, namespace in (("bcf_state", "state"),
                              ("bcf_trace", "trace"),
                              ("bcf_latency", "latency"),
                              ("bcf_merge_inputs", "source"),
                              ("bcf_merge_path", "path"),
                              ("bcf_lock", "lock")):
        records = [record for record in parse_kv(output, prefix)
                   if record.get("trial") == rows[0].get("trial")]
        if len(records) == 1:
            rows[0].update({f"{namespace}_{key}": value
                            for key, value in records[0].items()
                            if key not in ("schema", "variant", "trial")})
    return rows[0]


@dataclass(frozen=True)
class SafePoint:
    population: int
    normalization_capacity: int

    @property
    def load(self) -> float:
        return self.population / self.normalization_capacity


def steady_state_size(variant: str) -> str:
    # Fixed growth-history construction can require many temporary
    # insert/delete retries and has no retained-width cohorts. The direct
    # terminal-level fixture preserves its final geometry and population.
    return "history" if variant in ("bcf53x", "bcf36x", "bcf52tx") else "max"


def wilson95(hits: int, samples: int) -> tuple[float, float]:
    if samples == 0:
        return 0.0, 0.0
    z = 1.959963984540054
    n = float(samples)
    estimate = hits / n
    z2 = z * z
    denominator = 1.0 + z2 / n
    center = (estimate + z2 / (2.0 * n)) / denominator
    half = z * math.sqrt((estimate * (1.0 - estimate) + z2 / (4.0 * n)) /
                         n) / denominator
    return max(0.0, center - half), min(1.0, center + half)


def fill_trial(executable: Path, variant: str, buckets: int, population: int,
               seed: int, trial_offset: int, interface: str = "static",
               max_expansions: int = 0,
               canonical_domain: int = 0,
               dynamic_size: str = "auto") -> dict[str, str]:
    arguments = [
        # Certification needs only the first failure, so use the streaming
        # load workload with the same permutation as timed empty insertion.
        "--workload", "load", "--operation", "insert",
        "--variant", variant,
        "--interface", interface, "--buckets", str(buckets),
        "--items", "1", "--operations", str(population), "--trials", "1",
        "--seed", str(seed), "--trial-offset", str(trial_offset),
        "--key-schedule", "permutation", "--max-expansions",
        str(max_expansions), "--dynamic-size", dynamic_size,
    ]
    if canonical_domain:
        arguments += ["--canonical-domain", str(canonical_domain)]
    return command_row(executable, arguments)


@lru_cache(maxsize=None)
def calibrate_safe_population(executable: Path, variant: str, buckets: int,
                              master: int, smoke: bool,
                              interface: str = "static",
                              max_expansions: int = 0,
                              canonical_domain: int = 0) -> SafePoint:
    discovery = 8 if smoke else REPORT_DISCOVERY_TRIALS
    certification = 12 if smoke else 300
    # A rare failure while migrating an intermediate X generation is a
    # growth outcome, not the terminal-level point-lookup capacity. Growth
    # has its own study; timed point fixtures independently validate their
    # history-built final level and completed operations.
    calibration_size = (
        "max" if interface == "dynamic" and max_expansions > 0 and
        variant in ("bcf53x", "bcf36x", "bcf52tx") else "auto")
    operation_cap = 50_000 if smoke else 2 * buckets * (
        53 if variant in ("bcf53", "bcf53x") else
        36 if variant in ("bcf36", "bcf36x") else 52) * (1 << max_expansions)
    discovered: list[int] = []
    seed = family_seed(master, SEED_CALIBRATION)
    for trial in range(discovery):
        arguments = [
            "--workload", "load", "--operation", "insert", "--variant", variant,
            "--interface", interface, "--buckets", str(buckets), "--items", "1",
            "--operations", str(operation_cap), "--trials", "1", "--seed", str(seed),
            "--trial-offset", str(trial), "--key-schedule", "permutation",
            "--max-expansions", str(max_expansions),
            "--dynamic-size", calibration_size,
        ]
        if canonical_domain:
            arguments += ["--canonical-domain", str(canonical_domain)]
        row = command_row(executable, arguments)
        discovered.append(int(row["successes"]))
    candidate = min(discovered)
    # The smoke target verifies protocol wiring, not the one-percent envelope;
    # leave ample headroom so tiny geometries finish deterministically.
    if smoke:
        candidate = max(1, candidate * 4 // 5)
    else:
        # A discovery minimum is not a certified quantile. A small margin
        # usually avoids paying for another entire certification pass.
        candidate = max(1, candidate * 98 // 100)
    certify_seed = family_seed(master, SEED_CERTIFY)
    for round_number in range(3):
        failures: list[int] = []
        capacity = 0
        for trial in range(certification):
            row = fill_trial(executable, variant, buckets, candidate, certify_seed,
                             round_number * certification + trial, interface,
                             max_expansions, canonical_domain, calibration_size)
            capacity = int(row["normalization_capacity"])
            if int(row["successes"]) != candidate:
                failures.append(int(row["successes"]))
                break
        if not failures:
            # With 300 zero-failure Bernoulli trials, Clopper-Pearson's
            # one-sided 95% upper bound is below one percent.
            upper = 1.0 - math.pow(0.05, 1.0 / certification)
            print(f"safe_point variant={variant} buckets={buckets} "
                  f"dynamic_size={calibration_size} population={candidate} "
                  f"capacity={capacity} load={candidate / capacity:.9g} "
                  f"certification_trials={certification} failures=0 "
                  f"failure_probability_upper95={upper:.9g}")
            return SafePoint(candidate, capacity)
        candidate = min(candidate * 98 // 100, min(failures) - 1)
        if candidate <= 0:
            break
    raise RuntimeError(f"could not certify safe population for {variant}")


def fpr_query_count(executable: Path, variant: str, buckets: int,
                    population: int, master: int, smoke: bool,
                    interface: str = "static", max_expansions: int = 0,
                    dynamic_size: str = "auto",
                    canonical_domain: int = 0) -> int:
    minimum = 10_000 if smoke else 1_000_000
    # Query schedules are materialized before timing. Ten million queries
    # bound narrow states to an 80 MB hash array and still give a useful
    # Wilson upper bound when no false positives are observed.
    maximum = 100_000 if smoke else FPR_MAX_QUERIES
    pilot_queries = minimum
    arguments = [
        "--workload", "fpr", "--operation", "lookup", "--variant", variant,
        "--interface", interface, "--buckets", str(buckets), "--items", str(population),
        "--operations", str(pilot_queries), "--trials", "1", "--seed",
        str(family_seed(master, SEED_FPR_PILOT)), "--key-schedule", "permutation",
        "--max-expansions", str(max_expansions), "--dynamic-size", dynamic_size,
    ]
    if canonical_domain:
        arguments += ["--canonical-domain", str(canonical_domain)]
    row = command_row(executable, arguments)
    hits = int(row.get("false_positives", "0"))
    if hits == 0:
        return maximum
    requested = math.ceil(pilot_queries * 1000 / hits)
    return min(maximum, max(minimum, requested))


def git_value(root: Path, *arguments: str) -> str:
    completed = subprocess.run(["git", *arguments], cwd=root, text=True,
                               stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    return completed.stdout.strip() if completed.returncode == 0 else "unavailable"


def physical_cpu_list() -> list[int]:
    """One allowed logical CPU for each physical core, in topology order."""
    allowed = sorted(os.sched_getaffinity(0)) if hasattr(os, "sched_getaffinity") \
        else list(range(os.cpu_count() or 1))
    selected: dict[tuple[int, int], int] = {}
    for cpu in allowed:
        topology = Path(f"/sys/devices/system/cpu/cpu{cpu}/topology")
        try:
            package = int((topology / "physical_package_id").read_text())
            core = int((topology / "core_id").read_text())
        except (OSError, ValueError):
            package, core = 0, cpu
        selected.setdefault((package, core), cpu)
    return [selected[key] for key in sorted(selected)]


def machine_manifest(root: Path, executable: Path, arguments: argparse.Namespace) -> None:
    diff = subprocess.run(["git", "diff", "--binary", "HEAD"], cwd=root,
                          stdout=subprocess.PIPE).stdout
    orchestrator = Path(__file__).read_bytes()
    print("# BCF report benchmark")
    print(f"manifest source_sha256={source_digest(root)} primary_cpu={PRIMARY_CPU}")
    print("manifest command=" + shlex.join(sys.argv))
    print(f"manifest revision={git_value(root, 'rev-parse', 'HEAD')} "
          f"dirty_diff_sha256={hashlib.sha256(diff).hexdigest()} "
          f"orchestrator_sha256={hashlib.sha256(orchestrator).hexdigest()} "
          f"python={platform.python_version()} kernel={platform.release()} "
          f"machine={platform.machine()} processor={platform.processor() or 'unknown'}")
    try:
        cpuinfo = Path("/proc/cpuinfo").read_text()
    except OSError:
        cpuinfo = ""
    cpu_fields: dict[str, str] = {}
    for line in cpuinfo.splitlines():
        key, separator, value = line.partition(":")
        key = key.strip()
        if separator and key in ("model name", "Hardware", "microcode") and \
                key not in cpu_fields:
            cpu_fields[key] = value.strip()
    for key, value in cpu_fields.items():
        print(f"manifest cpu_{key.replace(' ', '_')}={value.replace(' ', '_')}")
    executable_digest = hashlib.sha256(executable.read_bytes()).hexdigest()
    print(f"manifest executable={executable.resolve()} executable_sha256={executable_digest} "
          f"studies={arguments.study} "
          f"master_seed={arguments.seed} smoke={int(arguments.smoke)}")
    build_root = executable.resolve().parents[2]
    cache = build_root / "CMakeCache.txt"
    if cache.is_file():
        cache_bytes = cache.read_bytes()
        print(f"manifest cmake_cache_sha256="
              f"{hashlib.sha256(cache_bytes).hexdigest()}")
        interesting = ("CMAKE_C_FLAGS:", "CMAKE_C_FLAGS_RELEASE:",
                       "CMAKE_CXX_FLAGS:", "CMAKE_CXX_FLAGS_RELEASE:",
                       "CMAKE_INTERPROCEDURAL_OPTIMIZATION:")
        for line in cache_bytes.decode(errors="replace").splitlines():
            if line.startswith(interesting):
                key, _, value = line.partition("=")
                print(f"manifest {key.split(':', 1)[0].lower()}="
                      f"{value.replace(' ', '_') or 'empty'}")
    for flags in sorted((build_root / "benchmarks/bcf" / "CMakeFiles").glob(
            "bcf*.dir/flags.make")):
        flags_bytes = flags.read_bytes()
        print(f"manifest target_flags={flags.parent.name} "
              f"sha256={hashlib.sha256(flags_bytes).hexdigest()}")
        for line in flags_bytes.decode(errors="replace").splitlines():
            if line.startswith(("C_FLAGS =", "CXX_FLAGS =", "C_DEFINES =",
                                "CXX_DEFINES =")):
                key, _, value = line.partition("=")
                print(f"manifest target={flags.parent.name} "
                      f"{key.strip().lower()}="
                      f"{value.strip().replace(' ', '_') or 'empty'}")
    for label, path in (("instrumented", arguments.instrumented_benchmark),
                        ("reference_avx2", arguments.reference_avx2),
                        ("reference_avx512", arguments.reference_avx512)):
        if path is not None:
            digest = hashlib.sha256(path.read_bytes()).hexdigest()
            print(f"manifest {label}_executable={path.resolve()} "
                  f"{label}_sha256={digest}")
            other_build = path.resolve().parents[2]
            other_cache = other_build / "CMakeCache.txt"
            if other_cache.is_file():
                print(f"manifest {label}_cmake_cache_sha256="
                      f"{hashlib.sha256(other_cache.read_bytes()).hexdigest()}")
            flags = (other_build / "benchmarks/bcf" / "CMakeFiles" /
                     f"{path.name}.dir" / "flags.make")
            if flags.is_file():
                flags_bytes = flags.read_bytes()
                print(f"manifest {label}_target_flags_sha256="
                      f"{hashlib.sha256(flags_bytes).hexdigest()}")
                for line in flags_bytes.decode(errors="replace").splitlines():
                    if line.startswith(("C_FLAGS =", "CXX_FLAGS =",
                                        "C_DEFINES =", "CXX_DEFINES =")):
                        key, _, value = line.partition("=")
                        print(f"manifest target={label} "
                              f"{key.strip().lower()}="
                              f"{value.strip().replace(' ', '_') or 'empty'}")
    if arguments.reference_root is not None:
        print(f"manifest reference_revision="
              f"{git_value(arguments.reference_root, 'rev-parse', 'HEAD')}")
        submodules = subprocess.run(
            ["git", "submodule", "status", "--recursive"],
            cwd=arguments.reference_root, text=True, stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL).stdout.splitlines()
        for line in submodules:
            fields = line.strip().split()
            if len(fields) >= 2:
                print(f"manifest reference_submodule={fields[1]}@"
                      f"{fields[0].lstrip('-+')}")
    print("manifest physical_cpu_list=" + ",".join(map(str, arguments.physical_cpus)))
    for cpu in arguments.physical_cpus:
        directory = Path(f"/sys/devices/system/cpu/cpu{cpu}")
        info = []
        for field in ("topology/physical_package_id", "topology/core_id",
                      "topology/thread_siblings_list", "cpu_capacity",
                      "cpufreq/cpuinfo_max_freq", "cpufreq/scaling_governor"):
            try:
                info.append(f"{Path(field).name}={(directory / field).read_text().strip()}")
            except OSError:
                continue
        print(f"manifest cpu={cpu} " + " ".join(info))
    for label, path in (
            ("smt_active", "/sys/devices/system/cpu/smt/active"),
            ("scaling_governor",
             f"/sys/devices/system/cpu/cpu{PRIMARY_CPU}/cpufreq/scaling_governor"),
            ("boost", f"/sys/devices/system/cpu/cpu{PRIMARY_CPU}/cpufreq/boost"),
            ("transparent_hugepage",
             "/sys/kernel/mm/transparent_hugepage/enabled")):
        try:
            value = Path(path).read_text().strip().replace(" ", "_")
        except OSError:
            value = "unavailable"
        print(f"manifest system_{label}={value}")
    temperatures: list[str] = []
    for sensor in sorted(Path("/sys/class/thermal").glob("thermal_zone*/temp")):
        try:
            temperatures.append(f"{sensor.parent.name}:{sensor.read_text().strip()}")
        except OSError:
            continue
    print("manifest thermal_millicelsius=" +
          (",".join(temperatures) if temperatures else "unavailable"))
    for role, binary, lang in (("primary", executable, "C"),
                               ("instrumented", arguments.instrumented_benchmark, "C"),
                               ("reference", arguments.reference_avx2 or arguments.reference_avx512, "CXX")):
        if binary is None:
            continue
        cache = binary.resolve().parents[2] / "CMakeCache.txt"
        if not cache.is_file():
            continue
        for line in cache.read_text().splitlines():
            if line.startswith(f"CMAKE_{lang}_COMPILER:"):
                compiler = line.partition("=")[2]
                version = subprocess.check_output([compiler, "--version"], text=True).splitlines()[0]
                print(f"manifest role={role} compiler={compiler} compiler_version={version.replace(' ', '_')}")
    for node in sorted(Path("/sys/devices/system/node").glob("node[0-9]*")):
        try:
            cpulist = (node / "cpulist").read_text().strip()
        except OSError:
            continue
        print(f"manifest numa_{node.name}={cpulist}")


def paired_point(executable: Path, variant: str, buckets: int, population: int,
                 operations: int, trials: int, master: int, operation: str,
                 cpu_list: str | None = None, interface: str = "static",
                 max_expansions: int = 0, dynamic_size: str = "auto",
                 expected_level: int | None = None,
                 workload: str = "throughput", query_set: str = "present",
                 initial_state: str = "populated") -> None:
    arguments = [
        "--workload", workload, "--operation", operation, "--variant", variant,
        "--interface", interface, "--buckets", str(buckets), "--items", str(population),
        "--operations", str(operations), "--trials", str(trials), "--seed", str(master),
        "--key-schedule", "permutation", "--output", "kv", "--max-expansions",
        str(max_expansions), "--dynamic-size", dynamic_size, "--query-set",
        query_set, "--initial-state", initial_state, "--pmu", PMU_MODE,
    ]
    if cpu_list:
        arguments += ["--cpu-list", cpu_list]
    output = run([str(executable), *arguments])
    if expected_level is not None:
        states = parse_kv(output, "bcf_state")
        if len(states) != trials or any(
                int(state["level"]) != expected_level for state in states):
            raise RuntimeError(
                f"{variant} did not reach required level {expected_level}")


def study_smoke(executable: Path, master: int) -> None:
    safe = calibrate_safe_population(executable, "bcf53", 64, master, True)
    queries = fpr_query_count(executable, "bcf53", 64,
                              max(1, safe.population // 2), master, True)
    paired_point(executable, "bcf53", 64, max(1, safe.population // 2),
                 10_000, 2, family_seed(master, SEED_TIMED), "lookup")
    print(f"fpr_plan variant=bcf53 samples={queries} target_false_positives=1000")


def study_fixed_x(executable: Path, master: int, smoke: bool) -> None:
    nominal_slots = 4096 if smoke else REPORT_SLOTS
    operations = 10_000 if smoke else 1_000_000
    trials = 2 if smoke else REPORT_TRIALS
    for fixed, dynamic, minibuckets in (("bcf53", "bcf53x", 53),
                                        ("bcf36", "bcf36x", 36)):
        final_front_buckets = (nominal_slots + minibuckets - 1) // minibuckets
        buckets = max(1, (final_front_buckets + 7) // 8)
        fixed_safe = calibrate_safe_population(executable, fixed, buckets, master,
                                               smoke, "dynamic", 3)
        x_safe = calibrate_safe_population(executable, dynamic, buckets, master,
                                           smoke, "dynamic", 3)
        common = min(fixed_safe.population, x_safe.population)
        level0_front_buckets = buckets * 8
        fixed_level0 = calibrate_safe_population(
            executable, fixed, level0_front_buckets, master, smoke)
        x_level0 = calibrate_safe_population(
            executable, dynamic, level0_front_buckets, master, smoke)
        level0_population = max(
            1, min(fixed_level0.population, x_level0.population) * 80 // 100)
        print(f"fixed_x_level0_plan fixed={fixed} dynamic={dynamic} "
              f"front_buckets={level0_front_buckets} "
              f"population={level0_population}")
        for query_set in ("present", "absent"):
            paired_fixed_x_point(
                executable, fixed, dynamic, level0_front_buckets,
                level0_population, operations, trials,
                family_seed(master, SEED_TIMED), 80, "lookup",
                query_set=query_set, level=0)
        for percent in (50, 80, 95):
            population = max(1, common * percent // 100)
            for query_set in ("present", "absent"):
                paired_fixed_x_point(
                    executable, fixed, dynamic, buckets, population, operations,
                    trials, family_seed(master, SEED_TIMED + percent), percent,
                    "lookup", query_set=query_set)
            # Population-preserving mutation is the primary mutation
            # comparison. Narrow one-percent windows keep the supporting
            # insertion/deletion rows local to the named operating point.
            paired_fixed_x_point(
                executable, fixed, dynamic, buckets, population, operations,
                trials, family_seed(master, SEED_TIMED + percent + 1000),
                percent, "churn")
            window = max(1, min(common - population,
                                max(1, fixed_safe.normalization_capacity // 100)))
            paired_fixed_x_point(
                executable, fixed, dynamic, buckets, population, window, trials,
                family_seed(master, SEED_TIMED + percent + 2000), percent,
                "insert")
            paired_fixed_x_point(
                executable, fixed, dynamic, buckets, population, window, trials,
                family_seed(master, SEED_TIMED + percent + 3000), percent,
                "delete")
            total_queries = max(
                fpr_query_count(
                    executable, fixed, buckets, population, master, smoke,
                    interface="dynamic", max_expansions=3,
                    dynamic_size=steady_state_size(fixed)),
                fpr_query_count(
                    executable, dynamic, buckets, population, master, smoke,
                    interface="dynamic", max_expansions=3,
                    dynamic_size=steady_state_size(dynamic)))
            per_trial = max(1, math.ceil(total_queries / trials))
            paired_fixed_x_point(
                executable, fixed, dynamic, buckets, population, per_trial,
                trials, family_seed(master, SEED_FPR_MEASURE + percent), percent,
                "lookup", workload="fpr", query_set="absent")


def study_threaded(executable: Path, instrumented: Path | None, master: int,
                   smoke: bool, cpu_list: str) -> None:
    cpus = [entry for entry in cpu_list.split(",") if entry]
    maximum = len(cpus)
    main_counts = {1, max(1, maximum // 2), maximum}
    supporting = set()
    value = 1
    while value <= maximum:
        supporting.add(value)
        value *= 2
    counts = sorted(main_counts | supporting)
    nominal_slots = 4096 if smoke else REPORT_SLOTS
    final_front_buckets = (nominal_slots + 51) // 52
    buckets = max(1, (final_front_buckets + 7) // 8)
    fixed_safe = calibrate_safe_population(
        executable, "bcf52t", buckets, master, smoke, "dynamic", 3)
    x_safe = calibrate_safe_population(
        executable, "bcf52tx", buckets, master, smoke, "dynamic", 3)
    population = max(1, min(fixed_safe.population, x_safe.population) * 95 // 100)
    for threads in counts:
        selected = ",".join(cpus[:threads])
        print(f"thread_point threads={threads} role="
              f"{'main' if threads in main_counts else 'supporting'} "
              f"population={population} cpu_list={selected}")
        for operation, skew in (("mixed", "uniform"), ("lookup", "hot"),
                                ("churn", "hot")):
            # Hot-front keys are geometry-relative, so construct them only
            # after the managed handle has been warmed to its final level.
            # Uniform X traffic retains its mixed-width growth history.
            dynamic_size = "history" if skew == "uniform" else "max"
            # A one-front contention fixture is bounded by that ownership
            # domain rather than by whole-filter capacity. Keep a small stable
            # duplicate-free set, with at least one key per worker.
            point_population = (population if skew == "uniform" else
                                max(32, threads))
            operation_count = 10_000 if smoke else 1_000_000
            trial_count = 2 if smoke else REPORT_THREADED_TRIALS
            pairs: list[tuple[float, float]] = []
            rows_by_variant: dict[str, list[dict[str, str]]] = {
                "bcf52t": [], "bcf52tx": []}
            order_domain = threads * 131 + sum(ord(character) for character in
                                               f"{operation}:{skew}")
            for trial in range(trial_count):
                order = ["bcf52t", "bcf52tx"]
                random.Random(mix64(master + trial + order_domain)).shuffle(order)
                rows: dict[str, dict[str, str]] = {}
                for variant in order:
                    variant_size = (steady_state_size(variant)
                                    if skew == "uniform" else dynamic_size)
                    arguments = [
                        "--workload", "concurrent", "--operation", operation,
                        "--variant", variant, "--interface", "dynamic",
                        "--dynamic-size", variant_size, "--max-expansions", "3",
                        "--buckets", str(buckets), "--items", str(point_population),
                        "--operations", str(operation_count), "--threads",
                        str(threads), "--trials", "1", "--trial-offset",
                        str(trial), "--seed", str(master), "--key-schedule",
                        "permutation", "--cpu-list", selected, "--front-skew",
                        skew, "--latency-sample", str(100 if smoke else 2_000),
                        "--latency-batch", "2" if operation == "churn" else "1",
                        "--pmu", PMU_MODE,
                    ]
                    row = command_row(executable, arguments)
                    if row.get("status") != "BCF_OK" or \
                            int(row.get("state_level", "-1")) != 3 or \
                            int(row["completed"]) != operation_count:
                        raise RuntimeError(
                            f"invalid threaded trial state for {variant}")
                    rows[variant] = row
                    rows_by_variant[variant].append(row)
                pairs.append((float(rows["bcf52tx"]["successful_mops"]),
                              float(rows["bcf52t"]["successful_mops"])))
            median, low, high = bootstrap_ratio_interval(
                pairs, mix64(master ^ order_domain))
            print(f"thread_summary operation={operation} skew={skew} "
                  f"threads={threads} population={point_population} "
                  f"trials={trial_count} tx_over_t_median={median:.9g} "
                  f"tx_over_t_ci95=[{low:.9g},{high:.9g}]")
            for variant in ("bcf52t", "bcf52tx"):
                variant_rows = rows_by_variant[variant]
                print(f"thread_variant_summary variant={variant} "
                      f"operation={operation} skew={skew} threads={threads} "
                      f"successful_mops_q50="
                      f"{statistics.median(float(row['successful_mops']) for row in variant_rows):.9g} "
                      f"latency_p99_us_q50="
                      f"{statistics.median(float(row['latency_p99_us']) for row in variant_rows):.9g} "
                      f"latency_batch={variant_rows[0]['latency_batch']}")
            if instrumented is not None:
                for variant in ("bcf52t", "bcf52tx"):
                    variant_size = (steady_state_size(variant)
                                    if skew == "uniform" else dynamic_size)
                    command_row(instrumented, [
                        "--workload", "concurrent", "--operation", operation,
                        "--variant", variant, "--interface", "dynamic",
                        "--dynamic-size", variant_size, "--max-expansions", "3",
                        "--buckets", str(buckets), "--items", str(point_population),
                        "--operations", str(operation_count), "--threads",
                        str(threads), "--trials", "1", "--seed", str(master),
                        "--key-schedule", "permutation", "--cpu-list", selected,
                        "--front-skew", skew, "--latency-sample",
                        str(100 if smoke else 2_000), "--latency-batch",
                        "2" if operation == "churn" else "1", "--pmu", "none",
                    ])


def reference_row(executable: Path, variant: str, slots: int, population: int,
                  operations: int, operation: str, seed: int,
                  trial_offset: int = 0, query_set: str = "present",
                  stream_insert: bool = False) -> dict[str, str]:
    arguments = [
        str(executable), "--variant", variant, "--operation", operation,
        "--query-set", query_set, "--slots", str(slots), "--items",
        str(population), "--operations", str(operations), "--trials", "1",
        "--seed", str(seed), "--trial-offset", str(trial_offset),
    ]
    if stream_insert:
        arguments += ["--stream-insert", "1"]
    output = run(arguments)
    rows = parse_kv(output)
    if len(rows) != 1:
        raise RuntimeError("reference adapter did not emit exactly one result")
    return rows[0]


def draugr_row(executable: Path, variant: str, fronts: int, population: int,
               operations: int, operation: str, seed: int,
               trial_offset: int = 0, query_set: str = "present",
               workload: str = "throughput", interface: str = "static",
               canonical_domain: int = 0, max_expansions: int = 0,
               dynamic_size: str = "auto", initial_state: str = "populated",
               batch_size: int = 64, merge_mode: str = "public",
               kernel: str = "auto",
               pmu: str | None = None, merge_inputs: str = "paired",
               max_owned_bytes: int = 0) -> dict[str, str]:
    selected_operation = "insert" if operation == "merge" else operation
    arguments = [
        "--variant", variant, "--workload", workload, "--operation", selected_operation,
        "--query-set", query_set, "--interface", interface, "--buckets",
        str(fronts), "--items", str(population), "--operations", str(operations),
        "--trials", "1", "--trial-offset", str(trial_offset), "--seed", str(seed),
        "--key-schedule", "permutation", "--initial-state", initial_state,
        "--max-expansions", str(max_expansions), "--dynamic-size", dynamic_size,
        "--batch-size", str(batch_size), "--merge-mode", merge_mode,
        "--pmu", PMU_MODE if pmu is None else pmu, "--kernel", kernel,
    ]
    if merge_inputs != "paired":
        arguments += ["--merge-inputs", merge_inputs]
    if max_owned_bytes:
        arguments += ["--max-owned-bytes", str(max_owned_bytes)]
    if canonical_domain:
        arguments += ["--canonical-domain", str(canonical_domain)]
    return command_row(executable, arguments)


def paired_fixed_x_point(executable: Path, fixed: str, dynamic: str,
                         buckets: int, population: int, operations: int,
                         trials: int, master: int, percent: int,
                         operation: str, workload: str = "throughput",
                         query_set: str = "present", level: int = 3) -> None:
    """Run one fixed/X point as randomized, schedule-identical trial pairs."""
    pairs: list[tuple[float, float]] = []
    rows_by_variant: dict[str, list[dict[str, str]]] = {
        fixed: [], dynamic: []}
    order_domain = sum(ord(character) for character in
                       f"{fixed}:{operation}:{workload}:{query_set}:{percent}")
    for trial in range(trials):
        order = [fixed, dynamic]
        random.Random(mix64(master + trial + order_domain)).shuffle(order)
        rows: dict[str, dict[str, str]] = {}
        for variant in order:
            row = draugr_row(
                executable, variant, buckets, population, operations,
                operation, master, trial, query_set, workload=workload,
                interface="dynamic" if level != 0 else "static",
                max_expansions=3 if level != 0 else 0,
                dynamic_size=steady_state_size(variant)
                if level != 0 else "auto")
            level_ok = level == 0 or int(row.get("state_level", "-1")) == level
            if row.get("status") != "BCF_OK" or not level_ok or \
                    int(row["completed"]) != operations:
                raise RuntimeError(
                    f"invalid fixed/X trial state for {variant} {operation}")
            if operation in ("insert", "delete", "churn") and \
                    int(row["successes"]) != operations:
                raise RuntimeError(
                    f"fixed/X mutation did not complete for {variant}")
            rows[variant] = row
            rows_by_variant[variant].append(row)
        assert_paired_schedules(
            {"reference": rows[fixed], "draugr": rows[dynamic]}, operation)
        if level != 0 and rows[fixed].get("state_front_buckets") != \
                rows[dynamic].get("state_front_buckets"):
            raise RuntimeError("fixed/X paired geometries differ")
        pairs.append((float(rows[dynamic]["attempt_mops"]),
                      float(rows[fixed]["attempt_mops"])))
    median, low, high = bootstrap_ratio_interval(
        pairs, mix64(master ^ order_domain))
    print(f"fixed_x_summary fixed={fixed} dynamic={dynamic} level={level} "
          f"population_percent={percent} population={population} "
          f"workload={workload} operation={operation} query_set={query_set} "
          f"trials={trials} x_over_fixed_median={median:.9g} "
          f"x_over_fixed_ci95=[{low:.9g},{high:.9g}]")
    if operation == "lookup" and workload == "throughput":
        for variant in (fixed, dynamic):
            back = [float(row["trace_distinct_back_buckets_per_op"])
                    for row in rows_by_variant[variant]]
            queries = [float(row["trace_back_queries_per_op"])
                       for row in rows_by_variant[variant]]
            print(f"fixed_x_trace variant={variant} level={level} "
                  f"population_percent={percent} query_set={query_set} "
                  f"distinct_back_q50={statistics.median(back):.9g} "
                  f"back_queries_q50={statistics.median(queries):.9g}")


def paired_batch_point(executable: Path, variant: str, buckets: int,
                       population: int, operations: int, trials: int,
                       master: int, operation: str, query_set: str) -> None:
    """Compare scalar and batch-64 with randomized paired execution order."""
    pairs: list[tuple[float, float]] = []
    order_domain = sum(ord(character) for character in
                       f"{variant}:{operation}:{query_set}")
    for trial in range(trials):
        order = [("throughput", 1), ("batch", 64)]
        random.Random(mix64(master + trial + order_domain)).shuffle(order)
        rows: dict[str, dict[str, str]] = {}
        for workload, batch_size in order:
            row = draugr_row(
                executable, variant, buckets, population, operations,
                operation, master, trial, query_set, workload=workload,
                interface="dynamic", max_expansions=3,
                dynamic_size=steady_state_size(variant), batch_size=batch_size)
            if row.get("status") != "BCF_OK" or \
                    int(row.get("state_level", "-1")) != 3 or \
                    int(row["completed"]) != operations:
                raise RuntimeError(
                    f"invalid scalar/batch trial state for {variant}")
            if operation in ("insert", "delete") and \
                    int(row["successes"]) != operations:
                raise RuntimeError(
                    f"scalar/batch mutation did not complete for {variant}")
            rows[workload] = row
        assert_paired_schedules(
            {"reference": rows["throughput"], "draugr": rows["batch"]},
            operation)
        pairs.append((float(rows["batch"]["attempt_mops"]),
                      float(rows["throughput"]["attempt_mops"])))
    median, low, high = bootstrap_ratio_interval(
        pairs, mix64(master ^ order_domain))
    print(f"batch_summary variant={variant} level=3 population={population} "
          f"operation={operation} query_set={query_set} trials={trials} "
          f"batch_size=64 speedup_median={median:.9g} "
          f"speedup_ci95=[{low:.9g},{high:.9g}]")


def reference_fpr_query_count(executable: Path, variant: str, slots: int,
                              population: int, master: int, smoke: bool) -> int:
    minimum = 10_000 if smoke else 1_000_000
    maximum = 100_000 if smoke else FPR_MAX_QUERIES
    row = reference_row(executable, variant, slots, population, minimum, "fpr",
                        family_seed(master, SEED_FPR_PILOT))
    hits = int(row["false_positives"])
    if hits == 0:
        return maximum
    return min(maximum, max(minimum, math.ceil(minimum * 1000 / hits)))


def calibrate_reference(executable: Path, variant: str, slots: int,
                        master: int, smoke: bool) -> SafePoint:
    discovery = 8 if smoke else REPORT_DISCOVERY_TRIALS
    certification = 12 if smoke else 300
    if smoke:
        cap = 50_000
    else:
        # Calibration streams keys and does not measure throughput. The
        # longest-width capacity is a normalization denominator, not a hard
        # limit, so allow twice that many attempts to observe actual failure.
        probe = reference_row(executable, variant, slots, 1, 1, "insert",
                              family_seed(master, SEED_CALIBRATION),
                              stream_insert=True)
        cap = min(1 << 30, max(2, 2 * int(probe["normalization_capacity"])))
    discovered = [
        int(reference_row(executable, variant, slots, 1, cap, "insert",
                          family_seed(master, SEED_CALIBRATION), trial,
                          stream_insert=True)["successes"])
        for trial in range(discovery)
    ]
    candidate = min(discovered)
    if smoke:
        candidate = max(1, candidate * 4 // 5)
    else:
        candidate = max(1, candidate * 98 // 100)
    seed = family_seed(master, SEED_CERTIFY)
    for round_number in range(3):
        failures: list[int] = []
        capacity = 0
        for trial in range(certification):
            row = reference_row(executable, variant, slots, 1, candidate,
                                "insert", seed,
                                round_number * certification + trial,
                                stream_insert=True)
            capacity = int(row["normalization_capacity"])
            if int(row["successes"]) != candidate:
                failures.append(int(row["successes"]))
                break
        if not failures:
            return SafePoint(candidate, capacity)
        candidate = min(candidate * 98 // 100, min(failures) - 1)
        if candidate <= 0:
            break
    raise RuntimeError(f"could not certify reference safe population for {variant}")


def bootstrap_ratio_interval(pairs: list[tuple[float, float]], seed: int) -> tuple[float, float, float]:
    ratios = [left / right for left, right in pairs if right > 0.0]
    if not ratios:
        raise RuntimeError("no valid paired ratios")
    generator = random.Random(seed)
    estimates = []
    for _ in range(10_000):
        sample = [ratios[generator.randrange(len(ratios))] for _ in ratios]
        estimates.append(statistics.median(sample))
    estimates.sort()
    return statistics.median(ratios), estimates[249], estimates[9749]


def assert_paired_schedules(rows: dict[str, dict[str, str]],
                            operation: str) -> None:
    reference = rows["reference"]
    draugr = rows["draugr"]
    if reference.get("operation_digest") != draugr.get("operation_digest"):
        raise RuntimeError(f"paired {operation} operation schedules differ")
    if operation != "insert" and \
            reference.get("population_digest") != draugr.get("population_digest"):
        raise RuntimeError(f"paired {operation} populations differ")


def qualify_large_reference_point(draugr: Path, reference: Path, variant: str,
                                  minibuckets: int, remainder_bits: int,
                                  reference_safe: SafePoint,
                                  draugr_safe: SafePoint, master: int,
                                  isa: str) -> None:
    """Transfer cache-scale safe fractions and certify the 2^30 point.

    Any failure suppresses timing at the large geometry. This avoids using a
    fresh 300-trial failure calibration whose cost would dominate the report,
    while preserving a separate 20-seed validation family.
    """
    slots = 1 << 30
    seed = family_seed(master, SEED_CERTIFY ^ slots)
    reference_probe = reference_row(reference, variant, slots, 1, 1, "insert", seed)
    reference_capacity = int(reference_probe["normalization_capacity"])
    canonical_domain = int(reference_probe["range"])
    fronts = (reference_capacity + minibuckets - 1) // minibuckets
    draugr_probe = draugr_row(
        draugr, variant, fronts, 1, 1, "insert", seed,
        canonical_domain=canonical_domain, initial_state="empty", kernel=isa)
    draugr_capacity = int(draugr_probe["normalization_capacity"])
    reference_target = math.floor(reference_capacity * reference_safe.load)
    draugr_target = math.floor(draugr_capacity * draugr_safe.load)
    common = min(reference_target, draugr_target)
    insert_pairs: list[tuple[float, float]] = []
    for trial in range(20):
        order = ["reference", "draugr"]
        random.Random(mix64(seed + trial)).shuffle(order)
        rows: dict[str, dict[str, str]] = {}
        for implementation in order:
            if implementation == "reference":
                rows[implementation] = reference_row(
                    reference, variant, slots, 1, common, "insert", seed, trial)
            else:
                rows[implementation] = draugr_row(
                    draugr, variant, fronts, 1, common, "insert", seed, trial,
                    canonical_domain=canonical_domain, initial_state="empty",
                    kernel=isa)
        if (int(rows["reference"]["successes"]) != common or
                int(rows["draugr"]["successes"]) != common):
            print(f"reference_large_suppressed isa={isa} variant={variant} "
                  f"reason=transferred_population_failed trial={trial}")
            return
        assert_paired_schedules(rows, "insert")
        insert_pairs.append((float(rows["draugr"]["attempt_mops"]),
                             float(rows["reference"]["attempt_mops"])))
    median, low, high = bootstrap_ratio_interval(insert_pairs, mix64(seed))
    print(f"reference_large_qualified isa={isa} variant={variant} slots={slots} "
          f"fronts={fronts} population={common} validation_trials=20 "
          f"insert_ratio_median={median:.9g} insert_ratio_ci95="
          f"[{low:.9g},{high:.9g}]")

    timed_seed = family_seed(master, SEED_TIMED ^ slots)
    operations = 10_000_000
    large_operations = (("lookup", "present"), ("lookup", "absent"),
                        ("delete", "present"))
    for operation, query_set in large_operations:
        pairs: list[tuple[float, float]] = []
        count = common if operation == "delete" else operations
        for trial in range(20):
            order = ["reference", "draugr"]
            random.Random(mix64(timed_seed + trial + len(query_set))).shuffle(order)
            rows: dict[str, dict[str, str]] = {}
            for implementation in order:
                if implementation == "reference":
                    rows[implementation] = reference_row(
                        reference, variant, slots, common, count, operation,
                        timed_seed, trial, query_set)
                else:
                    rows[implementation] = draugr_row(
                        draugr, variant, fronts, common, count, operation,
                        timed_seed, trial, query_set,
                        canonical_domain=canonical_domain, kernel=isa)
            assert_paired_schedules(rows, operation)
            pairs.append((float(rows["draugr"]["attempt_mops"]),
                          float(rows["reference"]["attempt_mops"])))
        median, low, high = bootstrap_ratio_interval(
            pairs, mix64(timed_seed ^ len(operation) ^ len(query_set)))
        print(f"reference_summary isa={isa} variant={variant} point=large-common "
              f"operation={operation} query_set={query_set} population={common} "
              f"paired_ratio_median={median:.9g} "
              f"paired_ratio_ci95=[{low:.9g},{high:.9g}]")
    merge_pairs: list[tuple[float, float]] = []
    per_input = max(1, common // 2)
    for trial in range(20):
        reference_merge = reference_row(
            reference, variant, slots, per_input, 1, "merge", timed_seed, trial)
        draugr_merge = draugr_row(
            draugr, variant, fronts, per_input, 1, "merge", timed_seed, trial,
            workload="merge", canonical_domain=canonical_domain,
            merge_mode="direct-ordered", kernel=isa)
        assert_paired_schedules(
            {"reference": reference_merge, "draugr": draugr_merge}, "merge")
        merge_pairs.append((float(draugr_merge["attempt_mops"]),
                            float(reference_merge["attempt_mops"])))
    median, low, high = bootstrap_ratio_interval(merge_pairs, mix64(timed_seed ^ 0x4D45524745))
    print(f"reference_summary isa={isa} variant={variant} point=large-common "
          f"operation=merge query_set=present population={2 * per_input} "
          f"paired_ratio_median={median:.9g} "
          f"paired_ratio_ci95=[{low:.9g},{high:.9g}]")

    reference_samples = reference_fpr_query_count(
        reference, variant, slots, common, master ^ slots, False)
    draugr_samples = fpr_query_count(
        draugr, variant, fronts, common, master ^ slots, False,
        canonical_domain=canonical_domain)
    reference_row(reference, variant, slots, common, reference_samples, "fpr",
                  family_seed(master, SEED_FPR_MEASURE ^ slots))
    draugr_row(draugr, variant, fronts, common, draugr_samples, "lookup",
               family_seed(master, SEED_FPR_MEASURE ^ slots), workload="fpr",
               query_set="absent", canonical_domain=canonical_domain,
               kernel=isa)


def study_reference(draugr: Path, reference: Path, master: int,
                    smoke: bool, isa: str, variant_filter: str = "all",
                    include_large: bool = False) -> None:
    slots = 4096 if smoke else REPORT_SLOTS
    trials = 3 if smoke else REPORT_TRIALS
    point_operations = 20_000 if smoke else 1_000_000
    timed_seed = family_seed(master, SEED_TIMED)
    for variant, minibuckets, remainder_bits in (
            ("bcf53", 53, 8), ("bcf36", 36, 16)):
        if variant_filter != "all" and variant != variant_filter:
            continue
        reference_safe = calibrate_reference(reference, variant, slots, master, smoke)
        canonical_domain = reference_safe.normalization_capacity << remainder_bits
        # Match the authors' front geometry. Their artifact allocates a larger
        # backyard tail, so actual bytes are emitted and never inferred from
        # the nominal slot argument.
        fronts = (reference_safe.normalization_capacity + minibuckets - 1) // minibuckets
        draugr_safe = calibrate_safe_population(
            draugr, variant, fronts, master, smoke,
            canonical_domain=canonical_domain)
        common = min(reference_safe.population, draugr_safe.population)
        print(f"reference_geometry isa={isa} variant={variant} slots={slots} "
              f"fronts={fronts} canonical_domain={canonical_domain} "
              f"reference_safe={reference_safe.population} "
              f"draugr_safe={draugr_safe.population} common={common}")
        point_operations_to_run = (
            ("insert", "present"), ("lookup", "present"),
            ("lookup", "absent"), ("delete", "present"))

        # Own-safe-load rows describe what each implementation delivers at its
        # independently qualified operating point. They are not paired-speed
        # comparisons because the populations intentionally differ.
        for implementation, population in (
                ("reference", reference_safe.population),
                ("draugr", draugr_safe.population)):
            for operation, query_set in point_operations_to_run:
                for trial in range(trials):
                    if implementation == "reference":
                        reference_row(reference, variant, slots,
                                      1 if operation == "insert" else population,
                                      population if operation in ("insert", "delete")
                                      else point_operations,
                                      operation, timed_seed, trial, query_set)
                    else:
                        draugr_row(
                            draugr, variant, fronts,
                            1 if operation == "insert" else population,
                            population if operation in ("insert", "delete")
                            else point_operations, operation, timed_seed, trial,
                            query_set, canonical_domain=canonical_domain,
                            initial_state="empty" if operation == "insert"
                            else "populated", kernel=isa)

            fpr_samples = (reference_fpr_query_count(
                reference, variant, slots, population, master, smoke)
                if implementation == "reference" else fpr_query_count(
                    draugr, variant, fronts, population, master, smoke,
                    canonical_domain=canonical_domain))
            if implementation == "reference":
                fpr_row = reference_row(
                    reference, variant, slots, population, fpr_samples,
                    "fpr", family_seed(master, SEED_FPR_MEASURE))
                reference_row(reference, variant, slots, max(1, population // 2),
                              1, "merge", timed_seed)
            else:
                fpr_row = draugr_row(
                    draugr, variant, fronts, population, fpr_samples,
                    "lookup", family_seed(master, SEED_FPR_MEASURE),
                    workload="fpr", query_set="absent",
                    canonical_domain=canonical_domain, kernel=isa)
                draugr_row(draugr, variant, fronts, max(1, population // 2),
                           1, "merge", timed_seed, workload="merge",
                           canonical_domain=canonical_domain,
                           merge_mode="direct-ordered", kernel=isa)
            samples = int(fpr_row["completed"])
            false_positives = int(fpr_row["false_positives"])
            epsilon = false_positives / samples if false_positives else 0.0
            ci_low, ci_high = wilson95(false_positives, samples)
            allocated = int(fpr_row["allocated_bytes"])
            efficiency = (population * math.log2(1.0 / epsilon) /
                          (allocated * 8.0)) if epsilon > 0.0 else float("nan")
            print(f"reference_accuracy isa={isa} variant={variant} "
                  f"point=own-safe implementation={implementation} "
                  f"population={population} "
                  f"samples={samples} false_positives={false_positives} "
                  f"fpr={epsilon:.17g} ci95=[{ci_low:.17g},{ci_high:.17g}] "
                  f"allocated_bytes={allocated} "
                  f"bytes_per_record={allocated / population:.17g} "
                  f"space_efficiency={efficiency:.17g}")

        # Same-population paired blocks isolate implementation throughput.
        for operation, query_set in point_operations_to_run:
            pairs: list[tuple[float, float]] = []
            for trial in range(trials):
                order = ["draugr", "reference"]
                random.Random(mix64(master + trial + len(operation))).shuffle(order)
                rows: dict[str, dict[str, str]] = {}
                for implementation in order:
                    if implementation == "reference":
                        rows[implementation] = reference_row(
                            reference, variant, slots,
                            1 if operation == "insert" else common,
                            common if operation in ("insert", "delete")
                            else point_operations, operation, timed_seed, trial,
                            query_set)
                    else:
                        rows[implementation] = draugr_row(
                            draugr, variant, fronts,
                            1 if operation == "insert" else common,
                            common if operation in ("insert", "delete")
                            else point_operations, operation, timed_seed, trial,
                            query_set, canonical_domain=canonical_domain,
                            initial_state="empty" if operation == "insert"
                            else "populated", kernel=isa)
                assert_paired_schedules(rows, operation)
                pairs.append((float(rows["draugr"]["attempt_mops"]),
                              float(rows["reference"]["attempt_mops"])))
            median, low, high = bootstrap_ratio_interval(
                pairs, mix64(master ^ common ^ len(operation) ^ len(query_set)))
            print(f"reference_summary isa={isa} variant={variant} point=common "
                  f"operation={operation} query_set={query_set} population={common} "
                  f"paired_ratio_median={median:.9g} "
                  f"paired_ratio_ci95=[{low:.9g},{high:.9g}]")
        merge_pairs: list[tuple[float, float]] = []
        per_input = max(1, common // 2)
        for trial in range(trials):
            order = ["draugr", "reference"]
            random.Random(mix64(master + trial + 0x4D45524745)).shuffle(order)
            rows: dict[str, dict[str, str]] = {}
            for implementation in order:
                if implementation == "reference":
                    rows[implementation] = reference_row(
                        reference, variant, slots, per_input, 1, "merge",
                        timed_seed, trial)
                else:
                    rows[implementation] = draugr_row(
                        draugr, variant, fronts, per_input, 1, "merge",
                        timed_seed, trial, workload="merge",
                        canonical_domain=canonical_domain,
                        merge_mode="direct-ordered", kernel=isa)
            assert_paired_schedules(rows, "merge")
            merge_pairs.append((float(rows["draugr"]["attempt_mops"]),
                                float(rows["reference"]["attempt_mops"])))
        median, low, high = bootstrap_ratio_interval(
            merge_pairs, mix64(master ^ common ^ 0x4D45524745))
        print(f"reference_summary isa={isa} variant={variant} point=common "
              f"operation=merge query_set=present population={2 * per_input} "
              f"paired_ratio_median={median:.9g} "
              f"paired_ratio_ci95=[{low:.9g},{high:.9g}]")
        common_fpr_samples = max(
            reference_fpr_query_count(
                reference, variant, slots, common, master ^ common, smoke),
            fpr_query_count(
                draugr, variant, fronts, common, master ^ common, smoke,
                canonical_domain=canonical_domain))
        common_seed = family_seed(master, SEED_FPR_MEASURE ^ common)
        common_fpr = {
            "reference": reference_row(
                reference, variant, slots, common, common_fpr_samples,
                "fpr", common_seed),
            "draugr": draugr_row(
                draugr, variant, fronts, common, common_fpr_samples,
                "lookup", common_seed, workload="fpr", query_set="absent",
                canonical_domain=canonical_domain, kernel=isa),
        }
        assert_paired_schedules(common_fpr, "fpr")
        for implementation, row in common_fpr.items():
            samples = int(row["completed"])
            false_positives = int(row["false_positives"])
            epsilon = false_positives / samples if false_positives else 0.0
            ci_low, ci_high = wilson95(false_positives, samples)
            allocated = int(row["allocated_bytes"])
            efficiency = (common * math.log2(1.0 / epsilon) /
                          (allocated * 8.0)) if epsilon > 0.0 else float("nan")
            print(f"reference_accuracy isa={isa} variant={variant} "
                  f"point=common implementation={implementation} "
                  f"population={common} samples={samples} "
                  f"false_positives={false_positives} fpr={epsilon:.17g} "
                  f"ci95=[{ci_low:.17g},{ci_high:.17g}] "
                  f"allocated_bytes={allocated} "
                  f"bytes_per_record={allocated / common:.17g} "
                  f"space_efficiency={efficiency:.17g}")
        if not smoke and include_large:
            qualify_large_reference_point(
                draugr, reference, variant, minibuckets, remainder_bits,
                reference_safe, draugr_safe, master, isa)


def study_growth(executable: Path, instrumented: Path | None,
                 master: int, smoke: bool) -> None:
    # The growth driver checks metadata after every insertion, outside its
    # timed interval. At million-slot geometry that makes wall time far larger
    # than the measured growth events. This size still crosses all 3 levels.
    items = 100 if smoke else 1 << 14
    operations = 10_000 if smoke else REPORT_GROWTH_SLOTS * 3 // 4
    trials = 2 if smoke else REPORT_THREADED_TRIALS
    nominal_slots = 4096 if smoke else REPORT_GROWTH_SLOTS
    for fixed, dynamic, minibuckets in (("bcf53", "bcf53x", 53),
                                        ("bcf36", "bcf36x", 36),
                                        ("bcf52t", "bcf52tx", 52)):
        final_front_buckets = (nominal_slots + minibuckets - 1) // minibuckets
        buckets = max(1, (final_front_buckets + 7) // 8)
        pairs: list[tuple[float, float]] = []
        order_domain = sum(ord(character) for character in fixed)
        for trial in range(trials):
            order = [fixed, dynamic]
            random.Random(mix64(master + trial + order_domain)).shuffle(order)
            rows: dict[str, dict[str, str]] = {}
            for variant in order:
                rows[variant] = command_row(executable, [
                    "--workload", "growth", "--operation", "insert",
                    "--variant", variant, "--interface", "dynamic",
                    "--buckets", str(buckets), "--items", str(items),
                    "--operations", str(operations), "--trials", "1",
                    "--trial-offset", str(trial), "--seed", str(master),
                    "--max-expansions", "3", "--key-schedule", "permutation",
                    "--pmu", PMU_MODE,
                ])
                if rows[variant].get("status") != "BCF_OK" or \
                        int(rows[variant].get("state_level", "-1")) != 3:
                    raise RuntimeError(f"invalid growth trial for {variant}")
            assert_paired_schedules(
                {"reference": rows[fixed], "draugr": rows[dynamic]},
                "growth")
            pairs.append((float(rows[dynamic]["attempt_mops"]),
                          float(rows[fixed]["attempt_mops"])))
        median, low, high = bootstrap_ratio_interval(
            pairs, mix64(master ^ order_domain))
        print(f"growth_summary fixed={fixed} dynamic={dynamic} trials={trials} "
              f"x_over_fixed_attempt_median={median:.9g} "
              f"x_over_fixed_attempt_ci95=[{low:.9g},{high:.9g}]")
        if instrumented is not None:
            for variant in (fixed, dynamic):
                command_row(instrumented, [
                    "--workload", "growth", "--operation", "insert",
                    "--variant", variant, "--interface", "dynamic",
                    "--buckets", str(buckets), "--items", str(items),
                    "--operations", str(operations), "--trials", "1",
                    "--seed", str(master), "--max-expansions", "3",
                    "--key-schedule", "permutation", "--pmu", "none",
                ])


@dataclass(frozen=True)
class MergeCase:
    name: str
    per_front: int
    target: int | None  # None requires terminal FULL
    fronts: int = 512
    seed: int = 42
    inputs: str = "paired"
    capped: bool = False
    static_mode: str = ""
    runs: int = 0
    direct_fronts: int = 0
    sparse: int = 0
    x_current: int = 0
    delta: int = 0
    replay: int = 0
    direct_full: int = 0
    replay_full: int = 0
    history: bool = False


def merge_cases(variant: str) -> Iterable[MergeCase]:
    # The seeds are part of the fixtures. A different stream can change the
    # geometry reached during construction or make a failed candidate fit.
    x = variant.endswith("x")
    small = "36" in variant
    dense = 24 if small else 49
    medium = 18 if small else 32
    yield MergeCase("static-public", dense, 1, static_mode="public")
    if not x:
        for mode in ("reinsert", "direct-ordered", "direct-shuffled"):
            yield MergeCase("static-" + mode, dense, 1, static_mode=mode)
    yield MergeCase("same", 5, 0, x_current=int(x), replay=int(not x))
    yield MergeCase("delta", 23 if small else 45, 0, inputs="delta",
                    delta=1, x_current=int(x))
    for inputs in ("delta8", "delta256"):
        yield MergeCase(inputs, 23 if small else 45, 0, inputs=inputs, delta=1, x_current=int(x))
    sparse = variant != "bcf36"
    yield MergeCase("unequal", 5, 2, inputs="right-max",
                    sparse=int(sparse), replay=int(not sparse))
    yield MergeCase("exhausted", medium, None, x_current=int(x),
                    direct_full=int(x), replay=int(x), replay_full=int(x))
    if x:
        # Real growth histories yield a mixture of retained widths.
        yield MergeCase("tagged", 135 if small else 218, 3, fronts=2,
                        seed=44 if variant == "bcf52tx" else 47, history=True, x_current=1)
        blocked_seed = {"bcf36x": 132, "bcf53x": 51, "bcf52tx": 42}
        yield MergeCase("tagged-exhausted", 135 if small else 218, None, fronts=2,
                        seed=blocked_seed[variant], history=True, x_current=1,
                        direct_full=1, replay=1, replay_full=1)
        yield MergeCase("tagged-delta", 227 if small else 387, 3, fronts=2,
                        seed=52 if variant == "bcf53x" else 45, history=True,
                        inputs="delta8", delta=1, x_current=1)
        yield MergeCase("saturated", 29 if small else 53, 1, inputs="saturated",
                        x_current=2, direct_full=1, replay=1, replay_full=1)
        yield MergeCase("next", dense, 1, x_current=2, direct_full=1,
                        replay=1, replay_full=1)
        yield MergeCase("self", medium, 1, inputs="self", x_current=2,
                        direct_full=1, replay=1, replay_full=1)
        yield MergeCase("relocate", 31 if small else 55, 1, fronts=32,
                        x_current=2, direct_full=1, replay=1, replay_full=1)
        seed = {"bcf36x": 45, "bcf53x": 56, "bcf52tx": 109}[variant]
        yield MergeCase("skip", 31 if small else 55, 2, fronts=32, seed=seed,
                        x_current=2, sparse=1, direct_full=2, replay=2, replay_full=2)
        return
    yield MergeCase("flow", 28 if small else 53, 1, runs=1)
    yield MergeCase("delta-relocate", 30 if small else 53, 0,
                    fronts=128 if small else 512, inputs="delta", delta=1)
    yield MergeCase("delta-cut", 30 if small else 55, 1,
                    fronts=64 if variant == "bcf52t" else 128, seed=44,
                    inputs="delta", delta=1, runs=1, direct_full=1, replay=1, replay_full=1)
    rebuild_load = {"bcf36": 26, "bcf53": 48, "bcf52t": 47}
    yield MergeCase("delta-rebuild", rebuild_load[variant], 0,
                    fronts=1024, seed=42 if small else 43, inputs="delta8", delta=1)
    yield MergeCase("delta-grow", 27 if small else 49, 1, fronts=1024,
                    inputs="delta8", delta=1, runs=1, direct_full=1, replay=1, replay_full=1)
    yield MergeCase("empty-tail", 16 if small else 29, 1, fronts=32,
                    runs=1, replay=1, replay_full=1)
    yield MergeCase("forest", medium, 1, runs=1)
    yield MergeCase("simple-cycle", 21 if small else 42, 1, fronts=8192, runs=1)
    yield MergeCase("cyclic", dense, 1, runs=1)
    yield MergeCase("saturated", 29 if small else 53, 1, inputs="saturated", runs=1)
    yield MergeCase("self", medium, 1, inputs="self", runs=1)
    yield MergeCase("capped-replay", medium, 1, capped=True, replay=1)
    if small:
        yield MergeCase("skip", 31, 2, fronts=24, runs=1, direct_full=1,
                        replay=2, replay_full=1)
    else:
        yield MergeCase("capped-fronts", dense, 1, capped=True, direct_fronts=1)
        yield MergeCase("capped-skip", 55, 2, fronts=32, capped=True,
                        direct_fronts=1, sparse=1, direct_full=1, replay=1, replay_full=1)
        if variant == "bcf53":
            yield MergeCase("recover", 53, 1, fronts=24, seed=43, capped=True,
                            direct_fronts=1, direct_full=1, replay=1)
        else:
            yield MergeCase("recover", 57, 1, fronts=8, seed=44, capped=True,
                            direct_fronts=1, direct_full=1, replay=1)
            yield MergeCase("skip", 57, 2, fronts=32, runs=1, sparse=1,
                            direct_full=1, replay=1, replay_full=1)


def check_merge_case(case: MergeCase, variant: str, row: dict[str, str],
                     diagnostic: bool) -> list[str]:
    """Reject bad measurements, but report a change of route as coverage drift."""
    differences = []

    def observe(key: str, expected: object) -> None:
        if row.get(key) != str(expected):
            differences.append(f"{key}={row.get(key, 'missing')}(expected={expected})")

    def require(key: str, expected: object) -> None:
        if row.get(key) != str(expected):
            raise RuntimeError(f"{variant}/{case.name}: expected {key}={expected}, "
                               f"got {row.get(key)}")

    count = case.fronts * case.per_front
    require("variant", variant)
    require("interface", "static" if case.static_mode else "dynamic")
    require("source_mode", case.static_mode or "public")
    require("source_inputs", case.inputs)
    require("source_cap", 100_000_000 if case.capped else 0)
    level = 3 if case.history else 0
    observe("source_left_level", level)
    observe("source_right_level", 2 if case.inputs == "right-max" else level)
    require("status", "BCF_ERR_FULL" if case.target is None else "BCF_OK")
    right = count // {"delta8": 8, "delta": 64, "delta256": 256}.get(case.inputs, 1)
    require("completed", 0 if case.target is None else count + right)
    if case.inputs == "self":
        require("operation_digest", row["population_digest"])
    if not case.static_mode and case.target is not None:
        observe("state_level", case.target)
    if case.static_mode or not diagnostic:
        return differences
    # X delta is a shortcut within the equal-level direct attempt.
    direct = case.runs + case.direct_fronts + case.sparse + case.x_current
    if not variant.endswith("x"):
        direct += case.delta
    for field, expected in dict(
            delta=case.delta, runs=case.runs, fronts=case.direct_fronts, sparse=case.sparse,
            x_current=case.x_current, direct_attempts=direct,
            direct_successes=direct - case.direct_full, direct_full=case.direct_full,
            replay_attempts=case.replay, replay_full=case.replay_full,
            candidates=direct + case.replay, left_records=count, right_records=right,
            levels=1 if case.history or case.inputs == "right-max" else (case.target or 0) + 1,
            target_full=case.replay_full).items():
        observe("path_" + field, expected)
    if case.name == "saturated" and variant.endswith("x"):
        positive_slots = 2 * case.fronts * (1 if "36" in variant else 2)
        observe("path_source_back", positive_slots)
        observe("path_back_decoded", positive_slots)
    elif case.name == "saturated":
        # Each physical index belongs to at most one tile per choice.
        scale = (case.fronts + 7) // 8 // 8
        addresses = {(f // 64, b) for f in range(case.fronts)
                     for b in (f // 8, f // 64 + f % 8 * (scale + 1))}
        observe("path_back_scans", 2 * len(addresses))
        observe("path_source_back", 2 * case.fronts * (1 if variant == "bcf36" else 2))
    if case.name == "empty-tail":
        observe("path_tail", 0)
    if case.name == "forest":
        observe("path_cores", 0)
    if case.delta:
        rebuild = case.name in ("delta-rebuild", "delta-grow")
        observe("path_delta_rebuilds", int(rebuild))
        if not variant.endswith("x") and not rebuild:
            observe("path_base_back_decoded", 0)
    positive = {"relocate": ("x_moves",),
                "tagged": ("x_searches", "x_reassigned"),
                "tagged-delta": ("x_capped", "x_reassigned"),
                "tagged-exhausted": ("x_searches", "max_rank"),
                "flow": ("flow_calls",),
                "delta-relocate": ("delta_moves",),
                "delta-cut": ("infeasible",),
                "delta-rebuild": ("base_back_decoded",),
                "delta-grow": ("infeasible", "base_back_decoded"),
                "simple-cycle": ("simple_cycles",),
                "forest": ("tail", "peeled"),
                "cyclic": ("source_back", "tail", "splits", "aliases",
                           "combined", "cores", "certified")}
    fields = positive.get(case.name, ())
    if case.delta:
        fields += ("touched", "cloned_bytes")
    for field in fields:
        if int(row.get("path_" + field, "0")) <= 0:
            differences.append(f"path_{field}={row.get('path_' + field, 'missing')}(expected>0)")
    return differences


def study_merge_paths(executable: Path, instrumented: Path) -> None:
    total = changed = 0
    for variant in ("bcf53", "bcf36", "bcf52t", "bcf53x", "bcf36x", "bcf52tx"):
        for case in merge_cases(variant):
            print(f"merge_fixture variant={variant} case={case.name} seed={case.seed}")
            rows = []
            drift = False
            for role, binary in (("production", executable), ("diagnostic", instrumented)):
                print(f"merge_execution build={role}")
                row = draugr_row(
                    binary, variant, case.fronts, case.fronts * case.per_front,
                    1, "merge", case.seed, workload="merge",
                    interface="static" if case.static_mode else "dynamic",
                    merge_mode=case.static_mode or "public",
                    max_expansions=3 if case.history else (
                        0 if case.static_mode or case.target is None else 2),
                    dynamic_size="history" if case.history else "auto",
                    merge_inputs=case.inputs, max_owned_bytes=100_000_000 if case.capped else 0,
                    pmu="none")
                differences = check_merge_case(case, variant, row, role == "diagnostic")
                if differences:
                    drift = True
                    print(f"merge_coverage_warning variant={variant} case={case.name} "
                          f"build={role} differences={','.join(differences)}")
                rows.append(row)
            for key in ("population_digest", "operation_digest"):
                if not rows[0].get(key) or rows[0][key] != rows[1].get(key):
                    raise RuntimeError(f"{variant}/{case.name}: inconsistent {key}")
            total += 1
            changed += int(drift)
    print(f"merge_paths_complete fixtures={total} matched={total - changed} "
          f"changed={changed}")


def study_merge(executable: Path, instrumented: Path | None,
                master: int, smoke: bool, cache_only: bool = False) -> None:
    sizes = (4096,) if smoke else ((1 << 22,) if cache_only else
                                   (1 << 22, 1 << 24))
    for slots in sizes:
        for fixed, dynamic, minibuckets in (("bcf53", "bcf53x", 53),
                                            ("bcf36", "bcf36x", 36)):
            final_buckets = (slots + minibuckets - 1) // minibuckets
            buckets = max(1, (final_buckets + 7) // 8)
            # Two terminal-level inputs must fit the same destination. A
            # valid BCF36X seed returned FULL at 20% per input at 2^22 and
            # at 15% per input at 2^24. Keep the paired populations identical
            # within each fixed/X comparison and state the selected load.
            input_percent = 10 if slots >= 1 << 24 and dynamic == "bcf36x" else 15
            per_input = max(1, slots * input_percent // 100)
            print(f"merge_plan fixed={fixed} dynamic={dynamic} "
                  f"nominal_slots={slots} input_percent={input_percent} "
                  f"base_front_buckets={buckets} target_level=3 "
                  f"final_front_buckets={buckets * 8} records_per_input={per_input} "
                  f"total_input_records={2 * per_input}")
            trials = 2 if smoke else REPORT_THREADED_TRIALS
            pairs: list[tuple[float, float]] = []
            order_domain = slots + sum(ord(character) for character in fixed)
            for trial in range(trials):
                order = [fixed, dynamic]
                random.Random(mix64(master + trial + order_domain)).shuffle(order)
                rows: dict[str, dict[str, str]] = {}
                for variant in order:
                    rows[variant] = draugr_row(
                        executable, variant, buckets, per_input, 1, "merge",
                        master, trial, workload="merge", interface="dynamic",
                        max_expansions=3,
                        dynamic_size=steady_state_size(variant))
                    if rows[variant].get("status") != "BCF_OK" or \
                            int(rows[variant].get("state_level", "-1")) != 3:
                        raise RuntimeError(f"invalid merge trial for {variant}")
                assert_paired_schedules(
                    {"reference": rows[fixed], "draugr": rows[dynamic]},
                    "merge")
                pairs.append((float(rows[dynamic]["attempt_mops"]),
                              float(rows[fixed]["attempt_mops"])))
            median, low, high = bootstrap_ratio_interval(
                pairs, mix64(master ^ order_domain))
            print(f"merge_summary fixed={fixed} dynamic={dynamic} slots={slots} "
                  f"trials={trials} x_over_fixed_median={median:.9g} "
                  f"x_over_fixed_ci95=[{low:.9g},{high:.9g}]")
            if instrumented is not None:
                for variant in (fixed, dynamic):
                    draugr_row(
                        instrumented, variant, buckets, per_input, 1, "merge",
                        master, workload="merge", interface="dynamic",
                        max_expansions=3,
                        dynamic_size=steady_state_size(variant), pmu="none")


def study_batch(executable: Path, master: int, smoke: bool) -> None:
    # Batch compares API overhead, while the larger fixed/X and threaded
    # studies already cover cache-scale access. Keep population construction
    # from dominating six paired setups per operation.
    nominal_slots = 4096 if smoke else REPORT_BATCH_SLOTS
    for variant, minibuckets in (("bcf53", 53), ("bcf36", 36),
                                 ("bcf52t", 52), ("bcf53x", 53),
                                 ("bcf36x", 36), ("bcf52tx", 52)):
        final_front_buckets = (nominal_slots + minibuckets - 1) // minibuckets
        buckets = max(1, (final_front_buckets + 7) // 8)
        safe = calibrate_safe_population(
            executable, variant, buckets, master, smoke, "dynamic", 3)
        population = max(1, safe.population * 80 // 100)
        mutation_window = max(1, min(safe.population - population,
                                     safe.normalization_capacity // 100))
        for operation, query_set in (("insert", "present"), ("lookup", "present"),
                                     ("lookup", "absent"), ("delete", "present")):
            operations = mutation_window if operation in ("insert", "delete") \
                else (10_000 if smoke else 1 << 18)
            paired_batch_point(
                executable, variant, buckets, population, operations,
                2 if smoke else REPORT_THREADED_TRIALS, master, operation, query_set)


def validate_reference(path: Path | None) -> None:
    if path is None:
        return
    commit = git_value(path, "rev-parse", "HEAD")
    if commit != REFERENCE_COMMIT:
        raise RuntimeError(f"reference checkout is {commit}, expected {REFERENCE_COMMIT}")
    status = subprocess.run(
        ["git", "status", "--porcelain"], cwd=path, text=True,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=True).stdout
    if status:
        raise RuntimeError("reference checkout has local or untracked changes")
    submodules = subprocess.run(
        ["git", "submodule", "status", "--recursive"], cwd=path, text=True,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=True).stdout
    if any(line and not line.startswith(" ") for line in submodules.splitlines()):
        raise RuntimeError("reference checkout has uninitialized or modified submodules")


ROOT = Path(__file__).resolve().parents[2]
REFERENCE = ROOT / "benchmarks/bcf/reference/fetch/BreadcrumbFilter"
STUDIES = ("fixed-x", "threaded", "growth", "merge", "batch", "reference")


def select_cpus(value: str | None) -> list[int]:
    if value is None:
        return physical_cpu_list()
    try:
        cpus = [int(cpu) for cpu in value.split(",")]
    except ValueError as exc:
        raise ValueError("use comma-separated CPU numbers") from exc
    allowed = os.sched_getaffinity(0)
    seen = set()
    for cpu in cpus:
        if cpu not in allowed:
            raise ValueError(f"CPU {cpu} is outside the allowed affinity mask")
        siblings = Path(f"/sys/devices/system/cpu/cpu{cpu}/topology/thread_siblings_list")
        key = siblings.read_text().strip() if siblings.exists() else str(cpu)
        if key in seen:
            raise ValueError(f"CPU {cpu} repeats a physical core")
        seen.add(key)
    return cpus


def reference_isas(machine: str, flags: set[str], requested: str) -> list[str]:
    if machine.lower() not in ("x86_64", "amd64"):
        raise ValueError("the reference requires x86-64; omit --with-reference")
    base = {"avx2", "bmi2", "popcnt", "abm"}  # Linux reports LZCNT as ABM.
    requirements = {
        "avx2": base,
        "avx512": base | {"avx512f", "avx512bw", "avx512vl", "avx512vbmi",
                          "avx512_vbmi2", "avx512_bitalg"},
    }
    selected = []
    for isa, required in requirements.items():
        if requested not in ("all", isa):
            continue
        missing = required - flags
        if missing:
            reason = f"isa={isa} missing={','.join(sorted(missing))}"
            if requested == isa:
                raise ValueError(f"unsupported reference {reason}")
            print(f"reference_skipped {reason}")
        else:
            selected.append(isa)
    if not selected:
        raise ValueError("no compatible reference ISA")
    return selected


def cpu_flags(cpu: int) -> set[str]:
    for block in Path("/proc/cpuinfo").read_text().split("\n\n"):
        fields = dict(tuple(part.strip() for part in line.split(":", 1))
                      for line in block.splitlines() if ":" in line)
        if fields.get("processor") == str(cpu):
            return set(fields.get("flags", "").split())
    return set()


def build(preset: str, targets: list[str], jobs: int) -> Path:
    for command in (["cmake", "--preset", preset],
                    ["cmake", "--build", "--preset", preset, "--parallel",
                     str(jobs), "--target", *targets]):
        print("$ " + shlex.join(command), file=sys.stderr)
        subprocess.run(command, cwd=ROOT, stdout=sys.stderr, check=True)
    return ROOT / f"build-{preset}" / "benchmarks/bcf"


def prepare(args: argparse.Namespace) -> None:
    if sys.platform != "linux":
        raise ValueError("report campaigns require Linux CPU affinity")
    args.physical_cpus = select_cpus(args.cpu_list)
    args.cpu_list = ",".join(map(str, args.physical_cpus))
    if not args.physical_cpus or args.jobs < 1:
        raise ValueError("at least one CPU and one build job are required")
    if args.action == "direct" and args.with_reference:
        raise ValueError("--with-reference requires build, smoke or report")
    if args.action == "direct":
        for isa in ("avx2", "avx512"):
            if getattr(args, "reference_" + isa) and args.reference_isa in ("all", isa):
                reference_isas(platform.machine(), cpu_flags(args.physical_cpus[0]), isa)
        if not args.benchmark:
            raise ValueError("supply --benchmark or choose build, smoke or report")
        return
    if any((args.benchmark, args.instrumented_benchmark, args.reference_root,
            args.reference_avx2, args.reference_avx512)):
        raise ValueError("explicit binary paths require direct mode")
    if args.study == "reference" and not args.with_reference:
        raise ValueError("reference comparisons require --with-reference")
    if args.with_reference and args.study not in ("all", "reference"):
        raise ValueError("choose --study all or reference with --with-reference")
    if not args.with_reference and (args.reference_isa != "all" or
            args.reference_variant != "all" or args.large_reference):
        raise ValueError("reference options require --with-reference")
    isas = reference_isas(platform.machine(), cpu_flags(args.physical_cpus[0]),
                          args.reference_isa) if args.with_reference else []
    args.benchmark = build("bcf-report", ["bcf_benchmark"], args.jobs) / "bcf_benchmark"
    if args.study in ("all", "threaded", "growth", "merge", "merge-paths"):
        directory = build("bcf-report-instrumented", ["bcf_benchmark"], args.jobs)
        args.instrumented_benchmark = directory / "bcf_benchmark"
    if isas:
        directory = build("bcf-report-reference",
                          ["bcf_reference_" + isa for isa in isas], args.jobs)
        args.reference_root = REFERENCE
        for isa in isas:
            setattr(args, "reference_" + isa, directory / ("bcf_reference_" + isa))


def check_build(executable: Path, instrumented: bool) -> None:
    output = run([str(executable), "--build-info"])
    rows = parse_kv(output, "bcf_build")
    expected = "1" if instrumented else "0"
    if len(rows) != 1 or any(rows[0].get(key) != expected
                             for key in ("lock", "growth", "merge")):
        raise ValueError(f"wrong instrumentation for {executable}; check the CMake cache")


def source_digest(root: Path) -> str:
    # Include build inputs even before staging. Exclude results, fetched
    # upstream headers (separately pinned), build outputs and proof sources.
    files = [root / name for name in ("CMakeLists.txt", "CMakePresets.json",
             "benchmarks/CMakeLists.txt", "cmake/Benchmark.cmake", "cmake/Sanitizer.cmake")]
    for directory, patterns in (("src", ("*.c", "*.h", "*.inc")),
                                ("include/draugr", ("*.h",)),
                                ("benchmarks/bcf", ("*.c", "*.h", "*.py", "*.sh", "CMakeLists.txt")),
                                ("benchmarks/bcf/reference", ("*.cpp", "*.h", "*.py", "*.patch"))):
        for pattern in patterns:
            files.extend((root / directory).glob(pattern))
    digest = hashlib.sha256()
    for path in sorted(files):
        digest.update(path.relative_to(root).as_posix().encode() + b"\0")
        digest.update(hashlib.sha256(path.read_bytes()).digest())
    return digest.hexdigest()


def main() -> int:
    parser = argparse.ArgumentParser(description="Build and run BCF report studies on Linux")
    parser.add_argument("action", nargs="?", default="direct",
                        choices=("build", "smoke", "report", "direct"))
    parser.add_argument("--with-reference", action="store_true", help="fetch the pinned x86-64 reference")
    parser.add_argument("--jobs", type=int, default=2, help="parallel build jobs (default 2)")
    parser.add_argument("--output", type=Path, help="create a new log, refusing to overwrite")
    parser.add_argument("--benchmark", type=Path)
    parser.add_argument("--instrumented-benchmark", type=Path)
    parser.add_argument("--reference-root", type=Path)
    parser.add_argument("--reference-avx2", type=Path)
    parser.add_argument("--reference-avx512", type=Path)
    parser.add_argument("--reference-isa", choices=("all", "avx2", "avx512"),
                        default="all")
    parser.add_argument("--reference-variant", choices=("all", "bcf53", "bcf36"),
                        default="all")
    parser.add_argument("--reference-size", choices=("cache", "both"),
                        default="cache",
                        help="bounded reference point, or also the costly 2^30 point")
    parser.add_argument("--merge-size", choices=("cache", "all"),
                        default="all")
    parser.add_argument("--study", choices=("smoke", "reference", "fixed-x",
                                             "threaded", "growth", "merge", "merge-paths",
                                             "batch", "all"),
                        default=None)
    parser.add_argument("--seed", type=int, default=42)
    parser.add_argument("--cpu-list", help="distinct physical cores, primary CPU first")
    parser.add_argument("--pmu", choices=("none", "core", "cache"),
                        default="none")
    parser.add_argument("--smoke", action="store_true", help=argparse.SUPPRESS)
    parser.add_argument("--large-reference", action="store_true",
                        help="also run the costly 2^30-slot reference point")
    arguments = parser.parse_args()
    arguments.large_reference = (arguments.large_reference or
                                 arguments.reference_size == "both")
    arguments.study = arguments.study or ("smoke" if arguments.action == "direct" else "all")
    arguments.smoke |= arguments.action == "smoke" or arguments.study == "smoke"
    if arguments.smoke and arguments.large_reference:
        parser.error("smoke runs exclude RAM-scale comparisons")
    try:
        if arguments.output is None:
            return campaign(arguments)
        with arguments.output.open("x", buffering=1) as log, contextlib.redirect_stdout(log):
            try:
                return campaign(arguments)
            except (Exception, KeyboardInterrupt) as exc:
                print(f"report_failed error={exc!r}")
                raise
    except (ValueError, RuntimeError, OSError, subprocess.CalledProcessError) as exc:
        parser.exit(1, f"BCF report: {exc}\n")


def campaign(arguments: argparse.Namespace) -> int:
    global PMU_MODE, PRIMARY_CPU
    prepare(arguments)
    PMU_MODE = arguments.pmu
    if (arguments.reference_avx2 is not None or
            arguments.reference_avx512 is not None) and \
            arguments.reference_root is None:
        raise RuntimeError("reference executables require --reference-root so "
                           "the pinned revision can be verified")
    PRIMARY_CPU = arguments.physical_cpus[0]
    root = ROOT
    validate_reference(arguments.reference_root)
    check_build(arguments.benchmark, False)
    if arguments.instrumented_benchmark:
        check_build(arguments.instrumented_benchmark, True)
    for isa in ("avx2", "avx512"):
        if (getattr(arguments, "reference_" + isa) and
                arguments.reference_isa in ("all", isa)):
            # Check the built library too. Compiler support for the requested
            # dispatch path can differ from the host CPU's instruction set.
            run([str(arguments.benchmark), "--build-info", isa])
    if arguments.action == "build":
        return 0
    machine_manifest(root, arguments.benchmark, arguments)
    print(f"report_plan slots={4096 if arguments.smoke else REPORT_SLOTS} "
          f"paired_trials={2 if arguments.smoke else REPORT_TRIALS} "
          f"threaded_trials={2 if arguments.smoke else REPORT_THREADED_TRIALS} "
          f"discovery_trials={8 if arguments.smoke else REPORT_DISCOVERY_TRIALS} "
          f"certification_trials={12 if arguments.smoke else 300} "
          f"fpr_cap={100_000 if arguments.smoke else FPR_MAX_QUERIES} "
          f"large_reference={int(arguments.large_reference)}", flush=True)
    selected = []
    if arguments.study == "smoke":
        study_smoke(arguments.benchmark, arguments.seed)
    if arguments.study in ("fixed-x", "all"):
        study_fixed_x(arguments.benchmark, arguments.seed, arguments.smoke)
    if arguments.study in ("threaded", "all"):
        study_threaded(arguments.benchmark, arguments.instrumented_benchmark,
                       arguments.seed, arguments.smoke, arguments.cpu_list)
    if arguments.study in ("growth", "all"):
        study_growth(arguments.benchmark, arguments.instrumented_benchmark,
                     arguments.seed, arguments.smoke)
    if arguments.study in ("merge", "all"):
        study_merge(arguments.benchmark, arguments.instrumented_benchmark,
                    arguments.seed, arguments.smoke,
                    arguments.merge_size == "cache")
    if arguments.study in ("merge-paths", "merge", "all"):
        if arguments.instrumented_benchmark:
            study_merge_paths(arguments.benchmark, arguments.instrumented_benchmark)
        elif arguments.study == "merge-paths":
            raise ValueError("merge-paths requires --instrumented-benchmark")
        else:
            print("merge_paths_skipped reason=no_instrumented_benchmark")
    if arguments.study in ("batch", "all"):
        study_batch(arguments.benchmark, arguments.seed, arguments.smoke)
    if arguments.study in ("reference", "all"):
        references = (("avx2", arguments.reference_avx2),
                      ("avx512", arguments.reference_avx512))
        selected = [(isa, path) for isa, path in references
                    if (arguments.reference_isa == "all" or
                        arguments.reference_isa == isa) and path is not None]
        if not selected and arguments.study == "reference":
            raise RuntimeError("reference study requires a selected reference "
                               "executable")
        if not selected:
            print("reference_skipped reason=no_reference_executable")
        for isa, path in selected:
            study_reference(arguments.benchmark, path, arguments.seed,
                            arguments.smoke, isa, arguments.reference_variant,
                            arguments.large_reference)
    completed = list(STUDIES[:-1]) if arguments.study == "all" else [arguments.study]
    if arguments.study == "all" and selected:
        completed.append("reference")
    print(f"report_complete studies={','.join(completed)} smoke={int(arguments.smoke)} "
          f"reference={','.join(isa for isa, _ in selected) or 'none'}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
