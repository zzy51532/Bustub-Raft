#!/usr/bin/env python3
"""Act 5/6 A/B showcase: main SQL listener vs optional event-driven SQL ingress (64 / 128 clients).

Python 3 standard library only.  This script is self-contained orchestration that
imports helper functions read-only from ``showcase_ecommerce_scale.py`` (which in
turn loads ``ecommerce_startup_smoke.py``); neither helper script is modified.

For every (tier, arm) pair it starts a fresh three-node local WSL
``bustub-replica`` cluster on dynamically chosen 127.0.0.1 ports and runs the same
220-event ``order_events`` workload with the same seed, layout, delay and timeouts:

  * ``main``    - nodes start WITHOUT ``--sql-ingress-port``; chaos-client uses only
                  ``--ports <raft ports>`` (no ``--sql-ingress-ports``).
  * ``ingress`` - nodes start with ``--sql-ingress-port <P>`` (distinct per node and
                  from the Raft port) and ``--sql-ingress-workers N`` (default 4);
                  chaos-client gets ``--ports <raft ports> --sql-ingress-ports
                  <ingress ports>``: leader discovery / QueryStats still uses the
                  Raft ports while every SQL RPC uses the ingress listener.

Per arm/tier the script records:
  * workload wall time, events/s, successful-write latency p50/p95/p99 by the same
    nearest-rank definition as ``showcase_ecommerce_scale.py`` (over successful
    ``history.jsonl`` rows, end_ns - start_ns, no interpolation);
  * process exit codes, write ok/failed/unknown, attempts/retries/max attempts;
  * reader observations (ok/failed/unknown, retries, per-reader COUNT
    non-decreasing by seq, SUM range, live + final observations);
  * leader/term and commit/applied/lag from real ``/metrics`` snapshots before and
    after the workload plus 50 ms during-workload samples of threads/VmRSS/fds
    from ``/proc/<pid>`` (peak = max of during samples; peak_including_baseline
    also considers before/after);
  * SQL endpoint evidence from every ok ``history.jsonl`` / ``reads.jsonl`` record
    (``port`` must equal the configured endpoint of ``node``: ingress ports in the
    ingress arm, Raft ports in the main arm);
  * full database reconciliation through the main ports: count, net amount,
    gross/refund, event_id_sum, order_id_sum, by_kind (including refunds),
    by_channel, plus a full ``SELECT ... ORDER BY event_id`` row set equal to plan.csv;
  * cleanup: nodes stopped, no leftover chaos-client/replica processes for this
    run, all allocated ports closed, runtime dirs removed (unless --keep).

Note: the server currently exports NO ingress-specific counters on ``/metrics``
(connections/rejected/busy/handler queue are in-process only), so ingress-arm
results are client-observed plus generic node metrics/resources.

Evidence is written under ``<out-root>/ingress_<YYYYmmdd_HHMMSS>/``:

    ingress_summary.json   full machine-readable summary (all runs + checks + raw-ish results)
    ingress_report.md      human-readable generated report
    model/                 deterministic plan.csv + expected_ledger.json
    tier_<T>/main/...      per-arm evidence: client_<i>/{history.jsonl,reads.jsonl,summary.json},
    tier_<T>/ingress/...   client_<i>.stdout.log/.stderr.log, node_<n>.log, sql/, metrics/,
                           workload.json, tier_result.json, tier_config.json, database_results.json

Exit code 0 iff every run and every top-level check passes.  This is a short
single-host A/B observation, not a capacity benchmark.
"""

from __future__ import annotations

import argparse
import importlib.util
import json
import math
import statistics
import subprocess
import sys
import tempfile
import threading
import time
from datetime import datetime
from pathlib import Path

sys.dont_write_bytecode = True

SCRIPT_PATH = Path(__file__).resolve()
ROOT = SCRIPT_PATH.parents[2]
DEFAULT_OUT_ROOT = ROOT / "artifacts" / "ecommerce-showcase"

SCHEMA = "ecommerce-ingress-showcase/1"
DEFAULT_TIERS = "64,128"
DEFAULT_SEED = 20261226
DEFAULT_TIMEOUT_SECONDS = 180.0
DEFAULT_OP_DELAY_MS = 10
DEFAULT_SAMPLE_INTERVAL_MS = 50.0
DEFAULT_INGRESS_WORKERS = 4
CLIENT_OP_TIMEOUT_MS = 15000
PLAN_ROWS = 220
ARMS = ("main", "ingress")
DDL = (
    "CREATE TABLE order_events(event_id INT PRIMARY KEY, order_id INT, "
    "order_kind INT, channel INT, amount INT);"
)
FULL_ROWS_SQL = "SELECT event_id, order_id, order_kind, channel, amount FROM order_events ORDER BY event_id;"
REFUND_KIND = "5"


def _load_module(name, filename):
    path = SCRIPT_PATH.with_name(filename)
    spec = importlib.util.spec_from_file_location(name, path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"cannot load helper module {path}")
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


sc = _load_module("showcase_ecommerce_scale_for_ingress", "showcase_ecommerce_scale.py")
s = sc.s


# ── Small utilities ─────────────────────────────────────────────────────────
def now_iso():
    return datetime.now().astimezone().isoformat(timespec="milliseconds")


def fmt(value, digits=None):
    if value is None:
        return "n/a"
    if isinstance(value, bool):
        return "yes" if value else "no"
    if isinstance(value, float):
        if digits is not None:
            return f"{value:.{digits}f}"
        return f"{value:g}"
    return str(value)


def int_or_none(value):
    return value if isinstance(value, int) and not isinstance(value, bool) else None


def emit(args, text):
    print(text, file=sys.stderr if args.ci else sys.stdout, flush=True)


def resolve_out_root(raw):
    if raw is None:
        return DEFAULT_OUT_ROOT
    path = Path(raw).expanduser()
    if not path.is_absolute():
        path = Path.cwd() / path
    return path.resolve()


def make_run_dir(out_root):
    out_root.mkdir(parents=True, exist_ok=True)
    stamp = datetime.now().astimezone().strftime("%Y%m%d_%H%M%S")
    suffix = 0
    while True:
        name = f"ingress_{stamp}" + (f"_{suffix}" if suffix else "")
        candidate = out_root / name
        try:
            candidate.mkdir(parents=False, exist_ok=False)
            return candidate, name[len("ingress_"):]
        except FileExistsError:
            suffix += 1


# ── Cluster startup with optional ingress listener ──────────────────────────
def start_cluster(tier_dir, runtime_dir, raft_ports, metrics_ports, ingress_ports, ingress_workers):
    entries = []
    handles = []
    errors = []
    peers = ",".join(str(port) for port in raft_ports)
    for node_id in range(3):
        node_dir = runtime_dir / f"node_{node_id}"
        log_path = tier_dir / f"node_{node_id}.log"
        try:
            node_dir.mkdir(parents=True, exist_ok=True)
            log_handle = open(log_path, "wb")
        except Exception as exc:
            errors.append({"node": node_id, "error": f"{type(exc).__name__}: {exc}"})
            continue
        handles.append(log_handle)
        cmd = [
            str(s.REPLICA_BIN),
            "--id",
            str(node_id),
            "--port",
            str(raft_ports[node_id]),
            "--peers",
            peers,
            "--metrics-port",
            str(metrics_ports[node_id]),
            "--db",
            str(node_dir / "bustub.db"),
            "--raft-data",
            str(node_dir / "raft"),
            "--snapshot-dir",
            str(node_dir / "snap"),
            "--hard-state",
            str(node_dir / "hs.bin"),
            "--pid-file",
            str(node_dir / "pid"),
            "--wait-ms",
            "15000",
        ]
        if ingress_ports:
            cmd += [
                "--sql-ingress-port",
                str(ingress_ports[node_id]),
                "--sql-ingress-workers",
                str(ingress_workers),
            ]
        cmd += ["--serve"]
        try:
            proc = subprocess.Popen(
                cmd,
                cwd=str(ROOT),
                stdin=subprocess.DEVNULL,
                stdout=log_handle,
                stderr=subprocess.STDOUT,
                close_fds=True,
            )
        except Exception as exc:
            errors.append({"node": node_id, "error": f"{type(exc).__name__}: {exc}"})
            continue
        entries.append(
            {
                "node": node_id,
                "pid": proc.pid,
                "proc": proc,
                "command": cmd,
                "log_path": str(log_path),
                "term_sent": False,
                "kill_sent": False,
            }
        )
    return entries, handles, errors


# ── Concurrent workload launch with telemetry sampler ───────────────────────
def run_workload(tier_dir, cfg, arm, raft_ports, ingress_ports, args, targets):
    entries = []
    handles = []
    launch_errors = []
    ports_csv = ",".join(str(port) for port in raft_ports)
    ingress_csv = ",".join(str(port) for port in ingress_ports) if arm == "ingress" else ""
    load_start = time.monotonic()
    for client_idx in range(cfg["processes"]):
        out_dir = tier_dir / f"client_{client_idx}"
        out_dir.mkdir(parents=True, exist_ok=True)
        stdout_path = tier_dir / f"client_{client_idx}.stdout.log"
        stderr_path = tier_dir / f"client_{client_idx}.stderr.log"
        shard_path = tier_dir / "shards" / f"shard_{client_idx:02d}.csv"
        cmd = [
            str(s.CHAOS_CLIENT_BIN),
            "--mode",
            "sql",
            "--sql-workload",
            "orders",
            "--order-plan",
            str(shard_path),
            "--ports",
            ports_csv,
        ]
        if arm == "ingress":
            cmd += ["--sql-ingress-ports", ingress_csv]
        cmd += [
            "--writers",
            str(cfg["writers_per_process"]),
            "--readers",
            str(cfg["readers_per_process"]),
            "--op-delay-ms",
            str(args.op_delay_ms),
            "--timeout-ms",
            str(CLIENT_OP_TIMEOUT_MS),
            "--out-dir",
            str(out_dir),
        ]
        try:
            stdout_handle = open(stdout_path, "wb")
            stderr_handle = open(stderr_path, "wb")
            try:
                client_start = time.monotonic()
                proc = subprocess.Popen(
                    cmd,
                    cwd=str(ROOT),
                    stdin=subprocess.DEVNULL,
                    stdout=stdout_handle,
                    stderr=stderr_handle,
                    close_fds=True,
                )
            except Exception:
                stdout_handle.close()
                stderr_handle.close()
                raise
        except Exception as exc:
            launch_errors.append({"client": client_idx, "error": f"{type(exc).__name__}: {exc}"})
            continue
        handles.append((stdout_handle, stderr_handle))
        entries.append(
            {
                "client": client_idx,
                "pid": proc.pid,
                "proc": proc,
                "command": cmd,
                "stdout_path": str(stdout_path),
                "stderr_path": str(stderr_path),
                "out_dir": str(out_dir),
                "start_mono": client_start,
                "end_mono": None,
                "returncode": None,
                "term_sent": False,
                "kill_sent": False,
            }
        )

    stop_event = threading.Event()
    during_samples = []
    during_raws = []
    sampler_errors = []
    interval_s = float(args.sample_interval_ms) / 1000.0

    def sampler():
        seq = 0
        try:
            while True:
                sample, raws = sc.capture_sample("during", seq, targets, load_start)
                during_samples.append(sample)
                if seq < sc.MAX_RAW_DURING_SAMPLES:
                    during_raws.append({"index": seq, "raws": raws})
                seq += 1
                if stop_event.wait(interval_s):
                    break
        except Exception as exc:  # pragma: no cover - defensive
            sampler_errors.append(f"{type(exc).__name__}: {exc}")

    sampler_thread = threading.Thread(target=sampler, name="metrics-sampler", daemon=True)
    sampler_thread.start()

    timed_out = False
    aborted_reason = None
    try:
        if launch_errors:
            aborted_reason = "launch_error"
        elif len(entries) != cfg["processes"]:
            aborted_reason = "launch_count_mismatch"
        else:
            deadline = load_start + float(args.timeout)
            while True:
                running = False
                for entry in entries:
                    if entry["end_mono"] is not None:
                        continue
                    rc = entry["proc"].poll()
                    if rc is None:
                        running = True
                    else:
                        entry["end_mono"] = time.monotonic()
                        entry["returncode"] = rc
                if not running:
                    break
                if any(
                    entry["end_mono"] is not None and entry["proc"].returncode not in (0,)
                    for entry in entries
                ):
                    aborted_reason = "client_nonzero_exit"
                    break
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    timed_out = True
                    aborted_reason = "timeout"
                    break
                time.sleep(min(0.005, remaining))
    finally:
        finished = time.monotonic()
        stop_event.set()
        try:
            s.stop_process_set(entries, 3.0)
        finally:
            for entry in entries:
                if entry["end_mono"] is None:
                    entry["end_mono"] = finished
                if entry["returncode"] is None:
                    entry["returncode"] = entry["proc"].poll()
            sampler_thread.join(timeout=12.0)
            for stdout_handle, stderr_handle in handles:
                try:
                    stdout_handle.close()
                except Exception:
                    pass
                try:
                    stderr_handle.close()
                except Exception:
                    pass

    if sampler_thread.is_alive():
        sampler_errors.append("sampler thread did not stop within 12s")

    leftover_clients = sc.find_marked_pids(tier_dir, ("chaos-client",))
    clients = []
    for entry in entries:
        proc = entry["proc"]
        rc = proc.poll()
        if rc is None:
            try:
                rc = proc.wait(timeout=1.0)
            except Exception:
                rc = proc.poll()
        end_mono = entry["end_mono"] or finished
        clients.append(
            {
                "client": entry["client"],
                "pid": entry["pid"],
                "returncode": rc,
                "rc": rc,
                "duration_ms": round((end_mono - entry["start_mono"]) * 1000, 2),
                "start_offset_ms": round((entry["start_mono"] - load_start) * 1000, 2),
                "end_offset_ms": round((end_mono - load_start) * 1000, 2),
                "timed_out": bool(timed_out),
                "terminated_by_harness": bool(entry["term_sent"] or entry["kill_sent"]),
                "term_sent": bool(entry["term_sent"]),
                "kill_sent": bool(entry["kill_sent"]),
                "stdout_path": entry["stdout_path"],
                "stderr_path": entry["stderr_path"],
                "out_dir": entry["out_dir"],
                "command": entry["command"],
            }
        )

    wall_ms = round((finished - load_start) * 1000, 2)
    expected_events = cfg["expected_events"]
    throughput = round(expected_events / (wall_ms / 1000.0), 2) if wall_ms > 0 else None

    sample_times = [sample["t_ms"] for sample in during_samples if isinstance(sample.get("t_ms"), (int, float))]
    gaps = [round(sample_times[i] - sample_times[i - 1], 3) for i in range(1, len(sample_times))]
    sampling = {
        "requested_interval_ms": float(args.sample_interval_ms),
        "during_sample_count": len(during_samples),
        "during_raw_samples_saved": len(during_raws),
        "raw_retention_limit": sc.MAX_RAW_DURING_SAMPLES,
        "first_sample_t_ms": sample_times[0] if sample_times else None,
        "last_sample_t_ms": sample_times[-1] if sample_times else None,
        "gap_ms": {
            "min": min(gaps) if gaps else None,
            "median": round(statistics.median(gaps), 3) if gaps else None,
            "max": max(gaps) if gaps else None,
        },
        "sampler_errors": sampler_errors,
        "note": (
            "Background sampler polls all three nodes sequentially per sample "
            "(/metrics HTTP + /proc). t_ms is the sample-start offset from the "
            "orchestrator load_start monotonic clock; raw during snapshots are "
            f"retained for the first {sc.MAX_RAW_DURING_SAMPLES} samples."
        ),
    }
    workload = {
        "wall_ms": wall_ms,
        "load_seconds": round(wall_ms / 1000.0, 6),
        "throughput_events_per_s": throughput,
        "throughput_basis": {"events": expected_events, "formula": "events / (wall_ms / 1000)"},
        "timeout_seconds": float(args.timeout),
        "op_delay_ms": int(args.op_delay_ms),
        "timed_out": timed_out,
        "aborted_reason": aborted_reason,
        "clients": clients,
        "launch_errors": launch_errors,
        "leftover_client_pids": leftover_clients,
        "cleanup": {
            "all_launched": len(clients) == cfg["processes"] and not launch_errors,
            "children_stopped": all(client.get("returncode") is not None for client in clients),
            "killed_clients": [
                client["client"] for client in clients if client["term_sent"] or client["kill_sent"]
            ],
        },
        "sampling": sampling,
        "wall_clock_start": None,
    }
    return workload, during_samples, during_raws


# ── Validation helpers ──────────────────────────────────────────────────────
def analyze_endpoint_evidence(tier_dir, cfg, arm, raft_ports, ingress_ports, checks):
    """Check that every ok SQL RPC recorded the endpoint the arm is supposed to use."""
    expected_ports = ingress_ports if arm == "ingress" else raft_ports
    port_counts = {}
    node_counts = {}
    violations = []
    checked = 0
    write_checked = 0
    read_checked = 0
    for client_idx in range(cfg["processes"]):
        files = [("history.jsonl", "write")]
        if cfg["readers_per_process"] > 0:
            files.append(("reads.jsonl", "read"))
        for filename, kind in files:
            records, errors = s.load_jsonl(tier_dir / f"client_{client_idx}" / filename)
            for error in errors:
                violations.append(f"client_{client_idx}/{filename}: {error}")
            for rec in records:
                if rec.get("status") != "ok":
                    continue
                checked += 1
                if kind == "write":
                    write_checked += 1
                else:
                    read_checked += 1
                node = rec.get("node")
                port = rec.get("port")
                port_counts[str(port)] = port_counts.get(str(port), 0) + 1
                node_counts[str(node)] = node_counts.get(str(node), 0) + 1
                if not isinstance(node, int) or isinstance(node, bool) or not (0 <= node < len(expected_ports)):
                    violations.append(f"client_{client_idx}/{filename}: bad node {node!r}")
                elif port != expected_ports[node]:
                    violations.append(
                        f"client_{client_idx}/{filename}: node {node} used port {port!r}, "
                        f"expected {expected_ports[node]}"
                    )
    ok = checked > 0 and not violations
    evidence = {
        "arm": arm,
        "main_ports": raft_ports,
        "ingress_ports": ingress_ports,
        "expected_sql_endpoint_ports": expected_ports,
        "checked_ok_records": checked,
        "checked_ok_write_records": write_checked,
        "checked_ok_read_records": read_checked,
        "port_counts": port_counts,
        "node_counts": node_counts,
        "violations": violations[:25],
        "all_sql_used_expected_endpoint": bool(ok),
        "note": (
            "chaos-client records result/observation \"port\" from the SQL endpoint that served the "
            "ok RPC (ingress ports with --sql-ingress-ports, main ports otherwise). SQL setup/replay/"
            "verify share the same ExecuteSqlRetrying transport selection."
        ),
    }
    s.add_check(
        checks,
        "endpoint.all_sql_used_expected_endpoint",
        ok,
        detail=(
            f"expected_ports={expected_ports} checked={checked} (writes={write_checked}, reads={read_checked}) "
            f"port_counts={port_counts} violations={evidence['violations'][:5]}"
        ),
        expected=expected_ports,
        actual=port_counts,
    )
    if arm == "ingress":
        distinct_ok = (
            len(set(ingress_ports)) == 3
            and all(ingress_ports[i] != raft_ports[i] for i in range(3))
            and not (set(ingress_ports) & set(raft_ports))
        )
        s.add_check(
            checks,
            "endpoint.ingress_ports_distinct_from_main",
            distinct_ok,
            detail=f"ingress={ingress_ports} main={raft_ports}",
        )
    return evidence


def validate_full_rows(tier_dir, raft_ports, model_info, node_entries, checks):
    plan = model_info["plan_rows"]
    rec = s.execute_sql(raft_ports, FULL_ROWS_SQL, "99_full_rows", tier_dir / "sql")
    parsed_rows = []
    error = None
    if rec.get("timed_out") or rec.get("returncode") != 0:
        error = f"rc={rec.get('returncode')} timed_out={rec.get('timed_out')}"
    elif not s.sql_output_ok(rec):
        error = f"sql client did not return OK; stderr={s.clip(rec.get('stderr', ''), 160)}"
    else:
        lines = [line.rstrip("\r") for line in (rec.get("stdout") or "").splitlines()]
        nonempty = [line for line in lines if line.strip() != ""]
        if nonempty and nonempty[-1].strip() == "OK":
            nonempty = nonempty[:-1]
        for line in nonempty:
            parts = [part.strip() for part in line.split("\t")]
            while parts and parts[-1] == "":
                parts.pop()
            if len(parts) != 5 or not all(s.INT_RE.fullmatch(part) for part in parts):
                error = f"unexpected row format: {line!r}"
                break
            parsed_rows.append(tuple(int(part) for part in parts))
    expected_rows = [plan[event_id] for event_id in sorted(plan)]
    actual_set = set(parsed_rows)
    duplicates = len(parsed_rows) != len(actual_set)
    set_equal = not duplicates and actual_set == set(expected_rows)
    order_equal = parsed_rows == expected_rows
    ok = error is None and set_equal and len(parsed_rows) == len(expected_rows)
    row_detail = {
        "sql": FULL_ROWS_SQL,
        "returncode": rec.get("returncode"),
        "timed_out": rec.get("timed_out"),
        "stdout_path": rec.get("stdout_path"),
        "stderr_path": rec.get("stderr_path"),
        "rows_parsed": len(parsed_rows),
        "rows_expected": len(expected_rows),
        "duplicates": duplicates,
        "set_equal_to_plan": bool(set_equal),
        "order_equal_to_plan_by_event_id": bool(order_equal),
        "error": error,
        "ok": bool(ok),
    }
    s.add_check(
        checks,
        "db.full_rows_equal_plan",
        ok,
        detail=(
            f"rows_parsed={len(parsed_rows)} rows_expected={len(expected_rows)} duplicates={duplicates} "
            f"set_equal={set_equal} ordered_equal={order_equal} error={error}"
        ),
        expected=len(expected_rows),
        actual=len(parsed_rows),
    )
    return row_detail


# ── One (tier, arm) run ─────────────────────────────────────────────────────
def run_arm_tier(arm, cfg, args, run_dir, temp_root, model_info):
    threads = cfg["threads"]
    label = f"tier_{threads}/{arm}"
    tier_dir = run_dir / f"tier_{threads}" / arm
    runtime_dir = temp_root / f"tier_{threads}_{arm}"
    tier_dir.mkdir(parents=True, exist_ok=True)
    runtime_dir.mkdir(parents=True, exist_ok=True)
    checks = []
    expected_count = len(model_info["plan_rows"])
    cfg = dict(cfg)
    cfg["expected_events"] = expected_count
    result = {
        "label": label,
        "tier": threads,
        "arm": arm,
        "status": "FAIL",
        "started_at": now_iso(),
        "finished_at": None,
        "duration_ms": None,
        "threads": cfg["threads"],
        "processes": cfg["processes"],
        "writers_per_process": cfg["writers_per_process"],
        "readers_per_process": cfg["readers_per_process"],
        "writers_total": cfg["writers_total"],
        "readers_total": cfg["readers_total"],
        "expected_events": expected_count,
        "ingress_workers": int(args.sql_ingress_workers) if arm == "ingress" else None,
        "ports": None,
        "checks": checks,
        "checks_passed": 0,
        "checks_total": 0,
        "failures": [],
        "error": None,
        "cluster": {"nodes": [], "node_commands": [], "node_logs": [], "startup": None, "post_create": None, "final": None},
        "shards": None,
        "workload": None,
        "writes": None,
        "readers": None,
        "endpoint_evidence": None,
        "database": {"ddl": None, "queries": [], "all_queries_ok": False, "full_rows": None, "refunds": None},
        "telemetry": None,
        "cleanup": None,
        "paths": {"tier_dir": str(tier_dir), "runtime_dir": str(runtime_dir)},
    }
    checks = result["checks"]
    started_mono = time.monotonic()
    node_entries = []
    node_handles = []
    raft_ports = []
    metrics_ports = []
    ingress_ports = []

    try:
        port_count = 9 if arm == "ingress" else 6
        ports = s.allocate_free_ports(port_count)
        raft_ports = ports[:3]
        metrics_ports = ports[3:6]
        ingress_ports = ports[6:9] if arm == "ingress" else []
        result["ports"] = {
            "raft": raft_ports,
            "metrics": metrics_ports,
            "ingress": ingress_ports,
            "allocated": ports,
        }
        ports_ok = len(ports) == port_count and len(set(ports)) == port_count
        s.add_check(checks, "ports.allocated_unique", ports_ok, detail=f"ports={ports}", expected=port_count, actual=len(set(ports)))
        if not ports_ok:
            return result
        s.write_json(
            tier_dir / "tier_config.json",
            {
                "label": label,
                "tier": threads,
                "arm": arm,
                "threads": cfg["threads"],
                "processes": cfg["processes"],
                "writers_per_process": cfg["writers_per_process"],
                "readers_per_process": cfg["readers_per_process"],
                "writers_total": cfg["writers_total"],
                "readers_total": cfg["readers_total"],
                "ports": result["ports"],
                "ingress_workers": result["ingress_workers"],
                "client_op_timeout_ms": CLIENT_OP_TIMEOUT_MS,
                "op_delay_ms": args.op_delay_ms,
                "sql_ingress_mode": arm == "ingress",
            },
        )

        shard_result = s.prepare_shards(
            tier_dir, model_info["plan_rows"], model_info["plan_path"], cfg["processes"], checks
        )
        result["shards"] = shard_result
        if not shard_result["command_ok"] or not shard_result["files_valid"] or not shard_result["union_ok"]:
            s.add_check(checks, "workload.executed", False, detail="skipped: sharding failed")
            return result

        node_entries, node_handles, launch_errors = start_cluster(
            tier_dir, runtime_dir, raft_ports, metrics_ports, ingress_ports, args.sql_ingress_workers
        )
        result["cluster"]["node_commands"] = [entry["command"] for entry in node_entries]
        result["cluster"]["node_logs"] = [
            {"node": entry["node"], "pid": entry["pid"], "log": entry["log_path"]} for entry in node_entries
        ]
        nodes_started = len(node_entries) == 3 and not launch_errors
        s.add_check(
            checks,
            "cluster.nodes_started",
            nodes_started,
            detail=f"started={len(node_entries)}/3 launch_errors={s.clip(json.dumps(launch_errors, ensure_ascii=False), 400)}",
            expected=3,
            actual=len(node_entries),
        )
        if not nodes_started:
            s.add_check(checks, "workload.executed", False, detail="skipped: cluster did not start")
            return result

        ready_ok, startup_snaps, startup_state, ready_info = s.wait_for_cluster_state(
            metrics_ports,
            s.READY_TIMEOUT_SECONDS,
            min_common_commit=1,
            procs=node_entries,
            require_readyz=True,
        )
        s.save_metric_snapshots(startup_snaps, tier_dir, "metrics_startup")
        result["cluster"]["readyz"] = ready_info
        s.write_json(tier_dir / "readyz.json", ready_info)
        result["cluster"]["startup"] = startup_state
        readyz_ok = all(
            (isinstance(info, dict) and info.get("status") == 200)
            for key, info in ready_info.items()
            if key != "exited_nodes"
        ) and len([key for key in ready_info if key != "exited_nodes"]) == 3
        s.add_check(
            checks,
            "cluster.readyz_ok",
            readyz_ok,
            detail=f"readyz={ {k: (v.get('status') if isinstance(v, dict) else v) for k, v in ready_info.items()} }",
        )
        s.add_check(
            checks,
            "cluster.startup_converged",
            ready_ok,
            detail=(
                f"leader_node={startup_state.get('leader_node')} term={startup_state.get('term')} "
                f"commit={startup_state.get('common_commit_index')} applied={startup_state.get('common_applied_index')}; "
                f"reason={s.clip(startup_state.get('reason', ''), 400)}"
            ),
        )
        if not ready_ok:
            s.add_check(checks, "workload.executed", False, detail="skipped: startup did not converge")
            return result
        baseline_commit = startup_state["common_commit_index"]

        # Ingress listener must actually be accepting connections in the ingress arm.
        if arm == "ingress":
            listening = {str(i): s.port_open(port) for i, port in enumerate(ingress_ports)}
            ingress_command_ok = all(
                "--sql-ingress-port" in entry["command"]
                and entry["command"][entry["command"].index("--sql-ingress-port") + 1] == str(ingress_ports[entry["node"]])
                and "--sql-ingress-workers" in entry["command"]
                and entry["command"][entry["command"].index("--sql-ingress-workers") + 1] == str(args.sql_ingress_workers)
                for entry in node_entries
            )
            s.add_check(
                checks,
                "ingress.ports_listening",
                all(listening.values()) and ingress_command_ok,
                detail=f"listening={listening} node_commands_have_ingress_flags={ingress_command_ok} workers={args.sql_ingress_workers}",
            )
        else:
            no_ingress_args = all("--sql-ingress-port" not in entry["command"] for entry in node_entries)
            s.add_check(
                checks,
                "ingress.disabled_in_main_arm",
                no_ingress_args,
                detail=f"node_commands_without_--sql-ingress-port={no_ingress_args}",
            )

        ddl_rec = s.execute_sql(raft_ports, DDL, "00_create_table", tier_dir / "sql")
        result["database"]["ddl"] = ddl_rec
        ddl_rc_ok = ddl_rec["returncode"] == 0 and not ddl_rec["timed_out"]
        ddl_output_ok = s.sql_output_ok(ddl_rec) and "Table created" in (ddl_rec.get("stdout") or "")
        s.add_check(
            checks,
            "ddl.rc_zero",
            ddl_rc_ok,
            detail=f"rc={ddl_rec['returncode']} timed_out={ddl_rec['timed_out']} stdout={s.clip(ddl_rec['stdout'], 240)!r} stderr={s.clip(ddl_rec['stderr'], 160)!r}",
            expected=0,
            actual=ddl_rec["returncode"],
        )
        s.add_check(
            checks,
            "ddl.output_ok",
            ddl_output_ok,
            detail=f"stdout={s.clip(ddl_rec['stdout'], 300)!r}",
            expected="Table created ... + OK",
            actual=s.clip(ddl_rec["stdout"], 300),
        )
        if not (ddl_rc_ok and ddl_output_ok):
            s.add_check(checks, "workload.executed", False, detail="skipped: CREATE TABLE failed; DDL never retried")
            return result

        post_ok, post_snaps, post_state, _ = s.wait_for_cluster_state(
            metrics_ports,
            s.CONVERGE_TIMEOUT_SECONDS,
            min_common_commit=baseline_commit + 1,
            procs=node_entries,
            require_readyz=False,
        )
        s.save_metric_snapshots(post_snaps, tier_dir, "metrics_post_create")
        result["cluster"]["post_create"] = post_state
        s.add_check(
            checks,
            "cluster.post_create_converged",
            post_ok,
            detail=(
                f"before_commit={baseline_commit} common_commit={post_state.get('common_commit_index')} "
                f"applied={post_state.get('common_applied_index')} term={post_state.get('term')} "
                f"leader_node={post_state.get('leader_node')}; reason={s.clip(post_state.get('reason', ''), 400)}"
            ),
            expected=f">= {baseline_commit + 1}",
            actual=post_state.get("common_commit_index"),
        )
        if not post_ok:
            s.add_check(checks, "workload.executed", False, detail="skipped: DDL did not converge before workload")
            return result
        post_create_commit = post_state["common_commit_index"]

        targets = [
            {"node": entry["node"], "pid": entry["pid"], "metrics_port": metrics_ports[entry["node"]]}
            for entry in node_entries
        ]
        before_sample, before_raws = sc.capture_sample("before", 0, targets, None)

        workload, during_samples, during_raws = run_workload(
            tier_dir, cfg, arm, raft_ports, ingress_ports, args, targets
        )
        result["workload"] = workload
        s.write_json(tier_dir / "workload.json", workload)

        s.add_check(
            checks,
            "clients.all_launched",
            len(workload["clients"]) == cfg["processes"] and not workload["launch_errors"],
            detail=f"launched={len(workload['clients'])}/{cfg['processes']} launch_errors={workload['launch_errors']}",
            expected=cfg["processes"],
            actual=len(workload["clients"]),
        )
        all_clients_ok = (
            len(workload["clients"]) == cfg["processes"]
            and all(client.get("returncode") == 0 and not client.get("terminated_by_harness") for client in workload["clients"])
            and not workload["launch_errors"]
        )
        s.add_check(
            checks,
            "clients.all_rc_zero",
            all_clients_ok,
            detail=", ".join(
                f"client_{client['client']}: rc={client.get('returncode')} term={client.get('term_sent')} "
                f"kill={client.get('kill_sent')} dur_ms={client.get('duration_ms')}"
                for client in workload["clients"]
            ),
            expected=[0] * cfg["processes"],
            actual=[client.get("returncode") for client in workload["clients"]],
        )
        no_abort = not workload["timed_out"] and workload["aborted_reason"] is None
        s.add_check(
            checks,
            "workload.no_timeout_or_abort",
            no_abort,
            detail=f"timed_out={workload['timed_out']} aborted_reason={workload['aborted_reason']} timeout_seconds={workload['timeout_seconds']}",
            expected={"timed_out": False, "aborted_reason": None},
            actual={"timed_out": workload["timed_out"], "aborted_reason": workload["aborted_reason"]},
        )
        s.add_check(
            checks,
            "clients.no_leftover_processes",
            not workload.get("leftover_client_pids"),
            detail=f"leftover chaos-client pids with this tier/arm out-dir marker: {workload.get('leftover_client_pids')}",
        )

        final_ok, final_snaps, final_state, _ = s.wait_for_cluster_state(
            metrics_ports,
            s.CONVERGE_TIMEOUT_SECONDS,
            min_common_commit=post_create_commit,
            procs=node_entries,
            require_readyz=False,
        )
        s.save_metric_snapshots(final_snaps, tier_dir, "metrics_final")
        result["cluster"]["final"] = final_state
        after_sample, after_raws = sc.capture_sample("after", len(during_samples), targets, None)
        s.add_check(
            checks,
            "cluster.final_converged",
            final_ok,
            detail=(
                f"leader_node={final_state.get('leader_node')} term={final_state.get('term')} "
                f"commit={final_state.get('common_commit_index')} applied={final_state.get('common_applied_index')} "
                f"min_commit={post_create_commit}; reason={s.clip(final_state.get('reason', ''), 400)}"
            ),
            expected={"apply_lag": 0, "commit_equals_applied_across_nodes": True},
            actual={
                "commit": [node.get("commit_index") for node in final_state.get("nodes", [])],
                "applied": [node.get("last_applied") for node in final_state.get("nodes", [])],
                "apply_lag": [node.get("apply_lag") for node in final_state.get("nodes", [])],
            },
        )
        final_commit = final_state.get("common_commit_index")
        commit_delta = final_commit - post_create_commit if isinstance(final_commit, int) else None
        s.add_check(
            checks,
            "cluster.final_commit_delta_equals_inserts",
            commit_delta == expected_count,
            detail=(
                f"final_commit={final_commit} post_create_commit={post_create_commit} delta={commit_delta} "
                f"expected_inserts={expected_count}"
            ),
            expected=expected_count,
            actual=commit_delta,
        )

        sc.write_timeline(
            tier_dir,
            cfg,
            before_sample,
            before_raws,
            during_samples,
            during_raws,
            after_sample,
            after_raws,
            float(args.sample_interval_ms),
        )
        telemetry = sc.build_telemetry(cfg, before_sample, after_sample, during_samples, workload["sampling"])
        result["telemetry"] = telemetry
        sampling = telemetry["sampling"]
        s.add_check(
            checks,
            "telemetry.samples_collected",
            sampling.get("during_sample_count", 0) >= 1 and not sampling.get("sampler_errors"),
            detail=(
                f"before=1 during={sampling.get('during_sample_count')} after=1 "
                f"raw_during_saved={sampling.get('during_raw_samples_saved')} sampler_errors={sampling.get('sampler_errors')}"
            ),
        )
        convergence = telemetry.get("convergence") or {}
        s.add_check(
            checks,
            "telemetry.after_converged",
            bool(convergence.get("converged")) and convergence.get("common_commit") == final_commit,
            detail=(
                f"after_sample common_commit={convergence.get('common_commit')} common_applied={convergence.get('common_applied')} "
                f"lag_zero={convergence.get('apply_lag_zero_all_nodes')} final_commit={final_commit}"
            ),
        )
        leader_info = telemetry.get("leader") or {}
        leader_term_stable = (
            leader_info.get("before_node") is not None
            and leader_info.get("before_node") == leader_info.get("after_node")
            and not leader_info.get("changed")
            and telemetry.get("term_before") is not None
            and telemetry.get("term_before") == telemetry.get("term_after")
        )
        s.add_check(
            checks,
            "cluster.leader_term_stable",
            leader_term_stable,
            detail=(
                f"leader before={leader_info.get('before_node')} after={leader_info.get('after_node')} "
                f"term before={telemetry.get('term_before')} after={telemetry.get('term_after')}"
            ),
        )

        result["writes"] = sc.analyze_writes(tier_dir, cfg, model_info["plan_rows"], checks)
        result["readers"] = sc.analyze_readers(tier_dir, cfg, model_info["expected"], checks)
        result["endpoint_evidence"] = analyze_endpoint_evidence(
            tier_dir, cfg, arm, raft_ports, ingress_ports, checks
        )
        if arm == "main":
            clients_without_ingress = all(
                "--sql-ingress-ports" not in client.get("command", []) for client in workload["clients"]
            )
            s.add_check(
                checks,
                "endpoint.main_arm_clients_without_ingress_flag",
                clients_without_ingress,
                detail=f"all {len(workload['clients'])} chaos-client commands omit --sql-ingress-ports: {clients_without_ingress}",
            )
        else:
            clients_with_ingress = all(
                "--sql-ingress-ports" in client.get("command", [])
                and client["command"][client["command"].index("--sql-ingress-ports") + 1]
                == ",".join(str(port) for port in ingress_ports)
                for client in workload["clients"]
            )
            s.add_check(
                checks,
                "endpoint.ingress_arm_clients_use_ingress_flag",
                clients_with_ingress,
                detail=f"all {len(workload['clients'])} chaos-client commands pass --sql-ingress-ports {','.join(str(p) for p in ingress_ports)}: {clients_with_ingress}",
            )

        db = sc.validate_database(tier_dir, raft_ports, model_info, node_entries, checks)
        db["ddl"] = result["database"].get("ddl")
        ledger = model_info["expected"]
        refund_actual = (db.get("by_kind") or {}).get(REFUND_KIND) or {}
        refund_expected = {
            "count": ledger.get("refund_count", (ledger.get("by_kind") or {}).get(REFUND_KIND, {}).get("count")),
            "amount": (ledger.get("totals") or {}).get("refund_amount"),
        }
        refund_ok = (
            refund_expected["count"] is not None
            and refund_actual.get("count") == refund_expected["count"]
            and refund_actual.get("amount") == refund_expected["amount"]
        )
        db["refunds"] = {"expected": refund_expected, "actual": refund_actual, "ok": bool(refund_ok)}
        s.add_check(
            checks,
            "db.refunds",
            refund_ok,
            detail=f"refund kind={REFUND_KIND} expected={refund_expected} actual={refund_actual}",
            expected=refund_expected,
            actual=refund_actual,
        )
        db["full_rows"] = validate_full_rows(tier_dir, raft_ports, model_info, node_entries, checks)
        db["expected"]["refund_count"] = ledger.get("refund_count")
        result["database"] = db
        s.write_json(tier_dir / "database_results.json", result["database"])
        return result
    except Exception as exc:
        result["error"] = f"{type(exc).__name__}: {exc}"
        s.add_check(checks, "tier.execution", False, detail=result["error"])
        return result
    finally:
        cleanup = s.cleanup_tier(
            node_entries,
            node_handles,
            list(raft_ports) + list(ingress_ports),
            metrics_ports,
            runtime_dir,
            args.keep,
        )
        result["cleanup"] = cleanup
        s.add_check(
            checks,
            "cleanup.nodes_stopped",
            cleanup["nodes_stopped"],
            detail=(
                f"leftover_pids={cleanup.get('leftover_processes')} nodes="
                f"{[{'node': n['node'], 'pid': n['pid'], 'rc': n['returncode'], 'term': n['term_sent'], 'kill': n['kill_sent']} for n in cleanup.get('nodes', [])]}"
            ),
        )
        s.add_check(
            checks,
            "cleanup.ports_closed",
            cleanup["ports_closed"],
            detail=f"ports={cleanup.get('ports')} still_open={cleanup.get('open_ports_after')}",
        )
        runtime_detail = (
            f"keep={args.keep} runtime_dir={cleanup.get('runtime_dir')} "
            f"exists_after={cleanup.get('runtime_exists_after')} removed={cleanup.get('runtime_removed')} "
            f"kept={cleanup.get('runtime_dir_kept')}"
        )
        if cleanup.get("runtime_remove_error"):
            runtime_detail += f" error={cleanup['runtime_remove_error']}"
        s.add_check(checks, "cleanup.runtime_dirs", cleanup["runtime_ok"], detail=runtime_detail)
        leftover_clients = sc.find_marked_pids(tier_dir, ("chaos-client",))
        s.add_check(
            checks,
            "cleanup.no_client_processes",
            not leftover_clients,
            detail=f"chaos-client pids still present with tier dir marker: {leftover_clients}",
        )
        result["finished_at"] = now_iso()
        result["duration_ms"] = round((time.monotonic() - started_mono) * 1000, 2)
        result["checks_total"] = len(checks)
        result["checks_passed"] = sum(1 for check in checks if check.get("ok"))
        result["failures"] = [
            {"name": check.get("name"), "detail": check.get("detail", "")} for check in checks if not check.get("ok")
        ]
        result["status"] = (
            "PASS"
            if result["checks_total"] > 0 and result["checks_passed"] == result["checks_total"] and not result["error"]
            else "FAIL"
        )
        s.write_json(tier_dir / "tier_result.json", result)


# ── Summary extraction / compact output / report ────────────────────────────
def run_metrics(result):
    telemetry = result.get("telemetry") or {}
    workload = result.get("workload") or {}
    writes = result.get("writes") or {}
    readers = result.get("readers") or {}
    database = result.get("database") or {}
    endpoint = result.get("endpoint_evidence") or {}
    latency = writes.get("latency_ms") or {}
    leader = telemetry.get("leader") or {}
    conv = telemetry.get("convergence") or {}
    nodes = {}
    for nid, node in sorted((telemetry.get("nodes") or {}).items(), key=lambda item: int(item[0])):
        res = node.get("resources") or {}
        nodes[str(nid)] = {
            "threads_before": (res.get("before") or {}).get("threads"),
            "threads_after": (res.get("after") or {}).get("threads"),
            "threads_peak_during": (res.get("peak_during") or {}).get("threads"),
            "threads_peak_including_baseline": (res.get("peak_including_baseline") or {}).get("threads"),
            "rss_kb_before": (res.get("before") or {}).get("vm_rss_kb"),
            "rss_kb_after": (res.get("after") or {}).get("vm_rss_kb"),
            "rss_kb_peak_during": (res.get("peak_during") or {}).get("vm_rss_kb"),
            "rss_kb_peak_including_baseline": (res.get("peak_including_baseline") or {}).get("vm_rss_kb"),
            "fds_before": (res.get("before") or {}).get("fd_count"),
            "fds_after": (res.get("after") or {}).get("fd_count"),
            "fds_peak_during": (res.get("peak_during") or {}).get("fd_count"),
            "fds_peak_including_baseline": (res.get("peak_including_baseline") or {}).get("fd_count"),
        }
    return {
        "tier": result.get("tier"),
        "arm": result.get("arm"),
        "status": result.get("status"),
        "checks_passed": result.get("checks_passed"),
        "checks_total": result.get("checks_total"),
        "failures": result.get("failures") or [],
        "layout": {
            "threads": result.get("threads"),
            "processes": result.get("processes"),
            "writers_per_process": result.get("writers_per_process"),
            "readers_per_process": result.get("readers_per_process"),
            "writers_total": result.get("writers_total"),
            "readers_total": result.get("readers_total"),
            "expected_events": result.get("expected_events"),
        },
        "ports": result.get("ports"),
        "ingress_workers": result.get("ingress_workers"),
        "wall_ms": workload.get("wall_ms"),
        "events_per_s": workload.get("throughput_events_per_s"),
        "timed_out": workload.get("timed_out"),
        "aborted_reason": workload.get("aborted_reason"),
        "write_latency_ms": {
            "method": latency.get("method"),
            "sample_count": latency.get("sample_count"),
            "p50": latency.get("p50_ms"),
            "p95": latency.get("p95_ms"),
            "p99": latency.get("p99_ms"),
            "min": latency.get("min_ms"),
            "max": latency.get("max_ms"),
            "mean": latency.get("mean_ms"),
        },
        "writes": {
            "total": writes.get("total"),
            "ok": writes.get("ok"),
            "failed": writes.get("failed"),
            "unknown": writes.get("unknown"),
            "attempts": writes.get("attempts"),
            "retries": writes.get("retries"),
            "ops_with_retries": writes.get("ops_with_retries"),
            "max_attempts": writes.get("max_attempts"),
            "summary_retries": writes.get("summary_retries"),
            "summary_max_attempts": writes.get("summary_max_attempts"),
        },
        "readers": {
            "observations": readers.get("observations"),
            "ok": readers.get("ok"),
            "failed": readers.get("failed"),
            "unknown": readers.get("unknown"),
            "attempts": readers.get("attempts"),
            "retries": readers.get("retries"),
            "max_attempts": readers.get("max_attempts"),
            "live_observations": readers.get("live_observations"),
            "final_observations": readers.get("final_observations"),
            "expected_reader_threads": readers.get("expected_reader_threads"),
            "actual_reader_threads": readers.get("actual_reader_threads"),
            "count_monotonic": readers.get("count_monotonic"),
            "count_min": readers.get("count_min"),
            "count_max": readers.get("count_max"),
            "sum_min": readers.get("sum_min"),
            "sum_max": readers.get("sum_max"),
            "sum_monotonic_asserted": readers.get("sum_monotonic_asserted"),
        },
        "leader": {
            "before": leader.get("before_node"),
            "after": leader.get("after_node"),
            "changed": leader.get("changed"),
            "term_before": telemetry.get("term_before"),
            "term_after": telemetry.get("term_after"),
        },
        "commit": {
            "post_create_commit": (result.get("cluster") or {}).get("post_create", {}).get("common_commit_index")
            if isinstance((result.get("cluster") or {}).get("post_create"), dict)
            else None,
            "final_commit": conv.get("common_commit"),
            "final_applied": conv.get("common_applied"),
            "delta_vs_post_create": (
                conv.get("common_commit") - ((result.get("cluster") or {}).get("post_create") or {}).get("common_commit_index")
                if isinstance(conv.get("common_commit"), int)
                and isinstance(((result.get("cluster") or {}).get("post_create") or {}).get("common_commit_index"), int)
                else None
            ),
            "apply_lag_by_node": conv.get("apply_lag_by_node"),
            "commit_equals_applied": conv.get("commit_equals_applied_across_nodes"),
            "apply_lag_zero": conv.get("apply_lag_zero_all_nodes"),
            "converged": conv.get("converged"),
        },
        "nodes": nodes,
        "endpoint": {
            "main_ports": endpoint.get("main_ports"),
            "ingress_ports": endpoint.get("ingress_ports"),
            "expected_sql_endpoint_ports": endpoint.get("expected_sql_endpoint_ports"),
            "checked_ok_records": endpoint.get("checked_ok_records"),
            "checked_ok_write_records": endpoint.get("checked_ok_write_records"),
            "checked_ok_read_records": endpoint.get("checked_ok_read_records"),
            "port_counts": endpoint.get("port_counts"),
            "all_sql_used_expected_endpoint": endpoint.get("all_sql_used_expected_endpoint"),
        },
        "database": {
            "totals": database.get("totals"),
            "by_kind": database.get("by_kind"),
            "by_channel": database.get("by_channel"),
            "refunds": database.get("refunds"),
            "full_rows": {
                "ok": (database.get("full_rows") or {}).get("ok"),
                "rows_parsed": (database.get("full_rows") or {}).get("rows_parsed"),
                "rows_expected": (database.get("full_rows") or {}).get("rows_expected"),
                "set_equal_to_plan": (database.get("full_rows") or {}).get("set_equal_to_plan"),
                "order_equal_to_plan_by_event_id": (database.get("full_rows") or {}).get("order_equal_to_plan_by_event_id"),
            },
            "all_queries_ok": database.get("all_queries_ok"),
        },
        "telemetry_sampling": {
            "during_sample_count": (telemetry.get("sampling") or {}).get("during_sample_count"),
            "sampler_errors": (telemetry.get("sampling") or {}).get("sampler_errors"),
        },
    }


def compact_summary(summary):
    runs = [run_metrics(result) for result in summary.get("runs") or []]
    failed = [{"scope": "top", "name": check.get("name"), "detail": check.get("detail", "")} for check in summary.get("checks") or [] if not check.get("ok")]
    for run in runs:
        for failure in run.get("failures") or []:
            failed.append({"scope": f"tier_{run['tier']}/{run['arm']}", "name": failure.get("name"), "detail": failure.get("detail")})
    return {
        "schema": summary.get("schema"),
        "pass": bool(summary.get("pass")),
        "run_dir": summary.get("run_dir"),
        "run_stamp": summary.get("run_stamp"),
        "duration_ms": summary.get("duration_ms"),
        "seed": (summary.get("options") or {}).get("seed"),
        "options": summary.get("options"),
        "checks_passed": summary.get("checks_passed"),
        "checks_total": summary.get("checks_total"),
        "failed_checks": failed,
        "runs": runs,
        "cleanup": summary.get("cleanup"),
    }


def _table(headers, rows):
    lines = ["| " + " | ".join(str(cell) for cell in headers) + " |", "|" + "|".join("---" for _ in headers) + "|"]
    for row in rows:
        lines.append("| " + " | ".join(str(cell).replace("|", "\\|") for cell in row) + " |")
    return "\n".join(lines)


def _lat(run):
    return run.get("write_latency_ms") or {}


def _triple(run, key):
    value = _lat(run).get(key)
    return fmt(value, 4) if isinstance(value, (int, float)) else "n/a"


def build_report(summary):
    options = summary.get("options") or {}
    model = summary.get("model") or {}
    runs = [run_metrics(result) for result in summary.get("runs") or []]
    indexed = {(run["tier"], run["arm"]): run for run in runs}
    tiers = summary.get("tiers_list") or sorted({run["tier"] for run in runs})
    lines = []
    add = lines.append
    add(f"# 128 并发与 SQL 入口 A/B 实测证据（`{summary.get('run_stamp')}`）")
    add("")
    add(f"- **Run directory:** `{summary.get('run_dir')}`")
    add(f"- **Run stamp:** `{summary.get('run_stamp')}`; started `{summary.get('started_at')}`, finished `{summary.get('finished_at')}`, total duration {fmt(summary.get('duration_ms'))} ms")
    env = summary.get("environment") or {}
    add(f"- **Repo:** branch `{fmt(env.get('git_branch'))}`, HEAD `{fmt(env.get('git_head_short'))}` (do not commit); uncommitted files are expected (Steps 4-8 + this task)")
    add(f"- **Model:** profile `{fmt(model.get('profile'))}`, seed `{fmt(options.get('seed'))}`, rows `{fmt(model.get('row_count'))}`, plan sha256 `{fmt(model.get('plan_sha256'))}`")
    add(f"- **Options:** tiers `{fmt(options.get('tiers'))}`, timeout `{fmt(options.get('timeout'))}` s, op-delay `{fmt(options.get('op_delay_ms'))}` ms, ingress workers `{fmt(options.get('ingress_workers'))}`, sample interval `{fmt(options.get('sample_interval_ms'))}` ms, client op timeout `{fmt(options.get('client_op_timeout_ms'))}` ms")
    overall = "PASS" if summary.get("pass") else "FAIL"
    add(f"- **Overall result: {overall}** - {sum(1 for run in runs if run.get('status') == 'PASS')}/{len(runs)} arm/tier runs PASS; top-level checks {summary.get('checks_passed')}/{summary.get('checks_total')}")
    add("- **Scope caveat:** single WSL2 host, short 220-event workload, single sample per arm/tier, no fault injection; another light HTTP slow-client experiment may have run concurrently. This is an A/B observation, not a capacity or performance-victory claim. Ingress has no dedicated exported `/metrics` counters (client-observed + generic node metrics/resources only).")
    add("")

    add("## 1. Headline A/B matrix")
    add("")
    add("Wall time = orchestrator monotonic clock from just before spawning the first chaos-client process until all clients exited and were reaped (poll granularity <= 5 ms). Events/s = 220 / wall seconds. Write latency = nearest-rank over successful `history.jsonl` `end_ns - start_ns` in ms, no interpolation.")
    add("")
    rows = []
    for run in runs:
        lat = _lat(run)
        wr = run["writes"]
        rd = run["readers"]
        rows.append(
            [
                run["tier"],
                run["arm"],
                run["status"],
                f"{run['layout']['processes']}x({run['layout']['writers_per_process']}W+{run['layout']['readers_per_process']}R)",
                fmt(run.get("wall_ms")),
                fmt(run.get("events_per_s")),
                f"{_triple(run, 'p50')} / {_triple(run, 'p95')} / {_triple(run, 'p99')}",
                f"{fmt(wr.get('ok'))}/{fmt(wr.get('failed'))}/{fmt(wr.get('unknown'))}",
                fmt(wr.get("retries")),
                f"{fmt(rd.get('ok'))}/{fmt(rd.get('failed'))}/{fmt(rd.get('unknown'))}",
                f"{run['leader'].get('before')}->{run['leader'].get('after')}; term {run['leader'].get('term_before')}->{run['leader'].get('term_after')}",
                f"{fmt(run['commit'].get('final_commit'))} (delta {fmt(run['commit'].get('delta_vs_post_create'))})",
            ]
        )
    add(_table(["Tier", "Arm", "Status", "Layout", "Wall ms", "events/s", "p50/p95/p99 ms", "W ok/fail/unk", "W retries", "R ok/fail/unk", "Leader / term", "Commit (delta)"], rows))
    add("")

    add("## 2. Per-tier A/B comparison")
    for tier in tiers:
        main_run = indexed.get((tier, "main"))
        ingress_run = indexed.get((tier, "ingress"))
        if not main_run or not ingress_run:
            continue
        add("")
        add(f"### Tier {tier} — {main_run['layout']['processes']} 进程 x ({main_run['layout']['writers_per_process']}W+{main_run['layout']['readers_per_process']}R) = {main_run['layout']['threads']} 线程")
        add("")
        wr = main_run["writes"]
        ir = ingress_run["writes"]
        mr = main_run["readers"]
        rr = ingress_run["readers"]
        add(f"- **Wall (ms):** main **{fmt(main_run.get('wall_ms'))}** vs ingress **{fmt(ingress_run.get('wall_ms'))}** (ingress/main = {fmt(round(ingress_run['wall_ms'] / main_run['wall_ms'], 3)) if isinstance(main_run.get('wall_ms'), (int, float)) and isinstance(ingress_run.get('wall_ms'), (int, float)) and main_run['wall_ms'] else 'n/a'})")
        add(f"- **Throughput (events/s):** main **{fmt(main_run.get('events_per_s'))}** vs ingress **{fmt(ingress_run.get('events_per_s'))}**")
        add(f"- **Write latency p50 / p95 / p99 (ms):** main **{_triple(main_run, 'p50')} / {_triple(main_run, 'p95')} / {_triple(main_run, 'p99')}** vs ingress **{_triple(ingress_run, 'p50')} / {_triple(ingress_run, 'p95')} / {_triple(ingress_run, 'p99')}** (successful samples main={fmt(_lat(main_run).get('sample_count'))}, ingress={fmt(_lat(ingress_run).get('sample_count'))})")
        add(f"- **Writes (ok/failed/unknown):** main {fmt(wr.get('ok'))}/{fmt(wr.get('failed'))}/{fmt(wr.get('unknown'))} vs ingress {fmt(ir.get('ok'))}/{fmt(ir.get('failed'))}/{fmt(ir.get('unknown'))}; attempts {fmt(wr.get('attempts'))} vs {fmt(ir.get('attempts'))}; retries {fmt(wr.get('retries'))} vs {fmt(ir.get('retries'))}; ops_with_retries {fmt(wr.get('ops_with_retries'))} vs {fmt(ir.get('ops_with_retries'))}; max_attempts {fmt(wr.get('max_attempts'))} vs {fmt(ir.get('max_attempts'))}")
        add(f"- **Readers (obs ok/failed/unknown):** main {fmt(mr.get('observations'))} / {fmt(mr.get('ok'))}/{fmt(mr.get('failed'))}/{fmt(mr.get('unknown'))} vs ingress {fmt(rr.get('observations'))} / {fmt(rr.get('ok'))}/{fmt(rr.get('failed'))}/{fmt(rr.get('unknown'))}; reader retries {fmt(mr.get('retries'))} vs {fmt(rr.get('retries'))}; reader max_attempts {fmt(mr.get('max_attempts'))} vs {fmt(rr.get('max_attempts'))}")
        add(f"- **Reader invariants:** COUNT non-decreasing per reader main={fmt(mr.get('count_monotonic'))} ingress={fmt(rr.get('count_monotonic'))}; COUNT range main {fmt(mr.get('count_min'))}..{fmt(mr.get('count_max'))}, ingress {fmt(rr.get('count_min'))}..{fmt(rr.get('count_max'))}; SUM range main {fmt(mr.get('sum_min'))}..{fmt(mr.get('sum_max'))}, ingress {fmt(rr.get('sum_min'))}..{fmt(rr.get('sum_max'))}; SUM monotonic asserted main={fmt(mr.get('sum_monotonic_asserted'))} ingress={fmt(rr.get('sum_monotonic_asserted'))}")
        add(f"- **Leader / term:** main leader {main_run['leader'].get('before')}->{main_run['leader'].get('after')} term {main_run['leader'].get('term_before')}->{main_run['leader'].get('term_after')}; ingress leader {ingress_run['leader'].get('before')}->{ingress_run['leader'].get('after')} term {ingress_run['leader'].get('term_before')}->{ingress_run['leader'].get('term_after')}")
        add(f"- **Convergence:** main commit {fmt(main_run['commit'].get('post_create_commit'))} -> {fmt(main_run['commit'].get('final_commit'))} / applied {fmt(main_run['commit'].get('final_applied'))} / lag {fmt(main_run['commit'].get('apply_lag_by_node'))}; ingress commit {fmt(ingress_run['commit'].get('post_create_commit'))} -> {fmt(ingress_run['commit'].get('final_commit'))} / applied {fmt(ingress_run['commit'].get('final_applied'))} / lag {fmt(ingress_run['commit'].get('apply_lag_by_node'))}")
        add("")
        add("| Node | Arm | Threads before/after/peak | RSS KiB before/after/peak | FDs before/after/peak |")
        add("|---|---|---|---|---|")
        for arm_run in (main_run, ingress_run):
            for nid, node in arm_run["nodes"].items():
                add(
                    f"| node {nid} | {arm_run['arm']} | {fmt(node.get('threads_before'))}/{fmt(node.get('threads_after'))}/{fmt(node.get('threads_peak_during'))} "
                    f"| {fmt(node.get('rss_kb_before'))}/{fmt(node.get('rss_kb_after'))}/{fmt(node.get('rss_kb_peak_during'))} "
                    f"| {fmt(node.get('fds_before'))}/{fmt(node.get('fds_after'))}/{fmt(node.get('fds_peak_during'))} |"
                )
        add("")
        add("Peak columns are the maximum over during-workload samples (50 ms requested); full before/after/peak_including_baseline values are in `ingress_summary.json`.")
        add("")
        add(f"- **SQL endpoint evidence:** main ports `{main_run['endpoint'].get('main_ports')}` (ports observed on ok SQL RPCs: `{main_run['endpoint'].get('port_counts')}`), ingress ports `{ingress_run['endpoint'].get('ingress_ports')}` (ports observed: `{ingress_run['endpoint'].get('port_counts')}`); every ok write+read record used the configured endpoint: main={fmt(main_run['endpoint'].get('all_sql_used_expected_endpoint'))}, ingress={fmt(ingress_run['endpoint'].get('all_sql_used_expected_endpoint'))}")
        add(f"- **DB reconciliation:** main totals `{main_run['database'].get('totals')}`; ingress totals `{ingress_run['database'].get('totals')}`; refunds main `{main_run['database'].get('refunds')}` ingress `{ingress_run['database'].get('refunds')}`; full rows equal plan main `{main_run['database']['full_rows'].get('ok')}` ({main_run['database']['full_rows'].get('rows_parsed')} rows) ingress `{ingress_run['database']['full_rows'].get('ok')}` ({ingress_run['database']['full_rows'].get('rows_parsed')} rows)")
        add(f"- **Checks:** main {main_run.get('checks_passed')}/{main_run.get('checks_total')} ({main_run.get('status')}); ingress {ingress_run.get('checks_passed')}/{ingress_run.get('checks_total')} ({ingress_run.get('status')})")
    add("")

    add("## 3. Checks and failures")
    add("")
    top_failures = [check for check in (summary.get("checks") or []) if not check.get("ok")]
    add(f"- Top-level checks: {summary.get('checks_passed')}/{summary.get('checks_total')}; failures: {[(c.get('name'), c.get('detail')) for c in top_failures] if top_failures else 'none'}")
    for run in runs:
        add(f"- `tier_{run['tier']}/{run['arm']}`: {run['status']} ({run.get('checks_passed')}/{run.get('checks_total')})")
        for failure in run.get("failures") or []:
            add(f"  - FAIL `{failure.get('name')}`: `{s.clip(failure.get('detail', ''), 500)}`")
    add("")

    add("## 4. Cleanup")
    add("")
    cleanup_root = summary.get("cleanup") or {}
    add(f"- Per-arm cleanup (nodes stopped / ports closed / no leftover client processes / runtime dirs removed) is checked in each `tier_<T>/<arm>/tier_result.json`; all PASS iff every run status is PASS.")
    add(f"- Temp root `{cleanup_root.get('temp_root')}` removed={cleanup_root.get('temp_root_removed')} ok={cleanup_root.get('ok')} leftover_processes={cleanup_root.get('leftover_processes')}")
    for result in summary.get("runs") or []:
        cleanup = result.get("cleanup") or {}
        add(f"- `{result.get('label')}`: nodes_stopped={cleanup.get('nodes_stopped')} ports_closed={cleanup.get('ports_closed')} open_ports_after={cleanup.get('open_ports_after')} leftover_processes={cleanup.get('leftover_processes')} runtime_removed={cleanup.get('runtime_removed')}")
    add("")

    add("## 5. Rerun commands (from repo root, WSL)")
    add("")
    add("```bash")
    add(f"python3 scripts/demo/showcase_ecommerce_ingress.py --tiers {options.get('tiers', DEFAULT_TIERS)} --seed {options.get('seed', DEFAULT_SEED)} --timeout {options.get('timeout', DEFAULT_TIMEOUT_SECONDS)} --op-delay-ms {options.get('op_delay_ms', DEFAULT_OP_DELAY_MS)} --sql-ingress-workers {options.get('ingress_workers', DEFAULT_INGRESS_WORKERS)}")
    add(f"python3 scripts/demo/showcase_ecommerce_ingress.py --tiers {options.get('tiers', DEFAULT_TIERS)} --seed {options.get('seed', DEFAULT_SEED)} --timeout {options.get('timeout', DEFAULT_TIMEOUT_SECONDS)} --op-delay-ms {options.get('op_delay_ms', DEFAULT_OP_DELAY_MS)} --ci")
    add("```")
    add("")
    add("## 6. Limitations")
    add("")
    add("- Single WSL2 host, short 220-event workload per arm/tier, one sample per cell, no fault injection; another light HTTP experiment may run concurrently on the same host. Do not read these numbers as capacity limits or as statistically robust performance differences.")
    add("- The Ingress listener has no dedicated counters exported by `/metrics` (connection/busy/rejected counts are in-process only); ingress-arm behaviour is observed from client results plus generic node Raft/SQL metrics and `/proc` resources.")
    add("- Client processes share one transport per process (one connection per node, per-process lock), so 16 processes produce at most about 16 concurrent in-flight SQL RPCs at the leader's ingress (not 96/128 simultaneous socket requests).")
    add("- `--sql-ingress-workers` defaults to 4 and the server keeps its built-in limits (max_connections=128, max_pending_tasks=128, read/write timeout 3000 ms). No tuning was applied to hide failures.")
    add("")
    return "\n".join(lines) + "\n"


def print_human_summary(summary):
    print(f"[ingress] run dir: {summary.get('run_dir')}")
    print(f"[ingress] overall: {'PASS' if summary.get('pass') else 'FAIL'} (runs {sum(1 for r in summary.get('runs') or [] if r.get('status') == 'PASS')}/{len(summary.get('runs') or [])}, top-level checks {summary.get('checks_passed')}/{summary.get('checks_total')})")
    for result in summary.get("runs") or []:
        m = run_metrics(result)
        lat = m["write_latency_ms"]
        print(
            f"[ingress] tier {m['tier']:>3} {m['arm']:<7} {m['status']}: wall={fmt(m.get('wall_ms'))}ms "
            f"events/s={fmt(m.get('events_per_s'))} p50/p95/p99={fmt(lat.get('p50'))}/{fmt(lat.get('p95'))}/{fmt(lat.get('p99'))}ms "
            f"writes={m['writes'].get('ok')}/{m['writes'].get('failed')}/{m['writes'].get('unknown')} "
            f"retries={m['writes'].get('retries')} max_attempts={m['writes'].get('max_attempts')} "
            f"readers={m['readers'].get('observations')}(ok={m['readers'].get('ok')}) "
            f"leader={m['leader'].get('before')}->{m['leader'].get('after')} term={m['leader'].get('term_before')}->{m['leader'].get('term_after')} "
            f"commit={m['commit'].get('post_create_commit')}->{m['commit'].get('final_commit')} "
            f"checks={m.get('checks_passed')}/{m.get('checks_total')}"
        )
        for failure in m.get("failures") or []:
            print(f"[ingress]   FAIL {failure.get('name')}: {s.clip(failure.get('detail', ''), 300)}")
    for check in summary.get("checks") or []:
        if not check.get("ok"):
            print(f"[ingress] top-level FAIL {check.get('name')}: {s.clip(check.get('detail', ''), 300)}")
    run_dir = Path(summary.get("run_dir") or ".")
    print(f"[ingress] report: {run_dir / 'ingress_report.md'}")
    print(f"[ingress] summary: {run_dir / 'ingress_summary.json'}")


# ── CLI ─────────────────────────────────────────────────────────────────────
def build_parser():
    parser = argparse.ArgumentParser(
        description=(
            "A/B comparison of main SQL listener vs optional event-driven --sql-ingress-port "
            "on fresh 3-node clusters (220 order events, 64/128 client threads)."
        )
    )
    parser.add_argument(
        "--tiers",
        default=DEFAULT_TIERS,
        help="comma-separated positive total thread counts (default: 64,128; 8/32/64/128 supported layouts)",
    )
    parser.add_argument("--seed", type=int, default=DEFAULT_SEED, help="order model seed (default: 20261226)")
    parser.add_argument(
        "--out-root",
        default=None,
        help="evidence root directory (default: <repo>/artifacts/ecommerce-showcase)",
    )
    parser.add_argument("--keep", action="store_true", help="keep per-arm runtime data directories under /tmp")
    parser.add_argument(
        "--timeout",
        type=float,
        default=DEFAULT_TIMEOUT_SECONDS,
        help="per-arm workload timeout in seconds (default: 180)",
    )
    parser.add_argument(
        "--op-delay-ms",
        type=int,
        default=DEFAULT_OP_DELAY_MS,
        help="client op delay in ms (default: 10)",
    )
    parser.add_argument(
        "--sql-ingress-workers",
        type=int,
        default=DEFAULT_INGRESS_WORKERS,
        help="--sql-ingress-workers passed to every node in the ingress arm (1..64, default 4)",
    )
    parser.add_argument(
        "--sample-interval-ms",
        type=float,
        default=DEFAULT_SAMPLE_INTERVAL_MS,
        help="telemetry sampling interval during the workload in ms (default: 50)",
    )
    parser.add_argument(
        "--ci",
        action="store_true",
        help="print exactly one compact JSON summary object on stdout (progress/report on stderr/files)",
    )
    return parser


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        tiers = sc.parse_tiers(args.tiers)
        if not (args.timeout > 0) or not math.isfinite(args.timeout):
            raise ValueError("--timeout must be a positive finite number of seconds")
        if args.op_delay_ms < 0:
            raise ValueError("--op-delay-ms must be >= 0")
        if not (args.sample_interval_ms > 0) or not math.isfinite(args.sample_interval_ms):
            raise ValueError("--sample-interval-ms must be a positive finite number")
        if not (1 <= args.sql_ingress_workers <= 64):
            raise ValueError("--sql-ingress-workers must be in 1..64")
    except ValueError as exc:
        parser.error(str(exc))

    out_root = resolve_out_root(args.out_root)
    run_dir, run_stamp = make_run_dir(out_root)
    started_at = now_iso()
    started_mono = time.monotonic()
    environment = s.collect_environment()
    top_checks = []
    options = {
        "tiers": ",".join(str(tier) for tier in tiers),
        "tiers_list": tiers,
        "arms": list(ARMS),
        "seed": args.seed,
        "timeout": args.timeout,
        "op_delay_ms": args.op_delay_ms,
        "ingress_workers": args.sql_ingress_workers,
        "sample_interval_ms": args.sample_interval_ms,
        "keep": bool(args.keep),
        "ci": bool(args.ci),
        "out_root": str(out_root),
        "client_op_timeout_ms": CLIENT_OP_TIMEOUT_MS,
        "profile": s.PROFILE,
    }
    summary = {
        "schema": SCHEMA,
        "pass": False,
        "run_stamp": run_stamp,
        "run_dir": str(run_dir),
        "started_at": started_at,
        "finished_at": None,
        "duration_ms": None,
        "command": [sys.executable] + [str(Path(__file__))] + list(sys.argv[1:] if argv is None else argv),
        "options": options,
        "environment": environment,
        "model": None,
        "checks": top_checks,
        "checks_passed": 0,
        "checks_total": 0,
        "runs": [],
        "tiers_list": tiers,
        "cleanup": {},
        "note": (
            "A/B observation on one WSL2 host: main listener vs optional SQL ingress listener, "
            "220 order events, 64/128 client threads, short load, no fault injection. Not a capacity "
            "benchmark; ingress has no dedicated exported /metrics counters."
        ),
    }

    emit(args, f"[ingress] run dir: {run_dir}")
    emit(args, f"[ingress] generating deterministic order model (seed={args.seed}, profile={s.PROFILE}) ...")
    model_info = s.prepare_model(args, run_dir, top_checks)
    if model_info is not None:
        sc.check_ledger_matches_plan(model_info, top_checks)
        s.add_check(
            top_checks,
            "model.row_count_220",
            model_info["row_count"] == PLAN_ROWS,
            detail=f"plan rows={model_info['row_count']} expected={PLAN_ROWS}",
            expected=PLAN_ROWS,
            actual=model_info["row_count"],
        )
        s.add_check(
            top_checks,
            "model.seed_matches",
            model_info["seed"] == args.seed,
            detail=f"model seed={model_info['seed']} requested={args.seed}",
        )
        refund_ledger = model_info["expected"]
        s.add_check(
            top_checks,
            "model.refund_ledger",
            refund_ledger.get("refund_count") == (refund_ledger.get("by_kind") or {}).get(REFUND_KIND, {}).get("count")
            and (refund_ledger.get("totals") or {}).get("refund_amount")
            == (refund_ledger.get("by_kind") or {}).get(REFUND_KIND, {}).get("amount"),
            detail=(
                f"refund_count={refund_ledger.get('refund_count')} "
                f"by_kind[{REFUND_KIND}]={((refund_ledger.get('by_kind') or {}).get(REFUND_KIND))} "
                f"totals.refund_amount={(refund_ledger.get('totals') or {}).get('refund_amount')}"
            ),
        )
        summary["model"] = {
            "profile": model_info["profile"],
            "seed": model_info["seed"],
            "row_count": model_info["row_count"],
            "plan_path": model_info["plan_path"],
            "ledger_path": model_info["ledger_path"],
            "plan_sha256": model_info["plan_sha256"],
            "ledger_sha256": model_info["ledger_sha256"],
            "totals": model_info["expected"]["totals"],
            "refund_count": model_info["expected"].get("refund_count"),
            "by_kind": model_info["expected"]["by_kind"],
            "by_channel": model_info["expected"]["by_channel"],
            "generation": model_info.get("generation"),
        }
    else:
        emit(args, "[ingress] model generation/validation failed; skipping runs")

    temp_root = Path(tempfile.mkdtemp(prefix="ecommerce-ingress-"))
    summary["temp_root"] = str(temp_root)
    run_results = []
    cleanup_root = {"ok": False, "temp_root": str(temp_root), "temp_root_removed": False}

    def refresh_overall():
        summary["runs"] = run_results
        summary["checks_passed"] = sum(1 for check in top_checks if check.get("ok"))
        summary["checks_total"] = len(top_checks)
        summary["pass"] = bool(
            model_info is not None
            and run_results
            and all(result.get("status") == "PASS" for result in run_results)
            and all(check.get("ok") for check in top_checks)
        )

    try:
        if model_info is not None:
            for threads in tiers:
                cfg = sc.tier_config(threads, len(model_info["plan_rows"]))
                for arm in ARMS:
                    emit(
                        args,
                        f"[ingress] tier {threads} arm={arm}: processes={cfg['processes']} "
                        f"writers={cfg['writers_total']} readers={cfg['readers_total']} "
                        f"ingress_workers={args.sql_ingress_workers if arm == 'ingress' else 'off'} - starting",
                    )
                    arm_result = run_arm_tier(arm, cfg, args, run_dir, temp_root, model_info)
                    run_results.append(arm_result)
                    refresh_overall()
                    s.write_json(run_dir / "ingress_summary.json", summary)
                    emit(
                        args,
                        f"[ingress] tier {threads} arm={arm}: {arm_result.get('status')} "
                        f"({arm_result.get('checks_passed')}/{arm_result.get('checks_total')} checks, "
                        f"wall {fmt((arm_result.get('workload') or {}).get('wall_ms'))} ms, "
                        f"writes ok={fmt((arm_result.get('writes') or {}).get('ok'))} "
                        f"failed={fmt((arm_result.get('writes') or {}).get('failed'))} "
                        f"unknown={fmt((arm_result.get('writes') or {}).get('unknown'))})",
                    )
                    for failure in arm_result.get("failures") or []:
                        emit(args, f"[ingress]   FAIL {failure.get('name')}: {s.clip(failure.get('detail', ''), 300)}")
        cleanup_root = s.cleanup_temp_root(temp_root, args.keep)
    except KeyboardInterrupt:
        s.cleanup_temp_root(temp_root, args.keep)
        raise
    s.add_check(
        top_checks,
        "cleanup.temp_root",
        cleanup_root.get("ok"),
        detail=(
            f"temp_root={cleanup_root.get('temp_root')} removed={cleanup_root.get('temp_root_removed')} "
            f"exists_after={cleanup_root.get('temp_root_exists_after')} kept={cleanup_root.get('runtime_kept')} "
            f"leftover={cleanup_root.get('leftover_processes')} error={cleanup_root.get('error')}"
        ),
    )
    summary["cleanup"] = cleanup_root
    refresh_overall()
    summary["finished_at"] = now_iso()
    summary["duration_ms"] = round((time.monotonic() - started_mono) * 1000, 2)
    s.write_json(run_dir / "ingress_summary.json", summary)
    s.write_text(run_dir / "ingress_report.md", build_report(summary))

    if args.ci:
        print(json.dumps(compact_summary(summary), ensure_ascii=False, separators=(",", ":")))
    else:
        print_human_summary(summary)
    return 0 if summary["pass"] else 1


if __name__ == "__main__":
    sys.exit(main())
