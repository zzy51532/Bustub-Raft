#!/usr/bin/env python3
"""E-commerce showcase Step 10: /healthz isolation under slow HTTP clients.

Thin stdlib orchestrator around the verified ``scripts/linux/http_server_bench.py``.
It runs two fresh functional isolation scenarios into one evidence directory:

* ``slow-probe``  -- backends ``blocking,epoll``; slow client A holds a partial
  request header while sequential ``/healthz`` probes run, then A is closed and
  recovery probes run.
* ``slow-reader`` -- backend ``epoll`` only (harness rule); non-reading ``/blob``
  clients stay open while probes run; the server write timeout must cut them off
  and return fds/threads to idle before recovery probes.

No server logic is duplicated here: the wrapper only invokes the harness,
validates its exit code / summary JSON / evidence files, and writes
``isolation_summary.json``.

Exit codes: 0 = both scenarios PASS; 1 = at least one check failed; 2 = setup error.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
import socket
import subprocess
import sys
import time
from datetime import datetime, timezone
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TOOL_VERSION = "1.0"
PROBE_BACKENDS = ("blocking", "epoll")
SLOW_READER_CHECKS = (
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
CAVEATS = [
    "HTTP experiment server is an isolated harness with its own I/O backend; this proves "
    "functional isolation of /healthz, not BusTub SQL query concurrency or production capacity.",
    "Local WSL2 single-host loopback (127.0.0.1); latencies are client-side wall-clock "
    "measurements from a few functional trials, not a throughput ranking.",
    "Co-resident workload: another agent's 128-client SQL benchmarks were running on the "
    "same WSL2 host during this run; absolute latencies are reported as-is.",
    "slow-probe covers blocking and epoll; slow-reader is epoll-only by harness design "
    "(blocking is the Phase 0 pathology baseline and is not a valid slow-reader target).",
    "Only fresh evidence from this run directory is aggregated; prior artifacts/http-experiment "
    "numbers are not merged.",
]


def utc_now() -> str:
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def git_info() -> dict:
    info = {"branch": None, "head": None}
    for key, rev_args in (("branch", ["rev-parse", "--abbrev-ref", "HEAD"]), ("head", ["rev-parse", "--short", "HEAD"])):
        try:
            info[key] = subprocess.check_output(
                ["git", "-C", str(ROOT), *rev_args], text=True, stderr=subprocess.DEVNULL
            ).strip()
        except (OSError, subprocess.SubprocessError):
            pass
    return info


def load_json(path: Path) -> dict | None:
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
        return data if isinstance(data, dict) else None
    except (OSError, ValueError):
        return None


def compact_stats(stats: dict | None) -> dict:
    stats = stats or {}
    lat = stats.get("latency_ms_success") or {}
    keys = ("min", "p50", "p95", "p99", "max", "mean")
    return {
        "total": stats.get("total"),
        "ok": stats.get("ok"),
        "failed": stats.get("failed"),
        "timeouts": stats.get("timeouts"),
        "success_rate": stats.get("success_rate"),
        "latency_ms": {k: lat.get(k) for k in keys},
    }


def compact_resources(block: dict | None) -> dict:
    src = (block or {}).get("resources_across_trials") or {}
    out = {}
    for phase in ("idle", "during", "after", "peak"):
        phase_src = src.get(phase) or {}
        row = {}
        for metric in ("fd_count", "threads", "rss_kb"):
            val = phase_src.get(metric)
            if isinstance(val, dict):
                row[metric] = {"median": val.get("median"), "min": val.get("min"), "max": val.get("max")}
        out[phase] = row
    return out


def value_range(values: list) -> list | None:
    vals = [v for v in values if isinstance(v, (int, float))]
    return [min(vals), max(vals)] if vals else None


def validate_slow_probe(summary: dict | None, trials: int, probes: int, recovery: int):
    ok_by_backend, reasons = {}, {}
    sp = (summary or {}).get("slow_probe") or {}
    by_backend = sp.get("by_backend") or {}
    for backend in PROBE_BACKENDS:
        block = by_backend.get(backend)
        errs: list[str] = []
        ok_by_backend[backend] = False
        if not isinstance(block, dict):
            reasons[backend] = ["missing backend block"]
            continue
        if block.get("trials_total") != trials or block.get("trials_valid") != trials:
            errs.append(f"trials valid={block.get('trials_valid')}/{block.get('trials_total')} expected {trials}/{trials}")
        if block.get("trials_with_all_recovery_probes_ok") != trials:
            errs.append(f"trials with all recovery probes ok={block.get('trials_with_all_recovery_probes_ok')}/{trials}")
        # The blocking backend is the Phase 0 control: its hold probes are expected
        # to stall behind slow client A. Only epoll must keep answering during the hold.
        if backend == "epoll" and block.get("trials_with_all_hold_probes_ok") != trials:
            errs.append(f"trials with all hold probes ok={block.get('trials_with_all_hold_probes_ok')}/{trials}")
        rows = block.get("trials") or []
        if len(rows) != trials:
            errs.append(f"trial rows={len(rows)} expected {trials}")
        for t in rows:
            tag = f"trial {t.get('trial')}"
            hp, rp = t.get("hold_probes") or {}, t.get("recovery_probes") or {}
            if t.get("valid") is not True:
                errs.append(f"{tag} invalid: {t.get('error')}")
            if hp.get("total") != probes:
                errs.append(f"{tag} hold probes attempted={hp.get('total')} expected {probes}")
            if backend == "epoll" and hp.get("ok") != probes:
                errs.append(f"{tag} hold probes ok={hp.get('ok')}/{hp.get('total')} expected {probes}/{probes}")
            if rp.get("total") != recovery or rp.get("ok") != recovery:
                errs.append(f"{tag} recovery probes {rp.get('ok')}/{rp.get('total')} expected {recovery}/{recovery}")
            open_ms, hold_ms = t.get("a_open_before_probes_ms"), t.get("a_hold_total_ms")
            if not isinstance(open_ms, (int, float)) or not isinstance(hold_ms, (int, float)) or not hold_ms > open_ms:
                errs.append(f"{tag} slow client A not confirmed open through probes (open={open_ms}, hold_total={hold_ms})")
            if not (t.get("server_exit") or {}).get("exited"):
                errs.append(f"{tag} server process did not exit")
        ok_by_backend[backend] = not errs
        reasons[backend] = errs
    return ok_by_backend, reasons


def validate_slow_reader(summary: dict | None, trials: int, configured_readers: int):
    errs: list[str] = []
    sr = (summary or {}).get("slow_reader") or {}
    block = (sr.get("by_backend") or {}).get("epoll")
    if not isinstance(block, dict):
        return False, ["missing epoll backend block"]
    if (block.get("trials_total"), block.get("trials_valid"), block.get("trials_passed")) != (trials, trials, trials):
        errs.append(
            f"trials total/valid/passed={block.get('trials_total')}/{block.get('trials_valid')}/{block.get('trials_passed')} expected {trials}/{trials}/{trials}"
        )
    checks = block.get("checks_all_valid_trials") or {}
    required = sr.get("required_checks") or block.get("required_checks") or list(SLOW_READER_CHECKS)
    for name in required:
        if checks.get(name) is not True:
            errs.append(f"required check false: {name}")
    rows = block.get("trials") or []
    if len(rows) != trials:
        errs.append(f"trial rows={len(rows)} expected {trials}")
    for t in rows:
        tag = f"trial {t.get('trial')}"
        hp, rp = t.get("hold_probes") or {}, t.get("recovery_probes") or {}
        if t.get("valid") is not True or t.get("passed") is not True:
            errs.append(f"{tag} valid={t.get('valid')} passed={t.get('passed')} failed_checks={t.get('failed_checks')}")
        if t.get("probes_overlapped_write_window") is not True:
            errs.append(f"{tag} probes did not start before the write deadline")
        if not ((hp.get("ok") == hp.get("total")) and isinstance(hp.get("total"), int) and hp.get("total", 0) > 0):
            errs.append(f"{tag} hold probes {hp.get('ok')}/{hp.get('total')}")
        if not ((rp.get("ok") == rp.get("total")) and isinstance(rp.get("total"), int) and rp.get("total", 0) > 0):
            errs.append(f"{tag} recovery probes {rp.get('ok')}/{rp.get('total')}")
    expected_readers = trials * configured_readers
    sent = block.get("readers_sent_total")
    if block.get("readers_attempted") != expected_readers or sent != expected_readers:
        errs.append(f"readers attempted/sent={block.get('readers_attempted')}/{sent} expected {expected_readers}")
    if block.get("readers_released_after_timeout_total") != sent:
        errs.append(f"readers released={block.get('readers_released_after_timeout_total')}/{sent}")
    if block.get("readers_truncated_total") != sent:
        errs.append(f"readers truncated={block.get('readers_truncated_total')}/{sent}")
    if block.get("readers_blob_body_complete_total") != 0:
        errs.append(f"readers with complete 8MiB blob={block.get('readers_blob_body_complete_total')} expected 0")
    return not errs, errs


def run_harness(cmd: list[str], outdir: Path, timeout_s: float) -> dict:
    stdout_log, stderr_log = outdir / "harness_stdout.log", outdir / "harness_stderr.log"
    started = time.perf_counter()
    timed_out = False
    with stdout_log.open("w", encoding="utf-8") as so, stderr_log.open("w", encoding="utf-8") as se:
        try:
            proc = subprocess.run(cmd, cwd=str(ROOT), stdout=so, stderr=se, timeout=timeout_s, check=False)
            returncode = proc.returncode
        except subprocess.TimeoutExpired:
            timed_out, returncode = True, 124
    return {
        "returncode": returncode,
        "timed_out": timed_out,
        "duration_s": round(time.perf_counter() - started, 3),
        "stdout_log": str(stdout_log),
        "stderr_log": str(stderr_log),
    }


def list_server_processes() -> list[int]:
    found = []
    proc_root = Path("/proc")
    if not proc_root.is_dir():
        return found
    for entry in proc_root.iterdir():
        if not entry.name.isdigit():
            continue
        try:
            exe = os.readlink(entry / "exe")
        except OSError:
            continue
        if os.path.basename(exe) == "http-experiment-server":
            found.append(int(entry.name))
    return sorted(found)


def open_tcp_ports(ports: list[int]) -> list[int]:
    still_open = []
    for port in sorted(set(ports)):
        sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        sock.settimeout(0.2)
        try:
            if sock.connect_ex(("127.0.0.1", port)) == 0:
                still_open.append(port)
        finally:
            sock.close()
    return still_open


def fmt_num(val, digits: int = 3) -> str:
    return "n/a" if not isinstance(val, (int, float)) else f"{val:.{digits}f}".rstrip("0").rstrip(".")


def parse_args(argv: list[str]) -> argparse.Namespace:
    p = argparse.ArgumentParser(description="Showcase: /healthz isolation under slow HTTP clients (fresh real runs)", formatter_class=argparse.ArgumentDefaultsHelpFormatter)
    p.add_argument("--server", default=str(ROOT / "build-linux/bin/http-experiment-server"), help="http-experiment-server binary")
    p.add_argument("--harness", default=str(ROOT / "scripts/linux/http_server_bench.py"), help="existing HTTP isolation harness")
    p.add_argument("--out-root", default=str(ROOT / "artifacts/ecommerce-showcase"), help="evidence root; run dir is <out-root>/http_<timestamp>")
    p.add_argument("--trials", type=int, default=3, help="trials per backend (slow-probe) / per run (slow-reader)")
    p.add_argument("--probes", type=int, default=10, help="hold probes per slow-probe trial")
    p.add_argument("--recovery-probes", type=int, default=3, help="recovery probes per trial (both scenarios)")
    p.add_argument("--timeout", type=float, default=1.0, help="per-request timeout for slow-probe (seconds)")
    p.add_argument("--reader-probes", type=int, default=20, help="hold probes per slow-reader trial")
    p.add_argument("--reader-timeout", type=float, default=5.0, help="per-request timeout for slow-reader (seconds)")
    p.add_argument("--slow-readers", type=int, default=16, help="non-reading /blob clients held in slow-reader")
    p.add_argument("--slow-reader-bytes", type=int, default=8388608, help="/blob body size for slow-reader")
    p.add_argument("--max-output-bytes", type=int, default=16777216, help="server --max-output-bytes for slow-reader")
    p.add_argument("--write-timeout-ms", type=int, default=200, help="server --write-timeout-ms for slow-reader")
    p.add_argument("--harness-timeout", type=float, default=600.0, help="wall-clock limit per harness subprocess (seconds)")
    p.add_argument("--ci", action="store_true", help="stdout is exactly one compact JSON line; progress goes to stderr")
    args = p.parse_args(argv)
    for name in ("trials", "probes", "recovery_probes", "reader_probes", "slow_readers", "slow_reader_bytes", "max_output_bytes", "write_timeout_ms"):
        if getattr(args, name) <= 0:
            p.error(f"--{name.replace('_', '-')} must be positive")
    for name in ("timeout", "reader_timeout", "harness_timeout"):
        if getattr(args, name) <= 0:
            p.error(f"--{name.replace('_', '-')} must be positive")
    args.server, args.harness, args.out_root = Path(args.server).resolve(), Path(args.harness).resolve(), Path(args.out_root).resolve()
    if not args.server.is_file() or not os.access(args.server, os.X_OK):
        p.error(f"server binary missing or not executable: {args.server}")
    if not args.harness.is_file():
        p.error(f"harness missing: {args.harness}")
    if not sys.platform.startswith("linux"):
        p.error("slow-reader requires Linux (/proc sampling + epoll); run this script inside WSL2")
    return args


def main(argv: list[str]) -> int:
    args = parse_args(argv)
    started_wall = time.perf_counter()
    out_root = args.out_root
    out_root.mkdir(parents=True, exist_ok=True)
    stamp = datetime.now().strftime("%Y%m%d_%H%M%S")
    run_dir, suffix = out_root / f"http_{stamp}", 2
    while run_dir.exists():
        run_dir = out_root / f"http_{stamp}_{suffix}"
        suffix += 1
    run_dir.mkdir(parents=True)
    def rel(path: Path) -> str:
        try:
            return str(path.resolve().relative_to(ROOT))
        except ValueError:
            return str(path)
    load_start = Path("/proc/loadavg").read_text().strip().split()[:3] if Path("/proc/loadavg").is_file() else None
    py = sys.executable
    configs = {
        "slow-probe": [py, str(args.harness), "--server", str(args.server), "--outdir", str(run_dir / "slow-probe"), "--scenario", "slow-probe", "--backend", "blocking,epoll", "--trials", str(args.trials), "--probes", str(args.probes), "--recovery-probes", str(args.recovery_probes), "--timeout", str(args.timeout)],
        "slow-reader": [py, str(args.harness), "--server", str(args.server), "--outdir", str(run_dir / "slow-reader"), "--scenario", "slow-reader", "--backend", "epoll", "--trials", str(args.trials), "--slow-readers", str(args.slow_readers), "--slow-reader-bytes", str(args.slow_reader_bytes), "--max-output-bytes", str(args.max_output_bytes), "--write-timeout-ms", str(args.write_timeout_ms), "--probe-count", str(args.reader_probes), "--recovery-probes", str(args.recovery_probes), "--timeout", str(args.reader_timeout)],
    }
    runs, summaries = {}, {}
    for scenario in ("slow-probe", "slow-reader"):
        outdir = run_dir / scenario
        outdir.mkdir(parents=True)
        print(f"[isolation] running {scenario} -> {rel(outdir)}", file=sys.stderr, flush=True)
        runs[scenario] = run_harness(configs[scenario], outdir, args.harness_timeout)
        summaries[scenario] = load_json(outdir / f"summary_{scenario}.json")
        print(f"[isolation] {scenario} harness exit={runs[scenario]['returncode']} duration={runs[scenario]['duration_s']}s", file=sys.stderr, flush=True)

    # ---- compact scenario views ----
    probe_summary, reader_summary = summaries["slow-probe"], summaries["slow-reader"]
    probe_view = {}
    probe_by = ((probe_summary or {}).get("slow_probe") or {}).get("by_backend") or {}
    for backend in PROBE_BACKENDS:
        block = probe_by.get(backend) if isinstance(probe_by.get(backend), dict) else {}
        rows = block.get("trials") or []
        probe_view[backend] = {
            "trials_total": block.get("trials_total"),
            "trials_valid": block.get("trials_valid"),
            "hold": compact_stats(block.get("hold_probes_total")),
            "recovery": compact_stats(block.get("recovery_probes_total")),
            "trials_with_all_hold_probes_ok": block.get("trials_with_all_hold_probes_ok"),
            "trials_with_all_recovery_probes_ok": block.get("trials_with_all_recovery_probes_ok"),
            "a_open_before_probes_ms_range": value_range([t.get("a_open_before_probes_ms") for t in rows]),
            "a_hold_total_ms_range": value_range([t.get("a_hold_total_ms") for t in rows]),
            "all_trial_servers_exited": bool(rows) and all((t.get("server_exit") or {}).get("exited") for t in rows),
            "resources": compact_resources(block),
        }
    reader_view = {}
    reader_sr = (reader_summary or {}).get("slow_reader") or {}
    reader_by = reader_sr.get("by_backend") or {}
    rblock = reader_by.get("epoll") if isinstance(reader_by.get("epoll"), dict) else {}
    rrows = rblock.get("trials") or []
    reader_view["epoll"] = {
        "trials_total": rblock.get("trials_total"),
        "trials_valid": rblock.get("trials_valid"),
        "trials_passed": rblock.get("trials_passed"),
        "hold": compact_stats(rblock.get("hold_probes_total")),
        "recovery": compact_stats(rblock.get("recovery_probes_total")),
        "trials_with_probes_starting_before_write_deadline": rblock.get("trials_with_probes_starting_before_write_deadline"),
        "readers": {
            "configured_per_trial": args.slow_readers,
            "attempted": rblock.get("readers_attempted"),
            "sent": rblock.get("readers_sent_total"),
            "closed_by_peer": rblock.get("readers_closed_by_peer_total"),
            "released_after_timeout": rblock.get("readers_released_after_timeout_total"),
            "truncated": rblock.get("readers_truncated_total"),
            "blob_body_complete": rblock.get("readers_blob_body_complete_total"),
            "bytes_received_median": (rblock.get("readers_bytes_received") or {}).get("median"),
            "expected_blob_wire_bytes": next((t.get("expected_blob_wire_bytes") for t in rrows if t.get("expected_blob_wire_bytes")), None),
        },
        "checks_all_valid_trials": rblock.get("checks_all_valid_trials"),
        "required_checks": reader_sr.get("required_checks") or rblock.get("required_checks"),
        "info_checks": reader_sr.get("info_checks") or rblock.get("info_checks"),
        "resources": compact_resources(rblock),
    }

    # ---- gates ----
    checks: list[dict] = []
    def add(name: str, ok: bool, detail: str = "") -> None:
        checks.append({"name": name, "ok": bool(ok), "detail": detail})
    probe_s_exit = runs["slow-probe"]["returncode"] == 0 and not runs["slow-probe"]["timed_out"]
    add("slow_probe_harness_exit_zero", probe_s_exit, f"exit={runs['slow-probe']['returncode']} timed_out={runs['slow-probe']['timed_out']}")
    probe_exit_ok = bool(probe_summary and probe_summary.get("exit_ok") is True and probe_summary.get("trials_valid") == probe_summary.get("trials_total"))
    add("slow_probe_summary_exit_ok", probe_exit_ok, f"exit_ok={(probe_summary or {}).get('exit_ok')} trials_valid={(probe_summary or {}).get('trials_valid')}/{(probe_summary or {}).get('trials_total')}")
    probe_ok, probe_reasons = validate_slow_probe(probe_summary, args.trials, args.probes, args.recovery_probes)
    for backend in PROBE_BACKENDS:
        hv, rv_ = probe_view[backend]["hold"], probe_view[backend]["recovery"]
        if backend == "blocking":
            gate_name = "slow_probe_blocking_baseline_valid"
            default_detail = (
                f"control baseline characterized: client A held through {args.probes} probes; "
                f"hold probes {hv['ok']}/{hv['total']} ok ({hv['timeouts']} timeouts); "
                f"recovery {rv_['ok']}/{rv_['total']} ok after close"
            )
        else:
            gate_name = "slow_probe_epoll_isolated"
            default_detail = f"{args.trials} trials, client A held through {args.probes} probes, all probes ok, then closed"
        add(gate_name, probe_ok.get(backend, False), "; ".join(probe_reasons.get(backend) or []) or default_detail)
    reader_s_exit = runs["slow-reader"]["returncode"] == 0 and not runs["slow-reader"]["timed_out"]
    add("slow_reader_harness_exit_zero", reader_s_exit, f"exit={runs['slow-reader']['returncode']} timed_out={runs['slow-reader']['timed_out']}")
    reader_exit_ok = bool(reader_summary and reader_summary.get("exit_ok") is True and reader_summary.get("trials_valid") == reader_summary.get("trials_total") and reader_summary.get("trials_passed") == reader_summary.get("trials_total"))
    add("slow_reader_summary_exit_ok", reader_exit_ok, f"exit_ok={(reader_summary or {}).get('exit_ok')} passed={(reader_summary or {}).get('trials_passed')}/{(reader_summary or {}).get('trials_total')}")
    reader_ok, reader_errs = validate_slow_reader(reader_summary, args.trials, args.slow_readers)
    add("slow_reader_epoll_isolated", reader_ok, "; ".join(reader_errs) or f"{args.trials} trials, {args.slow_readers * args.trials} slow readers cut off and reclaimed")
    missing: list[str] = []
    trial_ports: list[int] = []
    for scenario, summary, key in (("slow-probe", probe_summary, "slow_probe"), ("slow-reader", reader_summary, "slow_reader")):
        if summary is None:
            missing.append(f"{scenario}/summary_{scenario}.json")
            continue
        for fld in ("stdout_log", "stderr_log"):
            if not Path(runs[scenario][fld]).is_file():
                missing.append(f"{scenario}/{Path(runs[scenario][fld]).name}")
        blocks = ((summary.get(key) or {}).get("by_backend") or {}).items()
        for _, block in blocks:
            for t in (block or {}).get("trials") or []:
                if isinstance(t.get("port"), int):
                    trial_ports.append(t["port"])
                for fld in ("raw_csv", "readers_csv", "resource_csv"):
                    if t.get(fld) and not (run_dir / scenario / t[fld]).is_file():
                        missing.append(f"{scenario}/{t[fld]}")
    add("evidence_files_present", not missing, ", ".join(missing) or "summary JSON + raw/resource/reader CSVs + server logs present")
    leftovers = list_server_processes()
    add("no_leftover_http_experiment_server", not leftovers, f"pids={leftovers}")
    still_open = open_tcp_ports(trial_ports)
    add("trial_ports_closed", bool(trial_ports) and not still_open, f"checked={sorted(set(trial_ports))} still_open={still_open}")
    passed = all(c["ok"] for c in checks)
    checks_passed = sum(1 for c in checks if c["ok"])
    load_end = Path("/proc/loadavg").read_text().strip().split()[:3] if Path("/proc/loadavg").is_file() else None
    exit_code = 0 if passed else 1
    def scenario_result(scenario: str, key: str, view: dict, gate_ok: bool) -> dict:
        outdir = run_dir / scenario
        result = {
            "outdir": str(outdir), "outdir_relative": rel(outdir),
            "command": configs[scenario], "exit_code": runs[scenario]["returncode"], "timed_out": runs[scenario]["timed_out"],
            "duration_s": runs[scenario]["duration_s"], "passed": gate_ok and runs[scenario]["returncode"] == 0,
            "summary_json": str(outdir / f"summary_{scenario}.json"), "summary_json_relative": rel(outdir / f"summary_{scenario}.json"),
            "harness_stdout_log": rel(Path(runs[scenario]["stdout_log"])), "harness_stderr_log": rel(Path(runs[scenario]["stderr_log"])),
            "harness_summary_exit_ok": bool((summaries[scenario] or {}).get("exit_ok")),
            "by_backend": view,
        }
        return result
    summary = {
        "tool": {"name": "showcase_http_isolation.py", "version": TOOL_VERSION, "generated_at_utc": utc_now(), "python": platform.python_version(), "platform": platform.platform(), "duration_s": round(time.perf_counter() - started_wall, 3)},
        "run_dir": str(run_dir), "run_dir_relative": rel(run_dir),
        "repo": {"root": str(ROOT), **git_info()},
        "server": {"path": str(args.server), "sha256": sha256(args.server), "size_bytes": args.server.stat().st_size},
        "harness": {"path": str(args.harness), "sha256": sha256(args.harness)},
        "environment": {"loadavg_start": load_start, "loadavg_end": load_end},
        "config": {"trials": args.trials, "probes": args.probes, "recovery_probes": args.recovery_probes, "timeout_s": args.timeout, "reader_probes": args.reader_probes, "reader_timeout_s": args.reader_timeout, "slow_readers": args.slow_readers, "slow_reader_bytes": args.slow_reader_bytes, "max_output_bytes": args.max_output_bytes, "write_timeout_ms": args.write_timeout_ms},
        "overall": {"passed": passed, "exit_code": exit_code, "checks_passed": checks_passed, "checks_total": len(checks)},
        "checks": checks,
        "scenarios": {"slow-probe": scenario_result("slow-probe", "slow_probe", probe_view, probe_ok.get("blocking", False) and probe_ok.get("epoll", False)), "slow-reader": scenario_result("slow-reader", "slow_reader", reader_view, reader_ok)},
        "observations": {"leftover_http_experiment_server_pids": leftovers, "trial_ports_checked": sorted(set(trial_ports)), "trial_ports_still_open": still_open, "slow_reader_closed_by_peer": reader_view["epoll"]["readers"]["closed_by_peer"], "slow_reader_blob_body_complete": reader_view["epoll"]["readers"]["blob_body_complete"]},
        "caveats": CAVEATS,
    }
    summary_path = run_dir / "isolation_summary.json"
    summary_path.write_text(json.dumps(summary, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

    # ---- human / CI output ----
    probe_txt = []
    for backend in PROBE_BACKENDS:
        v = probe_view[backend]
        res = v["resources"]
        probe_txt.append(
            f"  {backend}: trials={v['trials_valid']}/{v['trials_total']} {'isolated' if backend == 'epoll' else 'baseline_valid'}={probe_ok.get(backend)} "
            f"hold={v['hold']['ok']}/{v['hold']['total']} (failed={v['hold']['failed']}, timeouts={v['hold']['timeouts']}) "
            f"p50={fmt_num(v['hold']['latency_ms']['p50'])}ms max={fmt_num(v['hold']['latency_ms']['max'])}ms "
            f"recovery={v['recovery']['ok']}/{v['recovery']['total']} A_open_ms={v['a_open_before_probes_ms_range']} A_hold_ms={v['a_hold_total_ms_range']} "
            f"fd(idle/during/after)={res['idle'].get('fd_count', {}).get('median')}/{res['during'].get('fd_count', {}).get('median')}/{res['after'].get('fd_count', {}).get('median')}"
        )
    rv = reader_view["epoll"]
    rr = rv["readers"]
    human = [
        "=== E-commerce showcase Step 10: /healthz slow-client isolation ===",
        f"overall: {'PASS' if passed else 'FAIL'} ({checks_passed}/{len(checks)} checks) exit_code={exit_code} duration={summary['tool']['duration_s']}s",
        f"run_dir: {rel(run_dir)}",
        f"slow-probe: harness_exit={runs['slow-probe']['returncode']} passed={probe_s_exit and probe_exit_ok and probe_ok.get('blocking', False) and probe_ok.get('epoll', False)}",
        *probe_txt,
        "  note: blocking is the Phase 0 control (hold probes starve behind client A); epoll is the isolation target that must answer while A is held.",
        f"slow-reader: harness_exit={runs['slow-reader']['returncode']} passed={reader_ok}",
        f"  epoll: trials={rv['trials_valid']}/{rv['trials_total']} passed={rv['trials_passed']}/{rv['trials_total']} hold={rv['hold']['ok']}/{rv['hold']['total']} p50={fmt_num(rv['hold']['latency_ms']['p50'])}ms max={fmt_num(rv['hold']['latency_ms']['max'])}ms recovery={rv['recovery']['ok']}/{rv['recovery']['total']}",
        f"         readers: sent={rr['sent']} closed_by_peer={rr['closed_by_peer']} released={rr['released_after_timeout']} truncated={rr['truncated']} complete_blob={rr['blob_body_complete']} bytes_median={rr['bytes_received_median']}",
        f"         fd(idle/during/after)={rv['resources']['idle'].get('fd_count', {}).get('median')}/{rv['resources']['during'].get('fd_count', {}).get('median')}/{rv['resources']['after'].get('fd_count', {}).get('median')} threads(idle/after)={rv['resources']['idle'].get('threads', {}).get('median')}/{rv['resources']['after'].get('threads', {}).get('median')}",
        "checks: " + ", ".join(f"{c['name']}={'ok' if c['ok'] else 'FAIL'}" for c in checks),
        f"summary_json: {rel(summary_path)}",
    ]
    human_text = "\n".join(human)
    def probe_ci(backend: str) -> dict:
        v = probe_view[backend]
        h = v["hold"]
        total = h["total"]
        return {
            "gate_ok": probe_ok.get(backend, False), "trials": v["trials_valid"],
            "hold_ok": h["ok"], "hold_total": total, "hold_failed": h["failed"], "hold_timeouts": h["timeouts"],
            "hold_all_timed_out": bool(isinstance(total, int) and total > 0 and h["timeouts"] == total),
            "hold_p50_ms": h["latency_ms"]["p50"], "hold_max_ms": h["latency_ms"]["max"],
            "recovery_ok": v["recovery"]["ok"], "recovery_total": v["recovery"]["total"],
            "a_open_ms_range": v["a_open_before_probes_ms_range"], "a_hold_ms_range": v["a_hold_total_ms_range"],
        }
    if args.ci:
        print(human_text, file=sys.stderr, flush=True)
        ci = {
            "passed": passed, "exit_code": exit_code, "run_dir": rel(run_dir),
            "checks_passed": checks_passed, "checks_total": len(checks),
            "slow_probe": {
                "exit_code": runs["slow-probe"]["returncode"],
                "passed": probe_s_exit and probe_exit_ok and probe_ok.get("blocking", False) and probe_ok.get("epoll", False),
                "blocking_baseline_valid": probe_ok.get("blocking", False), "blocking": probe_ci("blocking"),
                "epoll_isolated": probe_ok.get("epoll", False), "epoll": probe_ci("epoll"),
            },
            "slow_reader": {"exit_code": runs["slow-reader"]["returncode"], "isolated": reader_ok, "trials": rv["trials_valid"], "trials_passed": rv["trials_passed"], "hold_ok": rv["hold"]["ok"], "hold_total": rv["hold"]["total"], "hold_p50_ms": rv["hold"]["latency_ms"]["p50"], "hold_max_ms": rv["hold"]["latency_ms"]["max"], "recovery_ok": rv["recovery"]["ok"], "recovery_total": rv["recovery"]["total"], "readers_sent": rr["sent"], "closed_by_peer": rr["closed_by_peer"], "released": rr["released_after_timeout"], "truncated": rr["truncated"], "blob_complete": rr["blob_body_complete"], "fd_idle": rv["resources"]["idle"].get("fd_count", {}).get("median"), "fd_during": rv["resources"]["during"].get("fd_count", {}).get("median"), "fd_after": rv["resources"]["after"].get("fd_count", {}).get("median")},
            "leftover_server_pids": leftovers, "ports_still_open": still_open,
        }
        print(json.dumps(ci, ensure_ascii=False, separators=(",", ":")), flush=True)
    else:
        print(human_text, flush=True)
    return exit_code


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
