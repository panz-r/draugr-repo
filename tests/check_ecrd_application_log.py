"""Exercise real C telemetry formatting in an application-owned JSONL log."""
import json
import pathlib
import subprocess
import sys
import tempfile

STATE = set("""entries main_entries victim_entries main_capacity victim_capacity
victim_external_bytes victim_external_byte_target unused_victim_slots
policy_charged_bytes policy_retained_bytes telemetry_overhead_bytes
total_accounted_retained_bytes byte_limit nonresident_history_entries
nonresident_history_capacity generation generation_bound""".split())
COUNTERS = set("""hits main_hits victim_hits misses stale_matches insertions
victim_target_admissions victim_target_lineage_hits evictions victim_demotions
victim_rescues victim_rescue_misses victim_renewals rescue_requests rescue_queue_full
rescue_attempts rescue_no_fit rescue_rate_rejections pending_rescue_final_drops
victim_final_drops admission_rejections main_protection_rejections
final_loss_rejections work_bound_rejections no_feasible_plan_rejections
zero_value_rejections too_large_rejections internal_errors
nonresident_history_hits history_victim_drop_hits history_main_protection_reject_hits
history_final_loss_reject_hits history_work_bound_reject_hits
history_no_feasible_plan_reject_hits history_zero_value_reject_hits
history_too_large_hits history_main_drop_hits history_unretained_miss_hits
history_stale_retire_hits history_generation_retire_hits direct_main_drops
history_evictions admission_final_drops selection_steps selection_scores
resident_directory_maintenance_runs history_directory_maintenance_runs
generation_retirements bytes_rejected""".split())


def unique_object(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError(f"duplicate key: {key}")
        result[key] = value
    return result


def parse_snapshot(text):
    if not text.endswith("\n") or text.count("\n") != 1:
        raise ValueError("expected exactly one newline-terminated snapshot")
    row = json.loads(text, object_pairs_hook=unique_object)
    if type(row) is not dict or set(row) != {"schema_version", "state", "counters"}:
        raise ValueError("invalid snapshot keys")
    if type(row["schema_version"]) is not int or row["schema_version"] != 1:
        raise ValueError("invalid schema version")
    for section, fields in (("state", STATE), ("counters", COUNTERS)):
        values = row[section]
        if type(values) is not dict or set(values) != fields:
            raise ValueError(f"invalid {section} keys")
        for key, value in values.items():
            valid = (type(value) is bool if key == "generation_bound" else
                     type(value) is int and 0 <= value <= 2**64 - 1)
            if not valid:
                raise ValueError(f"invalid {key} type or value")
    return row


def must_reject(text):
    try:
        parse_snapshot(text)
    except ValueError:
        return
    raise AssertionError("accepted malformed snapshot")


def main():
    text = subprocess.check_output([sys.argv[1]], text=True)
    snapshot = parse_snapshot(text)
    assert snapshot["state"]["entries"] == 1
    assert snapshot["state"]["generation_bound"] is True
    for key in ("hits", "main_hits", "misses", "insertions"):
        assert snapshot["counters"][key] == 1, key
    assert snapshot["counters"]["internal_errors"] == 0
    must_reject(text + text)
    must_reject(text[:-3] + "\n")
    must_reject('{"schema_version":1,' + text[1:])
    for section, fields in (("state", STATE), ("counters", COUNTERS)):
        for key in fields:
            for missing in (True, False):
                bad = json.loads(text)
                if missing:
                    del bad[section][key]
                else:
                    bad[section][key] = "wrong-type"
                must_reject(json.dumps(bad) + "\n")
    for version in (0, 2, "1", True):
        must_reject(json.dumps(dict(snapshot, schema_version=version)) + "\n")
    success = {"record_schema": 1, "run_id": "fixture-ok", "status": "ok",
               "application_revision": "fixture", "draugr_revision": "fixture",
               "operations": 2, "wall_ns": 1, "cpu_ns": 1,
               "recompute_count": 1, "recompute_ns": 1,
               "config": {"capacity": 8, "max_bytes": 65536}, "ecrd": snapshot}
    # Failure recording uses only application metadata; no snapshot invocation.
    failed = {"record_schema": 1, "run_id": "fixture-failed", "status": "failed",
              "application_revision": "fixture", "draugr_revision": "fixture"}
    with tempfile.TemporaryDirectory(prefix="ecrd-jsonl-") as directory:
        path = pathlib.Path(directory) / "runs.jsonl"
        for record in (success, failed):
            with path.open("a", encoding="utf-8") as stream:
                stream.write(json.dumps(record, separators=(",", ":")) + "\n")
        lines = path.read_text(encoding="utf-8").splitlines(keepends=True)
        assert len(lines) == 2 and all(line.endswith("\n") for line in lines)
        assert [json.loads(line) for line in lines] == [success, failed]
        assert "ecrd" not in json.loads(lines[1])


if __name__ == "__main__":
    main()
