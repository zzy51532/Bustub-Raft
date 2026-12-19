#!/usr/bin/env python3
"""Local demo server for demo-site.

Serves the repository (so ../docs and ../scripts links work) and exposes a
small localhost-only runner API for the seven demo scripts:

    GET  /api/state
    POST /api/run          {"suite": "full"|"system"|"sql"|"membership"|
                                     "btree"|"crash"|"chaos"|"membership_boundaries"}
    GET  /api/job/<job_id>

Only whitelisted script names are executed.  Jobs run one at a time in a
background thread; the browser polls /api/job/<id> for status and the last
log lines.  Results are stored in /var/tmp (or the OS temp dir), never in the
repository.  Requires WSL2/Linux because the demo scripts are bash scripts.

Run from the repository root or from demo-site/:

    python3 demo-site/serve.py 8080
    bash demo-site/serve.sh 8080
"""

from __future__ import annotations

import argparse
import json
import os
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
import uuid
from collections import deque
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import urlparse

ROOT = Path(__file__).resolve().parent.parent
SITE = Path(__file__).resolve().parent
BASELINE_PATH = SITE / "data" / "latest-results.json"
RUN_ROOT = (Path("/var/tmp") if Path("/var/tmp").is_dir() else Path(tempfile.gettempdir())) / "bustub-demo-site-runs"
RUNNER_AVAILABLE = os.name != "nt" and shutil.which("bash") is not None

# suite id -> (script, per-step timeout seconds, extra argv)
SUITES = {
    "system": ("showcase_system.sh", 20, []),
    "sql": ("sql_raft_checks.sh", 20, []),
    "membership": ("showcase_membership.sh", 30, []),
    "btree": ("showcase_btree.sh", 45, []),
    "crash": ("showcase_crash.sh", 20, []),
    "chaos": ("showcase_chaos.sh", 30, []),
    "membership_boundaries": ("showcase_membership_boundaries.sh", 20, []),
    "full": ("showcase_full.sh", 15, ["--extended"]),
}

FULL_TO_SITE = {
    "system": "base",
    "sql": "sql",
    "membership": "membership",
    "btree": "btree",
    "crash": "crash",
    "chaos": "chaos",
    "membership_boundaries": "membership_boundaries",
}

STATE_LOCK = threading.Lock()
CURRENT_JOB = None
LAST_JOB = None
MAX_LOG_LINES = 500


def load_baseline():
    try:
        return json.loads(BASELINE_PATH.read_text(encoding="utf-8"))
    except Exception:
        return None


class Job:
    def __init__(self, suite: str):
        self.id = uuid.uuid4().hex[:12]
        self.suite = suite
        self.status = "running"
        self.started_at = time.time()
        self.finished_at = None
        self.exit_code = None
        self.pid = None
        self.command = ""
        self.out_dir = RUN_ROOT / self.id
        self.result = None
        self.error = None
        self.lines = deque(maxlen=MAX_LOG_LINES)
        self.lock = threading.Lock()

    def add_line(self, line: str):
        with self.lock:
            self.lines.append(line)

    def snapshot(self, include_log: bool = False):
        with self.lock:
            data = {
                "id": self.id,
                "suite": self.suite,
                "status": self.status,
                "started_at": self.started_at,
                "finished_at": self.finished_at,
                "exit_code": self.exit_code,
                "command": self.command,
                "result": self.result,
                "error": self.error,
                "ok": bool(self.result and self.result.get("result") == "PASS" and self.exit_code == 0),
            }
            if include_log:
                data["log_tail"] = list(self.lines)[-160:]
            return data


def normalize_result(suite: str, doc: dict, exit_code: int):
    """Return a small, UI-friendly summary for a finished job."""
    if suite == "full":
        suites = {}
        for site_id, key in FULL_TO_SITE.items():
            entry = doc.get(key) or {}
            suites[site_id] = {
                "result": entry.get("result"),
                "assertions_passed": entry.get("assertions_passed"),
                "assertions_total": entry.get("assertions_total"),
                "duration_ms": entry.get("duration_ms"),
                "ok": bool(entry.get("ok")) or (entry.get("result") == "PASS" and exit_code == 0),
            }
        return {
            "kind": "full",
            "schema": doc.get("schema"),
            "result": doc.get("result"),
            "duration_ms": doc.get("duration_ms"),
            "totals": doc.get("totals"),
            "suites": suites,
        }
    return {
        "kind": "suite",
        "schema": doc.get("schema"),
        "result": doc.get("result"),
        "assertions_passed": doc.get("assertions_passed"),
        "assertions_total": doc.get("assertions_total"),
        "duration_ms": doc.get("duration_ms"),
        "ok": doc.get("result") == "PASS" and exit_code == 0,
    }


def find_result_doc(suite: str, out_dir: Path, lines: list[str]):
    name = "summary.json" if suite == "full" else "demo.json"
    candidate = out_dir / name
    if candidate.is_file():
        return json.loads(candidate.read_text(encoding="utf-8"))
    # --ci prints exactly one JSON line on stdout; accept it as a fallback.
    for line in reversed(lines):
        stripped = line.strip()
        if stripped.startswith("{") and stripped.endswith("}"):
            try:
                return json.loads(stripped)
            except Exception:
                continue
    return None


def run_job(job: Job):
    global CURRENT_JOB, LAST_JOB
    script_name, timeout, extra = SUITES[job.suite]
    out_dir = job.out_dir
    out_dir.mkdir(parents=True, exist_ok=True)
    args = [
        "bash",
        str(ROOT / "scripts" / "demo" / script_name),
        "--ci",
        "--out",
        str(out_dir),
        "--deadline",
        "300",
        "--timeout",
        str(timeout),
        "--pace",
        "0",
        *extra,
    ]
    job.command = shlex.join(args)
    proc = None
    try:
        proc = subprocess.Popen(
            args,
            cwd=str(ROOT),
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            encoding="utf-8",
            errors="replace",
            bufsize=1,
            start_new_session=True,
        )
        job.pid = proc.pid
        assert proc.stdout is not None
        for line in proc.stdout:
            job.add_line(line.rstrip("\r\n"))
        job.exit_code = proc.wait()
        with job.lock:
            lines = list(job.lines)
        try:
            doc = find_result_doc(job.suite, out_dir, lines)
        except Exception as exc:  # malformed JSON
            doc = None
            job.error = f"结果 JSON 解析失败: {exc}"
        if doc is None:
            if job.error is None:
                job.error = f"未找到结果 JSON（exit={job.exit_code}）；请查看 runner trace / {out_dir}"
        else:
            job.result = normalize_result(job.suite, doc, job.exit_code or 0)
            if job.exit_code == 0 and job.result.get("result") == "PASS":
                job.status = "done"
            else:
                job.status = "error"
                if job.error is None:
                    job.error = f"脚本退出码 {job.exit_code}（result={job.result.get('result')}）"
    except Exception as exc:
        job.error = f"启动脚本失败: {exc}"
        if job.exit_code is None:
            job.exit_code = -1
    finally:
        if job.status == "running":
            job.status = "error"
        job.finished_at = time.time()
        if proc is not None and proc.poll() is None:
            try:
                proc.terminate()
            except Exception:
                pass
        with STATE_LOCK:
            if CURRENT_JOB is job:
                CURRENT_JOB = None
            LAST_JOB = job


def start_job(suite: str):
    global CURRENT_JOB, LAST_JOB
    with STATE_LOCK:
        if CURRENT_JOB is not None and CURRENT_JOB.status == "running":
            return None, "已有演示在运行，请等它结束"
        if not RUNNER_AVAILABLE:
            return None, "演示运行需要 WSL2/Linux（当前 Python 不在 Linux/WSL 中）"
        job = Job(suite)
        CURRENT_JOB = job
        LAST_JOB = job
    thread = threading.Thread(target=run_job, args=(job,), daemon=True)
    thread.start()
    return job, None


def state_payload():
    with STATE_LOCK:
        current = CURRENT_JOB
        last = LAST_JOB
    return {
        "server": True,
        "runner_available": RUNNER_AVAILABLE,
        "baseline": load_baseline(),
        "running": current.snapshot() if current is not None else None,
        "last": last.snapshot() if last is not None else None,
    }


def job_payload(job_id: str):
    with STATE_LOCK:
        for job in (CURRENT_JOB, LAST_JOB):
            if job is not None and job.id == job_id:
                return job.snapshot(include_log=True)
    return None


class Handler(SimpleHTTPRequestHandler):
    server_version = "BustubDemoSite/1.0"

    def _send_json(self, code: int, obj):
        body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        path = urlparse(self.path).path
        if path == "/api/state":
            self._send_json(200, state_payload())
            return
        if path.startswith("/api/job/"):
            job_id = path[len("/api/job/"):]
            payload = job_payload(job_id)
            if payload is None:
                self._send_json(404, {"error": "任务不存在（服务重启后旧任务会消失）"})
            else:
                self._send_json(200, payload)
            return
        super().do_GET()

    def do_POST(self):
        path = urlparse(self.path).path
        if path != "/api/run":
            self._send_json(404, {"error": "not found"})
            return
        try:
            length = int(self.headers.get("Content-Length", "0") or "0")
            payload = json.loads(self.rfile.read(length) or b"{}")
        except Exception:
            self._send_json(400, {"error": "invalid JSON"})
            return
        suite = payload.get("suite")
        if suite not in SUITES:
            self._send_json(400, {"error": f"未知演示套件: {suite!r}"})
            return
        job, err = start_job(suite)
        if job is None:
            code = 409 if "已有演示" in (err or "") else 503
            self._send_json(code, {"error": err})
            return
        self._send_json(202, {"job_id": job.id, "suite": suite})

    def log_message(self, fmt, *args):
        # Keep the terminal quiet: the browser polls frequently.
        pass


def _stop_running_job():
    with STATE_LOCK:
        job = CURRENT_JOB
    if job is not None and job.status == "running" and job.pid:
        try:
            os.killpg(job.pid, signal.SIGTERM)
        except Exception:
            pass


def main():
    parser = argparse.ArgumentParser(description="Bustub demo-site local server")
    parser.add_argument("port", nargs="?", type=int, default=int(os.environ.get("PORT", "8080")))
    args = parser.parse_args()

    RUN_ROOT.mkdir(parents=True, exist_ok=True)
    handler = partial(Handler, directory=str(ROOT))
    httpd = ThreadingHTTPServer(("127.0.0.1", args.port), handler)
    print(f"demo-site: http://127.0.0.1:{args.port}/demo-site/", flush=True)
    if not RUNNER_AVAILABLE:
        print("warning: 演示运行 API 需要 WSL2/Linux；当前只提供静态页面与基线数据。", file=sys.stderr, flush=True)
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        print("\nstopping demo-site server...", flush=True)
    finally:
        _stop_running_job()
        httpd.server_close()


if __name__ == "__main__":
    main()
