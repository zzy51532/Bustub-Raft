#!/usr/bin/env python3
"""Phase 0/1 HttpServer I/O experiment harness (stdlib only).

The script spawns the isolated ``http-experiment-server`` process and measures it
from a separate client process:

* ``normal``: closed-loop raw HTTP/1.1 GET /healthz load at C in-flight requests
  (Connection: close, read to EOF). Every combination is N requests / 5 trials,
  with the Phase 0 measurement definitions unchanged.
* ``slow-probe``: hold slow client A after a partial request header, send probes
  while A is open, then close A and send recovery probes.
* ``slow-reader`` (Phase 1 E3, epoll only): hold M raw clients that asked for a
  large ``/blob`` response but never read it, send /healthz probes while they are
  still open, wait for the server write timeout, verify that the server cut the
  responses off and released the connections, then send recovery probes.

``--backend`` accepts ``auto``, ``blocking``, ``epoll`` or a comma-separated list
(e.g. ``blocking,epoll``). Multi-backend runs alternate the order per trial (odd
trials: requested order, even trials: reversed order); every backend x condition
x trial gets a fresh server process and its own warmup. Raw rows and trial
metadata carry the backend and the backend's execution position.

Outputs (new runs always include the backend in raw file names so that runs with
different backends can share an --outdir without overwriting each other):

* raw request rows: ``raw_<scenario>_<backend>[_C<C>]_t<trial>.csv``
* slow-reader per-connection rows: ``slow_readers_slow-reader_<backend>_t<trial>.csv``
* /proc samples: ``resource_samples_<scenario>_<backend>[_C<C>]_t<trial>.csv``
* server logs: ``server_<tag>[_attemptN]_{stdout,stderr}.log`` (tag contains backend)
* summaries: ``summary_<scenario>.json`` (all backends of this run, structured as
  ``by_backend``), ``summary_<scenario>_<backend>.json`` (one backend), and
  ``summary.json`` (combined view of all ``summary_<scenario>.json`` in --outdir).

The Phase 0 artifacts (raw file names without backend, ``summary_normal.json``
with ``normal.by_concurrency``) are NOT modified by this script and keep their
original schema; do not point a Phase 1 run at a Phase 0 artifact directory.

Examples:
  python3 scripts/linux/http_server_bench.py \
    --server build-linux/bin/http-experiment-server \
    --outdir artifacts/http-experiment/phase1_<ts> \
    --backend blocking,epoll --scenario normal --concurrency 1,4,16,64 \
    --trials 5 --requests 2000 --timeout 5.0

  python3 scripts/linux/http_server_bench.py \
    --server build-linux/bin/http-experiment-server \
    --outdir artifacts/http-experiment/phase1_<ts> \
    --backend blocking,epoll --scenario slow-probe --trials 5 --probes 10 --timeout 1.0

  python3 scripts/linux/http_server_bench.py \
    --server build-linux/bin/http-experiment-server \
    --outdir artifacts/http-experiment/phase1_<ts> \
    --scenario slow-reader --backend epoll --trials 3 \
    --slow-readers 16 --slow-reader-bytes 8388608 --max-output-bytes 16777216 \
    --write-timeout-ms 200 --probe-count 20 --timeout 5.0
"""

from __future__ import annotations

import argparse
import asyncio
import csv
import json
import math
import os
import platform
import re
import select
import signal
import socket
import statistics
import subprocess
import sys
import threading
import time
from collections import Counter
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Iterable, Optional

TOOL_NAME = "http_server_bench.py"
TOOL_VERSION = "phase1-2.0"
HOST = "127.0.0.1"
HEALTH_PATH = "/healthz"
BLOB_PATH = "/blob"
PARTIAL_REQUEST = b"GET /healthz HTTP/1.1\r\nHost:"
READY_PATTERN = re.compile(r"^READY (\d+) (\d+)\s*$", re.MULTILINE)
OPTIONS_PATTERN = re.compile(r"^OPTIONS\s+(.*?)\s*$", re.MULTILINE)
BACKEND_VALUES = ("auto", "blocking", "epoll")
SCENARIOS = ("normal", "slow-probe", "slow-reader")

# Scenario-specific defaults for shared flags (resolved once in parse_args).
DEFAULT_PROBES = {"normal": 10, "slow-probe": 10, "slow-reader": 20}
DEFAULT_HOLD_MS = {"normal": 300.0, "slow-probe": 300.0, "slow-reader": 100.0}
OPTIONS_WAIT_SECONDS = 1.0

# Checks that gate slow-reader "passed" and exit_ok. ``all_readers_closed_by_peer`` is
# recorded for every trial but is informational: the scenario's requirement allows a
# server to stop writing without immediately closing, in which case
# ``fds_returned_to_idle`` still has to hold for the trial to pass.
SLOW_READER_REQUIRED_CHECKS = (
    "server_alive",
    "all_readers_sent",
    "blob_responses_ok",
    "probes_ok_during_hold",
    "probes_ok_recovery",
    "all_readers_released_after_timeout",
    "all_readers_truncated",
    "fds_returned_to_idle",
    "threads_returned_to_idle",
)
SLOW_READER_INFO_CHECKS = ("all_readers_closed_by_peer",)

RAW_COLUMNS = [
    "trial",
    "backend",
    "order_index",
    "phase",
    "path",
    "concurrency",
    "seq",
    "ok",
    "error",
    "latency_ms",
    "status",
    "body_bytes",
    "error_detail",
]
RESOURCE_COLUMNS = [
    "timestamp_ms",
    "elapsed_ms",
    "phase",
    "threads",
    "rss_kb",
    "fd_count",
    "note",
]
READER_COLUMNS = [
    "trial",
    "backend",
    "reader_id",
    "opened",
    "request_sent",
    "so_rcvbuf_requested",
    "so_rcvbuf_actual",
    "request_sent_elapsed_ms",
    "check_started_after_send_ms",
    "closed_by_peer",
    "released_after_timeout",
    "stopped_writing",
    "still_open",
    "end_reason",
    "bytes_received",
    "body_bytes_received",
    "response_status",
    "response_content_length",
    "blob_body_complete",
    "truncated",
    "eof_observed_after_send_ms",
    "drain_duration_ms",
    "error",
]


class ServerStartError(RuntimeError):
    pass


class ServerDiedError(RuntimeError):
    pass


class TrialInfraError(RuntimeError):
    pass


# ---------------------------------------------------------------------------
# Small utilities
# ---------------------------------------------------------------------------


def utc_now_iso() -> str:
    return datetime.now(timezone.utc).isoformat(timespec="milliseconds").replace("+00:00", "Z")


def build_request(path: str) -> bytes:
    return f"GET {path} HTTP/1.1\r\nHost: {HOST}\r\nConnection: close\r\n\r\n".encode("ascii")


def nearest_rank(sorted_values: list[float], percentile: float) -> float:
    """Nearest-rank percentile; sorted_values must be non-empty and sorted."""
    rank = max(1, math.ceil(percentile / 100.0 * len(sorted_values)))
    return sorted_values[min(rank, len(sorted_values)) - 1]


def percentile_stats(values: Iterable[float]) -> dict[str, Any]:
    ordered = sorted(float(value) for value in values)
    if not ordered:
        return {
            "count": 0,
            "min": None,
            "p50": None,
            "p95": None,
            "p99": None,
            "max": None,
            "mean": None,
        }
    return {
        "count": len(ordered),
        "min": round(ordered[0], 6),
        "p50": round(nearest_rank(ordered, 50), 6),
        "p95": round(nearest_rank(ordered, 95), 6),
        "p99": round(nearest_rank(ordered, 99), 6),
        "max": round(ordered[-1], 6),
        "mean": round(statistics.fmean(ordered), 6),
    }


def median_range(values: Iterable[Optional[float]]) -> dict[str, Any]:
    clean = [float(value) for value in values if value is not None]
    if not clean:
        return {"median": None, "min": None, "max": None, "n": 0, "values": []}
    return {
        "median": round(statistics.median(clean), 6),
        "min": round(min(clean), 6),
        "max": round(max(clean), 6),
        "n": len(clean),
        "values": [round(value, 6) for value in clean],
    }


def fmt_num(value: Optional[float], digits: int = 3) -> str:
    if value is None:
        return "n/a"
    if isinstance(value, int):
        return str(value)
    return f"{value:.{digits}f}"


def fmt_pct(value: Optional[float]) -> str:
    if value is None:
        return "n/a"
    return f"{value * 100.0:.3f}%"


def pick_free_loopback_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
        probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        probe.bind((HOST, 0))
        return int(probe.getsockname()[1])


def parse_concurrency_list(text: str) -> list[int]:
    values: list[int] = []
    for part in text.split(","):
        part = part.strip()
        if not part:
            continue
        value = int(part)
        if value <= 0:
            raise ValueError(f"concurrency must be a positive integer, got {value}")
        if value not in values:
            values.append(value)
    if not values:
        raise ValueError("concurrency list is empty")
    return values


def parse_backend_list(text: str) -> list[str]:
    """Parse ``auto|blocking|epoll`` or a comma-separated list; keep first-seen order."""
    values: list[str] = []
    for part in text.split(","):
        token = part.strip()
        if not token:
            raise ValueError(f"empty backend entry in {text!r}")
        if token not in BACKEND_VALUES:
            raise ValueError(
                f"unknown backend {token!r}; expected one of {', '.join(BACKEND_VALUES)}"
            )
        if token not in values:
            values.append(token)
    if not values:
        raise ValueError("backend list is empty")
    return values


def ordered_backends_for_trial(backends: list[str], trial: int) -> list[str]:
    """Balanced A/B order: odd trials use the requested order, even trials its reverse.

    With two backends this is exactly AB / BA / AB / BA ... per trial number.
    """
    if len(backends) <= 1:
        return list(backends)
    return list(backends) if trial % 2 == 1 else list(reversed(backends))


def build_order_schedule(
    backends: list[str], trials: int, concurrency_levels: Optional[list[int]] = None
) -> list[dict[str, Any]]:
    schedule: list[dict[str, Any]] = []
    if concurrency_levels is None:
        for trial in range(1, trials + 1):
            schedule.append({"trial": trial, "order": ordered_backends_for_trial(backends, trial)})
    else:
        for concurrency in concurrency_levels:
            for trial in range(1, trials + 1):
                schedule.append({
                    "concurrency": concurrency,
                    "trial": trial,
                    "order": ordered_backends_for_trial(backends, trial),
                })
    return schedule


def expected_blob_wire_bytes(blob_bytes: int) -> int:
    """Exact wire size the experiment server produces for GET /blob (200 OK)."""
    header = (
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/plain; version=0.0.4\r\n"
        f"Content-Length: {blob_bytes}\r\n"
        "Connection: close\r\n\r\n"
    ).encode("ascii")
    return len(header) + blob_bytes


def parse_http_prefix(data: bytes) -> tuple[Optional[int], Optional[int], int, bool]:
    """Best-effort parse of a possibly truncated response.

    Returns ``(status, content_length, body_bytes_received, headers_complete)``.
    """
    header_end = data.find(b"\r\n\r\n")
    if header_end < 0:
        return None, None, 0, False
    lines = data[:header_end].split(b"\r\n")
    status: Optional[int] = None
    status_parts = lines[0].split(b" ", 2)
    if len(status_parts) >= 2 and len(status_parts[1]) == 3 and status_parts[1].isdigit():
        status = int(status_parts[1])
    headers: dict[bytes, bytes] = {}
    for line in lines[1:]:
        if b":" in line:
            name, value = line.split(b":", 1)
            headers.setdefault(name.strip().lower(), value.strip())
    content_length: Optional[int] = None
    raw_length = headers.get(b"content-length")
    if raw_length is not None and raw_length.isdigit():
        content_length = int(raw_length)
    body_bytes = len(data) - (header_end + 4)
    return status, content_length, body_bytes, True


def tail_text(path: Optional[Path], limit: int = 2000) -> str:
    if path is None:
        return ""
    try:
        text = path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return ""
    return text[-limit:].strip()


def detect_phase0_artifacts(outdir: Path) -> Optional[str]:
    """Describe existing Phase 0 output in ``outdir`` (None when the directory is safe).

    Phase 0 files have no backend in their names (e.g. raw_normal_C1_t1.csv) and
    summary_normal.json uses normal.by_concurrency. Phase 1 runs use new names, so they
    refuse to write into an old artifact directory rather than overwrite its generic
    summary_normal.json / summary.json.
    """
    summary_path = outdir / "summary_normal.json"
    if summary_path.is_file():
        try:
            data = json.loads(summary_path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError):
            data = None
        if isinstance(data, dict):
            normal = data.get("normal")
            if isinstance(normal, dict) and "by_concurrency" in normal and "backends" not in data:
                return "summary_normal.json (Phase 0 by_concurrency schema)"
    patterns = (
        "raw_normal_C*_t*.csv",
        "raw_slow-probe_t*.csv",
        "resource_samples_normal_C*_t*.csv",
        "resource_samples_slow-probe_t*.csv",
    )
    for pattern in patterns:
        match = next(outdir.glob(pattern), None)
        if match is not None:
            return f"legacy file {match.name}"
    return None


# ---------------------------------------------------------------------------
# Raw HTTP client (asyncio, one connection per request, Connection: close)
# ---------------------------------------------------------------------------


def make_outcome(
    ok: bool,
    error: str = "",
    error_detail: str = "",
    latency_ms: float = 0.0,
    status: Optional[int] = None,
    body_bytes: Optional[int] = None,
    response_bytes: Optional[int] = None,
) -> dict[str, Any]:
    return {
        "ok": ok,
        "error": error,
        "error_detail": error_detail,
        "latency_ms": latency_ms,
        "status": status,
        "body_bytes": body_bytes,
        "response_bytes": response_bytes,
    }


def classify_response(raw: bytes, latency_ms: float) -> dict[str, Any]:
    header_end = raw.find(b"\r\n\r\n")
    if header_end < 0:
        if not raw:
            return make_outcome(False, "empty_response", "connection closed before any response bytes",
                                latency_ms, response_bytes=0)
        preview = raw[:120].decode("latin-1", errors="replace")
        return make_outcome(False, "incomplete_response", f"connection closed before end of headers: {preview!r}",
                            latency_ms, response_bytes=len(raw))

    header_lines = raw[:header_end].split(b"\r\n")
    status_parts = header_lines[0].split(b" ", 2)
    if (
        len(status_parts) < 2
        or status_parts[0] != b"HTTP/1.1"
        or len(status_parts[1]) != 3
        or not status_parts[1].isdigit()
    ):
        preview = header_lines[0][:120].decode("latin-1", errors="replace")
        return make_outcome(False, "malformed_status_line", f"unexpected status line: {preview!r}",
                            latency_ms, response_bytes=len(raw))
    status = int(status_parts[1])

    headers: dict[bytes, bytes] = {}
    for line in header_lines[1:]:
        if b":" not in line:
            preview = line[:120].decode("latin-1", errors="replace")
            return make_outcome(False, "malformed_header", f"header without colon: {preview!r}",
                                latency_ms, status=status, response_bytes=len(raw))
        name, value = line.split(b":", 1)
        headers.setdefault(name.strip().lower(), value.strip())

    body = raw[header_end + 4:]
    if b"content-length" in headers:
        try:
            expected = int(headers[b"content-length"])
        except ValueError:
            preview = headers[b"content-length"][:80].decode("latin-1", errors="replace")
            return make_outcome(False, "malformed_content_length", f"Content-Length={preview!r}",
                                latency_ms, status=status, body_bytes=len(body), response_bytes=len(raw))
        if expected < 0 or expected != len(body):
            return make_outcome(
                False,
                "content_length_mismatch",
                f"Content-Length={expected}, body_bytes={len(body)}",
                latency_ms,
                status=status,
                body_bytes=len(body),
                response_bytes=len(raw),
            )

    return make_outcome(True, latency_ms=latency_ms, status=status, body_bytes=len(body),
                        response_bytes=len(raw))


async def do_http_get(port: int, path: str, timeout: float) -> dict[str, Any]:
    """One GET on a fresh connection; latency is send-done -> EOF (or failure)."""
    request = build_request(path)
    started = time.perf_counter()
    sent_at: Optional[float] = None
    writer: Optional[asyncio.StreamWriter] = None
    data = bytearray()

    async def exchange() -> None:
        nonlocal writer, sent_at
        reader, writer = await asyncio.open_connection(HOST, port)
        writer.write(request)
        await writer.drain()
        sent_at = time.perf_counter()
        while True:
            chunk = await reader.read(65536)
            if not chunk:
                break
            data.extend(chunk)

    try:
        await asyncio.wait_for(exchange(), timeout=timeout)
    except TimeoutError:
        ended = time.perf_counter()
        reference = sent_at if sent_at is not None else started
        if sent_at is not None:
            detail = f"no complete response within {timeout:.3f}s after request was sent"
        else:
            detail = f"connect/send did not finish within {timeout:.3f}s"
        return make_outcome(False, "timeout", detail, (ended - reference) * 1000.0,
                            response_bytes=len(data))
    except ConnectionRefusedError as exc:
        ended = time.perf_counter()
        reference = sent_at if sent_at is not None else started
        return make_outcome(False, "connection_refused", str(exc), (ended - reference) * 1000.0,
                            response_bytes=len(data))
    except ConnectionResetError as exc:
        ended = time.perf_counter()
        reference = sent_at if sent_at is not None else started
        return make_outcome(False, "connection_reset", str(exc), (ended - reference) * 1000.0,
                            response_bytes=len(data))
    except asyncio.IncompleteReadError as exc:
        ended = time.perf_counter()
        reference = sent_at if sent_at is not None else started
        return make_outcome(False, "incomplete_read", str(exc), (ended - reference) * 1000.0,
                            response_bytes=len(data))
    except OSError as exc:
        ended = time.perf_counter()
        reference = sent_at if sent_at is not None else started
        return make_outcome(False, "os_error", f"{type(exc).__name__}: {exc}",
                            (ended - reference) * 1000.0, response_bytes=len(data))
    except Exception as exc:  # defensive: keep one bad request from killing the trial
        ended = time.perf_counter()
        reference = sent_at if sent_at is not None else started
        return make_outcome(False, "unexpected_error", f"{type(exc).__name__}: {exc}",
                            (ended - reference) * 1000.0, response_bytes=len(data))
    finally:
        if writer is not None:
            try:
                writer.close()
            except Exception:
                pass

    ended = time.perf_counter()
    reference = sent_at if sent_at is not None else started
    return classify_response(bytes(data), (ended - reference) * 1000.0)


async def run_sequential_probes(port: int, count: int, timeout: float) -> list[dict[str, Any]]:
    outcomes: list[dict[str, Any]] = []
    for _ in range(count):
        outcomes.append(await do_http_get(port, HEALTH_PATH, timeout))
    return outcomes


async def run_normal_load(
    port: int, concurrency: int, total_requests: int, timeout: float
) -> tuple[list[dict[str, Any]], float]:
    """Closed-loop load: at most C in-flight requests, exactly total_requests GETs."""
    semaphore = asyncio.Semaphore(concurrency)
    outcomes: list[Optional[dict[str, Any]]] = [None] * total_requests

    async def one(seq: int) -> None:
        async with semaphore:
            outcomes[seq] = await do_http_get(port, HEALTH_PATH, timeout)

    tasks = [asyncio.create_task(one(seq)) for seq in range(total_requests)]
    wall_start = time.perf_counter()
    await asyncio.gather(*tasks)
    wall_end = time.perf_counter()
    return [outcome for outcome in outcomes if outcome is not None], wall_end - wall_start


# ---------------------------------------------------------------------------
# Outcome / raw CSV summaries
# ---------------------------------------------------------------------------


def summarize_outcomes(outcomes: list[dict[str, Any]]) -> dict[str, Any]:
    total = len(outcomes)
    successes = [outcome for outcome in outcomes if outcome["ok"]]
    failures = [outcome for outcome in outcomes if not outcome["ok"]]
    error_counts = Counter((outcome.get("error") or "unknown_error") for outcome in failures)
    status_counts = Counter(
        str(outcome["status"]) for outcome in outcomes if outcome.get("status") is not None
    )
    return {
        "total": total,
        "ok": len(successes),
        "failed": len(failures),
        "timeouts": error_counts.get("timeout", 0),
        "success_rate": round(len(successes) / total, 6) if total else None,
        "error_counts": dict(error_counts),
        "status_counts": dict(status_counts),
        "latency_ms_success": percentile_stats(outcome["latency_ms"] for outcome in successes),
        "latency_ms_all": percentile_stats(outcome["latency_ms"] for outcome in outcomes),
    }


def summarize_raw_rows(rows: list[dict[str, str]]) -> dict[str, Any]:
    total = len(rows)
    successes = [row for row in rows if row.get("ok") == "1"]
    failures = [row for row in rows if row.get("ok") != "1"]
    error_counts = Counter((row.get("error") or "unknown_error") for row in failures)
    status_counts = Counter(row["status"] for row in rows if row.get("status") not in ("", None))
    ok_latencies = [float(row["latency_ms"]) for row in successes if row.get("latency_ms") not in ("", None)]
    all_latencies = [float(row["latency_ms"]) for row in rows if row.get("latency_ms") not in ("", None)]
    return {
        "total": total,
        "ok": len(successes),
        "failed": len(failures),
        "timeouts": error_counts.get("timeout", 0),
        "success_rate": round(len(successes) / total, 6) if total else None,
        "error_counts": dict(error_counts),
        "status_counts": dict(status_counts),
        "latency_ms_success": percentile_stats(ok_latencies),
        "latency_ms_all": percentile_stats(all_latencies),
    }


def make_raw_row(
    trial: int,
    backend: str,
    order_index: int,
    phase: str,
    path: str,
    concurrency: int,
    seq: int,
    outcome: dict[str, Any],
) -> dict[str, Any]:
    status = outcome.get("status")
    body_bytes = outcome.get("body_bytes")
    return {
        "trial": trial,
        "backend": backend,
        "order_index": order_index,
        "phase": phase,
        "path": path,
        "concurrency": concurrency,
        "seq": seq,
        "ok": 1 if outcome.get("ok") else 0,
        "error": outcome.get("error") or "",
        "latency_ms": f"{float(outcome.get('latency_ms', 0.0)):.3f}",
        "status": "" if status is None else status,
        "body_bytes": "" if body_bytes is None else body_bytes,
        "error_detail": (outcome.get("error_detail") or "").replace("\r", " ").replace("\n", " "),
    }


def reader_record_to_csv_row(record: dict[str, Any]) -> dict[str, Any]:
    row: dict[str, Any] = {}
    for column in READER_COLUMNS:
        value = record.get(column)
        if isinstance(value, bool):
            row[column] = 1 if value else 0
        elif value is None:
            row[column] = ""
        else:
            row[column] = value
    return row


def write_reader_csv(path: Path, records: Iterable[dict[str, Any]]) -> None:
    with path.open("w", newline="", encoding="utf-8") as handle:
        writer = csv.DictWriter(handle, fieldnames=READER_COLUMNS)
        writer.writeheader()
        for record in records:
            writer.writerow(reader_record_to_csv_row(record))
        handle.flush()


def write_raw_csv(path: Path, rows: Iterable[dict[str, Any]]) -> None:
    with path.open("w", newline="", encoding="utf-8") as handle:
        writer = csv.DictWriter(handle, fieldnames=RAW_COLUMNS)
        writer.writeheader()
        for row in rows:
            writer.writerow(row)
        handle.flush()


def append_raw_rows(path: Path, rows: Iterable[dict[str, Any]]) -> None:
    with path.open("a", newline="", encoding="utf-8") as handle:
        writer = csv.DictWriter(handle, fieldnames=RAW_COLUMNS)
        for row in rows:
            writer.writerow(row)
        handle.flush()


def read_raw_rows(path: Path) -> list[dict[str, str]]:
    with path.open("r", newline="", encoding="utf-8") as handle:
        return list(csv.DictReader(handle))


# ---------------------------------------------------------------------------
# Server process lifecycle
# ---------------------------------------------------------------------------


def signal_process_tree(proc: subprocess.Popen, sig: int) -> None:
    """Send ``sig`` to the server's own process group when it leads one, else to proc.

    ExperimentServer launches the server with start_new_session=True, so the server is a
    session/process-group leader and any children it spawns die with it. The getpgid()
    guard makes sure a process that is not a group leader (e.g. started by a test double
    without start_new_session) is never signalled through the harness's own group.
    """
    if os.name == "posix":
        try:
            pgid = os.getpgid(proc.pid)
        except (ProcessLookupError, PermissionError, OSError):
            pgid = None
        if pgid == proc.pid:
            try:
                os.killpg(pgid, sig)
                return
            except ProcessLookupError:
                return
            except OSError:
                pass
    try:
        if sig == getattr(signal, "SIGKILL", None):
            proc.kill()
        else:
            proc.terminate()
    except ProcessLookupError:
        pass


def terminate_process(proc: Optional[subprocess.Popen], grace: float = 3.0) -> Optional[int]:
    if proc is None:
        return None
    if proc.poll() is not None:
        return proc.returncode
    signal_process_tree(proc, signal.SIGTERM)
    try:
        proc.wait(timeout=grace)
    except subprocess.TimeoutExpired:
        signal_process_tree(proc, getattr(signal, "SIGKILL", signal.SIGTERM))
        try:
            proc.wait(timeout=grace)
        except subprocess.TimeoutExpired:
            return None
    return proc.returncode


class ExperimentServer:
    """Owns one experiment-server process; retries fresh ports up to 5 times."""

    def __init__(
        self,
        server_path: Path,
        outdir: Path,
        tag: str,
        start_timeout: float,
        backend: str = "auto",
        extra_args: Optional[list[str]] = None,
    ):
        self.server_path = server_path
        self.outdir = outdir
        self.tag = tag
        self.start_timeout = start_timeout
        self.backend = backend
        self.extra_args = list(extra_args or [])
        self.proc: Optional[subprocess.Popen] = None
        self.port: Optional[int] = None
        self.attempts: list[dict[str, Any]] = []
        self.stdout_path: Optional[Path] = None
        self.stderr_path: Optional[Path] = None
        self.options_line: Optional[str] = None
        self.options: dict[str, str] = {}

    def command_for_port(self, port: int) -> list[str]:
        return [
            str(self.server_path),
            "--port",
            str(port),
            "--backend",
            self.backend,
            *self.extra_args,
        ]

    def log_paths(self) -> dict[str, Optional[str]]:
        return {
            "stdout_log": self.stdout_path.name if self.stdout_path is not None else None,
            "stderr_log": self.stderr_path.name if self.stderr_path is not None else None,
        }

    def read_stdout(self) -> str:
        if self.stdout_path is None:
            return ""
        try:
            return self.stdout_path.read_text(encoding="utf-8", errors="replace")
        except OSError:
            return ""

    def wait_for_options(self, timeout: float = OPTIONS_WAIT_SECONDS) -> dict[str, str]:
        """Read the optional second stdout line ``OPTIONS k=v ...`` (bounded wait)."""
        deadline = time.monotonic() + timeout
        while True:
            match = OPTIONS_PATTERN.search(self.read_stdout())
            if match:
                self.options_line = f"OPTIONS {match.group(1)}"
                options: dict[str, str] = {}
                for token in match.group(1).split():
                    if "=" in token:
                        key, value = token.split("=", 1)
                        options[key] = value
                self.options = options
                return options
            returncode = self.proc.poll() if self.proc is not None else None
            if returncode is not None or time.monotonic() >= deadline:
                return {}
            time.sleep(0.01)

    def start(self) -> None:
        last_error = "unknown error"
        for attempt in range(1, 6):
            port = pick_free_loopback_port()
            suffix = "" if attempt == 1 else f"_attempt{attempt}"
            stdout_path = self.outdir / f"server_{self.tag}{suffix}_stdout.log"
            stderr_path = self.outdir / f"server_{self.tag}{suffix}_stderr.log"
            self.stdout_path = stdout_path
            self.stderr_path = stderr_path
            command = self.command_for_port(port)
            try:
                with stdout_path.open("wb") as stdout_handle, stderr_path.open("wb") as stderr_handle:
                    proc = subprocess.Popen(
                        command,
                        stdin=subprocess.DEVNULL,
                        stdout=stdout_handle,
                        stderr=stderr_handle,
                        start_new_session=(os.name == "posix"),
                    )
            except OSError as exc:
                last_error = f"could not launch server: {exc}"
                self.attempts.append({
                    "attempt": attempt,
                    "port": port,
                    "command": command,
                    "error": last_error,
                    "exit_code": None,
                    "stdout_log": stdout_path.name,
                    "stderr_log": stderr_path.name,
                })
                time.sleep(0.05)
                continue

            deadline = time.monotonic() + self.start_timeout
            failure: Optional[str] = None
            while time.monotonic() < deadline:
                try:
                    stdout_text = stdout_path.read_text(encoding="utf-8", errors="replace")
                except OSError:
                    stdout_text = ""
                matches = list(READY_PATTERN.finditer(stdout_text))
                if matches:
                    match = matches[-1]
                    reported_port = int(match.group(1))
                    reported_pid = int(match.group(2))
                    if reported_port != port:
                        failure = f"server reported port {reported_port}, expected {port}"
                    elif reported_pid != proc.pid:
                        failure = f"server reported pid {reported_pid}, expected {proc.pid}"
                    else:
                        rc = proc.poll()
                        if rc is not None:
                            failure = f"server exited with code {rc} right after READY"
                        else:
                            self.proc = proc
                            self.port = port
                            self.wait_for_options()
                            return
                    break
                rc = proc.poll()
                if rc is not None:
                    failure = (
                        f"server exited with code {rc} before READY; "
                        f"stderr tail: {tail_text(stderr_path)!r}"
                    )
                    break
                time.sleep(0.02)
            if failure is None:
                failure = f"timed out after {self.start_timeout:.2f}s waiting for READY"
            exit_code = terminate_process(proc)
            self.attempts.append({
                "attempt": attempt,
                "port": port,
                "command": command,
                "error": failure,
                "exit_code": exit_code,
                "stdout_log": stdout_path.name,
                "stderr_log": stderr_path.name,
            })
            self.proc = None
            self.port = None
            last_error = failure
            time.sleep(0.05)
        raise ServerStartError(f"server failed to become READY after 5 attempts: {last_error}")

    def check_alive(self, stage: str) -> None:
        if self.proc is None:
            raise ServerDiedError(f"server was not started ({stage})")
        returncode = self.proc.poll()
        if returncode is not None:
            raise ServerDiedError(
                f"server exited unexpectedly {stage} with exit code {returncode}; "
                f"stderr tail: {tail_text(self.stderr_path)!r}"
            )


# ---------------------------------------------------------------------------
# /proc resource sampling
# ---------------------------------------------------------------------------


def read_proc_metrics(pid: int) -> Optional[dict[str, int]]:
    try:
        with open(f"/proc/{pid}/status", "r", encoding="utf-8", errors="replace") as handle:
            status_text = handle.read()
    except (FileNotFoundError, ProcessLookupError, PermissionError, OSError):
        return None

    threads: Optional[int] = None
    rss_kb: Optional[int] = None
    for line in status_text.splitlines():
        if line.startswith("Threads:"):
            parts = line.split()
            if len(parts) >= 2:
                threads = int(parts[1])
        elif line.startswith("VmRSS:"):
            parts = line.split()
            if len(parts) >= 2:
                rss_kb = int(parts[1])
    if threads is None or rss_kb is None:
        return None

    fd_count: Optional[int] = None
    for attempt in range(2):
        try:
            fd_count = len(os.listdir(f"/proc/{pid}/fd"))
            break
        except FileNotFoundError:
            if attempt == 1:
                return None
            time.sleep(0.001)
        except (ProcessLookupError, PermissionError, NotADirectoryError, OSError):
            return None
    if fd_count is None:
        return None
    return {"threads": threads, "rss_kb": rss_kb, "fd_count": fd_count}


class ResourceSampler:
    def __init__(self, pid: int, csv_path: Path, interval_s: float):
        self.pid = pid
        self.csv_path = csv_path
        self.interval_s = interval_s
        self._lock = threading.Lock()
        self._phase = "idle"
        self._note = ""
        self._rows: list[dict[str, Any]] = []
        self._stop_event = threading.Event()
        self._thread: Optional[threading.Thread] = None
        self._handle = None
        self._writer: Optional[csv.DictWriter] = None
        self._t0 = time.monotonic()

    def start(self) -> None:
        self.csv_path.parent.mkdir(parents=True, exist_ok=True)
        self._handle = self.csv_path.open("w", newline="", encoding="utf-8")
        self._writer = csv.DictWriter(self._handle, fieldnames=RESOURCE_COLUMNS)
        self._writer.writeheader()
        self._handle.flush()
        self._thread = threading.Thread(
            target=self._run, name=f"resource-sampler-{self.pid}", daemon=True
        )
        self._thread.start()

    def set_phase(self, phase: str, note: str = "") -> None:
        with self._lock:
            self._phase = phase
            self._note = note
        self.sample_now(note=note)

    def sample_now(self, note: Optional[str] = None) -> None:
        with self._lock:
            phase = self._phase
            current_note = self._note if note is None else note
        metrics = read_proc_metrics(self.pid)
        if metrics is None:
            return
        now_wall = time.time()
        now_mono = time.monotonic()
        row = {
            "timestamp_ms": round(now_wall * 1000.0, 3),
            "elapsed_ms": round((now_mono - self._t0) * 1000.0, 3),
            "phase": phase,
            "threads": metrics["threads"],
            "rss_kb": metrics["rss_kb"],
            "fd_count": metrics["fd_count"],
            "note": current_note,
        }
        with self._lock:
            self._rows.append(row)
            if self._writer is not None and self._handle is not None:
                self._writer.writerow(row)
                self._handle.flush()

    def _run(self) -> None:
        while not self._stop_event.wait(self.interval_s):
            self.sample_now(note="periodic")

    def stop(self) -> None:
        self._stop_event.set()
        if self._thread is not None:
            self._thread.join(timeout=5.0)
        with self._lock:
            if self._handle is not None:
                try:
                    self._handle.flush()
                    self._handle.close()
                except OSError:
                    pass
                self._handle = None
                self._writer = None

    def rows(self) -> list[dict[str, Any]]:
        with self._lock:
            return [dict(row) for row in self._rows]


def summarize_resources(rows: list[dict[str, Any]]) -> dict[str, Any]:
    result: dict[str, Any] = {}
    for phase in ("idle", "during", "after"):
        selected = [row for row in rows if row["phase"] == phase]
        if not selected:
            result[phase] = {
                "samples": 0,
                "threads_last": None,
                "rss_kb_last": None,
                "fd_count_last": None,
                "threads_max": None,
                "rss_kb_max": None,
                "fd_count_max": None,
            }
            continue
        last = selected[-1]
        result[phase] = {
            "samples": len(selected),
            "first_elapsed_ms": selected[0]["elapsed_ms"],
            "last_elapsed_ms": last["elapsed_ms"],
            "threads_last": last["threads"],
            "rss_kb_last": last["rss_kb"],
            "fd_count_last": last["fd_count"],
            "threads_max": max(row["threads"] for row in selected),
            "rss_kb_max": max(row["rss_kb"] for row in selected),
            "fd_count_max": max(row["fd_count"] for row in selected),
        }
    if rows:
        result["peak"] = {
            "threads_max": max(row["threads"] for row in rows),
            "rss_kb_max": max(row["rss_kb"] for row in rows),
            "fd_count_max": max(row["fd_count"] for row in rows),
        }
    else:
        result["peak"] = {"threads_max": None, "rss_kb_max": None, "fd_count_max": None}
    return result


def resource_summary_across_trials(trials: list[dict[str, Any]]) -> dict[str, Any]:
    sections = {
        "idle": {"threads": "threads_last", "rss_kb": "rss_kb_last", "fd_count": "fd_count_last"},
        "during": {"threads": "threads_max", "rss_kb": "rss_kb_max", "fd_count": "fd_count_max"},
        "after": {"threads": "threads_last", "rss_kb": "rss_kb_last", "fd_count": "fd_count_last"},
        "peak": {"threads": "threads_max", "rss_kb": "rss_kb_max", "fd_count": "fd_count_max"},
    }
    output: dict[str, Any] = {}
    for section, fields in sections.items():
        output[section] = {}
        for label, field in fields.items():
            values = []
            for trial in trials:
                resources = trial.get("resources") or {}
                section_values = resources.get(section) or {}
                value = section_values.get(field)
                if value is not None:
                    values.append(value)
            output[section][label] = median_range(values)
    return output


# ---------------------------------------------------------------------------
# Trials
# ---------------------------------------------------------------------------


def run_normal_trial(
    args: argparse.Namespace,
    server_path: Path,
    outdir: Path,
    concurrency: int,
    trial: int,
    backend: str,
    order_index: int,
    trial_backend_order: list[str],
) -> dict[str, Any]:
    tag = f"normal_{backend}_C{concurrency}_t{trial}"
    raw_name = f"raw_normal_{backend}_C{concurrency}_t{trial}.csv"
    resource_name = f"resource_samples_normal_{backend}_C{concurrency}_t{trial}.csv"
    raw_path = outdir / raw_name
    resource_path = outdir / resource_name
    write_raw_csv(raw_path, [])

    server = ExperimentServer(server_path, outdir, tag, args.server_start_timeout, backend=backend)
    result: dict[str, Any] = {
        "trial": trial,
        "backend": backend,
        "order_index": order_index,
        "trial_backend_order": list(trial_backend_order),
        "concurrency": concurrency,
        "tag": tag,
        "valid": False,
        "error": None,
        "raw_csv": raw_name,
        "resource_csv": resource_name,
        "port": None,
        "server_pid": None,
        "server_logs": None,
        "start_attempts": [],
        "server_options": None,
        "server_options_line": None,
    }
    sampler: Optional[ResourceSampler] = None
    warmup_summary: Optional[dict[str, Any]] = None
    try:
        server.start()
        result["port"] = server.port
        result["server_pid"] = server.proc.pid if server.proc is not None else None
        result["server_logs"] = server.log_paths()
        result["start_attempts"] = list(server.attempts)
        result["server_options"] = dict(server.options)
        result["server_options_line"] = server.options_line

        sampler = ResourceSampler(server.proc.pid, resource_path, args.sample_interval_ms / 1000.0)
        sampler.start()
        sampler.set_phase("idle")
        time.sleep(args.idle_settle_ms / 1000.0)
        sampler.sample_now(note="idle_end")

        server.check_alive("before warmup")
        sampler.set_phase("during", note="warmup+load")
        warmup_started = time.perf_counter()
        warmup_outcomes = asyncio.run(run_sequential_probes(server.port, args.warmup, args.timeout))
        warmup_wall = time.perf_counter() - warmup_started
        warmup_summary = summarize_outcomes(warmup_outcomes)
        warmup_summary["wall_seconds"] = round(warmup_wall, 6)
        server.check_alive("after warmup")
        if args.warmup > 0 and warmup_summary["ok"] == 0:
            raise TrialInfraError(
                f"all {args.warmup} warmup requests failed "
                f"(errors={warmup_summary['error_counts']}); aborting trial"
            )

        outcomes, wall_seconds = asyncio.run(
            run_normal_load(server.port, concurrency, args.requests, args.timeout)
        )
        stats = summarize_outcomes(outcomes)
        write_raw_csv(
            raw_path,
            (
                make_raw_row(trial, backend, order_index, "load", HEALTH_PATH, concurrency, seq, outcome)
                for seq, outcome in enumerate(outcomes)
            ),
        )
        latency_success = stats["latency_ms_success"]
        result.update({
            "requests": stats["total"],
            "ok": stats["ok"],
            "failed": stats["failed"],
            "timeouts": stats["timeouts"],
            "success_rate": stats["success_rate"],
            "error_counts": stats["error_counts"],
            "status_counts": stats["status_counts"],
            "wall_seconds": round(wall_seconds, 6),
            "throughput_rps": round(stats["ok"] / wall_seconds, 6) if wall_seconds > 0 else None,
            "p50_ms": latency_success["p50"],
            "p95_ms": latency_success["p95"],
            "p99_ms": latency_success["p99"],
            "latency_ms_success": latency_success,
            "latency_ms_all": stats["latency_ms_all"],
            "warmup": warmup_summary,
        })
        server.check_alive("after normal load")

        sampler.set_phase("after")
        time.sleep(args.after_settle_ms / 1000.0)
        sampler.sample_now(note="after_end")
        result["valid"] = True
    except (ServerStartError, ServerDiedError, TrialInfraError) as exc:
        result["valid"] = False
        result["error"] = f"{type(exc).__name__}: {exc}"
    except Exception as exc:  # keep the suite alive and record the harness failure
        result["valid"] = False
        result["error"] = f"Unhandled {type(exc).__name__}: {exc}"
    finally:
        if warmup_summary is not None and "warmup" not in result:
            result["warmup"] = warmup_summary
        if sampler is not None:
            try:
                sampler.stop()
            except Exception as exc:
                result["sampler_error"] = f"{type(exc).__name__}: {exc}"
            rows = sampler.rows()
            result["resources"] = summarize_resources(rows)
            result["resource_samples"] = len(rows)
        exit_code = terminate_process(server.proc)
        result["server_exit"] = {
            "returncode": exit_code,
            "exited": exit_code is not None,
            **server.log_paths(),
            "start_attempts": list(server.attempts),
        }
        if exit_code is None and result["valid"]:
            result["valid"] = False
            result["error"] = "server process did not exit after terminate/kill"
        if result.get("port") is None:
            result["port"] = server.port
        if result.get("server_pid") is None and server.proc is not None:
            result["server_pid"] = server.proc.pid
        if not result["valid"] and not result.get("error"):
            result["error"] = "trial marked invalid without a recorded error"
    return result


def run_slow_probe_trial(
    args: argparse.Namespace,
    server_path: Path,
    outdir: Path,
    trial: int,
    backend: str,
    order_index: int,
    trial_backend_order: list[str],
) -> dict[str, Any]:
    tag = f"slow-probe_{backend}_t{trial}"
    raw_name = f"raw_slow-probe_{backend}_t{trial}.csv"
    resource_name = f"resource_samples_slow-probe_{backend}_t{trial}.csv"
    raw_path = outdir / raw_name
    resource_path = outdir / resource_name
    write_raw_csv(raw_path, [])

    server = ExperimentServer(server_path, outdir, tag, args.server_start_timeout, backend=backend)
    result: dict[str, Any] = {
        "trial": trial,
        "backend": backend,
        "order_index": order_index,
        "trial_backend_order": list(trial_backend_order),
        "tag": tag,
        "valid": False,
        "error": None,
        "raw_csv": raw_name,
        "resource_csv": resource_name,
        "port": None,
        "server_pid": None,
        "server_logs": None,
        "start_attempts": [],
        "server_options": None,
        "server_options_line": None,
        "probes_per_trial": args.probes,
        "recovery_probes_per_trial": args.recovery_probes,
        "hold_wait_ms_configured": args.hold_ms,
        "recovery_wait_ms_configured": args.recovery_wait_ms,
    }
    sampler: Optional[ResourceSampler] = None
    hold_outcomes: list[dict[str, Any]] = []
    recovery_outcomes: list[dict[str, Any]] = []
    hold_before_probes_ms: Optional[float] = None
    a_hold_total_ms: Optional[float] = None
    try:
        server.start()
        result["port"] = server.port
        result["server_pid"] = server.proc.pid if server.proc is not None else None
        result["server_logs"] = server.log_paths()
        result["start_attempts"] = list(server.attempts)
        result["server_options"] = dict(server.options)
        result["server_options_line"] = server.options_line

        sampler = ResourceSampler(server.proc.pid, resource_path, args.sample_interval_ms / 1000.0)
        sampler.start()
        sampler.set_phase("idle")
        time.sleep(args.idle_settle_ms / 1000.0)
        sampler.sample_now(note="idle_end")
        server.check_alive("before slow client A")

        sampler.set_phase("during", note="slow client A holds partial request")
        slow_a: Optional[socket.socket] = None
        hold_sent_at: Optional[float] = None
        try:
            slow_a = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            slow_a.settimeout(args.timeout)
            slow_a.connect((HOST, server.port))
            hold_sent_at = time.perf_counter()
            slow_a.sendall(PARTIAL_REQUEST)
            # Let the single listener thread accept A and enter its blocking header read.
            time.sleep(args.hold_ms / 1000.0)
            hold_before_probes_ms = (time.perf_counter() - hold_sent_at) * 1000.0
            sampler.sample_now(note="slow_client_A_holding")
            server.check_alive("before slow-probe requests")
            hold_outcomes = asyncio.run(run_sequential_probes(server.port, args.probes, args.timeout))
            append_raw_rows(
                raw_path,
                (
                    make_raw_row(trial, backend, order_index, "hold", HEALTH_PATH, 1, seq, outcome)
                    for seq, outcome in enumerate(hold_outcomes)
                ),
            )
            result["hold_probes"] = summarize_outcomes(hold_outcomes)
        finally:
            if slow_a is not None:
                try:
                    slow_a.close()
                except OSError:
                    pass
            if hold_sent_at is not None:
                a_hold_total_ms = (time.perf_counter() - hold_sent_at) * 1000.0
        result["a_open_before_probes_ms"] = (
            round(hold_before_probes_ms, 3) if hold_before_probes_ms is not None else None
        )
        result["a_hold_total_ms"] = round(a_hold_total_ms, 3) if a_hold_total_ms is not None else None

        time.sleep(args.recovery_wait_ms / 1000.0)
        server.check_alive("after closing slow client A")
        recovery_outcomes = asyncio.run(
            run_sequential_probes(server.port, args.recovery_probes, args.timeout)
        )
        append_raw_rows(
            raw_path,
            (
                make_raw_row(trial, backend, order_index, "recovery", HEALTH_PATH, 1, seq, outcome)
                for seq, outcome in enumerate(recovery_outcomes)
            ),
        )
        result["recovery_probes"] = summarize_outcomes(recovery_outcomes)
        server.check_alive("after slow-probe recovery requests")

        sampler.set_phase("after")
        time.sleep(args.after_settle_ms / 1000.0)
        sampler.sample_now(note="after_end")
        result["valid"] = True
    except (ServerStartError, ServerDiedError, TrialInfraError) as exc:
        result["valid"] = False
        result["error"] = f"{type(exc).__name__}: {exc}"
    except Exception as exc:
        result["valid"] = False
        result["error"] = f"Unhandled {type(exc).__name__}: {exc}"
    finally:
        if hold_outcomes and "hold_probes" not in result:
            result["hold_probes"] = summarize_outcomes(hold_outcomes)
        if recovery_outcomes and "recovery_probes" not in result:
            result["recovery_probes"] = summarize_outcomes(recovery_outcomes)
        if "a_hold_total_ms" not in result and a_hold_total_ms is not None:
            result["a_hold_total_ms"] = round(a_hold_total_ms, 3)
        if "a_open_before_probes_ms" not in result and hold_before_probes_ms is not None:
            result["a_open_before_probes_ms"] = round(hold_before_probes_ms, 3)
        if sampler is not None:
            try:
                sampler.stop()
            except Exception as exc:
                result["sampler_error"] = f"{type(exc).__name__}: {exc}"
            rows = sampler.rows()
            result["resources"] = summarize_resources(rows)
            result["resource_samples"] = len(rows)
        exit_code = terminate_process(server.proc)
        result["server_exit"] = {
            "returncode": exit_code,
            "exited": exit_code is not None,
            **server.log_paths(),
            "start_attempts": list(server.attempts),
        }
        if exit_code is None and result["valid"]:
            result["valid"] = False
            result["error"] = "server process did not exit after terminate/kill"
        if result.get("port") is None:
            result["port"] = server.port
        if result.get("server_pid") is None and server.proc is not None:
            result["server_pid"] = server.proc.pid
        if not result["valid"] and not result.get("error"):
            result["error"] = "trial marked invalid without a recorded error"
    return result


# ---------------------------------------------------------------------------
# Slow-reader (E3) helpers and trial
# ---------------------------------------------------------------------------


class SlowReaderConnection:
    """One non-reading /blob client. Every blocking socket operation has a timeout."""

    def __init__(self, reader_id: int, rcvbuf_bytes: int):
        self.reader_id = reader_id
        self.rcvbuf_requested = rcvbuf_bytes
        self.rcvbuf_actual: Optional[int] = None
        self.sock: Optional[socket.socket] = None
        self.opened = False
        self.request_sent = False
        self.sent_at: Optional[float] = None
        self.error = ""
        self.setup_error = ""
        self.inspection: dict[str, Any] = {}

    def connect(self, port: int, timeout_s: float) -> None:
        """Create the socket, shrink SO_RCVBUF before connect, and connect."""
        try:
            self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        except OSError as exc:
            self.error = f"socket: {type(exc).__name__}: {exc}"
            return
        try:
            self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, int(self.rcvbuf_requested))
            self.rcvbuf_actual = int(self.sock.getsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF))
        except OSError as exc:
            self.setup_error = f"SO_RCVBUF: {type(exc).__name__}: {exc}"
        try:
            self.sock.settimeout(timeout_s)
            self.sock.connect((HOST, port))
            self.opened = True
        except OSError as exc:
            self.error = f"connect: {type(exc).__name__}: {exc}"

    def send_request(self, request: bytes, timeout_s: float) -> None:
        """Send the complete GET /blob request; the client then never reads until inspect()."""
        if not self.opened or self.sock is None:
            return
        try:
            self.sock.settimeout(timeout_s)
            self.sock.sendall(request)
            self.sent_at = time.perf_counter()
            self.request_sent = True
        except OSError as exc:
            self.error = f"send: {type(exc).__name__}: {exc}"

    def close(self) -> None:
        if self.sock is not None:
            try:
                self.sock.close()
            except OSError:
                pass
            self.sock = None

    def inspect(
        self, blob_bytes: int, expected_wire_bytes: int, quiet_s: float, max_s: float
    ) -> dict[str, Any]:
        """After the write deadline, drain until EOF/reset or until the peer goes quiet.

        The client never reads during the hold/probe window. Draining starts only after
        ``request_sent + write_timeout + grace``. A server that closed its writer at the
        deadline has only the bytes its kernel already accepted left to deliver, followed
        by EOF/reset, so the blob arrives truncated. A server that ignored the deadline
        can finish the whole blob now that the client is reading, which is recorded as a
        completed body and fails the truncation/release checks.
        """
        inspection: dict[str, Any] = {
            "check_started_after_send_ms": None,
            "closed_by_peer": False,
            "released_after_timeout": False,
            "stopped_writing": False,
            "still_open": False,
            "end_reason": "not_inspected",
            "bytes_received": 0,
            "body_bytes_received": 0,
            "response_status": None,
            "response_content_length": None,
            "blob_body_complete": False,
            "truncated": False,
            "eof_observed_after_send_ms": None,
            "drain_duration_ms": None,
            "error": "",
        }
        self.inspection = inspection
        if not self.request_sent or self.sock is None or self.sent_at is None:
            inspection["end_reason"] = "not_sent"
            return inspection
        sock = self.sock
        sent_at = self.sent_at
        started = time.perf_counter()
        inspection["check_started_after_send_ms"] = round((started - sent_at) * 1000.0, 3)
        try:
            sock.setblocking(False)
        except OSError as exc:
            inspection["error"] = f"setblocking: {type(exc).__name__}: {exc}"
            return inspection

        data = bytearray()
        end_reason = ""
        error = ""
        eof_at: Optional[float] = None
        max_bytes = expected_wire_bytes + 65536
        last_data = time.monotonic()
        deadline = last_data + max_s
        while True:
            while True:
                try:
                    chunk = sock.recv(262144)
                except BlockingIOError:
                    break
                except ConnectionResetError as exc:
                    end_reason = "reset"
                    error = f"{type(exc).__name__}: {exc}"
                    break
                except OSError as exc:
                    end_reason = "socket_error"
                    error = f"{type(exc).__name__}: {exc}"
                    break
                if not chunk:
                    end_reason = "eof"
                    break
                data.extend(chunk)
                last_data = time.monotonic()
                if len(data) > max_bytes:
                    end_reason = "oversized_response"
                    error = f"received {len(data)} bytes, more than the expected {expected_wire_bytes}"
                    break
            if end_reason:
                eof_at = time.perf_counter()
                break
            now = time.monotonic()
            if now >= deadline:
                if data and (now - last_data) < quiet_s:
                    # Data was still arriving when the bounded drain ran out of time.
                    end_reason = "still_open_active"
                else:
                    end_reason = "still_open_after_quiet" if data else "still_open_no_data"
                break
            if data and (now - last_data) >= quiet_s:
                end_reason = "still_open_after_quiet"
                break
            wait = min(0.05, max(0.0, deadline - now))
            if data:
                wait = min(wait, max(0.0, last_data + quiet_s - now))
            try:
                select.select([sock], [], [], wait)
            except (OSError, ValueError) as exc:
                end_reason = "socket_error"
                error = f"select: {type(exc).__name__}: {exc}"
                break
        ended = time.perf_counter()
        status, content_length, body_bytes, _headers_complete = parse_http_prefix(bytes(data))
        closed_by_peer = end_reason in ("eof", "reset")
        still_open = end_reason.startswith("still_open")
        stopped_writing = end_reason in ("still_open_after_quiet", "still_open_no_data")
        blob_body_complete = bool(
            status == 200 and content_length == blob_bytes and body_bytes >= blob_bytes
        )
        inspection.update({
            "closed_by_peer": closed_by_peer,
            "released_after_timeout": closed_by_peer or stopped_writing,
            "stopped_writing": stopped_writing,
            "still_open": still_open,
            "end_reason": end_reason or "unknown",
            "bytes_received": len(data),
            "body_bytes_received": body_bytes,
            "response_status": status,
            "response_content_length": content_length,
            "blob_body_complete": blob_body_complete,
            "truncated": not blob_body_complete,
            "eof_observed_after_send_ms": (
                round((eof_at - sent_at) * 1000.0, 3) if eof_at is not None else None
            ),
            "drain_duration_ms": round((ended - started) * 1000.0, 3),
            "error": error,
        })
        return inspection

    def to_record(
        self, trial: int, backend: str, open_started_at: Optional[float]
    ) -> dict[str, Any]:
        inspection = self.inspection or {}
        error_parts = [
            part for part in (self.error, self.setup_error, inspection.get("error") or "") if part
        ]
        return {
            "trial": trial,
            "backend": backend,
            "reader_id": self.reader_id,
            "opened": self.opened,
            "request_sent": self.request_sent,
            "so_rcvbuf_requested": self.rcvbuf_requested,
            "so_rcvbuf_actual": self.rcvbuf_actual,
            "request_sent_elapsed_ms": (
                round((self.sent_at - open_started_at) * 1000.0, 3)
                if self.sent_at is not None and open_started_at is not None
                else None
            ),
            "check_started_after_send_ms": inspection.get("check_started_after_send_ms"),
            "closed_by_peer": bool(inspection.get("closed_by_peer", False)),
            "released_after_timeout": bool(inspection.get("released_after_timeout", False)),
            "stopped_writing": bool(inspection.get("stopped_writing", False)),
            "still_open": bool(inspection.get("still_open", False)),
            "end_reason": inspection.get("end_reason", "not_inspected"),
            "bytes_received": int(inspection.get("bytes_received", 0)),
            "body_bytes_received": int(inspection.get("body_bytes_received", 0)),
            "response_status": inspection.get("response_status"),
            "response_content_length": inspection.get("response_content_length"),
            "blob_body_complete": bool(inspection.get("blob_body_complete", False)),
            "truncated": bool(inspection.get("truncated", False)),
            "eof_observed_after_send_ms": inspection.get("eof_observed_after_send_ms"),
            "drain_duration_ms": inspection.get("drain_duration_ms"),
            "error": "; ".join(error_parts) if error_parts else None,
        }


def check_slow_reader_server_options(
    options: dict[str, str], backend: str, args: argparse.Namespace
) -> Optional[str]:
    """Return an error string when the server OPTIONS line does not confirm our flags."""
    if not options:
        return (
            "server did not print the OPTIONS line; cannot verify that --backend, "
            "--write-timeout-ms, --max-output-bytes and --max-connections were accepted"
        )
    expected = {
        "backend": backend,
        "write_timeout_ms": str(args.write_timeout_ms),
        "max_output_bytes": str(args.max_output_bytes),
        "max_connections": str(args.max_connections),
    }
    mismatches = [
        f"{key}: server={options.get(key)!r} expected={value!r}"
        for key, value in expected.items()
        if options.get(key) != value
    ]
    if mismatches:
        return "server OPTIONS do not match the requested slow-reader flags: " + "; ".join(mismatches)
    return None


def summarize_readers(records: list[dict[str, Any]], configured: int) -> dict[str, Any]:
    opened = [record for record in records if record.get("opened")]
    sent = [record for record in records if record.get("request_sent")]
    closed_by_peer = [record for record in sent if record.get("closed_by_peer")]
    released = [record for record in sent if record.get("released_after_timeout")]
    truncated = [record for record in sent if record.get("truncated")]
    complete = [record for record in sent if record.get("blob_body_complete")]
    still_open = [record for record in sent if record.get("still_open")]
    stopped = [record for record in sent if record.get("stopped_writing")]
    bytes_received = [record["bytes_received"] for record in sent if record.get("bytes_received") is not None]
    body_bytes_received = [
        record["body_bytes_received"] for record in sent if record.get("body_bytes_received") is not None
    ]
    errors = Counter(record.get("error") for record in records if record.get("error"))
    all_sent = configured > 0 and len(sent) == configured
    return {
        "configured": configured,
        "attempted": len(records),
        "opened": len(opened),
        "sent": len(sent),
        "closed_by_peer": len(closed_by_peer),
        "still_open": len(still_open),
        "stopped_writing_without_close": len(stopped),
        "released_after_timeout": len(released),
        "truncated": len(truncated),
        "blob_body_complete": len(complete),
        "all_sent": all_sent,
        "all_released_after_timeout": all_sent and len(released) == len(sent),
        "all_closed_by_peer": all_sent and len(closed_by_peer) == len(sent),
        "all_truncated": all_sent and len(truncated) == len(sent),
        "bytes_received": median_range(bytes_received),
        "body_bytes_received": median_range(body_bytes_received),
        "error_counts": {str(key): value for key, value in errors.items()},
    }


def build_slow_reader_checks(
    args: argparse.Namespace,
    result: dict[str, Any],
    hold_outcomes: list[dict[str, Any]],
    recovery_outcomes: list[dict[str, Any]],
    server_alive: bool,
) -> dict[str, bool]:
    records = result.get("readers") or []
    sent = [record for record in records if record.get("request_sent")]
    expected = args.slow_readers
    sent_all = expected > 0 and len(sent) == expected
    hold_ok = (
        len(hold_outcomes) == args.probes
        and all(
            outcome.get("ok") and outcome.get("status") == 200 and outcome.get("body_bytes") == 3
            for outcome in hold_outcomes
        )
    )
    recovery_ok = (
        len(recovery_outcomes) == args.recovery_probes
        and all(
            outcome.get("ok") and outcome.get("status") == 200 and outcome.get("body_bytes") == 3
            for outcome in recovery_outcomes
        )
    )
    idle = (result.get("resources") or {}).get("idle") or {}
    after = (result.get("resources") or {}).get("after") or {}
    idle_fd, after_fd = idle.get("fd_count_last"), after.get("fd_count_last")
    idle_threads, after_threads = idle.get("threads_last"), after.get("threads_last")
    return {
        "server_alive": bool(server_alive),
        "all_readers_sent": sent_all,
        "blob_responses_ok": sent_all
        and all(
            record.get("response_status") == 200
            and record.get("response_content_length") == args.slow_reader_bytes
            for record in sent
        ),
        "probes_ok_during_hold": bool(hold_ok),
        "probes_ok_recovery": bool(recovery_ok),
        "all_readers_released_after_timeout": sent_all
        and all(record.get("released_after_timeout") for record in sent),
        "all_readers_truncated": sent_all and all(record.get("truncated") for record in sent),
        "all_readers_closed_by_peer": sent_all and all(record.get("closed_by_peer") for record in sent),
        "fds_returned_to_idle": idle_fd is not None and after_fd is not None and after_fd <= idle_fd,
        "threads_returned_to_idle": (
            idle_threads is not None and after_threads is not None and after_threads <= idle_threads
        ),
    }


def run_slow_reader_trial(
    args: argparse.Namespace,
    server_path: Path,
    outdir: Path,
    trial: int,
    backend: str,
    order_index: int,
    trial_backend_order: list[str],
) -> dict[str, Any]:
    tag = f"slow-reader_{backend}_t{trial}"
    raw_name = f"raw_slow-reader_{backend}_t{trial}.csv"
    readers_name = f"slow_readers_slow-reader_{backend}_t{trial}.csv"
    resource_name = f"resource_samples_slow-reader_{backend}_t{trial}.csv"
    raw_path = outdir / raw_name
    readers_path = outdir / readers_name
    resource_path = outdir / resource_name
    write_raw_csv(raw_path, [])
    write_reader_csv(readers_path, [])

    extra_args = [
        "--blob-bytes",
        str(args.slow_reader_bytes),
        "--max-output-bytes",
        str(args.max_output_bytes),
        "--write-timeout-ms",
        str(args.write_timeout_ms),
        "--max-connections",
        str(args.max_connections),
    ]
    server = ExperimentServer(
        server_path, outdir, tag, args.server_start_timeout, backend=backend, extra_args=extra_args
    )
    result: dict[str, Any] = {
        "trial": trial,
        "backend": backend,
        "order_index": order_index,
        "trial_backend_order": list(trial_backend_order),
        "tag": tag,
        "valid": False,
        "passed": False,
        "error": None,
        "failed_checks": [],
        "checks": {},
        "raw_csv": raw_name,
        "readers_csv": readers_name,
        "resource_csv": resource_name,
        "port": None,
        "server_pid": None,
        "server_logs": None,
        "start_attempts": [],
        "server_options": None,
        "server_options_line": None,
        "server_args": list(extra_args),
        "slow_readers": args.slow_readers,
        "slow_reader_bytes": args.slow_reader_bytes,
        "max_output_bytes": args.max_output_bytes,
        "write_timeout_ms": args.write_timeout_ms,
        "max_connections": args.max_connections,
        "slow_reader_rcvbuf_bytes": args.slow_reader_rcvbuf,
        "hold_ms_configured": args.hold_ms,
        "expiry_grace_ms_configured": args.slow_reader_expiry_grace_ms,
        "quiet_ms_configured": args.slow_reader_quiet_ms,
        "recovery_wait_ms_configured": args.recovery_wait_ms,
        "probe_count": args.probes,
        "recovery_probes_per_trial": args.recovery_probes,
        "expected_blob_wire_bytes": expected_blob_wire_bytes(args.slow_reader_bytes),
    }
    sampler: Optional[ResourceSampler] = None
    readers: list[SlowReaderConnection] = []
    hold_outcomes: list[dict[str, Any]] = []
    recovery_outcomes: list[dict[str, Any]] = []
    server_alive = False
    open_started_at: Optional[float] = None
    all_sent_at: Optional[float] = None
    hold_before_probes_ms: Optional[float] = None
    try:
        server.start()
        result["port"] = server.port
        result["server_pid"] = server.proc.pid if server.proc is not None else None
        result["server_logs"] = server.log_paths()
        result["start_attempts"] = list(server.attempts)
        result["server_options"] = dict(server.options)
        result["server_options_line"] = server.options_line
        mismatch = check_slow_reader_server_options(server.options, backend, args)
        if mismatch:
            raise TrialInfraError(mismatch)
        server.check_alive("after READY/OPTIONS")
        server_alive = True

        sampler = ResourceSampler(server.proc.pid, resource_path, args.sample_interval_ms / 1000.0)
        sampler.start()
        sampler.set_phase("idle")
        time.sleep(args.idle_settle_ms / 1000.0)
        sampler.sample_now(note="idle_end")
        server.check_alive("before slow readers")

        sampler.set_phase("during", note="slow readers opening")
        open_started_at = time.perf_counter()
        blob_request = build_request(BLOB_PATH)
        # Phase 1: connect every client while the server is idle. Doing all connects before
        # any /blob request keeps the server's work on the first response from filling the
        # listen backlog while later clients are still connecting (which would cost a 1 s
        # SYN retry per dropped SYN on Linux).
        for reader_id in range(args.slow_readers):
            reader = SlowReaderConnection(reader_id, args.slow_reader_rcvbuf)
            reader.connect(server.port, args.timeout)
            readers.append(reader)
        connected_at = time.perf_counter()
        # Phase 2: ask every connected client for /blob in a tight loop. Only ~70 bytes per
        # request are written, so all requests are sent even though the server is still
        # building earlier responses; no client reads during the hold/probe window.
        for reader in readers:
            reader.send_request(blob_request, args.timeout)
        sent_readers = [reader for reader in readers if reader.request_sent]
        all_sent_at = time.perf_counter()
        result["slow_reader_connect_ms"] = round((connected_at - open_started_at) * 1000.0, 3)
        result["slow_reader_send_ms"] = round((all_sent_at - connected_at) * 1000.0, 3)
        result["slow_reader_open_ms"] = round((all_sent_at - open_started_at) * 1000.0, 3)
        result["slow_readers_sent"] = len(sent_readers)
        result["slow_reader_errors"] = [
            {"reader_id": reader.reader_id, "error": reader.error}
            for reader in readers
            if not reader.request_sent
        ]
        sampler.sample_now(note="slow_readers_sent")
        if not sent_readers:
            first_error = readers[0].error if readers else "no reader objects were created"
            raise TrialInfraError(
                f"none of {args.slow_readers} slow readers could connect/send; first error: {first_error}"
            )
        server.check_alive("after sending slow reader requests")

        time.sleep(args.hold_ms / 1000.0)
        hold_before_probes_ms = (time.perf_counter() - all_sent_at) * 1000.0
        result["hold_before_probes_ms"] = round(hold_before_probes_ms, 3)
        sampler.sample_now(note="slow_readers_held_before_probes")
        server.check_alive("before probes under slow readers")

        probes_started_at = time.perf_counter()
        hold_outcomes = asyncio.run(run_sequential_probes(server.port, args.probes, args.timeout))
        probes_ended_at = time.perf_counter()
        append_raw_rows(
            raw_path,
            (
                make_raw_row(trial, backend, order_index, "hold", HEALTH_PATH, 1, seq, outcome)
                for seq, outcome in enumerate(hold_outcomes)
            ),
        )
        result["hold_probes"] = summarize_outcomes(hold_outcomes)
        result["probes_started_after_slow_requests_ms"] = round(
            (probes_started_at - all_sent_at) * 1000.0, 3
        )
        result["probes_duration_ms"] = round((probes_ended_at - probes_started_at) * 1000.0, 3)
        earliest_deadline_at = (
            min(reader.sent_at for reader in sent_readers if reader.sent_at is not None)
            + args.write_timeout_ms / 1000.0
        )
        result["probes_started_before_earliest_write_deadline_ms"] = round(
            (earliest_deadline_at - probes_started_at) * 1000.0, 3
        )
        result["probes_overlapped_write_window"] = probes_started_at < earliest_deadline_at
        sampler.sample_now(note="probes_finished_slow_readers_still_open")
        server.check_alive("after probes under slow readers")

        expiry_check_at = max(
            reader.sent_at for reader in sent_readers if reader.sent_at is not None
        ) + args.write_timeout_ms / 1000.0 + args.slow_reader_expiry_grace_ms / 1000.0
        remaining = expiry_check_at - time.perf_counter()
        if remaining > 0:
            time.sleep(remaining)
        result["expiry_wait_ms"] = round(max(0.0, remaining) * 1000.0, 3)
        result["expiry_check_after_last_reader_sent_ms"] = round(
            (time.perf_counter() - all_sent_at) * 1000.0, 3
        )
        sampler.sample_now(note="write_timeout_and_grace_elapsed")
        server.check_alive("after slow-reader write timeout window")

        expected_wire = expected_blob_wire_bytes(args.slow_reader_bytes)
        quiet_s = args.slow_reader_quiet_ms / 1000.0
        max_drain_s = max(1.0, quiet_s * 3.0)
        for reader in readers:
            reader.inspect(args.slow_reader_bytes, expected_wire, quiet_s, max_drain_s)
        reader_records = [
            reader.to_record(trial, backend, open_started_at) for reader in readers
        ]
        result["readers"] = reader_records
        write_reader_csv(readers_path, reader_records)
        result["slow_reader_connections"] = summarize_readers(reader_records, args.slow_readers)
        sampler.sample_now(note="slow_readers_inspected")
        for reader in readers:
            reader.close()
        sampler.sample_now(note="slow_readers_closed")

        time.sleep(args.recovery_wait_ms / 1000.0)
        server.check_alive("after closing slow readers")
        recovery_outcomes = asyncio.run(
            run_sequential_probes(server.port, args.recovery_probes, args.timeout)
        )
        append_raw_rows(
            raw_path,
            (
                make_raw_row(trial, backend, order_index, "recovery", HEALTH_PATH, 1, seq, outcome)
                for seq, outcome in enumerate(recovery_outcomes)
            ),
        )
        result["recovery_probes"] = summarize_outcomes(recovery_outcomes)
        server.check_alive("after slow-reader recovery probes")

        sampler.set_phase("after")
        time.sleep(args.after_settle_ms / 1000.0)
        sampler.sample_now(note="after_end")
        result["valid"] = True
    except ServerDiedError as exc:
        server_alive = False
        result["valid"] = False
        result["error"] = f"{type(exc).__name__}: {exc}"
    except (ServerStartError, TrialInfraError) as exc:
        result["valid"] = False
        result["error"] = f"{type(exc).__name__}: {exc}"
    except Exception as exc:
        result["valid"] = False
        result["error"] = f"Unhandled {type(exc).__name__}: {exc}"
    finally:
        for reader in readers:
            reader.close()
        if hold_outcomes and "hold_probes" not in result:
            result["hold_probes"] = summarize_outcomes(hold_outcomes)
        if recovery_outcomes and "recovery_probes" not in result:
            result["recovery_probes"] = summarize_outcomes(recovery_outcomes)
        if "hold_before_probes_ms" not in result and hold_before_probes_ms is not None:
            result["hold_before_probes_ms"] = round(hold_before_probes_ms, 3)
        if "readers" not in result and readers:
            records = [reader.to_record(trial, backend, open_started_at) for reader in readers]
            result["readers"] = records
            try:
                write_reader_csv(readers_path, records)
            except OSError as exc:
                result["readers_csv_error"] = f"{type(exc).__name__}: {exc}"
            result["slow_reader_connections"] = summarize_readers(records, args.slow_readers)
        if sampler is not None:
            try:
                sampler.stop()
            except Exception as exc:
                result["sampler_error"] = f"{type(exc).__name__}: {exc}"
            rows = sampler.rows()
            result["resources"] = summarize_resources(rows)
            result["resource_samples"] = len(rows)
        alive_at_terminate = server.proc is not None and server.proc.poll() is None
        exit_code = terminate_process(server.proc)
        result["server_exit"] = {
            "returncode": exit_code,
            "exited": exit_code is not None,
            **server.log_paths(),
            "start_attempts": list(server.attempts),
        }
        if exit_code is None and result["valid"]:
            result["valid"] = False
            result["error"] = "server process did not exit after terminate/kill"
        if result.get("port") is None:
            result["port"] = server.port
        if result.get("server_pid") is None and server.proc is not None:
            result["server_pid"] = server.proc.pid
        if not result["valid"] and not result.get("error"):
            result["error"] = "trial marked invalid without a recorded error"
        checks = build_slow_reader_checks(
            args, result, hold_outcomes, recovery_outcomes, server_alive and alive_at_terminate
        )
        result["checks"] = checks
        result["failed_checks"] = [name for name, ok in checks.items() if not ok]
        result["passed"] = bool(result["valid"]) and all(
            checks.get(name, False) for name in SLOW_READER_REQUIRED_CHECKS
        )
    return result


# ---------------------------------------------------------------------------
# Aggregation and printing
# ---------------------------------------------------------------------------


def aggregate_normal(
    trials: list[dict[str, Any]], requests_per_trial: int, warmup_per_trial: int
) -> dict[str, Any]:
    valid = [trial for trial in trials if trial.get("valid")]
    invalid = [trial for trial in trials if not trial.get("valid")]
    total_requests = sum(trial.get("requests", 0) for trial in valid)
    total_ok = sum(trial.get("ok", 0) for trial in valid)
    total_failed = sum(trial.get("failed", 0) for trial in valid)
    total_timeouts = sum(trial.get("timeouts", 0) for trial in valid)
    error_counts: Counter[str] = Counter()
    for trial in valid:
        error_counts.update(trial.get("error_counts") or {})
    return {
        "trials_total": len(trials),
        "trials_valid": len(valid),
        "trials_invalid": len(invalid),
        "requests_per_trial": requests_per_trial,
        "warmup_per_trial": warmup_per_trial,
        "requests_total_valid_trials": total_requests,
        "successes_total_valid_trials": total_ok,
        "failures_total_valid_trials": total_failed,
        "timeouts_total_valid_trials": total_timeouts,
        "error_counts_valid_trials": dict(error_counts),
        "success_rate": round(total_ok / total_requests, 6) if total_requests else None,
        "throughput_rps": median_range(trial.get("throughput_rps") for trial in valid),
        "p50_ms": median_range(trial.get("p50_ms") for trial in valid),
        "p95_ms": median_range(trial.get("p95_ms") for trial in valid),
        "p99_ms": median_range(trial.get("p99_ms") for trial in valid),
        "resources_across_trials": resource_summary_across_trials(valid),
        "trials": trials,
    }


def build_base_summary(
    args: argparse.Namespace,
    started_at_utc: str,
    covered_backends: list[str],
    schedule: list[dict[str, Any]],
    scope: str,
) -> dict[str, Any]:
    return {
        "tool": {
            "name": TOOL_NAME,
            "version": TOOL_VERSION,
            "python": platform.python_version(),
            "platform": platform.platform(),
            "generated_at_utc": utc_now_iso(),
        },
        "summary_scope": scope,
        "command": [sys.executable, *sys.argv],
        "cwd": os.getcwd(),
        "server": {"path": args.server},
        "outdir": args.outdir,
        "scenario": args.scenario,
        "seed": args.seed,
        "backends": list(covered_backends),
        "requested_backends": list(args.backends),
        "execution_order": {
            "policy": "alternate_per_trial",
            "description": (
                "Multi-backend runs alternate backend order per trial: odd trial numbers run the "
                "requested order, even trial numbers run the reversed order. Parity is per "
                "concurrency block for normal and per trial number for slow-probe/slow-reader. "
                "Single-backend runs use the only backend on every trial."
            ),
            "requested_order": list(args.backends),
            "schedule": schedule,
        },
        "config": {
            "scenario": args.scenario,
            "backends": list(args.backends),
            "backend_argument": args.backend_spec,
            "concurrency": list(args.concurrency),
            "trials": args.trials,
            "requests": args.requests,
            "probes": args.probes,
            "probe_count": args.probes if args.scenario == "slow-reader" else None,
            "recovery_probes": args.recovery_probes,
            "timeout_seconds": args.timeout,
            "warmup": args.warmup,
            "sample_interval_ms": args.sample_interval_ms,
            "hold_ms": args.hold_ms,
            "recovery_wait_ms": args.recovery_wait_ms,
            "idle_settle_ms": args.idle_settle_ms,
            "after_settle_ms": args.after_settle_ms,
            "server_start_timeout_seconds": args.server_start_timeout,
            "slow_readers": args.slow_readers,
            "slow_reader_bytes": args.slow_reader_bytes,
            "slow_reader_rcvbuf_bytes": args.slow_reader_rcvbuf,
            "max_output_bytes": args.max_output_bytes,
            "write_timeout_ms": args.write_timeout_ms,
            "max_connections": args.max_connections,
            "slow_reader_expiry_grace_ms": args.slow_reader_expiry_grace_ms,
            "slow_reader_quiet_ms": args.slow_reader_quiet_ms,
            "host": HOST,
            "health_path": HEALTH_PATH,
            "blob_path": BLOB_PATH,
            "http_request": build_request(HEALTH_PATH).decode("ascii"),
            "blob_request": build_request(BLOB_PATH).decode("ascii"),
        },
        "started_at_utc": started_at_utc,
        "finished_at_utc": None,
    }


# ---------------------------------------------------------------------------
# normal scenario
# ---------------------------------------------------------------------------


def assemble_normal_summary(
    args: argparse.Namespace,
    started_at: str,
    covered_backends: list[str],
    by_backend: dict[str, dict[str, Any]],
    schedule: list[dict[str, Any]],
    failed_trials: list[dict[str, Any]],
    scope: str,
) -> dict[str, Any]:
    trials_total = sum(by_backend[backend]["trials_total"] for backend in covered_backends)
    trials_valid = sum(by_backend[backend]["trials_valid"] for backend in covered_backends)
    summary = build_base_summary(args, started_at, covered_backends, schedule, scope)
    summary["normal"] = {
        "requests_per_trial": args.requests,
        "warmup_per_trial": args.warmup,
        "trials_per_concurrency": args.trials,
        "concurrency_order": list(args.concurrency),
        "backends": list(covered_backends),
        "by_backend": {backend: by_backend[backend] for backend in covered_backends},
    }
    summary["failed_trials"] = failed_trials
    summary["finished_at_utc"] = utc_now_iso()
    summary["trials_total"] = trials_total
    summary["trials_valid"] = trials_valid
    summary["exit_ok"] = len(failed_trials) == 0 and trials_valid == trials_total
    return summary


def run_normal_scenario(
    args: argparse.Namespace, server_path: Path, outdir: Path
) -> tuple[dict[str, Any], dict[str, dict[str, Any]]]:
    started_at = utc_now_iso()
    schedule = build_order_schedule(args.backends, args.trials, args.concurrency)
    trials_by_backend: dict[str, dict[str, list[dict[str, Any]]]] = {
        backend: {str(concurrency): [] for concurrency in args.concurrency}
        for backend in args.backends
    }
    failed_trials: list[dict[str, Any]] = []

    for concurrency in args.concurrency:
        for trial in range(1, args.trials + 1):
            order = ordered_backends_for_trial(args.backends, trial)
            for order_index, backend in enumerate(order, start=1):
                result = run_normal_trial(
                    args, server_path, outdir, concurrency, trial, backend, order_index, order
                )
                trials_by_backend[backend][str(concurrency)].append(result)
                if not result["valid"]:
                    failed_trials.append({
                        "backend": backend,
                        "concurrency": concurrency,
                        "trial": trial,
                        "order_index": order_index,
                        "error": result.get("error"),
                    })
                print(format_normal_trial_line(result), flush=True)

    by_backend_full: dict[str, dict[str, Any]] = {}
    for backend in args.backends:
        by_concurrency = {
            str(concurrency): aggregate_normal(
                trials_by_backend[backend][str(concurrency)], args.requests, args.warmup
            )
            for concurrency in args.concurrency
        }
        by_backend_full[backend] = {
            "trials_total": sum(agg["trials_total"] for agg in by_concurrency.values()),
            "trials_valid": sum(agg["trials_valid"] for agg in by_concurrency.values()),
            "by_concurrency": by_concurrency,
        }

    summary = assemble_normal_summary(
        args, started_at, args.backends, by_backend_full, schedule, failed_trials, "scenario"
    )
    per_backend: dict[str, dict[str, Any]] = {}
    for backend in args.backends:
        per_backend[backend] = assemble_normal_summary(
            args,
            started_at,
            [backend],
            {backend: by_backend_full[backend]},
            schedule,
            [entry for entry in failed_trials if entry.get("backend") == backend],
            "backend",
        )
    return summary, per_backend


# ---------------------------------------------------------------------------
# slow-probe scenario
# ---------------------------------------------------------------------------


def aggregate_slow_probe_backend(
    args: argparse.Namespace, outdir: Path, backend: str, trials: list[dict[str, Any]]
) -> dict[str, Any]:
    hold_rows: list[dict[str, str]] = []
    recovery_rows: list[dict[str, str]] = []
    for trial in trials:
        if not trial.get("valid"):
            continue
        rows = read_raw_rows(outdir / trial["raw_csv"])
        hold_rows.extend(
            row for row in rows if row["phase"] == "hold" and row.get("backend") == backend
        )
        recovery_rows.extend(
            row for row in rows if row["phase"] == "recovery" and row.get("backend") == backend
        )
    valid_trials = [trial for trial in trials if trial.get("valid")]
    return {
        "trials_total": len(trials),
        "trials_valid": len(valid_trials),
        "hold_probes_total": summarize_raw_rows(hold_rows),
        "recovery_probes_total": summarize_raw_rows(recovery_rows),
        "trials_with_all_hold_probes_ok": sum(
            1 for trial in valid_trials if (trial.get("hold_probes") or {}).get("ok") == args.probes
        ),
        "trials_with_all_hold_probes_timeout": sum(
            1
            for trial in valid_trials
            if (trial.get("hold_probes") or {}).get("timeouts") == args.probes
        ),
        "trials_with_all_recovery_probes_ok": sum(
            1
            for trial in valid_trials
            if (trial.get("recovery_probes") or {}).get("ok") == args.recovery_probes
        ),
        "resources_across_trials": resource_summary_across_trials(valid_trials),
        "trials": trials,
    }


def assemble_slow_probe_summary(
    args: argparse.Namespace,
    started_at: str,
    covered_backends: list[str],
    by_backend: dict[str, dict[str, Any]],
    schedule: list[dict[str, Any]],
    failed_trials: list[dict[str, Any]],
    scope: str,
) -> dict[str, Any]:
    trials_total = sum(by_backend[backend]["trials_total"] for backend in covered_backends)
    trials_valid = sum(by_backend[backend]["trials_valid"] for backend in covered_backends)
    summary = build_base_summary(args, started_at, covered_backends, schedule, scope)
    summary["slow_probe"] = {
        "probes_per_trial": args.probes,
        "recovery_probes_per_trial": args.recovery_probes,
        "trials_per_backend": args.trials,
        "backends": list(covered_backends),
        "by_backend": {backend: by_backend[backend] for backend in covered_backends},
    }
    summary["failed_trials"] = failed_trials
    summary["finished_at_utc"] = utc_now_iso()
    summary["trials_total"] = trials_total
    summary["trials_valid"] = trials_valid
    summary["exit_ok"] = len(failed_trials) == 0 and trials_valid == trials_total
    return summary


def run_slow_probe_scenario(
    args: argparse.Namespace, server_path: Path, outdir: Path
) -> tuple[dict[str, Any], dict[str, dict[str, Any]]]:
    started_at = utc_now_iso()
    schedule = build_order_schedule(args.backends, args.trials)
    trials_by_backend: dict[str, list[dict[str, Any]]] = {backend: [] for backend in args.backends}
    failed_trials: list[dict[str, Any]] = []

    for trial in range(1, args.trials + 1):
        order = ordered_backends_for_trial(args.backends, trial)
        for order_index, backend in enumerate(order, start=1):
            result = run_slow_probe_trial(args, server_path, outdir, trial, backend, order_index, order)
            trials_by_backend[backend].append(result)
            if not result["valid"]:
                failed_trials.append({
                    "backend": backend,
                    "trial": trial,
                    "order_index": order_index,
                    "error": result.get("error"),
                })
            print(format_slow_trial_line(result), flush=True)

    by_backend_full = {
        backend: aggregate_slow_probe_backend(args, outdir, backend, trials_by_backend[backend])
        for backend in args.backends
    }
    summary = assemble_slow_probe_summary(
        args, started_at, args.backends, by_backend_full, schedule, failed_trials, "scenario"
    )
    per_backend: dict[str, dict[str, Any]] = {}
    for backend in args.backends:
        per_backend[backend] = assemble_slow_probe_summary(
            args,
            started_at,
            [backend],
            {backend: by_backend_full[backend]},
            schedule,
            [entry for entry in failed_trials if entry.get("backend") == backend],
            "backend",
        )
    return summary, per_backend


# ---------------------------------------------------------------------------
# slow-reader scenario
# ---------------------------------------------------------------------------


def aggregate_slow_reader_backend(
    args: argparse.Namespace, outdir: Path, backend: str, trials: list[dict[str, Any]]
) -> dict[str, Any]:
    valid_trials = [trial for trial in trials if trial.get("valid")]
    passed_trials = [trial for trial in valid_trials if trial.get("passed")]
    hold_rows: list[dict[str, str]] = []
    recovery_rows: list[dict[str, str]] = []
    for trial in valid_trials:
        rows = read_raw_rows(outdir / trial["raw_csv"])
        hold_rows.extend(
            row for row in rows if row["phase"] == "hold" and row.get("backend") == backend
        )
        recovery_rows.extend(
            row for row in rows if row["phase"] == "recovery" and row.get("backend") == backend
        )
    all_readers = [record for trial in valid_trials for record in (trial.get("readers") or [])]
    sent_readers = [record for record in all_readers if record.get("request_sent")]
    bytes_received = [
        record["bytes_received"] for record in sent_readers if record.get("bytes_received") is not None
    ]
    body_bytes_received = [
        record["body_bytes_received"]
        for record in sent_readers
        if record.get("body_bytes_received") is not None
    ]
    check_names = list(SLOW_READER_REQUIRED_CHECKS) + list(SLOW_READER_INFO_CHECKS)
    checks_all = {
        name: bool(valid_trials) and all((trial.get("checks") or {}).get(name, False) for trial in valid_trials)
        for name in check_names
    }
    return {
        "trials_total": len(trials),
        "trials_valid": len(valid_trials),
        "trials_invalid": len(trials) - len(valid_trials),
        "trials_passed": len(passed_trials),
        "hold_probes_total": summarize_raw_rows(hold_rows),
        "recovery_probes_total": summarize_raw_rows(recovery_rows),
        "trials_with_all_hold_probes_ok": sum(
            1 for trial in valid_trials if (trial.get("checks") or {}).get("probes_ok_during_hold")
        ),
        "trials_with_all_recovery_probes_ok": sum(
            1 for trial in valid_trials if (trial.get("checks") or {}).get("probes_ok_recovery")
        ),
        "trials_with_probes_starting_before_write_deadline": sum(
            1 for trial in valid_trials if trial.get("probes_overlapped_write_window")
        ),
        "trials_with_all_readers_closed_by_peer": sum(
            1
            for trial in valid_trials
            if (trial.get("checks") or {}).get("all_readers_closed_by_peer")
        ),
        "trials_with_all_readers_released_after_timeout": sum(
            1
            for trial in valid_trials
            if (trial.get("checks") or {}).get("all_readers_released_after_timeout")
        ),
        "trials_with_backpressure_truncation": sum(
            1 for trial in valid_trials if (trial.get("checks") or {}).get("all_readers_truncated")
        ),
        "readers_attempted": len(all_readers),
        "readers_sent_total": len(sent_readers),
        "readers_closed_by_peer_total": sum(
            1 for record in sent_readers if record.get("closed_by_peer")
        ),
        "readers_released_after_timeout_total": sum(
            1 for record in sent_readers if record.get("released_after_timeout")
        ),
        "readers_truncated_total": sum(1 for record in sent_readers if record.get("truncated")),
        "readers_blob_body_complete_total": sum(
            1 for record in sent_readers if record.get("blob_body_complete")
        ),
        "readers_bytes_received": median_range(bytes_received),
        "readers_body_bytes_received": median_range(body_bytes_received),
        "checks_all_valid_trials": checks_all,
        "required_checks": list(SLOW_READER_REQUIRED_CHECKS),
        "info_checks": list(SLOW_READER_INFO_CHECKS),
        "resources_across_trials": resource_summary_across_trials(valid_trials),
        "trials": trials,
    }


def assemble_slow_reader_summary(
    args: argparse.Namespace,
    started_at: str,
    covered_backends: list[str],
    by_backend: dict[str, dict[str, Any]],
    schedule: list[dict[str, Any]],
    failed_trials: list[dict[str, Any]],
    scope: str,
) -> dict[str, Any]:
    trials_total = sum(by_backend[backend]["trials_total"] for backend in covered_backends)
    trials_valid = sum(by_backend[backend]["trials_valid"] for backend in covered_backends)
    trials_passed = sum(by_backend[backend]["trials_passed"] for backend in covered_backends)
    summary = build_base_summary(args, started_at, covered_backends, schedule, scope)
    summary["slow_reader"] = {
        "slow_readers": args.slow_readers,
        "slow_reader_bytes": args.slow_reader_bytes,
        "max_output_bytes": args.max_output_bytes,
        "write_timeout_ms": args.write_timeout_ms,
        "max_connections": args.max_connections,
        "slow_reader_rcvbuf_bytes": args.slow_reader_rcvbuf,
        "hold_ms": args.hold_ms,
        "expiry_grace_ms": args.slow_reader_expiry_grace_ms,
        "quiet_ms": args.slow_reader_quiet_ms,
        "probes_per_trial": args.probes,
        "recovery_probes_per_trial": args.recovery_probes,
        "trials_per_backend": args.trials,
        "backends": list(covered_backends),
        "required_checks": list(SLOW_READER_REQUIRED_CHECKS),
        "info_checks": list(SLOW_READER_INFO_CHECKS),
        "by_backend": {backend: by_backend[backend] for backend in covered_backends},
    }
    summary["failed_trials"] = failed_trials
    summary["finished_at_utc"] = utc_now_iso()
    summary["trials_total"] = trials_total
    summary["trials_valid"] = trials_valid
    summary["trials_passed"] = trials_passed
    summary["exit_ok"] = (
        len(failed_trials) == 0 and trials_valid == trials_total and trials_passed == trials_total
    )
    return summary


def run_slow_reader_scenario(
    args: argparse.Namespace, server_path: Path, outdir: Path
) -> tuple[dict[str, Any], dict[str, dict[str, Any]]]:
    started_at = utc_now_iso()
    schedule = build_order_schedule(args.backends, args.trials)
    trials_by_backend: dict[str, list[dict[str, Any]]] = {backend: [] for backend in args.backends}
    failed_trials: list[dict[str, Any]] = []

    for trial in range(1, args.trials + 1):
        order = ordered_backends_for_trial(args.backends, trial)
        for order_index, backend in enumerate(order, start=1):
            result = run_slow_reader_trial(
                args, server_path, outdir, trial, backend, order_index, order
            )
            trials_by_backend[backend].append(result)
            if not result["valid"]:
                failed_trials.append({
                    "backend": backend,
                    "trial": trial,
                    "order_index": order_index,
                    "valid": False,
                    "passed": False,
                    "error": result.get("error"),
                    "failed_checks": list(result.get("failed_checks") or []),
                })
            elif not result.get("passed"):
                failed_trials.append({
                    "backend": backend,
                    "trial": trial,
                    "order_index": order_index,
                    "valid": True,
                    "passed": False,
                    "error": "checks failed: " + ", ".join(result.get("failed_checks") or []),
                    "failed_checks": list(result.get("failed_checks") or []),
                })
            print(format_slow_reader_trial_line(result), flush=True)

    by_backend_full = {
        backend: aggregate_slow_reader_backend(args, outdir, backend, trials_by_backend[backend])
        for backend in args.backends
    }
    summary = assemble_slow_reader_summary(
        args, started_at, args.backends, by_backend_full, schedule, failed_trials, "scenario"
    )
    per_backend: dict[str, dict[str, Any]] = {}
    for backend in args.backends:
        per_backend[backend] = assemble_slow_reader_summary(
            args,
            started_at,
            [backend],
            {backend: by_backend_full[backend]},
            schedule,
            [entry for entry in failed_trials if entry.get("backend") == backend],
            "backend",
        )
    return summary, per_backend


def format_normal_trial_line(trial: dict[str, Any]) -> str:
    prefix = (
        f"[normal backend={trial.get('backend')} C={trial['concurrency']} trial={trial['trial']} "
        f"order={trial.get('order_index')}/{len(trial.get('trial_backend_order') or [])}]"
    )
    if not trial.get("valid"):
        return f"{prefix} INVALID error={trial.get('error')}"
    return (
        f"{prefix} ok={trial['ok']}/{trial['requests']} failed={trial['failed']} timeouts={trial['timeouts']} "
        f"wall_s={fmt_num(trial.get('wall_seconds'))} throughput_rps={fmt_num(trial.get('throughput_rps'), 2)} "
        f"p50_ms={fmt_num(trial.get('p50_ms'))} p95_ms={fmt_num(trial.get('p95_ms'))} "
        f"p99_ms={fmt_num(trial.get('p99_ms'))}"
    )


def format_slow_trial_line(trial: dict[str, Any]) -> str:
    prefix = (
        f"[slow-probe backend={trial.get('backend')} trial={trial['trial']} "
        f"order={trial.get('order_index')}/{len(trial.get('trial_backend_order') or [])}]"
    )
    if not trial.get("valid"):
        return f"{prefix} INVALID error={trial.get('error')}"
    hold = trial.get("hold_probes") or {}
    recovery = trial.get("recovery_probes") or {}
    hold_lat = hold.get("latency_ms_all") or {}
    recovery_lat = recovery.get("latency_ms_success") or {}
    return (
        f"{prefix} a_open_before_probes_ms={fmt_num(trial.get('a_open_before_probes_ms'))} "
        f"a_hold_total_ms={fmt_num(trial.get('a_hold_total_ms'))} | "
        f"hold ok={hold.get('ok')}/{hold.get('total')} timeout={hold.get('timeouts')} "
        f"errors={hold.get('error_counts')} p50_all_ms={fmt_num(hold_lat.get('p50'))} "
        f"p99_all_ms={fmt_num(hold_lat.get('p99'))} | "
        f"recovery ok={recovery.get('ok')}/{recovery.get('total')} timeout={recovery.get('timeouts')} "
        f"p50_success_ms={fmt_num(recovery_lat.get('p50'))} p99_success_ms={fmt_num(recovery_lat.get('p99'))}"
    )


def format_slow_reader_trial_line(trial: dict[str, Any]) -> str:
    prefix = (
        f"[slow-reader backend={trial.get('backend')} trial={trial['trial']} "
        f"order={trial.get('order_index')}/{len(trial.get('trial_backend_order') or [])}]"
    )
    if not trial.get("valid"):
        return f"{prefix} INVALID error={trial.get('error')}"
    hold = trial.get("hold_probes") or {}
    recovery = trial.get("recovery_probes") or {}
    hold_lat = hold.get("latency_ms_all") or {}
    recovery_lat = recovery.get("latency_ms_success") or {}
    connections = trial.get("slow_reader_connections") or {}
    status = "PASS" if trial.get("passed") else "FAIL"
    idle = (trial.get("resources") or {}).get("idle") or {}
    after = (trial.get("resources") or {}).get("after") or {}
    return (
        f"{prefix} {status} readers sent={connections.get('sent')}/{connections.get('configured')} "
        f"closed_by_peer={connections.get('closed_by_peer')} "
        f"released={connections.get('released_after_timeout')} "
        f"truncated={connections.get('truncated')} | "
        f"hold ok={hold.get('ok')}/{hold.get('total')} timeout={hold.get('timeouts')} "
        f"p50_all_ms={fmt_num(hold_lat.get('p50'))} p99_all_ms={fmt_num(hold_lat.get('p99'))} | "
        f"recovery ok={recovery.get('ok')}/{recovery.get('total')} | "
        f"fd idle={fmt_num(idle.get('fd_count_last'))} after={fmt_num(after.get('fd_count_last'))} "
        f"failed_checks={trial.get('failed_checks')}"
    )


def print_normal_summary(summary: dict[str, Any], summary_path: Path) -> None:
    print("=" * 100)
    print(
        f"scenario=normal backends={','.join(summary['backends'])} "
        f"server={summary['server']['path']} outdir={summary['outdir']}"
    )
    for backend in summary["normal"]["backends"]:
        backend_block = summary["normal"]["by_backend"][backend]
        for concurrency, aggregate in backend_block["by_concurrency"].items():
            throughput = aggregate["throughput_rps"]
            p50 = aggregate["p50_ms"]
            p95 = aggregate["p95_ms"]
            p99 = aggregate["p99_ms"]
            print(
                f"backend={backend} C={concurrency}: trials={aggregate['trials_valid']}/{aggregate['trials_total']} "
                f"requests={aggregate['requests_total_valid_trials']} "
                f"ok={aggregate['successes_total_valid_trials']} "
                f"failed={aggregate['failures_total_valid_trials']} "
                f"timeouts={aggregate['timeouts_total_valid_trials']} "
                f"success_rate={fmt_pct(aggregate['success_rate'])}"
            )
            print(
                f"  throughput_rps median={fmt_num(throughput['median'])} "
                f"range=[{fmt_num(throughput['min'])}, {fmt_num(throughput['max'])}] values={throughput['values']}"
            )
            print(
                f"  p50_ms median={fmt_num(p50['median'])} range=[{fmt_num(p50['min'])}, {fmt_num(p50['max'])}]"
            )
            print(
                f"  p95_ms median={fmt_num(p95['median'])} range=[{fmt_num(p95['min'])}, {fmt_num(p95['max'])}]"
            )
            print(
                f"  p99_ms median={fmt_num(p99['median'])} range=[{fmt_num(p99['min'])}, {fmt_num(p99['max'])}]"
            )
            resources = aggregate["resources_across_trials"]
            for section in ("idle", "during", "after", "peak"):
                values = resources[section]
                threads = values["threads"]["median"]
                rss = values["rss_kb"]["median"]
                fds = values["fd_count"]["median"]
                print(
                    f"  resources[{section}] median: threads={fmt_num(threads)} "
                    f"rss_kb={fmt_num(rss)} fd={fmt_num(fds)}"
                )
    print(f"summary_json={summary_path}")
    print(f"exit_ok={summary['exit_ok']} trials_valid={summary['trials_valid']}/{summary['trials_total']}")


def print_slow_probe_summary(summary: dict[str, Any], summary_path: Path) -> None:
    scenario_block = summary["slow_probe"]
    print("=" * 100)
    print(
        f"scenario=slow-probe backends={','.join(scenario_block['backends'])} "
        f"server={summary['server']['path']} outdir={summary['outdir']}"
    )
    for backend in scenario_block["backends"]:
        block = scenario_block["by_backend"][backend]
        print(
            f"backend={backend}: trials valid={block['trials_valid']}/{block['trials_total']} "
            f"probes_per_trial={scenario_block['probes_per_trial']} "
            f"recovery_probes_per_trial={scenario_block['recovery_probes_per_trial']}"
        )
        for trial in block["trials"]:
            print(format_slow_trial_line(trial))
        for label, key in (("hold", "hold_probes_total"), ("recovery", "recovery_probes_total")):
            pooled = block[key]
            print(
                f"POOLED backend={backend} {label}: ok={pooled['ok']}/{pooled['total']} failed={pooled['failed']} "
                f"timeout={pooled['timeouts']} errors={pooled['error_counts']} "
                f"success_rate={fmt_pct(pooled['success_rate'])}"
            )
            all_lat = pooled["latency_ms_all"]
            ok_lat = pooled["latency_ms_success"]
            print(
                f"  latency_all_ms p50={fmt_num(all_lat['p50'])} p95={fmt_num(all_lat['p95'])} "
                f"p99={fmt_num(all_lat['p99'])} | latency_success_ms p50={fmt_num(ok_lat['p50'])} "
                f"p95={fmt_num(ok_lat['p95'])} p99={fmt_num(ok_lat['p99'])}"
            )
        print(
            f"backend={backend} trials_with_all_hold_probes_ok={block['trials_with_all_hold_probes_ok']} "
            f"trials_with_all_hold_probes_timeout={block['trials_with_all_hold_probes_timeout']} "
            f"trials_with_all_recovery_probes_ok={block['trials_with_all_recovery_probes_ok']}"
        )
    print(f"summary_json={summary_path}")
    print(f"exit_ok={summary['exit_ok']} trials_valid={summary['trials_valid']}/{summary['trials_total']}")


def print_slow_reader_summary(summary: dict[str, Any], summary_path: Path) -> None:
    block = summary["slow_reader"]
    print("=" * 100)
    print(
        f"scenario=slow-reader backends={','.join(block['backends'])} "
        f"server={summary['server']['path']} outdir={summary['outdir']}"
    )
    print(
        f"config: slow_readers={block['slow_readers']} slow_reader_bytes={block['slow_reader_bytes']} "
        f"max_output_bytes={block['max_output_bytes']} write_timeout_ms={block['write_timeout_ms']} "
        f"max_connections={block['max_connections']} rcvbuf={block['slow_reader_rcvbuf_bytes']} "
        f"hold_ms={block['hold_ms']} expiry_grace_ms={block['expiry_grace_ms']} "
        f"probes_per_trial={block['probes_per_trial']} recovery_probes_per_trial={block['recovery_probes_per_trial']}"
    )
    for backend in block["backends"]:
        backend_block = block["by_backend"][backend]
        print(
            f"backend={backend}: trials valid={backend_block['trials_valid']}/{backend_block['trials_total']} "
            f"passed={backend_block['trials_passed']}/{backend_block['trials_total']} "
            f"readers sent={backend_block['readers_sent_total']} "
            f"closed_by_peer={backend_block['readers_closed_by_peer_total']} "
            f"released={backend_block['readers_released_after_timeout_total']} "
            f"truncated={backend_block['readers_truncated_total']} "
            f"blob_complete={backend_block['readers_blob_body_complete_total']}"
        )
        for trial in backend_block["trials"]:
            print(format_slow_reader_trial_line(trial))
        for label, key in (("hold", "hold_probes_total"), ("recovery", "recovery_probes_total")):
            pooled = backend_block[key]
            print(
                f"POOLED backend={backend} {label}: ok={pooled['ok']}/{pooled['total']} "
                f"failed={pooled['failed']} timeout={pooled['timeouts']} errors={pooled['error_counts']} "
                f"success_rate={fmt_pct(pooled['success_rate'])}"
            )
            all_lat = pooled["latency_ms_all"]
            ok_lat = pooled["latency_ms_success"]
            print(
                f"  latency_all_ms p50={fmt_num(all_lat['p50'])} p95={fmt_num(all_lat['p95'])} "
                f"p99={fmt_num(all_lat['p99'])} | latency_success_ms p50={fmt_num(ok_lat['p50'])} "
                f"p95={fmt_num(ok_lat['p95'])} p99={fmt_num(ok_lat['p99'])}"
            )
        print(
            f"  trials_with_all_hold_probes_ok={backend_block['trials_with_all_hold_probes_ok']} "
            f"trials_with_all_recovery_probes_ok={backend_block['trials_with_all_recovery_probes_ok']} "
            f"trials_with_probes_starting_before_write_deadline="
            f"{backend_block['trials_with_probes_starting_before_write_deadline']}"
        )
        print(f"  checks_all_valid_trials={backend_block['checks_all_valid_trials']}")
        bytes_summary = backend_block["readers_bytes_received"]
        body_summary = backend_block["readers_body_bytes_received"]
        print(
            f"  readers_bytes_received median={fmt_num(bytes_summary['median'])} "
            f"range=[{fmt_num(bytes_summary['min'])}, {fmt_num(bytes_summary['max'])}] | "
            f"body_bytes_received median={fmt_num(body_summary['median'])} "
            f"range=[{fmt_num(body_summary['min'])}, {fmt_num(body_summary['max'])}]"
        )
        resources = backend_block["resources_across_trials"]
        for section in ("idle", "during", "after", "peak"):
            values = resources[section]
            threads = values["threads"]["median"]
            rss = values["rss_kb"]["median"]
            fds = values["fd_count"]["median"]
            print(
                f"  resources[{section}] median: threads={fmt_num(threads)} "
                f"rss_kb={fmt_num(rss)} fd={fmt_num(fds)}"
            )
    print(f"summary_json={summary_path}")
    print(
        f"exit_ok={summary['exit_ok']} trials_valid={summary['trials_valid']}/{summary['trials_total']} "
        f"trials_passed={summary.get('trials_passed')}/{summary['trials_total']}"
    )


def write_summary_files(
    outdir: Path,
    scenario: str,
    summary: dict[str, Any],
    per_backend_summaries: dict[str, dict[str, Any]],
) -> tuple[Path, Path]:
    summary_path = outdir / f"summary_{scenario}.json"
    summary_path.write_text(json.dumps(summary, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    for backend, backend_summary in per_backend_summaries.items():
        backend_path = outdir / f"summary_{scenario}_{backend}.json"
        backend_path.write_text(
            json.dumps(backend_summary, ensure_ascii=False, indent=2) + "\n", encoding="utf-8"
        )
    combined: dict[str, Any] = {
        "generated_at_utc": utc_now_iso(),
        "tool": summary["tool"],
        "scenarios": {},
    }
    for candidate in SCENARIOS:
        candidate_path = outdir / f"summary_{candidate}.json"
        if not candidate_path.is_file():
            continue
        try:
            candidate_data = json.loads(candidate_path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError):
            continue
        combined["scenarios"][candidate] = candidate_data
    combined_path = outdir / "summary.json"
    combined_path.write_text(json.dumps(combined, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    return summary_path, combined_path


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------


def parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Phase 1 HttpServer I/O experiment harness (stdlib only)",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    parser.add_argument("--server", required=True, help="path to the http-experiment-server binary")
    parser.add_argument(
        "--outdir",
        required=True,
        help="output directory for raw CSV, resource CSV, server logs and summary JSON (created; unrelated files kept)",
    )
    parser.add_argument("--scenario", required=True, choices=list(SCENARIOS))
    parser.add_argument(
        "--backend",
        default="auto",
        help="server I/O backend: auto, blocking, epoll, or a comma-separated list such as blocking,epoll "
        "(multi-backend runs alternate backend order per trial)",
    )
    parser.add_argument("--concurrency", default="1,4,16,64",
                        help="comma-separated closed-loop concurrency levels (normal only)")
    parser.add_argument("--trials", type=int, default=5, help="trials per (backend x concurrency) combination")
    parser.add_argument("--requests", type=int, default=2000, help="requests per trial (normal only)")
    parser.add_argument(
        "--probes", "--probe-count", dest="probes", type=int, default=None,
        help="sequential /healthz probes while slow client A (slow-probe) or the slow readers (slow-reader) "
        "are held; scenario default: 10 for slow-probe, 20 for slow-reader",
    )
    parser.add_argument("--recovery-probes", type=int, default=3,
                        help="sequential /healthz probes after the slow client(s) are closed (slow-probe/slow-reader)")
    parser.add_argument("--timeout", type=float, default=5.0,
                        help="per-request timeout in seconds (use 1.0 for slow-probe)")
    parser.add_argument("--seed", type=int, default=None,
                        help="optional seed recorded in the summary; the current scenarios are deterministic")
    parser.add_argument("--warmup", type=int, default=100,
                        help="sequential uncounted /healthz warmup requests per trial (normal only)")
    parser.add_argument("--sample-interval-ms", type=float, default=50.0,
                        help="resource sampling interval in milliseconds")
    parser.add_argument(
        "--hold-ms", "--slow-reader-hold-ms", dest="hold_ms", type=float, default=None,
        help="hold time before probes: slow-probe A after its partial header; slow-reader time from all "
        "/blob requests sent to the first probe; scenario default: 300 ms for slow-probe, 100 ms for slow-reader",
    )
    parser.add_argument("--recovery-wait-ms", type=float, default=300.0,
                        help="wait after closing slow client A / slow readers before recovery probes")
    parser.add_argument("--idle-settle-ms", type=float, default=150.0,
                        help="settle time for idle resource sampling")
    parser.add_argument("--after-settle-ms", type=float, default=200.0,
                        help="settle time for after-load resource sampling")
    parser.add_argument("--server-start-timeout", type=float, default=10.0,
                        help="seconds to wait for READY per server start attempt")
    parser.add_argument("--slow-readers", type=int, default=16,
                        help="number of non-reading /blob clients held open (slow-reader)")
    parser.add_argument("--slow-reader-bytes", type=int, default=8388608,
                        help="GET /blob body size, passed to the server as --blob-bytes (slow-reader)")
    parser.add_argument("--max-output-bytes", type=int, default=16777216,
                        help="server --max-output-bytes; must be >= --slow-reader-bytes + 256 (slow-reader)")
    parser.add_argument("--write-timeout-ms", type=int, default=200,
                        help="server --write-timeout-ms (slow-reader)")
    parser.add_argument("--max-connections", type=int, default=128,
                        help="server --max-connections; must be >= --slow-readers (slow-reader)")
    parser.add_argument("--slow-reader-rcvbuf", type=int, default=4096,
                        help="client SO_RCVBUF requested before connect (slow-reader)")
    parser.add_argument("--slow-reader-expiry-grace-ms", type=float, default=250.0,
                        help="grace added to the write deadline before slow readers are inspected (slow-reader)")
    parser.add_argument("--slow-reader-quiet-ms", type=float, default=200.0,
                        help="quiet window with no new bytes that counts as 'stopped writing' while still open (slow-reader)")
    args = parser.parse_args(argv)

    if args.trials <= 0:
        parser.error("--trials must be positive")
    if args.requests <= 0:
        parser.error("--requests must be positive")
    if args.probes is None:
        args.probes = DEFAULT_PROBES[args.scenario]
    if args.probes <= 0:
        parser.error("--probes/--probe-count must be positive")
    if args.recovery_probes <= 0:
        parser.error("--recovery-probes must be positive")
    if not math.isfinite(args.timeout) or args.timeout <= 0:
        parser.error("--timeout must be positive")
    if args.warmup < 0:
        parser.error("--warmup must be non-negative")
    if not math.isfinite(args.sample_interval_ms) or args.sample_interval_ms <= 0:
        parser.error("--sample-interval-ms must be positive")
    if args.hold_ms is None:
        args.hold_ms = DEFAULT_HOLD_MS[args.scenario]
    if not math.isfinite(args.hold_ms) or args.hold_ms < 0:
        parser.error("--hold-ms must be non-negative")
    if not math.isfinite(args.recovery_wait_ms) or args.recovery_wait_ms < 0:
        parser.error("--recovery-wait-ms must be non-negative")
    if not math.isfinite(args.idle_settle_ms) or args.idle_settle_ms < 0:
        parser.error("--idle-settle-ms must be non-negative")
    if not math.isfinite(args.after_settle_ms) or args.after_settle_ms < 0:
        parser.error("--after-settle-ms must be non-negative")
    if not math.isfinite(args.server_start_timeout) or args.server_start_timeout <= 0:
        parser.error("--server-start-timeout must be positive")
    if args.slow_readers <= 0:
        parser.error("--slow-readers must be positive")
    if args.slow_reader_bytes <= 0:
        parser.error("--slow-reader-bytes must be positive")
    if args.max_output_bytes <= 0:
        parser.error("--max-output-bytes must be positive")
    if args.write_timeout_ms <= 0 or args.write_timeout_ms > 24 * 60 * 60 * 1000:
        parser.error("--write-timeout-ms must be in 1..86400000")
    if args.max_connections <= 0:
        parser.error("--max-connections must be positive")
    if args.slow_reader_rcvbuf <= 0:
        parser.error("--slow-reader-rcvbuf must be positive")
    if not math.isfinite(args.slow_reader_expiry_grace_ms) or args.slow_reader_expiry_grace_ms < 0:
        parser.error("--slow-reader-expiry-grace-ms must be non-negative")
    if not math.isfinite(args.slow_reader_quiet_ms) or args.slow_reader_quiet_ms <= 0:
        parser.error("--slow-reader-quiet-ms must be positive")
    try:
        args.concurrency = parse_concurrency_list(args.concurrency)
    except ValueError as exc:
        parser.error(f"--concurrency: {exc}")
    try:
        args.backends = parse_backend_list(args.backend)
    except ValueError as exc:
        parser.error(f"--backend: {exc}")
    args.backend_spec = args.backend

    if args.scenario == "slow-reader":
        if "blocking" in args.backends:
            parser.error(
                "--scenario slow-reader requires the epoll backend (epoll, or auto on Linux); "
                "'blocking' is the Phase 0 baseline pathology and is not a valid target for this scenario"
            )
        if not sys.platform.startswith("linux"):
            parser.error(
                "--scenario slow-reader requires Linux (/proc resource sampling and the epoll backend)"
            )
        if args.slow_readers > args.max_connections:
            parser.error(
                f"--slow-readers ({args.slow_readers}) must not exceed --max-connections "
                f"({args.max_connections}); excess connections would be rejected with 503"
            )
        if args.max_output_bytes < args.slow_reader_bytes + 256:
            parser.error(
                f"--max-output-bytes ({args.max_output_bytes}) must be at least --slow-reader-bytes "
                f"({args.slow_reader_bytes}) + 256 so /blob is queued for writing instead of being "
                "rejected with 503 'response too large'"
            )
        if args.hold_ms >= args.write_timeout_ms:
            print(
                "WARNING: --hold-ms >= --write-timeout-ms; the slow readers' write deadline will already "
                "have passed when probes start, so probes will not overlap active slow writers",
                file=sys.stderr,
                flush=True,
            )

    server_path = Path(args.server)
    if not server_path.is_file():
        parser.error(f"--server does not exist or is not a regular file: {args.server}")
    if not os.access(server_path, os.X_OK):
        parser.error(f"--server is not executable: {args.server}")
    args.server = str(server_path.resolve())

    outdir = Path(args.outdir)
    try:
        outdir.mkdir(parents=True, exist_ok=True)
    except OSError as exc:
        parser.error(f"cannot create --outdir {args.outdir}: {exc}")
    if not outdir.is_dir():
        parser.error(f"--outdir is not a directory: {args.outdir}")
    legacy_artifact = detect_phase0_artifacts(outdir)
    if legacy_artifact is not None:
        parser.error(
            f"--outdir {args.outdir} contains Phase 0 baseline artifacts ({legacy_artifact}); "
            "use a fresh directory so the Phase 0 evidence stays untouched"
        )
    args.outdir = str(outdir.resolve())
    return args


def main(argv: list[str]) -> int:
    args = parse_args(argv)
    server_path = Path(args.server)
    outdir = Path(args.outdir)
    print(
        f"http_server_bench {TOOL_VERSION}: scenario={args.scenario} backends={','.join(args.backends)} "
        f"server={server_path} outdir={outdir} trials={args.trials} timeout={args.timeout}s",
        flush=True,
    )

    if args.scenario == "normal":
        summary, per_backend = run_normal_scenario(args, server_path, outdir)
        summary_path, combined_path = write_summary_files(outdir, args.scenario, summary, per_backend)
        print_normal_summary(summary, summary_path)
    elif args.scenario == "slow-probe":
        summary, per_backend = run_slow_probe_scenario(args, server_path, outdir)
        summary_path, combined_path = write_summary_files(outdir, args.scenario, summary, per_backend)
        print_slow_probe_summary(summary, summary_path)
    else:
        summary, per_backend = run_slow_reader_scenario(args, server_path, outdir)
        summary_path, combined_path = write_summary_files(outdir, args.scenario, summary, per_backend)
        print_slow_reader_summary(summary, summary_path)
    print(f"combined_summary_json={combined_path}")
    for backend in args.backends:
        print(f"backend_summary_json[{backend}]={outdir / f'summary_{args.scenario}_{backend}.json'}")
    return 0 if summary.get("exit_ok") else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
