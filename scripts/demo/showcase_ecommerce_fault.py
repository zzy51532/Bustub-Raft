#!/usr/bin/env python3
"""Act 3/6 e-commerce showcase: concurrent leader kill, retry/dedup and refund/replay verification.

Python 3 standard library only.  One command runs a clean, reproducible fault scenario:

  1. Generate the deterministic smoke order plan (220 events, 20 interleaved refunds)
     and shard it across 8 client processes.
  2. Start a fresh 3-node local ``bustub-replica`` cluster (dynamic loopback ports,
     fresh /tmp data dirs), create ``order_events`` once, wait for convergence and
     capture the "before" telemetry snapshot.
  3. Launch 64 client threads as 8 ``chaos-client`` processes x (6 writers + 2 readers),
     staggered slightly so the small listen backlog is not flooded.  Each process also
     passes ``--sql-replay N`` (default 20) so its first N successful writes are re-sent
     after the workload with the original (client_id, request_id, sql).
  4. Poll the clients' incremental ``history.jsonl`` every 10 ms.  Once all 8 processes
     have acknowledged at least one write and >= --fault-at-progress (default 64) writes
     are acknowledged while work remains, SIGKILL (kill -9) the current leader.
  5. Wait until exactly one of the two survivors is the new leader with a higher term
     (the clients keep retrying with their original request identity), then wait for all
     clients to exit 0 within --timeout.
  6. Restart the killed node from its existing data/log dirs and ports; wait for
     /readyz and for all three nodes to converge with raft_apply_lag = 0.
  7. Verify with the real ``bustub-sql-client``: the full table equals the plan row by
     row, COUNT/SUM(event_id)/SUM(order_id) and the signed refund sum match the expected
     ledger, per-kind/per-channel aggregates match, and the same-request replays left the
     database unchanged.  Also verify all client summaries/histories, every reader
     observation (COUNT non-decreasing on ok observations; SUM is NOT asserted monotonic)
     and the convergence / cleanup invariants.

Evidence is written under ``<out-root>/fault_<YYYYmmdd_HHMMSS>/``: ``fault_summary.json``,
``fault_report.md``, ``model/`` and per-attempt ``attempt_<n>/`` with raw node logs,
client history/reads/summary/verification, SQL logs and ``metrics/`` snapshots +
timeline.  Exit code is 0 iff the final attempt and every top-level check pass.
``--ci`` prints exactly one compact JSON line on stdout.  Not a capacity benchmark.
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
import signal
import subprocess
import sys
import tempfile
import threading
import time
import traceback
from collections import Counter
from datetime import datetime
from pathlib import Path

sys.dont_write_bytecode = True

SCRIPT_PATH = Path(__file__).resolve()
ROOT = SCRIPT_PATH.parents[2]
SMOKE_PATH = SCRIPT_PATH.with_name("ecommerce_startup_smoke.py")
DEFAULT_OUT_ROOT = ROOT / "artifacts" / "ecommerce-showcase"

SCHEMA = "ecommerce-fault-showcase/1"
PROFILE = "smoke"
DEFAULT_SEED = 20261226
DEFAULT_OP_DELAY_MS = 250
DEFAULT_FAULT_AT_PROGRESS = 64
DEFAULT_SQL_REPLAY = 20
DEFAULT_CLIENT_TIMEOUT_MS = 25000
DEFAULT_TIMEOUT_SECONDS = 180.0
DEFAULT_MAX_ATTEMPTS = 3
DEFAULT_PROCESSES = 8
DEFAULT_WRITERS = 6
DEFAULT_READERS = 2
DEFAULT_LAUNCH_STAGGER_MS = 25.0
DEFAULT_SAMPLE_INTERVAL_MS = 100.0
POLL_INTERVAL_SECONDS = 0.010
ELECTION_TIMEOUT_SECONDS = 30.0
CATCHUP_TIMEOUT_SECONDS = 45.0
MAX_TIMELINE_SAMPLES = 4000
READER_FIELDS = (
    "reader_observations",
    "reader_ok",
    "reader_failed",
    "reader_unknown",
    "reader_retries",
    "reader_max_attempts",
    "reader_final_count_ok",
    "reader_final_sum_ok",
)
DELTA_METRICS = (
    "commit_index",
    "last_applied",
    "log_last_index",
    "write_total",
    "select_total",
    "error_total",
    "wal_fsync_total",
    "appends_total",
    "leader_read_index_total",
    "leader_changes_total",
    "elections_total",
)
PROM_LINE_RE = re.compile(r"^([a-zA-Z_:][a-zA-Z0-9_:]*)(?:\{([^}]*)\})?\s+(\S+)(?:\s+\S+)?$")


class RetryAttempt(Exception):
    """The attempt is abandoned without fault injection (workload finished too early)."""


def _load_smoke_module():
    spec = importlib.util.spec_from_file_location("ecommerce_startup_smoke", SMOKE_PATH)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"cannot load helper module {SMOKE_PATH}")
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


s = _load_smoke_module()


# ── Small utilities ─────────────────────────────────────────────────────────
def now_iso():
    return datetime.now().astimezone().isoformat(timespec="milliseconds")


def fmt_val(value):
    if value is None:
        return "n/a"
    if isinstance(value, bool):
        return "是" if value else "否"
    return str(value)


def resolve_out_root(raw):
    if raw is None:
        return DEFAULT_OUT_ROOT.resolve()
    path = Path(raw).expanduser()
    if not path.is_absolute():
        path = Path.cwd() / path
    return path.resolve()


def make_run_dir(out_root):
    out_root.mkdir(parents=True, exist_ok=True)
    stamp = datetime.now().astimezone().strftime("%Y%m%d_%H%M%S")
    candidate = out_root / f"fault_{stamp}"
    suffix = 1
    while True:
        try:
            candidate.mkdir(parents=False, exist_ok=False)
            return candidate, stamp
        except FileExistsError:
            suffix += 1
            candidate = out_root / f"fault_{stamp}_{suffix}"


def find_marked_pids(marker, tokens=("chaos-client",)):
    """PIDs whose /proc cmdline contains ``marker`` and every token."""
    marker_bytes = str(marker).encode("utf-8")
    token_bytes = [str(token).encode("utf-8") for token in tokens]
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


# ── /metrics parsing and snapshots ──────────────────────────────────────────
def parse_prometheus(text):
    """Aggregate sample lines by metric name (sum across label sets)."""
    sums = {}
    for raw_line in (text or "").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        match = PROM_LINE_RE.match(line)
        if not match:
            continue
        try:
            number = float(match.group(3))
        except ValueError:
            continue
        if not math.isfinite(number):
            continue
        name = match.group(1)
        sums[name] = sums.get(name, 0.0) + number
    out = {}
    for name, total in sums.items():
        out[name] = int(round(total)) if float(total).is_integer() else round(total, 6)
    return out


def fetch_snapshot(node_id, metrics_port, timeout=0.6):
    """Return (clean snapshot dict, raw metrics text) for one node."""
    response = s.http_get(f"http://127.0.0.1:{metrics_port}/metrics", timeout=timeout)
    values = parse_prometheus(response["body"]) if response["status"] == 200 else {}
    snap = {
        "node": node_id,
        "metrics_port": metrics_port,
        "http_status": response["status"],
        "error": response["error"],
        "role_numeric": values.get("raft_role"),
        "leader_id": values.get("raft_leader_id"),
        "term": values.get("raft_term"),
        "commit_index": values.get("raft_commit_index"),
        "last_applied": values.get("raft_last_applied"),
        "apply_lag": values.get("raft_apply_lag"),
        "log_last_index": values.get("raft_log_last_index"),
        "snapshot_index": values.get("raft_snapshot_index"),
        "write_total": values.get("sql_write_total"),
        "select_total": values.get("sql_select_total"),
        "error_total": values.get("sql_error_total"),
        "fence_total": values.get("sql_fence_total"),
        "fenced": values.get("sql_fenced"),
        "follower_read_total": values.get("sql_follower_read_total"),
        "leader_read_index_total": values.get("sql_leader_read_index_total"),
        "wal_fsync_total": values.get("wal_fsync_total"),
        "appends_total": values.get("raft_appends_total"),
        "elections_total": values.get("raft_elections_total"),
        "leader_changes_total": values.get("raft_leader_changes_total"),
        "propose_failures_total": values.get("raft_propose_failures_total"),
        "tcp_connections": values.get("tcp_connections"),
    }
    if snap["role_numeric"] is not None:
        snap["role"] = s.ROLE_NAMES.get(snap["role_numeric"], "UNKNOWN")
    elif response["status"] is None:
        snap["role"] = "UNREACHABLE"
    else:
        snap["role"] = "MISSING"
    return snap, response["body"] or ""


def detect_leader(snaps):
    """All three snapshots must agree on exactly one LEADER (used before the fault and after recovery)."""
    if len(snaps) != 3 or any(snap is None for snap in snaps):
        return None
    leaders = [snap["node"] for snap in snaps if snap.get("role_numeric") == 2]
    if len(leaders) != 1:
        return None
    leader = leaders[0]
    if all(snap.get("leader_id") == leader for snap in snaps):
        return leader
    return None


def leader_among_reachable(snaps):
    reachable = [snap for snap in snaps if snap.get("http_status") == 200]
    leaders = [snap["node"] for snap in reachable if snap.get("role_numeric") == 2]
    if len(leaders) != 1:
        return None
    leader = leaders[0]
    if all(snap.get("leader_id") == leader for snap in reachable):
        return leader
    return None


def save_cluster_snapshot(mports, metrics_dir, tag):
    metrics_dir = Path(metrics_dir)
    metrics_dir.mkdir(parents=True, exist_ok=True)
    nodes = {}
    for node_id, mport in enumerate(mports):
        snap, raw = fetch_snapshot(node_id, mport)
        s.write_text(metrics_dir / f"{tag}_node_{node_id}.txt", raw)
        nodes[str(node_id)] = snap
    record = {
        "tag": tag,
        "captured_at": now_iso(),
        "nodes": nodes,
        "leader_node": detect_leader(list(nodes.values())),
        "leader_among_reachable": leader_among_reachable(list(nodes.values())),
    }
    s.write_json(metrics_dir / f"{tag}.json", record)
    return record


def fetch_readyz(mports):
    out = {}
    for node_id, mport in enumerate(mports):
        response = s.http_get(f"http://127.0.0.1:{mport}/readyz", timeout=1.0)
        out[str(node_id)] = {
            "http_status": response["status"],
            "body": s.clip((response["body"] or "").strip(), 120),
            "error": response["error"],
        }
    return out


def read_proc_resources(pid):
    out = {"pid": pid, "threads": None, "vm_rss_kb": None, "fd_count": None, "error": None}
    try:
        text = Path(f"/proc/{pid}/status").read_text(encoding="utf-8", errors="replace")
        for line in text.splitlines():
            if line.startswith("Threads:"):
                out["threads"] = int(line.split()[1])
            elif line.startswith("VmRSS:"):
                out["vm_rss_kb"] = int(line.split()[1])
        try:
            out["fd_count"] = len(list(Path(f"/proc/{pid}/fd").iterdir()))
        except OSError:
            pass
    except OSError as exc:
        out["error"] = f"{type(exc).__name__}: {exc}"
    return out


def collect_resources(entries, metrics_dir, tag):
    nodes = {}
    for entry in entries:
        res = read_proc_resources(entry["pid"])
        res["node"] = entry["node"]
        res["alive"] = entry["proc"].poll() is None
        nodes[str(entry["node"])] = res
    s.write_json(Path(metrics_dir) / f"resources_{tag}.json", {"captured_at": now_iso(), "nodes": nodes})
    return nodes


def run_timeline_sampler(metrics_ports, timeline, stop_event, interval_s, load_start, errors):
    keys = (
        "node",
        "http_status",
        "role",
        "role_numeric",
        "leader_id",
        "term",
        "commit_index",
        "last_applied",
        "apply_lag",
        "log_last_index",
        "write_total",
        "select_total",
        "error_total",
    )
    try:
        while not stop_event.is_set():
            t_ms = round((time.monotonic() - load_start) * 1000, 1)
            nodes = []
            for node_id, mport in enumerate(metrics_ports):
                try:
                    snap, _ = fetch_snapshot(node_id, mport, timeout=0.4)
                except Exception as exc:  # pragma: no cover - defensive
                    snap = {"node": node_id, "http_status": None, "role": "UNREACHABLE", "error": str(exc)}
                    errors.append(f"node {node_id}: {type(exc).__name__}: {exc}")
                nodes.append({key: snap.get(key) for key in keys})
            timeline.append({"t_ms": t_ms, "nodes": nodes})
            if len(timeline) >= MAX_TIMELINE_SAMPLES:
                break
            if stop_event.wait(interval_s):
                break
    except Exception as exc:  # pragma: no cover - defensive
        errors.append(f"sampler: {type(exc).__name__}: {exc}")


def summarize_timeline(timeline):
    transitions = []
    previous = object()
    max_lag = None
    for sample in timeline:
        nodes = sample.get("nodes") or []
        leader = None
        leaders = [x["node"] for x in nodes if x.get("role_numeric") == 2]
        reachable = [x for x in nodes if x.get("http_status") == 200]
        if len(leaders) == 1 and reachable and all(x.get("leader_id") == leaders[0] for x in reachable):
            leader = leaders[0]
        if leader != previous:
            transitions.append(
                {
                    "t_ms": sample.get("t_ms"),
                    "leader": leader,
                    "roles": [x.get("role") for x in nodes],
                    "terms": [x.get("term") for x in nodes],
                }
            )
            previous = leader
        for node in nodes:
            lag = node.get("apply_lag")
            if isinstance(lag, (int, float)) and (max_lag is None or lag > max_lag):
                max_lag = lag
    times = [sample.get("t_ms") for sample in timeline if isinstance(sample.get("t_ms"), (int, float))]
    return {
        "sample_count": len(timeline),
        "first_t_ms": times[0] if times else None,
        "last_t_ms": times[-1] if times else None,
        "leader_transitions": transitions,
        "max_apply_lag_observed": max_lag,
    }


# ── Plan / SQL helpers ──────────────────────────────────────────────────────
def read_ordered_plan(path):
    rows = []
    with open(path, "r", encoding="utf-8-sig", newline="") as fh:
        reader = csv.reader(fh)
        header = next(reader, None)
        if header is None or tuple(h.strip() for h in header) != s.PLAN_HEADER:
            raise ValueError(f"{path}: unexpected header {header!r}")
        for record in reader:
            if not record or all(not cell.strip() for cell in record):
                continue
            if len(record) != 5:
                raise ValueError(f"{path}: expected 5 columns, got {len(record)}")
            rows.append(tuple(int(cell.strip()) for cell in record))
    return rows


def plan_insert_sql(row):
    event_id, order_id, order_kind, channel, amount = row
    return f"INSERT INTO order_events VALUES ({event_id}, {order_id}, {order_kind}, {channel}, {amount})"


def compact_sql_record(rec):
    return {
        "label": rec.get("label"),
        "sql": rec.get("sql"),
        "returncode": rec.get("returncode"),
        "timed_out": rec.get("timed_out"),
        "duration_ms": rec.get("duration_ms"),
        "parsed_value": rec.get("parsed_value"),
        "expected": rec.get("expected"),
        "ok": rec.get("ok"),
        "parse_reason": rec.get("parse_reason"),
        "stdout_path": rec.get("stdout_path"),
        "stderr_path": rec.get("stderr_path"),
        "meta_path": rec.get("meta_path"),
    }


def parse_full_rows(rec):
    if not s.sql_output_ok(rec):
        return None, (
            f"sql output not ok: rc={rec.get('returncode')} timed_out={rec.get('timed_out')} "
            f"stdout={s.clip(rec.get('stdout', ''), 240)!r}"
        )
    lines = [line.strip() for line in (rec.get("stdout") or "").splitlines() if line.strip()]
    rows = []
    problems = []
    for index, line in enumerate(lines[:-1]):
        parts = line.split()
        if len(parts) != 5:
            problems.append(f"line {index + 1}: expected 5 columns, got {line!r}")
            continue
        try:
            rows.append(tuple(int(token) for token in parts))
        except ValueError:
            problems.append(f"line {index + 1}: non-integer row {line!r}")
    if problems:
        return None, "; ".join(problems[:5])
    return rows, ""


# ── Client launch / progress ────────────────────────────────────────────────
def launch_clients(attempt_dir, cfg, raft_ports, args, entries, handles):
    launch_errors = []
    ports_csv = ",".join(str(port) for port in raft_ports)
    load_start = time.monotonic()
    for client in range(cfg["processes"]):
        out_dir = attempt_dir / f"client_{client}"
        out_dir.mkdir(parents=True, exist_ok=True)
        stdout_path = attempt_dir / f"client_{client}.stdout.log"
        stderr_path = attempt_dir / f"client_{client}.stderr.log"
        cmd = [
            str(s.CHAOS_CLIENT_BIN),
            "--mode",
            "sql",
            "--sql-workload",
            "orders",
            "--order-plan",
            str(attempt_dir / "shards" / f"shard_{client:02d}.csv"),
            "--ports",
            ports_csv,
            "--writers",
            str(cfg["writers"]),
            "--readers",
            str(cfg["readers"]),
            "--op-delay-ms",
            str(args.op_delay_ms),
            "--timeout-ms",
            str(args.client_timeout_ms),
            "--out-dir",
            str(out_dir),
        ]
        if args.sql_replay > 0:
            cmd += ["--sql-replay", str(args.sql_replay)]
        try:
            stdout_handle = open(stdout_path, "wb")
            stderr_handle = open(stderr_path, "wb")
        except Exception as exc:
            launch_errors.append({"client": client, "error": f"{type(exc).__name__}: {exc}"})
            continue
        handles.append((stdout_handle, stderr_handle))
        try:
            start = time.monotonic()
            proc = subprocess.Popen(
                cmd,
                cwd=str(ROOT),
                stdin=subprocess.DEVNULL,
                stdout=stdout_handle,
                stderr=stderr_handle,
                close_fds=True,
            )
        except Exception as exc:
            launch_errors.append({"client": client, "error": f"{type(exc).__name__}: {exc}"})
            continue
        entries.append(
            {
                "client": client,
                "pid": proc.pid,
                "proc": proc,
                "command": cmd,
                "stdout_path": str(stdout_path),
                "stderr_path": str(stderr_path),
                "out_dir": str(out_dir),
                "start_mono": start,
                "end_mono": None,
                "returncode": None,
                "term_sent": False,
                "kill_sent": False,
            }
        )
        if client < cfg["processes"] - 1 and args.launch_stagger_ms > 0:
            time.sleep(args.launch_stagger_ms / 1000.0)
    return entries, launch_errors, load_start


def update_client_exits(entries):
    """Poll client processes once; return how many are still running."""
    now = time.monotonic()
    for entry in entries:
        if entry.get("end_mono") is None:
            rc = entry["proc"].poll()
            if rc is not None:
                entry["end_mono"] = now
                entry["returncode"] = rc
    return sum(1 for entry in entries if entry.get("end_mono") is None)


def await_client_exit(client_entries, deadline):
    """Wait for clients that are finishing normally (bounded); return the last exit monotonic time."""
    while update_client_exits(client_entries) > 0 and time.monotonic() < deadline:
        time.sleep(0.005)
    end_values = [entry.get("end_mono") for entry in client_entries if entry.get("end_mono") is not None]
    if client_entries and len(end_values) == len(client_entries):
        return max(end_values)
    return time.monotonic()


def read_ok_progress(progress, history_paths):
    """Count acknowledged write lines from the incremental history.jsonl files."""
    for client, path in history_paths.items():
        try:
            count = 0
            with open(path, "r", encoding="utf-8", errors="replace") as fh:
                for line in fh:
                    text = line.strip()
                    if not text:
                        continue
                    try:
                        rec = json.loads(text)
                    except json.JSONDecodeError:
                        continue
                    if rec.get("kind") == "write" and rec.get("status") == "ok":
                        count += 1
            if count >= progress.get(client, 0):
                progress[client] = count
        except OSError:
            pass
    return sum(progress.values()), dict(progress)


def wait_for_new_leader(mports, old_leader, old_term, timeout_seconds, client_entries):
    """Wait for exactly one survivor LEADER with a higher term and a consistent leader_id."""
    started = time.monotonic()
    deadline = started + float(timeout_seconds)
    observations = []
    probes = 0
    last = {
        "leader": None,
        "term": None,
        "survivor_roles": None,
        "survivor_terms": None,
        "survivor_leader_ids": None,
        "old_leader_http_status": None,
        "probes": 0,
        "elapsed_ms": None,
        "detected_mono": None,
        "observations": observations,
    }
    while True:
        probes += 1
        update_client_exits(client_entries or [])
        snaps = [fetch_snapshot(node_id, mport, timeout=0.5)[0] for node_id, mport in enumerate(mports)]
        survivors = [snap for snap in snaps if snap["node"] != old_leader]
        roles = [snap.get("role_numeric") for snap in survivors]
        terms = [snap.get("term") for snap in survivors]
        leader_ids = [snap.get("leader_id") for snap in survivors]
        leader_nodes = [snap["node"] for snap in survivors if snap.get("role_numeric") == 2]
        terms_valid = len(terms) == 2 and all(isinstance(term, int) for term in terms) and len(set(terms)) == 1
        leader_ids_ok = (
            len(leader_nodes) == 1
            and all(leader_ids[index] == leader_nodes[0] for index in range(len(survivors)))
        )
        ok = (
            len(survivors) == 2
            and roles.count(2) == 1
            and roles.count(0) == 1
            and terms_valid
            and terms[0] > int(old_term or 0)
            and leader_ids_ok
            and snaps[old_leader].get("http_status") != 200
        )
        if len(observations) < 120:
            observations.append(
                {
                    "t_ms": round((time.monotonic() - started) * 1000, 1),
                    "survivor_roles": roles,
                    "survivor_terms": terms,
                    "survivor_leader_ids": leader_ids,
                    "old_leader_http_status": snaps[old_leader].get("http_status"),
                }
            )
        last.update(
            {
                "leader": leader_nodes[0] if ok else None,
                "term": terms[0] if terms_valid else None,
                "survivor_roles": roles,
                "survivor_terms": terms,
                "survivor_leader_ids": leader_ids,
                "old_leader_http_status": snaps[old_leader].get("http_status"),
                "probes": probes,
                "elapsed_ms": round((time.monotonic() - started) * 1000, 2),
            }
        )
        if ok:
            last["detected_mono"] = time.monotonic()
            last["detected_at"] = now_iso()
            last["elapsed_ms"] = round((last["detected_mono"] - started) * 1000, 2)
            return True, last
        if time.monotonic() >= deadline:
            return False, last
        time.sleep(0.015)


# ── Validation: database ────────────────────────────────────────────────────
def validate_database(attempt_dir, raft_ports, ledger, plan_rows, refunds, checks):
    sql_dir = attempt_dir / "sql"
    totals = ledger["totals"]
    by_kind = ledger["by_kind"]
    by_channel = ledger["by_channel"]
    specs = [
        ("count", "SELECT COUNT(*) FROM order_events;", totals["count"], "totals.count"),
        ("sum_amount", "SELECT SUM(amount) FROM order_events;", totals["net_amount"], "totals.net_amount"),
        ("sum_event_id", "SELECT SUM(event_id) FROM order_events;", totals["event_id_sum"], "totals.event_id_sum"),
        ("sum_order_id", "SELECT SUM(order_id) FROM order_events;", totals["order_id_sum"], "totals.order_id_sum"),
    ]
    for kind in sorted(by_kind, key=lambda key: int(key)):
        entry = by_kind[kind]
        specs.append(
            (
                f"kind_{kind}_count",
                f"SELECT COUNT(*) FROM order_events WHERE order_kind={int(kind)};",
                entry["count"],
                f"by_kind.{kind}.count",
            )
        )
        specs.append(
            (
                f"kind_{kind}_amount",
                f"SELECT SUM(amount) FROM order_events WHERE order_kind={int(kind)};",
                entry["amount"],
                f"by_kind.{kind}.amount",
            )
        )
    for channel in sorted(by_channel, key=lambda key: int(key)):
        entry = by_channel[channel]
        specs.append(
            (
                f"channel_{channel}_count",
                f"SELECT COUNT(*) FROM order_events WHERE channel={int(channel)};",
                entry["count"],
                f"by_channel.{channel}.count",
            )
        )
        specs.append(
            (
                f"channel_{channel}_amount",
                f"SELECT SUM(amount) FROM order_events WHERE channel={int(channel)};",
                entry["amount"],
                f"by_channel.{channel}.amount",
            )
        )
    expected_refund_count = len(refunds)
    expected_refund_sum = sum(row[4] for row in refunds)
    specs.append(
        (
            "refund_negative_count",
            "SELECT COUNT(*) FROM order_events WHERE amount < 0;",
            expected_refund_count,
            "plan.refund_count",
        )
    )
    specs.append(
        (
            "refund_negative_sum",
            "SELECT SUM(amount) FROM order_events WHERE amount < 0;",
            expected_refund_sum,
            "plan.refund_amount (signed)",
        )
    )

    queries = []
    parsed = {}
    numbered = {}
    for index, (label, sql, expected, ledger_field) in enumerate(specs, start=1):
        slug = f"{index:02d}_{label}"
        rec = s.execute_sql(raft_ports, sql, slug, sql_dir)
        valid, value, reason = s.sql_numeric_result(rec)
        ok = bool(valid and value == expected and s.sql_output_ok(rec))
        rec.update(
            {
                "label_name": label,
                "expected": expected,
                "ledger_field": ledger_field,
                "parsed_value": value if valid else None,
                "parse_valid": valid,
                "parse_reason": reason,
                "ok": ok,
            }
        )
        parsed[label] = value if valid else None
        numbered[label] = index
        queries.append(compact_sql_record(rec))
        s.add_check(
            checks,
            f"db.{label}",
            ok,
            detail=(
                f"sql={sql!r}; rc={rec.get('returncode')} timed_out={rec.get('timed_out')} "
                f"parsed={value if valid else None!r} expected={expected!r} {reason}"
            ),
            expected=expected,
            actual=value if valid else None,
        )

    full_sql = "SELECT event_id, order_id, order_kind, channel, amount FROM order_events ORDER BY event_id;"
    full_rec = s.execute_sql(raft_ports, full_sql, f"{len(specs) + 1:02d}_full_rows", sql_dir)
    full_rows, full_error = parse_full_rows(full_rec)
    expected_rows = [plan_rows[event_id] for event_id in sorted(plan_rows)]
    full_ok = False
    duplicates = []
    missing_examples = []
    unexpected_examples = []
    mismatch_examples = []
    if full_rows is not None:
        counts = Counter(row[0] for row in full_rows)
        duplicates = sorted(event_id for event_id, count in counts.items() if count > 1)
        expected_set = set(expected_rows)
        actual_set = set(full_rows)
        missing_examples = [list(row) for row in sorted(expected_set - actual_set)][:10]
        unexpected_examples = [list(row) for row in sorted(actual_set - expected_set)][:10]
        if full_rows != expected_rows:
            for index, (expected_row, actual_row) in enumerate(zip(expected_rows, full_rows)):
                if expected_row != actual_row:
                    mismatch_examples.append(
                        {"row_index": index, "expected": list(expected_row), "actual": list(actual_row)}
                    )
                    if len(mismatch_examples) >= 10:
                        break
        full_ok = full_rows == expected_rows and not duplicates
    full_detail = (
        f"sql={full_sql!r}; rc={full_rec.get('returncode')} timed_out={full_rec.get('timed_out')}; "
        f"rows={len(full_rows) if full_rows is not None else None} expected_rows={len(expected_rows)}; "
        f"duplicate_event_ids={duplicates[:5]}; missing={len(missing_examples)} unexpected={len(unexpected_examples)} "
        f"mismatch_examples={len(mismatch_examples)}; parse_error={s.clip(full_error, 200) or ''}"
    )
    s.add_check(
        checks,
        "db.full_rows_match_plan",
        full_ok,
        detail=full_detail,
        expected=len(expected_rows),
        actual=len(full_rows) if full_rows is not None else None,
    )
    full_entry = compact_sql_record(full_rec)
    full_entry.update(
        {
            "label_name": "full_rows",
            "ok": full_ok,
            "rows_returned": len(full_rows) if full_rows is not None else None,
            "expected_rows": len(expected_rows),
            "duplicate_event_ids": duplicates[:10],
            "parse_error": full_error,
        }
    )
    queries.append(full_entry)

    numeric_ok = all(entry["ok"] for entry in queries[:-1])
    all_ok = bool(numeric_ok and full_ok)
    database = {
        "queries": queries,
        "numeric_queries": len(specs),
        "numeric_queries_ok": numeric_ok,
        "all_queries_ok": all_ok,
        "totals": {
            "count": parsed.get("count"),
            "net_amount": parsed.get("sum_amount"),
            "event_id_sum": parsed.get("sum_event_id"),
            "order_id_sum": parsed.get("sum_order_id"),
        },
        "by_kind": {
            str(kind): {
                "count": parsed.get(f"kind_{kind}_count"),
                "amount": parsed.get(f"kind_{kind}_amount"),
            }
            for kind in sorted(by_kind, key=lambda key: int(key))
        },
        "by_channel": {
            str(channel): {
                "count": parsed.get(f"channel_{channel}_count"),
                "amount": parsed.get(f"channel_{channel}_amount"),
            }
            for channel in sorted(by_channel, key=lambda key: int(key))
        },
        "refund": {
            "count_expected": expected_refund_count,
            "count_actual": parsed.get("refund_negative_count"),
            "sum_expected": expected_refund_sum,
            "sum_actual": parsed.get("refund_negative_sum"),
            "ledger_refund_count": ledger.get("refund_count"),
            "ledger_refund_amount": totals.get("refund_amount"),
            "event_ids": [row[0] for row in refunds],
            "all_present_with_expected_amounts": bool(full_ok),
            "note": (
                "refund rows are negative amounts (order_kind=5); the two WHERE amount<0 aggregates "
                "are checked AND the full-table row-by-row comparison proves each refund is present "
                "exactly once with its expected amount."
            ),
        },
        "full_rows": {
            "returned": len(full_rows) if full_rows is not None else None,
            "expected": len(expected_rows),
            "matches_plan": bool(full_rows == expected_rows) if full_rows is not None else False,
            "unique_event_ids": not duplicates if full_rows is not None else False,
            "duplicates": duplicates[:10],
            "missing_examples": missing_examples,
            "unexpected_examples": unexpected_examples,
            "mismatch_examples": mismatch_examples,
            "parse_error": full_error,
            "stdout_path": full_rec.get("stdout_path"),
            "sql": full_sql,
        },
        "expected": {
            "totals": totals,
            "by_kind": by_kind,
            "by_channel": by_channel,
            "refund_count": expected_refund_count,
            "refund_sum": expected_refund_sum,
        },
    }
    s.write_json(attempt_dir / "database_results.json", database)
    return database


# ── Validation: writes / replay / readers ───────────────────────────────────
def load_client_summaries(attempt_dir, processes):
    summaries = []
    errors = []
    for client in range(processes):
        summary, error = s.load_json_file(attempt_dir / f"client_{client}" / "summary.json")
        summaries.append(summary if isinstance(summary, dict) else None)
        if error or not isinstance(summary, dict):
            errors.append({"client": client, "error": error or "summary is not an object"})
    return summaries, errors


def analyze_writes(attempt_dir, client_summaries, shard_rows, plan_rows, cfg, checks, warnings):
    total_events = len(plan_rows)
    expected_ids = set(plan_rows)
    per_process = []
    all_ids = []
    all_ok = total_failed = total_unknown = total_retries = total_ops_with_retries = 0
    max_attempts = 0
    client_ids = []
    retried_ops = []
    terms_of_ok = Counter()
    identity_problems = []
    history_problems = []
    anything_ok = True

    for client in range(cfg["processes"]):
        out_dir = attempt_dir / f"client_{client}"
        summary = client_summaries[client] or {}
        records, errors = s.load_jsonl(out_dir / "history.jsonl")
        expected_rows = shard_rows[client]
        expected_by_id = {row[0]: row for row in expected_rows}
        client_id = summary.get("client_id")
        client_ids.append(client_id)
        by_op = {}
        order_problem = False
        for index, rec in enumerate(records):
            op_id = rec.get("op_id")
            if not isinstance(op_id, int) or op_id in by_op:
                order_problem = True
                continue
            by_op[op_id] = rec
            if op_id != index:
                order_problem = True
        if sorted(by_op) != list(range(len(expected_rows))):
            order_problem = True
        local_identity_ok = not order_problem
        local_history_ok = not errors
        local_ok = local_failed = local_unknown = local_retries = local_ops_with_retries = 0
        local_max_attempts = 0
        for rec in records:
            status = rec.get("status")
            attempts = rec.get("attempts")
            attempts = attempts if isinstance(attempts, int) else 0
            if status == "ok":
                local_ok += 1
            elif status == "failed":
                local_failed += 1
            elif status == "unknown":
                local_unknown += 1
            else:
                local_history_ok = False
            if attempts < 1:
                local_history_ok = False
            local_retries += max(0, attempts - 1)
            local_ops_with_retries += 1 if attempts > 1 else 0
            local_max_attempts = max(local_max_attempts, attempts)
            if rec.get("kind") != "write":
                local_history_ok = False
        for op_id in sorted(by_op):
            rec = by_op[op_id]
            if op_id >= len(expected_rows):
                local_identity_ok = False
                continue
            row = expected_rows[op_id]
            event_id = row[0]
            if rec.get("request_id") != event_id:
                local_identity_ok = False
                identity_problems.append({"client": client, "op_id": op_id, "problem": "request_id != plan event_id"})
            if rec.get("sql") != plan_insert_sql(row):
                local_identity_ok = False
                identity_problems.append({"client": client, "op_id": op_id, "problem": "sql differs from plan INSERT"})
            if rec.get("value") != f"e{event_id}":
                local_identity_ok = False
                identity_problems.append({"client": client, "op_id": op_id, "problem": "value != e<event_id>"})
            if rec.get("client_id") != client_id:
                local_identity_ok = False
                identity_problems.append({"client": client, "op_id": op_id, "problem": "history client_id != summary client_id"})
            all_ids.append(rec.get("request_id"))
            if rec.get("status") == "ok":
                terms_of_ok[str(rec.get("term"))] += 1
            if isinstance(rec.get("attempts"), int) and rec["attempts"] > 1:
                start_ns = rec.get("start_ns")
                end_ns = rec.get("end_ns")
                duration_ms = None
                if isinstance(start_ns, int) and isinstance(end_ns, int):
                    duration_ms = round((end_ns - start_ns) / 1e6, 2)
                retried_ops.append(
                    {
                        "client": client,
                        "request_id": rec.get("request_id"),
                        "attempts": rec["attempts"],
                        "status": rec.get("status"),
                        "node": rec.get("node"),
                        "term": rec.get("term"),
                        "duration_ms": duration_ms,
                    }
                )

        summary_expected = {
            "ops": len(expected_rows),
            "total": len(expected_rows),
            "ok": local_ok,
            "failed": local_failed,
            "unknown": local_unknown,
            "writes_total": len(expected_rows),
            "writes_ok": local_ok,
            "retries": local_retries,
            "ops_with_retries": local_ops_with_retries,
            "max_attempts": local_max_attempts,
            "order_plan_rows": len(expected_rows),
            "mode": "sql",
            "sql_workload": "orders",
        }
        summary_mismatches = {}
        for key, expected_value in summary_expected.items():
            if summary.get(key) != expected_value:
                summary_mismatches[key] = {"actual": summary.get(key), "expected": expected_value}
        summary_ok = not summary_mismatches and bool(client_id)
        if errors:
            history_problems.append({"client": client, "errors": errors[:3]})
        per_process.append(
            {
                "client": client,
                "client_id": client_id,
                "plan_rows": len(expected_rows),
                "history_records": len(records),
                "ok": local_ok,
                "failed": local_failed,
                "unknown": local_unknown,
                "retries": local_retries,
                "ops_with_retries": local_ops_with_retries,
                "max_attempts": local_max_attempts,
                "summary_consistent": summary_ok,
                "summary_mismatches": summary_mismatches,
                "history_file_ok": not errors,
                "identity_ok": local_identity_ok,
                "errors": errors[:3],
            }
        )
        all_ok += local_ok
        total_failed += local_failed
        total_unknown += local_unknown
        total_retries += local_retries
        total_ops_with_retries += local_ops_with_retries
        max_attempts = max(max_attempts, local_max_attempts)
        anything_ok = anything_ok and summary_ok and local_identity_ok and local_history_ok

    id_counts = Counter(all_ids)
    duplicates = sorted(str(event_id) for event_id, count in id_counts.items() if count > 1)
    id_set = {event_id for event_id in all_ids if isinstance(event_id, int)}
    missing_ids = sorted(expected_ids - id_set)
    extra_ids = sorted(id_set - expected_ids)
    ids_ok = not duplicates and not missing_ids and not extra_ids and len(all_ids) == total_events
    unique_client_ids = len({cid for cid in client_ids if cid}) == cfg["processes"] and all(client_ids)
    if not unique_client_ids:
        anything_ok = False
        identity_problems.append({"problem": "client_id values are missing or not unique across processes"})

    s.add_check(
        checks,
        "writes.per_process_accounted",
        anything_ok,
        detail=(
            "each process: history.jsonl has exactly the shard rows (op_id 0..n-1), all status=ok, "
            "summary counters equal raw history, request_id=event_id and SQL/value/client_id match the plan; "
            f"problems={s.clip(json.dumps((identity_problems + history_problems)[:3], ensure_ascii=False), 400) or 'none'}"
        ),
        expected=total_events,
        actual=all_ok,
    )
    s.add_check(
        checks,
        "writes.total_ok_equals_plan",
        all_ok == total_events and total_failed == 0 and total_unknown == 0,
        detail=f"ok={all_ok} failed={total_failed} unknown={total_unknown} expected_ok={total_events}",
        expected=total_events,
        actual=all_ok,
    )
    s.add_check(
        checks,
        "writes.event_ids_equal_plan",
        bool(ids_ok and unique_client_ids),
        detail=(
            f"history_records={len(all_ids)} unique_request_ids={len(id_counts)} expected={total_events}; "
            f"duplicates={duplicates[:5]} missing={missing_ids[:5]} extra={extra_ids[:5]}"
        ),
        expected=total_events,
        actual=len(id_counts),
    )
    if total_retries == 0:
        warnings.append(
            "writes.retries_zero: all 220 writes succeeded on first attempt; the leader was killed but no "
            "client observed a retry - recorded honestly, not hidden"
        )
    if total_failed or total_unknown:
        s.add_check(checks, "writes.no_failed_or_unknown", False, detail=f"failed={total_failed} unknown={total_unknown}")
    writes = {
        "plan_rows": total_events,
        "history_records": sum(item["history_records"] for item in per_process),
        "ok": all_ok,
        "failed": total_failed,
        "unknown": total_unknown,
        "retries": total_retries,
        "ops_with_retries": total_ops_with_retries,
        "max_attempts": max_attempts,
        "unique_request_ids": len(id_counts),
        "event_ids_equal_plan": bool(ids_ok),
        "client_ids_unique": unique_client_ids,
        "all_processes_accounted": bool(anything_ok),
        "terms_of_ok_writes": dict(sorted(terms_of_ok.items(), key=lambda item: int(item[0]) if item[0].lstrip("-").isdigit() else 0)),
        "retried_ops": retried_ops,
        "per_process": per_process,
        "note": (
            "one logical INSERT per plan row; retries and --sql-replay reuse the original "
            "(client_id, request_id, sql) triple, never a new request id with an existing event_id"
        ),
    }
    return writes


def validate_replay(attempt_dir, client_summaries, shard_rows, plan_rows, cfg, args, database, checks):
    per_process = []
    aggregate_requested = aggregate_successes = aggregate_attempts = aggregate_items = 0
    replay_ids = []
    items_ok = True
    summary_ok = True
    problems = []
    for client in range(cfg["processes"]):
        out_dir = attempt_dir / f"client_{client}"
        summary = client_summaries[client] or {}
        verification, v_error = s.load_json_file(out_dir / "verification.json")
        verification = verification if isinstance(verification, dict) else {}
        replay = verification.get("replay") if isinstance(verification.get("replay"), dict) else {}
        items = replay.get("items") if isinstance(replay.get("items"), list) else []
        expected_n = min(int(args.sql_replay), len(shard_rows[client])) if args.sql_replay > 0 else 0
        requested = summary.get("sql_replay_requested")
        successes = summary.get("sql_replay_successes")
        local_ok = True
        local_problems = []
        if requested != expected_n or successes != expected_n:
            local_ok = False
            local_problems.append(f"summary requested={requested} successes={successes} expected={expected_n}")
        if replay.get("requested") != expected_n or replay.get("successes") != expected_n:
            local_ok = False
            local_problems.append(
                f"verification requested={replay.get('requested')} successes={replay.get('successes')} expected={expected_n}"
            )
        if len(items) != expected_n:
            local_ok = False
            local_problems.append(f"verification items={len(items)} expected={expected_n}")
        client_id = summary.get("client_id")
        local_ids = []
        for item in items:
            if not isinstance(item, dict):
                local_ok = False
                local_problems.append("non-object replay item")
                continue
            item_request_id = item.get("request_id")
            local_ids.append(item_request_id)
            replay_ids.append(item_request_id)
            op_id = item.get("op_id")
            if not item.get("success") or item.get("error"):
                local_ok = False
                local_problems.append(f"replay request_id={item_request_id} success={item.get('success')} error={item.get('error')!r}")
            if not isinstance(op_id, int) or not 0 <= op_id < expected_n:
                local_ok = False
                local_problems.append(f"replay op_id={op_id!r} outside first {expected_n} ops")
                continue
            row = shard_rows[client][op_id]
            if item_request_id != row[0]:
                local_ok = False
                local_problems.append(f"op_id={op_id} request_id={item_request_id} expected={row[0]}")
            if item.get("sql") != plan_insert_sql(row):
                local_ok = False
                local_problems.append(f"op_id={op_id} replay sql differs from original INSERT")
            if item.get("client_id") != client_id:
                local_ok = False
                local_problems.append(f"op_id={op_id} replay client_id differs from summary client_id")
            att = item.get("attempts")
            if not isinstance(att, int) or att < 1:
                local_ok = False
                local_problems.append(f"op_id={op_id} replay attempts={att!r}")
        expected_ids = [row[0] for row in shard_rows[client][:expected_n]]
        if local_ids != expected_ids:
            local_ok = False
            local_problems.append("replay request_id sequence is not the first N successful plan writes")
        summary_ok = summary_ok and (requested == expected_n and successes == expected_n)
        items_ok = items_ok and local_ok
        if local_problems:
            problems.append({"client": client, "problems": local_problems[:6]})
        aggregate_requested += replay.get("requested") if isinstance(replay.get("requested"), int) else 0
        aggregate_successes += replay.get("successes") if isinstance(replay.get("successes"), int) else 0
        aggregate_attempts += replay.get("attempts") if isinstance(replay.get("attempts"), int) else 0
        aggregate_items += len(items)
        per_process.append(
            {
                "client": client,
                "expected": expected_n,
                "requested": replay.get("requested"),
                "successes": replay.get("successes"),
                "attempts": replay.get("attempts"),
                "items": len(items),
                "summary_requested": requested,
                "summary_successes": successes,
                "request_ids": local_ids,
                "ok": local_ok,
                "verification_error": v_error,
                "problems": local_problems[:6],
            }
        )

    expected_total = sum(min(int(args.sql_replay), len(rows)) for rows in shard_rows) if args.sql_replay > 0 else 0
    unique_replay_ids = len(set(replay_ids))
    set_ok = (
        unique_replay_ids == len(replay_ids)
        and all(isinstance(event_id, int) and event_id in plan_rows for event_id in replay_ids)
    )
    expected_totals = database.get("expected", {}).get("totals", {})
    observed_totals = database.get("totals", {})
    totals_unchanged = all(observed_totals.get(key) == expected_totals.get(key) for key in ("count", "net_amount", "event_id_sum", "order_id_sum"))
    db_unchanged = bool(totals_unchanged and database.get("full_rows", {}).get("matches_plan") and database.get("all_queries_ok"))
    counts_complete = (
        aggregate_requested == expected_total
        and aggregate_successes == aggregate_requested
        and aggregate_items == aggregate_requested
    )
    counts_ok = summary_ok and items_ok and counts_complete and set_ok
    s.add_check(
        checks,
        "replay.requested_and_succeeded",
        counts_ok,
        detail=(
            f"per process --sql-replay={args.sql_replay} -> expected total={expected_total}; "
            f"requested={aggregate_requested} successes={aggregate_successes} attempts={aggregate_attempts} "
            f"items={aggregate_items} unique_request_ids={unique_replay_ids}; problems={s.clip(json.dumps(problems[:3], ensure_ascii=False), 400) or 'none'}"
        ),
        expected=expected_total,
        actual=aggregate_successes,
    )
    s.add_check(
        checks,
        "replay.db_unchanged",
        bool(db_unchanged and counts_ok),
        detail=(
            f"after {aggregate_successes} same-request replays: db totals={observed_totals} "
            f"expected={expected_totals}; full_rows_match_plan={database.get('full_rows', {}).get('matches_plan')}; "
            f"all_db_queries_ok={database.get('all_queries_ok')}; replay counts complete={counts_complete}"
        ),
        expected=expected_totals,
        actual=observed_totals,
    )
    return {
        "requested_per_process": int(args.sql_replay),
        "processes": cfg["processes"],
        "expected_requested": expected_total,
        "requested": aggregate_requested,
        "successes": aggregate_successes,
        "attempts": aggregate_attempts,
        "items": aggregate_items,
        "unique_request_ids": unique_replay_ids,
        "request_ids_in_plan": set_ok,
        "db_unchanged": db_unchanged,
        "expected_ledger_totals": expected_totals,
        "observed_db_totals": observed_totals,
        "per_process": per_process,
        "note": (
            "each process replays its first N successful writes with the identical "
            "(client_id, request_id, sql); verification.json lists every replay item. "
            "DB 'before' is the expected ledger; the equality of the post-replay DB "
            "with that ledger plus the full-table row comparison proves no row was added or changed."
        ),
    }


def analyze_readers(attempt_dir, client_summaries, cfg, checks, warnings):
    per_process = []
    per_reader = []
    groups = {}
    all_obs = tot_ok = tot_failed = tot_unknown = tot_retries = max_att = 0
    tot_live_ok = tot_final_ok = tot_final_count_ok = tot_final_sum_ok = 0
    parse_ok = True
    consistency_ok = True
    value_issues = []
    non_ok = []
    regressions = []
    count_vals_all = []
    sum_vals_all = []

    for client in range(cfg["processes"]):
        out_dir = attempt_dir / f"client_{client}"
        summary = client_summaries[client] or {}
        path = out_dir / "reads.jsonl"
        if cfg["readers"] == 0 and not path.exists():
            records, errors = [], []
        else:
            records, errors = s.load_jsonl(path)
        if errors:
            parse_ok = False
        ok = failed = unknown = retries = local_max_attempts = 0
        live_ok = final_ok = final_count_ok = final_sum_ok = 0
        for rec in records:
            status = rec.get("status")
            phase = rec.get("phase")
            kind = rec.get("kind")
            attempts = rec.get("attempts") if isinstance(rec.get("attempts"), int) else 0
            if status == "ok":
                ok += 1
            elif status == "failed":
                failed += 1
            elif status == "unknown":
                unknown += 1
            else:
                parse_ok = False
            retries += max(0, attempts - 1)
            local_max_attempts = max(local_max_attempts, attempts)
            if status == "ok":
                if phase == "final":
                    final_ok += 1
                    if kind == "count":
                        final_count_ok += 1
                    elif kind == "sum":
                        final_sum_ok += 1
                elif phase == "live":
                    live_ok += 1
                value = rec.get("value")
                if not isinstance(value, int) or isinstance(value, bool):
                    value_issues.append({"client": client, "reader": rec.get("reader"), "seq": rec.get("seq"), "kind": kind, "value": value})
                elif kind == "count" and value < 0:
                    value_issues.append({"client": client, "reader": rec.get("reader"), "seq": rec.get("seq"), "kind": kind, "value": value})
            else:
                if len(non_ok) < 40:
                    non_ok.append(
                        {
                            "client": client,
                            "reader": rec.get("reader"),
                            "seq": rec.get("seq"),
                            "kind": kind,
                            "phase": phase,
                            "status": status,
                            "attempts": attempts,
                            "error": s.clip(rec.get("error", ""), 120),
                        }
                    )
            groups.setdefault((client, rec.get("reader")), []).append(rec)
        raw_counts = {
            "reader_observations": len(records),
            "reader_ok": ok,
            "reader_failed": failed,
            "reader_unknown": unknown,
            "reader_retries": retries,
            "reader_max_attempts": local_max_attempts,
            "reader_final_count_ok": final_count_ok,
            "reader_final_sum_ok": final_sum_ok,
        }
        mismatches = {
            key: {"summary": summary.get(key), "raw": raw_counts[key]}
            for key in READER_FIELDS
            if summary.get(key) != raw_counts[key]
        }
        if mismatches:
            consistency_ok = False
        per_process.append(
            {
                "client": client,
                "observations": len(records),
                "ok": ok,
                "failed": failed,
                "unknown": unknown,
                "live_ok": live_ok,
                "final_ok": final_ok,
                "retries": retries,
                "max_attempts": local_max_attempts,
                "final_count_ok": final_count_ok,
                "final_sum_ok": final_sum_ok,
                "summary_consistent": not mismatches,
                "summary_mismatches": mismatches,
                "errors": errors[:3],
            }
        )
        all_obs += len(records)
        tot_ok += ok
        tot_failed += failed
        tot_unknown += unknown
        tot_retries += retries
        max_att = max(max_att, local_max_attempts)
        tot_live_ok += live_ok
        tot_final_ok += final_ok
        tot_final_count_ok += final_count_ok
        tot_final_sum_ok += final_sum_ok

    ordered_keys = sorted(groups, key=lambda key: (key[0], -1 if key[1] is None else key[1]))
    for client, reader in ordered_keys:
        records = sorted(groups[(client, reader)], key=lambda rec: rec.get("seq") if isinstance(rec.get("seq"), int) else -1)
        previous = None
        count_values = []
        sum_values = []
        count_monotonic = True
        local_regressions = []
        for rec in records:
            if rec.get("status") != "ok":
                continue
            value = rec.get("value")
            if not isinstance(value, int) or isinstance(value, bool):
                continue
            if rec.get("kind") == "count":
                count_values.append(value)
                if previous is not None and value < previous:
                    count_monotonic = False
                    local_regressions.append(
                        {"client": client, "reader": reader, "seq": rec.get("seq"), "prev": previous, "value": value}
                    )
                previous = value
            elif rec.get("kind") == "sum":
                sum_values.append(value)
        regressions.extend(local_regressions)
        count_vals_all.extend(count_values)
        sum_vals_all.extend(sum_values)
        final_counts = [
            rec.get("value")
            for rec in records
            if rec.get("phase") == "final" and rec.get("status") == "ok" and rec.get("kind") == "count" and isinstance(rec.get("value"), int)
        ]
        final_sums = [
            rec.get("value")
            for rec in records
            if rec.get("phase") == "final" and rec.get("status") == "ok" and rec.get("kind") == "sum" and isinstance(rec.get("value"), int)
        ]
        per_reader.append(
            {
                "client": client,
                "reader": reader,
                "observations": len(records),
                "ok": sum(1 for rec in records if rec.get("status") == "ok"),
                "failed": sum(1 for rec in records if rec.get("status") == "failed"),
                "unknown": sum(1 for rec in records if rec.get("status") == "unknown"),
                "retries": sum(max(0, (rec.get("attempts") if isinstance(rec.get("attempts"), int) else 0) - 1) for rec in records),
                "max_attempts": max([rec.get("attempts") for rec in records if isinstance(rec.get("attempts"), int)], default=0),
                "count_ok": len(count_values),
                "count_min": min(count_values) if count_values else None,
                "count_max": max(count_values) if count_values else None,
                "count_monotonic_ok": count_monotonic,
                "sum_ok": len(sum_values),
                "sum_min": min(sum_values) if sum_values else None,
                "sum_max": max(sum_values) if sum_values else None,
                "final_count": final_counts[-1] if final_counts else None,
                "final_sum": final_sums[-1] if final_sums else None,
            }
        )

    checks_ok = bool(consistency_ok and parse_ok and not value_issues)
    s.add_check(
        checks,
        "readers.parsed_and_summary_consistent",
        checks_ok,
        detail=(
            f"observations={all_obs} ok={tot_ok} failed={tot_failed} unknown={tot_unknown}; "
            f"reader groups={len(per_reader)}; value_issues={len(value_issues)}; "
            "raw reads.jsonl counters equal every client summary reader_* field"
            + (f"; issues={s.clip(json.dumps(value_issues[:3], ensure_ascii=False), 300)}" if value_issues else "")
        ),
        actual={"observations": all_obs, "ok": tot_ok, "failed": tot_failed, "unknown": tot_unknown},
    )
    s.add_check(
        checks,
        "readers.count_monotonic_ok",
        not regressions,
        detail=(
            f"per (client, reader), ok COUNT observations sorted by seq are non-decreasing; regressions={len(regressions)}"
            + (f"; first={regressions[0]}" if regressions else "")
            + "; SUM(amount) is deliberately NOT asserted monotonic because refunds are negative"
        ),
    )
    if tot_failed or tot_unknown:
        warnings.append(
            f"readers: {tot_failed} failed / {tot_unknown} unknown transient observations out of {all_obs} "
            f"(ok={tot_ok}); recorded in readers.non_ok_examples (not a mandatory failure)"
        )
    return {
        "readers_per_process": cfg["readers"],
        "observations": all_obs,
        "ok": tot_ok,
        "failed": tot_failed,
        "unknown": tot_unknown,
        "retries": tot_retries,
        "max_attempts": max_att,
        "live_ok": tot_live_ok,
        "final_ok": tot_final_ok,
        "final_count_ok": tot_final_count_ok,
        "final_sum_ok": tot_final_sum_ok,
        "all_observations_ok": bool(all_obs > 0 and tot_failed == 0 and tot_unknown == 0),
        "count_ok": len(count_vals_all),
        "count_min": min(count_vals_all) if count_vals_all else None,
        "count_max": max(count_vals_all) if count_vals_all else None,
        "sum_ok": len(sum_vals_all),
        "sum_min": min(sum_vals_all) if sum_vals_all else None,
        "sum_max": max(sum_vals_all) if sum_vals_all else None,
        "count_monotonic_ok": not regressions,
        "count_regressions": regressions[:10],
        "non_ok_examples": non_ok[:20],
        "per_process": per_process,
        "per_reader": per_reader,
        "note": (
            "reader 'final' observations are taken after that process's own writers finish, so a final "
            "COUNT may precede global completion; global truth is the database aggregate + expected ledger. "
            "COUNT (ok observations, per reader) is asserted non-decreasing; SUM(amount) is only reported "
            "as a min..max range because interleaved refunds are negative."
        ),
    }


# ── One fault attempt ───────────────────────────────────────────────────────
def run_attempt(attempt_idx, args, run_dir, temp_root, model_info):
    attempt_dir = run_dir / f"attempt_{attempt_idx}"
    runtime_root = temp_root / f"attempt_{attempt_idx}"
    runtime_dir = runtime_root / "runtime"
    metrics_dir = attempt_dir / "metrics"
    attempt_dir.mkdir(parents=True, exist_ok=True)
    runtime_dir.mkdir(parents=True, exist_ok=True)
    metrics_dir.mkdir(parents=True, exist_ok=True)

    plan_rows = model_info["plan_rows"]
    ledger = model_info["expected"]
    total_events = len(plan_rows)
    refunds = sorted((row for row in plan_rows.values() if row[4] < 0), key=lambda row: row[0])
    cfg = {
        "processes": args.processes,
        "writers": args.writers,
        "readers": args.readers,
        "threads_total": args.processes * (args.writers + args.readers),
        "op_delay_ms": args.op_delay_ms,
        "client_timeout_ms": args.client_timeout_ms,
        "sql_replay": args.sql_replay,
        "fault_at_progress": args.fault_at_progress,
        "launch_stagger_ms": args.launch_stagger_ms,
        "sample_interval_ms": args.sample_interval_ms,
        "timeout_seconds": args.timeout,
        "catchup_timeout_seconds": args.catchup_timeout,
        "election_timeout_seconds": ELECTION_TIMEOUT_SECONDS,
    }
    checks = []
    warnings = []
    started = time.monotonic()
    started_at = now_iso()

    fault = {
        "trigger_accepted_writes": args.fault_at_progress,
        "total_events": total_events,
        "injected": False,
        "sigkill_confirmed": False,
        "retry_reason": None,
        "accepted_at_kill": None,
        "remaining_at_kill": None,
        "per_client_ok_at_kill": None,
        "alive_clients_before_kill": None,
        "alive_clients_after_kill": None,
        "kill_at": None,
        "kill_offset_ms": None,
        "kill_signal": None,
        "old_leader": None,
        "old_leader_pid": None,
        "old_leader_term_before": None,
        "leader_commit_at_kill": None,
        "leader_applied_at_kill": None,
        "leader_log_last_index_at_kill": None,
        "old_leader_exit_returncode": None,
        "old_leader_unreachable_after_kill": None,
        "new_leader": None,
        "new_term": None,
        "new_leader_elected": False,
        "election_detected_at": None,
        "election_detected_offset_ms": None,
        "election_probes": None,
        "election_timeout_seconds": ELECTION_TIMEOUT_SECONDS,
    }
    result = {
        "attempt": attempt_idx,
        "status": "FAIL",
        "started_at": started_at,
        "finished_at": None,
        "duration_ms": None,
        "ports": None,
        "config": cfg,
        "shards": {},
        "cluster": {
            "node_commands": [],
            "nodes": [],
            "startup": None,
            "post_create": None,
            "initial_leader": None,
            "initial_term": None,
            "baseline_commit_after_ddl": None,
            "readyz_startup": None,
        },
        "fault": fault,
        "election": {},
        "workload": {},
        "writes": {},
        "replay": {},
        "readers": {},
        "database": {},
        "convergence": {},
        "restart": {},
        "telemetry": {},
        "timings": {},
        "checks": checks,
        "warnings": warnings,
        "checks_passed": 0,
        "checks_total": 0,
        "failures": [],
        "cleanup": {},
        "leftover_client_pids": [],
        "error": None,
        "traceback": None,
        "paths": {
            "attempt_dir": str(attempt_dir),
            "attempt_result": str(attempt_dir / "attempt_result.json"),
            "model_dir": str(run_dir / "model"),
            "metrics_dir": str(metrics_dir),
            "sql_dir": str(attempt_dir / "sql"),
            "shards_dir": str(attempt_dir / "shards"),
            "node_logs": [],
            "timeline_json": str(metrics_dir / "timeline.json"),
        },
    }

    node_entries = []
    node_handles = []
    client_entries = []
    client_handles = []
    raft_ports = []
    metrics_ports = []
    timeline = []
    timeline_errors = []
    stop_event = threading.Event()
    sampler_thread = None
    shard_rows = []
    shard_result = None
    load_start = None
    load_started_at = None
    load_finished = None
    timed_out = False
    launch_errors = []
    fault_killed = False
    kill_mono = None
    after_clients = None
    after_clients_commit_ok = False
    after_clients_commit_max = None
    after_clients_commit_common = None
    election_info = {}
    restart_entry = None
    restart_log_handle = None
    restart_info = {}
    error_message = None
    error_trace = None
    retry_reason = None
    final_state = None
    final_ok = False
    final_readyz = {}
    final_snapshot = None
    cleanup = None

    try:
        ports = s.allocate_free_ports(6)
        ports_ok = len(set(ports)) == 6
        s.add_check(checks, "ports.allocated_unique", ports_ok, detail=f"ports={ports}", expected=6, actual=len(set(ports)))
        if not ports_ok:
            raise RuntimeError("could not allocate 6 distinct loopback ports")
        raft_ports = ports[:3]
        metrics_ports = ports[3:]
        result["ports"] = {"raft": raft_ports, "metrics": metrics_ports}
        s.write_json(attempt_dir / "attempt_config.json", {"attempt": attempt_idx, "config": cfg, "ports": result["ports"], "seed": args.seed, "started_at": started_at})

        # 1) shard the plan and check the shard union equals the plan
        shard_result = s.prepare_shards(attempt_dir, plan_rows, model_info["plan_path"], cfg["processes"], checks)
        result["shards"] = shard_result
        if not (shard_result["command_ok"] and shard_result["files_valid"] and shard_result["union_ok"]):
            raise RuntimeError("plan sharding failed; see shards checks")
        for client in range(cfg["processes"]):
            shard_rows.append(read_ordered_plan(attempt_dir / "shards" / f"shard_{client:02d}.csv"))
        if sorted(row[0] for rows in shard_rows for row in rows) != sorted(plan_rows):
            raise RuntimeError("shard rows do not cover the plan exactly")

        # 2) fresh 3-node cluster
        cluster_started = time.monotonic()
        node_entries, node_handles, launch_errors_nodes = s.start_cluster(attempt_dir, runtime_dir, raft_ports, metrics_ports)
        result["cluster"]["node_commands"] = [entry["command"] for entry in node_entries]
        result["cluster"]["nodes"] = [{"node": entry["node"], "pid": entry["pid"], "log": entry["log_path"]} for entry in node_entries]
        result["paths"]["node_logs"] = [entry["log_path"] for entry in node_entries]
        nodes_started = len(node_entries) == 3 and not launch_errors_nodes
        s.add_check(
            checks,
            "cluster.nodes_started",
            nodes_started,
            detail=f"started={len(node_entries)}/3 launch_errors={s.clip(json.dumps(launch_errors_nodes, ensure_ascii=False), 400)}",
            expected=3,
            actual=len(node_entries),
        )
        if not nodes_started:
            raise RuntimeError("cluster nodes did not all start")
        ready_ok, startup_snaps, startup_state, ready_info = s.wait_for_cluster_state(
            metrics_ports, s.READY_TIMEOUT_SECONDS, min_common_commit=1, procs=node_entries, require_readyz=True
        )
        s.save_metric_snapshots(startup_snaps, metrics_dir, "startup_raw")
        result["cluster"]["startup"] = startup_state
        result["cluster"]["readyz_startup"] = ready_info
        s.add_check(
            checks,
            "cluster.startup_converged",
            ready_ok,
            detail=(
                f"leader={startup_state.get('leader_node')} term={startup_state.get('term')} "
                f"commit={startup_state.get('common_commit_index')} applied={startup_state.get('common_applied_index')}; "
                f"reason={s.clip(startup_state.get('reason', ''), 400)}"
            ),
        )
        if not ready_ok:
            raise RuntimeError("cluster did not converge after startup")
        startup_ms = round((time.monotonic() - cluster_started) * 1000, 2)

        # 3) DDL once, then wait for it to apply on all three nodes
        ddl_rec = s.execute_sql(raft_ports, s.DDL, "00_create_table", attempt_dir / "sql")
        result["database"]["ddl"] = compact_sql_record(ddl_rec)
        ddl_rc_ok = ddl_rec["returncode"] == 0 and not ddl_rec["timed_out"]
        ddl_output_ok = s.sql_output_ok(ddl_rec) and "Table created" in (ddl_rec.get("stdout") or "")
        s.add_check(checks, "ddl.rc_zero", ddl_rc_ok, detail=f"rc={ddl_rec['returncode']} timed_out={ddl_rec['timed_out']}", expected=0, actual=ddl_rec["returncode"])
        s.add_check(checks, "ddl.output_ok", ddl_output_ok, detail=f"stdout={s.clip(ddl_rec['stdout'], 240)!r}", expected="Table created ... + OK", actual=s.clip(ddl_rec["stdout"], 240))
        if not (ddl_rc_ok and ddl_output_ok):
            raise RuntimeError("CREATE TABLE failed (never retried with a new request id)")
        baseline_commit = startup_state["common_commit_index"]
        post_ok, post_snaps, post_state, _ = s.wait_for_cluster_state(
            metrics_ports, s.CONVERGE_TIMEOUT_SECONDS, min_common_commit=baseline_commit + 1, procs=node_entries, require_readyz=False
        )
        s.save_metric_snapshots(post_snaps, metrics_dir, "post_create_raw")
        result["cluster"]["post_create"] = post_state
        s.add_check(
            checks,
            "cluster.post_create_converged",
            post_ok,
            detail=(
                f"leader={post_state.get('leader_node')} term={post_state.get('term')} "
                f"commit={post_state.get('common_commit_index')} applied={post_state.get('common_applied_index')}; "
                f"reason={s.clip(post_state.get('reason', ''), 400)}"
            ),
        )
        if not post_ok:
            raise RuntimeError("DDL did not converge on all nodes")
        initial_leader = post_state["leader_node"]
        initial_term = post_state["term"]
        baseline_commit = post_state["common_commit_index"]
        result["cluster"].update({"initial_leader": initial_leader, "initial_term": initial_term, "baseline_commit_after_ddl": baseline_commit})
        s.add_check(
            checks,
            "cluster.single_leader_before_fault",
            isinstance(initial_leader, int) and isinstance(initial_term, int),
            detail=f"leader={initial_leader} term={initial_term} baseline_commit={baseline_commit}",
            expected="one leader, equal terms, commit=applied",
            actual={"leader": initial_leader, "term": initial_term, "commit": baseline_commit},
        )
        post_create_ms = round((time.monotonic() - cluster_started) * 1000, 2)

        # "before" telemetry snapshot (after DDL, before load)
        snapshots = {}
        snapshots["before"] = save_cluster_snapshot(metrics_ports, metrics_dir, "before")
        resources = {"before": collect_resources(node_entries, metrics_dir, "before")}

        # 4) launch all clients staggered, then poll progress
        client_entries, launch_errors, load_start = launch_clients(attempt_dir, cfg, raft_ports, args, client_entries, client_handles)
        load_started_at = now_iso()
        result["workload"]["launched_at"] = load_started_at
        result["workload"]["launch_errors"] = launch_errors
        s.add_check(
            checks,
            "clients.all_launched",
            len(client_entries) == cfg["processes"] and not launch_errors,
            detail=f"launched={len(client_entries)}/{cfg['processes']} errors={s.clip(json.dumps(launch_errors, ensure_ascii=False), 300)}",
            expected=cfg["processes"],
            actual=len(client_entries),
        )
        if len(client_entries) != cfg["processes"] or launch_errors:
            raise RuntimeError("not all client processes were launched")

        sampler_thread = threading.Thread(
            target=run_timeline_sampler,
            args=(metrics_ports, timeline, stop_event, args.sample_interval_ms / 1000.0, load_start, timeline_errors),
            name="fault-timeline-sampler",
            daemon=True,
        )
        sampler_thread.start()

        progress = {client: 0 for client in range(cfg["processes"])}
        history_paths = {entry["client"]: Path(entry["out_dir"]) / "history.jsonl" for entry in client_entries}
        kill_deadline = load_start + float(args.timeout)
        while True:
            accepted, per_client = read_ok_progress(progress, history_paths)
            alive = update_client_exits(client_entries)
            all_touched = all(progress.get(client, 0) >= 1 for client in range(cfg["processes"]))
            reached = accepted >= args.fault_at_progress and all_touched
            if reached:
                if accepted >= total_events or alive == 0:
                    # Too late for a mid-flight kill: let clients that are only finishing their
                    # replays/final reads exit normally so this attempt is classified RETRY, not FAIL.
                    load_finished = await_client_exit(client_entries, min(kill_deadline, time.monotonic() + 15.0))
                    retry_reason = (
                        f"workload finished before fault injection (accepted={accepted}/{total_events}, "
                        f"alive_clients={alive}, threshold={args.fault_at_progress})"
                    )
                    raise RetryAttempt(retry_reason)
                leader_snaps = [fetch_snapshot(node_id, mport, timeout=0.5)[0] for node_id, mport in enumerate(metrics_ports)]
                leader = detect_leader(leader_snaps)
                if leader is None:
                    if time.monotonic() >= kill_deadline:
                        raise RuntimeError("could not identify a single current leader before the kill deadline")
                    time.sleep(0.005)
                    continue
                old_leader = leader
                entry = node_entries[old_leader]
                leader_snap = leader_snaps[old_leader]
                accepted, per_client = read_ok_progress(progress, history_paths)
                alive_before = update_client_exits(client_entries)
                if accepted >= total_events or alive_before == 0:
                    load_finished = await_client_exit(client_entries, min(kill_deadline, time.monotonic() + 15.0))
                    retry_reason = (
                        f"workload finished before fault injection (accepted={accepted}/{total_events}, "
                        f"alive_clients={alive_before}, threshold={args.fault_at_progress})"
                    )
                    raise RetryAttempt(retry_reason)
                kill_mono = time.monotonic()
                fault.update(
                    {
                        "old_leader": old_leader,
                        "old_leader_pid": entry["pid"],
                        "old_leader_role_before": leader_snap.get("role"),
                        "old_leader_term_before": leader_snap.get("term"),
                        "leader_commit_at_kill": leader_snap.get("commit_index"),
                        "leader_applied_at_kill": leader_snap.get("last_applied"),
                        "leader_log_last_index_at_kill": leader_snap.get("log_last_index"),
                        "leader_write_total_at_kill": leader_snap.get("write_total"),
                        "accepted_at_kill": accepted,
                        "per_client_ok_at_kill": per_client,
                        "remaining_at_kill": total_events - accepted,
                        "alive_clients_before_kill": alive_before,
                        "kill_at": now_iso(),
                        "kill_offset_ms": round((kill_mono - load_start) * 1000, 2),
                        "kill_signal": "SIGKILL (kill -9)",
                    }
                )
                try:
                    os.kill(entry["pid"], signal.SIGKILL)
                    fault["sigkill_sent"] = True
                except ProcessLookupError:
                    fault["sigkill_sent"] = False
                    fault["kill_error"] = "ProcessLookupError (leader pid already gone)"
                try:
                    exit_rc = entry["proc"].wait(timeout=5.0)
                except subprocess.TimeoutExpired:
                    exit_rc = None
                    fault["kill_error"] = "leader pid did not exit within 5s of SIGKILL"
                fault["old_leader_exit_returncode"] = exit_rc
                fault["sigkill_confirmed"] = exit_rc == -signal.SIGKILL
                fault["injected"] = bool(fault["sigkill_confirmed"])
                fault_killed = fault["injected"]
                alive_after = update_client_exits(client_entries)
                fault["alive_clients_after_kill"] = alive_after
                at_kill = save_cluster_snapshot(metrics_ports, metrics_dir, "at_kill")
                snapshots["at_kill"] = at_kill
                fault["old_leader_unreachable_after_kill"] = at_kill["nodes"][str(old_leader)].get("http_status") is None
                resources["at_kill"] = collect_resources(node_entries, metrics_dir, "at_kill")
                break
            if alive == 0:
                # clients exited before the threshold without the workload being complete: a real failure
                fault["retry_reason"] = None
                break
            if time.monotonic() >= kill_deadline:
                fault["timeout_before_kill"] = True
                break
            time.sleep(POLL_INTERVAL_SECONDS)

        # 5) wait for a new leader among the two survivors (clients keep retrying meanwhile)
        if fault_killed:
            election_ok, election_info = wait_for_new_leader(metrics_ports, fault["old_leader"], fault["old_leader_term_before"], ELECTION_TIMEOUT_SECONDS, client_entries)
            fault["new_leader"] = election_info.get("leader")
            fault["new_term"] = election_info.get("term")
            fault["new_leader_elected"] = bool(election_ok)
            fault["election_probes"] = election_info.get("probes")
            if election_ok:
                fault["election_detected_offset_ms"] = round((election_info["detected_mono"] - kill_mono) * 1000, 2)
                fault["election_detected_at"] = election_info.get("detected_at")
                snapshots["after_election"] = save_cluster_snapshot(metrics_ports, metrics_dir, "after_election")
                resources["after_election"] = collect_resources(node_entries, metrics_dir, "after_election")
            result["election"] = {
                "detected": bool(election_ok),
                "new_leader": election_info.get("leader"),
                "new_term": election_info.get("term"),
                "term_before": fault["old_leader_term_before"],
                "survivor_roles_last": election_info.get("survivor_roles"),
                "survivor_terms_last": election_info.get("survivor_terms"),
                "survivor_leader_ids_last": election_info.get("survivor_leader_ids"),
                "old_leader_http_last": election_info.get("old_leader_http_status"),
                "probes": election_info.get("probes"),
                "elapsed_ms": election_info.get("elapsed_ms"),
                "detected_offset_from_kill_ms": fault.get("election_detected_offset_ms"),
                "timeout_seconds": ELECTION_TIMEOUT_SECONDS,
                "observations": election_info.get("observations", []),
            }
        else:
            election_ok = False
            result["election"] = {"detected": False, "note": "no fault was injected; election wait skipped", "observations": []}

        s.add_check(
            checks,
            "fault.injected",
            bool(fault["injected"]),
            detail=(
                f"injected={fault['injected']} sigkill_confirmed={fault['sigkill_confirmed']} "
                f"old_leader={fault['old_leader']} pid={fault['old_leader_pid']} exit_rc={fault['old_leader_exit_returncode']}"
            ),
        )
        mid_flight = bool(
            fault["injected"]
            and isinstance(fault["accepted_at_kill"], int)
            and args.fault_at_progress <= fault["accepted_at_kill"] < total_events
            and (fault.get("alive_clients_before_kill") or 0) > 0
            and (fault.get("alive_clients_after_kill") or 0) > 0
        )
        s.add_check(
            checks,
            "fault.killed_mid_flight",
            mid_flight,
            detail=(
                f"accepted_at_kill={fault['accepted_at_kill']} (trigger>={args.fault_at_progress}) remaining={fault['remaining_at_kill']} "
                f"alive_clients_before={fault['alive_clients_before_kill']} after={fault['alive_clients_after_kill']} "
                f"kill_offset_ms={fault['kill_offset_ms']} per_client_ok_at_kill={fault['per_client_ok_at_kill']}"
            ),
            expected=f">={args.fault_at_progress} and <{total_events}",
            actual=fault["accepted_at_kill"],
        )
        s.add_check(
            checks,
            "fault.old_leader_unreachable",
            bool(fault["injected"] and fault.get("old_leader_unreachable_after_kill")),
            detail=(
                f"old_leader={fault['old_leader']} metrics http after SIGKILL="
                f"{snapshots.get('at_kill', {}).get('nodes', {}).get(str(fault['old_leader']), {}).get('http_status')!r}"
            ),
        )
        s.add_check(
            checks,
            "fault.new_leader_elected",
            bool(
                fault_killed
                and election_ok
                and isinstance(fault["new_leader"], int)
                and fault["new_leader"] != fault["old_leader"]
                and isinstance(fault["new_term"], int)
                and isinstance(fault["old_leader_term_before"], int)
                and fault["new_term"] > fault["old_leader_term_before"]
            ),
            detail=(
                f"old_leader={fault['old_leader']} term_before={fault['old_leader_term_before']} -> "
                f"new_leader={fault['new_leader']} new_term={fault['new_term']}; "
                f"detected {fault['election_detected_offset_ms']} ms after kill in {fault['election_probes']} probes; "
                f"survivor_roles_last={election_info.get('survivor_roles')} survivor_terms_last={election_info.get('survivor_terms')}"
            ),
            expected="one survivor LEADER, higher term, consistent leader_id",
            actual={"leader": fault["new_leader"], "term": fault["new_term"]},
        )

        # 6) wait for all client processes to exit
        deadline = load_start + float(args.timeout)
        while True:
            alive = update_client_exits(client_entries)
            if alive == 0:
                break
            if time.monotonic() >= deadline:
                timed_out = True
                break
            time.sleep(0.005)
        load_finished = max(
            [entry.get("end_mono") for entry in client_entries if entry.get("end_mono") is not None],
            default=time.monotonic(),
        )
        stop_event.set()
        if sampler_thread is not None and sampler_thread.is_alive():
            sampler_thread.join(timeout=8.0)

        # snapshot after clients finished, before restarting the old leader
        after_clients = save_cluster_snapshot(metrics_ports, metrics_dir, "after_clients")
        snapshots["after_clients"] = after_clients
        resources["after_clients"] = collect_resources(node_entries, metrics_dir, "after_clients")
        if fault.get("old_leader") is not None:
            survivor_commits = [
                after_clients["nodes"][str(node_id)].get("commit_index")
                for node_id in range(3)
                if node_id != fault["old_leader"] and isinstance(after_clients["nodes"][str(node_id)].get("commit_index"), int)
            ]
            after_clients_commit_ok = len(survivor_commits) == 2
            after_clients_commit_max = max(survivor_commits) if survivor_commits else None
            after_clients_commit_common = survivor_commits[0] if len(survivor_commits) == 2 and survivor_commits[0] == survivor_commits[1] else None

        # 7) restart the killed old leader from its existing data/log dirs and ports
        old_leader = fault.get("old_leader")
        if fault_killed and isinstance(old_leader, int):
            restart_entry = node_entries[old_leader]
            restart_log_path = attempt_dir / f"node_{old_leader}.restart.log"
            restart_log_handle = open(restart_log_path, "wb")
            node_handles.append(restart_log_handle)
            restart_started = time.monotonic()
            try:
                restarted_proc = subprocess.Popen(
                    restart_entry["command"],
                    cwd=str(ROOT),
                    stdin=subprocess.DEVNULL,
                    stdout=restart_log_handle,
                    stderr=subprocess.STDOUT,
                    close_fds=True,
                )
            except Exception as exc:
                restart_info = {"old_leader": old_leader, "started": False, "error": f"{type(exc).__name__}: {exc}"}
                result["restart"] = restart_info
                raise RuntimeError(f"failed to restart old leader {old_leader}: {exc}") from exc
            restart_info = {
                "old_leader": old_leader,
                "started": True,
                "started_at": now_iso(),
                "pid": restarted_proc.pid,
                "previous_pid": restart_entry["pid"],
                "offset_from_clients_exit_ms": round((restart_started - load_finished) * 1000, 2),
                "log_path": str(restart_log_path),
                "reused_command": restart_entry["command"],
                "reused_data_dirs": str(runtime_dir / f"node_{old_leader}"),
            }
            restart_entry.update(
                {
                    "proc": restarted_proc,
                    "pid": restarted_proc.pid,
                    "log_path": str(restart_log_path),
                    "term_sent": False,
                    "kill_sent": False,
                    "returncode": None,
                    "restart_count": restart_entry.get("restart_count", 0) + 1,
                }
            )
            result["restart"] = restart_info
            floor_candidates = [int(baseline_commit) + 1]
            if isinstance(fault.get("leader_commit_at_kill"), int):
                floor_candidates.append(fault["leader_commit_at_kill"])
            if isinstance(after_clients_commit_max, int):
                floor_candidates.append(after_clients_commit_max)
            commit_floor = max(floor_candidates)
            final_ok, final_snaps, final_state, readyz_wait = s.wait_for_cluster_state(
                metrics_ports, args.catchup_timeout, commit_floor, procs=node_entries, require_readyz=True
            )
            converged_mono = time.monotonic()
            restart_info["to_converged_ms"] = round((converged_mono - restart_started) * 1000, 2)
            restart_info["converged"] = bool(final_ok)
            restart_info["readyz_wait"] = readyz_wait
            restart_info["process_alive_after_converge"] = restarted_proc.poll() is None
            restart_info["returncode_after_converge"] = restarted_proc.poll()
            final_snapshot = save_cluster_snapshot(metrics_ports, metrics_dir, "after_converged")
            snapshots["after_converged"] = final_snapshot
            resources["after_converged"] = collect_resources(node_entries, metrics_dir, "after_converged")
            final_readyz = fetch_readyz(metrics_ports)
            restart_info["readyz"] = final_readyz
        else:
            final_state = {"ok": False, "reason": "old leader was not restarted because no fault was injected"}
            final_readyz = fetch_readyz(metrics_ports) if metrics_ports else {}

        snapshot_metrics_dir = metrics_dir
        result["telemetry"] = {
            "snapshots": snapshots,
            "resources": resources,
            "timeline": {
                "sample_interval_ms": args.sample_interval_ms,
                "sample_count": len(timeline),
                "saved_to": str(snapshot_metrics_dir / "timeline.json"),
                "errors": timeline_errors[:20],
                "summary": summarize_timeline(timeline),
            },
        }

        # 8) final convergence checks
        cluster_state = final_state if isinstance(final_state, dict) else {}
        final_nodes = {entry.get("node"): entry for entry in cluster_state.get("nodes", []) if isinstance(entry, dict)}
        old_role_final = None
        if final_snapshot is not None and old_leader is not None:
            old_role_final = final_snapshot["nodes"][str(old_leader)].get("role")
        elif old_leader is not None and str(old_leader) in final_nodes:
            old_role_final = final_nodes[str(old_leader)].get("role")
        noop_entry = 1  # the elected leader appends one no-op entry when it takes office
        final_commit = cluster_state.get("common_commit_index") if cluster_state.get("ok") else None
        log_accounting = None
        if isinstance(final_commit, int) and isinstance(baseline_commit, int):
            log_accounting = {
                "baseline_commit_after_ddl": baseline_commit,
                "logical_events": total_events,
                "post_fault_leader_noop_entries": noop_entry,
                "commit_without_duplicate_proposals": baseline_commit + total_events + noop_entry,
                "final_common_commit": final_commit,
                "extra_log_entries_beyond_one_copy_each": final_commit - (baseline_commit + total_events + noop_entry),
                "replay_requests": int(args.sql_replay) * cfg["processes"],
                "note": (
                    "Extra log entries are duplicate commands appended by retries/replays and deduplicated "
                    "at apply time (the handler proposes every write; the state machine skips already-executed "
                    "(client_id, request_id)). The database rows are still exactly one per plan event."
                ),
            }
        converged_extra_ok = bool(
            final_ok
            and isinstance(fault.get("new_leader"), int)
            and cluster_state.get("leader_node") == fault.get("new_leader")
            and old_role_final == "FOLLOWER"
            and final_snapshot is not None
            and all(
                final_snapshot["nodes"][str(node_id)].get("fenced") == 0
                and final_snapshot["nodes"][str(node_id)].get("apply_lag") == 0
                for node_id in range(3)
            )
        )
        s.add_check(
            checks,
            "convergence.old_leader_restarted_ready",
            bool(
                restart_info.get("started")
                and restart_info.get("converged")
                and final_readyz
                and all(item.get("http_status") == 200 for item in final_readyz.values())
                and restart_info.get("process_alive_after_converge")
            ),
            detail=(
                f"old_leader={old_leader} restarted_pid={restart_info.get('pid')} "
                f"to_converged_ms={restart_info.get('to_converged_ms')} readyz={json.dumps(final_readyz, ensure_ascii=False)}"
            ),
            expected="readyz 200 on all 3 nodes and restarted process alive",
            actual={key: value.get("http_status") for key, value in final_readyz.items()} if final_readyz else None,
        )
        s.add_check(
            checks,
            "convergence.three_nodes_converged_after_restart",
            converged_extra_ok,
            detail=(
                f"ok={cluster_state.get('ok')} leader={cluster_state.get('leader_node')} term={cluster_state.get('term')} "
                f"commit={cluster_state.get('common_commit_index')} applied={cluster_state.get('common_applied_index')} "
                f"old_leader_role_after_restart={old_role_final}; nodes={json.dumps(cluster_state.get('nodes'), ensure_ascii=False)}; "
                f"reason={s.clip(cluster_state.get('reason', ''), 400)}"
            ),
        )
        commit_floor_ok = bool(
            isinstance(final_commit, int)
            and isinstance(after_clients_commit_max, int)
            and final_commit >= after_clients_commit_max
        )
        s.add_check(
            checks,
            "convergence.commit_not_below_after_clients",
            commit_floor_ok,
            detail=(
                f"survivor commits after clients exited={after_clients_commit_max} (common={after_clients_commit_common}); "
                f"final common commit={final_commit}; log_accounting={json.dumps(log_accounting, ensure_ascii=False)}"
            ),
            expected=after_clients_commit_max,
            actual=final_commit,
        )
        result["convergence"] = {
            "ok": bool(final_ok),
            "leader": cluster_state.get("leader_node"),
            "term": cluster_state.get("term"),
            "leader_is_new_leader": cluster_state.get("leader_node") == fault.get("new_leader"),
            "common_commit_index": cluster_state.get("common_commit_index"),
            "common_applied_index": cluster_state.get("common_applied_index"),
            "nodes": cluster_state.get("nodes"),
            "problems": cluster_state.get("problems"),
            "reason": cluster_state.get("reason"),
            "old_leader_role_after_restart": old_role_final,
            "old_leader_restarted": bool(restart_info.get("started")),
            "commit_floor": commit_floor if fault_killed and isinstance(old_leader, int) else None,
            "after_clients_survivor_commits": after_clients_commit_max,
            "after_clients_survivor_commit_common": after_clients_commit_common,
            "commit_after_clients_ok": commit_floor_ok,
            "log_accounting": log_accounting,
            "final_readyz": final_readyz,
        }

        # 9) database aggregates + full row-by-row comparison against the expected ledger
        database = validate_database(attempt_dir, raft_ports, ledger, plan_rows, refunds, checks)
        result["database"].update(database)

        # 10) client summaries / writes / replay / readers
        client_summaries, summary_errors = load_client_summaries(attempt_dir, cfg["processes"])
        writes = analyze_writes(attempt_dir, client_summaries, shard_rows, plan_rows, cfg, checks, warnings)
        result["writes"] = writes
        replay = validate_replay(attempt_dir, client_summaries, shard_rows, plan_rows, cfg, args, result["database"], checks)
        result["replay"] = replay
        readers = analyze_readers(attempt_dir, client_summaries, cfg, checks, warnings)
        result["readers"] = readers

        # 11) telemetry deltas (surviving nodes only; restarted node counters reset)
        before_snap = snapshots.get("before", {})
        final_snap = snapshots.get("after_converged")
        deltas = {}
        if final_snap is not None:
            for node_id in range(3):
                before_node = before_snap.get("nodes", {}).get(str(node_id), {})
                after_node = final_snap.get("nodes", {}).get(str(node_id), {})
                reset = node_id == old_leader
                delta = {}
                for key in DELTA_METRICS:
                    before_value = before_node.get(key)
                    after_value = after_node.get(key)
                    if reset:
                        delta[key] = None
                    elif isinstance(before_value, (int, float)) and isinstance(after_value, (int, float)):
                        delta[key] = after_value - before_value
                    else:
                        delta[key] = None
                deltas[str(node_id)] = {
                    "before": {key: before_node.get(key) for key in DELTA_METRICS},
                    "after": {key: after_node.get(key) for key in DELTA_METRICS},
                    "delta": delta,
                    "counters_reset_on_restart": reset,
                }
        result["telemetry"]["deltas"] = deltas
        result["telemetry"]["note"] = (
            "before = after DDL/convergence, before client launch; at_kill = immediately after SIGKILL; "
            "after_election = once the new survivor leader/term was observed; after_clients = after all client "
            "processes exited; after_converged = after the old leader was restarted and all 3 nodes converged. "
            "A restarted process's in-memory counters reset, so deltas are None for the old leader."
        )
    except RetryAttempt as exc:
        retry_reason = str(exc)
        fault["retry_reason"] = retry_reason
    except Exception as exc:
        error_message = f"{type(exc).__name__}: {exc}"
        error_trace = traceback.format_exc()
        s.add_check(checks, "attempt.no_exception", False, detail=s.clip(error_trace, 800))
    finally:
        stop_event.set()
        if sampler_thread is not None and sampler_thread.is_alive():
            sampler_thread.join(timeout=8.0)
        try:
            for entry in client_entries:
                if entry.get("end_mono") is None:
                    rc = entry["proc"].poll()
                    if rc is not None:
                        entry["end_mono"] = time.monotonic()
                        entry["returncode"] = rc
            if client_entries:
                s.stop_process_set(client_entries, 3.0)
                for entry in client_entries:
                    if entry.get("end_mono") is None:
                        entry["end_mono"] = time.monotonic()
                    if entry.get("returncode") is None:
                        entry["returncode"] = entry["proc"].poll()
            for stdout_handle, stderr_handle in client_handles:
                try:
                    stdout_handle.close()
                except Exception:
                    pass
                try:
                    stderr_handle.close()
                except Exception:
                    pass
            leftover_clients = find_marked_pids(attempt_dir, ("chaos-client",))
            killed_leftovers = []
            for pid in leftover_clients:
                try:
                    if pid in find_marked_pids(attempt_dir, ("chaos-client",)):
                        os.kill(pid, signal.SIGKILL)
                        killed_leftovers.append(pid)
                except (ProcessLookupError, PermissionError, OSError):
                    pass
            if killed_leftovers:
                time.sleep(0.1)
                leftover_clients = find_marked_pids(attempt_dir, ("chaos-client",))
            result["leftover_client_pids"] = leftover_clients
            result["killed_leftover_client_pids"] = killed_leftovers
            if node_entries:
                cleanup = s.cleanup_tier(node_entries, node_handles, raft_ports, metrics_ports, runtime_dir, args.keep)
            else:
                for handle in node_handles:
                    try:
                        handle.close()
                    except Exception:
                        pass
                cleanup = {
                    "runtime_dir": str(runtime_dir),
                    "runtime_dir_kept": False,
                    "runtime_removed": False,
                    "runtime_exists_after": runtime_dir.exists(),
                    "runtime_ok": True,
                    "leftover_processes": [],
                    "nodes_stopped": True,
                    "ports": list(raft_ports) + list(metrics_ports),
                    "open_ports_after": [],
                    "ports_closed": True,
                    "nodes": [],
                    "note": "no replica node was started in this attempt",
                }
            result["cleanup"] = cleanup
        except Exception as exc:
            cleanup = {"error": f"{type(exc).__name__}: {exc}", "nodes_stopped": False, "ports_closed": False, "runtime_ok": False}
            result["cleanup"] = cleanup

    # timeline raw dump
    try:
        s.write_json(
            metrics_dir / "timeline.json",
            {
                "load_started_at": load_started_at,
                "sample_interval_ms": args.sample_interval_ms,
                "samples": timeline,
                "summary": summarize_timeline(timeline),
                "errors": timeline_errors,
            },
        )
    except Exception as exc:  # pragma: no cover - defensive
        result["telemetry"].setdefault("timeline", {})["write_error"] = f"{type(exc).__name__}: {exc}"

    # final cleanup + client checks (evaluated after the finally block so they cover every path)
    s.add_check(
        checks,
        "cleanup.clients_stopped",
        bool(len(client_entries) == cfg["processes"] and all(e.get("returncode") is not None for e in client_entries) and not result["leftover_client_pids"]),
        detail=(
            f"launched={len(client_entries)}/{cfg['processes']} all_reaped={all(e.get('returncode') is not None for e in client_entries)} "
            f"leftover_client_pids={result['leftover_client_pids']} killed_leftovers={result.get('killed_leftover_client_pids', [])}"
        ),
    )
    if cleanup is not None:
        s.add_check(
            checks,
            "cleanup.nodes_stopped_and_no_leftover",
            bool(cleanup.get("nodes_stopped") and not cleanup.get("leftover_processes") and not cleanup.get("error")),
            detail=(
                f"nodes_stopped={cleanup.get('nodes_stopped')} leftover_replica_pids={cleanup.get('leftover_processes')} "
                f"runtime_dir={cleanup.get('runtime_dir')} error={cleanup.get('error')}"
            ),
        )
        s.add_check(
            checks,
            "cleanup.ports_closed",
            bool(cleanup.get("ports_closed")),
            detail=f"all_ports={cleanup.get('ports')} open_ports_after={cleanup.get('open_ports_after')}",
            expected=[],
            actual=cleanup.get("open_ports_after"),
        )
        s.add_check(
            checks,
            "cleanup.runtime_dir",
            bool(cleanup.get("runtime_ok")),
            detail=(
                f"keep={args.keep} runtime_dir_kept={cleanup.get('runtime_dir_kept')} "
                f"runtime_removed={cleanup.get('runtime_removed')} runtime_exists_after={cleanup.get('runtime_exists_after')} "
                f"remove_error={cleanup.get('remove_error')}"
            ),
        )

    # workload summary from the (now reaped) client entries
    clients = []
    for entry in client_entries:
        end_mono = entry.get("end_mono") or time.monotonic()
        rc = entry.get("returncode")
        clients.append(
            {
                "client": entry["client"],
                "pid": entry["pid"],
                "returncode": rc,
                "rc": rc,
                "duration_ms": round((end_mono - entry["start_mono"]) * 1000, 2) if load_start is not None else None,
                "start_offset_ms": round((entry["start_mono"] - load_start) * 1000, 2) if load_start is not None else None,
                "end_offset_ms": round((end_mono - load_start) * 1000, 2) if load_start is not None else None,
                "terminated_by_harness": bool(entry.get("term_sent") or entry.get("kill_sent")),
                "stdout_path": entry["stdout_path"],
                "stderr_path": entry["stderr_path"],
                "out_dir": entry["out_dir"],
                "command": entry["command"],
            }
        )
    wall_ms = round((load_finished - load_start) * 1000, 2) if (load_start is not None and load_finished is not None) else None
    result["workload"].update(
        {
            "wall_ms": wall_ms,
            "last_exit_offset_ms": clients[-1]["end_offset_ms"] if clients else None,
            "timeout_seconds": args.timeout,
            "op_delay_ms": args.op_delay_ms,
            "client_timeout_ms": args.client_timeout_ms,
            "sql_replay": args.sql_replay,
            "launch_stagger_ms": args.launch_stagger_ms,
            "timed_out": bool(timed_out),
            "clients": clients,
            "launch_errors": launch_errors,
            "leftover_client_pids": result["leftover_client_pids"],
        }
    )
    if client_entries:
        s.add_check(
            checks,
            "clients.all_exited_zero",
            bool(len(clients) == cfg["processes"] and all(c["returncode"] == 0 for c in clients) and not timed_out),
            detail=(
                f"returncodes={[c['returncode'] for c in clients]} timed_out={timed_out} "
                f"harness_terminated={[c['client'] for c in clients if c['terminated_by_harness']]}"
            ),
            expected=0,
            actual=[c["returncode"] for c in clients],
        )
        s.add_check(
            checks,
            "clients.workload_not_timed_out",
            not timed_out,
            detail=f"workload wall_ms={wall_ms} timeout_seconds={args.timeout}",
            expected=f"<={args.timeout}s",
            actual=f"{wall_ms}ms",
        )

    result["timings"] = {
        "startup_converged_ms": locals().get("startup_ms"),
        "post_create_converged_ms": locals().get("post_create_ms"),
        "launch_to_last_exit_ms": wall_ms,
        "fault_kill_offset_from_load_start_ms": fault.get("kill_offset_ms"),
        "election_detected_after_kill_ms": fault.get("election_detected_offset_ms"),
        "restart_offset_from_clients_exit_ms": restart_info.get("offset_from_clients_exit_ms"),
        "old_leader_restart_to_converged_ms": restart_info.get("to_converged_ms"),
        "kill_to_converged_ms": round((converged_mono - kill_mono) * 1000, 2)
        if isinstance(kill_mono, float) and isinstance(locals().get("converged_mono"), float)
        else None,
        "attempt_duration_ms": round((time.monotonic() - started) * 1000, 2),
    }
    result["started_at"] = started_at
    result["finished_at"] = now_iso()
    result["duration_ms"] = round((time.monotonic() - started) * 1000, 2)
    result["error"] = error_message
    result["traceback"] = error_trace
    result["retry_reason"] = retry_reason
    result["fault"] = fault
    result["checks_passed"] = sum(1 for check in checks if check["ok"])
    result["checks_total"] = len(checks)
    result["failures"] = [check for check in checks if not check["ok"]]
    all_checks_ok = bool(checks) and all(check["ok"] for check in checks)
    if error_message or not all_checks_ok:
        result["status"] = "FAIL"
    elif retry_reason:
        result["status"] = "RETRY"
    else:
        result["status"] = "PASS"
    if result["status"] == "PASS":
        result["retry_reason"] = None
    result["paths"]["node_logs"] = [entry["log_path"] for entry in node_entries]
    s.write_json(attempt_dir / "attempt_result.json", result)
    return result


# ── Reporting ───────────────────────────────────────────────────────────────
def _g(value, *keys, default=None):
    current = value
    for key in keys:
        if not isinstance(current, dict):
            return default
        current = current.get(key)
    return default if current is None else current


def _md_table(headers, rows):
    lines = ["| " + " | ".join(str(item) for item in headers) + " |", "|" + "|".join(["---"] * len(headers)) + "|"]
    for row in rows:
        lines.append("| " + " | ".join(str(item).replace("|", "\\|") for item in row) + " |")
    return lines


def build_report(summary):
    env = summary.get("environment") or {}
    model = summary.get("model") or {}
    attempts = summary.get("attempts") or []
    final = attempts[-1] if attempts else {}
    fault = final.get("fault") or {}
    writes = final.get("writes") or {}
    replay = final.get("replay") or {}
    readers = final.get("readers") or {}
    database = final.get("database") or {}
    convergence = final.get("convergence") or {}
    restart = final.get("restart") or {}
    workload = final.get("workload") or {}
    cfg = summary.get("config") or {}
    lines = []
    add = lines.append

    add("# 电商演示 Act 3/6 实测报告：并发故障注入与退款/重放对账")
    add("")
    add(f"- 生成时间：`{summary.get('finished_at')}`；运行目录：`{summary.get('run_dir')}`；总体结论：**{summary.get('status')}**")
    add(
        f"- 分支 / HEAD：`{env.get('git_branch')}` / `{env.get('git_head_short')}`；内核：`{env.get('kernel')}`；"
        f"Python：`{s.clip(env.get('python_version', ''), 40)}`"
    )
    add(
        f"- 默认场景：8 个 `chaos-client` 进程 ×（6 写 + 2 读）= **64 客户端线程**；220 个订单事件（含 **20** 笔交错退款）；"
        f"写 1/3 进度阈值≈{fault.get('trigger_accepted_writes')}；每个进程 `--sql-replay {replay.get('requested_per_process', cfg.get('sql_replay'))}`。"
    )
    add("")
    add("## 1. 结论")
    add("")
    if final:
        add(
            f"- 尝试次数：**{len(attempts)}**（最终尝试 `attempt_{final.get('attempt')}` 状态 **{final.get('status')}**）；"
            f"顶层检查：{sum(1 for c in summary.get('top_checks', []) if c.get('ok'))}/{len(summary.get('top_checks', []))}；"
            f"最终尝试检查：**{final.get('checks_passed')}/{final.get('checks_total')}**。"
        )
    if fault.get("injected"):
        add(
            f"- 故障：在已确认写 **{fault.get('accepted_at_kill')}/{fault.get('total_events')}** 时（负载开始后 "
            f"{fault.get('kill_offset_ms')} ms）`kill -9` 旧 leader node {fault.get('old_leader')}（pid {fault.get('old_leader_pid')}，退出码 "
            f"{fault.get('old_leader_exit_returncode')}）；剩余约 {fault.get('remaining_at_kill')} 条逻辑写，杀后仍有 {fault.get('alive_clients_after_kill')} 个客户端进程存活。"
        )
        add(
            f"- 切主：term **{fault.get('old_leader_term_before')} → {fault.get('new_term')}**，新 leader **node {fault.get('new_leader')}**，"
            f"杀后 **{fault.get('election_detected_offset_ms')} ms** 观测到新的唯一 leader。"
        )
    else:
        add(f"- 故障未注入：{fault.get('retry_reason') or '见检查项'}。")
    add(
        f"- 写入：ok **{writes.get('ok')}**，failed **{writes.get('failed')}**，unknown **{writes.get('unknown')}**；"
        f"重试 **{writes.get('retries')}** 次（涉及 {writes.get('ops_with_retries')} 条逻辑写，单条最大 attempts={writes.get('max_attempts')}）。"
    )
    add(
        f"- 同请求重放：请求 **{replay.get('requested')}**（{replay.get('processes')} 进程 × {replay.get('requested_per_process')}），"
        f"成功 **{replay.get('successes')}**，items={replay.get('items')}，唯一 request_id={replay.get('unique_request_ids')}；"
        f"数据库保持不变：**{fmt_val(replay.get('db_unchanged'))}**。"
    )
    totals = database.get("totals") or {}
    expected_totals = _g(database, "expected", "totals", default={})
    add(
        f"- 数据库终态：COUNT **{totals.get('count')}**，SUM(amount) **{totals.get('net_amount')}**，SUM(event_id) **{totals.get('event_id_sum')}**，"
        f"SUM(order_id) **{totals.get('order_id_sum')}**；负金额退款 COUNT **{_g(database, 'refund', 'count_actual')}** / SUM **{_g(database, 'refund', 'sum_actual')}**；"
        f"全表逐行等于计划：**{fmt_val(_g(database, 'full_rows', 'matches_plan'))}**（{_g(database, 'full_rows', 'returned')} 行）。"
    )
    add(
        f"- 收敛：最终 leader node {convergence.get('leader')} / term {convergence.get('term')}，三节点 commit=applied=**{convergence.get('common_commit_index')}**，"
        f"`raft_apply_lag=0`；旧 leader 重启后角色 **{convergence.get('old_leader_role_after_restart')}**，从重启到收敛 **{restart.get('to_converged_ms')} ms**。"
    )
    add(
        f"- 读者：观测 **{readers.get('observations')}** 条，ok **{readers.get('ok')}**，failed **{readers.get('failed')}**，unknown **{readers.get('unknown')}**；"
        f"按读者 COUNT 非降：**{fmt_val(readers.get('count_monotonic_ok'))}**。"
    )
    add(f"- 清理：节点/客户端进程全部退出、端口关闭、临时运行目录处理完成，详见 §12。")
    add("")

    add("## 2. 目的与判定口径")
    add("")
    add(
        "在真实三节点本地集群的 64 线程并发负载中途 `kill -9` 当前 leader，验证：客户端在切主期间用**同一 "
        "`(client_id, request_id, sql)`** 重试而不是换新请求号；新 leader 当选后全部 220 个逻辑写各生效一次；"
        "交错负金额退款完整且净额正确；每个进程在负载后再用同一请求身份重放前 N 条成功写，仍不新增行；"
        "旧 leader 从既有数据目录重启后追平日志并重新就绪；所有进程/端口/临时目录被清理。"
    )
    add("")
    add(
        "**硬性通过条件**：最终尝试与顶层检查全部通过——全部写 `status=ok` 且 failed=unknown=0、每个事件恰好一条成功历史、"
        "数据库 24 项数值聚合 + 220 行全表逐行对账等于期望账本、重放全部成功且数据库不变、三节点重启后收敛且 apply lag=0、"
        "清理完成。**读者**：解析所有观测并与客户端 summary 对账，对 ok 的 COUNT 按 `(client, reader, seq)` 断言非降；"
        "`SUM(amount)` 因退款为负**不**断言单调，只报告观测范围；若出现瞬时 failed/unknown 会在此如实计数（不静默忽略）。"
    )
    add("")

    add("## 3. 场景与步骤")
    add("")
    for index, text in enumerate(
        [
            "`ecommerce_order_model.py generate --profile smoke --seed <seed>` 生成 `plan.csv` 与 `expected_ledger.json`；再按 8 个分片 `shard`。",
            "动态空闲端口启动全新 3 节点 `bustub-replica`（独立 `/tmp` 数据/日志目录），等待 `/readyz` 与初始收敛；只执行一次 `CREATE TABLE order_events(...)` 并等待 DDL 在三节点收敛。",
            "抓取 `before` 的 `/metrics` 与 `/proc` 快照；按 25 ms 间隔错峰启动 8 个 `chaos-client --mode sql --sql-workload orders` 进程（6 写 + 2 读，每进程额外 `--sql-replay N`）。",
            "每 10 ms 解析各进程增量 `history.jsonl` 的 ok 写计数；当**全部 8 个进程都至少确认 1 条写**且已确认写 ≥ 阈值（默认 64）且仍有未确认写/存活客户端时，重新探测确认唯一 leader，对其 pid 发送 `SIGKILL`（kill -9），记录实际进度。",
            "轮询两个幸存节点 `/metrics`：等待恰好一个 LEADER、两个幸存节点 term 相同且高于旧 term、leader_id 一致；记录新 leader/term 与耗时。期间客户端持续以原请求身份重试。",
            "等待全部客户端在 `--timeout` 内退出且返回码为 0；抓取 `after_clients` 快照。",
            "用原命令、原端口、原数据目录重启被杀的旧 leader；等待三节点 `/readyz`=200 且 `raft_apply_lag=0`、commit/applied 一致、旧 leader 为 FOLLOWER；记录重启到收敛耗时。",
            "用真实 `bustub-sql-client` 执行 24 项数值聚合（总计 4、按订单类型 10、按渠道 8、负金额退款 2）与 1 项 `ORDER BY event_id` 全表查询逐行比对计划；同时校验客户端 summary/history/verification/reads。",
        ],
        start=1,
    ):
        add(f"{index}. {text}")
    add("")

    add("## 4. 参数与复现")
    add("")
    add(
        f"- seed=`{cfg.get('seed')}`，op-delay-ms=`{cfg.get('op_delay_ms')}`，fault-at-progress=`{cfg.get('fault_at_progress')}`，"
        f"sql-replay=`{cfg.get('sql_replay')}`/进程，client-timeout-ms=`{cfg.get('client_timeout_ms')}`，timeout=`{cfg.get('timeout_seconds')}` s，"
        f"max-attempts=`{cfg.get('max_attempts')}`，launch-stagger-ms=`{cfg.get('launch_stagger_ms')}`，sample-interval-ms=`{cfg.get('sample_interval_ms')}`，keep=`{cfg.get('keep')}`。"
    )
    add("")
    add("```bash")
    add("cd /mnt/c/Users/Administrator/Desktop/bustub-master")
    add(
        "python3 scripts/demo/showcase_ecommerce_fault.py --seed "
        f"{cfg.get('seed', 20261226)} --timeout {cfg.get('timeout_seconds', 180):g} --op-delay-ms {cfg.get('op_delay_ms', 250)} "
        f"--fault-at-progress {cfg.get('fault_at_progress', 64)} --sql-replay {cfg.get('sql_replay', 20)}"
    )
    add("```")
    add("")

    add("## 5. 尝试记录")
    add("")
    rows = []
    for item in attempts:
        rows.append(
            [
                item.get("attempt"),
                item.get("status"),
                s.clip(item.get("retry_reason") or item.get("error") or "", 90),
                f"{item.get('checks_passed')}/{item.get('checks_total')}",
                item.get("duration_ms"),
            ]
        )
    lines.extend(_md_table(["attempt", "状态", "重试/失败原因", "检查通过/总数", "耗时ms"], rows))
    add("")
    add("若某次尝试在故障注入前负载已经完成，该次记为 `RETRY`（使用全新集群/表重来，原因见上表），不计入最终判定。")
    add("")

    add("## 6. 故障注入与切主")
    add("")
    rows = [
        ["触发阈值（已确认写）", fault.get("trigger_accepted_writes")],
        ["杀时已确认写 / 总事件", f"{fault.get('accepted_at_kill')} / {fault.get('total_events')}（约 {round((fault.get('accepted_at_kill') or 0) * 100 / max(1, fault.get('total_events') or 1))}%）"],
        ["杀时尚未确认写", fault.get("remaining_at_kill")],
        ["杀时各进程已确认写", json.dumps(fault.get("per_client_ok_at_kill"), ensure_ascii=False)],
        ["杀前 / 杀后 存活客户端进程数", f"{fault.get('alive_clients_before_kill')} / {fault.get('alive_clients_after_kill')}"],
        ["旧 leader（node / pid / 信号 / 退出码）", f"{fault.get('old_leader')} / {fault.get('old_leader_pid')} / {fault.get('kill_signal')} / {fault.get('old_leader_exit_returncode')}"],
        ["杀时旧 leader term / commit / applied / log_last_index", f"{fault.get('old_leader_term_before')} / {fault.get('leader_commit_at_kill')} / {fault.get('leader_applied_at_kill')} / {fault.get('leader_log_last_index_at_kill')}"],
        ["kill 相对负载开始（ms）", fault.get("kill_offset_ms")],
        ["杀后旧 leader /metrics 可达", "否（连接失败）" if fault.get("old_leader_unreachable_after_kill") else "是/未测"],
        ["新 leader（node）/ 新 term", f"{fault.get('new_leader')} / {fault.get('new_term')}"],
        ["新 leader 观测耗时（相对 kill，ms）", fault.get("election_detected_offset_ms")],
        ["选举轮询次数 / 超时", f"{fault.get('election_probes')} / {fault.get('election_timeout_seconds')} s"],
    ]
    lines.extend(_md_table(["指标", "实测"], rows))
    add("")

    add("## 7. 客户端、写入与重试")
    add("")
    add(f"负载墙钟（首进程启动到最后一个客户端退出）：**{workload.get('wall_ms')} ms**；负载超时：{fmt_val(workload.get('timed_out'))}。")
    add("")
    rows = []
    read_map = {item.get("client"): item for item in (readers.get("per_process") or [])}
    for item in writes.get("per_process") or []:
        client = item.get("client")
        rd = read_map.get(client, {})
        rows.append(
            [
                client,
                item.get("plan_rows"),
                item.get("history_records"),
                item.get("ok"),
                item.get("failed"),
                item.get("unknown"),
                item.get("retries"),
                item.get("ops_with_retries"),
                item.get("max_attempts"),
                rd.get("observations"),
                rd.get("ok"),
                rd.get("failed"),
                rd.get("unknown"),
            ]
        )
    lines.extend(
        _md_table(
            ["client", "计划行", "history行", "ok", "failed", "unknown", "重试次数", "有重试的逻辑写", "最大attempts", "读者观测", "读者ok", "读者failed", "读者unknown"],
            rows,
        )
    )
    add("")
    add(
        f"- 合计：ok **{writes.get('ok')}** / failed **{writes.get('failed')}** / unknown **{writes.get('unknown')}**；重试 **{writes.get('retries')}** 次，"
        f"涉及 {writes.get('ops_with_retries')} 条逻辑写，单条最大 attempts=**{writes.get('max_attempts')}**；唯一 `request_id`={writes.get('unique_request_ids')}（=计划 event_id 集合）。"
    )
    add(f"- 成功写入的最终 term 分布：`{json.dumps(writes.get('terms_of_ok_writes'), ensure_ascii=False)}`。")
    retried = writes.get("retried_ops") or []
    if retried:
        add("")
        add(f"有重试的逻辑写（共 {len(retried)} 条，最多展示前 24 条）：")
        add("")
        rows = [
            [item.get("client"), item.get("request_id"), item.get("attempts"), item.get("node"), item.get("term"), item.get("duration_ms")]
            for item in retried[:24]
        ]
        lines.extend(_md_table(["client", "request_id=event_id", "attempts", "最终成功节点", "term", "总耗时ms"], rows))
    add("")

    add("## 8. 同请求重放（`--sql-replay`）")
    add("")
    rows = [
        [item.get("client"), item.get("expected"), item.get("requested"), item.get("successes"), item.get("attempts"), item.get("items"), fmt_val(item.get("ok"))]
        for item in replay.get("per_process") or []
    ]
    lines.extend(_md_table(["client", "期望重放", "requested", "successes", "attempts", "verification items", "全部成功且身份/SQL一致"], rows))
    add("")
    add(
        f"- 合计：requested **{replay.get('expected_requested')}**（= {replay.get('processes')} × {replay.get('requested_per_process')}），"
        f"successes **{replay.get('successes')}**，attempts {replay.get('attempts')}，items {replay.get('items')}，唯一 request_id {replay.get('unique_request_ids')}。"
    )
    add(
        f"- 重放后数据库：COUNT {_g(replay, 'observed_db_totals', 'count')}、SUM(amount) {_g(replay, 'observed_db_totals', 'net_amount')}、"
        f"SUM(event_id) {_g(replay, 'observed_db_totals', 'event_id_sum')}、SUM(order_id) {_g(replay, 'observed_db_totals', 'order_id_sum')}；"
        f"与期望账本一致：**{fmt_val(replay.get('db_unchanged'))}**（全表逐行比对同时为 {fmt_val(_g(database, 'full_rows', 'matches_plan'))}）。"
    )
    add("")

    add("## 9. 最终数据库对账（`bustub-sql-client`）")
    add("")
    rows = []
    for label, name, field in (
        ("count", "COUNT(*)", "count"),
        ("sum_amount", "SUM(amount)（净额）", "net_amount"),
        ("sum_event_id", "SUM(event_id)", "event_id_sum"),
        ("sum_order_id", "SUM(order_id)", "order_id_sum"),
    ):
        rows.append([name, totals.get(field), expected_totals.get(field), "PASS" if totals.get(field) == expected_totals.get(field) else "FAIL"])
    lines.extend(_md_table(["总计指标", "实测", "期望账本", "结果"], rows))
    add("")
    rows = []
    expected_kinds = _g(database, "expected", "by_kind", default={})
    for kind, entry in sorted((database.get("by_kind") or {}).items(), key=lambda pair: int(pair[0])):
        exp = expected_kinds.get(kind, {})
        rows.append(
            [
                f"{kind} {exp.get('name', '')}",
                entry.get("count"),
                exp.get("count"),
                entry.get("amount"),
                exp.get("amount"),
                "PASS" if entry.get("count") == exp.get("count") and entry.get("amount") == exp.get("amount") else "FAIL",
            ]
        )
    add("按订单类型（`order_kind`）：")
    add("")
    lines.extend(_md_table(["类型", "COUNT实测", "COUNT期望", "SUM(amount)实测", "SUM(amount)期望", "结果"], rows))
    add("")
    rows = []
    expected_channels = _g(database, "expected", "by_channel", default={})
    for channel, entry in sorted((database.get("by_channel") or {}).items(), key=lambda pair: int(pair[0])):
        exp = expected_channels.get(channel, {})
        rows.append(
            [
                f"{channel} {exp.get('name', '')}",
                entry.get("count"),
                exp.get("count"),
                entry.get("amount"),
                exp.get("amount"),
                "PASS" if entry.get("count") == exp.get("count") and entry.get("amount") == exp.get("amount") else "FAIL",
            ]
        )
    add("按渠道（`channel`）：")
    add("")
    lines.extend(_md_table(["渠道", "COUNT实测", "COUNT期望", "SUM(amount)实测", "SUM(amount)期望", "结果"], rows))
    add("")
    refund = database.get("refund") or {}
    full_rows = database.get("full_rows") or {}
    add(
        f"- 退款：负金额行 COUNT **{refund.get('count_actual')}**（期望 {refund.get('count_expected')}），带符号 SUM **{refund.get('sum_actual')}**（期望 {refund.get('sum_expected')}）；"
        f"20 笔退款 event_id：`{refund.get('event_ids')}`；由全表逐行比对确认 20 笔且金额各自与计划一致：**{fmt_val(refund.get('all_present_with_expected_amounts'))}**。"
    )
    add(
        f"- 全表：`SELECT event_id, order_id, order_kind, channel, amount FROM order_events ORDER BY event_id;` 返回 **{full_rows.get('returned')}** 行，"
        f"与 `plan.csv` 排序后 220 行逐元组相等：**{fmt_val(full_rows.get('matches_plan'))}**，重复 event_id：{len(full_rows.get('duplicates') or [])}；"
        f"missing/unexpected/mismatch 示例数：{len(full_rows.get('missing_examples') or [])}/{len(full_rows.get('unexpected_examples') or [])}/{len(full_rows.get('mismatch_examples') or [])}。"
    )
    add(f"- SQL 查询：{database.get('numeric_queries')} 项数值聚合 + 1 项全表查询，全部通过：**{fmt_val(database.get('all_queries_ok'))}**（原始 stdout/stderr 位于 `{final.get('paths', {}).get('sql_dir')}`）。")
    add("")

    add("## 10. 收敛、旧 leader 重启与遥测")
    add("")
    add(
        f"- 初始：leader node {_g(final, 'cluster', 'initial_leader')}，term {_g(final, 'cluster', 'initial_term')}，DDL 后基线 commit/applied = {_g(final, 'cluster', 'baseline_commit_after_ddl')}。"
    )
    add(
        f"- 故障后：旧 leader node {fault.get('old_leader')} 被杀；新 leader node {fault.get('new_leader')}，term {fault.get('new_term')}。"
        f"客户端全部退出后幸存节点 commit 最大值={convergence.get('after_clients_survivor_commits')}"
        f"（两个幸存节点瞬时一致的值={convergence.get('after_clients_survivor_commit_common')}；若为 n/a 表示快照时其中一节点尚落后几条，"
        f"以最大值为下界，最终收敛值应不低于它）。"
    )
    add(
        f"- 重启：旧 leader 以新 pid **{restart.get('pid')}** 从原数据目录/原端口/原命令行重启；三节点 `/readyz` 最新状态 "
        f"`{json.dumps({k: v.get('http_status') for k, v in (convergence.get('final_readyz') or {}).items()}, ensure_ascii=False)}`；"
        f"重启→收敛 **{restart.get('to_converged_ms')} ms**；kill→收敛 **{(final.get('timings') or {}).get('kill_to_converged_ms')} ms**。"
    )
    add("")
    rows = []
    for node in convergence.get("nodes") or []:
        rows.append(
            [
                node.get("node"),
                node.get("role"),
                node.get("leader_id"),
                node.get("term"),
                node.get("commit_index"),
                node.get("last_applied"),
                node.get("apply_lag"),
                node.get("log_last_index"),
            ]
        )
    lines.extend(_md_table(["node", "role", "leader_id", "term", "commit", "applied", "apply_lag", "log_last_index"], rows))
    add("")
    accounting = convergence.get("log_accounting") or {}
    if accounting:
        add(
            f"- 日志账目：DDL 后基线 commit={accounting.get('baseline_commit_after_ddl')} + 220 条逻辑写 + 1 条新 leader no-op = "
            f"{accounting.get('commit_without_duplicate_proposals')}；最终 commit={accounting.get('final_common_commit')}；"
            f"多出的日志条目={accounting.get('extra_log_entries_beyond_one_copy_each')}（重试/重放的同请求重复提案在 apply 时被去重，不产生额外行）。"
        )
    timeline = _g(final, "telemetry", "timeline", "summary", default={})
    if timeline:
        add(
            f"- 时间线采样：{timeline.get('sample_count')} 次（首/末 t_ms={timeline.get('first_t_ms')}/{timeline.get('last_t_ms')}），"
            f"观测到的 leader 变化：`{json.dumps(timeline.get('leader_transitions'), ensure_ascii=False)}`；采样期间最大 `raft_apply_lag`={timeline.get('max_apply_lag_observed')}。"
        )
    deltas = _g(final, "telemetry", "deltas", default={})
    if deltas:
        add("")
        add("服务端计数增量（`after_converged` − `before`；被杀重启节点内存计数归零，故为 n/a）：")
        add("")
        rows = []
        for node_id, item in sorted(deltas.items(), key=lambda pair: int(pair[0])):
            delta = item.get("delta") or {}
            rows.append(
                [
                    node_id,
                    fmt_val(delta.get("commit_index")),
                    fmt_val(delta.get("write_total")),
                    fmt_val(delta.get("select_total")),
                    fmt_val(delta.get("error_total")),
                    fmt_val(delta.get("wal_fsync_total")),
                    fmt_val(delta.get("appends_total")),
                    "是" if item.get("counters_reset_on_restart") else "否",
                ]
            )
        lines.extend(_md_table(["node", "Δcommit", "Δsql_write_total", "Δsql_select_total", "Δsql_error_total", "Δwal_fsync_total", "Δraft_appends_total", "重启计数归零"], rows))
    add("")

    add("## 11. 读者观测（COUNT 非降；SUM 不要求单调）")
    add("")
    add(
        f"- 合计 **{readers.get('observations')}** 条：ok **{readers.get('ok')}**（live {readers.get('live_ok')} / final {readers.get('final_ok')}），"
        f"failed **{readers.get('failed')}**，unknown **{readers.get('unknown')}**；读者重试 {readers.get('retries')} 次，单条最大 attempts={readers.get('max_attempts')}；"
        f"final COUNT ok {readers.get('final_count_ok')} 条、final SUM ok {readers.get('final_sum_ok')} 条。"
    )
    add(
        f"- ok 的 COUNT 观测范围 **{readers.get('count_min')} … {readers.get('count_max')}**；ok 的 SUM 观测范围 **{readers.get('sum_min')} … {readers.get('sum_max')}**（不单调，仅报告）；"
        f"按读者 COUNT 非降：**{fmt_val(readers.get('count_monotonic_ok'))}**（回退 {len(readers.get('count_regressions') or [])} 次）。"
    )
    if readers.get("non_ok_examples"):
        add(f"- 非 ok 观测示例（前 {len(readers.get('non_ok_examples'))} 条）：`{json.dumps(readers.get('non_ok_examples'), ensure_ascii=False)}`。")
    add("")
    if readers.get("per_reader"):
        rows = []
        for item in readers.get("per_reader") or []:
            rows.append(
                [
                    item.get("client"),
                    item.get("reader"),
                    item.get("observations"),
                    item.get("ok"),
                    item.get("failed"),
                    item.get("unknown"),
                    item.get("retries"),
                    item.get("max_attempts"),
                    f"{item.get('count_min')}…{item.get('count_max')}",
                    item.get("sum_ok"),
                    f"{item.get('sum_min')}…{item.get('sum_max')}",
                    item.get("final_count"),
                    item.get("final_sum"),
                    fmt_val(item.get("count_monotonic_ok")),
                ]
            )
        lines.extend(
            _md_table(
                ["client", "reader", "观测", "ok", "failed", "unknown", "重试", "最大attempts", "ok COUNT 范围", "SUM ok 条数", "ok SUM 范围", "final COUNT", "final SUM", "COUNT非降"],
                rows,
            )
        )
    add("")

    add("## 12. 清理")
    add("")
    cleanup = final.get("cleanup") or {}
    temp_cleanup = summary.get("temp_root_cleanup") or {}
    rows = [
        ["尝试节点进程全部停止（含被 kill 与重启进程）", fmt_val(cleanup.get("nodes_stopped"))],
        ["遗留 replica 进程 pid", str(cleanup.get("leftover_processes"))],
        ["端口（3 Raft + 3 metrics）关闭", fmt_val(cleanup.get("ports_closed"))],
        ["清理后仍打开的端口", str(cleanup.get("open_ports_after"))],
        ["运行数据目录（--keep 时保留）", f"kept={cleanup.get('runtime_dir_kept')} removed={cleanup.get('runtime_removed')} exists_after={cleanup.get('runtime_exists_after')} ok={cleanup.get('runtime_ok')}"],
        ["遗留 chaos-client 进程", str(final.get("leftover_client_pids"))],
        ["临时根目录", f"keep={temp_cleanup.get('keep')} removed={temp_cleanup.get('temp_root_removed')} exists_after={temp_cleanup.get('temp_root_exists_after')} leftover={temp_cleanup.get('leftover_processes')} ok={temp_cleanup.get('ok')}"],
    ]
    lines.extend(_md_table(["清理项", "结果"], rows))
    add("")

    add("## 13. 检查项")
    add("")
    add(f"- 最终尝试：**{final.get('checks_passed')}/{final.get('checks_total')}** 通过；顶层：{sum(1 for c in summary.get('top_checks', []) if c.get('ok'))}/{len(summary.get('top_checks', []))} 通过。")
    failures = list(final.get("failures") or [])
    top_failures = [check for check in summary.get("top_checks") or [] if not check.get("ok")]
    if final.get("status") != "PASS" and not failures and not top_failures:
        add(
            f"- 最终尝试状态为 **{final.get('status')}**：{final.get('retry_reason') or final.get('error') or '故障未注入/负载提前完成'}。"
        )
    if failures or top_failures:
        add("")
        add("未通过的检查：")
        add("")
        for check in failures + top_failures:
            add(f"- `{check.get('name')}`：{s.clip(check.get('detail', ''), 500)}")
    if final.get("error"):
        add(f"- 执行异常：`{final.get('error')}`")
    if final.get("warnings"):
        add("")
        add("警告（不构成硬性失败，但如实记录）：")
        add("")
        for warning in final.get("warnings") or []:
            add(f"- {warning}")
    add("")

    add("## 14. 证据文件")
    add("")
    add(f"- 汇总：`{summary.get('run_dir')}/fault_summary.json`、`{summary.get('run_dir')}/fault_report.md`；模型：`{summary.get('run_dir')}/model/`（plan.csv、expected_ledger.json）。")
    if final:
        add(f"- 最终尝试：`{final.get('paths', {}).get('attempt_dir')}` —— `attempt_result.json`、`database_results.json`、`attempt_config.json`、`node_<i>.log`、`node_<i>.restart.log`、`shards/`、`sql/`、`metrics/`（before / at_kill / after_election / after_clients / after_converged 原始 `/metrics` 与 JSON、`resources_*.json`、`timeline.json`）。")
        add(f"- 每个客户端：`attempt_dir/client_<i>/` 下 `history.jsonl`、`reads.jsonl`、`summary.json`、`verification.json`（含全部重放 items）及 stdout/stderr 日志。")
    add("")

    add("## 15. 限制与边界")
    add("")
    for text in [
        "单机 WSL2 上的 3 节点本地回环集群；只注入一次 leader `kill -9`，不是网络分区、磁盘故障、多节点同时故障或动态成员变更测试，也不包含 PITR。",
        "220 个事件、64 个客户端线程、秒级负载的功能性演示；数字只描述本次运行，**不是容量基准**，不能外推吞吐或扩展性结论。",
        "SQL 仅使用已验证的子集：单表 5 列、`COUNT(*)`/`SUM(col)`、单列等值或 `amount < 0` 的 `WHERE`、以及 `ORDER BY event_id` 全列查询；不做 JOIN/子查询/事务测试。",
        "`SUM(amount)` 含负金额退款，运行期间**不保证单调**；只对每个读者 ok 的 COUNT 断言非降，且读者的 final 观测可能早于全局完成，全局事实以数据库聚合 + 期望账本为准。",
        "重试与 `--sql-replay` 必须复用同一 `(client_id, request_id, sql)`；用新 request_id 重复插入已存在主键会触发节点 fence，本脚本从不这样做。",
        "重试/重放的同请求重复提案会作为日志条目追加并在 apply 时去重（`extra_log_entries_beyond_one_copy_each`），所以 commit index 高于“DDL + 220 写 + 1 no-op”；行数仍严格为 220。这是服务端去重语义的如实记录，不是重复行。",
        "若负载恰好在注入前完成，脚本会用全新集群/表自动重试（最多 `--max-attempts` 次），并在尝试记录中写明原因；读者若出现瞬时 failed/unknown，会如实统计并列为警告，而不是静默忽略。",
    ]:
        add(f"- {text}")
    add("")
    return "\n".join(lines)


def compact_summary(summary):
    attempts = summary.get("attempts") or []
    final = attempts[-1] if attempts else {}
    fault = final.get("fault") or {}
    writes = final.get("writes") or {}
    replay = final.get("replay") or {}
    database = final.get("database") or {}
    readers = final.get("readers") or {}
    convergence = final.get("convergence") or {}
    cleanup = final.get("cleanup") or {}
    top_checks = summary.get("top_checks") or []
    return {
        "schema": summary.get("schema"),
        "status": summary.get("status"),
        "run_dir": summary.get("run_dir"),
        "attempts": len(attempts),
        "final_attempt": final.get("attempt"),
        "fault": {
            "injected": fault.get("injected"),
            "old_leader": fault.get("old_leader"),
            "new_leader": fault.get("new_leader"),
            "term_before": fault.get("old_leader_term_before"),
            "term_after": fault.get("new_term"),
            "accepted_at_kill": fault.get("accepted_at_kill"),
            "total_events": fault.get("total_events"),
            "remaining_at_kill": fault.get("remaining_at_kill"),
            "kill_offset_ms": fault.get("kill_offset_ms"),
            "election_detected_offset_ms": fault.get("election_detected_offset_ms"),
        },
        "writes": {
            "ok": writes.get("ok"),
            "failed": writes.get("failed"),
            "unknown": writes.get("unknown"),
            "retries": writes.get("retries"),
            "ops_with_retries": writes.get("ops_with_retries"),
            "max_attempts": writes.get("max_attempts"),
        },
        "replay": {
            "requested": replay.get("requested"),
            "successes": replay.get("successes"),
            "db_unchanged": replay.get("db_unchanged"),
        },
        "database": {
            "count": _g(database, "totals", "count"),
            "net_amount": _g(database, "totals", "net_amount"),
            "event_id_sum": _g(database, "totals", "event_id_sum"),
            "order_id_sum": _g(database, "totals", "order_id_sum"),
            "refund_count": _g(database, "refund", "count_actual"),
            "refund_sum": _g(database, "refund", "sum_actual"),
            "full_rows_match": _g(database, "full_rows", "matches_plan"),
        },
        "readers": {
            "observations": readers.get("observations"),
            "ok": readers.get("ok"),
            "failed": readers.get("failed"),
            "unknown": readers.get("unknown"),
        },
        "convergence": {
            "ok": convergence.get("ok"),
            "leader": convergence.get("leader"),
            "term": convergence.get("term"),
            "commit": convergence.get("common_commit_index"),
            "applied": convergence.get("common_applied_index"),
            "old_leader_role": convergence.get("old_leader_role_after_restart"),
        },
        "cleanup_ok": bool(
            cleanup.get("nodes_stopped")
            and cleanup.get("ports_closed")
            and not cleanup.get("leftover_processes")
            and not final.get("leftover_client_pids")
            and _g(summary, "temp_root_cleanup", "ok", default=False)
        ),
        "checks_passed": final.get("checks_passed"),
        "checks_total": final.get("checks_total"),
        "top_checks_passed": sum(1 for check in top_checks if check.get("ok")),
        "top_checks_total": len(top_checks),
    }


def print_human_summary(summary):
    compact = compact_summary(summary)
    print(f"[fault] status={compact['status']} attempts={compact['attempts']} final_attempt={compact['final_attempt']} "
          f"checks={compact['checks_passed']}/{compact['checks_total']} top_checks={compact['top_checks_passed']}/{compact['top_checks_total']}")
    fault = compact["fault"]
    print(f"[fault] injected={fault['injected']} old_leader={fault['old_leader']} new_leader={fault['new_leader']} "
          f"term {fault['term_before']}->{fault['term_after']} accepted_at_kill={fault['accepted_at_kill']}/{fault['total_events']} "
          f"kill_offset_ms={fault['kill_offset_ms']} election_detected_ms={fault['election_detected_offset_ms']}")
    writes = compact["writes"]
    print(f"[fault] writes ok={writes['ok']} failed={writes['failed']} unknown={writes['unknown']} retries={writes['retries']} "
          f"ops_with_retries={writes['ops_with_retries']} max_attempts={writes['max_attempts']}")
    replay = compact["replay"]
    print(f"[fault] replay requested={replay['requested']} successes={replay['successes']} db_unchanged={replay['db_unchanged']}")
    db = compact["database"]
    print(f"[fault] db count={db['count']} net={db['net_amount']} event_id_sum={db['event_id_sum']} order_id_sum={db['order_id_sum']} "
          f"refund_count={db['refund_count']} refund_sum={db['refund_sum']} full_rows_match={db['full_rows_match']}")
    readers = compact["readers"]
    print(f"[fault] readers observations={readers['observations']} ok={readers['ok']} failed={readers['failed']} unknown={readers['unknown']}")
    conv = compact["convergence"]
    print(f"[fault] convergence ok={conv['ok']} leader={conv['leader']} term={conv['term']} commit={conv['commit']} applied={conv['applied']} "
          f"old_leader_role={conv['old_leader_role']} cleanup_ok={compact['cleanup_ok']}")
    print(f"[fault] run_dir={compact['run_dir']}")
    if summary.get("status") != "PASS":
        for check in (summary.get("top_checks") or []):
            if not check.get("ok"):
                print(f"[fault] TOP CHECK FAILED {check.get('name')}: {s.clip(check.get('detail', ''), 300)}")
        for attempt in summary.get("attempts") or []:
            if attempt.get("status") != "PASS":
                for check in attempt.get("failures") or []:
                    print(f"[fault] CHECK FAILED attempt {attempt.get('attempt')} {check.get('name')}: {s.clip(check.get('detail', ''), 300)}")
    print(f"[fault] report: {summary.get('run_dir')}/fault_report.md")


# ── Main ────────────────────────────────────────────────────────────────────
def add_model_expected_shape_check(model_info, top_checks):
    ledger = model_info["expected"]
    rows = model_info["plan_rows"]
    amounts = [row[4] for row in rows.values()]
    totals = ledger["totals"]
    refund_rows = [row for row in rows.values() if row[4] < 0]
    positives = sum(amount for amount in amounts if amount > 0)
    negatives = sum(amount for amount in amounts if amount < 0)
    checks_detail = {
        "count": len(rows),
        "refund_count": len(refund_rows),
        "gross": positives,
        "refund_sum": negatives,
        "net": sum(amounts),
        "event_id_sum": sum(row[0] for row in rows.values()),
        "order_id_sum": sum(row[1] for row in rows.values()),
    }
    ok = (
        len(rows) == 220
        and len(rows) == totals["count"] == ledger["row_count"]
        and len(refund_rows) == 20 == ledger.get("refund_count")
        and positives == totals["gross_amount"]
        and negatives == totals["refund_amount"]
        and sum(amounts) == totals["net_amount"]
        and checks_detail["event_id_sum"] == totals["event_id_sum"]
        and checks_detail["order_id_sum"] == totals["order_id_sum"]
        and len(refund_rows) == ledger["by_kind"].get("5", {}).get("count")
        and negatives == ledger["by_kind"].get("5", {}).get("amount")
    )
    s.add_check(
        top_checks,
        "model.expected_shape",
        ok,
        detail=f"smoke profile: 220 events, 20 negative-amount refunds expected; plan-derived={checks_detail}; ledger totals={totals}; by_kind[5]={ledger['by_kind'].get('5')}",
    )
    return {
        "profile": PROFILE,
        "seed": model_info["seed"],
        "row_count": len(rows),
        "refund_count": len(refund_rows),
        "refund_event_ids": [row[0] for row in refund_rows],
        "plan_derived": checks_detail,
        "totals": totals,
        "by_kind": ledger["by_kind"],
        "by_channel": ledger["by_channel"],
        "plan_sha256": model_info["plan_sha256"],
        "ledger_sha256": model_info["ledger_sha256"],
        "plan_path": model_info["plan_path"],
        "ledger_path": model_info["ledger_path"],
    }


def build_parser():
    parser = argparse.ArgumentParser(
        description=(
            "Act 3/6 e-commerce showcase: 64-thread concurrent load, SIGKILL the leader mid-flight at ~1/3 respected "
            "writes, verify retries/refunds/replay/dedup/convergence on a fresh 3-node WSL cluster."
        )
    )
    parser.add_argument("--seed", type=int, default=DEFAULT_SEED, help=f"order model seed (default {DEFAULT_SEED})")
    parser.add_argument("--out-root", default=None, help="evidence root (default <repo>/artifacts/ecommerce-showcase)")
    parser.add_argument("--keep", action="store_true", help="keep per-attempt /tmp runtime data directories")
    parser.add_argument("--timeout", type=float, default=DEFAULT_TIMEOUT_SECONDS, help="client workload timeout in seconds")
    parser.add_argument("--op-delay-ms", type=int, default=DEFAULT_OP_DELAY_MS, help="chaos-client think time per operation (ms)")
    parser.add_argument("--fault-at-progress", type=int, default=DEFAULT_FAULT_AT_PROGRESS, help="SIGKILL the leader once >= this many writes are acknowledged and all client processes have started")
    parser.add_argument("--sql-replay", type=int, default=DEFAULT_SQL_REPLAY, help="per-process --sql-replay N (same-request dedup replay)")
    parser.add_argument("--client-timeout-ms", type=int, default=DEFAULT_CLIENT_TIMEOUT_MS, help="chaos-client per-operation retry deadline (ms)")
    parser.add_argument("--max-attempts", type=int, default=DEFAULT_MAX_ATTEMPTS, help="retry the fault attempt with a fresh cluster if the workload finishes before injection")
    parser.add_argument("--processes", type=int, default=DEFAULT_PROCESSES, help="chaos-client processes (default 8)")
    parser.add_argument("--writers", type=int, default=DEFAULT_WRITERS, help="writer threads per process (default 6)")
    parser.add_argument("--readers", type=int, default=DEFAULT_READERS, help="reader threads per process (default 2)")
    parser.add_argument("--launch-stagger-ms", type=float, default=DEFAULT_LAUNCH_STAGGER_MS, help="delay between client process launches (ms)")
    parser.add_argument("--sample-interval-ms", type=float, default=DEFAULT_SAMPLE_INTERVAL_MS, help="timeline /metrics sampling interval during the workload (ms)")
    parser.add_argument("--catchup-timeout", type=float, default=CATCHUP_TIMEOUT_SECONDS, help="seconds to wait for old-leader restart and convergence")
    parser.add_argument("--ci", action="store_true", help="print exactly one compact JSON line on stdout")
    return parser


def validate_args(parser, args):
    def need(condition, message):
        if not condition:
            parser.error(message)

    need(args.processes >= 1, "--processes must be >= 1")
    need(args.writers >= 1, "--writers must be >= 1 (orders workload requires writers)")
    need(args.readers >= 0, "--readers must be >= 0")
    need(args.processes <= 16, "--processes must be <= 16 (model shard limit)")
    need(args.op_delay_ms >= 0, "--op-delay-ms must be >= 0")
    need(args.timeout > 0, "--timeout must be > 0")
    need(args.client_timeout_ms >= 1000, "--client-timeout-ms must be >= 1000")
    need(1 <= args.fault_at_progress <= 219, "--fault-at-progress must be within 1..219 for the 220-event smoke plan")
    need(args.sql_replay >= 0, "--sql-replay must be >= 0")
    need(args.max_attempts >= 1, "--max-attempts must be >= 1")
    need(args.launch_stagger_ms >= 0, "--launch-stagger-ms must be >= 0")
    need(args.sample_interval_ms >= 20, "--sample-interval-ms must be >= 20")
    need(args.catchup_timeout > 0, "--catchup-timeout must be > 0")
    if args.processes * (args.writers + args.readers) != 64:
        print(
            f"[fault] note: total client threads = {args.processes * (args.writers + args.readers)} (documented default is 64)",
            file=sys.stderr,
        )


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    validate_args(parser, args)
    out_root = resolve_out_root(args.out_root)
    run_dir, stamp = make_run_dir(out_root)
    started = time.monotonic()
    top_checks = []
    summary = {
        "schema": SCHEMA,
        "status": "FAIL",
        "run_dir": str(run_dir),
        "run_stamp": stamp,
        "started_at": now_iso(),
        "finished_at": None,
        "duration_ms": None,
        "config": {
            "seed": args.seed,
            "out_root": str(out_root),
            "keep": args.keep,
            "timeout_seconds": args.timeout,
            "op_delay_ms": args.op_delay_ms,
            "fault_at_progress": args.fault_at_progress,
            "sql_replay": args.sql_replay,
            "client_timeout_ms": args.client_timeout_ms,
            "max_attempts": args.max_attempts,
            "processes": args.processes,
            "writers_per_process": args.writers,
            "readers_per_process": args.readers,
            "threads_total": args.processes * (args.writers + args.readers),
            "launch_stagger_ms": args.launch_stagger_ms,
            "sample_interval_ms": args.sample_interval_ms,
            "catchup_timeout_seconds": args.catchup_timeout,
            "ci": args.ci,
        },
        "environment": None,
        "model": None,
        "top_checks": top_checks,
        "attempts": [],
        "final_attempt": None,
        "temp_root_cleanup": None,
        "failures": [],
    }
    temp_root = None
    try:
        summary["environment"] = s.collect_environment()
        model_info = s.prepare_model(args, run_dir, top_checks)
        if model_info is None:
            raise RuntimeError("order model generation/validation failed; see top_checks")
        summary["model"] = add_model_expected_shape_check(model_info, top_checks)
        temp_root = Path(tempfile.mkdtemp(prefix="ecommerce-showcase-fault-"))
        for attempt_idx in range(1, args.max_attempts + 1):
            attempt = run_attempt(attempt_idx, args, run_dir, temp_root, model_info)
            summary["attempts"].append(attempt)
            if args.ci:
                print(
                    f"[fault] attempt {attempt_idx}: status={attempt['status']} checks={attempt['checks_passed']}/{attempt['checks_total']} "
                    f"retry_reason={attempt.get('retry_reason') or '-'}",
                    file=sys.stderr,
                )
            if attempt["status"] == "RETRY" and attempt_idx < args.max_attempts:
                continue
            break
        summary["final_attempt"] = len(summary["attempts"])
    except Exception as exc:
        s.add_check(top_checks, "run.no_exception", False, detail=f"{type(exc).__name__}: {exc} :: {s.clip(traceback.format_exc(), 600)}")
        summary["failures"].append(f"{type(exc).__name__}: {exc}")
    finally:
        if temp_root is not None:
            temp_cleanup = s.cleanup_temp_root(temp_root, args.keep)
            summary["temp_root_cleanup"] = temp_cleanup
            s.add_check(
                top_checks,
                "cleanup.temp_root",
                bool(temp_cleanup.get("ok")),
                detail=(
                    f"temp_root={temp_cleanup.get('temp_root')} keep={temp_cleanup.get('keep')} removed={temp_cleanup.get('temp_root_removed')} "
                    f"exists_after={temp_cleanup.get('temp_root_exists_after')} leftover_processes={temp_cleanup.get('leftover_processes')}"
                ),
            )
        attempts = summary["attempts"]
        final = attempts[-1] if attempts else None
        top_ok = bool(top_checks) and all(check["ok"] for check in top_checks)
        final_ok = bool(final and final.get("status") == "PASS")
        summary["status"] = "PASS" if (top_ok and final_ok and len(attempts) > 0) else "FAIL"
        summary["finished_at"] = now_iso()
        summary["duration_ms"] = round((time.monotonic() - started) * 1000, 2)
        summary["final_attempt"] = len(attempts) if attempts else None
        if final is not None:
            summary["totals"] = {
                "checks_passed": int(final.get("checks_passed") or 0) + sum(1 for check in top_checks if check["ok"]),
                "checks_total": int(final.get("checks_total") or 0) + len(top_checks),
                "top_checks_passed": sum(1 for check in top_checks if check["ok"]),
                "top_checks_total": len(top_checks),
                "attempts": len(attempts),
            }
            if summary["status"] != "PASS":
                summary["failures"] = [check["name"] for check in (final.get("failures") or [])] + [
                    check["name"] for check in top_checks if not check["ok"]
                ]
        else:
            summary["totals"] = {"checks_passed": 0, "checks_total": len(top_checks), "top_checks_passed": sum(1 for check in top_checks if check["ok"]), "top_checks_total": len(top_checks), "attempts": 0}
            summary["failures"] = [check["name"] for check in top_checks if not check["ok"]] or ["no attempt completed"]
        s.write_json(run_dir / "fault_summary.json", summary)
        s.write_text(run_dir / "fault_report.md", build_report(summary))

    if args.ci:
        print(json.dumps(compact_summary(summary), ensure_ascii=False, separators=(",", ":")))
    else:
        print_human_summary(summary)
    return 0 if summary["status"] == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
