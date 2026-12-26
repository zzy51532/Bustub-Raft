#!/usr/bin/env python3
"""Record a real interactive e-commerce dashboard run through a POSIX PTY.

The recorder spawns the real ``scripts/demo/showcase_ecommerce_live.py`` in a
pseudo-terminal with a fixed window size, captures every byte it writes, then
parses the terminal alternate-screen draws into clean text frames:

  recording_<timestamp>/
    terminal_raw.ansi        exact PTY bytes (ANSI included, SHA-256 in manifest)
    terminal_text.txt        ANSI-stripped reader transcript
    frames.json              evenly sampled real full-screen frames (up to --max-frames)
    recording_manifest.json  commands, timings, exit code, live evidence, ANSI audit, validation

No frame is synthesized or edited: each ``text`` is one captured dashboard draw
with CSI/OSC control sequences removed.  This is a terminal recording/replay
kit, not a video encoder: no MP4 is produced.  Python 3 standard library only,
Linux/WSL2 required (POSIX PTY + /proc).  Exit code 0 iff the live run passed
all checks, the terminal was restored, and the recording itself validates.
"""

from __future__ import annotations

import argparse
import errno
import hashlib
import json
import os
import re
import select
import shlex
import signal
import struct
import subprocess
import sys
import time
from datetime import datetime
from pathlib import Path

sys.dont_write_bytecode = True

SCRIPT_PATH = Path(__file__).resolve()
ROOT = SCRIPT_PATH.parents[2]
LIVE_SCRIPT = ROOT / "scripts" / "demo" / "showcase_ecommerce_live.py"
DEFAULT_OUT_ROOT = ROOT / "artifacts" / "ecommerce-showcase"
RECORDING_SCHEMA = "ecommerce-terminal-recording/1"
FRAMES_SCHEMA = "ecommerce-terminal-frames/1"
DEFAULT_OP_DELAY_MS = 160
DEFAULT_TIMEOUT_SECONDS = 120.0
DEFAULT_RECORD_TIMEOUT_SECONDS = 90.0
DEFAULT_REFRESH_MS = 250.0
DEFAULT_COLS = 100
DEFAULT_ROWS = 34
DEFAULT_MAX_FRAMES = 20
CLEANUP_GRACE_SECONDS = 10.0
DEFAULT_SEED = 20261226

# ECMA-48 selectors used by the dashboard: CSI (SGR, home, erase line/screen,
# cursor show/hide, alt-screen), OSC, and two-byte ESC sequences.
CSI_RE = re.compile(r"\x1b\[[0-?]*[ -/]*[@-~]")
OSC_RE = re.compile(r"\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)")
OTHER_ESC_RE = re.compile(r"\x1b[@-Z\\-_]")
CONTROL_RE = re.compile(r"[\x00-\x08\x0b\x0c\x0e-\x1f\x7f]")
FRAME_RE = re.compile(r"\x1b\[H(.*?)\x1b\[J", re.DOTALL)
PROGRESS_RE = re.compile(r"WRITE PROGRESS\s*\[[^\]]*\]\s*(\d+)\s*/\s*(\d+)")
WORKLOAD_T_RE = re.compile(r"t\+\s*([0-9]+(?:\.[0-9]+)?)s")
RUN_DIR_RE = re.compile(r"\[live\] run dir:\s*(\S+)")
TITLE_MARKER = "E-COMMERCE LIVE LEDGER"


class RecorderError(RuntimeError):
    """Configuration/environment error that prevents starting the recording."""


def iso_now(timespec="milliseconds"):
    return datetime.now().astimezone().isoformat(timespec=timespec)


def rel_to_repo(path):
    resolved = Path(path).resolve()
    try:
        return resolved.relative_to(ROOT).as_posix()
    except ValueError:
        return resolved.as_posix()


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def strip_ansi(text):
    text = OSC_RE.sub("", text)
    text = CSI_RE.sub("", text)
    text = OTHER_ESC_RE.sub("", text)
    return text.replace("\x1b", "")


def clean_frame(body):
    """Turn the captured body of one dashboard draw into plain text."""
    text = strip_ansi(body).replace("\r", "")
    text = CONTROL_RE.sub("", text)
    lines = [line.rstrip() for line in text.split("\n")]
    while lines and not lines[0].strip():
        lines.pop(0)
    while lines and not lines[-1].strip():
        lines.pop()
    return "\n".join(lines)


def clean_transcript(raw_text):
    text = strip_ansi(raw_text).replace("\r", "")
    text = CONTROL_RE.sub("", text)
    lines = [line.rstrip() for line in text.split("\n")]
    return "\n".join(lines).strip("\n") + "\n"


def phase_from_frame(text):
    for marker, phase in (
        ("[ PASS ]", "pass"),
        ("[ FAIL ]", "fail"),
        ("[ ABORTED ]", "aborted"),
        ("[ VERIFYING ]", "verifying"),
        ("[ RUNNING ]", "running"),
    ):
        if marker in text:
            return phase
    return "unknown"


def parse_frame_metadata(text):
    progress = None
    match = PROGRESS_RE.search(text)
    if match:
        try:
            progress = {"ok": int(match.group(1)), "total": int(match.group(2))}
        except ValueError:
            progress = None
    t_match = WORKLOAD_T_RE.search(text)
    workload_t = None
    if t_match:
        try:
            workload_t = float(t_match.group(1))
        except ValueError:
            workload_t = None
    return progress, workload_t


def arrival_ms_for_char_end(raw_text, char_end, chunks):
    """Map a decoded-text character offset to the PTY read time when it arrived."""
    if not chunks:
        return None
    end_byte = len(raw_text[:char_end].encode("utf-8"))
    for chunk in chunks:
        if chunk["endOffset"] >= end_byte:
            return chunk["tMs"]
    return chunks[-1]["tMs"]


def parse_frames(raw_text, chunks):
    """Parse real dashboard draws, dedupe consecutive identical screens."""
    frames = []
    for match in FRAME_RE.finditer(raw_text):
        text = clean_frame(match.group(1))
        if not text or TITLE_MARKER not in text:
            continue
        if frames and frames[-1]["text"] == text:
            continue
        progress, workload_t = parse_frame_metadata(text)
        frames.append(
            {
                "seq": len(frames) + 1,
                "sourceIndex": len(frames),
                "phase": phase_from_frame(text),
                "progress": progress,
                "workloadTSec": workload_t,
                "capturedMs": arrival_ms_for_char_end(raw_text, match.end(), chunks),
                "text": text,
            }
        )
    return frames


def select_frames(frames, max_frames):
    count = len(frames)
    if count == 0:
        return []
    if max_frames <= 0 or count <= max_frames:
        indices = list(range(count))
    elif max_frames == 1:
        indices = [count - 1]
    else:
        indices = sorted({round(k * (count - 1) / (max_frames - 1)) for k in range(max_frames)})
        if indices[0] != 0:
            indices.insert(0, 0)
        if indices[-1] != count - 1:
            indices.append(count - 1)
    selected = []
    for seq, index in enumerate(indices, start=1):
        item = dict(frames[index])
        item["seq"] = seq
        item["sourceIndex"] = index
        selected.append(item)
    return selected


def ansi_audit(raw_bytes):
    return {
        "alternateScreenEntered": b"\x1b[?1049h" in raw_bytes,
        "cursorHidden": b"\x1b[?25l" in raw_bytes,
        "alternateScreenLeft": b"\x1b[?1049l" in raw_bytes,
        "cursorShown": b"\x1b[?25h" in raw_bytes,
        "sgrResetSeen": b"\x1b[0m" in raw_bytes,
        "screenClearSeen": b"\x1b[2J" in raw_bytes,
        "frameHomeCount": raw_bytes.count(b"\x1b[H"),
        "frameEndCount": raw_bytes.count(b"\x1b[J"),
        "rawBytes": len(raw_bytes),
        "rawSha256": sha256_bytes(raw_bytes),
    }


def send_group_signal(pid, sig):
    try:
        os.killpg(os.getpgid(pid), sig)
    except (ProcessLookupError, PermissionError, OSError):
        pass


def format_seconds(value):
    return f"{value:g}"


def build_live_command(args, out_root):
    cmd = [
        sys.executable,
        str(LIVE_SCRIPT),
        "--seed",
        str(args.seed),
        "--op-delay-ms",
        str(args.op_delay_ms),
        "--timeout",
        format_seconds(args.timeout),
        "--refresh-ms",
        format_seconds(args.refresh_ms),
        "--out-root",
        str(out_root),
    ]
    if args.keep:
        cmd.append("--keep")
    display_parts = ["python3"]
    for part in cmd[1:]:
        candidate = Path(part)
        display_parts.append(rel_to_repo(candidate) if candidate.is_absolute() else part)
    return cmd, " ".join(shlex.quote(part) for part in display_parts)


def create_recording_dir(out_root):
    out_root.mkdir(parents=True, exist_ok=True)
    stamp = datetime.now().astimezone().strftime("%Y%m%d_%H%M%S")
    suffix = 0
    while True:
        name = f"recording_{stamp}" + (f"_{suffix + 1}" if suffix else "")
        candidate = out_root / name
        try:
            candidate.mkdir(parents=False, exist_ok=False)
            return candidate
        except FileExistsError:
            suffix += 1


def run_pty(cmd, *, cols, rows, record_timeout):
    """Spawn the real dashboard in a PTY, capture raw bytes, and return run facts."""
    if not sys.platform.startswith("linux") or not Path("/proc").is_dir():
        raise RecorderError("this recorder requires Linux/WSL2 (POSIX PTY + /proc); Windows has no POSIX PTY")
    try:
        import fcntl
        import pty
        import termios
    except ImportError as exc:  # pragma: no cover - Windows only
        raise RecorderError(f"POSIX PTY modules are unavailable here ({exc}); run inside WSL2/Linux") from None

    env = os.environ.copy()
    env["TERM"] = "xterm-256color"
    env["COLUMNS"] = str(cols)
    env["LINES"] = str(rows)
    env["PYTHONUNBUFFERED"] = "1"
    env["PYTHONDONTWRITEBYTECODE"] = "1"
    env.pop("NO_COLOR", None)  # capture the colored interactive dashboard

    master_fd, slave_fd = pty.openpty()
    try:
        fcntl.ioctl(slave_fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))
        proc = subprocess.Popen(
            cmd,
            cwd=str(ROOT),
            stdin=slave_fd,
            stdout=slave_fd,
            stderr=slave_fd,
            env=env,
            start_new_session=True,
            close_fds=True,
        )
    except Exception:
        os.close(master_fd)
        os.close(slave_fd)
        raise
    os.close(slave_fd)

    start_mono = time.monotonic()
    raw_parts = []
    chunks = []
    total = 0
    timed_out = False
    interrupted = False
    forced_kill = False
    abort_sent = False
    kill_deadline = None
    exit_seen_at = None
    spawned = True

    try:
        while True:
            now = time.monotonic()
            ready = []
            try:
                ready, _, _ = select.select([master_fd], [], [], 0.05)
            except InterruptedError:
                ready = []
            except KeyboardInterrupt:
                interrupted = True
            if ready:
                try:
                    data = os.read(master_fd, 65536)
                except OSError as exc:
                    if exc.errno == errno.EIO:
                        break
                    raise
                if not data:
                    break
                raw_parts.append(data)
                total += len(data)
                chunks.append({"endOffset": total, "tMs": round((time.monotonic() - start_mono) * 1000, 1)})
                continue

            child_rc = proc.poll()
            if child_rc is not None:
                if exit_seen_at is None:
                    exit_seen_at = now
                elif now - exit_seen_at >= 1.5:
                    break

            if interrupted and not abort_sent and proc.poll() is None:
                abort_sent = True
                kill_deadline = now + CLEANUP_GRACE_SECONDS
                send_group_signal(proc.pid, signal.SIGINT)
            elif not interrupted and not abort_sent and proc.poll() is None and now - start_mono > record_timeout:
                timed_out = True
                abort_sent = True
                kill_deadline = now + CLEANUP_GRACE_SECONDS
                send_group_signal(proc.pid, signal.SIGINT)
            if kill_deadline is not None and proc.poll() is None and now > kill_deadline:
                forced_kill = True
                kill_deadline = None
                send_group_signal(proc.pid, signal.SIGKILL)
    finally:
        try:
            os.close(master_fd)
        except OSError:
            pass
        rc = proc.poll()
        if rc is None:
            try:
                rc = proc.wait(timeout=5.0)
            except subprocess.TimeoutExpired:
                forced_kill = True
                send_group_signal(proc.pid, signal.SIGKILL)
                try:
                    rc = proc.wait(timeout=5.0)
                except subprocess.TimeoutExpired:
                    rc = None
    duration = time.monotonic() - start_mono
    return {
        "rawBytes": b"".join(raw_parts),
        "chunks": chunks,
        "exitCode": rc,
        "durationSeconds": round(duration, 3),
        "timedOut": timed_out,
        "interrupted": interrupted,
        "forcedKill": forced_kill,
        "spawned": spawned,
    }


def discover_live_dir(out_root, before_names, raw_text):
    parsed = RUN_DIR_RE.search(raw_text)
    if parsed:
        candidate = Path(parsed.group(1).strip())
        if candidate.is_dir() and candidate.name not in before_names and (candidate / "live_summary.json").is_file():
            return candidate.resolve()
    candidates = []
    for path in out_root.glob("live_*"):
        if not path.is_dir() or path.name in before_names:
            continue
        summary = path / "live_summary.json"
        if summary.is_file():
            candidates.append(path)
    if not candidates:
        return None
    candidates.sort(key=lambda path: (path / "live_summary.json").stat().st_mtime, reverse=True)
    return candidates[0].resolve()


def load_live_summary(live_dir):
    if live_dir is None:
        return None
    summary_path = live_dir / "live_summary.json"
    try:
        return json.loads(summary_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return None


def write_json_atomic(path, obj):
    tmp = path.with_name(path.name + ".tmp")
    text = json.dumps(obj, ensure_ascii=False, indent=2) + "\n"
    tmp.write_text(text, encoding="utf-8", newline="\n")
    os.replace(tmp, path)


def write_text_atomic(path, text):
    tmp = path.with_name(path.name + ".tmp")
    tmp.write_text(text, encoding="utf-8", newline="\n")
    os.replace(tmp, path)


def build_parser():
    parser = argparse.ArgumentParser(
        description=(
            "Record the real interactive e-commerce terminal dashboard in a PTY, parse its real frames, "
            "and write a replayable recording_<timestamp>/ bundle plus manifest. Linux/WSL2 only; no MP4."
        )
    )
    parser.add_argument("--op-delay-ms", type=int, default=DEFAULT_OP_DELAY_MS, help=f"think time per client op (default: {DEFAULT_OP_DELAY_MS}; larger = more visible progress)")
    parser.add_argument("--timeout", type=float, default=DEFAULT_TIMEOUT_SECONDS, help=f"workload timeout passed to the live script (default: {DEFAULT_TIMEOUT_SECONDS:g} s)")
    parser.add_argument("--record-timeout", type=float, default=DEFAULT_RECORD_TIMEOUT_SECONDS, help=f"outer watchdog for the whole PTY session (default: {DEFAULT_RECORD_TIMEOUT_SECONDS:g} s)")
    parser.add_argument("--refresh-ms", type=float, default=DEFAULT_REFRESH_MS, help=f"dashboard refresh interval (default: {DEFAULT_REFRESH_MS:g} ms)")
    parser.add_argument("--seed", type=int, default=DEFAULT_SEED, help=f"order model seed (default: {DEFAULT_SEED})")
    parser.add_argument("--out-root", default=None, help="evidence root (default: <repo>/artifacts/ecommerce-showcase)")
    parser.add_argument("--cols", type=int, default=DEFAULT_COLS, help=f"PTY columns (default: {DEFAULT_COLS})")
    parser.add_argument("--rows", type=int, default=DEFAULT_ROWS, help=f"PTY rows (default: {DEFAULT_ROWS})")
    parser.add_argument("--max-frames", type=int, default=DEFAULT_MAX_FRAMES, help=f"max real frames kept in frames.json (default: {DEFAULT_MAX_FRAMES}; raw ANSI keeps everything)")
    parser.add_argument("--keep", action="store_true", help="pass --keep to the live script (keeps its /tmp runtime dir for debugging)")
    return parser


def run(args):
    if args.op_delay_ms < 0:
        raise RecorderError("--op-delay-ms must be >= 0")
    if not (args.timeout > 0):
        raise RecorderError("--timeout must be a positive number of seconds")
    if not (args.record_timeout > 0):
        raise RecorderError("--record-timeout must be a positive number of seconds")
    if not (args.refresh_ms >= 50):
        raise RecorderError("--refresh-ms must be >= 50")
    if not (args.cols >= 80 and args.rows >= 24):
        raise RecorderError("--cols must be >= 80 and --rows must be >= 24")
    if args.max_frames < 2:
        raise RecorderError("--max-frames must be >= 2")
    if not LIVE_SCRIPT.is_file():
        raise RecorderError(f"live dashboard script not found: {LIVE_SCRIPT}")
    if not sys.platform.startswith("linux") or not Path("/proc").is_dir():
        raise RecorderError("this recorder requires Linux/WSL2 (POSIX PTY + /proc); on Windows run it via `wsl -e bash`")

    out_root = Path(args.out_root).expanduser().resolve() if args.out_root else DEFAULT_OUT_ROOT
    cmd, command_display = build_live_command(args, out_root)
    before = {path.name for path in out_root.glob("live_*") if path.is_dir()}
    rec_dir = create_recording_dir(out_root)
    recording_id = rec_dir.name
    started_at = iso_now()
    recorded_at = started_at

    try:
        pty_run = run_pty(cmd, cols=args.cols, rows=args.rows, record_timeout=args.record_timeout)
    except RecorderError:
        # Directory was already created; leave a manifest explaining the environment failure.
        raise
    except Exception as exc:
        manifest = {
            "schema": RECORDING_SCHEMA,
            "recordingId": recording_id,
            "recordedAt": recorded_at,
            "startedAt": started_at,
            "finishedAt": iso_now(),
            "durationSeconds": 0.0,
            "exitCode": None,
            "recordingMode": "real-pty-frame-capture",
            "command": cmd,
            "commandDisplay": command_display,
            "terminal": {"cols": args.cols, "rows": args.rows, "term": "xterm-256color"},
            "liveRun": None,
            "validation": {"ok": False, "checks": {"ptyRunStarted": False}, "errors": [f"{type(exc).__name__}: {exc}"]},
            "error": f"{type(exc).__name__}: {exc}",
        }
        write_json_atomic(rec_dir / "recording_manifest.json", manifest)
        raise RecorderError(f"failed to run PTY session: {type(exc).__name__}: {exc}") from exc

    finished_at = iso_now()
    raw_bytes = pty_run["rawBytes"]
    raw_path = rec_dir / "terminal_raw.ansi"
    raw_path.write_bytes(raw_bytes)
    raw_text = raw_bytes.decode("utf-8", errors="replace")
    audit = ansi_audit(raw_bytes)
    frames = parse_frames(raw_text, pty_run["chunks"])
    live_dir = discover_live_dir(out_root, before, raw_text)
    live_summary = load_live_summary(live_dir)

    errors = []
    checks = {
        "exitCodeZero": pty_run["exitCode"] == 0 and not pty_run["timedOut"] and not pty_run["interrupted"] and not pty_run["forcedKill"],
        "recordingWithinWatchdog": not pty_run["timedOut"] and not pty_run["forcedKill"] and not pty_run["interrupted"],
    }
    if not checks["exitCodeZero"]:
        errors.append(
            f"live script exit code {pty_run['exitCode']!r} (timed_out={pty_run['timedOut']}, interrupted={pty_run['interrupted']}, forced_kill={pty_run['forcedKill']})"
        )

    live_run = None
    if live_summary is None or live_dir is None:
        checks["liveSummaryFound"] = False
        checks["liveSummaryPass"] = False
        checks["liveChecksAllPassed"] = False
        errors.append("live_summary.json from this recording session was not found")
    else:
        checks["liveSummaryFound"] = True
        checks["liveSummaryPass"] = live_summary.get("pass") is True and live_summary.get("status") == "PASS"
        total = live_summary.get("checks_total")
        passed = live_summary.get("checks_passed")
        checks["liveChecksAllPassed"] = isinstance(total, int) and passed == total and bool(live_summary.get("checks"))
        checks["liveChecksCount"] = passed == 61 and total == 61
        checks["liveNotAborted"] = live_summary.get("aborted_reason") in (None, "") and live_summary.get("fatal_error") in (None, "") and live_summary.get("timed_out") is False
        checks["liveInteractiveMode"] = live_summary.get("options", {}).get("ci") is False
        checks["liveOpDelayMatches"] = live_summary.get("options", {}).get("op_delay_ms") == args.op_delay_ms
        checks["liveModel220"] = live_summary.get("model", {}).get("row_count") == 220
        failed_checks = live_summary.get("failed_checks") or []
        summary_path = live_dir / "live_summary.json"
        live_run = {
            "runId": live_dir.name,
            "runDir": rel_to_repo(live_dir),
            "summaryRelPath": rel_to_repo(summary_path),
            "pass": live_summary.get("pass") is True,
            "status": live_summary.get("status"),
            "checksPassed": passed,
            "checksTotal": total,
            "failedChecks": failed_checks,
            "workloadWallMs": (live_summary.get("workload") or {}).get("wall_ms"),
            "summaryDurationMs": live_summary.get("duration_ms"),
            "startedAt": live_summary.get("started_at"),
            "finishedAt": live_summary.get("finished_at"),
        }
        for key in ("liveSummaryPass", "liveChecksAllPassed", "liveChecksCount", "liveNotAborted", "liveInteractiveMode", "liveOpDelayMatches", "liveModel220"):
            if not checks[key]:
                errors.append(f"{key} failed")

    # Frame-level validation.
    checks["minimumFrames"] = len(frames) >= 2
    checks["finalFramePass"] = bool(frames) and frames[-1]["phase"] == "pass"
    checks["finalProgress220"] = bool(frames) and frames[-1]["progress"] is not None and frames[-1]["progress"]["ok"] == 220
    progresses = [item["progress"]["ok"] for item in frames if item["progress"] is not None]
    checks["allFramesShowProgress"] = bool(frames) and len(progresses) == len(frames)
    checks["progressNonDecreasing"] = len(progresses) >= 2 and all(b >= a for a, b in zip(progresses, progresses[1:]))
    checks["progressAdvanced"] = len(set(progresses)) >= 2 and bool(progresses) and progresses[0] < progresses[-1]
    checks["firstFrameBeforeCompletion"] = bool(frames) and frames[0]["progress"] is not None and frames[0]["progress"]["ok"] < 220
    checks["runningFramesPresent"] = any(item["phase"] == "running" for item in frames)
    checks["framesAnsiFree"] = all("\x1b" not in item["text"] and not CONTROL_RE.search(item["text"]) for item in frames)
    checks["ansiCleanupObserved"] = all(
        audit[key] for key in ("alternateScreenEntered", "cursorHidden", "alternateScreenLeft", "cursorShown", "sgrResetSeen", "screenClearSeen")
    )
    checks["ansiEnterBeforeLeave"] = raw_bytes.find(b"\x1b[?1049h") != -1 and raw_bytes.find(b"\x1b[?1049h") < raw_bytes.rfind(b"\x1b[?1049l")
    for key in (
        "minimumFrames",
        "finalFramePass",
        "finalProgress220",
        "allFramesShowProgress",
        "progressNonDecreasing",
        "progressAdvanced",
        "firstFrameBeforeCompletion",
        "runningFramesPresent",
        "framesAnsiFree",
        "ansiCleanupObserved",
        "ansiEnterBeforeLeave",
    ):
        if not checks[key]:
            errors.append(f"{key} failed")
    checks["all"] = all(bool(value) for value in checks.values() if isinstance(value, bool))
    ok = checks["all"] and not errors

    selected = select_frames(frames, args.max_frames)
    phases = sorted({item["phase"] for item in frames})
    progress_summary = {
        "first": progresses[0] if progresses else None,
        "last": progresses[-1] if progresses else None,
        "total": frames[-1]["progress"]["total"] if frames and frames[-1]["progress"] else 220,
        "distinctValues": len(set(progresses)),
    }
    terminal = {"cols": args.cols, "rows": args.rows, "term": "xterm-256color"}
    frames_doc = {
        "schema": FRAMES_SCHEMA,
        "recordingId": recording_id,
        "recordedAt": recorded_at,
        "liveRunId": live_dir.name if live_dir is not None else None,
        "source": "PTY capture of scripts/demo/showcase_ecommerce_live.py (interactive dashboard)",
        "commandDisplay": command_display,
        "terminal": {"cols": args.cols, "rows": args.rows},
        "totalDistinctFrames": len(frames),
        "selectedFrames": len(selected),
        "phases": phases,
        "progress": progress_summary,
        "frames": selected,
    }
    write_json_atomic(rec_dir / "frames.json", frames_doc)
    text_path = rec_dir / "terminal_text.txt"
    write_text_atomic(text_path, clean_transcript(raw_text))

    manifest = {
        "schema": RECORDING_SCHEMA,
        "recordingId": recording_id,
        "recordedAt": recorded_at,
        "startedAt": started_at,
        "finishedAt": finished_at,
        "durationSeconds": pty_run["durationSeconds"],
        "exitCode": pty_run["exitCode"],
        "timedOut": pty_run["timedOut"],
        "interrupted": pty_run["interrupted"],
        "forcedKill": pty_run["forcedKill"],
        "recordingMode": "real-pty-frame-capture",
        "command": cmd,
        "commandDisplay": command_display,
        "entryCommand": "python3 " + rel_to_repo(SCRIPT_PATH),
        "cwd": str(ROOT),
        "opDelayMs": args.op_delay_ms,
        "config": {
            "seed": args.seed,
            "opDelayMs": args.op_delay_ms,
            "workloadTimeoutSeconds": args.timeout,
            "recordTimeoutSeconds": args.record_timeout,
            "refreshMs": args.refresh_ms,
            "cols": args.cols,
            "rows": args.rows,
            "maxFrames": args.max_frames,
            "keep": bool(args.keep),
        },
        "terminal": terminal,
        "liveRun": live_run,
        "frames": {
            "distinct": len(frames),
            "selected": len(selected),
            "phases": phases,
            "progress": progress_summary,
            "sampling": "first, last, and evenly spaced distinct screens" if len(frames) > len(selected) else "all distinct screens",
        },
        "ansiAudit": audit,
        "validation": {"ok": ok, "checks": checks, "errors": errors},
        "artifacts": {
            "rawAnsi": "terminal_raw.ansi",
            "terminalText": "terminal_text.txt",
            "frames": "frames.json",
            "manifest": "recording_manifest.json",
        },
        "host": {
            "platform": os.uname().sysname + " " + os.uname().release if hasattr(os, "uname") else sys.platform,
            "python": sys.version.split()[0],
        },
        "notes": [
            "真实 PTY 抓帧：终端看板由 scripts/demo/showcase_ecommerce_live.py 在全新的本地三节点集群上实时绘制。",
            "frames.json 是真实整屏绘制的去控制码文本，最多保留 --max-frames 个等距采样帧；terminal_raw.ansi 保留全部原始字节，可重新解析。",
            "页面回放是离散帧回放，不是实时数据流，也不是连续视频；本工具不生成 MP4。",
            "单机 WSL2 功能演示，不是容量基准；最终通过与否以 live_summary.json 的真实检查与数据库对账为准。",
        ],
    }
    manifest_path = rec_dir / "recording_manifest.json"
    write_json_atomic(manifest_path, manifest)

    print(f"[ecommerce-recorder] recording: {rel_to_repo(rec_dir)}")
    print(
        f"[ecommerce-recorder] session: {pty_run['durationSeconds']:.2f} s, exit {pty_run['exitCode']}, "
        f"pty {args.cols}x{args.rows}, op-delay {args.op_delay_ms} ms"
    )
    if live_summary is not None and live_run is not None:
        print(
            f"[ecommerce-recorder] live run: {live_run['runId']} {live_run['status']} "
            f"{live_run['checksPassed']}/{live_run['checksTotal']} checks, workload wall {live_run['workloadWallMs']} ms"
        )
    print(
        f"[ecommerce-recorder] frames: {len(frames)} distinct, {len(selected)} in frames.json, "
        f"progress {progress_summary['first']}..{progress_summary['last']}, phases {','.join(phases) or 'none'}"
    )
    print(
        "[ecommerce-recorder] ansi audit: "
        + ", ".join(f"{key}={audit[key]}" for key in ("alternateScreenEntered", "cursorHidden", "alternateScreenLeft", "cursorShown", "sgrResetSeen", "screenClearSeen"))
    )
    if ok:
        print(f"[ecommerce-recorder] VALIDATION PASS -> {rel_to_repo(manifest_path)}")
    else:
        print(f"[ecommerce-recorder] VALIDATION FAIL: {'; '.join(errors) or 'unknown error'}", file=sys.stderr)
    if ok:
        return 0
    if pty_run["interrupted"] or pty_run["exitCode"] == 130:
        return 130
    return 1


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        return run(args)
    except RecorderError as exc:
        print(f"[ecommerce-recorder] ERROR: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
