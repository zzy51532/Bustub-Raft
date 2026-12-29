#!/usr/bin/env python3
"""Real-time terminal dashboard for the e-commerce showcase (Act 1/6).

Python 3 standard library only.  Starts its own fresh local 3-node
``bustub-replica`` cluster on dynamically chosen loopback ports, creates
``order_events`` once, shards the deterministic 220-event ``smoke`` order plan
(including the 20 interleaved negative refund rows) across real
``chaos-client --mode sql --sql-workload orders`` processes, and watches the
workload while it runs:

  * write progress comes from the clients' ``history.jsonl`` files as they grow;
  * reader observations come from ``reads.jsonl`` as it grows;
  * the cluster panel polls each node's real ``/metrics`` endpoint;
  * the wallet/ledger panel shows the expected ledger plus a best-effort live
    ``SELECT COUNT(*), SUM(amount)`` probe through the real SQL client;
  * the final truth comes from the real database after convergence, never from
    per-process early "final" reader observations.

Interactive mode (default) requires a TTY stdout, draws an ASCII dashboard on
the terminal's alternate screen (refreshed about every 250 ms), restores the
cursor/screen in ``finally`` and handles Ctrl-C/SIGTERM by stopping clients and
cluster and removing temporary data.  ``--ci`` uses a fast op delay (10 ms by
default), never emits ANSI/cursor control, prints progress to stderr and
exactly one compact JSON line on stdout.

Exit code 0 iff every check passes.  Evidence goes to
``<out-root>/live_<YYYYmmdd_HHMMSS>[_n]/``: ``live_summary.json``,
``live_report.md``, ``model/``, ``tier_<threads>/`` with client dirs/logs,
shards, SQL logs, ``/metrics`` snapshots, ``timeline.jsonl`` and probe log.

This is a short functional demonstration on one WSL2 host (not a capacity
benchmark).  Per-reader COUNT is asserted non-decreasing; SUM(amount) is NOT
asserted monotonic because refunds are negative amounts.
"""

from __future__ import annotations

import argparse
import importlib.util
import json
import math
import os
import re
import shutil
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

sys.dont_write_bytecode = True  # importing the smoke helper must not dirty scripts/demo

SCRIPT_PATH = Path(__file__).resolve()
ROOT = SCRIPT_PATH.parents[2]
SMOKE_PATH = SCRIPT_PATH.with_name("ecommerce_startup_smoke.py")
DEFAULT_OUT_ROOT = ROOT / "artifacts" / "ecommerce-showcase"

SCHEMA = "ecommerce-live-showcase/1"
TIMELINE_SCHEMA = "ecommerce-live-timeline/1"
PROFILE = "smoke"
DEFAULT_SEED = 20261226
DEFAULT_TIMEOUT_SECONDS = 180.0
DEFAULT_INTERACTIVE_OP_DELAY_MS = 250
DEFAULT_CI_OP_DELAY_MS = 10
DEFAULT_PROCESSES = 2
DEFAULT_WRITERS = 3
DEFAULT_READERS = 1
DEFAULT_REFRESH_MS = 250.0
CLIENT_OP_TIMEOUT_MS = 15000
READY_TIMEOUT_SECONDS = 30.0
CONVERGE_TIMEOUT_SECONDS = 30.0
SHUTDOWN_GRACE_SECONDS = 5.0
FINAL_FRAME_HOLD_SECONDS = 1.0
DDL = (
    "CREATE TABLE order_events(event_id INT PRIMARY KEY, order_id INT, "
    "order_kind INT, channel INT, amount INT);"
)
COMBINED_AGG_SQL = "SELECT COUNT(*), SUM(amount) FROM order_events;"
FULL_ROWS_SQL = "SELECT event_id, order_id, order_kind, channel, amount FROM order_events ORDER BY event_id;"
EXTRA_METRICS = ("sql_write_total", "sql_select_total", "sql_error_total")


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


def fmt_int(value):
    return f"{value:,}" if isinstance(value, int) and not isinstance(value, bool) else "n/a"


def fmt_signed(value):
    return f"{value:+,}" if isinstance(value, int) and not isinstance(value, bool) else "n/a"


def fmt_secs(value):
    return f"{value:.2f}" if isinstance(value, (int, float)) and not isinstance(value, bool) else "n/a"


def emit(args, text):
    print(text, file=sys.stderr if args.ci else sys.stdout, flush=True)


def resolve_out_root(raw):
    if raw is None:
        return DEFAULT_OUT_ROOT
    path = Path(raw).expanduser()
    if not path.is_absolute():
        path = path.resolve()
    return path


def make_run_dir(out_root):
    out_root.mkdir(parents=True, exist_ok=True)
    stamp = datetime.now().astimezone().strftime("%Y%m%d_%H%M%S")
    suffix = 0
    while True:
        name = f"live_{stamp}" + (f"_{suffix}" if suffix else "")
        candidate = out_root / name
        try:
            candidate.mkdir(parents=False, exist_ok=False)
            return candidate, stamp
        except FileExistsError:
            suffix += 1


def strip_ansi(text):
    return re.sub(r"\x1b\[[0-9;?]*[ -/]*[@-~]", "", text)


# ── Terminal control (interactive only) ─────────────────────────────────────
class Terminal:
    """Alternate-screen terminal controller; leave() is idempotent and safe."""

    def __init__(self, enabled):
        self.enabled = bool(enabled and sys.stdout.isatty())
        self.color = self.enabled and not os.environ.get("NO_COLOR")
        self.active = False

    def _write(self, text):
        if not self.enabled:
            return
        try:
            sys.stdout.write(text)
            sys.stdout.flush()
        except Exception:
            pass

    def enter(self):
        if not self.enabled or self.active:
            return
        self._write("\x1b[?1049h\x1b[?25l\x1b[2J\x1b[H")
        self.active = True

    def leave(self):
        if not self.enabled:
            return
        try:
            sys.stdout.write("\x1b[0m\x1b[?25h\x1b[?1049l")
            sys.stdout.flush()
        except Exception:
            pass
        self.active = False

    def draw(self, styled_lines):
        """Draw a full frame at the home position without scrolling."""
        if self.enabled:
            parts = ["\x1b[H"]
            last = len(styled_lines) - 1
            for idx, line in enumerate(styled_lines):
                parts.append(line)
                parts.append("\x1b[K")
                if idx != last:
                    parts.append("\r\n")
            parts.append("\x1b[J")
            self._write("".join(parts))


def _paint(line, kind, phase, color):
    if not color or kind is None:
        return line
    codes = {
        "rule": "2",
        "title": "1;36",
        "header": "1",
        "dim": "2",
    }
    if kind == "title":
        code = {"pass": "1;32", "fail": "1;31", "aborted": "1;31"}.get(phase, "1;36")
    elif kind == "status":
        code = {"pass": "1;32", "fail": "1;31", "aborted": "1;31"}.get(phase, "1;33")
    else:
        code = codes.get(kind)
    if not code:
        return line
    return f"\x1b[{code}m{line}\x1b[0m"


# ── Real /metrics polling ───────────────────────────────────────────────────
def parse_extra_metrics(text):
    out = {}
    for line in (text or "").splitlines():
        for name in EXTRA_METRICS:
            match = re.match(r"^" + re.escape(name) + r"(?:\{[^}]*\})?\s+(\S+)", line)
            if not match:
                continue
            try:
                number = float(match.group(1))
            except ValueError:
                continue
            if math.isfinite(number) and number.is_integer():
                out.setdefault(name, int(number))
    return out


def fetch_live_metrics(node_id, metrics_port):
    response = s.http_get(f"http://127.0.0.1:{metrics_port}/metrics", timeout=1.0)
    values = s.parse_metric_values(response["body"]) if response["status"] == 200 else {}
    extras = parse_extra_metrics(response["body"]) if response["status"] == 200 else {}
    record = {
        "node": node_id,
        "metrics_port": metrics_port,
        "http_status": response["status"],
        "error": response["error"],
        "raw": response["body"],
    }
    for name in s.METRIC_NAMES:
        record[name] = values.get(name)
    for name in EXTRA_METRICS:
        record[name] = extras.get(name)
    record["role"] = s.ROLE_NAMES.get(record["raft_role"], "UNKNOWN") if record["raft_role"] is not None else "MISSING"
    return record


def save_metric_snapshots(snaps, tier_dir, prefix):
    saved = []
    for snap in snaps:
        if not isinstance(snap, dict) or snap.get("node") is None:
            continue
        path = Path(tier_dir) / f"{prefix}_node_{snap['node']}.txt"
        s.write_text(path, snap.get("raw") or "")
        clean = {key: value for key, value in snap.items() if key != "raw"}
        clean["path"] = str(path)
        saved.append(clean)
    return saved


# ── Live progress from the real client JSONL files ──────────────────────────
def _read_new_lines(path, offset, partial):
    try:
        with open(path, "rb") as fh:
            fh.seek(offset)
            chunk = fh.read()
    except (FileNotFoundError, OSError):
        return offset, partial, [], None
    if not chunk:
        return offset, partial, [], None
    new_offset = offset + len(chunk)
    data = partial + chunk
    pieces = data.split(b"\n")
    partial = pieces.pop()
    return new_offset, partial, pieces, None


def _count_value(value):
    return value if isinstance(value, int) and not isinstance(value, bool) else None


class ProgressTracker:
    """Incrementally parses history.jsonl / reads.jsonl for the dashboard only."""

    def __init__(self, entries, total):
        self.total = total
        self.clients = {}
        for entry in entries:
            idx = entry["client"]
            out_dir = Path(entry["out_dir"])
            self.clients[idx] = {
                "history_path": out_dir / "history.jsonl",
                "reads_path": out_dir / "reads.jsonl",
                "history_offset": 0,
                "history_partial": b"",
                "reads_offset": 0,
                "reads_partial": b"",
                "rows": 0,
                "ok": 0,
                "failed": 0,
                "unknown": 0,
                "retries": 0,
            }
        self.rows = 0
        self.ok = 0
        self.failed = 0
        self.unknown = 0
        self.retries = 0
        self.parse_errors = 0
        self.read_records = 0
        self.read_ok = 0
        self.read_failed = 0
        self.read_unknown = 0
        self.read_retries = 0
        self.groups = {}
        self.sum_min = None
        self.sum_max = None
        self.last_error = None
        self.last_error_at = None
        self.errors_seen = 0

    def _note_error(self, text):
        self.errors_seen += 1
        self.last_error = text
        self.last_error_at = now_iso()

    def update(self):
        for idx, client in self.clients.items():
            offset, partial, lines, _ = _read_new_lines(
                client["history_path"], client["history_offset"], client["history_partial"]
            )
            client["history_offset"], client["history_partial"] = offset, partial
            for raw in lines:
                text = raw.decode("utf-8", errors="replace").strip()
                if not text:
                    continue
                try:
                    rec = json.loads(text)
                except Exception:
                    self.parse_errors += 1
                    self._note_error(f"client_{idx}: unparsable history line")
                    continue
                if not isinstance(rec, dict):
                    self.parse_errors += 1
                    continue
                status = rec.get("status")
                attempts = rec.get("attempts")
                self.rows += 1
                client["rows"] += 1
                if status == "ok":
                    self.ok += 1
                    client["ok"] += 1
                elif status == "failed":
                    self.failed += 1
                    client["failed"] += 1
                    self._note_error(
                        f"client_{idx} write request {rec.get('request_id')} failed: {rec.get('error') or 'no error text'}"
                    )
                else:
                    self.unknown += 1
                    client["unknown"] += 1
                    if status != "unknown":
                        self.parse_errors += 1
                    self._note_error(
                        f"client_{idx} write request {rec.get('request_id')} status {status!r}: {rec.get('error') or 'no error text'}"
                    )
                if isinstance(attempts, int) and not isinstance(attempts, bool) and attempts > 0:
                    self.retries += attempts - 1
                    client["retries"] += attempts - 1
                else:
                    self.parse_errors += 1

            offset, partial, lines, _ = _read_new_lines(
                client["reads_path"], client["reads_offset"], client["reads_partial"]
            )
            client["reads_offset"], client["reads_partial"] = offset, partial
            for raw in lines:
                text = raw.decode("utf-8", errors="replace").strip()
                if not text:
                    continue
                try:
                    rec = json.loads(text)
                except Exception:
                    self.parse_errors += 1
                    self._note_error(f"client_{idx}: unparsable reads line")
                    continue
                if not isinstance(rec, dict):
                    self.parse_errors += 1
                    continue
                key = (idx, rec.get("reader"))
                group = self.groups.get(key)
                if group is None:
                    group = {
                        "client": idx,
                        "reader": rec.get("reader"),
                        "seq": None,
                        "count": None,
                        "sum": None,
                        "counts": [],
                        "sum_min": None,
                        "sum_max": None,
                        "last_kind": None,
                        "last_phase": None,
                        "records": 0,
                    }
                    self.groups[key] = group
                status = rec.get("status")
                attempts = rec.get("attempts")
                self.read_records += 1
                group["records"] += 1
                group["seq"] = rec.get("seq")
                group["last_kind"] = rec.get("kind")
                group["last_phase"] = rec.get("phase")
                if status == "ok":
                    self.read_ok += 1
                elif status == "failed":
                    self.read_failed += 1
                    self._note_error(
                        f"client_{idx} reader {rec.get('reader')} {rec.get('kind')} failed: {rec.get('error') or 'no error text'}"
                    )
                else:
                    self.read_unknown += 1
                    if status != "unknown":
                        self.parse_errors += 1
                    self._note_error(
                        f"client_{idx} reader {rec.get('reader')} {rec.get('kind')} status {status!r}: {rec.get('error') or 'no error text'}"
                    )
                if isinstance(attempts, int) and not isinstance(attempts, bool) and attempts > 0:
                    self.read_retries += attempts - 1
                else:
                    self.parse_errors += 1
                kind = rec.get("kind")
                value = rec.get("value")
                if kind == "count":
                    number = _count_value(value)
                    if number is not None:
                        group["count"] = number
                        group["counts"].append(number)
                elif kind == "sum":
                    if value is None:
                        group["sum"] = None
                    elif _count_value(value) is not None:
                        number = _count_value(value)
                        group["sum"] = number
                        group["sum_min"] = number if group["sum_min"] is None else min(group["sum_min"], number)
                        group["sum_max"] = number if group["sum_max"] is None else max(group["sum_max"], number)
                        self.sum_min = number if self.sum_min is None else min(self.sum_min, number)
                        self.sum_max = number if self.sum_max is None else max(self.sum_max, number)

    def reader_lines(self, limit=4):
        groups = sorted(self.groups.values(), key=lambda g: (str(g["client"]), str(g["reader"])))
        return groups[:limit], max(0, len(groups) - limit)

    def count_non_decreasing(self):
        """Display helper only: the final assertion is analyze_readers' seq-ordered check."""
        if not self.groups:
            return False
        for group in self.groups.values():
            values = group.get("counts") or []
            if not values:
                return False
            previous = None
            for value in values:
                if previous is not None and value < previous:
                    return False
                previous = value
        return True


def compress_counts(values):
    values = [v for v in values if isinstance(v, int)]
    if not values:
        return "--"
    if len(values) <= 5:
        return " > ".join(str(v) for v in values)
    return f"{values[0]} > .. > " + " > ".join(str(v) for v in values[-3:])


# ── Best-effort live DB probe (real SQL client; display only) ────────────────
def parse_combined_aggregate(text):
    lines = [line.strip() for line in (text or "").splitlines() if line.strip()]
    if not lines or lines[-1] != "OK":
        return None, f"sql output not OK: {s.clip(' | '.join(lines), 160)!r}"
    if any(line.startswith("ERROR:") for line in lines):
        return None, f"sql error: {s.clip(' | '.join(lines), 160)!r}"
    payload = lines[:-1]
    if len(payload) != 1:
        return None, f"expected one aggregate row, got {payload!r}"
    tokens = payload[0].split()
    if len(tokens) != 2:
        return None, f"expected two aggregate columns, got {payload[0]!r}"
    try:
        count = int(tokens[0])
    except ValueError:
        return None, f"non-integer COUNT: {tokens[0]!r}"
    if tokens[1] in ("integer_null", "null") or count == 0:
        total = None if tokens[1] in ("integer_null", "null") else int(tokens[1])
    else:
        try:
            total = int(tokens[1])
        except ValueError:
            return None, f"non-integer SUM: {tokens[1]!r}"
    return (count, total), ""


class DbProbe(threading.Thread):
    """Periodically runs COUNT(*), SUM(amount) on the live cluster for display."""

    def __init__(self, raft_ports, out_dir, interval_s, timeout_s=2.0):
        super().__init__(name="live-db-probe", daemon=True)
        self.raft_ports = list(raft_ports)
        self.out_dir = Path(out_dir)
        self.interval_s = float(interval_s)
        self.timeout_s = float(timeout_s)
        self.stop_event = threading.Event()
        self.lock = threading.Lock()
        self.proc = None
        self.samples = []
        self.state = {
            "attempts": 0,
            "ok": 0,
            "failed": 0,
            "count": None,
            "sum": None,
            "last_ok_mono": None,
            "last_ok_at": None,
            "last_error": None,
            "last_duration_ms": None,
        }

    @property
    def log_path(self):
        return self.out_dir / "probe.jsonl"

    def run(self):
        try:
            self.out_dir.mkdir(parents=True, exist_ok=True)
        except OSError:
            pass
        cmd = [
            str(s.SQL_CLIENT_BIN),
            "--ports",
            ",".join(str(port) for port in self.raft_ports),
            "--sql",
            COMBINED_AGG_SQL,
        ]
        while not self.stop_event.is_set():
            started = time.monotonic()
            rec = {
                "ts": now_iso(),
                "ok": False,
                "count": None,
                "sum": None,
                "duration_ms": None,
                "returncode": None,
                "error": None,
            }
            try:
                proc = subprocess.Popen(
                    cmd,
                    cwd=str(ROOT),
                    stdin=subprocess.DEVNULL,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                    text=True,
                    encoding="utf-8",
                    errors="replace",
                )
                with self.lock:
                    self.proc = proc
                try:
                    out, err = proc.communicate(timeout=self.timeout_s)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    out, err = proc.communicate()
                    rec["error"] = f"sql-client probe timeout after {self.timeout_s:g} s"
                finally:
                    with self.lock:
                        self.proc = None
                rec["returncode"] = proc.returncode
                if rec["error"] is None:
                    parsed, perr = parse_combined_aggregate(out) if proc.returncode == 0 else (None, None)
                    if parsed is not None:
                        rec["ok"] = True
                        rec["count"], rec["sum"] = parsed
                    else:
                        hint = perr or s.clip((err or out or "sql-client failed").strip(), 180)
                        rec["error"] = f"rc={proc.returncode}: {hint}"
            except Exception as exc:  # probe failures are shown, never fatal to the demo
                rec["error"] = f"{type(exc).__name__}: {exc}"
            rec["duration_ms"] = round((time.monotonic() - started) * 1000, 2)
            with self.lock:
                self.state["attempts"] += 1
                self.state["last_duration_ms"] = rec["duration_ms"]
                if rec["ok"]:
                    self.state["ok"] += 1
                    self.state["count"] = rec["count"]
                    self.state["sum"] = rec["sum"]
                    self.state["last_ok_mono"] = time.monotonic()
                    self.state["last_ok_at"] = rec["ts"]
                else:
                    self.state["failed"] += 1
                    self.state["last_error"] = rec["error"]
                self.samples.append(dict(rec))
                self.samples = self.samples[-40:]
            try:
                with open(self.log_path, "a", encoding="utf-8") as fh:
                    fh.write(json.dumps(rec, ensure_ascii=False) + "\n")
            except OSError:
                pass
            self.stop_event.wait(self.interval_s)

    def stop(self):
        self.stop_event.set()
        with self.lock:
            proc = self.proc
        if proc is not None and proc.poll() is None:
            try:
                proc.terminate()
            except OSError:
                pass
        if self.is_alive():
            self.join(timeout=self.timeout_s + 0.5)
        with self.lock:
            proc = self.proc
        if proc is not None and proc.poll() is None:
            try:
                proc.kill()
            except OSError:
                pass
        if self.is_alive():
            self.join(timeout=1.0)

    def snapshot(self):
        with self.lock:
            return dict(self.state)

    def evidence(self):
        with self.lock:
            return {
                "sql": COMBINED_AGG_SQL,
                "log_path": str(self.log_path),
                "attempts": self.state["attempts"],
                "ok": self.state["ok"],
                "failed": self.state["failed"],
                "last_error": self.state["last_error"],
                "samples": list(self.samples[-8:]),
            }


# ── Live view state and ASCII dashboard rendering ───────────────────────────
class LiveView:
    def __init__(
        self,
        *,
        run_name,
        tier_dir,
        model_info,
        total,
        layout,
        op_delay_ms,
        timeout,
        seed,
        tracker,
        probe,
        raft_ports,
        metrics_ports,
        refresh_ms,
    ):
        self.run_name = run_name
        self.tier_dir = Path(tier_dir)
        self.model_info = model_info
        self.ledger = model_info["expected"]
        self.total = total
        self.refund_count = int(self.ledger.get("refund_count") or 0)
        self.layout = layout
        self.op_delay_ms = op_delay_ms
        self.timeout = timeout
        self.seed = seed
        self.tracker = tracker
        self.probe = probe
        self.raft_ports = list(raft_ports)
        self.metrics_ports = list(metrics_ports)
        self.refresh_ms = refresh_ms
        self.phase = "running"
        self.status_override = None
        self.clients = []
        self.workload_start_mono = time.monotonic()
        self.workload_end_mono = None
        self.metrics = []
        self.metrics_at_mono = None
        self.probe_state = probe.snapshot() if probe is not None else {}
        self.last_frame_plain = ""
        self.timeline_samples = 0

    def elapsed_s(self):
        end = self.workload_end_mono if self.workload_end_mono is not None else time.monotonic()
        return max(0.0, end - self.workload_start_mono)

    def clients_exited(self):
        if not self.clients:
            return 0
        return sum(1 for entry in self.clients if entry.get("proc") is not None and entry["proc"].poll() is not None)


def _probe_text(view, now):
    ps = view.probe_state or {}
    if ps.get("ok"):
        age = max(0.0, now - ps["last_ok_mono"]) if ps.get("last_ok_mono") else None
        sumtxt = fmt_signed(ps.get("sum")) if ps.get("sum") is not None else "--"
        age_txt = f"{age:.1f}s" if age is not None else "n/a"
        return f"DB probe COUNT(*), SUM(amount) -> {ps.get('count')} rows / net {sumtxt}  (last ok {age_txt} ago; ok {ps.get('ok')}, err {ps.get('failed')})"
    return f"DB probe COUNT(*), SUM(amount) -> waiting for first ok (attempts {ps.get('attempts', 0)}, err {ps.get('failed', 0)})"


def render_dashboard(view, color=False, width=92, max_rows=None):
    """Return (styled_lines, plain_text).  All content is real observed state."""
    width = max(72, min(96, int(width)))
    now = time.monotonic()
    tr = view.tracker
    ledger = view.ledger
    totals = ledger["totals"]
    layout = view.layout
    rows = []  # dicts: text, optional, blank, kind

    def add(text="", optional=False, kind=None):
        blank = text == ""
        rows.append({"text": text[:width], "optional": optional, "blank": blank, "kind": kind})

    rule = "=" * width
    tag = {
        "running": "[ RUNNING ]",
        "verifying": "[ VERIFYING ]",
        "pass": "[ PASS ]",
        "fail": "[ FAIL ]",
        "aborted": "[ ABORTED ]",
    }.get(view.phase, "[ ... ]")
    elapsed = view.elapsed_s()
    left = " E-COMMERCE LIVE LEDGER - real 3-node Raft cluster"
    right = f"{tag} t+{elapsed:6.2f}s"
    if len(left) + len(right) + 1 > width:
        left = " E-COMMERCE LIVE LEDGER"
    title = left + right.rjust(max(1, width - len(left)))
    add(rule, optional=True, kind="rule")
    add(title, kind="title")
    add(rule, optional=True, kind="rule")
    add(
        f" seed {view.seed} | {view.total} events ({view.total - view.refund_count} sales + {view.refund_count} refunds) | "
        f"{layout['processes']} procs x ({layout['writers_per_process']}W + {layout['readers_per_process']}R) = {layout['threads']} threads"
    )
    add(
        f" op-delay {view.op_delay_ms} ms | timeout {view.timeout:g} s | clients exited {view.clients_exited()}/{len(view.clients)} | "
        f"evidence {view.run_name}",
        optional=True,
    )
    add()

    bar_w = max(24, min(44, width - 48))
    fraction = min(1.0, max(0.0, tr.ok / view.total)) if view.total else 0.0
    filled = int(round(bar_w * fraction))
    bar = "#" * filled + "." * (bar_w - filled)
    add(f" WRITE PROGRESS  [{bar}]  {tr.ok:3d}/{view.total}  {fraction * 100:5.1f}%", kind="header")
    add(
        f"   ok {tr.ok} | failed {tr.failed} | unknown {tr.unknown} | retries {tr.retries} | rows logged {tr.rows} | "
        f"not yet in logs {max(0, view.total - tr.rows)}"
    )
    add()

    add(" WALLET / ORDER LEDGER (expected final truth, from expected_ledger.json)", kind="header")
    add(
        f"   events {totals['count']} | gross {fmt_signed(totals['gross_amount'])} | refunds {fmt_signed(totals['refund_amount'])} | "
        f"net {fmt_signed(totals['net_amount'])} | refund rows {view.refund_count}"
    )
    add(f"   SUM(event_id) {fmt_int(totals['event_id_sum'])} | SUM(order_id) {fmt_int(totals['order_id_sum'])}  (amounts are integer cents)")
    add("   " + _probe_text(view, now))
    add()

    add(" READERS (reads.jsonl as it grows; per-reader COUNT must be non-decreasing)", kind="header")
    groups, hidden = tr.reader_lines(limit=4)
    if not groups:
        add("   (no reader observations logged yet)")
    for group in groups:
        seq = group.get("seq")
        seq_txt = str(seq) if seq is not None else "-"
        count_txt = str(group["count"]) if isinstance(group.get("count"), int) else "--"
        sum_txt = f"{group['sum']:,}" if isinstance(group.get("sum"), int) else "--"
        phase_mark = "final" if group.get("last_phase") == "final" else ("live" if group.get("last_phase") == "live" else "-")
        add(
            f"   p{group['client']}/r{group['reader']} seq {seq_txt} {phase_mark} count {count_txt} sum {sum_txt} | "
            f"counts {compress_counts(group.get('counts') or [])}"
        )
    if hidden:
        add(f"   ... {hidden} more reader thread(s) not shown", optional=True)
    if tr.sum_min is not None and tr.sum_max is not None:
        add(f"   observed SUM range {tr.sum_min:,} .. {tr.sum_max:,} | SUM can FALL on refund rows; monotonic NOT asserted")
    else:
        add("   observed SUM range n/a | SUM can FALL on refund rows; monotonic NOT asserted")
    add()

    add(" CLUSTER (/metrics live)   node  role      term  commit  applied  lag  log_last  sql_writes", kind="header")
    snaps = [snap for snap in (view.metrics or []) if isinstance(snap, dict)]
    by_node = {snap.get("node"): snap for snap in snaps}
    for node_id in range(3):
        snap = by_node.get(node_id)
        if snap is None:
            add(f"      {node_id}   (no /metrics sample yet)")
            continue
        alive = snap.get("http_status") == 200
        role = snap.get("role") if alive else "DOWN"
        mark = "*" if alive and snap.get("role") == "LEADER" else " "
        vals = []
        for name in ("raft_term", "raft_commit_index", "raft_last_applied", "raft_apply_lag", "raft_log_last_index", "sql_write_total"):
            value = snap.get(name) if alive else None
            vals.append("n/a" if value is None else str(value))
        add(
            f"   {mark} {node_id}   {role:<9} {vals[0]:>4}  {vals[1]:>6}  {vals[2]:>7}  {vals[3]:>3}  {vals[4]:>8}  {vals[5]:>10}"
        )
    if not snaps:
        add("   (waiting for /metrics ...)")
    else:
        ok_snaps = [snap for snap in snaps if snap.get("http_status") == 200]
        leaders = [snap.get("node") for snap in ok_snaps if snap.get("role") == "LEADER"]
        terms = [(by_node.get(i) or {}).get("raft_term") for i in range(3)]
        term_txt = "[" + ",".join("?" if t is None else str(t) for t in terms) + "]"
        commits = [(by_node.get(i) or {}).get("raft_commit_index") for i in range(3)]
        applieds = [(by_node.get(i) or {}).get("raft_last_applied") for i in range(3)]
        lags = [(by_node.get(i) or {}).get("raft_apply_lag") for i in range(3)]
        terms_equal = all(t is not None for t in terms) and len(set(terms)) == 1
        if not terms_equal:
            term_txt += "(terms differ)"
        commit_eq_applied = all(c is not None and c == a for c, a in zip(commits, applieds))
        lag_zero = all(lag == 0 for lag in lags)
        leader_txt = f"node {leaders[0]}" if len(leaders) == 1 else ("none" if not leaders else "multiple")
        add(
            f"   leader {leader_txt} | terms {term_txt} | commit==applied {'yes' if commit_eq_applied else 'no'} | "
            f"apply_lag zero {'yes' if lag_zero else 'no'} | /metrics {len(ok_snaps)}/3"
        )
    add()
    add(rule, optional=True, kind="rule")

    if view.status_override:
        status = view.status_override
    elif view.phase == "running":
        status = (
            f"workload running: {tr.ok}/{view.total} acknowledged in client logs; waiting for clients to exit..."
        )
    elif view.phase == "verifying":
        status = "clients exited; verifying convergence and the database ledger ..."
    else:
        status = "workload finished; see final summary below"
    for status_idx, status_line in enumerate(str(status).split("\n")):
        add((" STATUS  " if status_idx == 0 else "         ") + status_line, kind="status" if status_idx == 0 else None)
    if tr.last_error:
        add(" LAST ERROR  " + s.clip(tr.last_error, max(20, width - 16)), optional=True)
    if view.phase == "running":
        add(" Ctrl-C aborts cleanly: client processes, 3 nodes and temp data are removed.", optional=True)

    # Fit the terminal height: drop blank lines first, then optional lines.
    limit = max_rows if isinstance(max_rows, int) and max_rows > 0 else None
    while limit is not None and len(rows) > limit:
        idx = next((i for i, item in enumerate(rows) if item["blank"]), None)
        if idx is None:
            idx = next((i for i, item in enumerate(rows) if item["optional"]), None)
        if idx is None:
            break
        rows.pop(idx)
    if limit is not None and len(rows) > limit:
        # Last resort for very small terminals: keep the title, progress, and status tail.
        keep_head = rows[: max(1, limit // 2)]
        keep_tail = rows[-(limit - len(keep_head)) :] if limit - len(keep_head) > 0 else []
        rows = keep_head + keep_tail

    plain_lines = [item["text"] for item in rows]
    styled_lines = [_paint(item["text"], item["kind"], view.phase, color) for item in rows]
    return styled_lines, "\n".join(plain_lines)


def draw_dashboard(terminal, view, width=None, max_rows=None):
    size = shutil.get_terminal_size((96, 30))
    if width is None:
        width = max(72, min(96, size.columns - 1))
    if max_rows is None:
        max_rows = size.lines
    styled, plain = render_dashboard(view, color=terminal.color, width=width, max_rows=max_rows)
    terminal.draw(styled)
    view.last_frame_plain = plain
    return plain


def write_timeline_sample(view, tier_dir):
    now = time.monotonic()
    snaps = [snap for snap in (view.metrics or []) if isinstance(snap, dict)]
    tr = view.tracker
    rec = {
        "schema": TIMELINE_SCHEMA,
        "ts": now_iso(),
        "elapsed_ms": round(view.elapsed_s() * 1000, 1),
        "writes": {"ok": tr.ok, "failed": tr.failed, "unknown": tr.unknown, "retries": tr.retries, "rows": tr.rows},
        "readers": {
            "threads_seen": len(tr.groups),
            "records": tr.read_records,
            "ok": tr.read_ok,
            "failed": tr.read_failed,
            "unknown": tr.read_unknown,
            "sum_min": tr.sum_min,
            "sum_max": tr.sum_max,
        },
        "probe": {
            "attempts": view.probe_state.get("attempts"),
            "ok": view.probe_state.get("ok"),
            "failed": view.probe_state.get("failed"),
            "count": view.probe_state.get("count"),
            "sum": view.probe_state.get("sum"),
        },
        "nodes": [
            {
                "node": snap.get("node"),
                "http_status": snap.get("http_status"),
                "role": snap.get("role"),
                "leader_id": snap.get("raft_leader_id"),
                "term": snap.get("raft_term"),
                "commit": snap.get("raft_commit_index"),
                "applied": snap.get("raft_last_applied"),
                "lag": snap.get("raft_apply_lag"),
                "log_last": snap.get("raft_log_last_index"),
                "sql_write_total": snap.get("sql_write_total"),
            }
            for snap in snaps
        ],
    }
    try:
        with open(Path(tier_dir) / "timeline.jsonl", "a", encoding="utf-8") as fh:
            fh.write(json.dumps(rec, ensure_ascii=False) + "\n")
        view.timeline_samples += 1
    except OSError:
        pass


def refresh_view(view, *, fetch_metrics=False, record_timeline=False):
    view.tracker.update()
    if view.probe is not None:
        view.probe_state = view.probe.snapshot()
    if fetch_metrics:
        view.metrics = [fetch_live_metrics(i, port) for i, port in enumerate(view.metrics_ports)]
        view.metrics_at_mono = time.monotonic()
    if record_timeline:
        write_timeline_sample(view, view.tier_dir)


def ci_progress_line(view):
    tr = view.tracker
    groups = sorted(tr.groups.values(), key=lambda g: (str(g["client"]), str(g["reader"])))
    count_vals = [g["count"] for g in groups if isinstance(g.get("count"), int)]
    count_txt = f"{min(count_vals)}..{max(count_vals)}" if count_vals else "n/a"
    sum_txt = f"{tr.sum_min:,}..{tr.sum_max:,}" if tr.sum_min is not None and tr.sum_max is not None else "n/a"
    leaders = [snap.get("node") for snap in (view.metrics or []) if isinstance(snap, dict) and snap.get("role") == "LEADER"]
    leader_txt = str(leaders[0]) if len(leaders) == 1 else "?"
    commits = [(snap or {}).get("raft_commit_index") for snap in (view.metrics or [])]
    lags = [(snap or {}).get("raft_apply_lag") for snap in (view.metrics or [])]
    ps = view.probe_state or {}
    probe_txt = f"{ps.get('count')}/{ps.get('sum')}" if ps.get("ok") else "n/a"
    return (
        f"[live] t+{view.elapsed_s():.2f}s writes ok={tr.ok} failed={tr.failed} unknown={tr.unknown} retries={tr.retries} "
        f"| readers {len(groups)} count={count_txt} sum={sum_txt} | probe {probe_txt} "
        f"| leader={leader_txt} commit={commits} lag={lags}"
    )


# ── Client processes, DB validation and cleanup helpers ─────────────────────
def launch_clients(tier_dir, cfg, raft_ports, op_delay_ms):
    entries = []
    handles = []
    launch_errors = []
    ports_csv = ",".join(str(port) for port in raft_ports)
    for client_idx in range(cfg["processes"]):
        out_dir = tier_dir / f"client_{client_idx}"
        out_dir.mkdir(parents=True, exist_ok=True)
        stdout_path = tier_dir / f"client_{client_idx}.stdout.log"
        stderr_path = tier_dir / f"client_{client_idx}.stderr.log"
        cmd = [
            str(s.CHAOS_CLIENT_BIN),
            "--mode",
            "sql",
            "--sql-workload",
            "orders",
            "--order-plan",
            str(tier_dir / "shards" / f"shard_{client_idx:02d}.csv"),
            "--ports",
            ports_csv,
            "--writers",
            str(cfg["writers_per_process"]),
            "--readers",
            str(cfg["readers_per_process"]),
            "--op-delay-ms",
            str(op_delay_ms),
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
            for handle in (stdout_handle, stderr_handle):
                try:
                    handle.close()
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
                "returncode": None,
            }
        )
    return entries, handles, launch_errors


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


def validate_database(tier_dir, raft_ports, model_info, node_entries, checks):
    """24 numeric aggregates + full ORDER BY event_id row set vs the expected ledger."""
    ledger = model_info["expected"]
    totals = ledger["totals"]
    plan_rows = model_info["plan_rows"]
    sql_dir = Path(tier_dir) / "sql"
    query_specs = [
        ("count", "SELECT COUNT(*) FROM order_events;", totals["count"], "totals.count"),
        ("sum_amount", "SELECT SUM(amount) FROM order_events;", totals["net_amount"], "totals.net_amount"),
        ("sum_event_id", "SELECT SUM(event_id) FROM order_events;", totals["event_id_sum"], "totals.event_id_sum"),
        ("sum_order_id", "SELECT SUM(order_id) FROM order_events;", totals["order_id_sum"], "totals.order_id_sum"),
        ("refund_count", "SELECT COUNT(*) FROM order_events WHERE amount < 0;", ledger["refund_count"], "refund_count"),
        (
            "refund_sum",
            "SELECT SUM(amount) FROM order_events WHERE amount < 0;",
            totals["refund_amount"],
            "totals.refund_amount",
        ),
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
    parsed = {}
    for q_index, (label_name, sql, expected_value, ledger_field) in enumerate(query_specs, start=1):
        slug = f"{q_index:02d}_{label_name}"
        all_nodes_dead = all(entry["proc"].poll() is not None for entry in node_entries)
        if all_nodes_dead:
            rec = {
                "label": slug,
                "sql": sql,
                "returncode": None,
                "timed_out": False,
                "duration_ms": 0,
                "stdout": "",
                "stderr": "all bustub-replica processes exited; SQL query skipped",
                "stdout_path": None,
                "stderr_path": None,
            }
            valid, value, reason = False, None, "all bustub-replica processes exited; query skipped"
        else:
            rec = s.execute_sql(raft_ports, sql, slug, sql_dir)
            valid, value, reason = s.sql_numeric_result(rec)
        ok = bool(valid and value == expected_value and s.sql_output_ok(rec))
        parsed[label_name] = value if valid else None
        s.add_check(
            checks,
            f"db.{label_name}",
            ok,
            detail=(
                f"sql={sql!r}; rc={rec.get('returncode')} timed_out={rec.get('timed_out')} "
                f"stdout={s.clip(rec.get('stdout', ''), 160)!r} parsed={value!r} expected={expected_value!r} {reason}"
            ),
            expected=expected_value,
            actual=value if valid else None,
        )
        queries.append(
            {
                "label": slug,
                "label_name": label_name,
                "sql": sql,
                "ledger_field": ledger_field,
                "expected": expected_value,
                "parsed_value": value if valid else None,
                "parse_valid": bool(valid),
                "parse_reason": reason,
                "ok": ok,
                "returncode": rec.get("returncode"),
                "timed_out": rec.get("timed_out"),
                "duration_ms": rec.get("duration_ms"),
                "stdout_path": rec.get("stdout_path"),
                "stderr_path": rec.get("stderr_path"),
                "detail": s.clip(rec.get("stdout", ""), 200),
            }
        )

    full_sql = FULL_ROWS_SQL
    full_slug = f"{len(query_specs) + 1:02d}_full_rows"
    all_nodes_dead = all(entry["proc"].poll() is not None for entry in node_entries)
    if all_nodes_dead:
        full_rec = {
            "label": full_slug,
            "sql": full_sql,
            "returncode": None,
            "timed_out": False,
            "duration_ms": 0,
            "stdout": "",
            "stderr": "all bustub-replica processes exited; SQL query skipped",
            "stdout_path": None,
            "stderr_path": None,
        }
        full_rows, full_error = None, "all bustub-replica processes exited; query skipped"
    else:
        full_rec = s.execute_sql(raft_ports, full_sql, full_slug, sql_dir)
        full_rows, full_error = parse_full_rows(full_rec)
    expected_rows = [plan_rows[event_id] for event_id in sorted(plan_rows)]
    full_ok = False
    duplicates = []
    missing = []
    unexpected = []
    mismatch_examples = []
    if full_rows is not None:
        counts = Counter(row[0] for row in full_rows)
        duplicates = sorted(event_id for event_id, count in counts.items() if count > 1)
        expected_set = set(expected_rows)
        actual_set = set(full_rows)
        missing = [list(row) for row in sorted(expected_set - actual_set)][:10]
        unexpected = [list(row) for row in sorted(actual_set - expected_set)][:10]
        if full_rows != expected_rows:
            for index, (expected_row, actual_row) in enumerate(zip(expected_rows, full_rows)):
                if expected_row != actual_row:
                    mismatch_examples.append(
                        {"row_index": index, "expected": list(expected_row), "actual": list(actual_row)}
                    )
                    if len(mismatch_examples) >= 10:
                        break
        full_ok = full_rows == expected_rows and not duplicates
    s.add_check(
        checks,
        "db.full_rows_match_plan",
        full_ok,
        detail=(
            f"sql={full_sql!r}; rc={full_rec.get('returncode')} timed_out={full_rec.get('timed_out')}; "
            f"rows={len(full_rows) if full_rows is not None else None} expected_rows={len(expected_rows)}; "
            f"duplicate_event_ids={duplicates[:5]}; missing={len(missing)} unexpected={len(unexpected)} "
            f"mismatch_examples={len(mismatch_examples)}; parse_error={s.clip(full_error, 200) or ''}"
        ),
        expected=len(expected_rows),
        actual=len(full_rows) if full_rows is not None else None,
    )
    database = {
        "queries": queries,
        "numeric_queries": len(query_specs),
        "numeric_queries_ok": all(item["ok"] for item in queries),
        "full_rows": {
            "sql": full_sql,
            "returned": len(full_rows) if full_rows is not None else None,
            "expected": len(expected_rows),
            "matches_plan": bool(full_ok),
            "duplicate_event_ids": duplicates[:10],
            "missing_examples": missing,
            "unexpected_examples": unexpected,
            "mismatch_examples": mismatch_examples,
            "parse_error": full_error,
            "ok": bool(full_ok),
            "returncode": full_rec.get("returncode"),
            "timed_out": full_rec.get("timed_out"),
            "stdout_path": full_rec.get("stdout_path"),
            "stderr_path": full_rec.get("stderr_path"),
        },
        "totals": {
            "count": parsed.get("count"),
            "net_amount": parsed.get("sum_amount"),
            "event_id_sum": parsed.get("sum_event_id"),
            "order_id_sum": parsed.get("sum_order_id"),
            "refund_count": parsed.get("refund_count"),
            "refund_amount": parsed.get("refund_sum"),
        },
        "by_kind": {
            str(kind): {"count": parsed.get(f"kind_{kind}_count"), "amount": parsed.get(f"kind_{kind}_amount")}
            for kind in sorted(ledger["by_kind"], key=lambda key: int(key))
        },
        "by_channel": {
            str(channel): {
                "count": parsed.get(f"channel_{channel}_count"),
                "amount": parsed.get(f"channel_{channel}_amount"),
            }
            for channel in sorted(ledger["by_channel"], key=lambda key: int(key))
        },
        "expected": {"totals": totals, "by_kind": ledger["by_kind"], "by_channel": ledger["by_channel"]},
        "all_queries_ok": bool(all(item["ok"] for item in queries) and full_ok),
    }
    return database


# ── Report / summaries ──────────────────────────────────────────────────────
def compact_summary(summary):
    writes = summary.get("writes") or {}
    readers = summary.get("readers") or {}
    database = summary.get("database") or {}
    cleanup = summary.get("cleanup") or {}
    return {
        "schema": summary.get("schema"),
        "status": summary.get("status"),
        "pass": bool(summary.get("pass")),
        "run_dir": summary.get("run_dir"),
        "run_stamp": summary.get("run_stamp"),
        "duration_ms": summary.get("duration_ms"),
        "checks_passed": summary.get("checks_passed"),
        "checks_total": summary.get("checks_total"),
        "failed_checks": [item.get("name") for item in summary.get("failed_checks") or []],
        "seed": (summary.get("options") or {}).get("seed"),
        "layout": summary.get("layout"),
        "writes": {
            "ok": writes.get("ok"),
            "total": writes.get("total"),
            "failed": writes.get("failed"),
            "unknown": writes.get("unknown"),
            "retries": writes.get("retries"),
            "max_attempts": writes.get("max_attempts"),
        },
        "readers": {
            "observations": readers.get("observations"),
            "ok": readers.get("ok"),
            "failed": readers.get("failed"),
            "unknown": readers.get("unknown"),
            "expected_reader_threads": readers.get("expected_reader_threads"),
            "count_monotonic": readers.get("count_monotonic"),
            "count_min": readers.get("count_min"),
            "count_max": readers.get("count_max"),
            "sum_min": readers.get("sum_min"),
            "sum_max": readers.get("sum_max"),
            "sum_monotonic_asserted": False,
        },
        "database": {
            "totals": database.get("totals"),
            "full_rows_match_plan": ((database.get("full_rows") or {}).get("matches_plan")),
            "all_queries_ok": database.get("all_queries_ok"),
        },
        "cleanup": {
            "tier_ok": (cleanup.get("tier") or {}).get("runtime_ok"),
            "temp_root_ok": (cleanup.get("temp_root") or {}).get("ok"),
        },
        "aborted_reason": summary.get("aborted_reason"),
        "fatal_error": summary.get("fatal_error"),
    }


def build_report(summary):
    lines = []
    add = lines.append
    add(f"# 电商实时看板演示证据（`{summary.get('run_stamp')}`）")
    add("")
    add(f"- **总体结果：{summary.get('status')}** — {summary.get('checks_passed')}/{summary.get('checks_total')} 项检查通过；耗时 {summary.get('duration_ms')} ms（含启停集群与最终对账）。")
    add(f"- **模式：** `{'--ci' if (summary.get('options') or {}).get('ci') else 'interactive'}`；运行目录 `{summary.get('run_dir')}`")
    opts = summary.get("options") or {}
    layout = summary.get("layout") or {}
    add(
        f"- **选项：** seed `{opts.get('seed')}`、op-delay `{opts.get('op_delay_ms')}` ms、timeout `{opts.get('timeout')}` s、"
        f"布局 `{layout.get('processes')}×(3W+1R)` 即 `{layout.get('threads')}` 线程（实际 `{layout.get('processes')}×({layout.get('writers_per_process')}W+{layout.get('readers_per_process')}R)`）"
    )
    add("- **说明：** 单机 WSL2、短期真实负载（220 事件）的功能演示，不是容量基准。实时面板只读取真实客户端 JSONL 与真实 `/metrics`；最终结论来自收敛后的真实 SQL 对账。")
    add("")
    model = summary.get("model") or {}
    add("## 1. 订单模型")
    add("")
    add(f"- profile `{model.get('profile')}`、seed `{model.get('seed')}`、行数 `{model.get('row_count')}`；plan sha256 `{model.get('plan_sha256')}`")
    add("")
    writes = summary.get("writes") or {}
    readers = summary.get("readers") or {}
    add("## 2. 写入与读者（真实 chaos-client 输出）")
    add("")
    add(
        f"- 写入：history 行数 `{writes.get('total')}`、ok `{writes.get('ok')}`、failed `{writes.get('failed')}`、unknown `{writes.get('unknown')}`、"
        f"attempts `{writes.get('attempts')}`、retries `{writes.get('retries')}`、max_attempts `{writes.get('max_attempts')}`、"
        f"event_id 集合等于计划 `{writes.get('event_ids_match_plan')}`"
    )
    add(
        f"- 读者：观测 `{readers.get('observations')}` 条（ok `{readers.get('ok')}`、failed `{readers.get('failed')}`、unknown `{readers.get('unknown')}`）；"
        f"线程 `{readers.get('actual_reader_threads')}/{readers.get('expected_reader_threads')}`；COUNT 非降 `{readers.get('count_monotonic')}`；"
        f"COUNT 观测范围 `[{readers.get('count_min')},{readers.get('count_max')}]`；SUM 观测范围 `[{readers.get('sum_min')},{readers.get('sum_max')}]`"
    )
    add("- **SUM(amount) 不对单调性做断言**：退款是交错的负金额 INSERT，净额在写入过程中可以下降；全局真值只由下面的数据库对账给出。每个客户端进程的 final 读者观测也不作为“全局 220 已完成”的断言。")
    add("")
    database = summary.get("database") or {}
    totals = database.get("totals") or {}
    add("## 3. 最终数据库对账（真实 bustub-sql-client，收敛后）")
    add("")
    add("| 指标 | 实际 | 期望（expected_ledger.json） |")
    add("|---|---|---|")
    exp_totals = (model.get("totals") or {})
    for label, key, expected_key in (
        ("COUNT(*)", "count", "count"),
        ("SUM(amount) 净额", "net_amount", "net_amount"),
        ("SUM(event_id)", "event_id_sum", "event_id_sum"),
        ("SUM(order_id)", "order_id_sum", "order_id_sum"),
        ("退款笔数（amount < 0）", "refund_count", "refund_count"),
        ("退款金额（amount < 0）", "refund_amount", "refund_amount"),
    ):
        add(f"| {label} | {totals.get(key)} | {exp_totals.get(expected_key)} |")
    full = database.get("full_rows") or {}
    add("")
    add(f"- 全表逐行：`SELECT ... ORDER BY event_id` 返回 `{full.get('returned')}` 行，期望 `{full.get('expected')}` 行，与计划逐行相等 `{full.get('matches_plan')}`。")
    add(f"- 数值聚合 24 项 + 全表 1 项；`all_queries_ok = {database.get('all_queries_ok')}`（逐项结果见 `live_summary.json` 的 `checks[]` 与 `database.queries`）。")
    add("")
    add("## 4. 清理与证据")
    add("")
    cleanup = summary.get("cleanup") or {}
    tier_cleanup = cleanup.get("tier") or {}
    temp_cleanup = cleanup.get("temp_root") or {}
    add(
        f"- 集群：节点全停 `{tier_cleanup.get('nodes_stopped')}`、端口全关 `{tier_cleanup.get('ports_closed')}`、"
        f"残留进程 `{tier_cleanup.get('leftover_processes')}`、`/tmp` 运行目录清理/保留成功 `{tier_cleanup.get('runtime_ok')}`（keep={opts.get('keep')}）。"
    )
    add(f"- 客户端进程：全部已退出并回收 `{all(e.get('returncode') is not None for e in (writes.get('per_client') or []))}`（每进程 rc 见 `live_summary.json` 的 `workload.clients`）。")
    add(f"- 摘要：`{Path(summary.get('run_dir') or '') / 'live_summary.json'}`；报告：`{Path(summary.get('run_dir') or '') / 'live_report.md'}`")
    add(f"- 初始工作目录：`{summary.get('run_dir')}`；其中 `tier_<threads>/` 保存 `client_<n>/`（history/reads/summary/verification）、节点日志、`shards/`、`sql/`、`metrics_*.txt`、`timeline.jsonl`、`probe/probe.jsonl`、`workload.json`。")
    if summary.get("failed_checks"):
        add("")
        add("## 5. 失败检查")
        add("")
        for item in summary["failed_checks"]:
            add(f"- `{item.get('name')}`: {s.clip(str(item.get('detail', '')), 400)}")
    if summary.get("aborted_reason") or summary.get("fatal_error"):
        add("")
        add(f"- 中止/异常：aborted_reason=`{summary.get('aborted_reason')}` fatal_error=`{summary.get('fatal_error')}`")
    return "\n".join(lines) + "\n"


def print_human_summary(summary):
    print("")
    print(f"=== E-commerce live ledger showcase: {summary.get('status')} ===")
    print(
        f"checks: {summary.get('checks_passed')}/{summary.get('checks_total')} | total duration: {fmt_secs((summary.get('duration_ms') or 0) / 1000)} s | "
        f"workload wall: {fmt_secs(summary.get('workload_wall_ms', 0) / 1000)} s"
    )
    writes = summary.get("writes") or {}
    if writes:
        print(
            f"writes: ok {writes.get('ok')}/{writes.get('total')} | failed {writes.get('failed')} | unknown {writes.get('unknown')} | "
            f"retries {writes.get('retries')} | retry-free {writes.get('retries') == 0}"
        )
    readers = summary.get("readers") or {}
    if readers:
        print(
            f"readers: {readers.get('ok')}/{readers.get('observations')} ok | failed {readers.get('failed')} | unknown {readers.get('unknown')} | "
            f"COUNT non-decreasing {readers.get('count_monotonic')} | COUNT range [{readers.get('count_min')},{readers.get('count_max')}] | "
            f"SUM range [{readers.get('sum_min')},{readers.get('sum_max')}] (SUM monotonic NOT asserted)"
        )
    database = summary.get("database") or {}
    totals = database.get("totals") or {}
    if totals:
        exp = (summary.get("model") or {}).get("totals") or {}
        print(
            f"database: COUNT {totals.get('count')} (expected {exp.get('count')}) | SUM(amount) {totals.get('net_amount')} (expected {exp.get('net_amount')}) | "
            f"SUM(event_id) {totals.get('event_id_sum')} (expected {exp.get('event_id_sum')}) | SUM(order_id) {totals.get('order_id_sum')} (expected {exp.get('order_id_sum')}) | "
            f"refund rows {totals.get('refund_count')} | full rows match plan: {(database.get('full_rows') or {}).get('matches_plan')}"
        )
    cleanup = summary.get("cleanup") or {}
    tier_cleanup = cleanup.get("tier") or {}
    temp_cleanup = cleanup.get("temp_root") or {}
    if tier_cleanup or temp_cleanup:
        print(
            f"cleanup: nodes stopped {tier_cleanup.get('nodes_stopped')} | ports closed {tier_cleanup.get('ports_closed')} | "
            f"leftover replica pids {tier_cleanup.get('leftover_processes')} | runtime removed/kept ok {tier_cleanup.get('runtime_ok')} | "
            f"temp root ok {temp_cleanup.get('ok')}"
        )
    failed = summary.get("failed_checks") or []
    if failed:
        print(f"failed checks ({len(failed)}):")
        for item in failed:
            print(f"  - {item.get('name')}: {s.clip(str(item.get('detail', '')), 300)}")
    if summary.get("aborted_reason"):
        print(f"aborted: {summary.get('aborted_reason')}")
    if summary.get("fatal_error"):
        print(f"fatal: {summary.get('fatal_error')}")
    run_dir = Path(summary.get("run_dir") or ".")
    print(f"summary: {run_dir / 'live_summary.json'}")
    print(f"report : {run_dir / 'live_report.md'}")
    if summary.get("dashboard_frame_path"):
        print(f"last dashboard frame: {summary.get('dashboard_frame_path')}")


# ── CLI / main ──────────────────────────────────────────────────────────────
def build_parser():
    parser = argparse.ArgumentParser(
        description=(
            "Act 1/6: real-time terminal dashboard on a fresh real local 3-node cluster. Drives the "
            "deterministic 220-event e-commerce workload with real chaos-client processes and verifies "
            "the final database ledger. Short functional demo, not a capacity benchmark."
        )
    )
    parser.add_argument("--seed", type=int, default=DEFAULT_SEED, help=f"order model seed (default: {DEFAULT_SEED})")
    parser.add_argument(
        "--op-delay-ms",
        type=int,
        default=None,
        help=(
            f"chaos-client per-operation think time in ms (default: {DEFAULT_INTERACTIVE_OP_DELAY_MS} interactive, "
            f"{DEFAULT_CI_OP_DELAY_MS} with --ci)"
        ),
    )
    parser.add_argument(
        "--timeout", type=float, default=DEFAULT_TIMEOUT_SECONDS, help="client workload timeout in seconds (default: 180)"
    )
    parser.add_argument("--out-root", default=None, help="evidence root (default <repo>/artifacts/ecommerce-showcase)")
    parser.add_argument("--keep", action="store_true", help="keep the /tmp runtime data directory after the run")
    parser.add_argument(
        "--processes", type=int, default=DEFAULT_PROCESSES, help=f"chaos-client processes (default: {DEFAULT_PROCESSES})"
    )
    parser.add_argument(
        "--writers", type=int, default=DEFAULT_WRITERS, help=f"writer threads per process (default: {DEFAULT_WRITERS})"
    )
    parser.add_argument(
        "--readers", type=int, default=DEFAULT_READERS, help=f"reader threads per process (default: {DEFAULT_READERS})"
    )
    parser.add_argument(
        "--refresh-ms",
        type=float,
        default=DEFAULT_REFRESH_MS,
        help=f"interactive dashboard refresh interval in ms (default: {DEFAULT_REFRESH_MS:g})",
    )
    parser.add_argument(
        "--ci",
        action="store_true",
        help="non-interactive: no ANSI/cursor control, progress on stderr, exactly one compact JSON line on stdout",
    )
    return parser


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    op_delay_ms = (
        args.op_delay_ms
        if args.op_delay_ms is not None
        else (DEFAULT_CI_OP_DELAY_MS if args.ci else DEFAULT_INTERACTIVE_OP_DELAY_MS)
    )
    try:
        if not (args.timeout > 0) or not math.isfinite(args.timeout):
            raise ValueError("--timeout must be a positive finite number of seconds")
        if op_delay_ms < 0:
            raise ValueError("--op-delay-ms must be >= 0")
        if not (args.refresh_ms >= 50) or not math.isfinite(args.refresh_ms):
            raise ValueError("--refresh-ms must be a finite number >= 50")
        if not (1 <= args.processes <= 16):
            raise ValueError("--processes must be in 1..16")
        if not (1 <= args.writers <= 64):
            raise ValueError("--writers must be in 1..64")
        if not (0 <= args.readers <= 64):
            raise ValueError("--readers must be in 0..64")
    except ValueError as exc:
        parser.error(str(exc))

    if not args.ci and not sys.stdout.isatty():
        print(
            "showcase_ecommerce_live: interactive dashboard requires a TTY on stdout; run inside a terminal "
            "(WSL) or pass --ci for the non-interactive JSON mode.",
            file=sys.stderr,
        )
        return 2
    if not sys.platform.startswith("linux") or not Path("/proc").is_dir():
        print(
            "showcase_ecommerce_live: this showcase requires Linux/WSL2 (/proc process checks and Linux binaries).",
            file=sys.stderr,
        )
        return 2
    for label, path in (
        ("bustub-replica", s.REPLICA_BIN),
        ("bustub-sql-client", s.SQL_CLIENT_BIN),
        ("chaos-client", s.CHAOS_CLIENT_BIN),
        ("ecommerce_order_model.py", s.MODEL_SCRIPT),
    ):
        if not Path(path).is_file():
            print(f"showcase_ecommerce_live: required asset missing: {label} ({path})", file=sys.stderr)
            return 2

    out_root = resolve_out_root(args.out_root)
    try:
        run_dir, run_stamp = make_run_dir(out_root)
    except Exception as exc:
        print(f"showcase_ecommerce_live: cannot create run directory under {out_root}: {exc}", file=sys.stderr)
        return 2

    layout = {
        "processes": args.processes,
        "writers_per_process": args.writers,
        "readers_per_process": args.readers,
        "threads": args.processes * (args.writers + args.readers),
        "writers_total": args.processes * args.writers,
        "readers_total": args.processes * args.readers,
    }
    cfg = {
        "threads": layout["threads"],
        "processes": args.processes,
        "writers_per_process": args.writers,
        "readers_per_process": args.readers,
        "writers_total": layout["writers_total"],
        "readers_total": layout["readers_total"],
    }
    started_at = now_iso()
    started_mono = time.monotonic()
    checks = []
    terminal = Terminal(enabled=not args.ci)
    entered = False
    ctx = {
        "client_entries": [],
        "client_handles": [],
        "node_entries": [],
        "node_handles": [],
        "raft_ports": [],
        "metrics_ports": [],
        "runtime_dir": None,
        "tier_dir": None,
        "temp_root": None,
        "tier_cleanup": None,
        "temp_cleanup": None,
        "cleaned": False,
        "cleanup_error": None,
    }
    summary = {
        "schema": SCHEMA,
        "pass": False,
        "status": "FAIL",
        "run_stamp": run_stamp,
        "run_dir": str(run_dir),
        "started_at": started_at,
        "finished_at": None,
        "duration_ms": None,
        "command": [sys.executable, str(SCRIPT_PATH)] + list(sys.argv[1:] if argv is None else argv),
        "options": {
            "seed": args.seed,
            "op_delay_ms": op_delay_ms,
            "timeout": args.timeout,
            "out_root": str(out_root),
            "keep": bool(args.keep),
            "ci": bool(args.ci),
            "processes": args.processes,
            "writers": args.writers,
            "readers": args.readers,
            "refresh_ms": args.refresh_ms,
            "profile": PROFILE,
        },
        "layout": layout,
        "environment": None,
        "model": None,
        "ports": {"raft": [], "metrics": []},
        "cluster": {"startup": None, "post_create": None, "final": None},
        "workload": None,
        "writes": None,
        "readers": None,
        "database": None,
        "probe": None,
        "timeline": {"schema": TIMELINE_SCHEMA, "samples": 0, "path": None, "sum_monotonic_asserted": False},
        "checks": checks,
        "checks_passed": 0,
        "checks_total": 0,
        "failed_checks": [],
        "cleanup": {"tier": None, "temp_root": None},
        "dashboard_frame_path": None,
        "aborted_reason": None,
        "timed_out": False,
        "fatal_error": None,
        "note": (
            "Real-time terminal demo on one WSL2 host: fresh 3-node cluster, 220-event e-commerce workload "
            "(20 interleaved negative refunds), short load, no fault injection. Not a capacity benchmark. "
            "Live panel reads real client JSONL + /metrics; final truth is the real SQL ledger after convergence."
        ),
    }
    view = None
    tracker = None
    probe = None
    aborted_reason = None
    timed_out = False
    fatal_error = None
    interrupted = False
    exit_code_hint = 1

    def _on_sigterm(signum, frame):
        raise KeyboardInterrupt()

    old_sigterm = None
    try:
        old_sigterm = signal.signal(signal.SIGTERM, _on_sigterm)
    except (ValueError, OSError):
        old_sigterm = None

    def add_check(name, ok, detail="", **extra):
        s.add_check(checks, name, bool(ok), detail=detail, **extra)

    def do_cleanup(record_cleanup_checks=True):
        """Idempotent cleanup of clients, probe, cluster and /tmp runtime data."""
        if ctx["cleaned"]:
            return
        try:
            entries = ctx["client_entries"]
            if entries:
                s.stop_process_set(entries, 3.0)
                for entry in entries:
                    proc = entry["proc"]
                    rc = proc.poll()
                    entry["returncode"] = rc
                    if entry["end_mono"] is None:
                        entry["end_mono"] = time.monotonic()
                for pair in ctx["client_handles"]:
                    for handle in pair:
                        try:
                            handle.close()
                        except Exception:
                            pass
                if record_cleanup_checks:
                    stopped = all(entry["proc"].poll() is not None for entry in entries)
                    add_check(
                        "cleanup.clients_stopped",
                        stopped,
                        detail=", ".join(
                            f"c{entry['client']}:rc={entry['returncode']},term={entry['term_sent']},kill={entry['kill_sent']}"
                            for entry in entries
                        ),
                    )
            if probe is not None:
                probe.stop()
                summary["probe"] = probe.evidence()
            if view is not None and ctx["tier_dir"] is not None and view.metrics:
                save_metric_snapshots([snap for snap in view.metrics if isinstance(snap, dict)], ctx["tier_dir"], "metrics_last")
            if ctx["node_entries"]:
                cleanup = s.cleanup_tier(
                    ctx["node_entries"],
                    ctx["node_handles"],
                    ctx["raft_ports"],
                    ctx["metrics_ports"],
                    ctx["runtime_dir"],
                    args.keep,
                )
                ctx["tier_cleanup"] = cleanup
                if record_cleanup_checks:
                    ok = bool(
                        cleanup.get("nodes_stopped")
                        and cleanup.get("ports_closed")
                        and not cleanup.get("leftover_processes")
                        and cleanup.get("runtime_ok")
                    )
                    add_check(
                        "cleanup.tier",
                        ok,
                        detail=(
                            f"nodes_stopped={cleanup.get('nodes_stopped')} ports_closed={cleanup.get('ports_closed')} "
                            f"leftover_processes={cleanup.get('leftover_processes')} runtime_ok={cleanup.get('runtime_ok')} "
                            f"runtime_removed={cleanup.get('runtime_removed')} kept={cleanup.get('runtime_dir_kept')} "
                            f"open_ports_after={cleanup.get('open_ports_after')} error={cleanup.get('error')}"
                        ),
                    )
            temp_root = ctx["temp_root"]
            if temp_root is not None and Path(temp_root).exists():
                temp_cleanup = s.cleanup_temp_root(Path(temp_root), args.keep)
                ctx["temp_cleanup"] = temp_cleanup
                if record_cleanup_checks:
                    add_check(
                        "cleanup.temp_root",
                        bool(temp_cleanup.get("ok")),
                        detail=(
                            f"temp_root={temp_cleanup.get('temp_root')} keep={temp_cleanup.get('keep')} "
                            f"removed={temp_cleanup.get('temp_root_removed')} exists_after={temp_cleanup.get('temp_root_exists_after')} "
                            f"leftover_processes={temp_cleanup.get('leftover_processes')} error={temp_cleanup.get('error')}"
                        ),
                    )
        except Exception as exc:
            ctx["cleanup_error"] = f"{type(exc).__name__}: {exc}"
        finally:
            ctx["cleaned"] = True
            summary["cleanup"] = {"tier": ctx["tier_cleanup"], "temp_root": ctx["temp_cleanup"], "error": ctx["cleanup_error"]}

    try:
        emit(args, f"[live] run dir: {run_dir}")
        summary["environment"] = s.collect_environment()
        emit(
            args,
            f"[live] e-commerce live ledger: seed={args.seed}, 220 events (20 refunds), layout "
            f"{args.processes}x({args.writers}W+{args.readers}R)={layout['threads']} threads, op-delay={op_delay_ms} ms, timeout={args.timeout:g} s",
        )
        emit(args, "[live] generating deterministic order model and sharding it ...")
        model_info = s.prepare_model(args, run_dir, checks)
        if model_info is None:
            raise RuntimeError("order model generation/validation failed; see checks")
        expected = model_info["expected"]
        totals = expected["totals"]
        total = len(model_info["plan_rows"])
        summary["model"] = {
            "profile": model_info["profile"],
            "seed": model_info["seed"],
            "row_count": model_info["row_count"],
            "plan_path": model_info["plan_path"],
            "ledger_path": model_info["ledger_path"],
            "plan_sha256": model_info["plan_sha256"],
            "ledger_sha256": model_info["ledger_sha256"],
            "totals": totals,
            "refund_count": expected.get("refund_count"),
            "by_kind": expected.get("by_kind"),
            "by_channel": expected.get("by_channel"),
        }
        tier_dir = run_dir / f"tier_{layout['threads']}"
        tier_dir.mkdir(parents=True, exist_ok=True)
        ctx["tier_dir"] = tier_dir
        summary["timeline"]["path"] = str(tier_dir / "timeline.jsonl")
        s.write_json(tier_dir / "layout.json", {"layout": layout, "options": summary["options"], "ports": summary["ports"]})

        shard_result = s.prepare_shards(tier_dir, model_info["plan_rows"], model_info["plan_path"], args.processes, checks)
        if not (shard_result["command_ok"] and shard_result["files_valid"] and shard_result["union_ok"]):
            raise RuntimeError("plan sharding failed; see checks")

        ports = s.allocate_free_ports(6)
        raft_ports = ports[:3]
        metrics_ports = ports[3:]
        ctx["raft_ports"], ctx["metrics_ports"] = raft_ports, metrics_ports
        summary["ports"] = {"raft": raft_ports, "metrics": metrics_ports}
        ports_unique = len(set(ports)) == 6
        add_check("ports.allocated_unique", ports_unique, detail=f"ports={ports}")
        if not ports_unique:
            raise RuntimeError("could not allocate 6 unique loopback ports")

        temp_root = Path(tempfile.mkdtemp(prefix="ecommerce-showcase-live-"))
        ctx["temp_root"] = temp_root
        runtime_dir = temp_root / f"tier_{layout['threads']}"
        runtime_dir.mkdir(parents=True, exist_ok=True)
        ctx["runtime_dir"] = runtime_dir
        emit(args, "[live] starting fresh 3-node cluster (real bustub-replica) ...")
        node_entries, node_handles, launch_errors = s.start_cluster(tier_dir, runtime_dir, raft_ports, metrics_ports)
        ctx["node_entries"], ctx["node_handles"] = node_entries, node_handles
        add_check(
            "cluster.nodes_started",
            len(node_entries) == 3 and not launch_errors,
            detail=f"started={len(node_entries)}/3 launch_errors={s.clip(json.dumps(launch_errors, ensure_ascii=False), 300)}",
        )
        if len(node_entries) != 3 or launch_errors:
            raise RuntimeError("cluster nodes did not start")

        ready_ok, startup_snaps, startup_state, ready_info = s.wait_for_cluster_state(
            metrics_ports, READY_TIMEOUT_SECONDS, min_common_commit=1, procs=node_entries, require_readyz=True
        )
        s.write_json(tier_dir / "readyz.json", ready_info)
        save_metric_snapshots(startup_snaps, tier_dir, "metrics_startup")
        summary["cluster"]["startup"] = startup_state
        add_check(
            "cluster.startup_converged",
            ready_ok,
            detail=(
                f"leader_node={startup_state.get('leader_node')} term={startup_state.get('term')} "
                f"commit={startup_state.get('common_commit_index')} applied={startup_state.get('common_applied_index')} "
                f"reason={s.clip(startup_state.get('reason', ''), 300)}"
            ),
        )
        if not ready_ok:
            raise RuntimeError("cluster startup did not converge")
        baseline_commit = startup_state["common_commit_index"]

        ddl_rec = s.execute_sql(raft_ports, DDL, "00_create_table", tier_dir / "sql")
        ddl_rc_ok = ddl_rec["returncode"] == 0 and not ddl_rec["timed_out"]
        ddl_output_ok = s.sql_output_ok(ddl_rec) and "Table created" in (ddl_rec.get("stdout") or "")
        add_check(
            "ddl.rc_zero",
            ddl_rc_ok,
            detail=f"rc={ddl_rec['returncode']} timed_out={ddl_rec['timed_out']} stdout={s.clip(ddl_rec['stdout'], 200)!r}",
        )
        add_check("ddl.output_ok", ddl_output_ok, detail=f"stdout={s.clip(ddl_rec['stdout'], 240)!r}")
        if not (ddl_rc_ok and ddl_output_ok):
            raise RuntimeError("CREATE TABLE failed; DDL is never retried")

        post_ok, post_snaps, post_state, _ = s.wait_for_cluster_state(
            metrics_ports, CONVERGE_TIMEOUT_SECONDS, min_common_commit=baseline_commit + 1, procs=node_entries, require_readyz=False
        )
        save_metric_snapshots(post_snaps, tier_dir, "metrics_post_create")
        summary["cluster"]["post_create"] = post_state
        add_check(
            "cluster.post_create_converged",
            post_ok,
            detail=(
                f"before_commit={baseline_commit} commit={post_state.get('common_commit_index')} "
                f"applied={post_state.get('common_applied_index')} term={post_state.get('term')} "
                f"leader_node={post_state.get('leader_node')} reason={s.clip(post_state.get('reason', ''), 300)}"
            ),
        )
        if not post_ok:
            raise RuntimeError("DDL did not converge before workload")
        post_create_commit = post_state["common_commit_index"]
        emit(
            args,
            f"[live] cluster ready: leader=node {post_state.get('leader_node')}, term={post_state.get('term')}, "
            f"commit=applied={post_create_commit} (initial no-op + CREATE TABLE applied on 3/3 nodes)",
        )

        probe = DbProbe(raft_ports, tier_dir / "probe", 0.5 if not args.ci else 0.25)
        entries, client_handles, launch_errors = launch_clients(tier_dir, cfg, raft_ports, op_delay_ms)
        ctx["client_entries"], ctx["client_handles"] = entries, client_handles
        add_check(
            "clients.all_launched",
            len(entries) == args.processes and not launch_errors,
            detail=f"launched={len(entries)}/{args.processes} launch_errors={s.clip(json.dumps(launch_errors, ensure_ascii=False), 300)}",
        )
        if len(entries) != args.processes or launch_errors:
            raise RuntimeError("chaos-client launch failed")

        tracker = ProgressTracker(entries, total)
        view = LiveView(
            run_name=run_dir.name,
            tier_dir=tier_dir,
            model_info=model_info,
            total=total,
            layout=layout,
            op_delay_ms=op_delay_ms,
            timeout=args.timeout,
            seed=args.seed,
            tracker=tracker,
            probe=probe,
            raft_ports=raft_ports,
            metrics_ports=metrics_ports,
            refresh_ms=args.refresh_ms,
        )
        view.clients = entries
        view.workload_start_mono = min(entry["start_mono"] for entry in entries)
        probe.start()
        refresh_view(view, fetch_metrics=True, record_timeline=True)
        emit(
            args,
            f"[live] workload started: {args.processes} real chaos-client processes, op-delay {op_delay_ms} ms "
            f"(timeout {args.timeout:g} s); watching history.jsonl, reads.jsonl and /metrics ...",
        )
        if not args.ci:
            terminal.enter()
            entered = True
            draw_dashboard(terminal, view, max_rows=None)

        workload_start = time.monotonic()
        deadline = workload_start + float(args.timeout)
        last_render = 0.0
        last_progress = 0.0
        while True:
            running = False
            for entry in entries:
                if entry["end_mono"] is None:
                    rc = entry["proc"].poll()
                    if rc is None:
                        running = True
                    else:
                        entry["end_mono"] = time.monotonic()
                        entry["returncode"] = rc
            if not running:
                break
            bad = [
                entry
                for entry in entries
                if entry["end_mono"] is not None and entry["proc"].returncode not in (0,)
            ]
            if bad:
                aborted_reason = "client_nonzero_exit"
                view.status_override = (
                    f"client_{bad[0]['client']} exited with rc={bad[0]['proc'].returncode}; stopping remaining clients ..."
                )
                break
            now = time.monotonic()
            if now >= deadline:
                timed_out = True
                aborted_reason = "timeout"
                view.status_override = f"workload timeout after {args.timeout:g} s; stopping clients ..."
                break
            if args.ci:
                if now - last_progress >= 0.25:
                    refresh_view(view, fetch_metrics=True, record_timeline=True)
                    emit(args, ci_progress_line(view))
                    last_progress = now
                time.sleep(min(0.03, max(0.0, deadline - time.monotonic())))
            else:
                if now - last_render >= args.refresh_ms / 1000.0:
                    refresh_view(view, fetch_metrics=True, record_timeline=True)
                    draw_dashboard(terminal, view)
                    last_render = now
                time.sleep(0.02)

        # Stop/reap clients (normal exit or abort) and settle the workload record.
        s.stop_process_set(entries, 3.0)
        finished_mono = time.monotonic()
        for entry in entries:
            rc = entry["proc"].poll()
            entry["returncode"] = rc
            if entry["end_mono"] is None:
                entry["end_mono"] = finished_mono
        for pair in ctx["client_handles"]:
            for handle in pair:
                try:
                    handle.close()
                except Exception:
                    pass
        ctx["client_handles"] = []
        view.workload_end_mono = max([entry["end_mono"] for entry in entries] or [finished_mono])
        refresh_view(view, fetch_metrics=True, record_timeline=True)

        workload_clients = []
        for entry in entries:
            workload_clients.append(
                {
                    "client": entry["client"],
                    "pid": entry["pid"],
                    "returncode": entry["returncode"],
                    "duration_ms": round((entry["end_mono"] - entry["start_mono"]) * 1000),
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
        workload = {
            "wall_ms": round((view.workload_end_mono - view.workload_start_mono) * 1000),
            "timeout_seconds": args.timeout,
            "timed_out": timed_out,
            "aborted_reason": aborted_reason,
            "clients": workload_clients,
            "launch_errors": launch_errors,
            "cleanup": {
                "all_launched": len(workload_clients) == args.processes and not launch_errors,
                "children_stopped": all(client.get("returncode") is not None for client in workload_clients),
                "killed_clients": [c["client"] for c in workload_clients if c.get("term_sent") or c.get("kill_sent")],
            },
        }
        if aborted_reason is not None:
            # Let the summary carry the partial workload record before aborting the happy path.
            raise RuntimeError(f"workload aborted: {aborted_reason}")
        summary["workload"] = workload
        summary["workload_wall_ms"] = workload["wall_ms"]
        s.write_json(tier_dir / "workload.json", workload)

        all_rc_ok = all(
            client.get("returncode") == 0 and not client.get("terminated_by_harness") for client in workload_clients
        ) and not launch_errors
        add_check(
            "clients.all_rc_zero",
            all_rc_ok,
            detail=", ".join(
                f"client_{c['client']}: rc={c.get('returncode')} term={c.get('term_sent')} kill={c.get('kill_sent')} dur_ms={c.get('duration_ms')}"
                for c in workload_clients
            ),
            expected=[0] * args.processes,
            actual=[c.get("returncode") for c in workload_clients],
        )
        no_abort = not timed_out and aborted_reason is None
        add_check(
            "clients.no_timeout_or_abort",
            no_abort,
            detail=f"timed_out={timed_out} aborted_reason={aborted_reason} timeout_seconds={args.timeout}",
        )
        if not args.ci:
            emit(
                args,
                f"[live] clients exited: {sum(1 for c in workload_clients if c.get('returncode') == 0)}/{args.processes} rc=0, "
                f"wall {workload['wall_ms']} ms, writes ok={tracker.ok} failed={tracker.failed} unknown={tracker.unknown}",
            )

        analysis = {"workload": workload, "shards": shard_result}
        s.analyze_writes(analysis, tier_dir, cfg, model_info, checks)
        s.analyze_readers(analysis, tier_dir, cfg, model_info, checks)
        summary["writes"] = analysis.get("writes")
        summary["readers"] = analysis.get("readers")

        view.phase = "verifying"
        view.status_override = "clients exited; waiting for 3-node convergence before final SQL ledger checks ..."
        if not args.ci:
            draw_dashboard(terminal, view)
        final_ok, final_snaps, final_state, _ = s.wait_for_cluster_state(
            metrics_ports, CONVERGE_TIMEOUT_SECONDS, min_common_commit=post_create_commit, procs=node_entries, require_readyz=False
        )
        save_metric_snapshots(final_snaps, tier_dir, "metrics_final")
        summary["cluster"]["final"] = final_state
        view.metrics = final_snaps
        view.metrics_at_mono = time.monotonic()
        refresh_view(view, fetch_metrics=True, record_timeline=True)
        add_check(
            "cluster.final_converged",
            final_ok,
            detail=(
                f"leader_node={final_state.get('leader_node')} term={final_state.get('term')} "
                f"commit={final_state.get('common_commit_index')} applied={final_state.get('common_applied_index')} "
                f"min_commit={post_create_commit} reason={s.clip(final_state.get('reason', ''), 300)}"
            ),
            expected={"apply_lag": 0, "commit_equals_applied_across_nodes": True},
            actual={
                "commit": [node.get("commit_index") for node in final_state.get("nodes", [])],
                "applied": [node.get("last_applied") for node in final_state.get("nodes", [])],
                "apply_lag": [node.get("apply_lag") for node in final_state.get("nodes", [])],
            },
        )
        emit(
            args,
            f"[live] convergence: ok={final_ok} leader=node {final_state.get('leader_node')} term={final_state.get('term')} "
            f"commit=applied={final_state.get('common_commit_index')}; validating database (24 aggregates + full row set) ...",
        )
        view.status_override = "converged; validating database with real SQL: 24 aggregates + full ORDER BY event_id row set ..."
        if not args.ci:
            draw_dashboard(terminal, view)
        database = validate_database(tier_dir, raft_ports, model_info, node_entries, checks)
        summary["database"] = database
        if view is not None:
            view.status_override = "database checked; cleaning up nodes, ports, processes and temp data ..."
        # Cleanup inside the dashboard lifetime so the final frame can already include cleanup checks.
        emit(args, "[live] cleanup: stopping nodes, verifying ports, removing temp data ...")
        do_cleanup(record_cleanup_checks=True)
        summary["cluster"]["final"] = final_state
        passed = sum(1 for check in checks if check.get("ok"))
        total_checks = len(checks)
        overall_pass = bool(checks) and passed == total_checks and aborted_reason is None and fatal_error is None
        if view is not None:
            view.phase = "pass" if overall_pass else "fail"
            dtot = database.get("totals") or {}
            full_ok = bool((database.get("full_rows") or {}).get("matches_plan"))
            view.status_override = (
                f"FINAL CHECK {'PASS' if overall_pass else 'FAIL'}: {passed}/{total_checks} checks | "
                f"writes ok {tracker.ok}/{total} failed {tracker.failed} unknown {tracker.unknown}\n"
                f"DB: COUNT {dtot.get('count')} | SUM(amount) {dtot.get('net_amount')} | SUM(event_id) {dtot.get('event_id_sum')} | "
                f"SUM(order_id) {dtot.get('order_id_sum')}\n"
                f"DB full row set == plan: {full_ok} | reader COUNT non-decreasing: {tracker.count_non_decreasing()}"
            )
            refresh_view(view, fetch_metrics=False, record_timeline=True)
            _, full_plain = render_dashboard(view, color=False, width=96, max_rows=None)
            frame_path = tier_dir / "dashboard_frame.txt"
            if not args.ci:
                # Draw the final frame (includes cleanup result), hold it briefly for recordings, then leave.
                draw_dashboard(terminal, view)
            view.last_frame_plain = full_plain
            try:
                s.write_text(frame_path, full_plain)
                summary["dashboard_frame_path"] = str(frame_path)
            except Exception:
                pass
            if not args.ci:
                time.sleep(FINAL_FRAME_HOLD_SECONDS)
                terminal.leave()
                entered = False
            summary["timeline"]["samples"] = view.timeline_samples
    except KeyboardInterrupt:
        interrupted = True
        aborted_reason = "interrupted"
        if view is not None:
            view.phase = "aborted"
            view.status_override = "aborted by Ctrl-C/SIGTERM; cleaning up clients and cluster ..."
        if entered:
            terminal.leave()
            entered = False
        print("[live] interrupted: stopping clients and cluster, cleaning up ...", file=sys.stderr, flush=True)
    except Exception as exc:
        fatal_error = f"{type(exc).__name__}: {exc}"
        summary["fatal_error"] = fatal_error
        summary["traceback"] = traceback.format_exc()
        add_check("run.no_exception", False, detail=s.clip(f"{fatal_error} :: {traceback.format_exc()}", 500))
        if view is not None:
            view.phase = "fail"
            view.status_override = f"error: {s.clip(fatal_error, 140)}; cleaning up ..."
        if entered:
            terminal.leave()
            entered = False
        print(f"[live] error: {fatal_error}", file=sys.stderr, flush=True)
    finally:
        # Always restore the terminal first so cleanup messages and errors are visible.
        try:
            terminal.leave()
        except Exception:
            pass
        entered = False
        try:
            do_cleanup(record_cleanup_checks=True)
        except Exception as exc:  # do_cleanup already swallows most errors; keep finally safe
            summary["cleanup"]["error"] = f"{type(exc).__name__}: {exc}"
        if old_sigterm is not None:
            try:
                signal.signal(signal.SIGTERM, old_sigterm)
            except (ValueError, OSError):
                pass
        if view is not None:
            summary["timeline"]["samples"] = view.timeline_samples
            if ctx["tier_dir"] is not None and view.last_frame_plain:
                frame_path = ctx["tier_dir"] / "dashboard_frame.txt"
                try:
                    if not frame_path.exists():
                        s.write_text(frame_path, view.last_frame_plain)
                        summary["dashboard_frame_path"] = str(frame_path)
                except Exception:
                    pass

    finished_mono = time.monotonic()
    passed = sum(1 for check in checks if check.get("ok"))
    total_checks = len(checks)
    overall_pass = bool(checks) and passed == total_checks and aborted_reason is None and fatal_error is None
    summary["checks"] = checks
    summary["checks_passed"] = passed
    summary["checks_total"] = total_checks
    summary["failed_checks"] = [
        {"name": check.get("name"), "detail": check.get("detail", "")} for check in checks if not check.get("ok")
    ]
    summary["pass"] = bool(overall_pass)
    summary["status"] = "PASS" if overall_pass else "FAIL"
    summary["finished_at"] = now_iso()
    summary["duration_ms"] = round((finished_mono - started_mono) * 1000, 2)
    summary["aborted_reason"] = aborted_reason
    summary["timed_out"] = bool(timed_out)
    summary["fatal_error"] = fatal_error
    summary["cleanup"] = {"tier": ctx["tier_cleanup"], "temp_root": ctx["temp_cleanup"], "error": ctx["cleanup_error"]}
    summary["probe"] = probe.evidence() if probe is not None else summary.get("probe")
    s.write_json(run_dir / "live_summary.json", summary)
    try:
        s.write_text(run_dir / "live_report.md", build_report(summary))
    except Exception as exc:
        s.write_text(run_dir / "live_report.md", f"# live report generation error\n\n{type(exc).__name__}: {exc}\n")

    if args.ci:
        print(json.dumps(compact_summary(summary), ensure_ascii=True, separators=(",", ":")))
    else:
        print_human_summary(summary)

    if overall_pass:
        return 0
    if interrupted:
        return 130
    if overall_pass is False and not checks:
        return 1
    return 1


if __name__ == "__main__":
    sys.exit(main())
