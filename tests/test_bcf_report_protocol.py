#!/usr/bin/env python3
"""Protocol-level tests for the opt-in BCF report orchestrator."""

from __future__ import annotations

import importlib.util
import contextlib
import io
import sys
from pathlib import Path
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location(
    "bcf_report", ROOT / "benchmarks" / "bcf" / "run_report.py")
assert SPEC is not None and SPEC.loader is not None
REPORT = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = REPORT
SPEC.loader.exec_module(REPORT)


def main() -> int:
    avx2 = {"avx2", "bmi2", "abm", "popcnt"}
    wide = avx2 | {"avx512f", "avx512bw", "avx512vl", "avx512vbmi",
                   "avx512_vbmi2", "avx512_bitalg"}
    assert REPORT.reference_isas("x86_64", wide, "all") == ["avx2", "avx512"]
    assert REPORT.reference_isas("x86_64", avx2, "all") == ["avx2"]
    for machine, flags, choice in (("aarch64", wide, "all"),
                                  ("x86_64", wide - {"avx512vbmi"}, "avx512")):
        try:
            REPORT.reference_isas(machine, flags, choice)
        except ValueError:
            pass
        else:
            raise AssertionError("incompatible reference requested")
    with patch.object(REPORT.os, "sched_getaffinity", return_value={0}, create=True):
        for invalid in ("0,0", "0,1", "0,"):
            try:
                REPORT.select_cpus(invalid)
            except ValueError:
                pass
            else:
                raise AssertionError("invalid CPU list accepted")
    with patch.object(REPORT, "run", return_value="bcf_build lock=1 growth=1 merge=1"):
        REPORT.check_build(Path("mock"), True)
        try:
            REPORT.check_build(Path("mock"), False)
        except ValueError:
            pass
        else:
            raise AssertionError("diagnostic binary accepted as primary")
    rows = REPORT.parse_kv(
        "noise\nbcf_result schema=1 variant=bcf53 successes=7\n"
        "bcf_state schema=1 stored=7\n")
    assert rows == [{"schema": "1", "variant": "bcf53", "successes": "7"}]
    assert REPORT.parse_kv(
        "bcf_trace schema=1 variant=bcf53 trial=1 "
        "distinct_back_buckets_per_op=0.25\n", "bcf_trace") == [{
            "schema": "1", "variant": "bcf53", "trial": "1",
            "distinct_back_buckets_per_op": "0.25"}]
    assert REPORT.family_seed(42, REPORT.SEED_CALIBRATION) == REPORT.family_seed(
        42, REPORT.SEED_CALIBRATION)
    assert REPORT.family_seed(42, REPORT.SEED_CALIBRATION) != REPORT.family_seed(
        42, REPORT.SEED_TIMED)
    assert REPORT.steady_state_size("bcf53") == "max"
    assert REPORT.steady_state_size("bcf52tx") == "history"
    low, high = REPORT.wilson95(0, 100)
    assert 0.0 <= low < 1e-15 and 0.0 < high < 0.05

    original = REPORT.command_row
    calls = 0
    calibration_sizes: list[str] = []

    def calibration_mock(executable, arguments):
        nonlocal calls
        del executable
        calls += 1
        workload = arguments[arguments.index("--workload") + 1]
        calibration_sizes.append(
            arguments[arguments.index("--dynamic-size") + 1])
        operations = int(arguments[arguments.index("--operations") + 1])
        assert workload == "load"
        if operations == 50_000:
            # Discovery's conservative minimum is 997.
            offset = int(arguments[arguments.index("--trial-offset") + 1])
            return {"successes": str(1000 - offset % 4),
                    "normalization_capacity": "1200"}
        return {"successes": str(operations),
                "normalization_capacity": "1200"}

    REPORT.command_row = calibration_mock
    safe = REPORT.calibrate_safe_population(Path("mock"), "bcf53", 64, 42, True)
    assert safe.population == 797
    assert safe.normalization_capacity == 1200
    assert calls == 8 + 12
    assert REPORT.calibrate_safe_population(
        Path("mock"), "bcf53", 64, 42, True) == safe
    assert calls == 8 + 12
    REPORT.calibrate_safe_population(Path("mock"), "bcf53x", 64, 42,
                                     True, "dynamic", 3)
    assert calibration_sizes[-20:] == ["max"] * 20

    original_reference = REPORT.reference_row
    reference_operations: list[int] = []

    def reference_mock(*arguments, **options):
        assert options.get("stream_insert") is True
        operations = int(arguments[4])
        reference_operations.append(operations)
        return {"successes": str(min(operations, 150)),
                "normalization_capacity": "100"}

    REPORT.reference_row = reference_mock
    reference_safe = REPORT.calibrate_reference(Path("mock"), "bcf53", 64,
                                                 42, False)
    assert reference_safe.population == 147
    assert reference_operations == [1] + [200] * REPORT.REPORT_DISCOVERY_TRIALS + [147] * 300
    REPORT.reference_row = original_reference

    # Autostash reconciliation must not restore the old ten-round retry
    # budget: each failed certification stops at its first rejection.
    rejected_calls = 0

    def rejected_reference(*arguments, **options):
        nonlocal rejected_calls
        rejected_calls += 1
        operations = int(arguments[4])
        successes = min(operations, 150)
        if rejected_calls > 1 + REPORT.REPORT_DISCOVERY_TRIALS:
            successes = operations - 1
        return {"successes": str(successes), "normalization_capacity": "100"}

    with patch.object(REPORT, "reference_row", rejected_reference):
        try:
            REPORT.calibrate_reference(Path("reject"), "bcf53", 64, 42, False)
        except RuntimeError:
            pass
        else:
            raise AssertionError("failed certification was accepted")
    assert rejected_calls == 1 + REPORT.REPORT_DISCOVERY_TRIALS + 3

    # Keep local ISA/profile selectors without silently restoring RAM-scale
    # defaults. Both explicit spellings must enable the same large study.
    for flags, expected_large, expected_variant in (
            ([], False, "all"),
            (["--reference-size", "both"], True, "all"),
            (["--large-reference", "--reference-variant", "bcf36"], True, "bcf36")):
        argv = ["run_report.py", "--benchmark", "mock", "--study", "reference",
                "--reference-root", "mock-root", "--reference-avx2", "mock-avx2",
                "--reference-avx512", "mock-avx512", "--reference-isa", "avx2",
                "--cpu-list", "4", *flags]
        with patch.object(sys, "argv", argv), \
                patch.object(REPORT, "select_cpus", return_value=[4]), \
                patch.object(REPORT, "reference_isas"), \
                patch.object(REPORT, "cpu_flags"), \
                patch.object(REPORT, "run"), \
                patch.object(REPORT, "check_build"), \
                patch.object(REPORT, "validate_reference"), \
                patch.object(REPORT, "machine_manifest"), \
                patch.object(REPORT, "study_reference") as study, \
                contextlib.redirect_stdout(io.StringIO()):
            assert REPORT.main() == 0
            study.assert_called_once_with(Path("mock"), Path("mock-avx2"), 42,
                                          False, "avx2", expected_variant,
                                          expected_large)

    for cache_only, sizes in ((False, (1 << 22, 1 << 24)),
                              (True, (1 << 22,))):
        row = {"status": "BCF_OK", "state_level": "3", "attempt_mops": "1",
               "population_digest": "1", "operation_digest": "2"}
        with patch.object(REPORT, "draugr_row", return_value=row) as run_merge, \
                patch.object(REPORT, "bootstrap_ratio_interval", return_value=(1, 1, 1)), \
                contextlib.redirect_stdout(io.StringIO()):
            REPORT.study_merge(Path("mock"), None, 42, False, cache_only)
        expected = set()
        for slots in sizes:
            for fixed, dynamic, minibuckets in (("bcf53", "bcf53x", 53),
                                                ("bcf36", "bcf36x", 36)):
                buckets = ((slots + minibuckets - 1) // minibuckets + 7) // 8
                percent = 10 if slots == 1 << 24 and fixed == "bcf36" else 15
                for variant in (fixed, dynamic):
                    expected.add((variant, buckets, slots * percent // 100))
        assert {call.args[1:4] for call in run_merge.call_args_list} == expected
        assert run_merge.call_count == len(expected) * REPORT.REPORT_THREADED_TRIALS

    # A new builder can legitimately replace replay. Preserve the measurement
    # and report coverage drift, while still rejecting the wrong cardinality.
    case = REPORT.MergeCase("same", 5, 0, replay=1)
    sample = dict(variant="bcf53", interface="dynamic", source_mode="public",
                  source_inputs="paired", source_cap="0", source_left_level="0",
                  source_right_level="0", status="BCF_OK", completed="5120",
                  state_level="0", population_digest="1", operation_digest="2")
    diagnostic = dict(sample, path_runs="0", path_fronts="1", path_sparse="0",
                      path_x_current="0", path_direct_attempts="1",
                      path_direct_successes="1", path_direct_full="0",
                      path_replay_attempts="0", path_replay_full="0",
                      path_candidates="1", path_left_records="2560",
                      path_right_records="2560", path_levels="1", path_target_full="0")
    log = io.StringIO()
    with patch.object(REPORT, "merge_cases",
                      side_effect=lambda v: [case] if v == "bcf53" else []), \
            patch.object(REPORT, "draugr_row", side_effect=[sample, diagnostic]), \
            contextlib.redirect_stdout(log):
        REPORT.study_merge_paths(Path("production"), Path("diagnostic"))
    assert "merge_coverage_warning variant=bcf53 case=same build=diagnostic" in log.getvalue()
    assert "path_fronts=1(expected=0)" in log.getvalue()
    assert "merge_paths_complete fixtures=1 matched=0 changed=1" in log.getvalue()
    try:
        REPORT.check_merge_case(case, "bcf53", dict(sample, completed="5119"), False)
    except RuntimeError as error:
        assert "completed" in str(error)
    else:
        raise AssertionError("incorrect merged count accepted")

    def fpr_mock(executable, arguments):
        del executable, arguments
        return {"false_positives": "20"}

    REPORT.command_row = fpr_mock
    assert REPORT.fpr_query_count(Path("mock"), "bcf53", 64, 500, 42, True) == 100000
    matching = {
        "reference": {"population_digest": "1", "operation_digest": "2"},
        "draugr": {"population_digest": "1", "operation_digest": "2"},
    }
    REPORT.assert_paired_schedules(matching, "lookup")
    matching["draugr"]["operation_digest"] = "3"
    try:
        REPORT.assert_paired_schedules(matching, "lookup")
    except RuntimeError:
        pass
    else:
        raise AssertionError("mismatched paired schedules were accepted")
    REPORT.command_row = original
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
