#!/usr/bin/env python3
"""check_bcf_merge_assignment.py — two-choice backyard capacity-assignment checker.

Usage:
    python3 scripts/check_bcf_merge_assignment.py DEMAND.csv [--assignment OUTPUT.csv]
    python3 scripts/check_bcf_merge_assignment.py --selftest

Reads a merge-demand CSV and decides EXACTLY whether all overflow demand can be
assigned to legal backyard buckets without exceeding capacity, via a Dinic
max-flow model:

    source -> F_f (capacity overflow)
    F_f    -> B_b0 / B_b1 (capacity overflow; one edge if b0 == b1)
    B_b    -> sink (capacity back_capacity)

Exit codes: 0 feasible, 1 valid-but-infeasible, 2 malformed/internal error.
Python standard library only.
"""

import contextlib
import io
import os
import sys
import tempfile
from collections import deque

# ════════════════════════════ Flow graph ═════════════════════════════════

class Edge(object):
    __slots__ = ("to", "rev", "cap", "original_cap")

    def __init__(self, to, rev, cap):
        self.to = to
        self.rev = rev
        self.cap = cap
        self.original_cap = cap


def _add_edge(g, u, v, cap):
    """Add forward edge u->v and its reverse; returns forward-edge index."""
    gu, gv = g[u], g[v]
    gu.append(Edge(v, len(gv), cap))
    gv.append(Edge(u, len(gu) - 1, 0))
    return len(gu) - 1


def build_network(frows, num_back, back_capacity):
    """Build the max-flow graph.

    frows: iterable of (f, overflow, b0, b1) with overflow > 0.
    Returns (g, meta) where meta['f_nodes'], meta['b0_eidx'], meta['b1_eidx']
    map f -> node id / forward-edge index into that node's adjacency list
    (None for the missing edge when b0 == b1), and meta['forward_edges'] is
    the list of (u, v, original_capacity) for every forward edge added.
    """
    nf = len(frows)
    nb = num_back
    src = 0
    f_base = 1
    b_base = 1 + nf
    sink = 1 + nf + nb
    g = [[] for _ in range(sink + 1)]
    meta = {
        "src": src,
        "sink": sink,
        "f_base": f_base,
        "b_base": b_base,
        "nf": nf,
        "nb": nb,
        "f_node": {},
        "b0_eidx": {},
        "b1_eidx": {},
        "f_row": {},
        "forward_edges": [],
    }
    # One B_b -> sink edge per backyard bucket (all of them, per spec).
    for b in range(nb):
        _add_edge(g, b_base + b, sink, back_capacity)
        meta["forward_edges"].append((b_base + b, sink, back_capacity))

    for i, (f, ovf, b0, b1) in enumerate(frows):
        fn = f_base + i
        bn0 = b_base + b0
        bn1 = b_base + b1
        meta["f_node"][f] = fn
        meta["f_row"][f] = (ovf, b0, b1)
        _add_edge(g, src, fn, ovf)
        meta["forward_edges"].append((src, fn, ovf))
        i0 = _add_edge(g, fn, bn0, ovf)
        meta["forward_edges"].append((fn, bn0, ovf))
        meta["b0_eidx"][f] = i0
        if b0 != b1:
            i1 = _add_edge(g, fn, bn1, ovf)
            meta["forward_edges"].append((fn, bn1, ovf))
            meta["b1_eidx"][f] = i1
        else:
            meta["b1_eidx"][f] = None

    return g, meta


def bfs_levels(g, src, sink):
    """BFS level graph. Returns level array (or None if sink unreachable)."""
    n = len(g)
    level = [-1] * n
    level[src] = 0
    q = deque([src])
    while q:
        u = q.popleft()
        for e in g[u]:
            if e.cap > 0 and level[e.to] < 0:
                level[e.to] = level[u] + 1
                if e.to != sink:
                    q.append(e.to)
    if level[sink] < 0:
        return None
    return level


def send_blocking_flow(g, src, sink, maximum, level, it):
    """Send one Dinic level-graph path without using Python recursion.

    Reverse residual edges can make later augmenting paths much longer than
    the source->owner->bucket->sink paths in the initial graph. The explicit
    stack keeps those valid inputs independent of Python's recursion limit.
    """
    nodes = [src]
    edges = []
    limits = [maximum]

    while nodes:
        u = nodes[-1]
        if u == sink:
            sent = limits[-1]
            for parent, edge_index in edges:
                edge = g[parent][edge_index]
                edge.cap -= sent
                g[edge.to][edge.rev].cap += sent
            return sent

        while it[u] < len(g[u]):
            edge_index = it[u]
            edge = g[u][edge_index]
            if edge.cap > 0 and level[edge.to] == level[u] + 1:
                nodes.append(edge.to)
                edges.append((u, edge_index))
                limits.append(min(limits[-1], edge.cap))
                break
            it[u] += 1
        else:
            nodes.pop()
            limits.pop()
            if edges:
                parent, edge_index = edges.pop()
                if not nodes or nodes[-1] != parent:
                    raise AssertionError("invalid iterative Dinic stack")
                it[parent] = edge_index + 1

    return 0


def dinic_max_flow(g, src, sink):
    """Dinic: repeated BFS level graphs + DFS blocking flows.
    All quantities are Python ints."""
    total = 0
    n = len(g)
    while True:
        level = bfs_levels(g, src, sink)
        if level is None:
            break
        it = [0] * n
        while True:
            pushed = send_blocking_flow(g, src, sink, sys.maxsize, level, it)
            if not pushed:
                break
            total += pushed
    return total


def solve_assignment(frows, num_back, back_capacity):
    """Run the full max-flow assignment.

    Returns (max_flow, per_f_takes, bucket_loads) where
      per_f_takes[f] = (b0_take, b1_take)   (b1_take = 0 when b0 == b1)
      bucket_loads[b] = units accepted by backyard bucket b
    """
    g, meta = build_network(frows, num_back, back_capacity)
    max_flow = dinic_max_flow(g, meta["src"], meta["sink"])

    per_f = {}
    for i, (f, ovf, b0, b1) in enumerate(frows):
        fn = meta["f_node"][f]
        adj = g[fn]
        t0 = adj[meta["b0_eidx"][f]].original_cap - adj[meta["b0_eidx"][f]].cap
        t1 = 0
        if b0 != b1:
            e1 = adj[meta["b1_eidx"][f]]
            t1 = e1.original_cap - e1.cap
        per_f[f] = (t0, t1)

    loads = [0] * num_back
    b_base = meta["b_base"]
    sink = meta["sink"]
    for b in range(num_back):
        # locate the single B_b -> sink forward edge (index is not stable:
        # reverse edges from F nodes precede it in the adjacency list)
        e_s = None
        for e in g[b_base + b]:
            if e.to == sink:
                e_s = e
                break
        assert e_s is not None, "missing sink edge for bucket %d" % b
        loads[b] = e_s.original_cap - e_s.cap

    return max_flow, per_f, loads


# ════════════════════════════ Self-test ══════════════════════════════════

def run_selftest():
    rc = 0
    results = []

    # A. Feasible: 3 buckets cap 2; f0 -> 0/1, f1 -> 1/2; demand 3 each.
    rows = [(0, 3, 0, 1), (1, 3, 1, 2)]
    mf, takes, loads = solve_assignment(rows, 3, 2)
    okA = (mf == 6)
    results.append(("A.feasible", okA, "max_flow=%d (want 6)" % mf))

    # B. Infeasible: 2 buckets cap 2; f0,f1 -> 0/1 each; demand 6, cap 4.
    rows = [(0, 3, 0, 1), (1, 3, 0, 1)]
    mf, takes, loads = solve_assignment(rows, 2, 2)
    okB = (mf == 4)
    results.append(("B.infeasible", okB, "max_flow=%d (want 4)" % mf))

    # C. Same choice: one F->B edge only; demand 2 into bucket 0 cap 2.
    g, meta = build_network([(0, 2, 0, 0)], 1, 2)
    fn = meta["f_node"][0]
    bn = meta["b_base"] + 0
    direct = sum(1 for u, v, _c in meta["forward_edges"] if u == fn and v == bn)
    mf, takes, loads = solve_assignment([(0, 2, 0, 0)], 1, 2)
    okC = (direct == 1) and (mf == 2) and (loads == [2])
    results.append(("C.same_choice", okC,
                    "edges_F0_B0=%d max_flow=%d loads=%s (want 1,2,[2])"
                    % (direct, mf, loads)))

    # D. Reverse residual edges can form an alternating path far deeper than
    # the initial three-edge network. This exceeded Python's recursion limit
    # in the former recursive blocking-flow traversal.
    n = 600
    rows = [(i, 1, i, i + 1) for i in range(n)] + [(n, 1, 0, 0)]
    mf, takes, loads = solve_assignment(rows, n + 1, 1)
    okD = mf == n + 1 and sum(loads) == n + 1
    results.append(("D.long_residual_path", okD,
                    "max_flow=%d (want %d)" % (mf, n + 1)))

    # E. Exercise the CLI path, not only solve_assignment(): a valid input
    # whose demand exceeds its two candidate buckets is an ordinary
    # infeasible result (exit 1), not an internal invariant failure (exit 2).
    infeasible_csv = """# case_index=0
# case_label=selftest-infeasible
# config=C8
# requested_load=1.0
# num_front_buckets=2
# front_capacity=1
# num_back_buckets=2
# back_capacity=2
# total_input=6
# total_front_keep=0
# total_overflow=6
# total_back_capacity=4
f,total_count,front_keep,overflow,b0,b1
0,3,0,3,0,1
1,3,0,3,0,1
"""
    with tempfile.TemporaryDirectory(prefix="bcf-merge-assignment-") as tmp:
        path = os.path.join(tmp, "infeasible.csv")
        with open(path, "w") as output:
            output.write(infeasible_csv)
        stdout = io.StringIO()
        stderr = io.StringIO()
        with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            cli_status = main(["check_bcf_merge_assignment.py", path])
        text = stdout.getvalue()
    okE = (cli_status == 1 and "feasible=NO" in text and
           "unsent_demand=2" in text and stderr.getvalue() == "")
    results.append(("E.cli_infeasible", okE,
                    "status=%d feasible_no=%s" %
                    (cli_status, "feasible=NO" in text)))

    for name, ok, detail in results:
        print("[MERGE-ASSIGN-SELFTEST] %s %s (%s)"
              % (name, "PASS" if ok else "FAIL", detail))
        if not ok:
            rc = 1
    if rc == 0:
        print("[MERGE-ASSIGN-SELFTEST] PASS")
    else:
        print("[MERGE-ASSIGN-SELFTEST] FAIL")
    return rc


# ════════════════════════════ CSV parsing ════════════════════════════════

REQUIRED_META = [
    "case_index", "case_label", "config", "requested_load",
    "num_front_buckets", "front_capacity", "num_back_buckets",
    "back_capacity", "total_input", "total_front_keep",
    "total_overflow", "total_back_capacity",
]

HEADER = "f,total_count,front_keep,overflow,b0,b1"


class InputError(Exception):
    pass


def _parse_int(text, what):
    t = text.strip()
    if not t.isdigit():            # rejects '', signs, junk; also negative
        raise InputError("malformed integer for %s: %r" % (what, text))
    v = int(t)
    if v < 0:
        raise InputError("negative value for %s: %d" % (what, v))
    return v


def parse_demand_csv(path):
    try:
        with open(path, "r") as fh:
            raw_lines = fh.read().splitlines()
    except OSError as e:
        raise InputError("cannot open %s: %s" % (path, e))

    meta_raw = {}
    rows = []
    seen_header = False
    lineno = 0

    for line in raw_lines:
        lineno += 1
        s = line.rstrip("\n")
        if s == "":
            continue
        if s.startswith("#"):
            body = s.lstrip("#").strip()
            if "=" not in body:
                raise InputError("line %d: bad metadata comment %r"
                                 % (lineno, s))
            k, v = body.split("=", 1)
            k = k.strip()
            v = v.strip()
            if k in meta_raw:
                raise InputError("duplicate metadata key %r (line %d)"
                                 % (k, lineno))
            meta_raw[k] = v
            continue
        if not seen_header:
            if s != HEADER:
                raise InputError("line %d: expected exact header %r, got %r"
                                 % (lineno, HEADER, s))
            seen_header = True
            continue
        parts = s.split(",")
        if len(parts) != 6:
            raise InputError("line %d: expected 6 fields, got %d"
                             % (lineno, len(parts)))
        f = _parse_int(parts[0], "f (line %d)" % lineno)
        total_count = _parse_int(parts[1], "total_count (line %d)" % lineno)
        front_keep = _parse_int(parts[2], "front_keep (line %d)" % lineno)
        overflow = _parse_int(parts[3], "overflow (line %d)" % lineno)
        b0 = _parse_int(parts[4], "b0 (line %d)" % lineno)
        b1 = _parse_int(parts[5], "b1 (line %d)" % lineno)
        rows.append((f, total_count, front_keep, overflow, b0, b1))

    # ---- metadata completeness ------------------------------------------
    missing = [k for k in REQUIRED_META if k not in meta_raw]
    if missing:
        raise InputError("missing metadata: %s" % ", ".join(missing))

    meta = {}
    meta["case_index"] = _parse_int(meta_raw["case_index"], "case_index")
    meta["case_label"] = meta_raw["case_label"]
    meta["config"] = meta_raw["config"]
    try:
        meta["requested_load"] = float(meta_raw["requested_load"])
    except ValueError:
        raise InputError("malformed requested_load: %r"
                         % meta_raw["requested_load"])
    for k in ("num_front_buckets", "front_capacity", "num_back_buckets",
              "back_capacity", "total_input", "total_front_keep",
              "total_overflow", "total_back_capacity"):
        meta[k] = _parse_int(meta_raw[k], k)

    if meta["num_front_buckets"] == 0:
        raise InputError("num_front_buckets must be positive")
    if meta["num_back_buckets"] == 0:
        raise InputError("num_back_buckets must be positive")
    if meta["front_capacity"] == 0:
        raise InputError("front_capacity must be positive")
    if meta["back_capacity"] == 0:
        raise InputError("back_capacity must be positive")

    # ---- row-level checks ------------------------------------------------
    seen_f = set()
    for (f, tc, fk, ov, b0, b1) in rows:
        if f in seen_f:
            raise InputError("duplicate f row: %d" % f)
        seen_f.add(f)
        if f >= meta["num_front_buckets"]:
            raise InputError("f=%d outside front range [0,%d)"
                             % (f, meta["num_front_buckets"]))
        if b0 >= meta["num_back_buckets"] or b1 >= meta["num_back_buckets"]:
            raise InputError("b0/b1 outside backyard range: f=%d b0=%d b1=%d"
                             % (f, b0, b1))
        if fk > tc:
            raise InputError("front_keep > total_count: f=%d" % f)
        if ov != tc - fk:
            raise InputError("overflow != total_count - front_keep: f=%d" % f)

    # ---- cross-checks against metadata ------------------------------------
    sum_ov = sum(r[3] for r in rows)
    if sum_ov != meta["total_overflow"]:
        raise InputError("summed overflow %d != metadata total_overflow %d"
                         % (sum_ov, meta["total_overflow"]))
    if (meta["total_front_keep"] + meta["total_overflow"]
            != meta["total_input"]):
        raise InputError("total_front_keep + total_overflow != total_input")
    if (meta["total_back_capacity"]
            != meta["num_back_buckets"] * meta["back_capacity"]):
        raise InputError("total_back_capacity != num_back_buckets * back_capacity")

    # Only keep rows that actually carry overflow demand.
    demand_rows = [(f, ov, b0, b1)
                   for (f, _tc, _fk, ov, b0, b1) in rows if ov > 0]
    return meta, rows, demand_rows


# ════════════════════════════ CLI driver ═════════════════════════════════

def fail(msg):
    sys.stderr.write("[MERGE-ASSIGN] ERROR: %s\n" % msg)
    return 2


def main(argv):
    if len(argv) >= 2 and argv[1] == "--selftest":
        return run_selftest()

    if len(argv) < 2 or len(argv) > 4:
        sys.stderr.write(
            "usage: check_bcf_merge_assignment.py DEMAND.csv "
            "[--assignment OUTPUT.csv]\n"
            "       check_bcf_merge_assignment.py --selftest\n")
        return 2

    assign_path = None
    if argv[1].startswith("--"):
        sys.stderr.write(
            "usage: check_bcf_merge_assignment.py DEMAND.csv "
            "[--assignment OUTPUT.csv]\n")
        return 2
    demand_path = argv[1]
    rest = argv[2:]
    if len(rest) == 2 and rest[0] == "--assignment":
        assign_path = rest[1]
    elif len(rest) != 0:
        sys.stderr.write("unexpected extra argument: %r\n" % (rest,))
        return 2

    try:
        meta, _all_rows, demand_rows = parse_demand_csv(demand_path)
    except InputError as e:
        return fail(str(e))

    mfc = meta["num_front_buckets"]
    nbc = meta["num_back_buckets"]
    bcap = meta["back_capacity"]
    total_demand = meta["total_overflow"]
    total_capacity = nbc * bcap

    try:
        max_flow, per_f, loads = solve_assignment(demand_rows, nbc, bcap)
    except RecursionError as e:
        return fail("internal: recursion limit exceeded (%s)" % e)
    except Exception as e:                     # noqa: BLE001 - invariant guard
        return fail("internal solver failure: %s" % e)

    # --- invariants --------------------------------------------------------
    # Every extracted owner flow is nonnegative and cannot exceed its demand.
    # An infeasible maximum flow legitimately leaves one or more owners short.
    assigned = 0
    for (f, ov, b0, b1) in demand_rows:
        t0, t1 = per_f[f]
        if t0 < 0 or t1 < 0 or t0 + t1 > ov:
            return fail("invariant: takes for f=%d (%d+%d) outside demand %d"
                        % (f, t0, t1, ov))
        if b0 == b1 and t1 != 0:
            return fail("invariant: aliased choices have second take for f=%d"
                        % f)
        assigned += t0 + t1
    if assigned != max_flow:
        return fail("invariant: assigned owner flow %d != max_flow %d"
                    % (assigned, max_flow))
    if max_flow < 0 or max_flow > total_demand or max_flow > total_capacity:
        return fail("invariant: max_flow %d outside demand/capacity bounds"
                    % max_flow)

    # 6. every bucket load within capacity
    for b, ld in enumerate(loads):
        if ld < 0 or ld > bcap:
            return fail("invariant: bucket %d load %d outside [0,%d]"
                        % (b, ld, bcap))
    if sum(loads) != max_flow:
        return fail("invariant: sum(bucket loads) %d != max_flow %d"
                    % (sum(loads), max_flow))

    # --- report -------------------------------------------------------------
    feasible = (max_flow == total_demand)
    if feasible:
        for (f, ov, _b0, _b1) in demand_rows:
            t0, t1 = per_f[f]
            if t0 + t1 != ov:
                return fail("invariant: feasible flow leaves demand for f=%d"
                            % f)
    print("case_index=%d" % meta["case_index"])
    print("case_label=%s" % meta["case_label"])
    print("config=%s" % meta["config"])
    print("requested_load=%s" % meta["requested_load"])
    print("total_demand=%d" % total_demand)
    print("total_capacity=%d" % total_capacity)
    print("max_flow=%d" % max_flow)
    print("feasible=%s" % ("YES" if feasible else "NO"))

    if feasible:
        min_ld = min(loads)
        max_ld = max(loads)
        mean_ld = (float(sum(loads)) / nbc) if nbc else 0.0
        n_full = sum(1 for ld in loads if ld == bcap)
        n_unused = sum(1 for ld in loads if ld == 0)
        print("min_backyard_load=%d" % min_ld)
        print("max_backyard_load=%d" % max_ld)
        print("mean_backyard_load=%.6f" % mean_ld)
        print("full_backyard_buckets=%d" % n_full)
        print("unused_backyard_buckets=%d" % n_unused)

        if assign_path:
            try:
                with open(assign_path, "w") as out:
                    out.write("f,overflow,b0,b0_take,b1,b1_take\n")
                    for (f, ov, b0, b1) in sorted(demand_rows):
                        t0, t1 = per_f[f]
                        out.write("%d,%d,%d,%d,%d,%d\n"
                                  % (f, ov, b0, t0, b1, t1))
                print("assignment_path=%s" % assign_path)
            except OSError as e:
                return fail("cannot write assignment file: %s" % e)
        return 0
    else:
        # Unsatisfied demand detail.
        print("unsent_demand="
              "%d" % (total_demand - max_flow))
        unsent_rows = []
        for (f, ov, b0, b1) in sorted(demand_rows):
            t0, t1 = per_f[f]
            left = ov - (t0 + t1)
            if left > 0:
                unsent_rows.append((f, left, b0, b1))
        print("unsent_f_nodes=%d" % len(unsent_rows))
        for (f, left, b0, b1) in unsent_rows:
            print("UNSENT f=%d unsent=%d b0=%d(load=%d) b1=%d(load=%d)"
                  % (f, left, b0, loads[b0], b1, loads[b1]))
        top = sorted(range(nbc), key=lambda b: (-loads[b], b))[:10]
        print("top10_backyard_buckets="
              + ",".join("b%d=%d" % (b, loads[b]) for b in top))
        return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
