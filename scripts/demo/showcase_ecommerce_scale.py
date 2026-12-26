#!/usr/bin/env python3
"""Formal e-commerce concurrency ladder (Step 4) with server telemetry (Step 5).

Python 3 standard library only.  For each tier (default 8, 32, 64 client
threads) this orchestrator:

  1. Generates the deterministic ``smoke`` order plan / expected ledger once.
  2. Starts a fresh local 3-node ``bustub-replica`` cluster on dynamically
     chosen loopback ports, creates ``order_events`` once, and waits until the
     DDL has converged on all three nodes.
  3. Captures a "before" telemetry snapshot (``/metrics`` + /proc resources).
  4. Shards the plan across the tier's client processes and launches all real
     ``chaos-client`` processes concurrently (``--mode sql --sql-workload
     orders``; no --sql-setup, no fault injection).  A background sampler polls
     ``/metrics`` and per-node /proc resources every ``--sample-interval-ms``
     until all clients exit (at least one sample is always taken).
  5. Waits for the three nodes to converge again, captures the "after"
     snapshot, validates all 220 writes, the database aggregates against the
     expected ledger, and every reader observation, then shuts the nodes down
     and verifies no process, port or (unless --keep) runtime directory is left.

Evidence is written under ``<out-root>/scale_<YYYYmmdd_HHMMSS>/``:
``scale_summary.json``, ``scale_report.md``, ``model/``, and ``tier_<T>/`` with
raw logs, client history/reads, SQL logs and ``metrics/`` (before/after raw
snapshots, raw during samples, timeline.json / timeline.csv).

This is a small functional telemetry run (220 events, one WSL host, short
load), NOT a capacity benchmark.  Exit code is 0 iff every tier passes.
"""

from __future__ import annotations

import argparse
import csv
import importlib.util
import json
import math
import os
import platform
import re
import statistics
import subprocess
import sys
import tempfile
import threading
import time
from datetime import datetime
from pathlib import Path

sys.dont_write_bytecode = True  # importing the smoke helper must not dirty scripts/demo

SCRIPT_PATH = Path(__file__).resolve()
ROOT = SCRIPT_PATH.parents[2]
SMOKE_PATH = SCRIPT_PATH.with_name("ecommerce_startup_smoke.py")
DEFAULT_OUT_ROOT = ROOT / "artifacts" / "ecommerce-showcase"

SCHEMA = "ecommerce-scale-showcase/1"
TIMELINE_SCHEMA = "ecommerce-scale-timeline/1"
PROFILE = "smoke"
DEFAULT_TIERS = (8, 32, 64)
DEFAULT_SEED = 20261226
DEFAULT_TIMEOUT_SECONDS = 180.0
DEFAULT_OP_DELAY_MS = 10
DEFAULT_SAMPLE_INTERVAL_MS = 50.0
CLIENT_OP_TIMEOUT_MS = 15000
MAX_RAW_DURING_SAMPLES = 200
DDL = (
    "CREATE TABLE order_events(event_id INT PRIMARY KEY, order_id INT, "
    "order_kind INT, channel INT, amount INT);"
)
# threads -> (processes, writers_per_process, readers_per_process)
DEFAULT_TIER_LAYOUT = {8: (2, 3, 1), 32: (4, 6, 2), 64: (8, 6, 2)}


def _load_smoke_module():
    spec = importlib.util.spec_from_file_location("ecommerce_startup_smoke", SMOKE_PATH)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"cannot load helper module {SMOKE_PATH}")
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


s = _load_smoke_module()

# Metrics aggregated per node (sum over all label sets).  Absent metrics are
# recorded as None and reported as n/a; they never crash the orchestrator.
TELEMETRY_METRICS = (
    "sql_write_total",
    "sql_select_total",
    "sql_error_total",
    "sql_fence_total",
    "sql_follower_read_total",
    "sql_leader_read_index_total",
    "sql_follower_not_ready_total",
    "sql_stale_read_total",
    "raft_apply_lag",
    "raft_role",
    "raft_leader_id",
    "raft_term",
    "raft_log_last_index",
    "raft_commit_index",
    "raft_last_applied",
    "wal_fsync_total",
    "raft_wal_append_seconds_count",
    "raft_wal_append_seconds_sum",
    "sql_request_seconds_count",
    "sql_request_seconds_sum",
    "raft_rpc_errors_total",
    "raft_rpc_requests_total",
    "raft_propose_failures_total",
    "tcp_connections",
)

# after - before per node; these are reported for the leader and every follower.
DELTA_METRICS = (
    "sql_write_total",
    "sql_select_total",
    "sql_error_total",
    "sql_fence_total",
    "sql_follower_read_total",
    "sql_leader_read_index_total",
    "sql_stale_read_total",
    "raft_commit_index",
    "raft_last_applied",
    "raft_log_last_index",
    "wal_fsync_total",
    "raft_wal_append_seconds_count",
    "raft_wal_append_seconds_sum",
    "sql_request_seconds_count",
    "sql_request_seconds_sum",
    "raft_rpc_errors_total",
    "raft_rpc_requests_total",
    "raft_propose_failures_total",
    "tcp_connections",
)

CSV_METRICS = (
    "raft_role",
    "raft_leader_id",
    "raft_term",
    "raft_commit_index",
    "raft_last_applied",
    "raft_apply_lag",
    "sql_write_total",
    "sql_select_total",
    "sql_error_total",
    "sql_request_seconds_count",
    "sql_request_seconds_sum",
    "wal_fsync_total",
    "raft_wal_append_seconds_count",
    "raft_wal_append_seconds_sum",
    "tcp_connections",
)
TIMELINE_COLUMNS = (
    "sample_id",
    "phase",
    "sample_index",
    "t_ms",
    "sample_duration_ms",
    "node",
    "pid",
    "http_status",
) + CSV_METRICS + ("threads", "vm_rss_kb", "fd_count")

PROM_LINE_RE = re.compile(
    r"^([a-zA-Z_:][a-zA-Z0-9_:]*)(?:\{([^}]*)\})?\s+(\S+)(?:\s+\S+)?$"
)
INT_RE = re.compile(r"-?[0-9]+")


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
    """Progress goes to stdout normally, stderr in --ci mode."""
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
    candidate = out_root / f"scale_{stamp}"
    suffix = 1
    while True:
        try:
            candidate.mkdir(parents=False, exist_ok=False)
            return candidate, stamp
        except FileExistsError:
            suffix += 1
            candidate = out_root / f"scale_{stamp}_{suffix}"


def parse_tiers(text):
    parts = [part.strip() for part in str(text).split(",") if part.strip()]
    if not parts:
        raise ValueError("--tiers must not be empty")
    tiers = []
    for part in parts:
        if not re.fullmatch(r"[0-9]+", part):
            raise ValueError(f"--tiers value is not a positive integer: {part!r}")
        value = int(part)
        if value <= 0:
            raise ValueError("--tiers values must be positive integers")
        if value in tiers:
            raise ValueError(f"--tiers contains duplicate value {value}")
        tiers.append(value)
    return tiers


def tier_config(threads, plan_row_count):
    """Map a total thread count to client processes and per-process threads.

    The three documented tiers keep their fixed smoke layout
    (8 => 2x(3W+1R), 32 => 4x(6W+2R), 64 => 8x(6W+2R)).  Other positive
    integers use the largest divisor of ``threads`` not exceeding
    max(1, threads // 8) (and not exceeding the plan row count) as the process
    count; each process gets mostly writers plus ~25% readers (readers=0 only
    when the tier has a single thread).  The total thread count is exact.
    """
    if threads in DEFAULT_TIER_LAYOUT:
        processes, writers, readers = DEFAULT_TIER_LAYOUT[threads]
    else:
        target = max(1, threads // 8)
        processes = 1
        for divisor in range(min(target, threads, max(1, plan_row_count)), 0, -1):
            if threads % divisor == 0:
                processes = divisor
                break
        per_process = threads // processes
        if per_process == 1:
            readers = 0
        else:
            readers = max(1, per_process // 4)
        writers = per_process - readers
    return {
        "threads": threads,
        "processes": processes,
        "writers_per_process": writers,
        "readers_per_process": readers,
        "writers_total": processes * writers,
        "readers_total": processes * readers,
    }


def find_marked_pids(marker, tokens):
    """Return PIDs whose cmdline contains ``marker`` and every token."""
    marker_bytes = str(marker).encode("utf-8", errors="ignore")
    token_bytes = [str(token).encode("utf-8", errors="ignore") for token in tokens]
    pids = []
    proc_root = Path("/proc")
    if not proc_root.is_dir():
        return pids
    self_pid = os.getpid()
    for entry in proc_root.iterdir():
        if not entry.name.isdigit():
            continue
        pid = int(entry.name)
        if pid == self_pid:
            continue
        try:
            cmdline = (entry / "cmdline").read_bytes()
        except OSError:
            continue
        if marker_bytes in cmdline and all(token in cmdline for token in token_bytes):
            pids.append(pid)
    return sorted(pids)


# ── /metrics parsing and /proc resource sampling ────────────────────────────
def parse_prometheus(text):
    """Aggregate every sample line by metric name (sum across label sets)."""
    sums = {}
    series = {}
    bad_lines = 0
    for raw_line in (text or "").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        match = PROM_LINE_RE.match(line)
        if not match:
            bad_lines += 1
            continue
        try:
            number = float(match.group(3))
        except ValueError:
            bad_lines += 1
            continue
        if not math.isfinite(number):
            bad_lines += 1
            continue
        name = match.group(1)
        sums[name] = sums.get(name, 0.0) + number
        series[name] = series.get(name, 0) + 1
    aggregated = {}
    for name, total in sums.items():
        if float(total).is_integer():
            aggregated[name] = int(round(total))
        else:
            aggregated[name] = round(total, 9)
    return aggregated, series, bad_lines


def read_proc_resources(pid):
    out = {"pid": pid, "threads": None, "vm_rss_kb": None, "fd_count": None}
    errors = []
    try:
        with open(f"/proc/{pid}/status", "r", encoding="utf-8", errors="replace") as fh:
            for line in fh:
                if line.startswith("Threads:"):
                    out["threads"] = int(line.split()[1])
                elif line.startswith("VmRSS:"):
                    out["vm_rss_kb"] = int(line.split()[1])
    except (OSError, ValueError, IndexError) as exc:
        errors.append(f"status: {type(exc).__name__}: {exc}")
    try:
        out["fd_count"] = len(os.listdir(f"/proc/{pid}/fd"))
    except OSError as exc:
        errors.append(f"fd: {type(exc).__name__}: {exc}")
    if out["threads"] is None and out["vm_rss_kb"] is None and not any(
        item.startswith("status:") for item in errors
    ):
        errors.append("status: Threads/VmRSS fields missing")
    if errors:
        out["errors"] = errors
    return out


def capture_sample(phase, index, targets, t0_mono=None):
    """Fetch /metrics + /proc resources for every node; returns (sample, raw)."""
    started = time.monotonic()
    nodes = {}
    raws = {}
    for target in targets:
        node = target["node"]
        port = target["metrics_port"]
        response = s.http_get(f"http://127.0.0.1:{port}/metrics", timeout=1.0)
        raw = response.get("body") or ""
        if response.get("status") == 200:
            sums, series, bad_lines = parse_prometheus(raw)
        else:
            sums, series, bad_lines = {}, {}, 0
        nid = str(node)
        nodes[nid] = {
            "node": node,
            "pid": target["pid"],
            "metrics_port": port,
            "http_status": response.get("status"),
            "error": response.get("error"),
            "metrics": {name: sums.get(name) for name in TELEMETRY_METRICS},
            "series_counts": {name: series.get(name, 0) for name in TELEMETRY_METRICS},
            "metric_families": len(sums),
            "parse_errors": bad_lines,
            "resources": read_proc_resources(target["pid"]),
        }
        raws[nid] = raw
    finished = time.monotonic()
    sample = {
        "phase": phase,
        "index": index,
        "t_ms": round((started - t0_mono) * 1000, 3) if t0_mono is not None else None,
        "duration_ms": round((finished - started) * 1000, 3),
        "wall_clock": now_iso(),
        "nodes": nodes,
    }
    return sample, raws


def write_timeline(
    tier_dir,
    cfg,
    before_sample,
    before_raws,
    during_samples,
    during_raws,
    after_sample,
    after_raws,
    requested_interval_ms,
):
    metrics_dir = tier_dir / "metrics"
    during_dir = metrics_dir / "during"
    during_dir.mkdir(parents=True, exist_ok=True)
    for nid, raw in before_raws.items():
        s.write_text(metrics_dir / f"before_node{nid}.txt", raw)
    for nid, raw in after_raws.items():
        s.write_text(metrics_dir / f"after_node{nid}.txt", raw)
    for item in during_raws:
        for nid, raw in item["raws"].items():
            s.write_text(during_dir / f"sample_{item['index']:03d}_node{nid}.txt", raw)
    timeline = {
        "schema": TIMELINE_SCHEMA,
        "tier": cfg["threads"],
        "sample_interval_ms_requested": requested_interval_ms,
        "raw_retention_limit": MAX_RAW_DURING_SAMPLES,
        "raw_during_samples_saved": len(during_raws),
        "before": before_sample,
        "during": during_samples,
        "after": after_sample,
    }
    s.write_json(metrics_dir / "timeline.json", timeline)

    rows = []

    def add_rows(sample, sample_id, phase):
        for nid in sorted(sample["nodes"], key=lambda item: int(item)):
            node = sample["nodes"][nid]
            metrics = node["metrics"]
            resources = node["resources"]
            row = {
                "sample_id": sample_id,
                "phase": phase,
                "sample_index": sample.get("index"),
                "t_ms": sample.get("t_ms"),
                "sample_duration_ms": sample.get("duration_ms"),
                "node": node["node"],
                "pid": node["pid"],
                "http_status": node["http_status"],
            }
            for name in CSV_METRICS:
                row[name] = metrics.get(name)
            row["threads"] = resources.get("threads")
            row["vm_rss_kb"] = resources.get("vm_rss_kb")
            row["fd_count"] = resources.get("fd_count")
            rows.append(row)

    add_rows(before_sample, "before", "before")
    for sample in during_samples:
        add_rows(sample, f"during-{sample['index']:03d}", "during")
    add_rows(after_sample, "after", "after")
    with open(metrics_dir / "timeline.csv", "w", encoding="utf-8", newline="") as fh:
        writer = csv.DictWriter(fh, fieldnames=list(TIMELINE_COLUMNS), extrasaction="ignore")
        writer.writeheader()
        for row in rows:
            writer.writerow(row)
    return {"timeline_json": str(metrics_dir / "timeline.json"), "timeline_csv": str(metrics_dir / "timeline.csv")}


# ── Concurrent workload launch with the telemetry sampler running ───────────
def run_workload(tier_dir, cfg, raft_ports, args, targets):
    """Launch all chaos-client processes concurrently and sample until exit."""
    entries = []
    handles = []
    launch_errors = []
    ports_csv = ",".join(str(port) for port in raft_ports)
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

    # Sampler starts immediately after the launch loop.  It takes one sample
    # before checking the stop flag, so even a very fast run has >= 1 sample.
    stop_event = threading.Event()
    during_samples = []
    during_raws = []
    sampler_errors = []
    interval_s = float(args.sample_interval_ms) / 1000.0

    def sampler():
        seq = 0
        try:
            while True:
                sample, raws = capture_sample("during", seq, targets, load_start)
                during_samples.append(sample)
                if seq < MAX_RAW_DURING_SAMPLES:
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

    leftover_clients = find_marked_pids(tier_dir, ("chaos-client",))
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
    expected_events = cfg.get("expected_events")
    throughput = None
    if expected_events is not None and wall_ms > 0:
        throughput = round(expected_events / (wall_ms / 1000.0), 2)

    sample_times = [sample["t_ms"] for sample in during_samples if isinstance(sample.get("t_ms"), (int, float))]
    gaps = [round(sample_times[i] - sample_times[i - 1], 3) for i in range(1, len(sample_times))]
    sampling = {
        "requested_interval_ms": float(args.sample_interval_ms),
        "during_sample_count": len(during_samples),
        "during_raw_samples_saved": len(during_raws),
        "raw_retention_limit": MAX_RAW_DURING_SAMPLES,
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
            "(metrics HTTP + /proc). t_ms is the sample-start offset from the "
            "orchestrator load_start monotonic clock; raw during snapshots are "
            f"retained for the first {MAX_RAW_DURING_SAMPLES} samples."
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


# ── Validation: writes and latency ──────────────────────────────────────────
def nearest_rank(sorted_values, percentile):
    """Nearest-rank percentile: smallest value with >= percentile% <= it."""
    count = len(sorted_values)
    if count == 0:
        return None
    rank = max(1, math.ceil(percentile / 100.0 * count))
    return sorted_values[min(rank, count) - 1]


def latency_stats(history):
    latencies_ms = []
    invalid = 0
    for record in history:
        if record.get("status") != "ok":
            continue
        start_ns = record.get("start_ns")
        end_ns = record.get("end_ns")
        if (
            isinstance(start_ns, int)
            and not isinstance(start_ns, bool)
            and isinstance(end_ns, int)
            and not isinstance(end_ns, bool)
            and end_ns >= start_ns
        ):
            latencies_ms.append((end_ns - start_ns) / 1e6)
        else:
            invalid += 1
    latencies_ms.sort()
    count = len(latencies_ms)
    return {
        "sample_count": count,
        "invalid_timestamps": invalid,
        "method": "nearest-rank",
        "formula": "sorted successful write history end_ns-start_ns (ms); rank=ceil(p/100*n), 1-based, no interpolation",
        "unit": "milliseconds",
        "min_ms": round(latencies_ms[0], 4) if count else None,
        "p50_ms": round(nearest_rank(latencies_ms, 50), 4) if count else None,
        "p95_ms": round(nearest_rank(latencies_ms, 95), 4) if count else None,
        "p99_ms": round(nearest_rank(latencies_ms, 99), 4) if count else None,
        "max_ms": round(latencies_ms[-1], 4) if count else None,
        "mean_ms": round(sum(latencies_ms) / count, 4) if count else None,
    }


def analyze_writes(tier_dir, cfg, plan_rows, checks):
    expected_count = len(plan_rows)
    plan_ids = set(plan_rows)
    processes = cfg["processes"]
    per_client = []
    all_history = []
    parse_errors = []
    summary_missing = []
    for client_idx in range(processes):
        out_dir = tier_dir / f"client_{client_idx}"
        history, history_errors = s.load_jsonl(out_dir / "history.jsonl")
        parse_errors.extend(f"client_{client_idx} history: {err}" for err in history_errors)
        summary, summary_error = s.load_json_file(out_dir / "summary.json")
        if summary_error:
            summary_missing.append(f"client_{client_idx} summary: {summary_error}")
        shard_rows = None
        shard_path = tier_dir / "shards" / f"shard_{client_idx:02d}.csv"
        try:
            shard_rows = s.parse_plan_csv(shard_path)
        except Exception as exc:
            parse_errors.append(f"client_{client_idx} shard reparse: {type(exc).__name__}: {exc}")

        ids = [record.get("request_id") for record in history]
        ids_ok = (
            shard_rows is not None
            and len(ids) == len(shard_rows)
            and len(set(ids)) == len(ids)
            and set(ids) == set(shard_rows)
        )
        status_counts = {}
        for record in history:
            status = record.get("status")
            status_counts[status] = status_counts.get(status, 0) + 1
        attempts_list = []
        for record in history:
            attempts = record.get("attempts")
            if int_or_none(attempts) is not None and attempts > 0:
                attempts_list.append(attempts)
            else:
                parse_errors.append(f"client_{client_idx}: invalid attempts in history: {attempts!r}")
        per_client.append(
            {
                "client": client_idx,
                "shard_rows": len(shard_rows) if shard_rows is not None else None,
                "history_rows": len(history),
                "history_ok": status_counts.get("ok", 0),
                "history_failed": status_counts.get("failed", 0),
                "history_unknown": status_counts.get("unknown", 0),
                "history_ids_match_shard": bool(ids_ok),
                "attempts": sum(attempts_list),
                "retries": sum(max(0, value - 1) for value in attempts_list),
                "max_attempts": max(attempts_list) if attempts_list else 0,
                "summary_found": isinstance(summary, dict),
                "summary_error": summary_error,
                "summary": summary if isinstance(summary, dict) else None,
                "history_path": str(out_dir / "history.jsonl"),
                "summary_path": str(out_dir / "summary.json"),
            }
        )
        for record in history:
            all_history.append((client_idx, record))

    status_counts = {}
    for _, record in all_history:
        status = record.get("status")
        status_counts[status] = status_counts.get(status, 0) + 1
    attempts_list = []
    for _, record in all_history:
        attempts = record.get("attempts")
        if int_or_none(attempts) is not None and attempts > 0:
            attempts_list.append(attempts)
    total_attempts = sum(attempts_list)
    total_retries = sum(max(0, value - 1) for value in attempts_list)
    ops_with_retries = sum(1 for value in attempts_list if value > 1)
    max_attempts = max(attempts_list) if attempts_list else 0
    ids = [record.get("request_id") for _, record in all_history]
    writes_ok = status_counts.get("ok", 0)
    writes_failed = status_counts.get("failed", 0)
    writes_unknown = status_counts.get("unknown", 0)
    ids_unique = len(ids) == len(set(ids))
    event_ids_match_plan = len(ids) == expected_count and ids_unique and set(ids) == plan_ids
    per_client_ids_ok = len(per_client) == processes and all(
        item["history_ids_match_shard"] for item in per_client
    )
    counts_ok = len(all_history) == expected_count and all(
        item["shard_rows"] is not None and item["history_rows"] == item["shard_rows"]
        for item in per_client
    )

    summaries = [item["summary"] for item in per_client if isinstance(item.get("summary"), dict)]
    summary_found_count = len(summaries)
    sum_writes_ok = sum(item.get("writes_ok", 0) for item in summaries if isinstance(item.get("writes_ok"), int))
    sum_writes_total = sum(
        item.get("writes_total", 0) for item in summaries if isinstance(item.get("writes_total"), int)
    )
    sum_failed = sum(item.get("failed", 0) for item in summaries if isinstance(item.get("failed"), int))
    sum_unknown = sum(item.get("unknown", 0) for item in summaries if isinstance(item.get("unknown"), int))
    sum_retries = sum(item.get("retries", 0) for item in summaries if isinstance(item.get("retries"), int))
    sum_max_attempts = max(
        [item.get("max_attempts", 0) for item in summaries if isinstance(item.get("max_attempts"), int)] or [0]
    )
    summary_totals_ok = (
        summary_found_count == processes
        and sum_writes_ok == expected_count
        and sum_writes_total == expected_count
        and sum_failed == 0
        and sum_unknown == 0
    )
    attempts_match = (
        summary_found_count == processes
        and sum_retries == total_retries
        and sum_max_attempts == max_attempts
    )
    latency = latency_stats([record for _, record in all_history])

    s.add_check(checks, "writes.history_parseable", not parse_errors, detail=s.clip("; ".join(parse_errors), 500))
    s.add_check(
        checks,
        "writes.row_count",
        counts_ok,
        detail=(
            f"history rows={len(all_history)} expected={expected_count}; per_client="
            + ", ".join(f"{item['history_rows']}/{item['shard_rows']}" for item in per_client)
        ),
        expected=expected_count,
        actual=len(all_history),
    )
    s.add_check(
        checks,
        "writes.all_status_ok",
        len(all_history) == expected_count
        and writes_ok == expected_count
        and writes_failed == 0
        and writes_unknown == 0,
        detail=f"history statuses: ok={writes_ok} failed={writes_failed} unknown={writes_unknown} total={len(all_history)}",
        expected={"ok": expected_count, "failed": 0, "unknown": 0},
        actual={"ok": writes_ok, "failed": writes_failed, "unknown": writes_unknown},
    )
    s.add_check(
        checks,
        "writes.unique_request_ids",
        ids_unique and len(ids) == expected_count,
        detail=f"request_ids={len(ids)} unique={len(set(ids))} expected={expected_count}",
        expected=expected_count,
        actual=len(set(ids)),
    )
    s.add_check(
        checks,
        "writes.event_ids_match_plan",
        event_ids_match_plan,
        detail=f"history request_ids match plan event_ids: {event_ids_match_plan}",
    )
    s.add_check(
        checks,
        "writes.per_client_ids_match_shards",
        per_client_ids_ok,
        detail=", ".join(
            f"client_{item['client']}={item['history_ids_match_shard']}" for item in per_client
        ),
    )
    s.add_check(
        checks,
        "writes.summary_totals",
        summary_totals_ok,
        detail=(
            f"summaries={summary_found_count}/{processes} writes_ok={sum_writes_ok}/{expected_count} "
            f"writes_total={sum_writes_total} failed={sum_failed} unknown={sum_unknown}"
        ),
        expected={"writes_ok": expected_count, "writes_total": expected_count, "failed": 0, "unknown": 0},
        actual={
            "writes_ok": sum_writes_ok,
            "writes_total": sum_writes_total,
            "failed": sum_failed,
            "unknown": sum_unknown,
        },
    )
    s.add_check(
        checks,
        "writes.attempts_match_summary",
        attempts_match,
        detail=(
            f"history retries={total_retries} max_attempts={max_attempts}; "
            f"summary retries={sum_retries} max_attempts={sum_max_attempts}; summaries={summary_found_count}/{processes}"
        ),
        expected={"retries": total_retries, "max_attempts": max_attempts},
        actual={"retries": sum_retries, "max_attempts": sum_max_attempts},
    )
    writes = {
        "total": len(all_history),
        "ok": writes_ok,
        "failed": writes_failed,
        "unknown": writes_unknown,
        "attempts": total_attempts,
        "retries": total_retries,
        "ops_with_retries": ops_with_retries,
        "max_attempts": max_attempts,
        "summary_retries": sum_retries,
        "summary_max_attempts": sum_max_attempts,
        "summary_writes_ok": sum_writes_ok,
        "summary_writes_total": sum_writes_total,
        "summary_failed": sum_failed,
        "summary_unknown": sum_unknown,
        "summary_found_processes": summary_found_count,
        "event_ids_unique": bool(ids_unique),
        "event_ids_match_plan": bool(event_ids_match_plan),
        "attempts_match_summary": bool(attempts_match),
        "latency_ms": latency,
        "per_client": per_client,
        "summary_missing": summary_missing,
    }
    return writes


# ── Validation: readers ─────────────────────────────────────────────────────
def analyze_readers(tier_dir, cfg, ledger, checks):
    expected_count = ledger["totals"]["count"]
    gross_amount = ledger["totals"]["gross_amount"]
    refund_amount = ledger["totals"]["refund_amount"]
    processes = cfg["processes"]
    readers_per_process = cfg["readers_per_process"]
    expected_pairs = {
        (client_idx, reader_idx)
        for client_idx in range(processes)
        for reader_idx in range(readers_per_process)
    }
    all_records = []
    parse_errors = []
    for client_idx in range(processes):
        path = tier_dir / f"client_{client_idx}" / "reads.jsonl"
        if readers_per_process == 0 and not path.is_file():
            continue
        records, errors = s.load_jsonl(path)
        parse_errors.extend(f"client_{client_idx}: {err}" for err in errors)
        for record in records:
            all_records.append((client_idx, record))

    groups = {}
    for client_idx, record in all_records:
        key = (client_idx, record.get("reader"))
        groups.setdefault(key, []).append(record)
    unexpected_keys = [key for key in groups if key not in expected_pairs]
    missing_keys = [key for key in expected_pairs if key not in groups]

    per_reader = []
    for client_idx, reader_idx in sorted(expected_pairs, key=lambda pair: (pair[0], pair[1])):
        records = groups.get((client_idx, reader_idx), [])
        ordered = [
            record
            for _, record in sorted(
                enumerate(records),
                key=lambda item: (
                    int_or_none(item[1].get("seq"))
                    if int_or_none(item[1].get("seq")) is not None
                    else 10**18,
                    item[0],
                ),
            )
        ]
        live_obs = sum(1 for record in ordered if record.get("phase") == "live")
        final_obs = sum(1 for record in ordered if record.get("phase") == "final")
        final_counts = [
            record
            for record in ordered
            if record.get("phase") == "final" and record.get("kind") == "count"
        ]
        final_sums = [
            record
            for record in ordered
            if record.get("phase") == "final" and record.get("kind") == "sum"
        ]
        seqs = [record.get("seq") for record in ordered]
        sequence_ok = (
            bool(seqs)
            and all(int_or_none(seq) is not None for seq in seqs)
            and len(set(seqs)) == len(seqs)
        )
        count_records = [record for record in ordered if record.get("kind") == "count"]
        count_values = []
        count_issues = []
        count_violations = []
        max_seen = None
        for record in count_records:
            value = int_or_none(record.get("value"))
            seq = record.get("seq")
            if value is None:
                count_issues.append(f"seq {seq}: non-integer COUNT {record.get('value')!r}")
                continue
            count_values.append(value)
            if value < 0 or value > expected_count:
                count_issues.append(f"seq {seq}: COUNT {value} outside [0,{expected_count}]")
            if max_seen is not None and value < max_seen:
                count_violations.append(f"seq {seq}: COUNT {value} < previous max {max_seen}")
            max_seen = value if max_seen is None else max(max_seen, value)
        count_monotonic = (
            bool(count_records)
            and not count_violations
            and all(int_or_none(record.get("value")) is not None for record in count_records)
        )
        count_range_ok = bool(count_records) and not count_issues
        sum_records = [record for record in ordered if record.get("kind") == "sum"]
        sum_values = []
        sum_issues = []
        sum_null_count = 0
        for record in sum_records:
            value = record.get("value")
            seq = record.get("seq")
            if value is None:
                sum_null_count += 1
                continue
            if int_or_none(value) is None:
                sum_issues.append(f"seq {seq}: non-integer SUM {value!r}")
                continue
            sum_values.append(value)
            if value < refund_amount or value > gross_amount:
                sum_issues.append(
                    f"seq {seq}: SUM {value} outside [{refund_amount},{gross_amount}]"
                )
        final_count_value = (
            int_or_none(final_counts[-1].get("value")) if final_counts else None
        )
        final_sum_value = int_or_none(final_sums[-1].get("value")) if final_sums else None
        final_pair_ok = bool(final_counts) and bool(final_sums) and final_count_value is not None and final_sum_value is not None
        if final_sums and final_sum_value is None:
            sum_issues.append("final SUM is null/non-integer")
        if final_counts and final_count_value is None:
            count_issues.append("final COUNT is null/non-integer")
        attempts_values = []
        for record in ordered:
            attempt = record.get("attempts")
            if int_or_none(attempt) is not None and attempt > 0:
                attempts_values.append(attempt)
            else:
                parse_errors.append(
                    f"client_{client_idx} reader_{reader_idx}: invalid attempts {attempt!r}"
                )
        per_reader.append(
            {
                "client": client_idx,
                "reader": reader_idx,
                "observations": len(ordered),
                "ok": sum(1 for record in ordered if record.get("status") == "ok"),
                "failed": sum(1 for record in ordered if record.get("status") == "failed"),
                "unknown": sum(1 for record in ordered if record.get("status") == "unknown"),
                "attempts": sum(attempts_values),
                "retries": sum(max(0, value - 1) for value in attempts_values),
                "max_attempts": max(attempts_values) if attempts_values else 0,
                "live_observations": live_obs,
                "final_observations": final_obs,
                "has_live": live_obs > 0,
                "has_final": final_obs > 0,
                "sequence_ok": bool(sequence_ok),
                "count_observations": len(count_records),
                "count_min": min(count_values) if count_values else None,
                "count_max": max(count_values) if count_values else None,
                "count_monotonic": bool(count_monotonic),
                "count_range_ok": bool(count_range_ok),
                "count_violations": count_violations[:10],
                "count_issues": count_issues[:10],
                "sum_observations": len(sum_records),
                "sum_min": min(sum_values) if sum_values else None,
                "sum_max": max(sum_values) if sum_values else None,
                "sum_null_count": sum_null_count,
                "sum_issues": sum_issues[:10],
                "final_count": final_count_value,
                "final_sum": final_sum_value,
                "final_pair_present": bool(final_pair_ok),
                "sum_monotonic_asserted": False,
            }
        )

    total_status = {}
    total_attempts_values = []
    total_live = 0
    total_final = 0
    for _, record in all_records:
        status = record.get("status")
        total_status[status] = total_status.get(status, 0) + 1
        if record.get("phase") == "live":
            total_live += 1
        if record.get("phase") == "final":
            total_final += 1
        attempt = record.get("attempts")
        if int_or_none(attempt) is not None and attempt > 0:
            total_attempts_values.append(attempt)

    no_readers = not expected_pairs
    all_expected_present = (
        not missing_keys
        and not unexpected_keys
        and len(groups) == len(expected_pairs)
    )
    all_count_monotonic = not missing_keys and all(item["count_monotonic"] for item in per_reader)
    all_count_range_ok = not missing_keys and all(item["count_range_ok"] for item in per_reader)
    all_sequence_ok = not missing_keys and all(item["sequence_ok"] for item in per_reader)
    all_live_final = (
        no_readers
        or (
            not missing_keys
            and all(item["has_live"] and item["final_pair_present"] for item in per_reader)
        )
    )
    all_sum_valid = not missing_keys and all(not item["sum_issues"] for item in per_reader)
    all_status_ok = (
        (len(all_records) == 0 if no_readers else len(all_records) > 0)
        and total_status.get("ok", 0) == len(all_records)
        and total_status.get("failed", 0) == 0
        and total_status.get("unknown", 0) == 0
    )
    count_min_values = [item["count_min"] for item in per_reader if item["count_min"] is not None]
    count_max_values = [item["count_max"] for item in per_reader if item["count_max"] is not None]
    sum_min_values = [item["sum_min"] for item in per_reader if item["sum_min"] is not None]
    sum_max_values = [item["sum_max"] for item in per_reader if item["sum_max"] is not None]

    s.add_check(checks, "readers.parseable", not parse_errors, detail=s.clip("; ".join(parse_errors), 500))
    s.add_check(
        checks,
        "readers.expected_threads",
        all_expected_present,
        detail=(
            f"expected_reader_threads={len(expected_pairs)} actual_reader_threads={len(groups)} "
            f"missing={sorted(missing_keys)} unexpected={unexpected_keys}"
        ),
        expected=len(expected_pairs),
        actual=len(groups),
    )
    s.add_check(
        checks,
        "readers.all_status_ok",
        all_status_ok,
        detail=(
            f"observations={len(all_records)} ok={total_status.get('ok', 0)} "
            f"failed={total_status.get('failed', 0)} unknown={total_status.get('unknown', 0)}"
        ),
        expected={"ok": len(all_records), "failed": 0, "unknown": 0},
        actual={
            "ok": total_status.get("ok", 0),
            "failed": total_status.get("failed", 0),
            "unknown": total_status.get("unknown", 0),
        },
    )
    s.add_check(
        checks,
        "readers.sequence_ok",
        all_sequence_ok,
        detail="per-reader observation seq values are unique integers" if all_sequence_ok else "sequence issue",
    )
    s.add_check(
        checks,
        "readers.count_monotonic",
        all_count_monotonic,
        detail=(
            "every reader's COUNT observations are non-decreasing by seq"
            if all_count_monotonic
            else "; ".join(
                f"client_{item['client']}/reader_{item['reader']}: {item['count_violations'] or item['count_issues'] or 'no count observations'}"
                for item in per_reader
                if not item["count_monotonic"]
            )[:500]
        ),
        expected="non-decreasing COUNT per reader (SUM not asserted monotonic)",
        actual=all_count_monotonic,
    )
    s.add_check(
        checks,
        "readers.count_in_range",
        all_count_range_ok,
        detail=f"all COUNT values within [0,{expected_count}] and integer",
        expected=[0, expected_count],
    )
    incomplete_readers = [
        f"{item['client']}/{item['reader']}"
        for item in per_reader
        if not (item["has_live"] and item["final_pair_present"])
    ]
    s.add_check(
        checks,
        "readers.live_and_final_observations",
        all_live_final,
        detail=(
            f"live_observations={total_live} final_observations={total_final} "
            f"readers_missing_or_incomplete={incomplete_readers if not missing_keys else missing_keys}"
        ),
    )
    s.add_check(
        checks,
        "readers.sum_values_sane",
        all_sum_valid,
        detail=(
            f"SUM values are null-or-integer within [{refund_amount},{gross_amount}]; monotonic not asserted"
            if all_sum_valid
            else "; ".join(
                f"client_{item['client']}/reader_{item['reader']}: {item['sum_issues']}"
                for item in per_reader
                if item["sum_issues"]
            )[:500]
        ),
    )
    readers = {
        "observations": len(all_records),
        "ok": total_status.get("ok", 0),
        "failed": total_status.get("failed", 0),
        "unknown": total_status.get("unknown", 0),
        "attempts": sum(total_attempts_values),
        "retries": sum(max(0, value - 1) for value in total_attempts_values),
        "max_attempts": max(total_attempts_values) if total_attempts_values else 0,
        "live_observations": total_live,
        "final_observations": total_final,
        "expected_reader_threads": len(expected_pairs),
        "actual_reader_threads": len(groups),
        "missing_reader_threads": [list(key) for key in sorted(missing_keys, key=lambda pair: (str(pair[0]), str(pair[1])))],
        "unexpected_reader_threads": [[str(key[0]), str(key[1])] for key in unexpected_keys],
        "count_monotonic": bool(all_count_monotonic),
        "count_non_decreasing_all": bool(all_count_monotonic),
        "count_in_range": bool(all_count_range_ok),
        "count_min": min(count_min_values) if count_min_values else None,
        "count_max": max(count_max_values) if count_max_values else None,
        "sum_min": min(sum_min_values) if sum_min_values else None,
        "sum_max": max(sum_max_values) if sum_max_values else None,
        "sum_range_checked": [refund_amount, gross_amount],
        "sum_null_count": sum(item["sum_null_count"] for item in per_reader),
        "sum_monotonic_asserted": False,
        "sum_values_sane": bool(all_sum_valid),
        "per_reader": per_reader,
        "note": (
            "Per-reader COUNT is asserted non-decreasing by seq. SUM(amount) is NOT "
            "asserted monotonic because refunds are negative. A per-reader final "
            "observation can precede global completion; global truth comes from the "
            "database aggregate + expected ledger."
        ),
    }
    return readers


# ── Validation: database aggregates vs expected ledger ──────────────────────
def validate_database(tier_dir, raft_ports, model_info, node_entries, checks):
    ledger = model_info["expected"]
    totals = ledger["totals"]
    query_specs = [
        ("count", "SELECT COUNT(*) FROM order_events;", totals["count"], "totals.count"),
        ("sum_amount", "SELECT SUM(amount) FROM order_events;", totals["net_amount"], "totals.net_amount"),
        ("sum_event_id", "SELECT SUM(event_id) FROM order_events;", totals["event_id_sum"], "totals.event_id_sum"),
        ("sum_order_id", "SELECT SUM(order_id) FROM order_events;", totals["order_id_sum"], "totals.order_id_sum"),
    ]
    for kind in sorted(ledger["by_kind"], key=lambda key: int(key)):
        entry = ledger["by_kind"][kind]
        query_specs.append(
            (
                f"kind_{kind}_count",
                f"SELECT COUNT(*) FROM order_events WHERE order_kind={int(kind)};",
                entry["count"],
                f"by_kind.{kind}.count",
            )
        )
        query_specs.append(
            (
                f"kind_{kind}_amount",
                f"SELECT SUM(amount) FROM order_events WHERE order_kind={int(kind)};",
                entry["amount"],
                f"by_kind.{kind}.amount",
            )
        )
    for channel in sorted(ledger["by_channel"], key=lambda key: int(key)):
        entry = ledger["by_channel"][channel]
        query_specs.append(
            (
                f"channel_{channel}_count",
                f"SELECT COUNT(*) FROM order_events WHERE channel={int(channel)};",
                entry["count"],
                f"by_channel.{channel}.count",
            )
        )
        query_specs.append(
            (
                f"channel_{channel}_amount",
                f"SELECT SUM(amount) FROM order_events WHERE channel={int(channel)};",
                entry["amount"],
                f"by_channel.{channel}.amount",
            )
        )

    queries = []
    parsed_by_label = {}
    all_queries_ok = True
    for q_index, (label_name, sql, expected_value, ledger_field) in enumerate(query_specs, start=1):
        slug = f"{q_index:02d}_{label_name}"
        all_nodes_dead = all(entry["proc"].poll() is not None for entry in node_entries)
        if all_nodes_dead:
            rec = {
                "label": slug,
                "sql": sql,
                "returncode": None,
                "rc": None,
                "timed_out": False,
                "duration_ms": 0,
                "stdout": "",
                "stderr": "all bustub-replica processes exited; SQL query skipped",
                "stdout_path": None,
                "stderr_path": None,
                "meta_path": None,
            }
            valid, parsed, reason = False, None, "all bustub-replica processes exited; query skipped"
        else:
            rec = s.execute_sql(raft_ports, sql, slug, tier_dir / "sql")
            valid, parsed, reason = s.sql_numeric_result(rec)
        rec["label_name"] = label_name
        rec["expected"] = expected_value
        rec["ledger_field"] = ledger_field
        rec["parsed_value"] = parsed
        rec["parse_valid"] = valid
        rec["parse_reason"] = reason
        query_ok = bool(valid and parsed == expected_value and s.sql_output_ok(rec))
        rec["ok"] = query_ok
        all_queries_ok = all_queries_ok and query_ok
        queries.append(rec)
        parsed_by_label[label_name] = parsed if valid else None
        s.add_check(
            checks,
            f"db.{label_name}",
            query_ok,
            detail=(
                f"sql={sql!r}; rc={rec.get('returncode')} timed_out={rec.get('timed_out')} "
                f"stdout={s.clip(rec.get('stdout', ''), 200)!r} parsed={parsed!r} {reason}"
            ),
            expected=expected_value,
            actual=parsed,
        )
    database = {
        "ddl": None,
        "queries": queries,
        "all_queries_ok": bool(all_queries_ok),
        "totals": {
            "count": parsed_by_label.get("count"),
            "net_amount": parsed_by_label.get("sum_amount"),
            "event_id_sum": parsed_by_label.get("sum_event_id"),
            "order_id_sum": parsed_by_label.get("sum_order_id"),
        },
        "by_kind": {
            str(kind): {
                "count": parsed_by_label.get(f"kind_{kind}_count"),
                "amount": parsed_by_label.get(f"kind_{kind}_amount"),
            }
            for kind in sorted(ledger["by_kind"], key=lambda key: int(key))
        },
        "by_channel": {
            str(channel): {
                "count": parsed_by_label.get(f"channel_{channel}_count"),
                "amount": parsed_by_label.get(f"channel_{channel}_amount"),
            }
            for channel in sorted(ledger["by_channel"], key=lambda key: int(key))
        },
        "expected": {
            "totals": totals,
            "by_kind": ledger["by_kind"],
            "by_channel": ledger["by_channel"],
        },
    }
    return database


# ── Step 5 derived telemetry ────────────────────────────────────────────────
def _node_leader(sample):
    nodes = sample.get("nodes", {})
    leaders = [
        info["node"]
        for info in nodes.values()
        if (info.get("metrics") or {}).get("raft_role") == 2
    ]
    if len(leaders) == 1:
        return leaders[0]
    leader_ids = {(info.get("metrics") or {}).get("raft_leader_id") for info in nodes.values()}
    if len(leader_ids) == 1:
        leader_id = next(iter(leader_ids))
        if isinstance(leader_id, int) and str(leader_id) in nodes:
            return leader_id
    return None


def _metric_delta(before_value, after_value):
    if before_value is None or after_value is None:
        return None
    delta = after_value - before_value
    if isinstance(delta, float):
        delta = round(delta, 9)
    return delta


def _missing_metrics(sample):
    missing = set()
    for info in (sample.get("nodes") or {}).values():
        metrics = info.get("metrics") or {}
        for name in TELEMETRY_METRICS:
            if metrics.get(name) is None:
                missing.add(name)
    return sorted(missing)


def _role_name(value):
    if value is None:
        return "MISSING"
    return s.ROLE_NAMES.get(value, "UNKNOWN")


def build_telemetry(cfg, before_sample, after_sample, during_samples, sampling):
    nodes_before = before_sample.get("nodes", {})
    nodes_after = after_sample.get("nodes", {})
    node_ids = sorted(set(nodes_before) | set(nodes_after), key=lambda item: int(item))
    leader_before = _node_leader(before_sample)
    leader_after = _node_leader(after_sample)

    def leader_value(sample, leader, name):
        nodes = sample.get("nodes", {})
        if leader is not None and str(leader) in nodes:
            return (nodes[str(leader)].get("metrics") or {}).get(name)
        values = []
        for info in nodes.values():
            value = (info.get("metrics") or {}).get(name)
            if value is not None:
                values.append(value)
        return values[0] if values and len(set(values)) == 1 else None

    def leader_facts(sample, leader):
        leader_id = leader_value(sample, leader, "raft_leader_id")
        if leader_id is None:
            ids = {(info.get("metrics") or {}).get("raft_leader_id") for info in (sample.get("nodes") or {}).values()}
            if len(ids) == 1:
                leader_id = next(iter(ids))
        return {
            "node": leader,
            "role": _role_name(leader_value(sample, leader, "raft_role")),
            "role_numeric": leader_value(sample, leader, "raft_role"),
            "leader_id": leader_id,
            "term": leader_value(sample, leader, "raft_term"),
        }

    nodes = {}
    for nid in node_ids:
        before_node = nodes_before.get(nid, {})
        after_node = nodes_after.get(nid, {})
        before_metrics = before_node.get("metrics") or {}
        after_metrics = after_node.get("metrics") or {}
        before_res = before_node.get("resources") or {}
        after_res = after_node.get("resources") or {}
        during_res = []
        for sample in during_samples:
            info = (sample.get("nodes") or {}).get(nid) or {}
            during_res.append(info.get("resources") or {})

        def peak_of(key):
            values = [res.get(key) for res in during_res if isinstance(res.get(key), (int, float))]
            return max(values) if values else None

        def baseline_peak(key, peak):
            values = [value for value in (before_res.get(key), after_res.get(key), peak) if isinstance(value, (int, float))]
            return max(values) if values else None

        peak_during = {key: peak_of(key) for key in ("threads", "vm_rss_kb", "fd_count")}
        peak_all = {
            key: baseline_peak(key, peak_during[key]) for key in ("threads", "vm_rss_kb", "fd_count")
        }
        deltas = {
            name: _metric_delta(before_metrics.get(name), after_metrics.get(name))
            for name in DELTA_METRICS
        }
        nodes[nid] = {
            "node": int(nid),
            "pid": after_node.get("pid", before_node.get("pid")),
            "role_before": _role_name(before_metrics.get("raft_role")),
            "role_after": _role_name(after_metrics.get("raft_role")),
            "metrics_before": {name: before_metrics.get(name) for name in TELEMETRY_METRICS},
            "metrics_after": {name: after_metrics.get(name) for name in TELEMETRY_METRICS},
            "deltas": deltas,
            "resources": {
                "before": {
                    "threads": before_res.get("threads"),
                    "vm_rss_kb": before_res.get("vm_rss_kb"),
                    "fd_count": before_res.get("fd_count"),
                },
                "after": {
                    "threads": after_res.get("threads"),
                    "vm_rss_kb": after_res.get("vm_rss_kb"),
                    "fd_count": after_res.get("fd_count"),
                },
                "peak_during": peak_during,
                "peak_including_baseline": peak_all,
                "before_pid": before_node.get("pid"),
                "after_pid": after_node.get("pid"),
                "before_errors": before_res.get("errors"),
                "after_errors": after_res.get("errors"),
                "note": (
                    "Threads and VmRSS (kB) from /proc/<pid>/status; fd_count from "
                    "/proc/<pid>/fd. peak_during is the max over the during-workload "
                    "samples only; peak_including_baseline also considers before/after."
                ),
            },
        }

    leader_deltas = nodes.get(str(leader_after), {}).get("deltas") if leader_after is not None else None
    delta_write = leader_deltas.get("sql_write_total") if leader_deltas else None
    delta_fsync = leader_deltas.get("wal_fsync_total") if leader_deltas else None
    ratio = None
    if (
        isinstance(delta_write, (int, float))
        and isinstance(delta_fsync, (int, float))
        and delta_fsync > 0
    ):
        ratio = round(delta_write / delta_fsync, 4)
    followers = {
        nid: nodes[nid]["deltas"] for nid in node_ids if leader_after is None or int(nid) != leader_after
    }

    commit_by_node = {
        nid: (nodes_after.get(nid, {}).get("metrics") or {}).get("raft_commit_index") for nid in node_ids
    }
    applied_by_node = {
        nid: (nodes_after.get(nid, {}).get("metrics") or {}).get("raft_last_applied") for nid in node_ids
    }
    lag_by_node = {
        nid: (nodes_after.get(nid, {}).get("metrics") or {}).get("raft_apply_lag") for nid in node_ids
    }
    commit_values = list(commit_by_node.values())
    applied_values = list(applied_by_node.values())
    lag_values = list(lag_by_node.values())
    common_commit = commit_values[0] if commit_values and None not in commit_values and len(set(commit_values)) == 1 else None
    common_applied = applied_values[0] if applied_values and None not in applied_values and len(set(applied_values)) == 1 else None
    apply_lag_zero = bool(lag_values) and all(value == 0 for value in lag_values)
    convergence = {
        "source": "after /metrics snapshot (taken right after wait_for_cluster_state converged)",
        "commit_by_node": commit_by_node,
        "applied_by_node": applied_by_node,
        "apply_lag_by_node": lag_by_node,
        "common_commit": common_commit,
        "common_applied": common_applied,
        "commit_equals_applied_across_nodes": bool(
            common_commit is not None and common_commit == common_applied
        ),
        "apply_lag_zero_all_nodes": bool(apply_lag_zero),
        "converged": bool(
            common_commit is not None and common_commit == common_applied and apply_lag_zero
        ),
    }
    missing_before = _missing_metrics(before_sample)
    missing_after = _missing_metrics(after_sample)
    sampling = dict(sampling or {})
    sampling["node_metrics_http_ok_before"] = all(
        info.get("http_status") == 200 for info in nodes_before.values()
    ) if nodes_before else False
    sampling["node_metrics_http_ok_after"] = all(
        info.get("http_status") == 200 for info in nodes_after.values()
    ) if nodes_after else False

    return {
        "leader": {
            "before_node": leader_before,
            "after_node": leader_after,
            "changed": leader_before != leader_after,
            "before": leader_facts(before_sample, leader_before),
            "after": leader_facts(after_sample, leader_after),
        },
        "term_before": leader_facts(before_sample, leader_before)["term"],
        "term_after": leader_facts(after_sample, leader_after)["term"],
        "group_commit": {
            "approx_batch_size": ratio,
            "formula": "leader Δsql_write_total / leader Δwal_fsync_total (only if denominator > 0 and both present)",
            "approximate": True,
            "leader_node_after": leader_after,
            "numerator_sql_write_total_delta": delta_write,
            "denominator_wal_fsync_total_delta": delta_fsync,
            "deltas": {
                "sql_write_total": delta_write,
                "wal_fsync_total": delta_fsync,
            },
            "note": (
                "Approximate group-commit batch size: wal_fsync_total may include "
                "non-SQL WAL entries, so this is a ratio of observed counter deltas, "
                "not a direct count of transactions per fsync. null when the "
                "denominator is missing or <= 0 (or either delta is missing)."
            ),
        },
        "deltas": {
            "leader_node_after": leader_after,
            "definition": "after - before per node (before = post-DDL converged snapshot, after = post-workload converged snapshot)",
            "leader": leader_deltas,
            "followers": followers,
            "all_nodes": {nid: nodes[nid]["deltas"] for nid in node_ids},
        },
        "convergence": convergence,
        "nodes": nodes,
        "missing_metrics": {
            "before": missing_before,
            "after": missing_after,
            "note": "metric absent from /metrics on any node is recorded as null (n/a) and never fails the tier by itself",
        },
        "sampling": sampling,
    }


# ── One tier ────────────────────────────────────────────────────────────────
def run_tier(cfg, args, run_dir, temp_root, model_info):
    label = f"tier_{cfg['threads']}"
    tier_dir = run_dir / label
    runtime_dir = temp_root / label
    tier_dir.mkdir(parents=True, exist_ok=True)
    runtime_dir.mkdir(parents=True, exist_ok=True)
    checks = []
    expected_count = len(model_info["plan_rows"])
    cfg = dict(cfg)
    cfg["expected_events"] = expected_count
    result = {
        "label": label,
        "threads": cfg["threads"],
        "processes": cfg["processes"],
        "writers_per_process": cfg["writers_per_process"],
        "readers_per_process": cfg["readers_per_process"],
        "writers_total": cfg["writers_total"],
        "readers_total": cfg["readers_total"],
        "status": "FAIL",
        "started_at": now_iso(),
        "finished_at": None,
        "duration_ms": None,
        "ports": None,
        "checks": checks,
        "checks_passed": 0,
        "checks_total": 0,
        "failures": [],
        "error": None,
        "cluster": {},
        "shards": {},
        "workload": {},
        "writes": {},
        "readers": {},
        "database": {},
        "telemetry": {},
        "cleanup": {},
        "paths": {
            "tier_dir": str(tier_dir),
            "tier_result": str(tier_dir / "tier_result.json"),
            "workload": str(tier_dir / "workload.json"),
            "database_results": str(tier_dir / "database_results.json"),
            "timeline_json": str(tier_dir / "metrics" / "timeline.json"),
            "timeline_csv": str(tier_dir / "metrics" / "timeline.csv"),
            "report": str(run_dir / "scale_report.md"),
        },
    }
    started_mono = time.monotonic()
    node_entries = []
    node_handles = []
    raft_ports = []
    metrics_ports = []
    targets = []
    try:
        ports = s.allocate_free_ports(6)
        raft_ports = ports[:3]
        metrics_ports = ports[3:]
        result["ports"] = {"raft": raft_ports, "metrics": metrics_ports}
        ports_ok = len(set(ports)) == 6
        s.add_check(
            checks,
            "ports.allocated_unique",
            ports_ok,
            detail=f"ports={ports}",
            expected=6,
            actual=len(set(ports)),
        )
        if not ports_ok:
            return result
        s.write_json(
            tier_dir / "tier_config.json",
            {
                "label": label,
                "threads": cfg["threads"],
                "processes": cfg["processes"],
                "writers_per_process": cfg["writers_per_process"],
                "readers_per_process": cfg["readers_per_process"],
                "writers_total": cfg["writers_total"],
                "readers_total": cfg["readers_total"],
                "expected_events": expected_count,
                "ports": result["ports"],
                "op_delay_ms": args.op_delay_ms,
                "timeout_seconds": args.timeout,
                "sample_interval_ms": args.sample_interval_ms,
            },
        )

        shard_result = s.prepare_shards(
            tier_dir, model_info["plan_rows"], model_info["plan_path"], cfg["processes"], checks
        )
        result["shards"] = shard_result
        if not (shard_result["command_ok"] and shard_result["files_valid"] and shard_result["union_ok"]):
            s.add_check(checks, "workload.executed", False, detail="skipped: sharding failed")
            return result

        node_entries, node_handles, launch_errors = s.start_cluster(
            tier_dir, runtime_dir, raft_ports, metrics_ports
        )
        result["cluster"]["node_commands"] = [entry["command"] for entry in node_entries]
        result["cluster"]["node_logs"] = [
            {"node": entry["node"], "pid": entry["pid"], "log": entry["log_path"]}
            for entry in node_entries
        ]
        nodes_started = len(node_entries) == 3 and not launch_errors
        s.add_check(
            checks,
            "cluster.nodes_started",
            nodes_started,
            detail=(
                f"started={len(node_entries)}/3 launch_errors="
                f"{s.clip(json.dumps(launch_errors, ensure_ascii=False), 400)}"
            ),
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

        ddl_rec = s.execute_sql(raft_ports, DDL, "00_create_table", tier_dir / "sql")
        result["database"]["ddl"] = ddl_rec
        ddl_rc_ok = ddl_rec["returncode"] == 0 and not ddl_rec["timed_out"]
        ddl_output_ok = s.sql_output_ok(ddl_rec) and "Table created" in (ddl_rec.get("stdout") or "")
        s.add_check(
            checks,
            "ddl.rc_zero",
            ddl_rc_ok,
            detail=(
                f"rc={ddl_rec['returncode']} timed_out={ddl_rec['timed_out']} "
                f"stdout={s.clip(ddl_rec['stdout'], 240)!r} stderr={s.clip(ddl_rec['stderr'], 160)!r}"
            ),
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
            s.add_check(
                checks, "workload.executed", False, detail="skipped: CREATE TABLE failed; DDL never retried"
            )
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
            s.add_check(
                checks,
                "workload.executed",
                False,
                detail="skipped: DDL did not converge before workload",
            )
            return result
        post_create_commit = post_state["common_commit_index"]

        targets = [
            {"node": entry["node"], "pid": entry["pid"], "metrics_port": metrics_ports[entry["node"]]}
            for entry in node_entries
        ]
        # Step 5 "before" snapshot: post-DDL, converged, before any workload row.
        before_sample, before_raws = capture_sample("before", 0, targets, None)

        workload, during_samples, during_raws = run_workload(tier_dir, cfg, raft_ports, args, targets)
        result["workload"] = workload
        s.write_json(tier_dir / "workload.json", workload)

        s.add_check(
            checks,
            "clients.all_launched",
            len(workload["clients"]) == cfg["processes"] and not workload["launch_errors"],
            detail=(
                f"launched={len(workload['clients'])}/{cfg['processes']} "
                f"launch_errors={workload['launch_errors']}"
            ),
            expected=cfg["processes"],
            actual=len(workload["clients"]),
        )
        all_clients_ok = (
            len(workload["clients"]) == cfg["processes"]
            and all(
                client.get("returncode") == 0 and not client.get("terminated_by_harness")
                for client in workload["clients"]
            )
            and not workload["launch_errors"]
        )
        s.add_check(
            checks,
            "clients.all_rc_zero",
            all_clients_ok,
            detail=", ".join(
                f"client_{client['client']}: rc={client.get('returncode')} "
                f"term={client.get('term_sent')} kill={client.get('kill_sent')} dur_ms={client.get('duration_ms')}"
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
            detail=(
                f"timed_out={workload['timed_out']} aborted_reason={workload['aborted_reason']} "
                f"timeout_seconds={workload['timeout_seconds']}"
            ),
            expected={"timed_out": False, "aborted_reason": None},
            actual={"timed_out": workload["timed_out"], "aborted_reason": workload["aborted_reason"]},
        )
        s.add_check(
            checks,
            "clients.no_leftover_processes",
            not workload.get("leftover_client_pids"),
            detail=f"leftover chaos-client pids with this tier's out-dir marker: {workload.get('leftover_client_pids')}",
        )

        # Wait for post-workload convergence and capture the "after" snapshot
        # BEFORE running the ledger validation queries (telemetry excludes them).
        final_ok, final_snaps, final_state, _ = s.wait_for_cluster_state(
            metrics_ports,
            s.CONVERGE_TIMEOUT_SECONDS,
            min_common_commit=post_create_commit,
            procs=node_entries,
            require_readyz=False,
        )
        s.save_metric_snapshots(final_snaps, tier_dir, "metrics_final")
        result["cluster"]["final"] = final_state
        after_sample, after_raws = capture_sample("after", len(during_samples), targets, None)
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
        s.add_check(
            checks,
            "cluster.final_commit_covers_inserts",
            isinstance(final_commit, int) and final_commit >= post_create_commit + expected_count,
            detail=(
                f"common_commit={final_commit} post_create_commit={post_create_commit} "
                f"expected_events={expected_count}"
            ),
            expected=f">= {post_create_commit + expected_count}",
            actual=final_commit,
        )

        write_timeline(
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
        telemetry = build_telemetry(cfg, before_sample, after_sample, during_samples, workload["sampling"])
        result["telemetry"] = telemetry
        sampling = telemetry["sampling"]
        s.add_check(
            checks,
            "telemetry.samples_collected",
            sampling.get("during_sample_count", 0) >= 1 and not sampling.get("sampler_errors"),
            detail=(
                f"before=1 during={sampling.get('during_sample_count')} after=1 "
                f"raw_during_saved={sampling.get('during_raw_samples_saved')} "
                f"sampler_errors={sampling.get('sampler_errors')}"
            ),
        )

        write_analysis = analyze_writes(tier_dir, cfg, model_info["plan_rows"], checks)
        result["writes"] = write_analysis
        result["readers"] = analyze_readers(tier_dir, cfg, model_info["expected"], checks)

        db = validate_database(tier_dir, raft_ports, model_info, node_entries, checks)
        db["ddl"] = result["database"].get("ddl")
        result["database"] = db
        s.write_json(tier_dir / "database_results.json", result["database"])
        return result
    except Exception as exc:
        result["error"] = f"{type(exc).__name__}: {exc}"
        s.add_check(checks, "tier.execution", False, detail=result["error"])
        return result
    finally:
        cleanup = s.cleanup_tier(
            node_entries, node_handles, raft_ports, metrics_ports, runtime_dir, args.keep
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
        leftover_clients = find_marked_pids(tier_dir, ("chaos-client",))
        s.add_check(
            checks,
            "cleanup.no_client_processes",
            not leftover_clients,
            detail=f"chaos-client pids still present with tier dir marker: {leftover_clients}",
        )
        result["checks_total"] = len(checks)
        result["checks_passed"] = sum(1 for check in checks if check.get("ok"))
        result["failures"] = [
            {"name": check.get("name"), "detail": check.get("detail")} for check in checks if not check.get("ok")
        ]
        result["status"] = (
            "PASS"
            if result["checks_total"] > 0
            and result["checks_passed"] == result["checks_total"]
            and not result["error"]
            else "FAIL"
        )
        result["finished_at"] = now_iso()
        result["duration_ms"] = round((time.monotonic() - started_mono) * 1000, 2)
        s.write_json(tier_dir / "tier_result.json", result)


# ── Report ──────────────────────────────────────────────────────────────────
def _table(header, rows):
    lines = ["| " + " | ".join(str(item) for item in header) + " |"]
    lines.append("|" + "|".join("---" for _ in header) + "|")
    for row in rows:
        lines.append("| " + " | ".join(str(item) for item in row) + " |")
    return lines


def _tier_lat(tier):
    return ((tier.get("writes") or {}).get("latency_ms") or {})


def _tier_leader_term(tier):
    leader = (tier.get("telemetry") or {}).get("leader") or {}
    before = leader.get("before") or {}
    after = leader.get("after") or {}
    return (
        f"{fmt(leader.get('before_node'))} / {fmt(before.get('term'))} → "
        f"{fmt(leader.get('after_node'))} / {fmt(after.get('term'))}"
    )


def _tier_commit(tier):
    conv = (tier.get("telemetry") or {}).get("convergence") or {}
    return f"{fmt(conv.get('common_commit'))} / {fmt(conv.get('common_applied'))}"


def build_report(summary):
    lines = []
    add = lines.append
    add("# E-commerce Scale Ladder and Server Telemetry (Step 4 + Step 5)")
    add("")
    add(f"- **Run directory:** `{summary['run_dir']}`")
    add(f"- **Run stamp:** `{summary['run_stamp']}`; started `{summary['started_at']}`, finished `{summary['finished_at']}`, duration {fmt(summary.get('duration_ms'))} ms")
    env = summary.get("environment") or {}
    add(
        f"- **Environment:** {fmt(env.get('os'))} kernel `{fmt(env.get('kernel'))}` "
        f"(WSL={fmt(env.get('wsl'))}), Python `{fmt((env.get('python_version') or '').split(' ')[0])}`, "
        f"git branch `{fmt(env.get('git_branch'))}`, HEAD `{fmt(env.get('git_head'))}`"
    )
    options = summary.get("options") or {}
    add(
        f"- **Model:** profile `{fmt((summary.get('model') or {}).get('profile'))}`, seed `{fmt(options.get('seed'))}`, "
        f"plan rows `{fmt((summary.get('model') or {}).get('row_count'))}`"
    )
    add(f"- **Command:** `python3 scripts/demo/showcase_ecommerce_scale.py --tiers {options.get('tiers', '')} --seed {options.get('seed')} --timeout {options.get('timeout')} --op-delay-ms {options.get('op_delay_ms')} --sample-interval-ms {options.get('sample_interval_ms')}`")
    overall = "PASS" if summary.get("pass") else "FAIL"
    tiers = summary.get("tiers") or []
    passed = sum(1 for tier in tiers if tier.get("status") == "PASS")
    add(f"- **Overall result: {overall}** — {passed}/{len(tiers)} tiers PASS; top-level checks {summary.get('checks_passed')}/{summary.get('checks_total')}")
    add("")
    add(
        "> **Scope / do-not-overclaim:** this is a small functional telemetry run "
        f"({fmt((summary.get('model') or {}).get('row_count'))} order events, one WSL2 host, "
        f"op-delay {fmt(options.get('op_delay_ms'))} ms, fresh local 3-node cluster per tier, no faults). "
        "It is **not a capacity benchmark**, and the short per-tier wall times are not a basis for "
        "claims about scaling trends or production throughput."
    )
    add("")
    add("## 1. Tier overview")
    add("")
    overview_rows = []
    for tier in tiers:
        workload = tier.get("workload") or {}
        writes = tier.get("writes") or {}
        lat = _tier_lat(tier)
        readers = tier.get("readers") or {}
        telemetry = tier.get("telemetry") or {}
        group_commit = telemetry.get("group_commit") or {}
        gc_deltas = group_commit.get("deltas") or {}
        overview_rows.append(
            [
                tier.get("threads"),
                f"{tier.get('processes')} × ({tier.get('writers_per_process')}W+{tier.get('readers_per_process')}R)",
                fmt(workload.get("wall_ms")),
                fmt(workload.get("throughput_events_per_s")),
                f"{fmt(lat.get('p50_ms'))} / {fmt(lat.get('p95_ms'))} / {fmt(lat.get('p99_ms'))}",
                f"{fmt(writes.get('ok'))}/{fmt(writes.get('total'))} (failed {fmt(writes.get('failed'))}, unknown {fmt(writes.get('unknown'))})",
                f"{fmt(writes.get('retries'))} (max attempts {fmt(writes.get('max_attempts'))})",
                f"{fmt(readers.get('observations'))} ok / {fmt(readers.get('failed'))} failed",
                f"{fmt(telemetry.get('leader', {}).get('before_node'))} / term {fmt(telemetry.get('term_before'))} → {fmt(telemetry.get('leader', {}).get('after_node'))} / term {fmt(telemetry.get('term_after'))}",
                _tier_commit(tier),
                f"{fmt(gc_deltas.get('sql_write_total'))} / {fmt(gc_deltas.get('wal_fsync_total'))} = {fmt(group_commit.get('approx_batch_size'))}",
                tier.get("status"),
            ]
        )
    lines.extend(
        _table(
            [
                "Tier (threads)",
                "Processes × (W+R)",
                "Load wall (ms)",
                "Throughput (events/s)",
                "Write p50 / p95 / p99 (ms)",
                "Writes ok/total",
                "Write retries",
                "Reader obs",
                "Leader / term before → after",
                "Commit / applied",
                "Leader Δsql_write / Δwal_fsync = approx batch",
                "Status",
            ],
            overview_rows,
        )
    )
    add("")
    add("Throughput = plan rows / (load wall seconds). Percentiles use nearest-rank over successful write history `end_ns - start_ns`. See §2 for formulas and §3 for limitations.")
    add("")
    add("## 2. Definitions and formulas")
    add("")
    add("- **Load wall (`load_wall_ms`):** orchestrator monotonic clock from just before spawning the first `chaos-client` process until all clients have exited (poll granularity ≤ 5 ms; process spawn and detection latency are included). Each client's own `summary.json` `elapsed_ms` is saved as supporting evidence but is not the wall metric.")
    add("- **Throughput:** `plan_rows / (load_wall_ms / 1000)` events/s (220 events for the default seed/profile). It is an end-to-end client wall rate, not a server-side capacity measurement.")
    add("- **Write latency percentiles:** over every `history.jsonl` line with `status == \"ok\"`, latency = `(end_ns - start_ns) / 1e6` ms (client monotonic clock; includes client-side retries if any). Sorted ascending; use nearest-rank with 1-based rank `k = ceil(p/100 × n)` and value `sorted[k-1]`; no interpolation. `p50`, `p95`, `p99` use p = 50, 95, 99. `n` is the number of successful write history lines.")
    add("- **Write attempts/retries:** from the `attempts` field of `history.jsonl`: `attempts` sum, `retries = Σ max(0, attempts-1)`, `max_attempts = max(attempts)`. `summary.json` totals are cross-checked. Same-request retry only; event_ids are unique and a duplicate-PK INSERT with a new request is never issued.")
    add("- **Readers:** every live/final observation in `reads.jsonl` must have `status == ok` (zero failed/unknown). For each `(client, reader)` thread, COUNT observations sorted by `seq` must be non-decreasing. **SUM(amount) monotonicity is not asserted** (negative refund rows make the running sum move down); SUM values are only checked to be integers within `[refund_amount, gross_amount]` when present. A per-reader final observation may precede global completion; global truth comes from the database aggregate plus expected ledger.")
    add("- **Convergence:** after clients exit the orchestrator waits until `/metrics` shows one leader, equal term, identical `raft_commit_index` and `raft_last_applied` on all three nodes, and `raft_apply_lag == 0` on every node; the final common commit must also cover `post_create_commit + plan_rows`. The `after` snapshot is taken after this wait.")
    add("- **Resources:** for each node process at each sample, `Threads` and `VmRSS` (kB) are read from `/proc/<pid>/status` and the open descriptor count from `len(/proc/<pid>/fd)`. `before` = post-DDL converged baseline, `after` = post-workload converged; `peak during` = max over the during-workload samples only. Nodes are polled sequentially within each sample.")
    add("- **Metric deltas:** `Δmetric = metric(after) - metric(before)` per node, where `before` is the post-DDL converged snapshot and `after` is the post-workload converged snapshot. The `after` snapshot precedes the ledger validation queries, so those queries are excluded. Metrics are summed across label sets when a name has multiple series (e.g. `raft_rpc_errors_total`).")
    add("- **Approximate group-commit batch size:** `leader Δsql_write_total / leader Δwal_fsync_total`, computed only when both deltas are present and the denominator is > 0; otherwise `null` (`n/a`). Approximate because `wal_fsync_total` may include non-SQL WAL entries. Raw deltas and both before/after values are in the evidence.")
    add("- **Null handling:** any metric absent from `/metrics` (or an unreachable sample) is stored as `null` / reported `n/a`; missing optional metrics never fail a tier or crash the script.")
    add("")
    add("### Metrics reported")
    add("")
    lines.extend(
        _table(
            ["Metric", "Role in this report"],
            [
                ["`sql_write_total`", "SQL write statements handled (leader delta ≈ workload writes + baseline effects)"],
                ["`sql_select_total`", "SQL SELECT statements handled"],
                ["`sql_error_total`", "SQL errors; reported, not asserted zero (may include retry/fencing paths)"],
                ["`raft_commit_index` / `raft_last_applied` / `raft_apply_lag`", "Raft convergence state per node"],
                ["`wal_fsync_total`", "WAL fsync counter exposed as gauge; used only for the approximate ratio"],
                ["`raft_wal_append_seconds_count` / `_sum`", "WAL append histogram count and total seconds"],
                ["`sql_request_seconds_count` / `_sum`", "SQL request histogram count and total seconds"],
                ["`tcp_connections`", "Point-in-time connection gauge (not a peak counter)"],
                ["`raft_rpc_errors_total` / `raft_rpc_requests_total`", "Raft RPC error / request counters, summed over RPC types"],
                ["`raft_propose_failures_total`", "Raft propose failures counter"],
                ["`sql_fence_total`, `sql_follower_read_total`, `sql_leader_read_index_total`, `sql_stale_read_total`", "Additional SQL path counters exposed by `/metrics`"],
            ],
        )
    )
    add("")
    add("## 3. Limitations")
    add("")
    add("- **Not a capacity benchmark:** 220 order events, one WSL2 host with all nodes/clients sharing CPU, disk and clock; fresh cluster per tier; no warm-up/repetition/statistical design. Short wall times (hundreds of ms to ~1 s) mean scheduling noise and startup effects dominate; do not infer scaling trends or maximum throughput.")
    add("- **Short load, 10 ms client op-delay:** writers and readers sleep between operations, so offered concurrency is low and does not stress saturation.")
    add("- **No fault injection:** no node crash, partition, leadership change, or retry storm; the single leadership/term pair is whatever the fresh cluster elected.")
    add("- **Reader SUM fluctuates:** negative refund amounts make `SUM(amount)` non-monotonic; only per-reader COUNT is required non-decreasing. Final per-reader observations can precede global completion.")
    add("- **Metric semantics/time windows:** counters are compared only between the two snapshots of one short run. `wal_fsync_total` is labeled a gauge in `/metrics`; the group-commit ratio is approximate because fsyncs may cover non-SQL WAL entries. `tcp_connections` is a point-in-time gauge and typically drops after clients exit.")
    add("- **Sampling is not synchronous across nodes:** a sample reads node 0, then 1, then 2, so per-node values are microseconds apart; achieved sample gaps vary with HTTP/proc latency and are reported per tier.")
    add("- **`sql_error_total` may be non-zero:** follower redirects / retried reads can produce SQL errors that are recovered at the client; the tier asserts zero failed/unknown client outcomes and exact DB aggregates, not zero server-side errors.")
    add("")
    add("## 4. Per-tier detail")
    add("")
    for tier in tiers:
        add(f"### Tier {tier.get('threads')} — {tier.get('status')}")
        add("")
        add(
            f"- Config: `processes={tier.get('processes')}`, `writers_per_process={tier.get('writers_per_process')}` "
            f"({tier.get('writers_total')} total), `readers_per_process={tier.get('readers_per_process')}` "
            f"({tier.get('readers_total')} total), total threads `{tier.get('threads')}`."
        )
        ports = tier.get("ports") or {}
        add(f"- Ports: raft `{ports.get('raft')}`, metrics `{ports.get('metrics')}`.")
        checks_total = tier.get("checks_total")
        checks_passed = tier.get("checks_passed")
        add(f"- Checks: **{checks_passed}/{checks_total}** passed; status **{tier.get('status')}**; tier duration {fmt(tier.get('duration_ms'))} ms. Full checks: `tier_{tier.get('threads')}/tier_result.json`.")
        if tier.get("error"):
            add(f"- Execution error: `{tier.get('error')}`")
        for failure in tier.get("failures") or []:
            add(f"- FAILED CHECK `{failure.get('name')}`: {failure.get('detail')}")
        add("")
        workload = tier.get("workload") or {}
        writes = tier.get("writes") or {}
        lat = _tier_lat(tier)
        add("#### 4.1 Timing, writes and latency")
        add("")
        lines.extend(
            _table(
                ["Quantity", "Value"],
                [
                    ["Load wall (ms)", fmt(workload.get("wall_ms"))],
                    ["Load seconds", fmt(workload.get("load_seconds"))],
                    ["Throughput (events/s)", fmt(workload.get("throughput_events_per_s"))],
                    ["Successful write history lines (latency n)", fmt(lat.get("sample_count"))],
                    ["Write latency min / mean (ms)", f"{fmt(lat.get('min_ms'))} / {fmt(lat.get('mean_ms'))}"],
                    ["Write latency p50 / p95 / p99 (ms), nearest-rank", f"{fmt(lat.get('p50_ms'))} / {fmt(lat.get('p95_ms'))} / {fmt(lat.get('p99_ms'))}"],
                    ["Write latency max (ms)", fmt(lat.get("max_ms"))],
                    ["Writes ok / total", f"{fmt(writes.get('ok'))} / {fmt(writes.get('total'))}"],
                    ["Writes failed / unknown", f"{fmt(writes.get('failed'))} / {fmt(writes.get('unknown'))}"],
                    ["Write attempts / retries / ops with retries / max attempts", f"{fmt(writes.get('attempts'))} / {fmt(writes.get('retries'))} / {fmt(writes.get('ops_with_retries'))} / {fmt(writes.get('max_attempts'))}"],
                    ["Summary totals (writes_ok / writes_total / retries / max_attempts)", f"{fmt(writes.get('summary_writes_ok'))} / {fmt(writes.get('summary_writes_total'))} / {fmt(writes.get('summary_retries'))} / {fmt(writes.get('summary_max_attempts'))}"],
                    ["Workload timeout / abort reason", f"{fmt(workload.get('timed_out'))} / {fmt(workload.get('aborted_reason'))}"],
                ],
            )
        )
        add("")
        lines.extend(
            _table(
                ["Client", "Shard rows", "History rows", "ok / failed / unknown", "Attempts", "Retries", "Max attempts", "Client duration (ms)"],
                [
                    [
                        client.get("client"),
                        item.get("shard_rows"),
                        item.get("history_rows"),
                        f"{item.get('history_ok')} / {item.get('history_failed')} / {item.get('history_unknown')}",
                        item.get("attempts"),
                        item.get("retries"),
                        item.get("max_attempts"),
                        fmt(client.get("duration_ms")),
                    ]
                    for client, item in zip(workload.get("clients") or [], writes.get("per_client") or [])
                ],
            )
        )
        add("")

        add("#### 4.2 Readers")
        add("")
        readers = tier.get("readers") or {}
        add(
            f"- Reader observations: **{fmt(readers.get('observations'))}**, ok **{fmt(readers.get('ok'))}**, "
            f"failed **{fmt(readers.get('failed'))}**, unknown **{fmt(readers.get('unknown'))}**; attempts "
            f"{fmt(readers.get('attempts'))}, retries {fmt(readers.get('retries'))}, max attempts {fmt(readers.get('max_attempts'))}."
        )
        add(
            f"- Reader threads: expected {fmt(readers.get('expected_reader_threads'))}, actual {fmt(readers.get('actual_reader_threads'))}; "
            f"per-reader COUNT non-decreasing: **{fmt(readers.get('count_monotonic'))}**; COUNT range observed "
            f"[{fmt(readers.get('count_min'))}, {fmt(readers.get('count_max'))}]; SUM range observed "
            f"[{fmt(readers.get('sum_min'))}, {fmt(readers.get('sum_max'))}]; **SUM monotonic asserted: no**."
        )
        add("")
        per_reader_rows = readers.get("per_reader") or []
        if per_reader_rows:
            lines.extend(
                _table(
                    ["Client/reader", "Obs (ok/fail)", "COUNT obs", "COUNT min→max", "COUNT monotone", "SUM min→max", "Final COUNT", "Final SUM", "Attempts / retries"],
                    [
                        [
                            f"{item.get('client')}/{item.get('reader')}",
                            f"{item.get('observations')} ({item.get('ok')}/{item.get('failed')})",
                            item.get("count_observations"),
                            f"{fmt(item.get('count_min'))}→{fmt(item.get('count_max'))}",
                            fmt(item.get("count_monotonic")),
                            f"{fmt(item.get('sum_min'))}→{fmt(item.get('sum_max'))}",
                            fmt(item.get("final_count")),
                            fmt(item.get("final_sum")),
                            f"{item.get('attempts')} / {item.get('retries')}",
                        ]
                        for item in per_reader_rows
                    ],
                )
            )
        else:
            add("No reader threads configured for this tier.")
        add("")

        add("#### 4.3 Database aggregates vs expected ledger")
        add("")
        database = tier.get("database") or {}
        queries = database.get("queries") or []
        queries_ok = sum(1 for query in queries if query.get("ok"))
        add(
            f"- Ledger validation queries: **{queries_ok}/{len(queries)}** matched expected values "
            f"(expected ledger: `model/expected_ledger.json`)."
        )
        add("")
        expected = database.get("expected") or {}
        exp_totals = expected.get("totals") or {}
        act_totals = database.get("totals") or {}
        if exp_totals:
            totals_rows = []
            for label, key in (
                ("COUNT(*)", "count"),
                ("SUM(amount)", "net_amount"),
                ("SUM(event_id)", "event_id_sum"),
                ("SUM(order_id)", "order_id_sum"),
            ):
                totals_rows.append(
                    [label, exp_totals.get(key), fmt(act_totals.get(key)), "yes" if exp_totals.get(key) == act_totals.get(key) else "NO"]
                )
            lines.extend(_table(["Aggregate", "Expected", "Actual", "Match"], totals_rows))
            add("")
            kind_rows = []
            for kind in sorted(expected.get("by_kind") or {}, key=lambda key: int(key)):
                exp_entry = expected["by_kind"][kind]
                act_entry = (database.get("by_kind") or {}).get(str(kind)) or {}
                kind_rows.append(
                    [
                        f"order_kind={kind} ({fmt(exp_entry.get('name'))})",
                        exp_entry.get("count"),
                        fmt(act_entry.get("count")),
                        exp_entry.get("amount"),
                        fmt(act_entry.get("amount")),
                        "yes" if (exp_entry.get("count") == act_entry.get("count") and exp_entry.get("amount") == act_entry.get("amount")) else "NO",
                    ]
                )
            lines.extend(_table(["Group", "Count expected", "Count actual", "Amount expected", "Amount actual", "Match"], kind_rows))
            add("")
            channel_rows = []
            for channel in sorted(expected.get("by_channel") or {}, key=lambda key: int(key)):
                exp_entry = expected["by_channel"][channel]
                act_entry = (database.get("by_channel") or {}).get(str(channel)) or {}
                channel_rows.append(
                    [
                        f"channel={channel} ({fmt(exp_entry.get('name'))})",
                        exp_entry.get("count"),
                        fmt(act_entry.get("count")),
                        exp_entry.get("amount"),
                        fmt(act_entry.get("amount")),
                        "yes" if (exp_entry.get("count") == act_entry.get("count") and exp_entry.get("amount") == act_entry.get("amount")) else "NO",
                    ]
                )
            lines.extend(_table(["Group", "Count expected", "Count actual", "Amount expected", "Amount actual", "Match"], channel_rows))
            add("")

        add("#### 4.4 Convergence, leader and resources")
        add("")
        telemetry = tier.get("telemetry") or {}
        leader = telemetry.get("leader") or {}
        before_leader = leader.get("before") or {}
        after_leader = leader.get("after") or {}
        add(
            f"- Leader/term before → after: node **{fmt(leader.get('before_node'))}** / term **{fmt(before_leader.get('term'))}** "
            f"→ node **{fmt(leader.get('after_node'))}** / term **{fmt(after_leader.get('term'))}**; "
            f"leader changed: **{fmt(leader.get('changed'))}**; leader_id before/after: "
            f"{fmt(before_leader.get('leader_id'))} / {fmt(after_leader.get('leader_id'))}."
        )
        conv = telemetry.get("convergence") or {}
        add(
            f"- After-convergence: common commit **{fmt(conv.get('common_commit'))}**, common applied "
            f"**{fmt(conv.get('common_applied'))}**, all `raft_apply_lag == 0`: **{fmt(conv.get('apply_lag_zero_all_nodes'))}**; "
            f"commit/applied converged: **{fmt(conv.get('converged'))}**."
        )
        final_state = (tier.get("cluster") or {}).get("final") or {}
        add(
            f"- wait_for_cluster_state final: ok={fmt(final_state.get('ok'))}, common_commit="
            f"{fmt(final_state.get('common_commit_index'))}, common_applied={fmt(final_state.get('common_applied_index'))}, "
            f"term={fmt(final_state.get('term'))}, leader_node={fmt(final_state.get('leader_node'))}."
        )
        add("")
        node_ids = sorted((telemetry.get("nodes") or {}).keys(), key=lambda item: int(item))
        if node_ids:
            lines.extend(
                _table(
                    ["Node", "Role before → after", "Threads before → after (peak during)", "VmRSS kB before → after (peak during)", "Open FDs before → after (peak during)"],
                    [
                        [
                            nid,
                            f"{(telemetry['nodes'][nid] or {}).get('role_before')} → {(telemetry['nodes'][nid] or {}).get('role_after')}",
                            f"{fmt(telemetry['nodes'][nid]['resources']['before'].get('threads'))} → {fmt(telemetry['nodes'][nid]['resources']['after'].get('threads'))} ({fmt(telemetry['nodes'][nid]['resources']['peak_during'].get('threads'))})",
                            f"{fmt(telemetry['nodes'][nid]['resources']['before'].get('vm_rss_kb'))} → {fmt(telemetry['nodes'][nid]['resources']['after'].get('vm_rss_kb'))} ({fmt(telemetry['nodes'][nid]['resources']['peak_during'].get('vm_rss_kb'))})",
                            f"{fmt(telemetry['nodes'][nid]['resources']['before'].get('fd_count'))} → {fmt(telemetry['nodes'][nid]['resources']['after'].get('fd_count'))} ({fmt(telemetry['nodes'][nid]['resources']['peak_during'].get('fd_count'))})",
                        ]
                        for nid in node_ids
                    ],
                )
            )
            add("")
            raw_after = []
            for nid in node_ids:
                raw_after.append(
                    f"node {nid}: commit {fmt((telemetry['nodes'][nid]['metrics_after'] or {}).get('raft_commit_index'))}, "
                    f"applied {fmt((telemetry['nodes'][nid]['metrics_after'] or {}).get('raft_last_applied'))}, "
                    f"lag {fmt((telemetry['nodes'][nid]['metrics_after'] or {}).get('raft_apply_lag'))}"
                )
            add("- After snapshot per node: " + "; ".join(raw_after) + ".")
            add("")
            add("Per-node raw `/metrics` snapshots: `metrics/before_node{0,1,2}.txt` and `metrics/after_node{0,1,2}.txt`; timeline: `metrics/timeline.json` / `timeline.csv`; during raw samples: `metrics/during/sample_NNN_nodeN.txt`.")
            add("")

        add("#### 4.5 Server metric deltas (after − before)")
        add("")
        nodes = telemetry.get("nodes") or {}
        if nodes and node_ids:
            ordered_ids = sorted(node_ids, key=lambda item: (0 if telemetry.get("deltas", {}).get("leader_node_after") == int(item) else 1, int(item)))
            header = ["Metric"] + [
                f"node {nid}" + (" (leader)" if telemetry.get("deltas", {}).get("leader_node_after") == int(nid) else " (follower)")
                for nid in ordered_ids
            ]
            rows = []
            for name in DELTA_METRICS:
                row = [f"`{name}`"]
                for nid in ordered_ids:
                    before_value = (nodes[nid].get("metrics_before") or {}).get(name)
                    after_value = (nodes[nid].get("metrics_after") or {}).get(name)
                    delta = (nodes[nid].get("deltas") or {}).get(name)
                    row.append(f"{fmt(delta)} ({fmt(before_value)} → {fmt(after_value)})")
                rows.append(row)
            lines.extend(_table(header, rows))
            add("")
        group_commit = telemetry.get("group_commit") or {}
        gc_deltas = group_commit.get("deltas") or {}
        add(
            f"- Approximate group-commit batch size: **{fmt(group_commit.get('approx_batch_size'))}** = "
            f"leader Δsql_write_total `{fmt(gc_deltas.get('sql_write_total'))}` / leader Δwal_fsync_total "
            f"`{fmt(gc_deltas.get('wal_fsync_total'))}` (leader node after = {fmt(group_commit.get('leader_node_after'))}). "
            "Approximate: `wal_fsync_total` may include non-SQL WAL entries; `null` if the denominator is missing or ≤ 0."
        )
        sampling = telemetry.get("sampling") or {}
        gap = sampling.get("gap_ms") or {}
        add(
            f"- Telemetry sampling: requested every {fmt(sampling.get('requested_interval_ms'))} ms; during samples "
            f"**{fmt(sampling.get('during_sample_count'))}** (raw saved {fmt(sampling.get('during_raw_samples_saved'))}, first at "
            f"{fmt(sampling.get('first_sample_t_ms'))} ms, last at {fmt(sampling.get('last_sample_t_ms'))} ms; achieved start-to-start gap "
            f"min/median/max {fmt(gap.get('min'))}/{fmt(gap.get('median'))}/{fmt(gap.get('max'))} ms); sampler errors: {fmt(sampling.get('sampler_errors'))}."
        )
        missing = telemetry.get("missing_metrics") or {}
        add(f"- Missing optional metrics: before `{missing.get('before') or 'none'}`, after `{missing.get('after') or 'none'}`.")
        add("")

        add("#### 4.6 Cleanup")
        add("")
        cleanup = tier.get("cleanup") or {}
        add(
            f"- Nodes stopped: **{fmt(cleanup.get('nodes_stopped'))}**; leftover replica PIDs: `{cleanup.get('leftover_processes')}`; "
            f"ports closed: **{fmt(cleanup.get('ports_closed'))}** (still open: `{cleanup.get('open_ports_after')}`); "
            f"runtime dir removed: **{fmt(cleanup.get('runtime_removed'))}** (exists after: {fmt(cleanup.get('runtime_exists_after'))}, kept: {fmt(cleanup.get('runtime_dir_kept'))})."
        )
        add("")
        add("#### 4.7 Tier evidence")
        add("")
        label = f"tier_{tier.get('threads')}"
        for path in (
            f"{label}/tier_result.json",
            f"{label}/tier_config.json",
            f"{label}/workload.json",
            f"{label}/database_results.json",
            f"{label}/metrics/timeline.json",
            f"{label}/metrics/timeline.csv",
            f"{label}/metrics/before_node0.txt",
            f"{label}/metrics/before_node1.txt",
            f"{label}/metrics/before_node2.txt",
            f"{label}/metrics/after_node0.txt",
            f"{label}/metrics/after_node1.txt",
            f"{label}/metrics/after_node2.txt",
            f"{label}/metrics/during/",
            f"{label}/node_0.log",
            f"{label}/node_1.log",
            f"{label}/node_2.log",
            f"{label}/shards/",
            f"{label}/sql/",
            f"{label}/client_0/history.jsonl",
            f"{label}/client_0/reads.jsonl",
            f"{label}/client_0/summary.json",
            f"{label}/shard_model.json",
        ):
            add(f"- `{path}`")
        add("")

    add("## 5. Evidence index")
    add("")
    add(f"- `scale_summary.json` — full machine-readable summary, all tier checks, raw-ish per-tier results.")
    add(f"- `scale_report.md` — this report.")
    add("- `model/plan.csv`, `model/expected_ledger.json`, `model/generate.*` — deterministic 220-row plan and expected ledger.")
    add("- For each tier: `tier_<T>/tier_result.json` (all checks), `workload.json` (client rc/commands/timings/sampling), `database_results.json`, `shards/`, `sql/`, `node_<N>.log`, `client_<I>.stdout.log`/`.stderr.log`, `client_<I>/history.jsonl`, `reads.jsonl`, `summary.json`, and `metrics/` (before/after raw snapshots, during raw snapshots, timeline.json/csv).")
    add(f"- Runtime data directories: temp root `{fmt((summary.get('cleanup') or {}).get('temp_root'))}` — removed after run: **{fmt((summary.get('cleanup') or {}).get('temp_root_removed'))}** (ok: {fmt((summary.get('cleanup') or {}).get('ok'))}).")
    add("- Top-level checks: " + ", ".join(f"`{c.get('name')}`={'ok' if c.get('ok') else 'FAIL'}" for c in (summary.get("checks") or [])) + ".")
    add("")
    add("## 6. Reproduce")
    add("")
    add("```bash")
    add(f"python3 scripts/demo/showcase_ecommerce_scale.py --tiers {options.get('tiers', '')} --seed {options.get('seed')} --timeout {options.get('timeout')} --op-delay-ms {options.get('op_delay_ms')} --sample-interval-ms {options.get('sample_interval_ms')}")
    add("# CI mode: stdout is exactly one compact JSON object; human progress goes to stderr")
    add(f"python3 scripts/demo/showcase_ecommerce_scale.py --tiers {options.get('tiers', '')} --seed {options.get('seed')} --timeout {options.get('timeout')} --ci")
    add("```")
    add("")
    return "\n".join(lines) + "\n"


# ── Compact --ci summary ────────────────────────────────────────────────────
def compact_summary(summary):
    out = {
        "schema": summary.get("schema"),
        "pass": bool(summary.get("pass")),
        "run_dir": summary.get("run_dir"),
        "run_stamp": summary.get("run_stamp"),
        "duration_ms": summary.get("duration_ms"),
        "seed": (summary.get("options") or {}).get("seed"),
        "tiers": [],
        "failed_top_level_checks": [c.get("name") for c in (summary.get("checks") or []) if not c.get("ok")],
    }
    for tier in summary.get("tiers") or []:
        telemetry = tier.get("telemetry") or {}
        leader = telemetry.get("leader") or {}
        conv = telemetry.get("convergence") or {}
        group_commit = telemetry.get("group_commit") or {}
        gc_deltas = group_commit.get("deltas") or {}
        writes = tier.get("writes") or {}
        lat = writes.get("latency_ms") or {}
        readers = tier.get("readers") or {}
        workload = tier.get("workload") or {}
        out["tiers"].append(
            {
                "tier": tier.get("threads"),
                "status": tier.get("status"),
                "checks_passed": tier.get("checks_passed"),
                "checks_total": tier.get("checks_total"),
                "processes": tier.get("processes"),
                "writers_per_process": tier.get("writers_per_process"),
                "readers_per_process": tier.get("readers_per_process"),
                "wall_ms": workload.get("wall_ms"),
                "throughput_events_per_s": workload.get("throughput_events_per_s"),
                "write_latency_ms": {
                    "method": lat.get("method"),
                    "sample_count": lat.get("sample_count"),
                    "min": lat.get("min_ms"),
                    "p50": lat.get("p50_ms"),
                    "p95": lat.get("p95_ms"),
                    "p99": lat.get("p99_ms"),
                    "max": lat.get("max_ms"),
                    "mean": lat.get("mean_ms"),
                },
                "writes": {
                    "ok": writes.get("ok"),
                    "total": writes.get("total"),
                    "failed": writes.get("failed"),
                    "unknown": writes.get("unknown"),
                    "attempts": writes.get("attempts"),
                    "retries": writes.get("retries"),
                    "max_attempts": writes.get("max_attempts"),
                },
                "readers": {
                    "observations": readers.get("observations"),
                    "ok": readers.get("ok"),
                    "failed": readers.get("failed"),
                    "unknown": readers.get("unknown"),
                    "count_monotonic": readers.get("count_monotonic"),
                    "sum_monotonic_asserted": False,
                },
                "leader": {
                    "before_node": leader.get("before_node"),
                    "after_node": leader.get("after_node"),
                    "before_term": (leader.get("before") or {}).get("term"),
                    "after_term": (leader.get("after") or {}).get("term"),
                },
                "convergence": {
                    "common_commit": conv.get("common_commit"),
                    "common_applied": conv.get("common_applied"),
                    "apply_lag_by_node": conv.get("apply_lag_by_node"),
                    "converged": conv.get("converged"),
                },
                "group_commit": {
                    "approx_batch_size": group_commit.get("approx_batch_size"),
                    "leader_delta_sql_write_total": gc_deltas.get("sql_write_total"),
                    "leader_delta_wal_fsync_total": gc_deltas.get("wal_fsync_total"),
                },
                "resources": {
                    nid: {
                        "before": (node.get("resources") or {}).get("before"),
                        "after": (node.get("resources") or {}).get("after"),
                        "peak_during": (node.get("resources") or {}).get("peak_during"),
                    }
                    for nid, node in (telemetry.get("nodes") or {}).items()
                },
                "telemetry": {
                    "during_samples": (telemetry.get("sampling") or {}).get("during_sample_count"),
                    "missing_metrics": telemetry.get("missing_metrics"),
                },
                "cleanup": {
                    "nodes_stopped": (tier.get("cleanup") or {}).get("nodes_stopped"),
                    "ports_closed": (tier.get("cleanup") or {}).get("ports_closed"),
                    "runtime_ok": (tier.get("cleanup") or {}).get("runtime_ok"),
                    "leftover_processes": (tier.get("cleanup") or {}).get("leftover_processes"),
                },
                "failures": [failure.get("name") for failure in (tier.get("failures") or [])],
            }
        )
    cleanup = summary.get("cleanup") or {}
    out["cleanup"] = {
        "temp_root": cleanup.get("temp_root"),
        "temp_root_removed": cleanup.get("temp_root_removed"),
        "temp_root_kept": cleanup.get("runtime_kept"),
        "ok": cleanup.get("ok"),
    }
    return out


def print_human_summary(summary):
    print(f"[scale] run dir: {summary['run_dir']}")
    print(
        f"[scale] overall: {'PASS' if summary['pass'] else 'FAIL'} "
        f"(tiers {sum(1 for t in summary.get('tiers', []) if t.get('status') == 'PASS')}/{len(summary.get('tiers', []))}, "
        f"top-level checks {summary.get('checks_passed')}/{summary.get('checks_total')})"
    )
    header = [
        "Tier", "Procs", "W/R per proc", "Wall(ms)", "Events/s", "p50(ms)", "p95(ms)", "p99(ms)",
        "Writes ok/total", "Retries", "Read obs", "Leader/Term", "Δwrite/Δfsync (batch)", "Status",
    ]
    rows = []
    for tier in summary.get("tiers") or []:
        workload = tier.get("workload") or {}
        writes = tier.get("writes") or {}
        lat = _tier_lat(tier)
        readers = tier.get("readers") or {}
        telemetry = tier.get("telemetry") or {}
        group_commit = telemetry.get("group_commit") or {}
        gc_deltas = group_commit.get("deltas") or {}
        rows.append(
            [
                str(tier.get("threads")),
                str(tier.get("processes")),
                f"{tier.get('writers_per_process')}W/{tier.get('readers_per_process')}R",
                fmt(workload.get("wall_ms")),
                fmt(workload.get("throughput_events_per_s")),
                fmt(lat.get("p50_ms")),
                fmt(lat.get("p95_ms")),
                fmt(lat.get("p99_ms")),
                f"{fmt(writes.get('ok'))}/{fmt(writes.get('total'))}",
                fmt(writes.get("retries")),
                fmt(readers.get("observations")),
                f"{fmt(telemetry.get('leader', {}).get('before_node'))}/{fmt(telemetry.get('term_before'))}→{fmt(telemetry.get('leader', {}).get('after_node'))}/{fmt(telemetry.get('term_after'))}",
                f"{fmt(gc_deltas.get('sql_write_total'))}/{fmt(gc_deltas.get('wal_fsync_total'))} ({fmt(group_commit.get('approx_batch_size'))})",
                tier.get("status"),
            ]
        )
    widths = [max(len(str(header[i])), max((len(row[i]) for row in rows), default=0)) for i in range(len(header))]
    print("  ".join(str(header[i]).ljust(widths[i]) for i in range(len(header))))
    for row in rows:
        print("  ".join(str(row[i]).ljust(widths[i]) for i in range(len(row))))
    for tier in summary.get("tiers") or []:
        for failure in tier.get("failures") or []:
            print(f"[scale] tier {tier.get('threads')} FAILED {failure.get('name')}: {failure.get('detail')}")
    for check in summary.get("checks") or []:
        if not check.get("ok"):
            print(f"[scale] FAILED top-level {check.get('name')}: {check.get('detail')}")
    print(f"[scale] report: {Path(summary['run_dir']) / 'scale_report.md'}")
    print(f"[scale] summary: {Path(summary['run_dir']) / 'scale_summary.json'}")


# ── Model ledger integrity check (top-level) ────────────────────────────────
def check_ledger_matches_plan(model_info, top_checks):
    plan_rows = model_info["plan_rows"]
    ledger = model_info["expected"]
    errors = []
    totals = ledger["totals"]
    amounts = [row[4] for row in plan_rows.values()]
    computed = {
        "count": len(plan_rows),
        "gross_amount": sum(value for value in amounts if value > 0),
        "refund_amount": sum(value for value in amounts if value < 0),
        "event_id_sum": sum(row[0] for row in plan_rows.values()),
        "order_id_sum": sum(row[1] for row in plan_rows.values()),
    }
    computed["net_amount"] = computed["gross_amount"] + computed["refund_amount"]
    for key, value in computed.items():
        if totals.get(key) != value:
            errors.append(f"totals.{key}: ledger={totals.get(key)!r} computed={value!r}")
    for group_name, group_index in (("by_kind", 2), ("by_channel", 3)):
        observed = {}
        for row in plan_rows.values():
            key = str(row[group_index])
            entry = observed.setdefault(key, {"count": 0, "amount": 0})
            entry["count"] += 1
            entry["amount"] += row[4]
        expected_group = ledger.get(group_name) or {}
        if set(expected_group) != set(observed):
            errors.append(f"{group_name}: ledger keys {sorted(expected_group)} != computed keys {sorted(observed)}")
        for key in sorted(set(expected_group) & set(observed)):
            for field in ("count", "amount"):
                if expected_group[key].get(field) != observed[key][field]:
                    errors.append(
                        f"{group_name}.{key}.{field}: ledger={expected_group[key].get(field)!r} computed={observed[key][field]!r}"
                    )
    s.add_check(
        top_checks,
        "model.ledger_matches_plan",
        not errors,
        detail=f"recomputed from plan.csv: {computed}" if not errors else "; ".join(errors)[:600],
    )


# ── CLI ─────────────────────────────────────────────────────────────────────
def build_parser():
    parser = argparse.ArgumentParser(
        description=(
            "Formal e-commerce concurrency ladder (Step 4) + server telemetry / derived "
            "concurrency indicators (Step 5). Small functional run, not a capacity benchmark."
        )
    )
    parser.add_argument(
        "--tiers",
        default="8,32,64",
        help="comma-separated positive total thread counts (default: 8,32,64)",
    )
    parser.add_argument("--seed", type=int, default=DEFAULT_SEED, help="order model seed (default: 20261226)")
    parser.add_argument(
        "--out-root",
        default=None,
        help="evidence root directory (default: <repo>/artifacts/ecommerce-showcase)",
    )
    parser.add_argument("--keep", action="store_true", help="keep per-tier runtime data directories under /tmp")
    parser.add_argument(
        "--timeout",
        type=float,
        default=DEFAULT_TIMEOUT_SECONDS,
        help="per-tier workload timeout in seconds (default: 180)",
    )
    parser.add_argument("--op-delay-ms", type=int, default=DEFAULT_OP_DELAY_MS, help="client op delay in ms (default: 10)")
    parser.add_argument(
        "--sample-interval-ms",
        type=float,
        default=DEFAULT_SAMPLE_INTERVAL_MS,
        help="telemetry sampling interval during the workload in ms (default: 50)",
    )
    parser.add_argument(
        "--ci",
        action="store_true",
        help="print exactly one compact JSON summary object on stdout (human progress/report on stderr/files)",
    )
    return parser


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        tiers = parse_tiers(args.tiers)
        if not (args.timeout > 0) or not math.isfinite(args.timeout):
            raise ValueError("--timeout must be a positive finite number of seconds")
        if args.op_delay_ms < 0:
            raise ValueError("--op-delay-ms must be >= 0")
        if not (args.sample_interval_ms > 0) or not math.isfinite(args.sample_interval_ms):
            raise ValueError("--sample-interval-ms must be a positive finite number")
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
        "seed": args.seed,
        "timeout": args.timeout,
        "op_delay_ms": args.op_delay_ms,
        "sample_interval_ms": args.sample_interval_ms,
        "keep": bool(args.keep),
        "ci": bool(args.ci),
        "out_root": str(out_root),
        "client_op_timeout_ms": CLIENT_OP_TIMEOUT_MS,
        "profile": PROFILE,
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
        "tiers": [],
        "cleanup": {},
        "note": (
            "Small functional telemetry run (220 events by default), single WSL2 host, "
            "short load, no fault injection. Not a capacity benchmark."
        ),
    }

    emit(args, f"[scale] run dir: {run_dir}")
    emit(args, f"[scale] generating deterministic order model (seed={args.seed}, profile={PROFILE}) ...")
    model_info = s.prepare_model(args, run_dir, top_checks)
    if model_info is not None:
        check_ledger_matches_plan(model_info, top_checks)
        summary["model"] = {
            "profile": model_info["profile"],
            "seed": model_info["seed"],
            "row_count": model_info["row_count"],
            "plan_path": model_info["plan_path"],
            "ledger_path": model_info["ledger_path"],
            "plan_sha256": model_info["plan_sha256"],
            "ledger_sha256": model_info["ledger_sha256"],
            "totals": model_info["expected"]["totals"],
            "by_kind": model_info["expected"]["by_kind"],
            "by_channel": model_info["expected"]["by_channel"],
            "generation": model_info.get("generation"),
        }
    else:
        emit(args, "[scale] model generation/validation failed; skipping tiers")

    temp_root = Path(tempfile.mkdtemp(prefix="ecommerce-showcase-scale-"))
    summary["temp_root"] = str(temp_root)
    tier_results = []
    cleanup_root = {"ok": False, "temp_root": str(temp_root), "temp_root_removed": False}

    def refresh_overall():
        summary["tiers"] = tier_results
        summary["checks_passed"] = sum(1 for check in top_checks if check.get("ok"))
        summary["checks_total"] = len(top_checks)
        summary["pass"] = bool(
            model_info is not None
            and tier_results
            and all(tier.get("status") == "PASS" for tier in tier_results)
            and all(check.get("ok") for check in top_checks)
        )

    try:
        if model_info is not None:
            for threads in tiers:
                cfg = tier_config(threads, len(model_info["plan_rows"]))
                emit(
                    args,
                    f"[scale] tier {threads}: processes={cfg['processes']} "
                    f"writers={cfg['writers_total']} readers={cfg['readers_total']} — starting",
                )
                tier_result = run_tier(cfg, args, run_dir, temp_root, model_info)
                tier_results.append(tier_result)
                refresh_overall()
                s.write_json(run_dir / "scale_summary.json", summary)
                emit(
                    args,
                    f"[scale] tier {threads}: {tier_result.get('status')} "
                    f"({tier_result.get('checks_passed')}/{tier_result.get('checks_total')} checks, "
                    f"wall {fmt((tier_result.get('workload') or {}).get('wall_ms'))} ms)",
                )
                for failure in tier_result.get("failures") or []:
                    emit(args, f"[scale] tier {threads} FAILED {failure.get('name')}: {failure.get('detail')}")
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
    s.write_json(run_dir / "scale_summary.json", summary)
    s.write_text(run_dir / "scale_report.md", build_report(summary))

    if args.ci:
        print(json.dumps(compact_summary(summary), ensure_ascii=False, separators=(",", ":")))
    else:
        print_human_summary(summary)
    return 0 if summary["pass"] else 1


if __name__ == "__main__":
    sys.exit(main())
