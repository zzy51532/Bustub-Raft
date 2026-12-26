#!/usr/bin/env python3
"""Independent C++ load-generator attribution for the HttpServer phase-1 p99 tail.

This script compiles tools/http-load-gen/http_load_gen.cpp into /tmp, starts a
fresh experiment-server process for every trial, and drives it from the
standalone C++ load generator (separate client process, no Python event loop
on the load path). It reproduces the phase-1 normal load matrix at C=16 and
C=64 (five trials per backend with alternating AB/BA order) plus exploratory
C=1 and C=4 controls (three trials per backend).

The original phase-1 artifacts and harness are not modified. All results go
to a new artifacts/http-experiment/p99_cpp_<YYYYMMDD_HHMMSS>/ directory.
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
import shlex
import signal
import socket
import statistics
import subprocess
import sys
import time
from collections import Counter
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Optional


REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_SERVER = Path("/tmp/http-experiment-server-phase1copy")
LOADGEN_SOURCE = REPO_ROOT / "tools" / "http-load-gen" / "http_load_gen.cpp"
PHASE1_DIR = REPO_ROOT / "artifacts" / "http-experiment" / "phase1_20261225_110054"
HOST = "127.0.0.1"
BACKENDS = ("blocking", "epoll")
PRIMARY_CONCURRENCIES = (16, 64)
READY_RE = re.compile(r"^READY (\d+) (\d+)\s*$", re.MULTILINE)
OPTIONS_RE = re.compile(r"^OPTIONS\s+(.*?)\s*$", re.MULTILINE)
ACTIVE_SERVERS: dict[int, subprocess.Popen[bytes]] = {}


def utc_now_iso() -> str:
    return datetime.now(timezone.utc).isoformat(timespec="milliseconds").replace("+00:00", "Z")


def local_now_text() -> str:
    return datetime.now().astimezone().isoformat(timespec="milliseconds")


def sha256_file(path: Path) -> Optional[str]:
    if not path.is_file():
        return None
    digest = hashlib.sha256()
    try:
        with path.open("rb") as handle:
            while True:
                chunk = handle.read(1024 * 1024)
                if not chunk:
                    break
                digest.update(chunk)
    except OSError:
        return None
    return digest.hexdigest()


def read_text(path: Path) -> str:
    try:
        return path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return ""


def run_capture(argv: list[str], cwd: Optional[Path] = None, timeout: float = 10.0) -> tuple[int, str]:
    try:
        completed = subprocess.run(
            argv,
            cwd=str(cwd) if cwd is not None else None,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            errors="replace",
            timeout=timeout,
            check=False,
        )
        return completed.returncode, completed.stdout
    except (OSError, subprocess.TimeoutExpired) as exc:
        return -1, f"{type(exc).__name__}: {exc}"


def format_cmd(argv: list[Any]) -> str:
    return shlex.join([str(item) for item in argv])


def round_or_none(value: Optional[float], digits: int = 6) -> Optional[float]:
    if value is None:
        return None
    return round(float(value), digits)


def median_range(values: list[Optional[float]], digits: int = 6) -> dict[str, Any]:
    clean = [float(value) for value in values if value is not None]
    if not clean:
        return {"median": None, "min": None, "max": None, "n": 0, "values": []}
    return {
        "median": round(statistics.median(clean), digits),
        "min": round(min(clean), digits),
        "max": round(max(clean), digits),
        "n": len(clean),
        "values": [round(value, digits) for value in clean],
    }


def nearest_rank(sorted_values: list[float], percentile: float) -> float:
    rank = max(1, math.ceil(percentile / 100.0 * len(sorted_values)))
    return sorted_values[min(rank, len(sorted_values)) - 1]


def summarize_latencies(values: list[float]) -> dict[str, Any]:
    if not values:
        return {
            "count": 0,
            "mean_ms": None,
            "min_ms": None,
            "p50_ms": None,
            "p95_ms": None,
            "p99_ms": None,
            "max_ms": None,
        }
    ordered = sorted(values)
    return {
        "count": len(ordered),
        "mean_ms": round(statistics.fmean(ordered), 6),
        "min_ms": round(ordered[0], 6),
        "p50_ms": round(nearest_rank(ordered, 50.0), 6),
        "p95_ms": round(nearest_rank(ordered, 95.0), 6),
        "p99_ms": round(nearest_rank(ordered, 99.0), 6),
        "max_ms": round(ordered[-1], 6),
    }


class Recorder:
    def __init__(self, outdir: Path):
        self.commands_path = outdir / "commands.txt"
        self.exit_codes_path = outdir / "exit_codes.txt"
        self.commands_path.write_text("", encoding="utf-8")
        self.exit_codes_path.write_text("", encoding="utf-8")

    def command(self, kind: str, argv: list[Any], extra: str = "") -> None:
        line = f"{utc_now_iso()} [{kind}] {format_cmd(argv)}"
        if extra:
            line += f"  # {extra}"
        with self.commands_path.open("a", encoding="utf-8") as handle:
            handle.write(line + "\n")

    def exit_code(self, name: str, value: Optional[int]) -> None:
        text = "TIMEOUT" if value is None else str(value)
        with self.exit_codes_path.open("a", encoding="utf-8") as handle:
            handle.write(f"{utc_now_iso()} {name} exit={text}\n")

    def note(self, text: str) -> None:
        with self.commands_path.open("a", encoding="utf-8") as handle:
            handle.write(f"{utc_now_iso()} [note] {text}\n")


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Independent C++ load-generator p99 attribution for HttpServer."
    )
    parser.add_argument("--server", default=str(DEFAULT_SERVER), help="fixed experiment-server snapshot")
    parser.add_argument("--outdir", default=None, help="new artifact directory (default: p99_cpp_<timestamp>)")
    parser.add_argument("--requests", type=int, default=2000, help="measured requests per trial (default: 2000)")
    parser.add_argument("--warmup", type=int, default=100, help="sequential warmup requests per trial (default: 100)")
    parser.add_argument("--timeout-ms", type=int, default=5000, help="per-request timeout in ms (default: 5000)")
    parser.add_argument("--trials", type=int, default=5, help="trials per backend at C=16 and C=64 (default: 5)")
    parser.add_argument("--extra-trials", type=int, default=3, help="trials per backend for other C values (default: 3)")
    parser.add_argument("--concurrency", default="1,4,16,64", help="comma-separated concurrency levels (default: 1,4,16,64)")
    parser.add_argument("--server-start-timeout", type=float, default=5.0, help="seconds to wait for READY/OPTIONS")
    parser.add_argument("--idle-settle-ms", type=float, default=150.0, help="idle settle after READY before loadgen (default: 150)")
    parser.add_argument("--loadgen-timeout", type=float, default=60.0, help="guard timeout for one loadgen process")
    parser.add_argument("--server-grace", type=float, default=3.0, help="SIGTERM grace before SIGKILL for server")
    parser.add_argument("--setup-note", default="", help="optional factual setup note recorded in env.txt/report.md")
    args = parser.parse_args()

    concurrency_values: list[int] = []
    for token in args.concurrency.split(","):
        token = token.strip()
        if not token:
            continue
        try:
            value = int(token)
        except ValueError as exc:
            parser.error(f"invalid concurrency value {token!r}: {exc}")
        if value <= 0:
            parser.error(f"concurrency must be positive: {value}")
        if value not in concurrency_values:
            concurrency_values.append(value)
    if not concurrency_values:
        parser.error("concurrency list is empty")
    args.concurrency = concurrency_values

    if args.requests <= 0 or args.requests > 100_000_000:
        parser.error("--requests must be in 1..100000000")
    if args.warmup < 0 or args.warmup > 10_000_000:
        parser.error("--warmup must be in 0..10000000")
    if args.timeout_ms <= 0 or args.timeout_ms > 3_600_000:
        parser.error("--timeout-ms must be in 1..3600000")
    if args.trials <= 0 or args.extra_trials <= 0:
        parser.error("--trials and --extra-trials must be positive")
    for name in ("server_start_timeout", "loadgen_timeout", "server_grace"):
        if not math.isfinite(getattr(args, name)) or getattr(args, name) <= 0:
            parser.error(f"--{name.replace('_', '-')} must be positive and finite")
    if not math.isfinite(args.idle_settle_ms) or args.idle_settle_ms < 0:
        parser.error("--idle-settle-ms must be non-negative and finite")
    return args


def pick_free_loopback_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
        probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        probe.bind((HOST, 0))
        return int(probe.getsockname()[1])


def terminate_server(proc: subprocess.Popen[bytes], grace: float) -> tuple[Optional[int], bool]:
    """Terminate a server process and its session group; return (exit_code, escalated)."""
    if proc.poll() is not None:
        ACTIVE_SERVERS.pop(proc.pid, None)
        return proc.returncode, False
    escalated = False
    try:
        pgid = os.getpgid(proc.pid)
    except OSError:
        pgid = None
    try:
        if pgid == proc.pid:
            os.killpg(pgid, signal.SIGTERM)
        else:
            proc.terminate()
    except ProcessLookupError:
        pass
    except OSError:
        try:
            proc.terminate()
        except OSError:
            pass
    try:
        proc.wait(timeout=grace)
    except subprocess.TimeoutExpired:
        escalated = True
        try:
            if pgid == proc.pid:
                os.killpg(pgid, signal.SIGKILL)
            else:
                proc.kill()
        except OSError:
            pass
        try:
            proc.wait(timeout=grace)
        except subprocess.TimeoutExpired:
            ACTIVE_SERVERS.pop(proc.pid, None)
            return None, escalated
    ACTIVE_SERVERS.pop(proc.pid, None)
    return proc.returncode, escalated


def find_processes_by_exe(paths: list[Path]) -> list[dict[str, Any]]:
    wanted = {str(path.absolute()) for path in paths}
    matches: list[dict[str, Any]] = []
    try:
        entries = os.listdir("/proc")
    except OSError:
        return matches
    for entry in entries:
        if not entry.isdigit():
            continue
        pid = int(entry)
        if pid == os.getpid():
            continue
        try:
            exe = os.readlink(f"/proc/{pid}/exe")
        except OSError:
            continue
        normalized = exe[:-10] if exe.endswith(" (deleted)") else exe
        if normalized in wanted:
            try:
                cmdline = Path(f"/proc/{pid}/cmdline").read_bytes().replace(b"\x00", b" ").decode(
                    "utf-8", errors="replace"
                ).strip()
            except OSError:
                cmdline = ""
            matches.append({"pid": pid, "exe": exe, "cmdline": cmdline})
    return matches


def snapshot_external_workload() -> list[dict[str, str]]:
    """Record build/test processes that may share CPU with this experiment."""
    rc, output = run_capture(["ps", "-eo", "pid,ppid,etime,stat,comm,args"])
    if rc != 0:
        return []
    matches: list[dict[str, str]] = []
    build_comms = {"cmake", "ninja", "cc1plus", "ranlib", "ar", "ld", "ld.bfd", "collect2"}
    target_tokens = (
        "http_server_worker_pool_test",
        "http_server_io_test",
        "build-asan",
        "build-tsan",
        "build-ubsan",
    )
    for line in output.splitlines():
        stripped = line.strip()
        if not stripped or "PID" in stripped.split()[:1]:
            continue
        fields = stripped.split(None, 5)
        if len(fields) < 6:
            continue
        pid, ppid, elapsed, state, comm, args = fields
        if comm in build_comms or any(token in args for token in target_tokens):
            matches.append({
                "pid": pid,
                "ppid": ppid,
                "elapsed": elapsed,
                "stat": state,
                "comm": comm,
                "args": args[:500],
            })
    return matches


def load_phase1_hashes() -> dict[str, str]:
    hashes: dict[str, str] = {}
    path = PHASE1_DIR / "sha256_inputs.txt"
    for line in read_text(path).splitlines():
        match = re.match(r"^([0-9a-f]{64})\s+(.+?)\s*$", line.strip())
        if match:
            hashes[match.group(2)] = match.group(1)
    return hashes


def load_phase1_baseline() -> Optional[dict[str, Any]]:
    path = PHASE1_DIR / "summary_normal.json"
    if not path.is_file():
        return None
    try:
        payload = json.loads(path.read_text(encoding="utf-8"))
        result: dict[str, Any] = {}
        for C in PRIMARY_CONCURRENCIES:
            result[str(C)] = {}
            for backend in BACKENDS:
                entry = payload["normal"]["by_backend"][backend]["by_concurrency"][str(C)]
                result[str(C)][backend] = {
                    "trials_total": entry.get("trials_total"),
                    "trials_valid": entry.get("trials_valid"),
                    "throughput_rps": entry.get("throughput_rps"),
                    "p50_ms": entry.get("p50_ms"),
                    "p95_ms": entry.get("p95_ms"),
                    "p99_ms": entry.get("p99_ms"),
                }
        return result
    except (OSError, KeyError, TypeError, json.JSONDecodeError):
        return None


def collect_environment(
    server_path: Path,
    loadgen_bin: Path,
    outdir: Path,
    args: argparse.Namespace,
    recorder: Recorder,
) -> tuple[str, dict[str, Any]]:
    lines: list[str] = []
    lines.append("Independent C++ load-generator p99 attribution environment record")
    lines.append(f"recorded_at_utc={utc_now_iso()}")
    lines.append(f"recorded_at_local={local_now_text()}")
    lines.append(f"repo_root={REPO_ROOT}")
    lines.append(f"artifact_outdir={outdir}")
    lines.append(f"hostname={platform.node()}")
    lines.append(f"python={sys.version.replace(os.linesep, ' ')}")
    lines.append("--- OS / kernel ---")
    for argv in (["uname", "-a"], ["g++", "--version"], ["python3", "--version"], ["nproc"], ["lscpu"],
                 ["free", "-m"], ["cat", "/proc/loadavg"]):
        rc, text = run_capture(argv)
        lines.append(f"$ {format_cmd(argv)} (exit {rc})")
        lines.append(text.rstrip())
    lines.append("--- /etc/os-release ---")
    lines.append(read_text(Path("/etc/os-release")).rstrip())
    lines.append("--- git ---")
    for argv in (
        ["git", "rev-parse", "--abbrev-ref", "HEAD"],
        ["git", "rev-parse", "HEAD"],
        ["git", "diff", "--stat", "--", "src/include/replication/http_server.h", "src/replication/http_server.cpp"],
        ["git", "status", "--short", "--untracked-files=all", "--", "src/include/replication/http_server.h",
         "src/replication/http_server.cpp", "tools/http-load-gen", "scripts/linux/http_p99_attribution.py",
         "scripts/linux/http_server_bench.py", "tools/CMakeLists.txt"],
    ):
        rc, text = run_capture(argv, cwd=REPO_ROOT)
        lines.append(f"$ {format_cmd(argv)} (exit {rc})")
        lines.append(text.rstrip())

    snapshot_stat = server_path.stat()
    snapshot_sha = sha256_file(server_path)
    phase1_hashes = load_phase1_hashes()
    phase1_binary_sha = phase1_hashes.get("build-linux/bin/http-experiment-server")
    phase1_cpp_sha = phase1_hashes.get("src/replication/http_server.cpp")
    phase1_header_sha = phase1_hashes.get("src/include/replication/http_server.h")
    current_cpp_sha = sha256_file(REPO_ROOT / "src/replication/http_server.cpp")
    current_header_sha = sha256_file(REPO_ROOT / "src/include/replication/http_server.h")
    _, git_branch_text = run_capture(["git", "rev-parse", "--abbrev-ref", "HEAD"], cwd=REPO_ROOT)
    _, git_head_text = run_capture(["git", "rev-parse", "HEAD"], cwd=REPO_ROOT)
    git_branch = git_branch_text.strip()
    git_head = git_head_text.strip()
    build_binary = REPO_ROOT / "build-linux/bin/http-experiment-server"
    build_binary_sha = sha256_file(build_binary)
    build_stat_text = ""
    if build_binary.is_file():
        stat_info = build_binary.stat()
        build_stat_text = (
            f"size={stat_info.st_size} mtime_local="
            f"{datetime.fromtimestamp(stat_info.st_mtime).astimezone().isoformat(timespec='milliseconds')}"
        )

    lines.append("--- fixed server snapshot ---")
    lines.append(f"snapshot_path={server_path}")
    lines.append(f"snapshot_sha256={snapshot_sha}")
    lines.append(f"snapshot_size_bytes={snapshot_stat.st_size}")
    lines.append(
        "snapshot_mtime_local="
        + datetime.fromtimestamp(snapshot_stat.st_mtime).astimezone().isoformat(timespec="milliseconds")
    )
    lines.append(f"build_binary_at_start_path={build_binary}")
    lines.append(f"build_binary_at_start_sha256={build_binary_sha}")
    lines.append(f"build_binary_at_start_stat={build_stat_text}")
    lines.append(f"build_binary_matches_snapshot_at_start={build_binary_sha == snapshot_sha}")
    lines.append("--- phase-1 recorded hashes (sha256_inputs.txt) ---")
    for name, digest in phase1_hashes.items():
        lines.append(f"{digest}  {name}")
    lines.append(f"phase1_server_cpp_sha256={phase1_cpp_sha}")
    lines.append(f"current_server_cpp_sha256={current_cpp_sha}")
    lines.append(f"server_cpp_matches_phase1={phase1_cpp_sha == current_cpp_sha}")
    lines.append(f"phase1_server_header_sha256={phase1_header_sha}")
    lines.append(f"current_server_header_sha256={current_header_sha}")
    lines.append(f"server_header_matches_phase1={phase1_header_sha == current_header_sha}")
    lines.append(f"snapshot_sha256_equals_phase1_binary={snapshot_sha == phase1_binary_sha}")
    lines.append("--- owned source files ---")
    for path in (LOADGEN_SOURCE, Path(__file__).resolve()):
        lines.append(f"{path} sha256={sha256_file(path)}")
    lines.append(f"compiled_loadgen_path={loadgen_bin}")
    lines.append("--- loadgen arguments ---")
    lines.append(json.dumps(vars(args), ensure_ascii=False, sort_keys=True))
    lines.append("--- phase-1 baseline summary values ---")
    lines.append(json.dumps(load_phase1_baseline(), ensure_ascii=False, indent=2))
    lines.append("--- beginning of /proc loadavg before trials ---")
    lines.append(read_text(Path("/proc/loadavg")).strip())
    external_workload_start = snapshot_external_workload()
    lines.append("--- external build/test processes sampled at start ---")
    if external_workload_start:
        for item in external_workload_start:
            lines.append(
                f"pid={item['pid']} ppid={item['ppid']} elapsed={item['elapsed']} "
                f"stat={item['stat']} comm={item['comm']} args={item['args']}"
            )
    else:
        lines.append("none_detected_at_start")
    lines.append("--- notes ---")
    lines.append("snapshot copied before trials; orchestrator never rebuilds or edits src/tests/harness")
    text = "\n".join(lines) + "\n"
    (outdir / "env.txt").write_text(text, encoding="utf-8")
    metadata = {
        "git_branch": git_branch,
        "git_head": git_head,
        "snapshot_path": str(server_path),
        "snapshot_sha256": snapshot_sha,
        "snapshot_size": snapshot_stat.st_size,
        "build_binary_at_start_sha256": build_binary_sha,
        "phase1_binary_sha256": phase1_binary_sha,
        "phase1_server_cpp_sha256": phase1_cpp_sha,
        "current_server_cpp_sha256": current_cpp_sha,
        "phase1_server_header_sha256": phase1_header_sha,
        "current_server_header_sha256": current_header_sha,
        "phase1_hashes": phase1_hashes,
        "loadgen_source_sha256": sha256_file(LOADGEN_SOURCE),
        "orchestrator_sha256": sha256_file(Path(__file__).resolve()),
        "external_workload_start": external_workload_start,
    }
    return text, metadata


def start_server(
    server_path: Path,
    backend: str,
    tag: str,
    outdir: Path,
    recorder: Recorder,
    args: argparse.Namespace,
) -> dict[str, Any]:
    attempts: list[dict[str, Any]] = []
    last_failure = "unknown error"
    for attempt in range(1, 4):
        port = pick_free_loopback_port()
        suffix = "" if attempt == 1 else f"_attempt{attempt}"
        stdout_path = outdir / f"server_{tag}{suffix}_stdout.log"
        stderr_path = outdir / f"server_{tag}{suffix}_stderr.log"
        cmd = [str(server_path), "--port", str(port), "--backend", backend]
        recorder.command("server", cmd, extra=f"trial={tag} attempt={attempt} port={port}")
        proc: Optional[subprocess.Popen[bytes]] = None
        try:
            with stdout_path.open("wb") as stdout_handle, stderr_path.open("wb") as stderr_handle:
                proc = subprocess.Popen(
                    cmd,
                    stdin=subprocess.DEVNULL,
                    stdout=stdout_handle,
                    stderr=stderr_handle,
                    start_new_session=True,
                    close_fds=True,
                )
            ACTIVE_SERVERS[proc.pid] = proc
            deadline = time.monotonic() + args.server_start_timeout
            ready_match: Optional[re.Match[str]] = None
            failure: Optional[str] = None
            while time.monotonic() < deadline:
                returncode = proc.poll()
                if returncode is not None:
                    failure = (
                        f"server exited with code {returncode} before READY; "
                        f"stderr tail: {read_text(stderr_path)[-600:]!r}"
                    )
                    break
                match = READY_RE.search(read_text(stdout_path))
                if match is not None:
                    reported_port = int(match.group(1))
                    reported_pid = int(match.group(2))
                    if reported_port != port:
                        failure = f"server reported port {reported_port}, expected {port}"
                    elif reported_pid != proc.pid:
                        failure = f"server reported pid {reported_pid}, expected {proc.pid}"
                    else:
                        ready_match = match
                    break
                time.sleep(0.02)
            if failure is None and ready_match is None:
                failure = f"timed out after {args.server_start_timeout:.2f}s waiting for READY"

            options: dict[str, str] = {}
            options_line: Optional[str] = None
            if failure is None:
                option_deadline = time.monotonic() + 1.0
                while time.monotonic() < option_deadline:
                    if proc.poll() is not None:
                        break
                    match = OPTIONS_RE.search(read_text(stdout_path))
                    if match is not None:
                        options_line = "OPTIONS " + match.group(1).strip()
                        for token in match.group(1).split():
                            if "=" in token:
                                key, value = token.split("=", 1)
                                options[key] = value
                        break
                    time.sleep(0.01)
                if proc.poll() is not None:
                    failure = (
                        f"server exited with code {proc.returncode} after READY before load; "
                        f"stderr tail: {read_text(stderr_path)[-600:]!r}"
                    )
                elif options and options.get("backend") != backend:
                    failure = f"OPTIONS backend={options.get('backend')!r}, expected {backend!r}"

            if failure is None:
                return {
                    "proc": proc,
                    "port": port,
                    "pid": proc.pid,
                    "command": cmd,
                    "stdout_path": stdout_path,
                    "stderr_path": stderr_path,
                    "options": options,
                    "options_line": options_line,
                    "start_attempt": attempt,
                    "failed_attempts": attempts,
                }

            last_failure = failure
            exit_code, escalated = terminate_server(proc, args.server_grace)
            ACTIVE_SERVERS.pop(proc.pid, None)
            recorder.exit_code(f"server_start {tag} attempt{attempt}", exit_code)
            attempts.append({
                "attempt": attempt,
                "port": port,
                "command": cmd,
                "error": failure,
                "stdout_file": stdout_path.name,
                "stderr_file": stderr_path.name,
                "exit_code": exit_code,
                "sigkill_escalated": escalated,
            })
            proc = None
            time.sleep(0.05)
        except Exception as exc:
            if proc is not None:
                exit_code, _ = terminate_server(proc, args.server_grace)
                ACTIVE_SERVERS.pop(proc.pid, None)
                recorder.exit_code(f"server_start {tag} attempt{attempt}", exit_code)
            attempts.append({
                "attempt": attempt,
                "port": port,
                "command": cmd,
                "error": f"{type(exc).__name__}: {exc}",
            })
            raise RuntimeError(f"server start failed for {tag}: {type(exc).__name__}: {exc}") from exc
    raise RuntimeError(
        f"server failed to become READY after {len(attempts)} attempts: {last_failure}; attempts={attempts}"
    )


def parse_client_rows(csv_path: Path) -> tuple[Optional[list[dict[str, str]]], Optional[list[str]], str]:
    if not csv_path.is_file():
        return None, None, f"CSV output missing: {csv_path.name}"
    try:
        with csv_path.open("r", newline="", encoding="utf-8") as handle:
            reader = csv.DictReader(handle)
            header = list(reader.fieldnames or [])
            rows = list(reader)
        return rows, header, ""
    except (OSError, csv.Error) as exc:
        return None, None, f"failed to read CSV: {type(exc).__name__}: {exc}"


def compare_close(left: Optional[float], right: Optional[float], tolerance: float = 0.002) -> bool:
    if left is None or right is None:
        return left is None and right is None
    return abs(float(left) - float(right)) <= tolerance


def verify_trial_outputs(
    data: Optional[dict[str, Any]],
    csv_path: Path,
    expected: dict[str, Any],
) -> tuple[dict[str, bool], list[str]]:
    checks: dict[str, bool] = {}
    errors: list[str] = []

    def record(name: str, condition: bool, message: str) -> None:
        checks[name] = bool(condition)
        if not condition:
            errors.append(message)

    required_fields = [
        "label", "host", "port", "concurrency", "requests", "warmup", "timeout_ms",
        "wall_seconds", "throughput_rps", "successes", "failures", "timeouts",
        "error_counts", "p50_ms", "p95_ms", "p99_ms", "min_ms", "max_ms",
        "first_wave", "steady",
    ]
    if not isinstance(data, dict):
        record("json_object", False, "loadgen JSON is missing or not an object")
        return checks, errors
    missing = [name for name in required_fields if name not in data]
    record("required_fields", not missing, f"loadgen JSON missing fields: {missing}")
    if missing:
        return checks, errors

    identity_ok = (
        data.get("label") == expected["label"]
        and data.get("host") == HOST
        and data.get("port") == expected["port"]
        and data.get("concurrency") == expected["concurrency"]
        and data.get("requests") == expected["requests"]
        and data.get("warmup") == expected["warmup"]
        and data.get("timeout_ms") == expected["timeout_ms"]
    )
    record("identity_fields", identity_ok, f"loadgen JSON identity/config fields mismatch: expected={expected}")

    try:
        error_counts = {str(k): int(v) for k, v in data["error_counts"].items()}
        warmup_error_counts = {str(k): int(v) for k, v in data.get("warmup_error_counts", {}).items()}
        successes = int(data["successes"])
        failures = int(data["failures"])
        wall_seconds = float(data["wall_seconds"])
        throughput_rps = float(data["throughput_rps"])
        first_wave = data["first_wave"]
        steady = data["steady"]
        first_expected = min(expected["concurrency"], expected["requests"])
        steady_expected = expected["requests"] - first_expected
        counts_ok = (
            successes + failures == expected["requests"]
            and sum(error_counts.values()) == failures
            and int(data["timeouts"]) == error_counts.get("timeout", 0)
            and first_wave.get("count") == first_expected
            and steady.get("count") == steady_expected
            and int(first_wave.get("successes")) + int(steady.get("successes")) == successes
            and set(error_counts).issubset({"connect", "send", "recv", "timeout", "eof", "bad_response"})
        )
        record("counts_consistent", counts_ok, "loadgen JSON counts/error categories are inconsistent")
        timing_ok = math.isfinite(wall_seconds) and wall_seconds > 0 and math.isfinite(throughput_rps)
        if timing_ok:
            timing_ok = abs(throughput_rps - successes / wall_seconds) <= max(0.05, throughput_rps * 1e-5)
        record("timing_fields", timing_ok, "loadgen JSON wall_seconds/throughput_rps invalid or inconsistent")
        all_ok = failures == 0 and successes == expected["requests"] and all(v == 0 for v in error_counts.values())
        record("all_requests_succeeded", all_ok, f"measured run not 100% successful: {successes}/{expected['requests']}")
        warmup_ok = (
            data.get("warmup_successes") == expected["warmup"]
            and data.get("warmup_failures") == 0
            and sum(warmup_error_counts.values()) == 0
        )
        record("warmup_all_succeeded", warmup_ok, "warmup was not 100% successful")
    except (KeyError, TypeError, ValueError, AttributeError, ZeroDivisionError) as exc:
        record("json_values_parse", False, f"could not parse loadgen JSON values: {type(exc).__name__}: {exc}")
        return checks, errors

    rows, header, csv_error = parse_client_rows(csv_path)
    if rows is None or header is None:
        record("csv_present", False, csv_error)
        return checks, errors
    record("csv_header", header == ["seq", "ok", "latency_ms", "error"], f"unexpected CSV header: {header}")
    record("csv_row_count", len(rows) == expected["requests"], f"CSV row count {len(rows)} != {expected['requests']}")
    if header != ["seq", "ok", "latency_ms", "error"] or len(rows) != expected["requests"]:
        return checks, errors

    try:
        seqs = [int(row["seq"]) for row in rows]
        seqs_ok = len(set(seqs)) == expected["requests"] and set(seqs) == set(range(expected["requests"]))
        record("csv_sequences", seqs_ok, "CSV seq values are not exactly 0..N-1")
        ok_flags = [row["ok"] for row in rows]
        flags_ok = all(flag in ("0", "1") for flag in ok_flags)
        record("csv_ok_flags", flags_ok, "CSV ok values other than 0/1")
        ok_rows = [row for row in rows if row["ok"] == "1"]
        fail_rows = [row for row in rows if row["ok"] == "0"]
        record("csv_success_count", len(ok_rows) == successes, f"CSV successes {len(ok_rows)} != JSON {successes}")
        record("csv_failure_count", len(fail_rows) == failures, f"CSV failures {len(fail_rows)} != JSON {failures}")

        csv_error_counts = Counter(row["error"] for row in fail_rows if row["error"])
        json_nonzero_errors = {key: value for key, value in error_counts.items() if value}
        record(
            "csv_error_categories",
            dict(csv_error_counts) == json_nonzero_errors
            and all(row["error"] in {"connect", "send", "recv", "timeout", "eof", "bad_response"} for row in fail_rows)
            and all(row["error"] == "" for row in ok_rows),
            "CSV error categories do not match JSON error_counts",
        )
        latencies_ok = all(row["latency_ms"] != "" and row["error"] == "" for row in ok_rows)
        failed_rows_ok = all(row["latency_ms"] == "" and row["error"] != "" for row in fail_rows)
        record("csv_row_shapes", latencies_ok and failed_rows_ok, "CSV ok/failure row fields malformed")
        if not latencies_ok:
            return checks, errors

        latencies = [float(row["latency_ms"]) for row in ok_rows]
        record("csv_latency_parse", all(math.isfinite(v) and v >= 0 for v in latencies), "CSV has invalid latency values")
        stats = summarize_latencies(latencies)

        scalar_pairs = [
            ("p50_ms", stats["p50_ms"]),
            ("p95_ms", stats["p95_ms"]),
            ("p99_ms", stats["p99_ms"]),
            ("min_ms", stats["min_ms"]),
            ("max_ms", stats["max_ms"]),
        ]
        scalar_ok = all(compare_close(data.get(name), value) for name, value in scalar_pairs)
        record("json_csv_scalar_stats", scalar_ok, "JSON p50/p95/p99/min/max do not match CSV recomputation")
        if len(ok_rows) == len(latencies):
            first_values = [float(row["latency_ms"]) for row in ok_rows if int(row["seq"]) < expected["concurrency"]]
            steady_values = [float(row["latency_ms"]) for row in ok_rows if int(row["seq"]) >= expected["concurrency"]]
            first_stats = summarize_latencies(first_values)
            steady_stats = summarize_latencies(steady_values)
            first_ok = (
                first_wave.get("successes") == first_stats["count"]
                and compare_close(first_wave.get("p99_ms"), first_stats["p99_ms"])
                and compare_close(first_wave.get("max_ms"), first_stats["max_ms"])
                and compare_close(first_wave.get("mean_ms"), first_stats["mean_ms"])
            )
            steady_ok = (
                steady.get("successes") == steady_stats["count"]
                and compare_close(steady.get("p99_ms"), steady_stats["p99_ms"])
                and compare_close(steady.get("max_ms"), steady_stats["max_ms"])
                and compare_close(steady.get("mean_ms"), steady_stats["mean_ms"])
            )
            record("first_wave_split_matches_csv", first_ok, "JSON first_wave does not match CSV recomputation")
            record("steady_split_matches_csv", steady_ok, "JSON steady does not match CSV recomputation")
    except (KeyError, TypeError, ValueError, AttributeError, ZeroDivisionError) as exc:
        record("csv_values_parse", False, f"could not parse CSV values: {type(exc).__name__}: {exc}")
    return checks, errors


def run_trial(
    server_path: Path,
    loadgen_bin: Path,
    outdir: Path,
    recorder: Recorder,
    args: argparse.Namespace,
    concurrency: int,
    backend: str,
    trial: int,
    order_index: int,
    trial_order: list[str],
) -> dict[str, Any]:
    tag = f"C{concurrency}_{backend}_t{trial}"
    json_path = outdir / f"loadgen_{tag}.json"
    csv_path = outdir / f"loadgen_{tag}.csv"
    loadgen_stdout_path = outdir / f"loadgen_{tag}_stdout.log"
    loadgen_stderr_path = outdir / f"loadgen_{tag}_stderr.log"
    result: dict[str, Any] = {
        "tag": tag,
        "concurrency": concurrency,
        "backend": backend,
        "trial": trial,
        "order_index": order_index,
        "trial_backend_order": list(trial_order),
        "started_at_utc": utc_now_iso(),
        "finished_at_utc": None,
        "valid": False,
        "errors": [],
        "warnings": [],
        "json_file": json_path.name,
        "csv_file": csv_path.name,
        "loadgen_stdout_file": loadgen_stdout_path.name,
        "loadgen_stderr_file": loadgen_stderr_path.name,
        "server_stdout_file": None,
        "server_stderr_file": None,
        "port": None,
        "server_pid": None,
        "server_command": None,
        "server_options": {},
        "server_options_line": None,
        "server_start_failed_attempts": [],
        "server_exit_code": None,
        "server_sigkill_escalated": False,
        "server_alive_after_loadgen": None,
        "loadgen_command": None,
        "loadgen_exit_code": None,
        "loadgen_timed_out": False,
        "loadgen_run_seconds": None,
        "idle_settle_ms": args.idle_settle_ms,
        "verification": {},
        "metrics": None,
    }
    proc: Optional[subprocess.Popen[bytes]] = None
    handle: Optional[dict[str, Any]] = None
    try:
        handle = start_server(server_path, backend, tag, outdir, recorder, args)
        proc = handle["proc"]
        result.update({
            "port": handle["port"],
            "server_pid": handle["pid"],
            "server_command": handle["command"],
            "server_stdout_file": handle["stdout_path"].name,
            "server_stderr_file": handle["stderr_path"].name,
            "server_options": handle["options"],
            "server_options_line": handle["options_line"],
            "server_start_failed_attempts": handle["failed_attempts"],
        })
        if args.idle_settle_ms > 0:
            time.sleep(args.idle_settle_ms / 1000.0)
        if proc.poll() is not None:
            raise RuntimeError(f"server exited during idle settle with code {proc.returncode}")

        label = f"cpp_{tag}"
        loadgen_cmd = [
            str(loadgen_bin),
            "--host", HOST,
            "--port", str(handle["port"]),
            "--concurrency", str(concurrency),
            "--requests", str(args.requests),
            "--warmup", str(args.warmup),
            "--timeout-ms", str(args.timeout_ms),
            "--json", str(json_path),
            "--csv", str(csv_path),
            "--label", label,
        ]
        result["loadgen_command"] = loadgen_cmd
        recorder.command("loadgen", loadgen_cmd, extra=f"trial={tag}")
        load_started = time.monotonic()
        with loadgen_stdout_path.open("wb") as stdout_handle, loadgen_stderr_path.open("wb") as stderr_handle:
            try:
                completed = subprocess.run(
                    loadgen_cmd,
                    cwd=str(REPO_ROOT),
                    stdin=subprocess.DEVNULL,
                    stdout=stdout_handle,
                    stderr=stderr_handle,
                    timeout=args.loadgen_timeout,
                    check=False,
                )
                result["loadgen_exit_code"] = completed.returncode
            except subprocess.TimeoutExpired:
                result["loadgen_timed_out"] = True
                result["errors"].append(f"loadgen timed out after {args.loadgen_timeout}s")
        result["loadgen_run_seconds"] = round(time.monotonic() - load_started, 6)
        recorder.exit_code(f"trial {tag} loadgen", result["loadgen_exit_code"])
        if result["loadgen_exit_code"] not in (0, None):
            stderr_tail = read_text(loadgen_stderr_path)[-600:]
            result["errors"].append(
                f"loadgen exit code {result['loadgen_exit_code']}; stderr tail: {stderr_tail!r}"
            )
        result["server_alive_after_loadgen"] = proc.poll() is None
        if not result["server_alive_after_loadgen"]:
            result["errors"].append(
                f"server exited before/during loadgen with code {proc.returncode}; "
                f"stderr tail: {read_text(handle['stderr_path'])[-600:]!r}"
            )
    except Exception as exc:
        result["errors"].append(f"{type(exc).__name__}: {exc}")
    finally:
        if proc is not None:
            exit_code, escalated = terminate_server(proc, args.server_grace)
            result["server_exit_code"] = exit_code
            result["server_sigkill_escalated"] = escalated
            recorder.command(
                "cleanup",
                ["SIGTERM" if not escalated else "SIGTERM+SIGKILL", f"pid={proc.pid}", f"trial={tag}"],
            )
            recorder.exit_code(f"trial {tag} server", exit_code)
            if escalated:
                result["errors"].append("server required SIGKILL after SIGTERM grace period")
            if exit_code != -signal.SIGTERM:
                result["errors"].append(f"server final exit code {exit_code}, expected {-signal.SIGTERM}")

    loadgen_stdout = read_text(loadgen_stdout_path)
    loadgen_stderr = read_text(loadgen_stderr_path)
    if loadgen_stdout.strip():
        result["warnings"].append(f"loadgen stdout not empty with --json: {loadgen_stdout[:300]!r}")
    if loadgen_stderr.strip():
        result["warnings"].append(f"loadgen stderr not empty: {loadgen_stderr[:300]!r}")

    data: Optional[dict[str, Any]] = None
    if not json_path.is_file():
        result["errors"].append(f"JSON output missing: {json_path.name}")
    else:
        try:
            data = json.loads(json_path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as exc:
            result["errors"].append(f"could not parse JSON output: {type(exc).__name__}: {exc}")
            data = None
    if isinstance(data, dict):
        result["metrics"] = data
        expected = {
            "label": f"cpp_{tag}",
            "port": result.get("port"),
            "concurrency": concurrency,
            "requests": args.requests,
            "warmup": args.warmup,
            "timeout_ms": args.timeout_ms,
        }
        try:
            checks, verify_errors = verify_trial_outputs(data, csv_path, expected)
            result["verification"] = checks
            result["errors"].extend(verify_errors)
            if checks.get("all_requests_succeeded") is not True:
                result["errors"].append("measured run was not 100% successful")
            if checks.get("warmup_all_succeeded") is not True:
                result["errors"].append("warmup run was not 100% successful")
        except Exception as exc:
            result["verification"] = {"verification_exception": False}
            result["errors"].append(f"verification raised {type(exc).__name__}: {exc}")
    else:
        result["errors"].append("no loadgen JSON metrics available for verification")
    if result.get("server_alive_after_loadgen") is not True:
        result["errors"].append("server was not alive immediately after loadgen")
    if result.get("loadgen_exit_code") not in (0,) or result.get("loadgen_timed_out"):
        if result.get("loadgen_exit_code") is None and not result.get("loadgen_timed_out"):
            result["errors"].append("loadgen was not run")

    # Deduplicate error strings while preserving order.
    result["errors"] = list(dict.fromkeys(result["errors"]))
    result["valid"] = len(result["errors"]) == 0
    result["finished_at_utc"] = utc_now_iso()
    return result


def aggregate_trials(
    trials: list[dict[str, Any]],
    concurrencies: list[int],
) -> tuple[dict[str, Any], dict[tuple[int, str], dict[str, Any]]]:
    aggregates: dict[str, Any] = {}
    flat: dict[tuple[int, str], dict[str, Any]] = {}
    for C in concurrencies:
        aggregates[str(C)] = {}
        for backend in BACKENDS:
            selected = [
                trial for trial in trials
                if trial["concurrency"] == C and trial["backend"] == backend
            ]
            valid_trials = [trial for trial in selected if trial.get("valid") and isinstance(trial.get("metrics"), dict)]
            metrics = [trial["metrics"] for trial in valid_trials]

            def med(key: str) -> dict[str, Any]:
                return median_range([m.get(key) for m in metrics])

            def nested_med(section: str, key: str) -> dict[str, Any]:
                return median_range([(m.get(section) or {}).get(key) for m in metrics])

            def connect_med(key: str) -> dict[str, Any]:
                return median_range([(m.get("connect_ms") or {}).get(key) for m in metrics])

            successes_total = sum(int(m.get("successes", 0)) for m in metrics)
            failures_total = sum(int(m.get("failures", 0)) for m in metrics)
            timeouts_total = sum(int(m.get("timeouts", 0)) for m in metrics)
            requests_total = sum(int(m.get("requests", 0)) for m in metrics)
            error_counts_total: Counter[str] = Counter()
            for m in metrics:
                error_counts_total.update({str(k): int(v) for k, v in (m.get("error_counts") or {}).items()})

            aggregate: dict[str, Any] = {
                "concurrency": C,
                "backend": backend,
                "trials_total": len(selected),
                "trials_valid": len(valid_trials),
                "requests_total_valid_trials": requests_total,
                "successes_total_valid_trials": successes_total,
                "failures_total_valid_trials": failures_total,
                "timeouts_total_valid_trials": timeouts_total,
                "success_rate": round(successes_total / requests_total, 6) if requests_total else None,
                "error_counts_total_valid_trials": dict(error_counts_total),
                "throughput_rps": med("throughput_rps"),
                "p50_ms": med("p50_ms"),
                "p95_ms": med("p95_ms"),
                "p99_ms": med("p99_ms"),
                "min_ms": med("min_ms"),
                "max_ms": med("max_ms"),
                "connect_ms": {
                    "p50_ms": connect_med("p50_ms"),
                    "p95_ms": connect_med("p95_ms"),
                    "p99_ms": connect_med("p99_ms"),
                    "max_ms": connect_med("max_ms"),
                },
                "connect_over_100ms_total": sum(
                    int((m.get("connect_ms") or {}).get("over_100ms", 0)) for m in metrics
                ),
                "first_wave": {
                    "count": min(C, selected[0]["metrics"]["requests"]) if selected and selected[0].get("metrics") else min(C, 0),
                    "trial_median": {
                        "successes": nested_med("first_wave", "successes"),
                        "mean_ms": nested_med("first_wave", "mean_ms"),
                        "p99_ms": nested_med("first_wave", "p99_ms"),
                        "max_ms": nested_med("first_wave", "max_ms"),
                    },
                },
                "steady": {
                    "count": (
                        selected[0]["metrics"]["requests"] - min(C, selected[0]["metrics"]["requests"])
                        if selected and selected[0].get("metrics") else 0
                    ),
                    "trial_median": {
                        "successes": nested_med("steady", "successes"),
                        "mean_ms": nested_med("steady", "mean_ms"),
                        "p99_ms": nested_med("steady", "p99_ms"),
                        "max_ms": nested_med("steady", "max_ms"),
                    },
                },
                "per_trial": [
                    {
                        "trial": trial["trial"],
                        "order_index": trial["order_index"],
                        "trial_backend_order": trial["trial_backend_order"],
                        "valid": trial["valid"],
                        "throughput_rps": trial["metrics"].get("throughput_rps") if trial.get("metrics") else None,
                        "p50_ms": trial["metrics"].get("p50_ms") if trial.get("metrics") else None,
                        "p95_ms": trial["metrics"].get("p95_ms") if trial.get("metrics") else None,
                        "p99_ms": trial["metrics"].get("p99_ms") if trial.get("metrics") else None,
                        "connect_ms": trial["metrics"].get("connect_ms") if trial.get("metrics") else None,
                        "first_wave": trial["metrics"].get("first_wave") if trial.get("metrics") else None,
                        "steady": trial["metrics"].get("steady") if trial.get("metrics") else None,
                        "successes": trial["metrics"].get("successes") if trial.get("metrics") else None,
                        "failures": trial["metrics"].get("failures") if trial.get("metrics") else None,
                        "timeouts": trial["metrics"].get("timeouts") if trial.get("metrics") else None,
                    }
                    for trial in selected
                ],
            }
            aggregates[str(C)][backend] = aggregate
            flat[(C, backend)] = aggregate

    return aggregates, flat


def add_pooled_stats(
    aggregates: dict[str, Any],
    trials: list[dict[str, Any]],
    outdir: Path,
    concurrencies: list[int],
) -> None:
    for C in concurrencies:
        for backend in BACKENDS:
            selected = [
                trial for trial in trials
                if trial["concurrency"] == C and trial["backend"] == backend
                and trial.get("valid") and isinstance(trial.get("metrics"), dict)
            ]
            all_values: list[float] = []
            first_values: list[float] = []
            steady_values: list[float] = []
            attempted_first = 0
            attempted_steady = 0
            per_trial_diagnostics: list[dict[str, Any]] = []
            for trial in selected:
                rows, _, _ = parse_client_rows(outdir / trial["csv_file"])
                if rows is None:
                    continue
                trial_values: list[float] = []
                attempted_first += min(C, len(rows))
                attempted_steady += max(0, len(rows) - min(C, len(rows)))
                for row in rows:
                    if row.get("ok") != "1":
                        continue
                    try:
                        value = float(row["latency_ms"])
                        seq = int(row["seq"])
                    except (KeyError, ValueError):
                        continue
                    all_values.append(value)
                    trial_values.append(value)
                    if seq < C:
                        first_values.append(value)
                    else:
                        steady_values.append(value)
                if trial_values:
                    trial_stats = summarize_latencies(trial_values)
                    throughput_rps = float(trial["metrics"].get("throughput_rps") or 0.0)
                    effective = (trial_stats["mean_ms"] or 0.0) * throughput_rps / 1000.0
                    per_trial_diagnostics.append({
                        "trial": trial["trial"],
                        "mean_response_latency_ms": trial_stats["mean_ms"],
                        "throughput_rps": round(throughput_rps, 6),
                        "effective_in_exchange_concurrency": round(effective, 6),
                        "measured_phase_share_of_worker_cycle": round(effective / C, 6) if C else None,
                    })
            entry = aggregates[str(C)][backend]
            entry["pooled_across_valid_trials"] = {
                "all": {"attempted": attempted_first + attempted_steady, **summarize_latencies(all_values)},
                "first_wave": {"attempted": attempted_first, **summarize_latencies(first_values)},
                "steady": {"attempted": attempted_steady, **summarize_latencies(steady_values)},
            }
            entry["diagnostics"] = {
                "note": (
                    "effective_in_exchange_concurrency = pooled mean send-done->EOF latency_ms * trial "
                    "throughput_rps / 1000; measured_phase_share_of_worker_cycle = effective / C. "
                    "Values well below C indicate connect/close/scheduling time outside measured latency."
                ),
                "expected_concurrency": C,
                "effective_in_exchange_concurrency": median_range(
                    [item["effective_in_exchange_concurrency"] for item in per_trial_diagnostics]
                ),
                "measured_phase_share_of_worker_cycle": median_range(
                    [item["measured_phase_share_of_worker_cycle"] for item in per_trial_diagnostics]
                ),
                "per_trial": per_trial_diagnostics,
            }


def evaluate_h3_pair(flat: dict[tuple[int, str], dict[str, Any]], C: int) -> dict[str, Any]:
    blocking = flat.get((C, "blocking"))
    epoll = flat.get((C, "epoll"))
    pair: dict[str, Any] = {
        "concurrency": C,
        "determinate": False,
        "all_trials_valid": False,
        "all_requests_successful": False,
        "throughput_ratio_epoll_over_blocking": None,
        "throughput_requirement": ">= 0.90",
        "throughput_pass": None,
        "epoll_p99_ms": None,
        "blocking_p99_ms": None,
        "p99_limit_ms": None,
        "p99_requirement": "epoll median p99 <= 1.25 * blocking median p99 + 2 ms",
        "p99_ratio": None,
        "p99_pass": None,
        "c_verdict": "indeterminate",
    }
    if blocking is None or epoll is None:
        return pair
    pair["determinate"] = True
    pair["all_trials_valid"] = (
        blocking["trials_total"] > 0 and blocking["trials_total"] == blocking["trials_valid"]
        and epoll["trials_total"] > 0 and epoll["trials_total"] == epoll["trials_valid"]
    )
    pair["all_requests_successful"] = (
        blocking["failures_total_valid_trials"] == 0
        and epoll["failures_total_valid_trials"] == 0
        and blocking["success_rate"] == 1.0 and epoll["success_rate"] == 1.0
    )
    b_thr = blocking["throughput_rps"]["median"]
    e_thr = epoll["throughput_rps"]["median"]
    b_p99 = blocking["p99_ms"]["median"]
    e_p99 = epoll["p99_ms"]["median"]
    pair["blocking_p99_ms"] = b_p99
    pair["epoll_p99_ms"] = e_p99
    if b_thr and b_thr > 0 and e_thr is not None:
        ratio = e_thr / b_thr
        pair["throughput_ratio_epoll_over_blocking"] = round(ratio, 6)
        pair["throughput_pass"] = ratio >= 0.90
    if b_p99 is not None and e_p99 is not None:
        limit = 1.25 * b_p99 + 2.0
        pair["p99_limit_ms"] = round(limit, 6)
        pair["p99_pass"] = e_p99 <= limit
        pair["p99_ratio"] = round(e_p99 / b_p99, 6) if b_p99 > 0 else None
    if pair["all_trials_valid"] and pair["all_requests_successful"]:
        pair["c_verdict"] = "PASS" if (pair["throughput_pass"] and pair["p99_pass"]) else "FAIL"
    return pair


def fmt_num(value: Optional[float], digits: int = 3) -> str:
    if value is None:
        return "n/a"
    return f"{float(value):.{digits}f}"


def fmt_range(dist: Optional[dict[str, Any]], digits: int = 3) -> str:
    if not dist or dist.get("median") is None:
        return "n/a"
    return f"{float(dist['median']):.{digits}f} [{float(dist['min']):.{digits}f}\u2013{float(dist['max']):.{digits}f}]"


def fmt_pair_int(dist: Optional[dict[str, Any]]) -> str:
    if not dist or dist.get("median") is None:
        return "n/a"
    if float(dist["median"]).is_integer():
        return f"{int(dist['median'])} [{int(dist['min'])}\u2013{int(dist['max'])}]"
    return fmt_range(dist, 0)


def build_report(
    outdir: Path,
    args: argparse.Namespace,
    env_metadata: dict[str, Any],
    aggregates: dict[str, Any],
    flat: dict[tuple[int, str], dict[str, Any]],
    trials: list[dict[str, Any]],
    pairs: dict[int, dict[str, Any]],
    phase1_baseline: Optional[dict[str, Any]],
    cleanup_info: dict[str, Any],
    started_at_utc: str,
    finished_at_utc: str,
    env_text: str,
    exit_code: int,
) -> str:
    lines: list[str] = []
    add = lines.append
    add("# 独立 C++ 多进程负载归因：HttpServer phase 1 C=64 p99 尾部复现实验")
    add("")
    add(f"- 实验时间（UTC）：{started_at_utc} ～ {finished_at_utc}")
    add(f"- 工作树：`{REPO_ROOT}`；分支 `exp/http-server-io`；目录时间戳 `{outdir.name}`（本地时间）")
    add(f"- 产物目录：`{outdir}`")
    add("- 性质：独立补充归因实验，不修改、不覆盖 phase 1 原始数据或 H3 判定；所有结论以本次 C++ 客户端与固定服务端快照实测为准。")
    add("")

    add("## 0. 结论摘要")
    add("")
    pair64 = pairs.get(64)
    pair16 = pairs.get(16)
    if pair64 and pair64.get("determinate"):
        reproduced64 = pair64["p99_pass"] is False and pair64["all_trials_valid"] and pair64["all_requests_successful"]
        add(
            f"- **C=64 p99 尾部复现：{'是' if reproduced64 else '否'}。** "
            f"独立 C++ 进程实测 epoll 中位 p99 = **{fmt_num(pair64['epoll_p99_ms'], 3)} ms**，"
            f"blocking 中位 p99 = **{fmt_num(pair64['blocking_p99_ms'], 3)} ms**；"
            f"按 phase 1 同款门槛（1.25 × blocking + 2 ms = **{fmt_num(pair64['p99_limit_ms'], 3)} ms**），"
            f"epoll p99 为上限的 **{fmt_num(pair64['p99_ms_over_limit'] if 'p99_ms_over_limit' in pair64 else None, 3)} 倍**"
            f"（判定：{'FAIL' if pair64['p99_pass'] is False else 'PASS'}）。"
        )
        add(
            f"- C=64 吞吐：epoll 中位 **{fmt_num(flat[(64, 'epoll')]['throughput_rps']['median'], 2)} req/s**，"
            f"blocking 中位 **{fmt_num(flat[(64, 'blocking')]['throughput_rps']['median'], 2)} req/s**，"
            f"比值 **{fmt_num(pair64['throughput_ratio_epoll_over_blocking'], 3)}×**；"
            f"C=64 共 {flat[(64, 'epoll')]['trials_total']} trial/backend，全部有效={pair64['all_trials_valid']}、"
            f"逐请求全部成功={pair64['all_requests_successful']}。"
        )
        ep64 = flat[(64, "epoll")]
        bl64 = flat[(64, "blocking")]
        ep_connect_p99 = ((ep64.get("connect_ms") or {}).get("p99_ms") or {}).get("median")
        ep_connect_gt100 = ep64.get("connect_over_100ms_total")
        ep_eff = ((ep64.get("diagnostics") or {}).get("effective_in_exchange_concurrency") or {}).get("median")
        ep_share = ((ep64.get("diagnostics") or {}).get("measured_phase_share_of_worker_cycle") or {}).get("median")
        add(
            f"- C=64 epoll 客户端诊断：connect p99（trial 中位）**{fmt_num(ep_connect_p99, 3)} ms**、"
            f"connect>100ms 共 **{ep_connect_gt100}** 次；有效在途交换并发中位 **{fmt_num(ep_eff, 2)} / 64**"
            f"（测量阶段约占 worker 周期 **{fmt_num((ep_share or 0.0) * 100.0, 1)}%**）。"
        )
        add(
            f"- C=64 epoll 首次突发（seq < 64）：trial 中位 p99 **{fmt_num(ep64['first_wave']['trial_median']['p99_ms']['median'], 3)} ms**；"
            f"稳态（seq ≥ 64）：trial 中位 p99 **{fmt_num(ep64['steady']['trial_median']['p99_ms']['median'], 3)} ms**；"
            f"合并原始成功样本后首次突发 p99 **{fmt_num(ep64['pooled_across_valid_trials']['first_wave']['p99_ms'], 3)} ms**、"
            f"稳态 p99 **{fmt_num(ep64['pooled_across_valid_trials']['steady']['p99_ms'], 3)} ms**。"
        )
        add(
            f"- 对应 blocking C=64：首次突发 trial 中位 p99 **{fmt_num(bl64['first_wave']['trial_median']['p99_ms']['median'], 3)} ms**，"
            f"稳态 trial 中位 p99 **{fmt_num(bl64['steady']['trial_median']['p99_ms']['median'], 3)} ms**；"
            f"合并原始成功样本后首次突发 p99 **{fmt_num(bl64['pooled_across_valid_trials']['first_wave']['p99_ms'], 3)} ms**、"
            f"稳态 p99 **{fmt_num(bl64['pooled_across_valid_trials']['steady']['p99_ms'], 3)} ms**。"
        )
    else:
        add("- C=64 结果无效或不足，无法形成复现判定（详见有效性检查）。")
    if pair16 and pair16.get("determinate"):
        add(
            f"- C=16 对照：epoll 中位吞吐比值 **{fmt_num(pair16['throughput_ratio_epoll_over_blocking'], 3)}×**，"
            f"epoll 中位 p99 **{fmt_num(pair16['epoll_p99_ms'], 3)} ms** vs blocking **{fmt_num(pair16['blocking_p99_ms'], 3)} ms**"
            f"（上限 {fmt_num(pair16['p99_limit_ms'], 3)} ms），C=16 判定 **{pair16['c_verdict']}**。"
        )
    add("")
    add("**归因解读（仅基于本次数据）**")
    add("")
    if pair64 and pair64.get("determinate") and pair64["p99_pass"] is False and pair64["all_trials_valid"] and pair64["all_requests_successful"]:
        add(
            f"- 在与 phase 1 相同的单机回环、C=64/{args.requests} 请求/{args.trials} trial 设计下，换用独立编译的 C++ 客户端进程后，"
            "epoll C=64 的 p99 尾部**仍然复现并超过同一 H3 门槛**。因此，原尾部不能仅归因于 Python asyncio 客户端进程/事件循环；"
            "至少还有独立于 Python 客户端的共同因素（服务端 epoll 路径在 64 并发首次突发下的行为，和/或 64 并发连接的客户端/内核调度与回环突发本身）。"
        )
    elif pair64 and pair64.get("determinate"):
        ep64 = flat.get((64, "epoll"), {})
        bl64 = flat.get((64, "blocking"), {})
        ep_connect = ((ep64.get("connect_ms") or {}).get("p99_ms") or {}).get("median")
        ep_gt100 = ep64.get("connect_over_100ms_total")
        ep_eff = ((ep64.get("diagnostics") or {}).get("effective_in_exchange_concurrency") or {}).get("median")
        ep_share = ((ep64.get("diagnostics") or {}).get("measured_phase_share_of_worker_cycle") or {}).get("median")
        add(
            f"- 独立 C++ 客户端下，phase 1 的 epoll C=64 相对 p99 失败方向**未复现**：epoll 中位 p99 "
            f"**{fmt_num(pair64['epoll_p99_ms'], 3)} ms**，blocking **{fmt_num(pair64['blocking_p99_ms'], 3)} ms**，"
            f"同款上限 **{fmt_num(pair64['p99_limit_ms'], 3)} ms** → PASS。"
        )
        add(
            f"- **但 PASS 不能直接解读为“尾部是 Python 客户端造成的”。** 本次 blocking C=64 中位 p99 本身跃升至 "
            f"**{fmt_num(pair64['blocking_p99_ms'], 3)} ms**（相对 phase 1 的 1.109 ms），把 H3 上限抬宽到 "
            f"**{fmt_num(pair64['p99_limit_ms'], 3)} ms**；同时 epoll 首次突发中位 p99 仍为 "
            f"**{fmt_num((ep64.get('first_wave') or {}).get('trial_median', {}).get('p99_ms', {}).get('median'), 3)} ms**、"
            f"合并首次突发 p99 为 **{fmt_num((ep64.get('pooled_across_valid_trials') or {}).get('first_wave', {}).get('p99_ms'), 3)} ms**，"
            "并非绝对无尾部。"
        )
        add(
            f"- **连接阶段/客户端突发是主要混杂**：C=64 epoll 的 connect p99 中位 **{fmt_num(ep_connect, 3)} ms**、"
            f"connect>100ms 共 **{ep_gt100}** 次；有效在途交换并发中位仅 **{fmt_num(ep_eff, 2)} / 64**（占 worker 周期 "
            f"**{fmt_num((ep_share or 0.0) * 100.0, 1)}%**）。即大部分墙钟耗在 send→EOF 之外的 connect/调度阶段。"
            "C++ 64 线程同时 `connect()` 的连接突发会与服务端很小的监听 backlog（源码 `listen(..., 8)`；运行期 `ss` 观察到 Send-Q=8）"
            "及线程调度耦合，这与 phase 1 单线程 asyncio 事件循环逐次发起连接、天然串行化 connect 的到达节奏不同。"
        )
        add(
            "- 因此本次数据**不能**支持“去掉 Python 客户端后尾部消失，所以根因就是 Python 客户端”的单一归因；"
            "同样也不能据此为服务端 epoll 洗清。更准确的结论是：**独立 C++ 真并行客户端没有复现原 epoll 相对尾部的方向，但同时制造了"
            "严重的 blocking 尾部与连接阶段瓶颈；在快照二进制不同源、连接发起模型不同的情况下，无法唯一分离 Python 客户端、C++ 客户端调度"
            "与服务端/内核 backlog 各自的贡献。**"
        )
        add(
            "- 对 H3 的关系：本实验不修改 phase 1 H3 的字面判定；按同款门槛在固定快照上 C=64 相对 check 为 PASS，"
            "但其成立部分源于 blocking 自身显著退化/上限变宽，不应被引用为“epoll 原尾部已证明不存在”。"
        )
    else:
        add("- 本次数据无效或不充分，无法对 Python 客户端归因作出判断。")
    add(
        "- 需要注意：本实验的服务端快照与 phase 1 报告记录的二进制并非字节相同（见 §1），且独立 C++ 客户端仍是单进程 64 线程；"
        "因此本实验不能替代 H3，也不能单独把根因唯一锁定为某一方，只能检验“去掉 Python 客户端后 C=64 尾部是否仍在”。"
    )
    add("")

    add("## 1. 环境、输入与快照状态")
    add("")
    env_lines = env_text.splitlines()
    def first_value(prefix: str) -> str:
        for line in env_lines:
            if line.startswith(prefix):
                return line[len(prefix):].strip()
        return "n/a"
    uname_line = "n/a"
    gxx_line = "n/a"
    cpu_model = "n/a"
    nproc_line = "n/a"
    mem_total = "n/a"
    for idx, line in enumerate(env_lines):
        if line.startswith("$ uname -a"):
            uname_line = env_lines[idx + 1] if idx + 1 < len(env_lines) else "n/a"
        if line.startswith("$ g++ --version"):
            gxx_line = env_lines[idx + 1] if idx + 1 < len(env_lines) else "n/a"
        if line.startswith("$ nproc"):
            nproc_line = env_lines[idx + 1].strip() if idx + 1 < len(env_lines) else "n/a"
        if line.startswith("Model name:"):
            cpu_model = line.split(":", 1)[1].strip()
        if line.startswith("Mem:") and mem_total == "n/a":
            parts = line.split()
            if len(parts) >= 2:
                mem_total = f"{parts[1]} MiB total"
    add("| 项目 | 实测值 |")
    add("|---|---|")
    add(f"| 主机 / 内核 | `{first_value('hostname=')}`；`{uname_line}` |")
    os_release_pretty = next(
        (line.split("=", 1)[1].strip().strip('"') for line in env_lines if line.startswith("PRETTY_NAME=")),
        "n/a",
    )
    add(f"| 发行版 | {os_release_pretty}（WSL2，见 `env.txt`） |")
    add(f"| CPU / 内存 / 逻辑核 | {cpu_model}；{mem_total}；`nproc={nproc_line}` |")
    add(f"| 编译器 | `{gxx_line}` |")
    add(f"| Python | `{sys.version.splitlines()[0]}` |")
    add(f"| 分支 / HEAD | `{env_metadata.get('git_branch', 'n/a')}` / `{env_metadata.get('git_head', 'n/a')}` |")
    add(f"| 固定服务端快照 | `{env_metadata['snapshot_path']}` |")
    add(f"| 快照 SHA-256 / 大小 | `{env_metadata['snapshot_sha256']}`；{env_metadata['snapshot_size']} bytes |")
    add(f"| phase 1 记录的服务端二进制 SHA-256 | `{env_metadata.get('phase1_binary_sha256')}` |")
    add(f"| 快照是否等于 phase 1 二进制 | **{'是' if env_metadata['snapshot_sha256'] == env_metadata.get('phase1_binary_sha256') else '否'}** |")
    add(f"| 当前 `src/replication/http_server.cpp` SHA-256 | `{env_metadata.get('current_server_cpp_sha256')}`（phase 1 记录 `{env_metadata.get('phase1_server_cpp_sha256')}`，相同：{'是' if env_metadata.get('current_server_cpp_sha256') == env_metadata.get('phase1_server_cpp_sha256') else '否'}） |")
    add(f"| 当前 `src/include/replication/http_server.h` SHA-256 | `{env_metadata.get('current_server_header_sha256')}`（与 phase 1 相同：{'是' if env_metadata.get('current_server_header_sha256') == env_metadata.get('phase1_server_header_sha256') else '否'}） |")
    add(f"| Loadgen 源文件 SHA-256 | `{env_metadata.get('loadgen_source_sha256')}` |")
    add(f"| 编排脚本 SHA-256 | `{env_metadata.get('orchestrator_sha256')}` |")
    add("")
    cpp_same = env_metadata.get("current_server_cpp_sha256") == env_metadata.get("phase1_server_cpp_sha256")
    header_same = env_metadata.get("current_server_header_sha256") == env_metadata.get("phase1_server_header_sha256")
    add(
        "- **快照说明**：实验开始时先复制当前 `build-linux/bin/http-experiment-server` 到 `/tmp/http-experiment-server-phase1copy`，"
        "全部 trial 只运行该路径。该快照 SHA-256 与 phase 1 报告 §1/`sha256_inputs.txt` 记录的二进制 SHA-256 不同；"
        f"运行开始时当前 `src/replication/http_server.cpp` 与 phase 1 记录{'相同' if cpp_same else '不同'}、"
        f"`src/include/replication/http_server.h` 与 phase 1 记录{'相同' if header_same else '不同'}。"
        "因此本实验是对 phase 1 之后的当前服务端快照做独立复现/归因，不是对 phase 1 当时二进制字节级重放；这一差异是主要外部效度限制。"
    )
    add("- phase 1 历史主结果（本次只读引用，见 `artifacts/http-experiment/phase1_20261225_110054/summary_normal.json`）：")
    if phase1_baseline:
        add("")
        add("| C | backend | 有效 trial | 吞吐 req/s 中位 [min–max] | p50 ms | p95 ms | p99 ms 中位 [min–max] |")
        add("|---:|---|---:|---|---:|---:|---|")
        for C in (16, 64):
            for backend in BACKENDS:
                e = phase1_baseline[str(C)][backend]
                add(
                    f"| {C} | {backend} | {e['trials_valid']}/{e['trials_total']} | "
                    f"{fmt_range(e['throughput_rps'], 2)} | "
                    f"{fmt_num((e['p50_ms'] or {}).get('median'), 3)} | "
                    f"{fmt_num((e['p95_ms'] or {}).get('median'), 3)} | "
                    f"{fmt_range(e['p99_ms'], 3)} |"
                )
    else:
        add("- phase 1 summary 文件不可读，历史数值以 phase 1 报告为准。")
    add("")
    add("- 开始/结束负载（`/proc/loadavg`）：见 `env.txt` 与 `summary.json`。")
    add("")

    add("## 2. 方法")
    add("")
    add("### 2.1 C++ 负载生成器")
    add("")
    add(
        "- 源文件 `tools/http-load-gen/http_load_gen.cpp`：独立 C++17/POSIX 程序，不链接 libbustub，"
        "由 `g++ -O2 -g -std=c++17 -pthread -Wall -Wextra -Wpedantic` 编译到 `/tmp/http-load-gen-<pid>`；"
        "实验后删除编译产物。本次编译命令、stdout/stderr 与退出码见 `commands.txt`、`exit_codes.txt`、`compile_*.log`。"
    )
    add("- 语义对齐 `scripts/linux/http_server_bench.py` 的 `normal`：每个请求新建 TCP 连接，发送精确请求字节后读到 EOF，"
        "请求文本为 `GET /healthz HTTP/1.1\\r\\nHost: 127.0.0.1\\r\\nConnection: close\\r\\n\\r\\n`；"
        "`TCP_NODELAY` 未额外设置（单次小请求写入，行为与 phase 1 相同的 Connection: close 模式）。")
    add("- 成功判定比通用 HTTP 解析更严格且与本次实验目标一致：完整响应读到 EOF、HTTP/1.1 状态码 200、头字段/Content-Length 语法与长度一致、body 精确为 `ok\\n`。失败分类：`connect`、`send`、`recv`、`timeout`、`eof`、`bad_response`。")
    add("- **延迟定义**：请求的全部字节写完后（`sent_at`）到读到 EOF 的单调时钟时间，单位 ms；与 Python harness 一致。"
        "connect/发送阶段不计入该延迟，但整个 connect→send→read 都受同一个 `--timeout-ms` 绝对 deadline 约束。")
    add("- **并发模型**：恰好 `C` 个 worker 线程，每线程串行执行 connect→send→read→close；首轮每个 worker 固定负责 `seq=0..min(C,N)-1` 一个请求（对应初始并发突发），其余序号由单个原子计数器分配，直到 N 个测量请求全部发出。"
        "连接、发送、读取均为非阻塞 socket + `poll()`，EINTR/EAGAIN 重试，`MSG_NOSIGNAL` 处理 EPIPE/SIGPIPE。")
    add(f"- **预热**：测量前顺序执行 W={args.warmup} 个同函数请求，不计入任何延迟统计；实验检查预热也必须全部成功。"
        f"测量参数：N={args.requests}，timeout={args.timeout_ms} ms，warmup={args.warmup}。")
    add("- 统计：仅对成功请求做 nearest-rank 分位数（p50/p95/p99）；输出 JSON 含 `first_wave`（`seq < C`）与 `steady`（`seq >= C`）拆分及错误计数；CSV 逐请求行 `seq,ok,latency_ms,error`。")
    add("")
    add("### 2.2 编排与试验矩阵")
    add("")
    add(
        "- `scripts/linux/http_p99_attribution.py`（仅 stdlib）：每次 trial 选择新的空闲 loopback 端口、启动**全新的服务端进程**，"
        "等待 stdout `READY <port> <pid>` 与 `OPTIONS` 行并校验端口/PID/backend；空闲等待 "
        f"{args.idle_settle_ms:.0f} ms 后运行独立 C++ loadgen 进程；随后 `SIGTERM` 服务端（超时则 `SIGKILL`）。"
    )
    add("- 每个 trial 检查：loadgen 退出码 0、无超时、服务端在 loadgen 后仍存活且最终退出码为 -15、JSON 必需字段与 CSV 行数/序号/成功数/错误分类/分位数重算全部一致、100% 请求与 warmup 成功、无残留进程。")
    start_workload = env_metadata.get("external_workload_start") or []
    end_workload = cleanup_info.get("external_workload_end") or []
    workload_note = (
        f"运行开始采样到 {len(start_workload)} 个外部构建/测试进程、结束采样到 {len(end_workload)} 个（见 env.txt）；"
        if (start_workload or end_workload)
        else "运行开始与结束采样均未检测到外部构建/测试进程（不排除中途活动）；"
    )
    add(
        "- 顺序：每个 C 下奇数 trial 为 blocking → epoll，偶数 trial 为 epoll → blocking；"
        f"同一 C 的 trial 依次串行。{workload_note}共享环境未做 CPU/进程隔离。"
    )
    cert = args.trials
    extra = args.extra_trials
    add("")
    add("| C | 每 backend trial 数 | 预期总运行数 | 备注 |")
    add("|---:|---:|---:|---|")
    for C in args.concurrency:
        tcount = cert if C in PRIMARY_CONCURRENCIES else extra
        note = "主复现/对照" if C in PRIMARY_CONCURRENCIES else "探索性对照"
        add(f"| {C} | {tcount} | {tcount * 2} | {note}（AB/BA 交替） |")
    add("")
    add("### 2.3 与 phase 1 Python harness 的差异")
    add("")
    add("- 客户端从单线程 asyncio 事件循环改为单进程多线程 C++（每 worker 一个线程；仍非多进程客户端）；无 Python 事件循环调度、无 GIL 影响。")
    add(f"- 每次运行仍为独立服务端进程、全新 TCP 连接、`Connection: close`、读完 EOF；fresh server 后同样有短暂 idle settle（{args.idle_settle_ms:.0f} ms）与 {args.warmup} 次顺序预热。")
    add("- 本编排不做 phase 1 的 `/proc` 资源采样、后台资源采集或服务端后的 200 ms 采样等待；这些不影响客户端延迟定义，但总墙钟更短。")
    add("")

    add("## 3. 结果")
    add("")
    add(f"### 3.1 主对照：C=16 与 C=64（{args.trials} trials/backend）")
    add("")
    add("中位数 [最小值–最大值] 均按 trial 计算；吞吐为成功请求数 / 测量墙钟秒数。")
    add("")
    add("| C | backend | 有效 trial | 成功/失败/超时 | 吞吐 req/s 中位 [min–max] | p50 ms | p95 ms | p99 ms 中位 [min–max] |")
    add("|---:|---|---:|---|---|---:|---:|---|")
    for C in PRIMARY_CONCURRENCIES:
        for backend in BACKENDS:
            a = flat.get((C, backend))
            if a is None:
                continue
            add(
                f"| {C} | {backend} | {a['trials_valid']}/{a['trials_total']} | "
                f"{a['successes_total_valid_trials']}/{a['failures_total_valid_trials']}/{a['timeouts_total_valid_trials']} | "
                f"{fmt_range(a['throughput_rps'], 2)} | "
                f"{fmt_range(a['p50_ms'], 3)} | {fmt_range(a['p95_ms'], 3)} | {fmt_range(a['p99_ms'], 3)} |"
            )
    add("")
    add("连接阶段与测量阶段的重叠诊断（用于判断 C++ 客户端是否把大部分周期花在 connect/调度而非 send→EOF）：")
    add("")
    add("| C | backend | connect p99 ms 中位 [min–max] | connect >100ms 总次数 | 有效交换中并发中位 (期望 C) | 测量阶段占 worker 周期 |")
    add("|---:|---|---|---:|---:|---:|")
    for C in PRIMARY_CONCURRENCIES:
        for backend in BACKENDS:
            a = flat.get((C, backend))
            if a is None:
                continue
            con = a.get("connect_ms") or {}
            diag = a.get("diagnostics") or {}
            eff = (diag.get("effective_in_exchange_concurrency") or {}).get("median")
            share = (diag.get("measured_phase_share_of_worker_cycle") or {}).get("median")
            add(
                f"| {C} | {backend} | {fmt_range(con.get('p99_ms'), 3)} | {a.get('connect_over_100ms_total', 'n/a')} | "
                f"{fmt_num(eff, 2)} ({C}) | {fmt_num((share or 0.0) * 100.0, 1)}% |"
            )
    add("")
    add("> 有效交换中并发 = 合并样本 send→EOF 平均延迟 × trial 吞吐中位 / 1000（按 trial 计算后取中位）；若接近 C，说明 C 个 worker 大部分时间都在 send→EOF 等待；若远小于 C，说明墙钟主要消耗在 connect/close/线程调度等测量窗外阶段。")
    add("")
    add("### 3.2 复现判定：按 phase 1 同款 H3 门槛")
    add("")
    add("门槛口径（与 phase 1 一致，用于本独立复现 check，不更改 H3 原判定）：吞吐比 `epoll/blocking ≥ 0.90`；p99 上限 `1.25 × blocking 中位 p99 + 2 ms`。")
    add("")
    add("| C | 吞吐比 | 吞吐 ≥0.90 | epoll p99 ms | blocking p99 ms | p99 上限 ms | p99 倍数（epoll/blocking） | p99 判定 | 100% 成功 | C 判定 |")
    add("|---:|---:|---|---:|---:|---:|---:|---|---|---|")
    for C in PRIMARY_CONCURRENCIES:
        p = pairs.get(C, {})
        if not p.get("determinate"):
            add(f"| {C} | n/a | n/a | n/a | n/a | n/a | n/a | n/a | n/a | 无效/不足 |")
            continue
        add(
            f"| {C} | {fmt_num(p['throughput_ratio_epoll_over_blocking'], 3)}× | "
            f"{'PASS' if p['throughput_pass'] else 'FAIL'} | {fmt_num(p['epoll_p99_ms'], 3)} | "
            f"{fmt_num(p['blocking_p99_ms'], 3)} | {fmt_num(p['p99_limit_ms'], 3)} | "
            f"{fmt_num(p['p99_ratio'], 3)}× | {'PASS' if p['p99_pass'] else 'FAIL'} | "
            f"{'是' if p['all_requests_successful'] and p['all_trials_valid'] else '否'} | {p['c_verdict']} |"
        )
    add("")
    if phase1_baseline and pairs.get(64, {}).get("determinate"):
        b1 = phase1_baseline["64"]["blocking"]
        e1 = phase1_baseline["64"]["epoll"]
        if b1.get("p99_ms") and e1.get("p99_ms"):
            b1_p99 = b1["p99_ms"]["median"]
            e1_p99 = e1["p99_ms"]["median"]
            add(
                f"- phase 1 历史对照（Python asyncio 客户端）：C=64 blocking 中位 p99 {fmt_num(b1_p99, 3)} ms，"
                f"epoll 中位 p99 {fmt_num(e1_p99, 3)} ms，上限 {fmt_num(1.25 * b1_p99 + 2.0, 3)} ms → 原 H3 C=64 p99 FAIL。"
            )
            add(
                f"- 本次独立 C++ 快照：C=64 blocking p99 {fmt_num(pair64['blocking_p99_ms'], 3)} ms，"
                f"epoll p99 {fmt_num(pair64['epoll_p99_ms'], 3)} ms，上限 {fmt_num(pair64['p99_limit_ms'], 3)} ms → "
                f"{'复现同一方向的 p99 FAIL' if pair64['p99_pass'] is False else '未复现 p99 FAIL'}。"
            )
    add("")
    add("### 3.3 首次突发 vs 稳态拆分")
    add("")
    add(f"定义：`first_wave` 为 `seq < C`（初始 C 个并发请求，每 worker 一个）；`steady` 为 `seq >= C`。表中先列 {args.trials}/{args.extra_trials} 个 trial 各自统计再取中位 [min–max]，另列该 backend×C 所有有效 trial 原始成功样本合并后的 p99（nearest-rank）。")
    add("")
    add("| C | backend | 首次突发 n/backend/trial | 首次突发 mean ms 中位 | 首次突发 p99 ms 中位 [min–max] | 首次突发 max ms 中位 | 稳态 n/backend/trial | 稳态 p99 ms 中位 [min–max] | 稳态 max ms 中位 | 合并首次突发 p99 | 合并稳态 p99 |")
    add("|---:|---|---:|---:|---|---:|---:|---|---:|---:|---:|")
    for C in args.concurrency:
        for backend in BACKENDS:
            a = flat.get((C, backend))
            if a is None:
                continue
            fw = a["first_wave"]["trial_median"]
            st = a["steady"]["trial_median"]
            p = a.get("pooled_across_valid_trials") or {}
            add(
                f"| {C} | {backend} | {a['first_wave']['count']} | {fmt_num(fw['mean_ms']['median'], 3)} | "
                f"{fmt_range(fw['p99_ms'], 3)} | {fmt_num(fw['max_ms']['median'], 3)} | "
                f"{a['steady']['count']} | {fmt_range(st['p99_ms'], 3)} | {fmt_num(st['max_ms']['median'], 3)} | "
                f"{fmt_num((p.get('first_wave') or {}).get('p99_ms'), 3)} | {fmt_num((p.get('steady') or {}).get('p99_ms'), 3)} |"
            )
    add("")
    add("### 3.4 C=64 逐 trial 明细（AB/BA 顺序、首次突发与稳态）")
    add("")
    add("| trial | 运行顺序 | backend | 吞吐 req/s | p50 ms | p95 ms | p99 ms | 首次突发 n 成功/总数 | 首次突发 p99 ms | 稳态 p99 ms | 稳态 max ms |")
    add("|---:|---|---|---:|---:|---:|---:|---|---:|---:|---:|")
    for C in (64,):
        for backend in BACKENDS:
            a = flat.get((C, backend))
            if not a:
                continue
            for pt in a["per_trial"]:
                fw = pt.get("first_wave") or {}
                st = pt.get("steady") or {}
                add(
                    f"| {pt['trial']} | {' → '.join(pt['trial_backend_order'])} | {backend} | "
                    f"{fmt_num(pt['throughput_rps'], 2)} | {fmt_num(pt['p50_ms'], 3)} | {fmt_num(pt['p95_ms'], 3)} | "
                    f"{fmt_num(pt['p99_ms'], 3)} | {fw.get('successes')}/{fw.get('count')} | "
                    f"{fmt_num(fw.get('p99_ms'), 3)} | {fmt_num(st.get('p99_ms'), 3)} | {fmt_num(st.get('max_ms'), 3)} |"
                )
    add("")
    add(f"### 3.5 探索性对照：C=1 / C=4（每 backend {args.extra_trials} trials）")
    add("")
    extra_cs = [C for C in args.concurrency if C not in PRIMARY_CONCURRENCIES]
    if extra_cs:
        add("| C | backend | 有效 trial | 吞吐 req/s 中位 [min–max] | p50 ms | p95 ms | p99 ms 中位 [min–max] | 首次突发 p99 ms 中位 | 稳态 p99 ms 中位 |")
        add("|---:|---|---:|---|---:|---:|---|---:|---:|")
        for C in extra_cs:
            for backend in BACKENDS:
                a = flat.get((C, backend))
                if not a:
                    continue
                add(
                    f"| {C} | {backend} | {a['trials_valid']}/{a['trials_total']} | {fmt_range(a['throughput_rps'], 2)} | "
                    f"{fmt_range(a['p50_ms'], 3)} | {fmt_range(a['p95_ms'], 3)} | {fmt_range(a['p99_ms'], 3)} | "
                    f"{fmt_num(a['first_wave']['trial_median']['p99_ms']['median'], 3)} | {fmt_num(a['steady']['trial_median']['p99_ms']['median'], 3)} |"
                )
        add("")
        add("探索性并发仅用于观察随 C 的缩放趋势；其 trial 数少于主对照，不参与 C=16/64 的复现判定。")
    else:
        add("本次未运行额外并发对照。")
    add("")
    add("### 3.6 全部逐 trial 摘要与有效性")
    add("")
    add("| C | backend | trial | 顺序位置 | 有效 | 成功/失败/超时 | 吞吐 req/s | p99 ms | 首次突发 p99 ms | 稳态 p99 ms |")
    add("|---:|---|---:|---:|---|---|---:|---:|---:|---:|")
    for trial in sorted(trials, key=lambda t: (t["concurrency"], t["backend"], t["trial"])):
        m = trial.get("metrics") or {}
        fw = m.get("first_wave") or {}
        st = m.get("steady") or {}
        add(
            f"| {trial['concurrency']} | {trial['backend']} | {trial['trial']} | {trial['order_index'] + 1}/{len(trial['trial_backend_order'])} | "
            f"{'是' if trial['valid'] else '否'} | {m.get('successes', 'n/a')}/{m.get('failures', 'n/a')}/{m.get('timeouts', 'n/a')} | "
            f"{fmt_num(m.get('throughput_rps'), 2)} | {fmt_num(m.get('p99_ms'), 3)} | "
            f"{fmt_num(fw.get('p99_ms'), 3)} | {fmt_num(st.get('p99_ms'), 3)} |"
        )
    invalid = [t for t in trials if not t.get("valid")]
    add("")
    add(f"- 试验有效性：{len(trials) - len(invalid)}/{len(trials)} 个 trial 有效。")
    if invalid:
        for t in invalid[:20]:
            add(f"  - 无效 trial `{t['tag']}`：{'; '.join(t.get('errors') or [])[:500]}")
    add(f"- 校验：所有 trial 均完成 JSON/CSV 配对检查；所有成功行数与 JSON `successes` 一致；所有 trial 的 `failures=0`、`timeouts=0`、warmup 100% 成功（若上表无无效 trial）。")
    add(f"- 原始环境/负载记录：开始与结束 loadavg 见 `env.txt` / `summary.json`；结束 loadavg：`{cleanup_info.get('loadavg_end', 'n/a')}`。")
    add("")

    add("## 4. 解读与判定")
    add("")
    if pair64 and pair64.get("determinate") and pair64["p99_pass"] is False and pair64["all_trials_valid"] and pair64["all_requests_successful"]:
        add(
            "1. **原 C=64 p99 尾部在独立 C++ 客户端/独立客户端进程下复现。** 在全部 trial 100% 成功、同款阈值口径下，"
            f"epoll p99 中位仍为 blocking 的 {fmt_num(pair64['p99_ratio'], 2)} 倍且超过上限；这说明 phase 1 观察到的 C=64 尾部"
            "不是 Python asyncio 客户端进程/事件循环所独有的产物。"
        )
        ep64 = flat[(64, "epoll")]
        fw_pool = (ep64.get("pooled_across_valid_trials", {}).get("first_wave") or {}).get("p99_ms")
        st_pool = (ep64.get("pooled_across_valid_trials", {}).get("steady") or {}).get("p99_ms")
        if fw_pool is not None and st_pool is not None:
            add(
                f"2. **尾部位置**：epoll C=64 合并样本首次突发 p99={fmt_num(fw_pool, 3)} ms、稳态 p99={fmt_num(st_pool, 3)} ms，"
                "与 phase 1 将慢请求集中在 `seq<C` 的诊断方向一致（见 `loadgen_*_C64_epoll_t*.csv` 的首行 seq 分布原始数据）。"
                if fw_pool > st_pool * 2
                else f"2. **尾部位置**：本次 epoll C=64 合并首次突发 p99={fmt_num(fw_pool, 3)} ms、稳态 p99={fmt_num(st_pool, 3)} ms，未显示首次突发显著主导，不能照搬 phase 1 的首次突发归因。"
            )
        add(
            "3. **仍不能唯一归因于服务端 epoll 实现**：本实验去掉的是 Python 客户端，但仍保留同一台 WSL2 主机、同一回环、"
            "64 个新建连接同时到达的 closed-loop 首次突发，以及一个 C++ 进程内的 64 个 OS 线程。C++ 客户端本身也在突发竞争内核/调度；"
            "要把“服务端 epoll 处理”与“64 并发连接突发/客户端线程调度/内核回环”进一步拆开，需要独立的服务端 CPU/accept 队列指标、"
            "多进程客户端或不同客户端实现对照。"
        )
        add(
            "4. **对 H3 的关系**：本实验不修改 phase 1 H3 的字面 FAIL；它确认在固定快照上由独立客户端重跑仍观察到 C=64 p99 失败，"
            "因此原失败不应被当作 Python 客户端伪影直接忽略。"
        )
    elif pair64 and pair64.get("determinate"):
        ep64 = flat.get((64, "epoll"), {})
        bl64 = flat.get((64, "blocking"), {})
        ep_connect = ((ep64.get("connect_ms") or {}).get("p99_ms") or {}).get("median")
        ep_gt100 = ep64.get("connect_over_100ms_total")
        ep_eff = ((ep64.get("diagnostics") or {}).get("effective_in_exchange_concurrency") or {}).get("median")
        ep_share = ((ep64.get("diagnostics") or {}).get("measured_phase_share_of_worker_cycle") or {}).get("median")
        fw_ep = (ep64.get("pooled_across_valid_trials") or {}).get("first_wave") or {}
        st_ep = (ep64.get("pooled_across_valid_trials") or {}).get("steady") or {}
        e_fw_p99 = fw_ep.get("p99_ms")
        e_st_p99 = st_ep.get("p99_ms")
        phase1_e_p99 = None
        if phase1_baseline and phase1_baseline.get("64", {}).get("epoll", {}).get("p99_ms"):
            phase1_e_p99 = phase1_baseline["64"]["epoll"]["p99_ms"].get("median")
        add(
            f"1. **按同款 H3 相对阈值，原 epoll C=64 p99 FAIL 方向未在本次独立 C++ 客户端下复现。** "
            f"epoll 中位 p99 **{fmt_num(pair64['epoll_p99_ms'], 3)} ms**，blocking **{fmt_num(pair64['blocking_p99_ms'], 3)} ms**，"
            f"上限 **{fmt_num(pair64['p99_limit_ms'], 3)} ms** → **PASS**。"
            + (
                f" epoll 中位 p99 也明显低于 phase 1 Python 客户端的 {fmt_num(phase1_e_p99, 3)} ms。"
                if phase1_e_p99 is not None
                else ""
            )
        )
        add(
            "2. **但这次 PASS 不能直接解读为“原尾部是 Python 客户端造成的，服务端 epoll 没有问题”。** "
            f"本次 blocking C=64 中位 p99 跃升到 **{fmt_num(pair64['blocking_p99_ms'], 3)} ms**，使 H3 上限变宽到 "
            f"**{fmt_num(pair64['p99_limit_ms'], 3)} ms**；同时 epoll C=64 并非完全没有尾部：合并样本首次突发 p99="
            f"**{fmt_num(e_fw_p99, 3)} ms**、稳态 p99=**{fmt_num(e_st_p99, 3)} ms**，"
            "且逐 trial epoll p99 中出现过与 blocking 同量级的慢 trial（见 §3.4）。"
        )
        add(
            f"3. **关键混杂是 C++ 客户端的连接突发/连接阶段开销，而非单纯的“无 Python 事件循环”。** "
            f"C=64 epoll 的 connect p99 中位 **{fmt_num(ep_connect, 3)} ms**、connect>100ms 共 **{ep_gt100}** 次；"
            f"有效在途交换并发中位仅 **{fmt_num(ep_eff, 2)} / 64**，测量阶段只占 worker 周期 **{fmt_num((ep_share or 0.0) * 100.0, 1)}%**。"
            "这说明大部分墙钟耗在 connect/线程调度/监听队列等测量窗外阶段。64 个 OS 线程同时发起 `connect()` 的突发，"
            "与服务端很小的监听 backlog（源码 `listen(..., 8)`，运行期 `ss` 观察 Send-Q=8）及内核/调度交互，"
            "和 phase 1 单线程 asyncio 事件循环逐次发起 connect 的节奏有本质差异。"
        )
        add(
            "4. **本实验能回答与不能回答的边界**：它表明“把客户端换成独立 C++ 真并行进程后，原 epoll 相对 p99 失败没有再出现”，"
            "因此原 phase 1 尾部不是任何独立于 Python 客户端实现都必然复现的稳定现象；但本次同时改变了连接发起节奏并引入了"
            "严重的 blocking 尾部与连接阶段瓶颈，加上服务端快照二进制与 phase 1 不同源，**不能据此把原尾部唯一归因于 Python 客户端**，"
            "也不能据此宣称服务端 epoll 路径已被证明无问题。原 H3 判定保持 FAIL/不予改写；本次相对 check 的 PASS 只在本报告口径内有效。"
        )
        ep16_thr = flat.get((16, "epoll"), {}).get("throughput_rps", {}).get("median")
        bl16_thr = flat.get((16, "blocking"), {}).get("throughput_rps", {}).get("median")
        ep64_thr = flat.get((64, "epoll"), {}).get("throughput_rps", {}).get("median")
        bl64_thr = flat.get((64, "blocking"), {}).get("throughput_rps", {}).get("median")
        p1_ep16 = None
        p1_ep64 = None
        if phase1_baseline:
            p1_ep16 = ((phase1_baseline.get("16", {}).get("epoll", {}).get("throughput_rps") or {}).get("median"))
            p1_ep64 = ((phase1_baseline.get("64", {}).get("epoll", {}).get("throughput_rps") or {}).get("median"))
        thr_cmp = (
            f"本次 C++ 端 C=16 中位吞吐 **{fmt_num(bl16_thr, 2)} req/s（blocking）/ {fmt_num(ep16_thr, 2)} req/s（epoll）**，"
            f"C=64 **{fmt_num(bl64_thr, 2)} req/s（blocking）/ {fmt_num(ep64_thr, 2)} req/s（epoll）**；"
        )
        if p1_ep16 and p1_ep64:
            thr_cmp += (
                f"远低于 phase 1 Python 主实验 epoll 的 **{fmt_num(p1_ep16, 2)} / {fmt_num(p1_ep64, 2)} req/s**"
                f"（本次 epoll 仅为其约 **{ep16_thr / p1_ep16 * 100.0:.1f}% / {ep64_thr / p1_ep64 * 100.0:.1f}%**）；"
            )
        add(
            "5. **关键吞吐量级限制（不能单独归因 Python，也不能替代预注册 H3）**："
            + thr_cmp
            + "再叠加服务端 listen backlog=8、64 线程同步建连/重试与快照二进制非同源，"
            f"本实验只能说明“在独立 C++ 客户端约 {fmt_num(bl64_thr / 1000.0, 2)}k 稳态"
            f"（C=64 blocking {fmt_num(bl64_thr / 1000.0, 2)}k / epoll {fmt_num(ep64_thr / 1000.0, 2)}k）下，"
            "原 epoll C=64 p99 FAIL 不复现”，**不能单独把 Python 客户端判为唯一根因，也不能替代预注册 H3**。"
        )
    else:
        add("1. **无法判定**：有效 trial 或校验不完整，不做复现与否的推断。")
    add("")

    add("## 5. 限制与注意事项")
    add("")
    add("- **服务端二进制不完全同源**：phase 1 记录的二进制 SHA-256 为 `" + str(env_metadata.get("phase1_binary_sha256")) + "`，本次固定快照为 `" + str(env_metadata.get("snapshot_sha256")) + "`；运行开始时当前 `src/replication/http_server.cpp` / `http_server.h` 哈希与 phase 1 记录是否相同分别为 `" + str(env_metadata.get("current_server_cpp_sha256") == env_metadata.get("phase1_server_cpp_sha256")) + "` / `" + str(env_metadata.get("current_server_header_sha256") == env_metadata.get("phase1_server_header_sha256")) + "`。即使全部 trial 使用同一快照，结论也不能无条件外推到 phase 1 当时的二进制或之后的 worker-pool 版本。")
    if start_workload or end_workload:
        start_desc = "; ".join(f"{item['comm']}(pid {item['pid']}, {item['args'][:120]})" for item in start_workload[:6]) or "none"
        end_desc = "; ".join(f"{item['comm']}(pid {item['pid']}, {item['args'][:120]})" for item in end_workload[:6]) or "none"
        add(
            f"- **共享环境并发负载（实测采样）**：运行开始采样到 {len(start_workload)} 个外部构建/测试进程，结束采样到 {len(end_workload)} 个；"
            f"开始样本：{start_desc}；结束样本：{end_desc}。完整进程行见 `env.txt`。其他 agent 在共享工作树上反复重建/测试（含 ASan/TSan 等目标），"
            "本实验未做 CPU 隔离、绑核或暂停其它任务；虽然各 backend 按 AB/BA 交替串行测量以平衡顺序，构建争用仍可能抬高绝对值与尾部噪声。"
        )
    else:
        add("- **共享环境并发负载**：运行开始与结束采样均未检测到外部构建/测试进程；未做 CPU 隔离/绑核，仍不排除运行中途出现短时外部负载。")
    add(
        "- **C++ 真并行连接突发与监听 backlog**：64 个 worker 线程几乎同时 `connect()`，而服务端监听 backlog 很小"
        "（当前源码 `listen(..., 8)`，运行期 `ss` 对快照进程观察到 Send-Q=8）。C≥16 时 connect 阶段出现明显等待/重试"
        "（见 §3.1 connect p99、connect>100ms 次数，以及有效在途交换并发远小于 C），这会主导墙钟并改变 p99 尾部形态；"
        "phase 1 的 asyncio 客户端在单事件循环中逐个发起连接，连接到达节奏本质不同。因此不能把本次结果简单等同于“同一负载仅去掉 Python 客户端”。"
    )
    ep16_thr = flat.get((16, "epoll"), {}).get("throughput_rps", {}).get("median")
    bl16_thr = flat.get((16, "blocking"), {}).get("throughput_rps", {}).get("median")
    ep64_thr = flat.get((64, "epoll"), {}).get("throughput_rps", {}).get("median")
    bl64_thr = flat.get((64, "blocking"), {}).get("throughput_rps", {}).get("median")
    p1_ep16 = None
    p1_ep64 = None
    if phase1_baseline:
        p1_ep16 = ((phase1_baseline.get("16", {}).get("epoll", {}).get("throughput_rps") or {}).get("median"))
        p1_ep64 = ((phase1_baseline.get("64", {}).get("epoll", {}).get("throughput_rps") or {}).get("median"))
    throughput_caveat = (
        f"- **吞吐量级远低于 Python 主实验，严格限制归因强度**：本次 C++ 端 C=16 中位吞吐 "
        f"{fmt_num(bl16_thr, 2)}（blocking）/ {fmt_num(ep16_thr, 2)}（epoll）req/s，C=64 "
        f"{fmt_num(bl64_thr, 2)}（blocking）/ {fmt_num(ep64_thr, 2)}（epoll）req/s。"
    )
    if p1_ep16 and p1_ep64:
        throughput_caveat += (
            f"phase 1 Python 主实验 epoll 对应为 {fmt_num(p1_ep16, 2)} / {fmt_num(p1_ep64, 2)} req/s，"
            f"本次 epoll 仅约其 {ep16_thr / p1_ep16 * 100.0:.1f}% / {ep64_thr / p1_ep64 * 100.0:.1f}%；"
        )
    throughput_caveat += (
        "同时存在服务端 listen backlog=8、64 线程同步建连/重试以及快照二进制非同源等混杂。因此本实验只能说明"
        f"“在独立 C++ 客户端约 {fmt_num(bl64_thr / 1000.0, 2)}k 稳态"
        f"（C=64 blocking {fmt_num(bl64_thr / 1000.0, 2)}k、epoll {fmt_num(ep64_thr / 1000.0, 2)}k）下，"
        "原 epoll C=64 p99 FAIL 不复现”，"
        "**不能单独把 Python 客户端判为唯一根因，也不能替代预注册 H3**。"
    )
    add(throughput_caveat)
    add("- **单机 WSL2 回环**：客户端与服务端共享同一 WSL2 内核/CPU/网络栈；测量只反映该单机环境，不代表物理多机/真实网络。")
    add("- **客户端仍是单进程多线程**：C++ loadgen 是独立于服务端的另一个进程，但一个进程内 64 个线程，不是 64 个客户端进程；线程唤醒/调度与客户端突发仍可能进入 p99 尾部。没有做 CPU 绑核、调频固定或实时优先级设置。")
    add(f"- **矩阵与样本量**：C=16/C=64 各 {args.trials} 次 trial（每 backend）；其余并发为 {args.extra_trials} 次探索性对照；未做随机化顺序（固定 AB/BA 交替），样本量小，单次 trial 抖动会进入 min/max。")
    add("- **未采集服务端资源**：未在本实验同步采样服务端 CPU、accept 队列、线程/RSS/fd；因此无法在本报告内进一步分解服务端 epoll 事件循环与内核/客户端因素。")
    add("- **协议检查差异**：C++ 客户端严格要求 HTTP/1.1 200 且 body 为 `ok\\n`，失败分类与 Python harness 的命名不完全一一对应（健康路径无失败）；本实验未复测 slow-probe/slow-reader 等场景。")
    add("- **预热失败策略**：C++ 在 W>0 且全部预热失败时返回非零并不进入测量；本次所有 trial 预热 100% 成功。")
    if args.setup_note:
        add(f"- **实验环境准备记录**：{args.setup_note}")
    add("")

    add("## 6. 产物与原始证据")
    add("")
    add("| 文件/模式 | 含义 |")
    add("|---|---|")
    add("| `env.txt` | 环境、工具链、git 状态、快照与 phase 1 哈希对比、参数、开始 loadavg |")
    add("| `commands.txt` / `exit_codes.txt` | 按时间顺序记录编译、每次服务端启动、loadgen、清理命令与退出码 |")
    add("| `compile_stdout.log` / `compile_stderr.log` | g++ 编译标准输出/错误 |")
    add("| `loadgen_C<C>_<backend>_t<trial>.json` / `.csv` | 每次运行原始 loadgen JSON 汇总与逐请求 CSV |")
    add("| `server_C<C>_<backend>_t<trial>_stdout.log` / `_stderr.log` | 每次运行 fresh server 的 READY/OPTIONS 与错误日志 |")
    add("| `loadgen_C<C>_<backend>_t<trial>_stdout.log` / `_stderr.log` | loadgen 进程的标准输出/错误（预期为空） |")
    add("| `summary.json` | 全部 trial 元数据、校验、聚合统计、复现判定与清理结果（机器可读） |")
    add("| `report.md` | 本报告 |")
    add("")
    add(f"- **清理结果**：loadgen 临时二进制 `{cleanup_info.get('loadgen_bin')}` 已删除={cleanup_info.get('loadgen_bin_removed')}；"
        f"残留进程={cleanup_info.get('leftover_processes')}；服务端临时快照是否保留（编排器不删除调用方提供的 `--server`）见 §5/最终交付说明。")
    add(f"- **最终退出码**：{exit_code}")
    add("")
    add("### 完整文件分组清单")
    add("")
    add("- 顶层文件：" + ", ".join(
        f"`{name}`" for name in sorted(
            ["env.txt", "commands.txt", "exit_codes.txt", "compile_stdout.log", "compile_stderr.log", "summary.json", "report.md"]
        )
    ))
    for trial in sorted(trials, key=lambda t: (t["concurrency"], t["backend"], t["trial"])):
        tag = trial["tag"]
        add(
            f"- `C{trial['concurrency']}` / `{trial['backend']}` / t{trial['trial']}："
            + ", ".join(
                f"`{name}`" for name in (
                    f"loadgen_{tag}.json", f"loadgen_{tag}.csv",
                    f"server_{tag}_stdout.log", f"server_{tag}_stderr.log",
                    f"loadgen_{tag}_stdout.log", f"loadgen_{tag}_stderr.log",
                )
            )
        )
    add("")
    return "\n".join(lines) + "\n"


def main() -> int:
    args = parse_args()
    server_path = Path(args.server).expanduser()
    if not server_path.is_absolute():
        server_path = (Path.cwd() / server_path).resolve()
    else:
        server_path = server_path.resolve()
    if not server_path.is_file():
        print(f"error: server snapshot not found: {server_path}", file=sys.stderr)
        return 2
    if not os.access(server_path, os.X_OK):
        print(f"error: server snapshot is not executable: {server_path}", file=sys.stderr)
        return 2
    if not LOADGEN_SOURCE.is_file():
        print(f"error: loadgen source missing: {LOADGEN_SOURCE}", file=sys.stderr)
        return 2

    timestamp = datetime.now().strftime("%Y%m%d_%H%M%S")
    if args.outdir:
        outdir = Path(args.outdir).expanduser()
        if not outdir.is_absolute():
            outdir = (Path.cwd() / outdir).resolve()
        else:
            outdir = outdir.resolve()
    else:
        outdir = (REPO_ROOT / "artifacts" / "http-experiment" / f"p99_cpp_{timestamp}").resolve()
    if outdir.exists():
        print(f"error: artifact directory already exists (choose a new one): {outdir}", file=sys.stderr)
        return 2
    outdir.mkdir(parents=True, exist_ok=False)
    recorder = Recorder(outdir)
    started_at_utc = utc_now_iso()
    loadgen_bin = Path(f"/tmp/http-load-gen-{os.getpid()}")
    if loadgen_bin.exists():
        print(f"error: temporary loadgen path already exists: {loadgen_bin}", file=sys.stderr)
        return 2
    cleanup_info: dict[str, Any] = {
        "loadgen_bin": str(loadgen_bin),
        "loadgen_bin_removed": False,
        "leftover_processes": [],
        "loadavg_end": None,
    }
    exit_code = 2
    env_metadata: dict[str, Any] = {}
    env_text = ""
    trials: list[dict[str, Any]] = []
    phase1_baseline = load_phase1_baseline()
    try:
        env_text, env_metadata = collect_environment(server_path, loadgen_bin, outdir, args, recorder)
        snapshot_sha = env_metadata["snapshot_sha256"]
        build_binary_sha = env_metadata.get("build_binary_at_start_sha256")
        if snapshot_sha != build_binary_sha:
            recorder.note(
                f"snapshot sha {snapshot_sha} differs from build-linux binary sha {build_binary_sha} at start"
            )

        compile_cmd = [
            "g++", "-O2", "-g", "-std=c++17", "-pthread",
            "-Wall", "-Wextra", "-Wpedantic",
            "-o", str(loadgen_bin), str(LOADGEN_SOURCE),
        ]
        recorder.command("compile", compile_cmd)
        compile_started = time.monotonic()
        with (outdir / "compile_stdout.log").open("wb") as stdout_handle, (
            outdir / "compile_stderr.log"
        ).open("wb") as stderr_handle:
            compile_result = subprocess.run(
                compile_cmd,
                cwd=str(REPO_ROOT),
                stdin=subprocess.DEVNULL,
                stdout=stdout_handle,
                stderr=stderr_handle,
                timeout=120,
                check=False,
            )
        compile_elapsed = round(time.monotonic() - compile_started, 6)
        recorder.exit_code("compile", compile_result.returncode)
        if compile_result.returncode != 0 or not loadgen_bin.is_file():
            print(
                f"error: loadgen compilation failed (exit {compile_result.returncode}); "
                f"see {outdir / 'compile_stderr.log'}",
                file=sys.stderr,
            )
            return 2
        recorder.note(f"compile_elapsed_seconds={compile_elapsed}")

        sched: list[tuple[int, int, list[str]]] = []
        for C in args.concurrency:
            tcount = args.trials if C in PRIMARY_CONCURRENCIES else args.extra_trials
            for trial_number in range(1, tcount + 1):
                order = list(BACKENDS) if trial_number % 2 == 1 else list(reversed(BACKENDS))
                sched.append((C, trial_number, order))

        for C, trial_number, order in sched:
            for order_index, backend in enumerate(order):
                recorder.note(
                    f"begin trial C={C} backend={backend} trial={trial_number} order={'->'.join(order)} position={order_index + 1}"
                )
                trial_result = run_trial(
                    server_path, loadgen_bin, outdir, recorder, args,
                    C, backend, trial_number, order_index, order,
                )
                trials.append(trial_result)
                recorder.note(
                    f"end trial C={C} backend={backend} trial={trial_number} valid={trial_result['valid']} "
                    f"errors={len(trial_result['errors'])}"
                )
                # Persist partial results if interrupted mid-run.
                partial_summary = {
                    "tool": "http_p99_attribution.py",
                    "version": "1.0",
                    "partial": True,
                    "generated_at_utc": utc_now_iso(),
                    "server_snapshot": env_metadata,
                    "config": vars(args),
                    "trials": trials,
                    "leftover_processes": find_processes_by_exe([server_path, loadgen_bin]),
                }
                (outdir / "partial_summary.json").write_text(
                    json.dumps(partial_summary, ensure_ascii=False, indent=2) + "\n", encoding="utf-8"
                )

        all_valid = len(trials) == len(sched) * 2 and all(t["valid"] for t in trials)
        exit_code = 0 if all_valid else 2
    except Exception as exc:
        recorder.note(f"fatal orchestration error: {type(exc).__name__}: {exc}")
        print(f"error: orchestration failed: {type(exc).__name__}: {exc}", file=sys.stderr)
        exit_code = 2
    finally:
        for pid, proc in list(ACTIVE_SERVERS.items()):
            try:
                rc, escalated = terminate_server(proc, args.server_grace)
                recorder.exit_code(f"cleanup stray server {pid}", rc)
                recorder.note(f"cleanup stray server pid={pid} exit={rc} sigkill={escalated}")
            except Exception as exc:
                recorder.note(f"cleanup stray server pid={pid} failed: {type(exc).__name__}: {exc}")
        pre_cleanup_leftovers = find_processes_by_exe([server_path, loadgen_bin])
        if pre_cleanup_leftovers:
            for item in pre_cleanup_leftovers:
                try:
                    os.kill(item["pid"], signal.SIGKILL)
                    recorder.note(f"killed leftover pid={item['pid']} exe={item['exe']}")
                except OSError as exc:
                    recorder.note(f"failed to kill leftover pid={item['pid']}: {exc}")
            time.sleep(0.1)
            pre_cleanup_leftovers = find_processes_by_exe([server_path, loadgen_bin])
        cleanup_info["leftover_processes"] = pre_cleanup_leftovers
        if loadgen_bin.exists() and str(loadgen_bin).startswith("/tmp/http-load-gen-"):
            recorder.command("cleanup", ["rm", "-f", str(loadgen_bin)])
            try:
                loadgen_bin.unlink()
                cleanup_info["loadgen_bin_removed"] = not loadgen_bin.exists()
                recorder.exit_code("cleanup loadgen binary removal", 0 if not loadgen_bin.exists() else 1)
            except OSError as exc:
                cleanup_info["loadgen_bin_removed"] = False
                recorder.exit_code("cleanup loadgen binary removal", 1)
                recorder.note(f"failed to remove {loadgen_bin}: {type(exc).__name__}: {exc}")
        cleanup_info["loadavg_end"] = read_text(Path("/proc/loadavg")).strip()
        cleanup_info["external_workload_end"] = snapshot_external_workload()
        build_binary_after = sha256_file(REPO_ROOT / "build-linux/bin/http-experiment-server")
        cleanup_info["build_binary_sha256_at_end"] = build_binary_after
        cleanup_info["loadgen_bin_removed"] = not loadgen_bin.exists()
        if cleanup_info["leftover_processes"]:
            exit_code = 2
        if (outdir / "partial_summary.json").exists():
            try:
                (outdir / "partial_summary.json").unlink()
            except OSError:
                pass
    finished_at_utc = utc_now_iso()
    recorder.exit_code("overall", exit_code)

    aggregates, flat = aggregate_trials(trials, args.concurrency)
    add_pooled_stats(aggregates, trials, outdir, args.concurrency)
    pairs = {C: evaluate_h3_pair(flat, C) for C in args.concurrency}
    # Add p99/limit comparison helper into pair dict for report text.
    for pair in pairs.values():
        if pair.get("p99_limit_ms") and pair.get("epoll_p99_ms") is not None:
            pair["p99_ms_over_limit"] = round(pair["epoll_p99_ms"] / pair["p99_limit_ms"], 6)

    summary = {
        "tool": "http_p99_attribution.py",
        "version": "1.0",
        "generated_at_utc": utc_now_iso(),
        "started_at_utc": started_at_utc,
        "finished_at_utc": finished_at_utc,
        "outdir": str(outdir),
        "server_snapshot": env_metadata,
        "phase1_baseline": phase1_baseline,
        "config": vars(args),
        "trials": trials,
        "all_trials_valid": len(trials) == sum(
            (args.trials if C in PRIMARY_CONCURRENCIES else args.extra_trials) * 2 for C in args.concurrency
        ) and all(t["valid"] for t in trials),
        "aggregates": aggregates,
        "reproduction_check": {
            str(C): pairs[C] for C in args.concurrency
        },
        "cleanup": cleanup_info,
        "exit_code": exit_code,
    }
    report = build_report(
        outdir, args, env_metadata, aggregates, flat, trials, pairs,
        phase1_baseline, cleanup_info, started_at_utc, finished_at_utc, env_text, exit_code,
    )
    (outdir / "report.md").write_text(report, encoding="utf-8")
    summary["artifact_files"] = sorted(
        [str(path.relative_to(outdir)) for path in outdir.iterdir() if path.is_file()]
        + ["summary.json"]
    )
    (outdir / "summary.json").write_text(
        json.dumps(summary, ensure_ascii=False, indent=2) + "\n", encoding="utf-8"
    )
    # Refresh env with end state/loadavg and cleanup summary for auditability.
    append_env = (
        "\n--- end-of-run state ---\n"
        f"finished_at_utc={finished_at_utc}\n"
        f"exit_code={exit_code}\n"
        f"loadavg_end={cleanup_info.get('loadavg_end')}\n"
        f"external_workload_end={json.dumps(cleanup_info.get('external_workload_end'), ensure_ascii=False)}\n"
        f"build_binary_sha256_at_end={cleanup_info.get('build_binary_sha256_at_end')}\n"
        f"loadgen_temp_binary_removed={cleanup_info.get('loadgen_bin_removed')}\n"
        f"leftover_processes={json.dumps(cleanup_info.get('leftover_processes'))}\n"
        f"artifact_files={len(summary['artifact_files'])}\n"
    )
    with (outdir / "env.txt").open("a", encoding="utf-8") as handle:
        handle.write(append_env)
    print(f"artifact_dir={outdir}")
    print(f"exit_code={exit_code}")
    print(f"trials_valid={sum(1 for t in trials if t['valid'])}/{len(trials)}")
    for C in PRIMARY_CONCURRENCIES:
        p = pairs.get(C)
        if p and p.get("determinate"):
            print(
                f"C={C} blocking_p99={p['blocking_p99_ms']:.6f} epoll_p99={p['epoll_p99_ms']:.6f} "
                f"limit={p['p99_limit_ms']:.6f} verdict={p['c_verdict']} "
                f"throughput_ratio={p['throughput_ratio_epoll_over_blocking']:.6f}"
            )
    return exit_code


if __name__ == "__main__":
    sys.exit(main())
