#!/usr/bin/env python3
"""Minimal multi-process startup ladder smoke for the e-commerce order-events demo.

Python 3 standard library only.  This is the permanent minimal orchestration
prototype for historical Step 3 (a preparation-stage startup smoke, not one
of the current Acts 1–6; the formal scale script is Act 2).

For each tier (8 / 32 / 64 client threads) this script:
  1. Starts a fresh local 3-node WSL ``bustub-replica`` cluster on dynamically
     chosen loopback ports (3 Raft + 3 metrics), waits for /readyz, leader and
     converged Raft indices, creates ``order_events`` exactly once and waits
     for the DDL to apply on all three nodes.
  2. Shards the deterministic order plan across the tier's client processes and
     launches all real ``chaos-client`` processes concurrently with
     ``--mode sql --sql-workload orders`` (no --sql-setup, no fault injection).
  3. Validates processes, per-shard writes, unique events, database aggregates
     against expected_ledger.json, final Raft convergence, and reader output.
  4. Stops clients and nodes (SIGTERM then SIGKILL fallback), verifies no
     bustub-replica process from this run and all six ports are closed, and
     removes runtime data dirs unless --keep is given.

Evidence is always written under:
    <out-root>/smoke_<YYYYmmdd_HHMMSS>/

Exit code is 0 iff every tier and every top-level check passes.
"""

from __future__ import annotations

import argparse
import csv
import hashlib
import json
import math
import os
import platform
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from datetime import datetime
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
MODEL_SCRIPT = ROOT / "scripts" / "demo" / "ecommerce_order_model.py"
REPLICA_BIN = ROOT / "build-linux" / "bin" / "bustub-replica"
SQL_CLIENT_BIN = ROOT / "build-linux" / "bin" / "bustub-sql-client"
CHAOS_CLIENT_BIN = ROOT / "build-linux" / "bin" / "chaos-client"
DEFAULT_OUT_ROOT = ROOT / "artifacts" / "ecommerce-startup"

PROFILE = "smoke"
PLAN_HEADER = ("event_id", "order_id", "order_kind", "channel", "amount")
DDL = (
    "CREATE TABLE order_events(event_id INT PRIMARY KEY, order_id INT, "
    "order_kind INT, channel INT, amount INT);"
)

TIERS = (
    {"threads": 8, "processes": 2, "writers_per_process": 3, "readers_per_process": 1},
    {"threads": 32, "processes": 4, "writers_per_process": 6, "readers_per_process": 2},
    {"threads": 64, "processes": 8, "writers_per_process": 6, "readers_per_process": 2},
)

READY_TIMEOUT_SECONDS = 30.0
CONVERGE_TIMEOUT_SECONDS = 30.0
SQL_TIMEOUT_SECONDS = 30.0
SHUTDOWN_GRACE_SECONDS = 5.0
DEFAULT_TIMEOUT_SECONDS = 180.0
CLIENT_OP_TIMEOUT_MS = 15000
CLIENT_OP_DELAY_MS = 10

METRIC_NAMES = (
    "raft_role",
    "raft_leader_id",
    "raft_term",
    "raft_log_last_index",
    "raft_commit_index",
    "raft_last_applied",
    "raft_apply_lag",
)
ROLE_NAMES = {0: "FOLLOWER", 1: "CANDIDATE", 2: "LEADER"}
INT_RE = re.compile(r"-?[0-9]+")
_HTTP_OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))


# ── Small utilities ─────────────────────────────────────────────────────────
def now_iso():
    return datetime.now().astimezone().isoformat(timespec="seconds")


def clip(text, limit=500):
    text = "" if text is None else str(text)
    if len(text) <= limit:
        return text
    return text[: max(0, limit - 3)] + "..."


def write_text(path, text):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="\n") as fh:
        fh.write(text)


def write_json(path, obj):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="\n") as fh:
        json.dump(obj, fh, ensure_ascii=False, indent=2)
        fh.write("\n")


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, "rb") as fh:
        for block in iter(lambda: fh.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def add_check(checks, name, ok, detail="", expected=None, actual=None):
    record = {"name": name, "ok": bool(ok)}
    if detail:
        record["detail"] = str(detail)
    if expected is not None:
        record["expected"] = expected
    if actual is not None:
        record["actual"] = actual
    checks.append(record)
    return bool(ok)


def load_jsonl(path):
    records = []
    errors = []
    path = Path(path)
    if not path.exists():
        return records, [f"missing file: {path}"]
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as fh:
            for lineno, line in enumerate(fh, start=1):
                text = line.strip()
                if not text:
                    continue
                try:
                    obj = json.loads(text)
                except json.JSONDecodeError as exc:
                    errors.append(f"line {lineno}: invalid JSON: {exc}")
                    continue
                if not isinstance(obj, dict):
                    errors.append(f"line {lineno}: expected JSON object")
                    continue
                records.append(obj)
    except OSError as exc:
        errors.append(f"cannot read {path}: {exc}")
    return records, errors


def load_json_file(path):
    try:
        with open(path, "r", encoding="utf-8") as fh:
            return json.load(fh), None
    except (OSError, json.JSONDecodeError) as exc:
        return None, f"{type(exc).__name__}: {exc}"


def run_logged_command(cmd, stdout_path, stderr_path, timeout=60.0, cwd=ROOT):
    cmd = [str(part) for part in cmd]
    stdout_path = Path(stdout_path)
    stderr_path = Path(stderr_path)
    stdout_path.parent.mkdir(parents=True, exist_ok=True)
    stderr_path.parent.mkdir(parents=True, exist_ok=True)
    started = time.monotonic()
    timed_out = False
    try:
        cp = subprocess.run(
            cmd,
            cwd=str(cwd),
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=timeout,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        returncode = cp.returncode
        stdout = cp.stdout or ""
        stderr = cp.stderr or ""
    except subprocess.TimeoutExpired as exc:
        timed_out = True
        returncode = None
        stdout = exc.stdout or ""
        stderr = exc.stderr or ""
        if isinstance(stdout, bytes):
            stdout = stdout.decode("utf-8", errors="replace")
        if isinstance(stderr, bytes):
            stderr = stderr.decode("utf-8", errors="replace")
    write_text(stdout_path, stdout)
    write_text(stderr_path, stderr)
    return {
        "command": cmd,
        "returncode": returncode,
        "timed_out": timed_out,
        "duration_ms": round((time.monotonic() - started) * 1000),
        "stdout": stdout,
        "stderr": stderr,
        "stdout_path": str(stdout_path),
        "stderr_path": str(stderr_path),
    }


# ── Deterministic model / plan helpers ──────────────────────────────────────
def parse_plan_csv(path):
    path = Path(path)
    rows = {}
    with open(path, "r", encoding="utf-8", newline="") as fh:
        reader = csv.reader(fh)
        header = next(reader, None)
        if header is None:
            raise ValueError(f"{path}: empty CSV, missing header")
        if tuple(header) != PLAN_HEADER:
            raise ValueError(f"{path}: bad header: {header!r}")
        for lineno, record in enumerate(reader, start=2):
            if len(record) != len(PLAN_HEADER):
                raise ValueError(f"{path}:{lineno}: expected 5 columns, got {len(record)}")
            values = []
            for name, text in zip(PLAN_HEADER, record):
                if not INT_RE.fullmatch(text):
                    raise ValueError(f"{path}:{lineno}: {name} is not an integer: {text!r}")
                values.append(int(text))
            event_id = values[0]
            if event_id in rows:
                raise ValueError(f"{path}:{lineno}: duplicate event_id {event_id}")
            rows[event_id] = tuple(values)
    return rows


def validate_ledger_shape(ledger):
    errors = []
    if not isinstance(ledger, dict):
        return ["ledger must be a JSON object"]
    for key in ("profile", "seed", "row_count", "totals", "by_kind", "by_channel"):
        if key not in ledger:
            errors.append(f"missing key {key}")
    totals = ledger.get("totals")
    if not isinstance(totals, dict):
        errors.append("totals must be an object")
    else:
        for key in ("count", "gross_amount", "refund_amount", "net_amount", "event_id_sum", "order_id_sum"):
            if not isinstance(totals.get(key), int) or isinstance(totals.get(key), bool):
                errors.append(f"totals.{key} must be an integer")
    for group, keys in (("by_kind", [str(k) for k in range(1, 6)]), ("by_channel", [str(k) for k in range(1, 5)])):
        mapping = ledger.get(group)
        if not isinstance(mapping, dict):
            errors.append(f"{group} must be an object")
            continue
        for key in keys:
            entry = mapping.get(key)
            if not isinstance(entry, dict):
                errors.append(f"{group}.{key} missing")
                continue
            for field in ("count", "amount"):
                if not isinstance(entry.get(field), int) or isinstance(entry.get(field), bool):
                    errors.append(f"{group}.{key}.{field} must be an integer")
    return errors


def prepare_model(args, run_dir, top_checks):
    model_dir = run_dir / "model"
    model_dir.mkdir(parents=True, exist_ok=True)
    cmd = [
        sys.executable,
        str(MODEL_SCRIPT),
        "generate",
        "--out-dir",
        str(model_dir),
        "--seed",
        str(args.seed),
        "--profile",
        PROFILE,
    ]
    rec = run_logged_command(
        cmd,
        model_dir / "generate.stdout.log",
        model_dir / "generate.stderr.log",
        timeout=60.0,
    )
    write_json(model_dir / "generate.json", rec)
    ok = rec["returncode"] == 0 and not rec["timed_out"]
    add_check(
        top_checks,
        "model.generate",
        ok,
        detail=f"rc={rec['returncode']} timed_out={rec['timed_out']} :: {clip(rec['stdout'] + rec['stderr'], 300)}",
        expected=0,
        actual=rec["returncode"],
    )
    if not ok:
        return None

    plan_path = model_dir / "plan.csv"
    ledger_path = model_dir / "expected_ledger.json"
    if not plan_path.is_file() or not ledger_path.is_file():
        add_check(
            top_checks,
            "model.outputs_present",
            False,
            detail=f"plan={plan_path.is_file()} ledger={ledger_path.is_file()}",
        )
        return None

    try:
        plan_rows = parse_plan_csv(plan_path)
        ledger = json.loads(ledger_path.read_text(encoding="utf-8"))
        ledger_errors = validate_ledger_shape(ledger)
        if ledger_errors:
            raise ValueError("; ".join(ledger_errors))
        if len(plan_rows) != ledger["row_count"] or len(plan_rows) != ledger["totals"]["count"]:
            raise ValueError(
                f"row count mismatch: plan={len(plan_rows)} ledger.row_count={ledger['row_count']} "
                f"totals.count={ledger['totals']['count']}"
            )
        if set(plan_rows) != set(range(1, len(plan_rows) + 1)):
            raise ValueError("plan event_id set is not 1..N")
    except Exception as exc:
        add_check(top_checks, "model.outputs_valid", False, detail=f"{type(exc).__name__}: {exc}")
        return None

    hashes = {
        "plan_sha256": sha256_file(plan_path),
        "ledger_sha256": sha256_file(ledger_path),
    }
    add_check(
        top_checks,
        "model.outputs_valid",
        True,
        detail=f"rows={len(plan_rows)}; plan_sha256={hashes['plan_sha256']}; ledger_sha256={hashes['ledger_sha256']}",
    )
    return {
        "profile": PROFILE,
        "seed": args.seed,
        "row_count": len(plan_rows),
        "plan_rows": plan_rows,
        "expected": ledger,
        "plan_path": str(plan_path),
        "ledger_path": str(ledger_path),
        "plan_sha256": hashes["plan_sha256"],
        "ledger_sha256": hashes["ledger_sha256"],
        "generation": {
            "command": cmd,
            "returncode": rec["returncode"],
            "duration_ms": rec["duration_ms"],
            "stdout": rec["stdout"],
            "generate_json": str(model_dir / "generate.json"),
            "generate_stdout": str(model_dir / "generate.stdout.log"),
            "generate_stderr": str(model_dir / "generate.stderr.log"),
        },
    }


# ── Environment / run directory ─────────────────────────────────────────────
def resolve_out_root(raw):
    if raw is None:
        return DEFAULT_OUT_ROOT.resolve()
    path = Path(raw).expanduser()
    if not path.is_absolute():
        path = Path.cwd() / path
    return path.resolve()


def make_run_dir(out_root):
    out_root.mkdir(parents=True, exist_ok=True)
    for _ in range(10):
        stamp = datetime.now().astimezone().strftime("%Y%m%d_%H%M%S")
        run_dir = out_root / f"smoke_{stamp}"
        try:
            run_dir.mkdir(parents=True, exist_ok=False)
            return run_dir, stamp
        except FileExistsError:
            time.sleep(1.0)
    raise RuntimeError(f"could not allocate a unique smoke_<timestamp> directory under {out_root}")


def git_output(args_list):
    try:
        cp = subprocess.run(
            ["git"] + args_list,
            cwd=str(ROOT),
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=10.0,
        )
        return cp.returncode, cp.stdout.strip(), cp.stderr.strip()
    except Exception as exc:
        return None, "", f"{type(exc).__name__}: {exc}"


def collect_environment():
    binaries = {}
    for name, path in (
        ("bustub-replica", REPLICA_BIN),
        ("bustub-sql-client", SQL_CLIENT_BIN),
        ("chaos-client", CHAOS_CLIENT_BIN),
    ):
        exists = path.is_file()
        entry = {
            "path": str(path),
            "exists": exists,
            "executable": os.access(path, os.X_OK) if exists else False,
            "size": path.stat().st_size if exists else None,
            "sha256": sha256_file(path) if exists else None,
        }
        binaries[name] = entry
    model_info = {
        "path": str(MODEL_SCRIPT),
        "exists": MODEL_SCRIPT.is_file(),
        "sha256": sha256_file(MODEL_SCRIPT) if MODEL_SCRIPT.is_file() else None,
    }
    branch_rc, branch, _ = git_output(["rev-parse", "--abbrev-ref", "HEAD"])
    head_rc, head, _ = git_output(["rev-parse", "HEAD"])
    short_rc, head_short, _ = git_output(["rev-parse", "--short", "HEAD"])
    status_rc, status_out, _ = git_output(["status", "--short"])
    kernel = platform.release()
    proc_version = ""
    try:
        proc_version = Path("/proc/version").read_text(encoding="utf-8", errors="replace").strip()
    except OSError:
        pass
    return {
        "os": platform.system(),
        "kernel": kernel,
        "platform": platform.platform(),
        "machine": platform.machine(),
        "proc_version": proc_version,
        "wsl": "microsoft" in (kernel + " " + proc_version).lower(),
        "python_version": sys.version.replace("\n", " "),
        "python_executable": sys.executable,
        "repo_root": str(ROOT),
        "cwd": str(Path.cwd()),
        "git_branch": branch if branch_rc == 0 else None,
        "git_head": head if head_rc == 0 else None,
        "git_head_short": head_short if short_rc == 0 else None,
        "git_status_short": status_out.splitlines() if status_rc == 0 and status_out else [],
        "binaries": binaries,
        "model_script": model_info,
    }


# ── Ports, HTTP and Raft metrics ────────────────────────────────────────────
def allocate_free_ports(count=6):
    sockets = []
    ports = []
    try:
        for _ in range(count):
            sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            sock.bind(("127.0.0.1", 0))
            ports.append(sock.getsockname()[1])
            sockets.append(sock)
    finally:
        for sock in sockets:
            try:
                sock.close()
            except OSError:
                pass
    return ports


def http_get(url, timeout=2.0):
    try:
        with _HTTP_OPENER.open(url, timeout=timeout) as resp:
            return {
                "status": resp.status,
                "body": resp.read().decode("utf-8", errors="replace"),
                "error": None,
            }
    except urllib.error.HTTPError as exc:
        try:
            body = exc.read().decode("utf-8", errors="replace")
        except Exception:
            body = ""
        return {"status": exc.code, "body": body, "error": None}
    except Exception as exc:
        return {"status": None, "body": "", "error": f"{type(exc).__name__}: {exc}"}


def parse_metric_values(text):
    values = {}
    for line in text.splitlines():
        if not line or line.startswith("#"):
            continue
        for name in METRIC_NAMES:
            match = re.match(r"^" + re.escape(name) + r"(?:\{[^}]*\})?\s+(\S+)", line)
            if not match:
                continue
            try:
                number = float(match.group(1))
            except ValueError:
                continue
            if math.isfinite(number) and number.is_integer():
                values.setdefault(name, int(number))
    return values


def fetch_node_metrics(node_id, metrics_port):
    response = http_get(f"http://127.0.0.1:{metrics_port}/metrics", timeout=2.0)
    values = parse_metric_values(response["body"]) if response["status"] == 200 else {}
    record = {
        "node": node_id,
        "metrics_port": metrics_port,
        "http_status": response["status"],
        "error": response["error"],
        "raw": response["body"],
    }
    for name in METRIC_NAMES:
        record[name] = values.get(name)
    record["role"] = ROLE_NAMES.get(record["raft_role"], "UNKNOWN") if record["raft_role"] is not None else "MISSING"
    return record


def evaluate_cluster_state(snaps, min_common_commit):
    problems = []
    if len(snaps) != 3:
        problems.append(f"expected 3 node snapshots, got {len(snaps)}")
    for snap in snaps:
        if snap.get("http_status") != 200:
            problems.append(f"node {snap.get('node')}: /metrics={snap.get('http_status')} {snap.get('error') or ''}".strip())
        missing = [name for name in METRIC_NAMES if snap.get(name) is None]
        if missing:
            problems.append(f"node {snap.get('node')}: missing metrics {','.join(missing)}")

    nodes_for_summary = []
    for snap in snaps:
        nodes_for_summary.append(
            {
                "node": snap.get("node"),
                "metrics_port": snap.get("metrics_port"),
                "http_status": snap.get("http_status"),
                "raft_role": snap.get("raft_role"),
                "role": snap.get("role"),
                "leader_id": snap.get("raft_leader_id"),
                "term": snap.get("raft_term"),
                "commit_index": snap.get("raft_commit_index"),
                "last_applied": snap.get("raft_last_applied"),
                "apply_lag": snap.get("raft_apply_lag"),
                "log_last_index": snap.get("raft_log_last_index"),
                "error": snap.get("error"),
            }
        )

    roles = [snap.get("raft_role") for snap in snaps]
    role_ok = all(role in (0, 2) for role in roles) and roles.count(2) == 1
    if not role_ok:
        problems.append(f"expected exactly one LEADER and two FOLLOWERS, got roles {roles}")

    leaders = [snap.get("raft_leader_id") for snap in snaps]
    leader_nodes = [snap.get("node") for snap in snaps if snap.get("raft_role") == 2]
    leader_node = leader_nodes[0] if len(leader_nodes) == 1 else None
    leader_ok = (
        leader_node is not None
        and all(value == leader_node for value in leaders)
        and all(snap.get("raft_role") == 2 if snap.get("node") == leader_node else True for snap in snaps)
    )
    if not leader_ok:
        problems.append(f"leader ids disagree or do not name the leader node: leader_nodes={leader_nodes} leader_ids={leaders}")

    terms = [snap.get("raft_term") for snap in snaps]
    term_ok = all(value is not None for value in terms) and len(set(terms)) == 1
    if not term_ok:
        problems.append(f"terms are not all equal: {terms}")

    commits = [snap.get("raft_commit_index") for snap in snaps]
    applieds = [snap.get("raft_last_applied") for snap in snaps]
    lags = [snap.get("raft_apply_lag") for snap in snaps]
    indices_present = all(value is not None for value in commits + applieds + lags)
    common_commit = commits[0] if commits and len(set(commits)) == 1 else None
    common_applied = applieds[0] if applieds and len(set(applieds)) == 1 else None
    if not indices_present:
        problems.append("one or more commit/applied/lag metrics are missing")
    if lags and any(lag != 0 for lag in lags):
        problems.append(f"apply lag is not zero on all nodes: {lags}")
    if len(set(commits)) != 1 or len(set(applieds)) != 1:
        problems.append(f"commit indices {commits} / applied indices {applieds} are not equal across nodes")
    if common_commit is None or common_applied is None or common_commit != common_applied:
        problems.append(f"commit {common_commit} != applied {common_applied} (or indices disagree)")
    if isinstance(common_commit, int) and common_commit < min_common_commit:
        problems.append(f"common commit {common_commit} < required minimum {min_common_commit}")

    state = {
        "ok": not problems,
        "min_common_commit": min_common_commit,
        "common_commit_index": common_commit,
        "common_applied_index": common_applied,
        "leader_id": leaders[0] if leaders and len(set(leaders)) == 1 else None,
        "leader_node": leader_node,
        "term": terms[0] if terms and len(set(terms)) == 1 else None,
        "nodes": nodes_for_summary,
        "problems": problems,
    }
    return not problems, state, "; ".join(problems)


def wait_for_cluster_state(mports, timeout_seconds, min_common_commit, procs=None, require_readyz=False):
    deadline = time.monotonic() + float(timeout_seconds)
    last_readyz = {}
    last_state = None
    last_snaps = []
    while True:
        exited = []
        for entry in procs or []:
            rc = entry["proc"].poll()
            if rc is not None:
                exited.append({"node": entry.get("node"), "pid": entry.get("pid"), "returncode": rc})
        if exited:
            last_readyz["exited_nodes"] = exited
            break

        ready_ok = True
        if require_readyz:
            for node_id, mport in enumerate(mports):
                response = http_get(f"http://127.0.0.1:{mport}/readyz", timeout=1.0)
                last_readyz[str(node_id)] = {
                    "status": response["status"],
                    "body": clip(response["body"].strip(), 120),
                    "error": response["error"],
                }
                if response["status"] != 200:
                    ready_ok = False
            if not ready_ok:
                if time.monotonic() >= deadline:
                    break
                time.sleep(0.1)
                continue

        snaps = [fetch_node_metrics(node_id, mport) for node_id, mport in enumerate(mports)]
        ok, state, reason = evaluate_cluster_state(snaps, min_common_commit)
        if not ok:
            state["reason"] = reason
        last_snaps = snaps
        last_state = state
        if ok:
            return True, last_snaps, last_state, last_readyz
        if time.monotonic() >= deadline:
            break
        time.sleep(0.1)

    # One last snapshot attempt for diagnostics even if startup never got ready.
    if not last_snaps:
        last_snaps = [fetch_node_metrics(node_id, mport) for node_id, mport in enumerate(mports)]
        _, last_state, reason = evaluate_cluster_state(last_snaps, min_common_commit)
        last_state["reason"] = reason
    exited = []
    for entry in procs or []:
        rc = entry["proc"].poll()
        if rc is not None:
            exited.append({"node": entry.get("node"), "pid": entry.get("pid"), "returncode": rc})
    if exited:
        msg = f"node process exited: {exited}"
        last_state["problems"].append(msg)
        last_state["ok"] = False
        last_state["reason"] = "; ".join(last_state["problems"])
    if not last_state.get("reason") and not last_state.get("ok"):
        last_state["reason"] = "; ".join(last_state.get("problems", [])) or "timeout"
    return False, last_snaps, last_state, last_readyz


def save_metric_snapshots(snaps, tier_dir, prefix):
    saved = []
    for snap in snaps:
        path = tier_dir / f"{prefix}_node_{snap['node']}.txt"
        write_text(path, snap.get("raw") or "")
        clean = {key: value for key, value in snap.items() if key != "raw"}
        clean["path"] = str(path)
        saved.append(clean)
    return saved


# ── Process lifecycle helpers ───────────────────────────────────────────────
def stop_process_set(entries, grace_seconds):
    """Send SIGTERM to alive entries, wait, SIGKILL survivors, reap all."""
    for entry in entries:
        proc = entry["proc"]
        if proc.poll() is None:
            try:
                proc.terminate()
                entry["term_sent"] = True
            except (ProcessLookupError, OSError):
                pass
    deadline = time.monotonic() + float(grace_seconds)
    while time.monotonic() < deadline:
        if all(entry["proc"].poll() is not None for entry in entries):
            break
        time.sleep(0.05)
    for entry in entries:
        proc = entry["proc"]
        if proc.poll() is None:
            try:
                proc.kill()
                entry["kill_sent"] = True
            except (ProcessLookupError, OSError):
                pass
    for entry in entries:
        proc = entry["proc"]
        try:
            proc.wait(timeout=3.0)
        except subprocess.TimeoutExpired:
            pass


def find_own_replica_pids(marker):
    marker_bytes = str(marker).encode("utf-8")
    pids = []
    proc_root = Path("/proc")
    if not proc_root.is_dir():
        return pids
    for entry in proc_root.iterdir():
        if not entry.name.isdigit():
            continue
        pid = int(entry.name)
        if pid == os.getpid():
            continue
        try:
            cmdline = (entry / "cmdline").read_bytes()
        except OSError:
            continue
        if marker_bytes in cmdline and b"bustub-replica" in cmdline:
            pids.append(pid)
    return sorted(pids)


def port_open(port):
    try:
        with socket.create_connection(("127.0.0.1", int(port)), timeout=0.2):
            return True
    except OSError:
        return False


def wait_for_ports_closed(ports, timeout_seconds=5.0):
    deadline = time.monotonic() + float(timeout_seconds)
    while True:
        still_open = [port for port in ports if port_open(port)]
        if not still_open or time.monotonic() >= deadline:
            return still_open
        time.sleep(0.1)


def start_cluster(tier_dir, runtime_dir, raft_ports, metrics_ports):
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
            str(REPLICA_BIN),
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
            "--serve",
        ]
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
                "returncode": None,
            }
        )
    return entries, handles, errors


def cleanup_tier(node_entries, node_handles, raft_ports, metrics_ports, runtime_dir, keep):
    marker = str(runtime_dir)
    all_ports = list(raft_ports) + list(metrics_ports)
    cleanup_error = None
    before_pids = []
    try:
        before_pids = find_own_replica_pids(marker)
        if node_entries:
            stop_process_set(node_entries, SHUTDOWN_GRACE_SECONDS)
        # Close node log handles after children are reaped.
        for handle in node_handles:
            try:
                handle.close()
            except Exception:
                pass

        # Scoped verification: only processes whose cmdline contains this run's
        # unique runtime directory are considered ours.
        leftover = find_own_replica_pids(marker)
        leftover_killed = []
        if leftover:
            for pid in leftover:
                try:
                    # Re-check immediately before SIGKILL to avoid signalling a reused PID.
                    if pid in find_own_replica_pids(marker):
                        os.kill(pid, signal.SIGKILL)
                        leftover_killed.append(pid)
                except (ProcessLookupError, PermissionError, OSError):
                    pass
            kill_deadline = time.monotonic() + 2.0
            while time.monotonic() < kill_deadline and find_own_replica_pids(marker):
                time.sleep(0.05)
            leftover = find_own_replica_pids(marker)

        open_ports = wait_for_ports_closed(all_ports, 5.0) if all_ports else []
        nodes = []
        for entry in node_entries:
            proc = entry["proc"]
            rc = proc.poll()
            if rc is None:
                try:
                    rc = proc.wait(timeout=1.0)
                except subprocess.TimeoutExpired:
                    rc = None
            nodes.append(
                {
                    "node": entry.get("node"),
                    "pid": entry.get("pid"),
                    "returncode": rc if rc is not None else proc.returncode,
                    "term_sent": bool(entry.get("term_sent")),
                    "kill_sent": bool(entry.get("kill_sent")),
                    "stopped": proc.poll() is not None,
                }
            )
        nodes_stopped = len(leftover) == 0 and all(node["stopped"] for node in nodes)
        ports_closed = len(open_ports) == 0

        runtime_present_before = runtime_dir.exists()
        runtime_removed = False
        runtime_remove_error = None
        if not keep:
            if runtime_present_before and nodes_stopped and ports_closed:
                try:
                    shutil.rmtree(runtime_dir)
                    runtime_removed = not runtime_dir.exists()
                except Exception as exc:
                    runtime_remove_error = f"{type(exc).__name__}: {exc}"
            elif not runtime_present_before:
                runtime_removed = True
        runtime_after = runtime_dir.exists()
        if keep:
            runtime_ok = True
        else:
            runtime_ok = not runtime_after
        return {
            "runtime_dir": marker,
            "runtime_dir_kept": bool(keep and runtime_after),
            "runtime_removed": bool(runtime_removed),
            "runtime_exists_after": bool(runtime_after),
            "runtime_ok": bool(runtime_ok),
            "runtime_remove_error": runtime_remove_error,
            "process_marker_pids_before": before_pids,
            "leftover_processes": leftover,
            "leftover_killed_pids": leftover_killed,
            "nodes_stopped": bool(nodes_stopped),
            "ports": all_ports,
            "open_ports_after": open_ports,
            "ports_closed": bool(ports_closed),
            "nodes": nodes,
            "error": cleanup_error,
        }
    except Exception as exc:
        cleanup_error = f"{type(exc).__name__}: {exc}"
        for handle in node_handles:
            try:
                handle.close()
            except Exception:
                pass
        leftover = find_own_replica_pids(marker)
        open_ports = [port for port in all_ports if port_open(port)]
        nodes = []
        for entry in node_entries:
            proc = entry["proc"]
            nodes.append(
                {
                    "node": entry.get("node"),
                    "pid": entry.get("pid"),
                    "returncode": proc.poll(),
                    "term_sent": bool(entry.get("term_sent")),
                    "kill_sent": bool(entry.get("kill_sent")),
                    "stopped": proc.poll() is not None,
                }
            )
        return {
            "runtime_dir": marker,
            "runtime_dir_kept": bool(keep and runtime_dir.exists()),
            "runtime_removed": False,
            "runtime_exists_after": runtime_dir.exists(),
            "runtime_ok": False,
            "runtime_remove_error": cleanup_error,
            "process_marker_pids_before": before_pids,
            "leftover_processes": leftover,
            "leftover_killed_pids": [],
            "nodes_stopped": len(leftover) == 0 and all(node["stopped"] for node in nodes),
            "ports": all_ports,
            "open_ports_after": open_ports,
            "ports_closed": len(open_ports) == 0,
            "nodes": nodes,
            "error": cleanup_error,
        }


def cleanup_temp_root(temp_root, keep):
    marker = str(temp_root)
    leftover = find_own_replica_pids(marker)
    removed = False
    error = None
    if not keep and not leftover and temp_root.exists():
        try:
            shutil.rmtree(temp_root)
            removed = not temp_root.exists()
        except Exception as exc:
            error = f"{type(exc).__name__}: {exc}"
    exists_after = temp_root.exists()
    if keep:
        ok = len(leftover) == 0
    else:
        ok = len(leftover) == 0 and not exists_after
    return {
        "temp_root": marker,
        "keep": bool(keep),
        "runtime_kept": bool(keep and exists_after),
        "temp_root_removed": bool(removed),
        "temp_root_exists_after": bool(exists_after),
        "leftover_processes": leftover,
        "ok": bool(ok),
        "error": error,
    }


# ── SQL execution / parsing ─────────────────────────────────────────────────
def sql_output_ok(rec):
    lines = [line.rstrip("\r\n") for line in (rec.get("stdout") or "").splitlines() if line.strip()]
    return (
        not rec.get("timed_out")
        and rec.get("returncode") == 0
        and bool(lines)
        and lines[-1].strip() == "OK"
        and not any(line.strip().startswith("ERROR:") for line in lines)
    )


def sql_numeric_result(rec):
    if not sql_output_ok(rec):
        snippet = clip(" | ".join((rec.get("stdout") or "").splitlines()), 240)
        detail = f"rc={rec.get('returncode')} timed_out={rec.get('timed_out')} stdout={snippet!r}"
        if rec.get("stderr"):
            detail += f" stderr={clip(rec['stderr'], 120)!r}"
        return False, None, detail
    lines = [line.rstrip("\r\n").strip() for line in (rec.get("stdout") or "").splitlines() if line.strip()]
    payload = lines[:-1]
    if len(payload) != 1:
        return False, None, f"expected one output line before OK, got {payload!r}"
    token = payload[0].strip()
    if token == "integer_null":
        return True, None, "integer_null"
    if not INT_RE.fullmatch(token):
        return False, None, f"non-integer output: {token!r}"
    return True, int(token), ""


def execute_sql(ports, sql, slug, sql_dir):
    sql_dir = Path(sql_dir)
    sql_dir.mkdir(parents=True, exist_ok=True)
    rec = run_logged_command(
        [
            str(SQL_CLIENT_BIN),
            "--ports",
            ",".join(str(port) for port in ports),
            "--sql",
            sql,
        ],
        sql_dir / f"{slug}.stdout",
        sql_dir / f"{slug}.stderr",
        timeout=SQL_TIMEOUT_SECONDS,
    )
    rec["label"] = slug
    rec["sql"] = sql
    rec["rc"] = rec["returncode"]
    rec["meta_path"] = str(sql_dir / f"{slug}.json")
    write_json(sql_dir / f"{slug}.json", rec)
    return rec


# ── Per-tier sharding ───────────────────────────────────────────────────────
def prepare_shards(tier_dir, plan_rows, plan_path, processes, checks):
    shard_dir = tier_dir / "shards"
    shard_dir.mkdir(parents=True, exist_ok=True)
    cmd = [
        sys.executable,
        str(MODEL_SCRIPT),
        "shard",
        "--plan",
        str(plan_path),
        "--shards",
        str(processes),
        "--out-dir",
        str(shard_dir),
    ]
    rec = run_logged_command(
        cmd,
        tier_dir / "shard_model.stdout.log",
        tier_dir / "shard_model.stderr.log",
        timeout=60.0,
    )
    write_json(tier_dir / "shard_model.json", rec)
    command_ok = rec["returncode"] == 0 and not rec["timed_out"]
    add_check(
        checks,
        "shards.command_rc_zero",
        command_ok,
        detail=f"rc={rec['returncode']} timed_out={rec['timed_out']} :: {clip(rec['stdout'] + rec['stderr'], 300)}",
        expected=0,
        actual=rec["returncode"],
    )

    expected_plan = plan_rows
    files = []
    parse_errors = []
    union_rows = {}
    for client_idx in range(processes):
        path = shard_dir / f"shard_{client_idx:02d}.csv"
        item = {
            "client": client_idx,
            "path": str(path),
            "exists": path.is_file(),
            "rows": None,
            "sha256": None,
            "first_event_id": None,
            "last_event_id": None,
            "error": None,
        }
        if not path.is_file():
            item["error"] = "missing file"
            parse_errors.append(f"client_{client_idx}: missing {path.name}")
            files.append(item)
            continue
        try:
            rows = parse_plan_csv(path)
        except Exception as exc:
            item["error"] = f"{type(exc).__name__}: {exc}"
            parse_errors.append(f"client_{client_idx}: {item['error']}")
            files.append(item)
            continue
        item["rows"] = len(rows)
        item["sha256"] = sha256_file(path)
        item["first_event_id"] = min(rows) if rows else None
        item["last_event_id"] = max(rows) if rows else None
        for event_id, row in rows.items():
            if event_id in union_rows:
                parse_errors.append(f"event_id {event_id} appears in multiple shards")
            union_rows[event_id] = row
        files.append(item)

    files_valid = not parse_errors and len(files) == processes
    add_check(
        checks,
        "shards.files_valid",
        files_valid,
        detail=(
            f"shards={processes} rows={[item.get('rows') for item in files]}"
            + (f"; errors={clip('; '.join(parse_errors), 400)}" if parse_errors else "")
        ),
        actual=[item.get("rows") for item in files],
    )
    union_ok = not parse_errors and union_rows == expected_plan
    add_check(
        checks,
        "shards.union_equals_plan",
        union_ok,
        detail=(
            f"plan_rows={len(expected_plan)} shard_union_rows={len(union_rows)} "
            f"rows_equal={union_rows == expected_plan}"
            + (f"; errors={clip('; '.join(parse_errors), 400)}" if parse_errors else "")
        ),
        expected=len(expected_plan),
        actual=len(union_rows),
    )
    return {
        "shard_dir": str(shard_dir),
        "command": cmd,
        "command_rc": rec["returncode"],
        "command_ok": command_ok,
        "files": files,
        "union_rows": len(union_rows),
        "plan_rows": len(expected_plan),
        "files_valid": files_valid,
        "union_ok": union_ok,
        "errors": parse_errors,
    }


# ── Workload launch / wait ──────────────────────────────────────────────────
def run_workload(tier_dir, cfg, ports, timeout_seconds):
    entries = []
    handles = []
    launch_errors = []
    started = time.monotonic()
    ports_csv = ",".join(str(port) for port in ports)
    for client_idx in range(cfg["processes"]):
        out_dir = tier_dir / f"client_{client_idx}"
        out_dir.mkdir(parents=True, exist_ok=True)
        stdout_path = tier_dir / f"client_{client_idx}.stdout.log"
        stderr_path = tier_dir / f"client_{client_idx}.stderr.log"
        shard_path = tier_dir / "shards" / f"shard_{client_idx:02d}.csv"
        cmd = [
            str(CHAOS_CLIENT_BIN),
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
            str(CLIENT_OP_DELAY_MS),
            "--timeout-ms",
            str(CLIENT_OP_TIMEOUT_MS),
            "--out-dir",
            str(out_dir),
        ]
        try:
            stdout_handle = open(stdout_path, "wb")
            stderr_handle = open(stderr_path, "wb")
        except Exception as exc:
            launch_errors.append({"client": client_idx, "error": f"{type(exc).__name__}: {exc}"})
            continue
        handles.append((stdout_handle, stderr_handle))
        try:
            proc = subprocess.Popen(
                cmd,
                cwd=str(ROOT),
                stdin=subprocess.DEVNULL,
                stdout=stdout_handle,
                stderr=stderr_handle,
                close_fds=True,
            )
        except Exception as exc:
            launch_errors.append({"client": client_idx, "error": f"{type(exc).__name__}: {exc}"})
            try:
                stdout_handle.close()
                stderr_handle.close()
            except Exception:
                pass
            continue
        entries.append(
            {
                "client": client_idx,
                "pid": proc.pid,
                "proc": proc,
                "command": cmd,
                "stdout_path": str(stdout_path),
                "stderr_path": str(stderr_path),
                "out_dir": str(out_dir),
                "start_mono": time.monotonic(),
                "end_mono": None,
                "term_sent": False,
                "kill_sent": False,
            }
        )

    timed_out = False
    aborted_reason = None
    try:
        if launch_errors:
            aborted_reason = "launch_error"
        elif len(entries) == cfg["processes"]:
            deadline = started + float(timeout_seconds)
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
                time.sleep(min(0.1, remaining))
    finally:
        stop_process_set(entries, 3.0)
        for entry in entries:
            if entry["end_mono"] is None:
                entry["end_mono"] = time.monotonic()
        for stdout_handle, stderr_handle in handles:
            try:
                stdout_handle.close()
            except Exception:
                pass
            try:
                stderr_handle.close()
            except Exception:
                pass

    finished = time.monotonic()
    clients = []
    for entry in entries:
        proc = entry["proc"]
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
                "duration_ms": round((end_mono - entry["start_mono"]) * 1000),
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
    return {
        "wall_ms": round((finished - started) * 1000),
        "timeout_seconds": timeout_seconds,
        "timed_out": timed_out,
        "aborted_reason": aborted_reason,
        "clients": clients,
        "launch_errors": launch_errors,
        "cleanup": {
            "all_launched": len(clients) == cfg["processes"] and not launch_errors,
            "children_stopped": all(client.get("returncode") is not None for client in clients),
            "killed_clients": [c["client"] for c in clients if c["term_sent"] or c["kill_sent"]],
        },
    }


# ── Workload result analysis ────────────────────────────────────────────────
def analyze_writes(result, tier_dir, cfg, model_info, checks):
    expected_plan = model_info["plan_rows"]
    expected_count = len(expected_plan)
    plan_ids = set(expected_plan)
    workload = result["workload"]
    clients_by_idx = {c["client"]: c for c in workload.get("clients", [])}
    processes = cfg["processes"]

    per_client = []
    all_history = []
    parse_errors = []
    summary_missing = []
    shard_map = {}
    for item in result.get("shards", {}).get("files", []):
        if item.get("exists") and item.get("rows") is not None:
            try:
                shard_map[item["client"]] = parse_plan_csv(item["path"])
            except Exception as exc:
                parse_errors.append(f"client_{item['client']} shard reparse: {exc}")

    for client_idx in range(processes):
        entry = clients_by_idx.get(client_idx, {})
        out_dir = Path(entry.get("out_dir", tier_dir / f"client_{client_idx}"))
        summary_path = out_dir / "summary.json"
        history_path = out_dir / "history.jsonl"
        summary, summary_error = load_json_file(summary_path)
        if summary_error:
            summary_missing.append(f"client_{client_idx} summary: {summary_error}")
        history, history_errors = load_jsonl(history_path)
        parse_errors.extend(f"client_{client_idx} history: {err}" for err in history_errors)
        if entry:
            entry["summary_found"] = summary_error is None and isinstance(summary, dict)
            entry["summary"] = summary if isinstance(summary, dict) else None
            entry["summary_error"] = summary_error
            entry["history_found"] = history_path.is_file()
            entry["reads_found"] = (out_dir / "reads.jsonl").is_file()
        rows = shard_map.get(client_idx)
        expected_rows = len(rows) if rows is not None else None
        ids = [rec.get("request_id") for rec in history]
        ids_ok = (
            rows is not None
            and len(ids) == len(rows)
            and len(set(ids)) == len(ids)
            and set(ids) == set(rows)
        )
        status_counts = {}
        for rec in history:
            status = rec.get("status")
            status_counts[status] = status_counts.get(status, 0) + 1
        attempts_list = []
        for rec in history:
            attempts = rec.get("attempts")
            if isinstance(attempts, int) and not isinstance(attempts, bool) and attempts > 0:
                attempts_list.append(attempts)
            else:
                parse_errors.append(f"client_{client_idx}: invalid attempts in history: {attempts!r}")
        per_client.append(
            {
                "client": client_idx,
                "shard_rows": expected_rows,
                "history_rows": len(history),
                "history_ok": status_counts.get("ok", 0),
                "history_failed": status_counts.get("failed", 0),
                "history_unknown": status_counts.get("unknown", 0),
                "history_ids_match_shard": bool(ids_ok),
                "attempts": sum(attempts_list),
                "retries": sum(max(0, value - 1) for value in attempts_list),
                "max_attempts": max(attempts_list) if attempts_list else 0,
                "summary_found": isinstance(summary, dict),
            }
        )
        for rec in history:
            all_history.append((client_idx, rec))

    status_counts = {}
    for _, rec in all_history:
        status = rec.get("status")
        status_counts[status] = status_counts.get(status, 0) + 1
    attempts_list = []
    for _, rec in all_history:
        attempts = rec.get("attempts")
        if isinstance(attempts, int) and not isinstance(attempts, bool) and attempts > 0:
            attempts_list.append(attempts)
    total_attempts = sum(attempts_list)
    total_retries = sum(max(0, value - 1) for value in attempts_list)
    ops_with_retries = sum(1 for value in attempts_list if value > 1)
    max_attempts = max(attempts_list) if attempts_list else 0
    ids = [rec.get("request_id") for _, rec in all_history]
    statuses = status_counts
    writes_ok = statuses.get("ok", 0)
    writes_failed = statuses.get("failed", 0)
    writes_unknown = statuses.get("unknown", 0)
    ids_unique = len(ids) == len(set(ids))
    event_ids_match_plan = (
        len(ids) == expected_count and ids_unique and set(ids) == plan_ids
    )
    per_client_ids_ok = (
        len(per_client) == processes and all(item["history_ids_match_shard"] for item in per_client)
    )
    counts_ok = (
        len(all_history) == expected_count
        and all(item["shard_rows"] is not None and item["history_rows"] == item["shard_rows"] for item in per_client)
    )

    summaries = []
    for client_idx in range(processes):
        entry = clients_by_idx.get(client_idx, {})
        summary = entry.get("summary")
        if isinstance(summary, dict):
            summaries.append(summary)
    summary_found_count = len(summaries)
    sum_writes_ok = sum(s.get("writes_ok", 0) for s in summaries if isinstance(s.get("writes_ok"), int))
    sum_writes_total = sum(s.get("writes_total", 0) for s in summaries if isinstance(s.get("writes_total"), int))
    sum_failed = sum(s.get("failed", 0) for s in summaries if isinstance(s.get("failed"), int))
    sum_unknown = sum(s.get("unknown", 0) for s in summaries if isinstance(s.get("unknown"), int))
    sum_retries = sum(s.get("retries", 0) for s in summaries if isinstance(s.get("retries"), int))
    sum_max_attempts = max(
        [s.get("max_attempts", 0) for s in summaries if isinstance(s.get("max_attempts"), int)] or [0]
    )
    summary_totals_ok = (
        summary_found_count == processes
        and sum_writes_ok == expected_count
        and sum_writes_total == expected_count
        and sum_failed == 0
        and sum_unknown == 0
    )
    attempts_match = summary_found_count == processes and sum_retries == total_retries and sum_max_attempts == max_attempts

    result["writes"] = {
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
        "per_client": per_client,
    }

    add_check(checks, "writes.history_parseable", not parse_errors, detail=clip("; ".join(parse_errors), 500))
    add_check(
        checks,
        "writes.history_row_count",
        counts_ok,
        detail=f"total history rows={len(all_history)} expected={expected_count}; per_client="
        + ", ".join(f"{item['history_rows']}/{item['shard_rows']}" for item in per_client),
        expected=expected_count,
        actual=len(all_history),
    )
    add_check(
        checks,
        "writes.all_status_ok",
        len(all_history) == expected_count and writes_ok == expected_count and writes_failed == 0 and writes_unknown == 0,
        detail=f"history statuses: ok={writes_ok} failed={writes_failed} unknown={writes_unknown} total={len(all_history)}",
        expected={"ok": expected_count, "failed": 0, "unknown": 0},
        actual={"ok": writes_ok, "failed": writes_failed, "unknown": writes_unknown},
    )
    add_check(
        checks,
        "writes.unique_event_ids",
        ids_unique and len(ids) == expected_count,
        detail=f"request_ids={len(ids)} unique={len(set(ids))} expected={expected_count}",
        expected=expected_count,
        actual=len(set(ids)),
    )
    add_check(
        checks,
        "writes.event_ids_match_plan",
        event_ids_match_plan,
        detail=f"history request_ids match plan event_ids: {event_ids_match_plan}",
    )
    add_check(
        checks,
        "writes.per_client_ids_match_shards",
        per_client_ids_ok,
        detail=", ".join(f"client_{item['client']}={item['history_ids_match_shard']}" for item in per_client),
    )
    add_check(
        checks,
        "writes.summary_totals",
        summary_totals_ok,
        detail=(
            f"summaries={summary_found_count}/{processes} writes_ok={sum_writes_ok}/{expected_count} "
            f"writes_total={sum_writes_total} failed={sum_failed} unknown={sum_unknown}"
        ),
        expected={"writes_ok": expected_count, "writes_total": expected_count, "failed": 0, "unknown": 0},
        actual={"writes_ok": sum_writes_ok, "writes_total": sum_writes_total, "failed": sum_failed, "unknown": sum_unknown},
    )
    add_check(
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


def _int_or_none(value):
    return value if isinstance(value, int) and not isinstance(value, bool) else None


def analyze_readers(result, tier_dir, cfg, model_info, checks):
    expected = model_info["expected"]
    expected_count = expected["totals"]["count"]
    gross_amount = expected["totals"]["gross_amount"]
    refund_amount = expected["totals"]["refund_amount"]
    processes = cfg["processes"]
    readers_per_process = cfg["readers_per_process"]
    clients_by_idx = {c["client"]: c for c in result["workload"].get("clients", [])}

    all_records = []
    per_client = []
    parse_errors = []
    summary_mismatches = []
    expected_pairs = {(client_idx, reader_idx) for client_idx in range(processes) for reader_idx in range(readers_per_process)}

    for client_idx in range(processes):
        out_dir = Path(clients_by_idx.get(client_idx, {}).get("out_dir", tier_dir / f"client_{client_idx}"))
        path = out_dir / "reads.jsonl"
        records, errors = load_jsonl(path)
        if not path.is_file():
            parse_errors.append(f"client_{client_idx}: missing reads.jsonl")
        for err in errors:
            parse_errors.append(f"client_{client_idx}: {err}")
        client_records = []
        for rec in records:
            all_records.append((client_idx, rec))
            client_records.append(rec)

        status_counts = {}
        live_count = 0
        final_count = 0
        final_count_ok_count = 0
        final_sum_ok_count = 0
        attempts = []
        for rec in client_records:
            status = rec.get("status")
            status_counts[status] = status_counts.get(status, 0) + 1
            if rec.get("phase") == "live":
                live_count += 1
            if rec.get("phase") == "final":
                final_count += 1
                if status == "ok" and rec.get("kind") == "count":
                    final_count_ok_count += 1
                if status == "ok" and rec.get("kind") == "sum":
                    final_sum_ok_count += 1
            attempt = rec.get("attempts")
            if isinstance(attempt, int) and not isinstance(attempt, bool) and attempt > 0:
                attempts.append(attempt)
            else:
                parse_errors.append(f"client_{client_idx}: invalid reader attempts {attempt!r}")

        entry = clients_by_idx.get(client_idx, {})
        summary = entry.get("summary") if isinstance(entry.get("summary"), dict) else None
        actual_stats = {
            "reader_observations": len(client_records),
            "reader_ok": status_counts.get("ok", 0),
            "reader_failed": status_counts.get("failed", 0),
            "reader_unknown": status_counts.get("unknown", 0),
            "reader_retries": sum(max(0, value - 1) for value in attempts),
            "reader_max_attempts": max(attempts) if attempts else 0,
            "reader_final_count_ok": final_count_ok_count,
            "reader_final_sum_ok": final_sum_ok_count,
        }
        if summary is None:
            summary_mismatches.append(f"client_{client_idx}: summary.json missing/unreadable")
        else:
            for key, actual_value in actual_stats.items():
                got = summary.get(key)
                if got != actual_value:
                    summary_mismatches.append(f"client_{client_idx}.{key}: summary={got!r} actual={actual_value!r}")
        per_client.append(
            {
                "client": client_idx,
                "reads_path": str(path),
                "exists": path.is_file(),
                "observations": len(client_records),
                "ok": status_counts.get("ok", 0),
                "failed": status_counts.get("failed", 0),
                "unknown": status_counts.get("unknown", 0),
                "live_observations": live_count,
                "final_observations": final_count,
                "attempts": sum(attempts),
                "retries": sum(max(0, value - 1) for value in attempts),
                "max_attempts": max(attempts) if attempts else 0,
                "summary": summary,
                "summary_stats_actual": actual_stats,
            }
        )

    # Group by (client, reader), keeping malformed values visible rather than crashing.
    groups = {}
    unexpected_pairs = set()
    for client_idx, rec in all_records:
        reader_idx = rec.get("reader")
        key = (client_idx, reader_idx)
        if key not in expected_pairs:
            unexpected_pairs.add(key)
        groups.setdefault(key, []).append(rec)

    per_reader = []
    total_status = {}
    total_attempts_values = []
    total_live = 0
    total_final = 0
    for client_idx, rec in all_records:
        status = rec.get("status")
        total_status[status] = total_status.get(status, 0) + 1
        if rec.get("phase") == "live":
            total_live += 1
        if rec.get("phase") == "final":
            total_final += 1
        attempt = rec.get("attempts")
        if isinstance(attempt, int) and not isinstance(attempt, bool) and attempt > 0:
            total_attempts_values.append(attempt)

    for key in sorted(expected_pairs | set(groups.keys()), key=lambda pair: (str(pair[0]), str(pair[1]))):
        client_idx, reader_idx = key
        records = list(groups.get(key, []))
        # Preserve file order for equal seq values while primarily sorting by seq.
        indexed = list(enumerate(records))
        indexed.sort(key=lambda item: (_int_or_none(item[1].get("seq")) if _int_or_none(item[1].get("seq")) is not None else 10**18, item[0]))
        ordered = [rec for _, rec in indexed]

        live_obs = sum(1 for rec in ordered if rec.get("phase") == "live")
        final_obs = sum(1 for rec in ordered if rec.get("phase") == "final")
        final_counts = [rec for rec in ordered if rec.get("phase") == "final" and rec.get("kind") == "count"]
        final_sums = [rec for rec in ordered if rec.get("phase") == "final" and rec.get("kind") == "sum"]
        seqs = [rec.get("seq") for rec in ordered]
        sequence_ok = all(isinstance(seq, int) and not isinstance(seq, bool) for seq in seqs) and len(set(seqs)) == len(seqs)

        count_records = [rec for rec in ordered if rec.get("kind") == "count"]
        count_vals = []
        count_range_issues = []
        count_violations = []
        max_seen = None
        for rec in count_records:
            value = _int_or_none(rec.get("value"))
            seq = rec.get("seq")
            if value is None:
                count_range_issues.append(f"seq {seq}: non-integer COUNT {rec.get('value')!r}")
                continue
            count_vals.append(value)
            if value < 0 or value > expected_count:
                count_range_issues.append(f"seq {seq}: COUNT {value} outside [0,{expected_count}]")
            if max_seen is not None and value < max_seen:
                count_violations.append(f"seq {seq}: COUNT {value} < previous max {max_seen}")
            max_seen = value if max_seen is None else max(max_seen, value)
        count_monotonic = bool(count_records) and not count_violations and all(
            _int_or_none(rec.get("value")) is not None for rec in count_records
        )
        count_range_ok = bool(count_records) and not count_range_issues and all(
            _int_or_none(rec.get("value")) is not None for rec in count_records
        )

        sum_records = [rec for rec in ordered if rec.get("kind") == "sum"]
        sum_vals = []
        sum_issues = []
        sum_null_count = 0
        last_count = None
        for rec in ordered:
            if rec.get("kind") == "count":
                value = _int_or_none(rec.get("value"))
                if value is not None:
                    last_count = value
            elif rec.get("kind") == "sum":
                value = rec.get("value")
                seq = rec.get("seq")
                if value is None:
                    sum_null_count += 1
                    if last_count is not None and last_count > 0:
                        sum_issues.append(f"seq {seq}: SUM is null after observed COUNT {last_count}>0")
                    continue
                ivalue = _int_or_none(value)
                if ivalue is None:
                    sum_issues.append(f"seq {seq}: non-integer SUM {value!r}")
                    continue
                sum_vals.append(ivalue)
                if ivalue < refund_amount or ivalue > gross_amount:
                    sum_issues.append(
                        f"seq {seq}: SUM {ivalue} outside plausible [{refund_amount},{gross_amount}]"
                    )
            elif rec.get("kind") not in (None, "count", "sum"):
                sum_issues.append(f"unknown observation kind {rec.get('kind')!r}")
        final_count_records = [rec for rec in final_counts]
        final_sum_records = [rec for rec in final_sums]
        final_count_value = _int_or_none(final_count_records[-1].get("value")) if final_count_records else None
        final_sum_value = _int_or_none(final_sum_records[-1].get("value")) if final_sum_records else None
        final_pair_ok = (
            bool(final_count_records)
            and bool(final_sum_records)
            and final_count_value is not None
            and final_sum_value is not None
        )
        if final_sum_records and _int_or_none(final_sum_records[-1].get("value")) is None:
            sum_issues.append("final SUM is null/non-integer")
        if final_count_records and _int_or_none(final_count_records[-1].get("value")) is None:
            count_range_issues.append("final COUNT is null/non-integer")

        has_live = live_obs > 0
        has_final = final_obs > 0
        per_reader.append(
            {
                "client": client_idx,
                "reader": reader_idx,
                "observations": len(ordered),
                "ok": sum(1 for rec in ordered if rec.get("status") == "ok"),
                "failed": sum(1 for rec in ordered if rec.get("status") == "failed"),
                "unknown": sum(1 for rec in ordered if rec.get("status") == "unknown"),
                "live_observations": live_obs,
                "final_observations": final_obs,
                "has_live": has_live,
                "has_final": has_final,
                "final_count_and_sum_present": bool(final_pair_ok),
                "sequence_ok": bool(sequence_ok),
                "count_observations": len(count_records),
                "count_min": min(count_vals) if count_vals else None,
                "count_max": max(count_vals) if count_vals else None,
                "count_monotonic": bool(count_monotonic),
                "count_range_ok": bool(count_range_ok),
                "count_violations": count_violations[:10],
                "count_range_issues": count_range_issues[:10],
                "sum_observations": len(sum_records),
                "sum_min": min(sum_vals) if sum_vals else None,
                "sum_max": max(sum_vals) if sum_vals else None,
                "sum_null_count": sum_null_count,
                "sum_issues": sum_issues[:10],
                "final_count": final_count_value,
                "final_sum": final_sum_value,
            }
        )

    expected_readers = [item for item in per_reader if (item["client"], item["reader"]) in expected_pairs]
    missing_reader_threads = sorted(
        [list(pair) for pair in expected_pairs - set(groups.keys())], key=lambda pair: (str(pair[0]), str(pair[1]))
    )
    all_expected_present = len(expected_readers) == len(expected_pairs) and not missing_reader_threads
    all_readers_have_live_final = all_expected_present and all(
        item["has_live"] and item["has_final"] for item in expected_readers
    )
    all_final_pairs_present = all_expected_present and all(
        item["final_count_and_sum_present"] for item in expected_readers
    )
    all_count_monotonic = all_expected_present and all(item["count_monotonic"] for item in expected_readers)
    all_count_range_ok = all_expected_present and all(item["count_range_ok"] for item in expected_readers)
    all_sum_valid = all_expected_present and all(
        not item["sum_issues"] and item["final_count_and_sum_present"] for item in expected_readers
    )
    all_status_ok = (
        len(all_records) > 0
        and total_status.get("ok", 0) == len(all_records)
        and total_status.get("failed", 0) == 0
        and total_status.get("unknown", 0) == 0
    )
    count_values_all = [
        item["count_min"] for item in expected_readers if item["count_min"] is not None
    ] + [item["count_max"] for item in expected_readers if item["count_max"] is not None]
    sum_values_all = [item["sum_min"] for item in expected_readers if item["sum_min"] is not None] + [
        item["sum_max"] for item in expected_readers if item["sum_max"] is not None
    ]
    count_min = min(count_values_all) if count_values_all else None
    count_max = max(count_values_all) if count_values_all else None
    sum_min = min(sum_values_all) if sum_values_all else None
    sum_max = max(sum_values_all) if sum_values_all else None

    total_attempts = sum(total_attempts_values)
    result["readers"] = {
        "observations": len(all_records),
        "ok": total_status.get("ok", 0),
        "failed": total_status.get("failed", 0),
        "unknown": total_status.get("unknown", 0),
        "attempts": total_attempts,
        "retries": sum(max(0, value - 1) for value in total_attempts_values),
        "max_attempts": max(total_attempts_values) if total_attempts_values else 0,
        "live_observations": total_live,
        "final_observations": total_final,
        "expected_reader_threads": processes * readers_per_process,
        "actual_reader_threads": len(groups),
        "missing_reader_threads": missing_reader_threads,
        "unexpected_reader_threads": sorted(
            [list(pair) for pair in unexpected_pairs], key=lambda pair: (str(pair[0]), str(pair[1]))
        ),
        "count_monotonic": bool(all_count_monotonic),
        "count_non_decreasing_all": bool(all_count_monotonic),
        "count_in_range": bool(all_count_range_ok),
        "count_min": count_min,
        "count_max": count_max,
        "sum_min": sum_min,
        "sum_max": sum_max,
        "sum_null_count": sum(item["sum_null_count"] for item in per_reader),
        "sum_monotonic_asserted": False,
        "final_not_asserted_against_global": True,
        "per_reader": per_reader,
        "per_client": per_client,
    }

    add_check(checks, "readers.reads_parseable", not parse_errors, detail=clip("; ".join(parse_errors), 500))
    add_check(
        checks,
        "readers.expected_reader_threads",
        all_expected_present and not unexpected_pairs,
        detail=(
            f"expected pairs={processes * readers_per_process}; present={len(expected_readers)}; "
            f"missing={missing_reader_threads}; unexpected={sorted(expected_pairs ^ set(groups.keys()))}"
        ),
        expected=processes * readers_per_process,
        actual=len(expected_readers),
    )
    add_check(
        checks,
        "readers.has_observations",
        len(all_records) > 0,
        detail=f"observations={len(all_records)}",
        actual=len(all_records),
    )
    add_check(
        checks,
        "readers.all_status_ok",
        all_status_ok,
        detail=f"observations={len(all_records)} ok={total_status.get('ok', 0)} failed={total_status.get('failed', 0)} unknown={total_status.get('unknown', 0)}",
        expected={"ok": len(all_records), "failed": 0, "unknown": 0},
        actual={
            "ok": total_status.get("ok", 0),
            "failed": total_status.get("failed", 0),
            "unknown": total_status.get("unknown", 0),
        },
    )
    add_check(
        checks,
        "readers.per_reader_live_and_final",
        all_readers_have_live_final,
        detail=(
            f"readers with live+final={sum(1 for item in expected_readers if item['has_live'] and item['has_final'])}/{processes * readers_per_process}; "
            + ", ".join(
                f"c{item['client']}/r{item['reader']}=live:{item['live_observations']},final:{item['final_observations']}"
                for item in expected_readers
            )
        ),
    )
    add_check(
        checks,
        "readers.final_count_and_sum_present",
        all_final_pairs_present,
        detail=", ".join(
            f"c{item['client']}/r{item['reader']}={item['final_count_and_sum_present']}" for item in expected_readers
        ),
    )
    add_check(
        checks,
        "readers.count_non_decreasing",
        all_count_monotonic,
        detail=", ".join(
            f"c{item['client']}/r{item['reader']}={item['count_monotonic']}"
            + (f" violations={clip('; '.join(item['count_violations']), 160)}" if item["count_violations"] else "")
            for item in expected_readers
        ),
        expected=True,
        actual=all_count_monotonic,
    )
    add_check(
        checks,
        "readers.count_in_range",
        all_count_range_ok,
        detail=f"range=[0,{expected_count}], observed=[{count_min},{count_max}], readers_ok={sum(1 for item in expected_readers if item['count_range_ok'])}/{len(expected_readers)}",
    )
    add_check(
        checks,
        "readers.sums_valid",
        all_sum_valid,
        detail=(
            f"observed SUM range=[{sum_min},{sum_max}], null_count={sum(item['sum_null_count'] for item in per_reader)}, "
            f"plausible=[{refund_amount},{gross_amount}], monotonic_asserted=False; issues="
            + clip(
                "; ".join(
                    f"c{item['client']}/r{item['reader']}: {issue}"
                    for item in expected_readers
                    for issue in item["sum_issues"]
                ),
                450,
            )
        ),
    )
    add_check(
        checks,
        "readers.summary_consistency",
        not summary_mismatches,
        detail=clip("; ".join(summary_mismatches), 500),
        expected="per-process summary reader_* matches reads.jsonl",
        actual=summary_mismatches,
    )


# ── Tier orchestration ──────────────────────────────────────────────────────
def new_tier_result(cfg, runtime_dir):
    return {
        "label": f"tier_{cfg['threads']}",
        "threads": cfg["threads"],
        "processes": cfg["processes"],
        "writers_per_process": cfg["writers_per_process"],
        "readers_per_process": cfg["readers_per_process"],
        "writers_total": cfg["processes"] * cfg["writers_per_process"],
        "readers_total": cfg["processes"] * cfg["readers_per_process"],
        "status": "FAIL",
        "started_at": now_iso(),
        "finished_at": None,
        "duration_ms": None,
        "ports": {"raft": [], "metrics": []},
        "checks": [],
        "checks_passed": 0,
        "checks_total": 0,
        "failures": [],
        "error": None,
        "cluster": {
            "runtime_dir": str(runtime_dir),
            "node_commands": [],
            "node_logs": [],
            "readyz": None,
            "startup": None,
            "post_create": None,
            "final": None,
        },
        "shards": {},
        "workload": {
            "wall_ms": None,
            "timeout_seconds": None,
            "timed_out": None,
            "aborted_reason": None,
            "clients": [],
            "launch_errors": [],
            "cleanup": None,
        },
        "writes": {
            "total": 0,
            "ok": 0,
            "failed": 0,
            "unknown": 0,
            "attempts": 0,
            "retries": 0,
            "ops_with_retries": 0,
            "max_attempts": 0,
            "summary_retries": 0,
            "summary_max_attempts": 0,
            "event_ids_unique": False,
            "event_ids_match_plan": False,
            "per_client": [],
        },
        "readers": {
            "observations": 0,
            "ok": 0,
            "failed": 0,
            "unknown": 0,
            "attempts": 0,
            "retries": 0,
            "max_attempts": 0,
            "live_observations": 0,
            "final_observations": 0,
            "expected_reader_threads": cfg["processes"] * cfg["readers_per_process"],
            "actual_reader_threads": 0,
            "missing_reader_threads": [],
            "unexpected_reader_threads": [],
            "count_monotonic": False,
            "count_in_range": False,
            "count_min": None,
            "count_max": None,
            "sum_min": None,
            "sum_max": None,
            "sum_null_count": 0,
            "sum_monotonic_asserted": False,
            "final_not_asserted_against_global": True,
            "per_reader": [],
            "per_client": [],
        },
        "database": {
            "ddl": None,
            "queries": [],
            "all_queries_ok": False,
            "checks_passed": 0,
            "checks_total": 0,
            "totals": {},
            "by_kind": {},
            "by_channel": {},
        },
        "cleanup": None,
    }


def finalize_tier(result, started_mono):
    result["finished_at"] = now_iso()
    result["duration_ms"] = round((time.monotonic() - started_mono) * 1000)
    checks = result["checks"]
    db_checks = [check for check in checks if check["name"].startswith("db.")]
    result["database"]["checks_passed"] = sum(1 for check in db_checks if check["ok"])
    result["database"]["checks_total"] = len(db_checks)
    result["checks_passed"] = sum(1 for check in checks if check["ok"])
    result["checks_total"] = len(checks)
    result["failures"] = [
        {"check": check["name"], "detail": check.get("detail", "")}
        for check in checks
        if not check["ok"]
    ]
    result["status"] = "PASS" if checks and not result["failures"] and result["error"] is None else "FAIL"


def run_tier(cfg, args, run_dir, temp_root, model_info):
    label = f"tier_{cfg['threads']}"
    tier_dir = run_dir / label
    runtime_dir = temp_root / label
    tier_dir.mkdir(parents=True, exist_ok=True)
    runtime_dir.mkdir(parents=True, exist_ok=True)
    result = new_tier_result(cfg, runtime_dir)
    checks = result["checks"]
    started_mono = time.monotonic()
    node_entries = []
    node_handles = []
    raft_ports = []
    metrics_ports = []

    try:
        ports = allocate_free_ports(6)
        raft_ports = ports[:3]
        metrics_ports = ports[3:]
        result["ports"] = {"raft": raft_ports, "metrics": metrics_ports}
        ports_ok = len(set(ports)) == 6
        add_check(checks, "ports.allocated_unique", ports_ok, detail=f"ports={ports}", expected=6, actual=len(set(ports)))
        if not ports_ok:
            return result
        write_json(
            tier_dir / "tier_config.json",
            {
                "label": label,
                "threads": cfg["threads"],
                "processes": cfg["processes"],
                "writers_per_process": cfg["writers_per_process"],
                "readers_per_process": cfg["readers_per_process"],
                "writers_total": cfg["processes"] * cfg["writers_per_process"],
                "readers_total": cfg["processes"] * cfg["readers_per_process"],
                "ports": result["ports"],
            },
        )

        shard_result = prepare_shards(
            tier_dir, model_info["plan_rows"], model_info["plan_path"], cfg["processes"], checks
        )
        result["shards"] = shard_result
        if not shard_result["command_ok"] or not shard_result["files_valid"] or not shard_result["union_ok"]:
            add_check(checks, "workload.executed", False, detail="skipped: sharding failed")
            return result

        node_entries, node_handles, launch_errors = start_cluster(
            tier_dir, runtime_dir, raft_ports, metrics_ports
        )
        result["cluster"]["node_commands"] = [entry["command"] for entry in node_entries]
        result["cluster"]["node_logs"] = [
            {"node": entry["node"], "pid": entry["pid"], "log": entry["log_path"]} for entry in node_entries
        ]
        nodes_started = len(node_entries) == 3 and not launch_errors
        add_check(
            checks,
            "cluster.nodes_started",
            nodes_started,
            detail=f"started={len(node_entries)}/3 launch_errors={clip(json.dumps(launch_errors, ensure_ascii=False), 400)}",
            expected=3,
            actual=len(node_entries),
        )
        if not nodes_started:
            add_check(checks, "workload.executed", False, detail="skipped: cluster did not start")
            return result

        ready_ok, startup_snaps, startup_state, ready_info = wait_for_cluster_state(
            metrics_ports,
            READY_TIMEOUT_SECONDS,
            min_common_commit=1,
            procs=node_entries,
            require_readyz=True,
        )
        save_metric_snapshots(startup_snaps, tier_dir, "metrics_startup")
        result["cluster"]["readyz"] = ready_info
        write_json(tier_dir / "readyz.json", ready_info)
        result["cluster"]["startup"] = startup_state
        add_check(
            checks,
            "cluster.startup_converged",
            ready_ok,
            detail=(
                f"readyz={ {k: v.get('status') if isinstance(v, dict) else v for k, v in ready_info.items() if k not in ('exited_nodes',)} }; "
                f"leader_node={startup_state.get('leader_node')} term={startup_state.get('term')} "
                f"commit={startup_state.get('common_commit_index')} applied={startup_state.get('common_applied_index')}; "
                f"reason={clip(startup_state.get('reason', ''), 400)}"
            ),
        )
        if not ready_ok:
            add_check(checks, "workload.executed", False, detail="skipped: startup did not converge")
            return result
        baseline_commit = startup_state["common_commit_index"]

        ddl_rec = execute_sql(raft_ports, DDL, "00_create_table", tier_dir / "sql")
        result["database"]["ddl"] = ddl_rec
        ddl_rc_ok = ddl_rec["returncode"] == 0 and not ddl_rec["timed_out"]
        ddl_output_ok = sql_output_ok(ddl_rec) and "Table created" in (ddl_rec.get("stdout") or "")
        add_check(
            checks,
            "ddl.rc_zero",
            ddl_rc_ok,
            detail=f"rc={ddl_rec['returncode']} timed_out={ddl_rec['timed_out']} stdout={clip(ddl_rec['stdout'], 240)!r} stderr={clip(ddl_rec['stderr'], 160)!r}",
            expected=0,
            actual=ddl_rec["returncode"],
        )
        add_check(
            checks,
            "ddl.output_ok",
            ddl_output_ok,
            detail=f"stdout={clip(ddl_rec['stdout'], 300)!r}",
            expected="Table created ... + OK",
            actual=clip(ddl_rec["stdout"], 300),
        )
        if not (ddl_rc_ok and ddl_output_ok):
            add_check(checks, "workload.executed", False, detail="skipped: CREATE TABLE failed; DDL never retried")
            return result

        post_ok, post_snaps, post_state, _ = wait_for_cluster_state(
            metrics_ports,
            CONVERGE_TIMEOUT_SECONDS,
            min_common_commit=baseline_commit + 1,
            procs=node_entries,
            require_readyz=False,
        )
        save_metric_snapshots(post_snaps, tier_dir, "metrics_post_create")
        result["cluster"]["post_create"] = post_state
        add_check(
            checks,
            "cluster.post_create_converged",
            post_ok,
            detail=(
                f"before_commit={baseline_commit} common_commit={post_state.get('common_commit_index')} "
                f"applied={post_state.get('common_applied_index')} term={post_state.get('term')} "
                f"leader_node={post_state.get('leader_node')}; reason={clip(post_state.get('reason', ''), 400)}"
            ),
            expected=f">= {baseline_commit + 1}",
            actual=post_state.get("common_commit_index"),
        )
        if not post_ok:
            add_check(checks, "workload.executed", False, detail="skipped: DDL did not converge before workload")
            return result
        post_create_commit = post_state["common_commit_index"]

        workload = run_workload(tier_dir, cfg, raft_ports, args.timeout)
        result["workload"] = workload
        write_json(tier_dir / "workload.json", workload)
        add_check(
            checks,
            "clients.all_launched",
            len(workload["clients"]) == cfg["processes"] and not workload["launch_errors"],
            detail=f"launched={len(workload['clients'])}/{cfg['processes']} launch_errors={workload['launch_errors']}",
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
        add_check(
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
        add_check(
            checks,
            "workload.no_timeout_or_abort",
            no_abort,
            detail=f"timed_out={workload['timed_out']} aborted_reason={workload['aborted_reason']} timeout_seconds={workload['timeout_seconds']}",
            expected={"timed_out": False, "aborted_reason": None},
            actual={"timed_out": workload["timed_out"], "aborted_reason": workload["aborted_reason"]},
        )

        analyze_writes(result, tier_dir, cfg, model_info, checks)
        analyze_readers(result, tier_dir, cfg, model_info, checks)

        # Wait for post-workload convergence, capture metric snapshots, then do DB checks.
        final_ok, final_snaps, final_state, _ = wait_for_cluster_state(
            metrics_ports,
            CONVERGE_TIMEOUT_SECONDS,
            min_common_commit=post_create_commit,
            procs=node_entries,
            require_readyz=False,
        )
        save_metric_snapshots(final_snaps, tier_dir, "metrics_final")
        result["cluster"]["final"] = final_state
        add_check(
            checks,
            "cluster.final_converged",
            final_ok,
            detail=(
                f"leader_node={final_state.get('leader_node')} term={final_state.get('term')} "
                f"commit={final_state.get('common_commit_index')} applied={final_state.get('common_applied_index')} "
                f"min_commit={post_create_commit}; reason={clip(final_state.get('reason', ''), 400)}"
            ),
            expected={"apply_lag": 0, "commit_equals_applied_across_nodes": True},
            actual={
                "commit": [node.get("commit_index") for node in final_state.get("nodes", [])],
                "applied": [node.get("last_applied") for node in final_state.get("nodes", [])],
                "apply_lag": [node.get("apply_lag") for node in final_state.get("nodes", [])],
            },
        )

        totals = model_info["expected"]["totals"]
        query_specs = [
            ("count", "SELECT COUNT(*) FROM order_events;", totals["count"], "totals.count"),
            ("sum_amount", "SELECT SUM(amount) FROM order_events;", totals["net_amount"], "totals.net_amount"),
            ("sum_event_id", "SELECT SUM(event_id) FROM order_events;", totals["event_id_sum"], "totals.event_id_sum"),
            ("sum_order_id", "SELECT SUM(order_id) FROM order_events;", totals["order_id_sum"], "totals.order_id_sum"),
        ]
        for kind in sorted(model_info["expected"]["by_kind"], key=lambda key: int(key)):
            entry = model_info["expected"]["by_kind"][kind]
            query_specs.append(
                (f"kind_{kind}_count", f"SELECT COUNT(*) FROM order_events WHERE order_kind={int(kind)};", entry["count"], f"by_kind.{kind}.count")
            )
            query_specs.append(
                (f"kind_{kind}_amount", f"SELECT SUM(amount) FROM order_events WHERE order_kind={int(kind)};", entry["amount"], f"by_kind.{kind}.amount")
            )
        for channel in sorted(model_info["expected"]["by_channel"], key=lambda key: int(key)):
            entry = model_info["expected"]["by_channel"][channel]
            query_specs.append(
                (f"channel_{channel}_count", f"SELECT COUNT(*) FROM order_events WHERE channel={int(channel)};", entry["count"], f"by_channel.{channel}.count")
            )
            query_specs.append(
                (f"channel_{channel}_amount", f"SELECT SUM(amount) FROM order_events WHERE channel={int(channel)};", entry["amount"], f"by_channel.{channel}.amount")
            )

        parsed_by_label = {}
        all_queries_ok = True
        all_nodes_dead = all(entry["proc"].poll() is not None for entry in node_entries)
        for q_index, (label_name, sql, expected_value, ledger_field) in enumerate(query_specs, start=1):
            slug = f"{q_index:02d}_{label_name}"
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
                rec = execute_sql(raft_ports, sql, slug, tier_dir / "sql")
                valid, parsed, reason = sql_numeric_result(rec)
            rec["label_name"] = label_name
            rec["expected"] = expected_value
            rec["ledger_field"] = ledger_field
            rec["parsed_value"] = parsed
            rec["parse_valid"] = valid
            rec["parse_reason"] = reason
            result["database"]["queries"].append(rec)
            parsed_by_label[label_name] = parsed if valid else None
            query_ok = bool(valid and parsed == expected_value and sql_output_ok(rec))
            all_queries_ok = all_queries_ok and query_ok
            add_check(
                checks,
                f"db.{label_name}",
                query_ok,
                detail=(
                    f"sql={sql!r}; rc={rec.get('returncode')} timed_out={rec.get('timed_out')} "
                    f"stdout={clip(rec.get('stdout', ''), 200)!r} parsed={parsed!r} {reason}"
                ),
                expected=expected_value,
                actual=parsed,
            )

        result["database"]["all_queries_ok"] = bool(
            all_queries_ok
            and all(
                rec.get("returncode") == 0 and not rec.get("timed_out") and sql_output_ok(rec)
                for rec in result["database"]["queries"]
            )
        )
        result["database"]["totals"] = {
            "count": parsed_by_label.get("count"),
            "net_amount": parsed_by_label.get("sum_amount"),
            "event_id_sum": parsed_by_label.get("sum_event_id"),
            "order_id_sum": parsed_by_label.get("sum_order_id"),
        }
        result["database"]["by_kind"] = {
            str(kind): {
                "count": parsed_by_label.get(f"kind_{kind}_count"),
                "amount": parsed_by_label.get(f"kind_{kind}_amount"),
            }
            for kind in sorted(model_info["expected"]["by_kind"], key=lambda key: int(key))
        }
        result["database"]["by_channel"] = {
            str(channel): {
                "count": parsed_by_label.get(f"channel_{channel}_count"),
                "amount": parsed_by_label.get(f"channel_{channel}_amount"),
            }
            for channel in sorted(model_info["expected"]["by_channel"], key=lambda key: int(key))
        }
        result["database"]["expected"] = {
            "totals": model_info["expected"]["totals"],
            "by_kind": model_info["expected"]["by_kind"],
            "by_channel": model_info["expected"]["by_channel"],
        }
        write_json(tier_dir / "database_results.json", result["database"])
        return result
    except Exception as exc:
        result["error"] = f"{type(exc).__name__}: {exc}"
        add_check(checks, "tier.execution", False, detail=result["error"])
        return result
    finally:
        cleanup = cleanup_tier(
            node_entries, node_handles, raft_ports, metrics_ports, runtime_dir, args.keep
        )
        result["cleanup"] = cleanup
        add_check(
            checks,
            "cleanup.nodes_stopped",
            cleanup["nodes_stopped"],
            detail=(
                f"leftover_pids={cleanup.get('leftover_processes')} "
                f"nodes={[{'node': n['node'], 'pid': n['pid'], 'rc': n['returncode'], 'term': n['term_sent'], 'kill': n['kill_sent']} for n in cleanup.get('nodes', [])]}"
            ),
        )
        add_check(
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
        add_check(checks, "cleanup.runtime_dirs", cleanup["runtime_ok"], detail=runtime_detail)
        finalize_tier(result, started_mono)
        write_json(tier_dir / "tier_result.json", result)


# ── Report and stdout table ─────────────────────────────────────────────────
def _fmt(value):
    return "—" if value is None else str(value)


def _cleanup_ok(cleanup):
    return bool(
        cleanup
        and cleanup.get("nodes_stopped")
        and cleanup.get("ports_closed")
        and cleanup.get("runtime_ok")
    )


def _tier_failure_lines(tier):
    return [f"{tier['label']} :: {item['check']} :: {clip(item.get('detail', ''), 450)}" for item in tier.get("failures", [])]


def build_report(summary):
    lines = []
    overall = summary.get("overall", "FAIL")
    env = summary.get("environment", {})
    options = summary.get("options", {})
    lines.append("# 电商订单事件启动阶梯冒烟报告（历史开发阶段 Step 3）")
    lines.append("")
    lines.append(f"- 结论：**{overall}**")
    lines.append(f"- 运行目录：`{summary['paths']['run_dir']}`")
    lines.append(f"- 开始 / 结束：{summary.get('started_at')} / {summary.get('finished_at')}（总耗时 {summary.get('duration_ms')} ms）")
    lines.append(
        f"- 环境：{_fmt(env.get('platform'))}；kernel `{_fmt(env.get('kernel'))}`；WSL={_fmt(env.get('wsl'))}；"
        f"Python `{clip(env.get('python_version'), 80)}`"
    )
    lines.append(
        f"- 代码：分支 `{_fmt(env.get('git_branch'))}` @ `{_fmt(env.get('git_head_short'))}`（未提交；运行前 `git status --short` 共 {len(env.get('git_status_short', []))} 项，未做 commit）"
    )
    bins = env.get("binaries", {})
    lines.append(
        "- 二进制 sha256："
        + "；".join(
            f"`{name}` `{clip(info.get('sha256'), 24)}…`" for name, info in bins.items()
        )
    )
    rerun = f"python3 scripts/demo/ecommerce_startup_smoke.py --seed {options.get('seed')} --timeout {options.get('timeout_seconds')}"
    if options.get("out_root") and str(options.get("out_root")) != str(DEFAULT_OUT_ROOT.resolve()):
        rerun += f" --out-root {options.get('out_root')}"
    if options.get("keep"):
        rerun += " --keep"
    lines.append(f"- 复现命令：`{rerun}`")
    lines.append("- 口径：单机 WSL 上启动 3 个真实 `bustub-replica` 进程；每档全新数据目录与动态端口；真实并发 `chaos-client`；不注入故障；不执行 `--sql-setup`；不生成定制版或投递。")
    lines.append("")

    lines.append("## 阶梯总览")
    lines.append("")
    lines.append(
        "| 阶梯(线程) | 进程 | 写/读线程合计 | 负载墙钟(ms) | 写入 ok/fail/unk | 重试/最大尝试 | 读观测 ok/fail/unk | COUNT 单调 | DB 检查 | 收敛 | 清理 | 结果 |"
    )
    lines.append("|---|---:|---:|---:|---|---|---|---|---|---|---|---|")
    for tier in summary.get("tiers", []):
        writes = tier.get("writes", {})
        readers = tier.get("readers", {})
        db = tier.get("database", {})
        final_state = (tier.get("cluster") or {}).get("final") or {}
        cleanup = tier.get("cleanup")
        lines.append(
            "| {threads} | {procs} | {w}/{r} | {wall} | {ok}/{fail}/{unk} | {retries}/{max_att} | {robs} {rok}/{rfail}/{runk} | {mono} | {dbp}/{dbt} | {conv} | {clean} | **{status}** |".format(
                threads=tier["threads"],
                procs=tier["processes"],
                w=tier.get("writers_total"),
                r=tier.get("readers_total"),
                wall=_fmt((tier.get("workload") or {}).get("wall_ms")),
                ok=_fmt(writes.get("ok")),
                fail=_fmt(writes.get("failed")),
                unk=_fmt(writes.get("unknown")),
                retries=_fmt(writes.get("retries")),
                max_att=_fmt(writes.get("max_attempts")),
                robs=_fmt(readers.get("observations")),
                rok=_fmt(readers.get("ok")),
                rfail=_fmt(readers.get("failed")),
                runk=_fmt(readers.get("unknown")),
                mono="是" if readers.get("count_monotonic") else "否",
                dbp=_fmt(db.get("checks_passed")),
                dbt=_fmt(db.get("checks_total")),
                conv="是" if final_state.get("ok") else "否",
                clean="OK" if _cleanup_ok(cleanup) else "FAIL",
                status=tier.get("status", "FAIL"),
            )
        )
    if not summary.get("tiers"):
        lines.append("| — | — | — | — | — | — | — | — | — | — | — | **FAIL** |")
    lines.append("")

    model = summary.get("model")
    if model:
        exp = model["expected_ledger"]
        totals = exp["totals"]
        lines.append("## 模型与期望账本")
        lines.append("")
        lines.append(
            f"- profile=`{model.get('profile')}`，seed=`{model.get('seed')}`，rows={model.get('row_count')}；"
            f"plan sha256 `{model.get('plan_sha256')}`；ledger sha256 `{model.get('ledger_sha256')}`。"
        )
        lines.append(
            f"- totals：COUNT={totals['count']}，SUM(amount)={totals['net_amount']}，SUM(event_id)={totals['event_id_sum']}，"
            f"SUM(order_id)={totals['order_id_sum']}；毛额={totals['gross_amount']}，退款带符号合计={totals['refund_amount']}。"
        )
        lines.append("")
        lines.append("| order_kind | 名称 | count | amount |")
        lines.append("|---|---|---:|---:|")
        for kind in sorted(exp["by_kind"], key=lambda key: int(key)):
            entry = exp["by_kind"][kind]
            lines.append(f"| {kind} | {entry.get('name', '—')} | {entry['count']} | {entry['amount']} |")
        lines.append("")
        lines.append("| channel | 名称 | count | amount |")
        lines.append("|---|---|---:|---:|")
        for channel in sorted(exp["by_channel"], key=lambda key: int(key)):
            entry = exp["by_channel"][channel]
            lines.append(f"| {channel} | {entry.get('name', '—')} | {entry['count']} | {entry['amount']} |")
        lines.append("")

    lines.append("## 各阶梯详情")
    lines.append("")
    exp = model["expected_ledger"] if model else {}
    for tier in summary.get("tiers", []):
        cluster = tier.get("cluster") or {}
        workload = tier.get("workload") or {}
        writes = tier.get("writes") or {}
        readers = tier.get("readers") or {}
        database = tier.get("database") or {}
        cleanup = tier.get("cleanup") or {}
        lines.append(f"### {tier['label']}（{tier['threads']} 线程 / {tier['processes']} 进程）— {tier.get('status')}")
        lines.append("")
        lines.append(
            f"- 配置：每进程 {tier['writers_per_process']} 写 + {tier['readers_per_process']} 读；合计 {tier['writers_total']} 写 + {tier['readers_total']} 读；"
            f"raft 端口 `{tier.get('ports', {}).get('raft')}`，metrics 端口 `{tier.get('ports', {}).get('metrics')}`；"
            f"负载墙钟 {_fmt(workload.get('wall_ms'))} ms，本档总耗时 {_fmt(tier.get('duration_ms'))} ms。"
        )
        shard_rows = [item.get("rows") for item in (tier.get("shards") or {}).get("files", [])]
        startup = cluster.get("startup") or {}
        post_create = cluster.get("post_create") or {}
        lines.append(
            f"- 写入：{_fmt(writes.get('ok'))}/{exp.get('row_count')} ok；failed={_fmt(writes.get('failed'))}，unknown={_fmt(writes.get('unknown'))}；"
            f"attempts={_fmt(writes.get('attempts'))}，retries={_fmt(writes.get('retries'))}，ops_with_retries={_fmt(writes.get('ops_with_retries'))}，max_attempts={_fmt(writes.get('max_attempts'))}；"
            f"shard 行数={shard_rows}；并集=plan：{'是' if (tier.get('shards') or {}).get('union_ok') else '否'}；event_id 唯一且覆盖 plan：{'是' if writes.get('event_ids_unique') and writes.get('event_ids_match_plan') else '否'}。"
        )
        lines.append(
            f"- 集群/建表：启动收敛 commit={_fmt(startup.get('common_commit_index'))}（leader=node {_fmt(startup.get('leader_node'))}, term={_fmt(startup.get('term'))}）；"
            f"`CREATE TABLE` 仅一次（rc={_fmt((database.get('ddl') or {}).get('returncode'))}）；建表后收敛 commit={_fmt(post_create.get('common_commit_index'))}。"
        )
        final_state = cluster.get("final") or {}
        lines.append(
            f"- 负载后收敛：**{'是' if final_state.get('ok') else '否'}**（leader=node {_fmt(final_state.get('leader_node'))}, term={_fmt(final_state.get('term'))}, "
            f"common commit={_fmt(final_state.get('common_commit_index'))}, applied={_fmt(final_state.get('common_applied_index'))}；"
            f"问题：{clip(final_state.get('reason', '') or '无', 250)}）。"
        )
        if final_state.get("nodes"):
            lines.append("")
            lines.append("| 节点 | raft_role | leader_id | term | commit | last_applied | apply_lag |")
            lines.append("|---:|---|---:|---:|---:|---:|---:|")
            for node in final_state["nodes"]:
                lines.append(
                    f"| {node.get('node')} | {_fmt(node.get('role'))} ({_fmt(node.get('raft_role'))}) | {_fmt(node.get('leader_id'))} | {_fmt(node.get('term'))} | "
                    f"{_fmt(node.get('commit_index'))} | {_fmt(node.get('last_applied'))} | {_fmt(node.get('apply_lag'))} |"
                )
            lines.append("")
        actual_totals = database.get("totals") or {}
        exp_totals = exp.get("totals", {})
        lines.append(
            f"- 数据库核对：**{_fmt(database.get('checks_passed'))}/{_fmt(database.get('checks_total'))}** 项通过；全部查询 rc=0 且末行 OK："
            f"**{'是' if database.get('all_queries_ok') else '否'}**。实际/期望：COUNT {_fmt(actual_totals.get('count'))}/{_fmt(exp_totals.get('count'))}，"
            f"SUM(amount) {_fmt(actual_totals.get('net_amount'))}/{_fmt(exp_totals.get('net_amount'))}，"
            f"SUM(event_id) {_fmt(actual_totals.get('event_id_sum'))}/{_fmt(exp_totals.get('event_id_sum'))}，"
            f"SUM(order_id) {_fmt(actual_totals.get('order_id_sum'))}/{_fmt(exp_totals.get('order_id_sum'))}。"
        )
        if exp:
            kind_parts = []
            for kind in sorted(exp["by_kind"], key=lambda key: int(key)):
                want = exp["by_kind"][kind]
                got = (database.get("by_kind") or {}).get(kind, {})
                good = got.get("count") == want["count"] and got.get("amount") == want["amount"]
                kind_parts.append(
                    f"{kind}: count {_fmt(got.get('count'))}/{want['count']}, amount {_fmt(got.get('amount'))}/{want['amount']} {'✓' if good else '✗'}"
                )
            lines.append("- 按 kind（实际/期望）：" + "；".join(kind_parts) + "。")
            channel_parts = []
            for channel in sorted(exp["by_channel"], key=lambda key: int(key)):
                want = exp["by_channel"][channel]
                got = (database.get("by_channel") or {}).get(channel, {})
                good = got.get("count") == want["count"] and got.get("amount") == want["amount"]
                channel_parts.append(
                    f"{channel}: {_fmt(got.get('count'))}/{want['count']}, {_fmt(got.get('amount'))}/{want['amount']} {'✓' if good else '✗'}"
                )
            lines.append("- 按 channel（count/amount，实际/期望）：" + "；".join(channel_parts) + "。")
        lines.append(
            f"- 读取：观测 {_fmt(readers.get('observations'))}，ok={_fmt(readers.get('ok'))}，failed={_fmt(readers.get('failed'))}，unknown={_fmt(readers.get('unknown'))}；"
            f"attempts={_fmt(readers.get('attempts'))}，retries={_fmt(readers.get('retries'))}，max_attempts={_fmt(readers.get('max_attempts'))}；"
            f"live/final 观测={_fmt(readers.get('live_observations'))}/{_fmt(readers.get('final_observations'))}；"
            f"读者线程（出现/期望）={_fmt(readers.get('actual_reader_threads'))}/{_fmt(readers.get('expected_reader_threads'))}。"
        )
        lines.append(
            f"- 读取约束：COUNT 按 seq 非降=**{'是' if readers.get('count_monotonic') else '否'}**，COUNT 范围 [{_fmt(readers.get('count_min'))}, {_fmt(readers.get('count_max'))}]（要求 0..{exp.get('row_count')}）；"
            f"SUM 范围 [{_fmt(readers.get('sum_min'))}, {_fmt(readers.get('sum_max'))}]，null 次数={_fmt(readers.get('sum_null_count'))}；"
            f"**未断言 SUM 单调**（退款负数交错），每进程 final 仅记录、不当作全局真值。"
        )
        finals = []
        for reader in readers.get("per_reader", []):
            finals.append(
                f"c{reader.get('client')}/r{reader.get('reader')} COUNT={_fmt(reader.get('final_count'))},SUM={_fmt(reader.get('final_sum'))}"
            )
        if finals:
            lines.append("- 各读者 final（记录值，不作全局断言）：" + "；".join(finals) + "。")
        lines.append(
            f"- 清理：nodes_stopped={cleanup.get('nodes_stopped')}，残留进程={cleanup.get('leftover_processes')}，"
            f"端口全关={cleanup.get('ports_closed')}（仍开={cleanup.get('open_ports_after')}），"
            f"runtime {'保留' if cleanup.get('runtime_dir_kept') else '已删除'}（removed={cleanup.get('runtime_removed')}，{'OK' if cleanup.get('runtime_ok') else 'FAIL'}）。"
        )
        lines.append(
            f"- 检查：**{tier.get('checks_passed')}/{tier.get('checks_total')}** 通过；"
            + ("失败项：" + "；".join(f"{f['check']}（{clip(f.get('detail', ''), 240)}）" for f in tier.get("failures", [])) if tier.get("failures") else "无失败项。")
        )
        lines.append("")

    lines.append("## 失败项汇总")
    lines.append("")
    failure_lines = []
    for check in summary.get("checks", []):
        if not check.get("ok"):
            failure_lines.append(f"top :: {check['name']} :: {clip(check.get('detail', ''), 500)}")
    for tier in summary.get("tiers", []):
        failure_lines.extend(_tier_failure_lines(tier))
    if failure_lines:
        for item in failure_lines:
            lines.append(f"- {item}")
    else:
        lines.append("- 无。全部顶层检查与三档阶梯检查通过。")
    lines.append("")
    lines.append("## 清理与证据")
    lines.append("")
    top_cleanup = summary.get("cleanup") or {}
    lines.append(
        f"- 清理总览：全部节点已停止={top_cleanup.get('all_nodes_stopped')}，全部端口已关闭={top_cleanup.get('all_ports_closed')}，"
        f"全部 runtime 清理={top_cleanup.get('all_tiers_runtime_clean')}；temp root=`{top_cleanup.get('temp_root')}`，"
        f"removed={top_cleanup.get('temp_root_removed')}，kept={top_cleanup.get('runtime_kept')}，残留进程={top_cleanup.get('leftover_processes')}。"
    )
    run_dir = summary["paths"]["run_dir"]
    lines.append(f"- 证据目录：`{run_dir}`")
    lines.append("- 主要文件：`smoke_summary.json`（机器可读）、`smoke_report.md`（本报告）、`model/plan.csv`、`model/expected_ledger.json`、`tier_*/node_*.log`、`tier_*/metrics_*_node_*.txt`、`tier_*/sql/`、`tier_*/client_*/{summary.json,history.jsonl,reads.jsonl}`、`tier_*/tier_result.json`。")
    lines.append("")
    lines.append("## 限制与口径")
    lines.append("")
    lines.append("- 这是单机 WSL 三个真实副本进程的启动/并发冒烟，不是跨机部署或故障注入；Act 3/6 的故障场景未在这里覆盖。")
    lines.append("- SQL 预检边界：重复 `event_id` 会 fence 节点，因此模型保证事件唯一；每档只建表一次，不重试 `CREATE TABLE`，不使用 `--sql-setup`。")
    lines.append("- 收敛判断只使用实测 `/metrics` 指标：`raft_apply_lag`、`raft_commit_index`、`raft_last_applied`、`raft_role`、`raft_leader_id`、`raft_term`；要求三节点 lag=0 且 commit/applied 一致。")
    lines.append("- 读者 COUNT 仅在无故障前提下逐读者按 seq 非降；SUM 因退款负值及写入交错允许波动，不要求单调；每进程 final 可能早于其他进程结束，故不按全局 220/净额断言，全局真值来自 SQL 查询与期望账本。")
    lines.append("- 本轮未提交；仅写入 `scripts/demo/ecommerce_startup_smoke.py` 与本证据目录，未修改核心源码、CI、他人脚本或二进制。")
    lines.append("")
    return "\n".join(lines)


def print_table(summary):
    print("")
    print(f"ECOMMERCE STARTUP SMOKE: {summary.get('overall', 'FAIL')}")
    print(f"run_dir: {summary['paths']['run_dir']}")
    header = (
        f"{'tier':>5} {'threads':>7} {'procs':>5} {'writes_ok':>9} {'failed':>6} {'unknown':>7} "
        f"{'retries':>7} {'max_att':>7} {'read_obs':>8} {'read_ok':>7} {'read_fail':>9} "
        f"{'count_mono':>10} {'db':>6} {'conv':>5} {'clean':>5} {'result':>6}"
    )
    print(header)
    print("-" * len(header))
    for tier in summary.get("tiers", []):
        w = tier.get("writes", {})
        r = tier.get("readers", {})
        db = tier.get("database", {})
        conv = ((tier.get("cluster") or {}).get("final") or {}).get("ok")
        clean = _cleanup_ok(tier.get("cleanup"))
        print(
            f"{tier['threads']:>5} {tier['threads']:>7} {tier['processes']:>5} {str(w.get('ok', 0)):>9} "
            f"{str(w.get('failed', 0)):>6} {str(w.get('unknown', 0)):>7} {str(w.get('retries', 0)):>7} "
            f"{str(w.get('max_attempts', 0)):>7} {str(r.get('observations', 0)):>8} {str(r.get('ok', 0)):>7} "
            f"{str(r.get('failed', 0)):>9} {('yes' if r.get('count_monotonic') else 'no'):>10} "
            f"{str(db.get('checks_passed', 0)) + '/' + str(db.get('checks_total', 0)):>6} "
            f"{('yes' if conv else 'no'):>5} {('yes' if clean else 'no'):>5} {tier.get('status', 'FAIL'):>6}"
        )
    if not summary.get("tiers"):
        print("(no tiers executed)")
    print(f"summary: {summary['paths']['summary']}")
    print(f"report : {summary['paths']['report']}")
    cleanup = summary.get("cleanup") or {}
    if cleanup.get("runtime_kept"):
        print(f"runtime data kept at: {cleanup.get('temp_root')}")


# ── Main ────────────────────────────────────────────────────────────────────
def build_parser():
    parser = argparse.ArgumentParser(
        prog="ecommerce_startup_smoke.py",
        description=(
            "Historical Step 3 minimal 8/32/64-thread local 3-node order-events startup smoke "
            "(preparation stage, not one of current Acts 1–6; stdlib only)."
        ),
    )
    parser.add_argument(
        "--out-root",
        default=None,
        help="evidence root (default: <repo>/artifacts/ecommerce-startup); run dir is <out-root>/smoke_<YYYYmmdd_HHMMSS>",
    )
    parser.add_argument(
        "--keep",
        action="store_true",
        help="keep per-tier runtime data dirs under the temp root (processes are still stopped)",
    )
    parser.add_argument("--seed", type=int, default=20261226, help="order model seed (default: 20261226)")
    parser.add_argument(
        "--timeout",
        type=float,
        default=DEFAULT_TIMEOUT_SECONDS,
        help=f"max seconds to wait for each tier's concurrent chaos-client processes (default: {DEFAULT_TIMEOUT_SECONDS:g})",
    )
    return parser


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.timeout <= 0:
        parser.error("--timeout must be positive")

    started_mono = time.monotonic()
    started_at = now_iso()
    out_root = resolve_out_root(args.out_root)
    run_dir, run_stamp = make_run_dir(out_root)
    temp_root = Path(tempfile.mkdtemp(prefix="ecommerce-startup-smoke-"))
    environment = collect_environment()
    top_checks = []
    summary = None
    tiers = []
    interrupted = False
    summary_path = run_dir / "smoke_summary.json"
    report_path = run_dir / "smoke_report.md"

    try:
        binaries = environment.get("binaries", {})
        binaries_ready = all(info.get("exists") and info.get("executable") for info in binaries.values())
        missing = [name for name, info in binaries.items() if not (info.get("exists") and info.get("executable"))]
        add_check(
            top_checks,
            "environment.binaries_ready",
            binaries_ready,
            detail=f"missing_or_not_executable={missing}",
            expected=["bustub-replica", "bustub-sql-client", "chaos-client"],
            actual=[name for name, info in binaries.items() if info.get("exists") and info.get("executable")],
        )
        model_script_ok = bool(environment.get("model_script", {}).get("exists"))
        add_check(
            top_checks,
            "environment.model_script_ready",
            model_script_ok,
            detail=f"path={MODEL_SCRIPT} exists={model_script_ok}",
        )
        config_ok = all(
            cfg["processes"] * (cfg["writers_per_process"] + cfg["readers_per_process"]) == cfg["threads"]
            for cfg in TIERS
        )
        add_check(
            top_checks,
            "config.thread_counts",
            config_ok,
            detail="; ".join(
                f"tier_{cfg['threads']}: {cfg['processes']}*({cfg['writers_per_process']}+{cfg['readers_per_process']})"
                for cfg in TIERS
            ),
        )

        model_info = None
        if binaries_ready and model_script_ok:
            model_info = prepare_model(args, run_dir, top_checks)

        if model_info is not None:
            for cfg in TIERS:
                print(
                    f"[smoke] starting tier {cfg['threads']} "
                    f"({cfg['processes']} processes x {cfg['writers_per_process']} writers + "
                    f"{cfg['processes']} x {cfg['readers_per_process']} readers)...",
                    flush=True,
                )
                tier_result = run_tier(cfg, args, run_dir, temp_root, model_info)
                tiers.append(tier_result)
                print(
                    f"[smoke] tier {cfg['threads']} -> {tier_result['status']} "
                    f"(checks {tier_result['checks_passed']}/{tier_result['checks_total']}, "
                    f"wall {tier_result['workload'].get('wall_ms')} ms, duration {tier_result['duration_ms']} ms)",
                    flush=True,
                )
        else:
            add_check(
                top_checks,
                "model.ready_for_tiers",
                False,
                detail="tier ladder skipped because model generation/load failed",
            )
    except KeyboardInterrupt:
        interrupted = True
        add_check(top_checks, "run.interrupted", False, detail="KeyboardInterrupt received")
    except Exception as exc:
        add_check(top_checks, "run.execution", False, detail=f"{type(exc).__name__}: {exc}")
    finally:
        try:
            temp_cleanup = cleanup_temp_root(temp_root, args.keep)
        except Exception as exc:
            temp_cleanup = {
                "temp_root": str(temp_root),
                "keep": bool(args.keep),
                "runtime_kept": False,
                "temp_root_removed": False,
                "temp_root_exists_after": temp_root.exists(),
                "leftover_processes": [],
                "ok": False,
                "error": f"{type(exc).__name__}: {exc}",
            }
        add_check(
            top_checks,
            "cleanup.temp_root",
            temp_cleanup.get("ok"),
            detail=(
                f"keep={args.keep} temp_root={temp_root} exists_after={temp_cleanup.get('temp_root_exists_after')} "
                f"removed={temp_cleanup.get('temp_root_removed')} leftover_processes={temp_cleanup.get('leftover_processes')}"
                + (f" error={temp_cleanup['error']}" if temp_cleanup.get("error") else "")
            ),
        )
        executed_all_tiers = len(tiers) == len(TIERS)
        passed_all_tiers = executed_all_tiers and all(tier.get("status") == "PASS" for tier in tiers)
        add_check(
            top_checks,
            "run.all_tiers_executed",
            executed_all_tiers,
            detail=f"executed={len(tiers)}/{len(TIERS)}",
            expected=len(TIERS),
            actual=len(tiers),
        )
        add_check(
            top_checks,
            "run.all_tiers_pass",
            passed_all_tiers,
            detail=", ".join(f"{tier['label']}={tier.get('status')}" for tier in tiers) or "no tiers executed",
            expected="PASS for all tiers",
            actual={tier["label"]: tier.get("status") for tier in tiers},
        )

        all_nodes_stopped = bool(tiers) and all(
            (tier.get("cleanup") or {}).get("nodes_stopped") for tier in tiers
        )
        all_ports_closed = bool(tiers) and all(
            (tier.get("cleanup") or {}).get("ports_closed") for tier in tiers
        )
        all_tiers_runtime_clean = bool(tiers) and all(
            (tier.get("cleanup") or {}).get("runtime_ok") for tier in tiers
        )
        top_cleanup = {
            "temp_root": temp_cleanup.get("temp_root"),
            "keep": bool(args.keep),
            "runtime_kept": bool(temp_cleanup.get("runtime_kept")),
            "temp_root_removed": bool(temp_cleanup.get("temp_root_removed")),
            "temp_root_exists_after": bool(temp_cleanup.get("temp_root_exists_after")),
            "leftover_processes": temp_cleanup.get("leftover_processes", []),
            "error": temp_cleanup.get("error"),
            "all_nodes_stopped": bool(all_nodes_stopped),
            "all_ports_closed": bool(all_ports_closed),
            "all_tiers_runtime_clean": bool(all_tiers_runtime_clean),
            "all_tiers_clean": bool(tiers) and all(_cleanup_ok(tier.get("cleanup")) for tier in tiers),
            "tier_count": len(tiers),
        }
        add_check(
            top_checks,
            "cleanup.all_tiers",
            bool(tiers) and bool(top_cleanup["all_tiers_clean"]),
            detail=(
                f"nodes_stopped={all_nodes_stopped} ports_closed={all_ports_closed} "
                f"runtime_clean={all_tiers_runtime_clean} tiers={len(tiers)}/{len(TIERS)}"
            ),
        )

        finished_at = now_iso()
        duration_ms = round((time.monotonic() - started_mono) * 1000)
        passes = (
            not interrupted
            and len(tiers) == len(TIERS)
            and all(tier.get("status") == "PASS" for tier in tiers)
            and all(check.get("ok") for check in top_checks)
        )
        model_summary = None
        if "model_info" in locals() and model_info is not None:
            model_summary = {
                "profile": model_info["profile"],
                "seed": model_info["seed"],
                "row_count": model_info["row_count"],
                "plan_path": model_info["plan_path"],
                "ledger_path": model_info["ledger_path"],
                "plan_sha256": model_info["plan_sha256"],
                "expected_ledger": model_info["expected"],
                "ledger_sha256": model_info["ledger_sha256"],
                "generation": model_info["generation"],
            }
        summary = {
            "schema": "ecommerce-startup-smoke/1",
            "overall": "PASS" if passes else "FAIL",
            "pass": bool(passes),
            "started_at": started_at,
            "finished_at": finished_at,
            "duration_ms": duration_ms,
            "run_stamp": run_stamp,
            "environment": environment,
            "options": {
                "out_root": str(out_root),
                "run_dir": str(run_dir),
                "keep": bool(args.keep),
                "seed": args.seed,
                "timeout_seconds": args.timeout,
                "tiers": [dict(cfg) for cfg in TIERS],
                "evidence_policy": "evidence remains under run_dir; runtime data dirs are kept only with --keep",
            },
            "checks": top_checks,
            "checks_passed": sum(1 for check in top_checks if check.get("ok")),
            "checks_total": len(top_checks),
            "model": model_summary,
            "tiers": tiers,
            "cleanup": top_cleanup,
            "paths": {
                "run_dir": str(run_dir),
                "summary": str(summary_path),
                "report": str(report_path),
                "model_dir": str(run_dir / "model"),
            },
        }
        write_json(summary_path, summary)
        write_text(report_path, build_report(summary))
        print_table(summary)

    return 0 if summary is not None and summary.get("pass") else 1


if __name__ == "__main__":
    sys.exit(main())
