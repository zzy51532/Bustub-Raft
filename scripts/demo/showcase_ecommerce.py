#!/usr/bin/env python3
"""One-command orchestrator for the six-act e-commerce showcase (Acts 1–6).

Python 3 standard library only.  Runs the six independent showcase scripts in
order, each as its own child process (``sys.executable``):

  1. live    scripts/demo/showcase_ecommerce_live.py        real-time terminal dashboard
  2. scale   scripts/demo/showcase_ecommerce_scale.py       8/32/64-thread ladder + telemetry
  3. fault   scripts/demo/showcase_ecommerce_fault.py       64-thread fault + replay
  4. pitr    scripts/demo/showcase_ecommerce_pitr.py        reconciliation + PITR (160-event prefix)
  5. ingress scripts/demo/showcase_ecommerce_ingress.py     main SQL listener vs --sql-ingress-port A/B
  6. http    scripts/demo/showcase_http_isolation.py        HTTP slow-probe / slow-reader isolation

Modes
  --pace   Interactive presentation: a heading with the exact command and evidence
           location is shown before every act and waits for Enter.  Requires a
           TTY on stdin/stdout.  Children run in their human (non---ci) mode.
           No mode flag defaults to --pace when stdin/stdout are a TTY.
  --ci     Non-interactive: no prompts, children get --ci, child stdout is
           captured to per-act stdout.log and parsed as JSON, progress is echoed
           to stderr, and stdout is exactly one compact JSON line.  Works
           without a TTY.

All requested acts are attempted in order even if an earlier act fails; the
overall run is PASS only if every requested act is PASS.  Ctrl-C/SIGINT
forwards SIGINT to the current child's process group, waits for its cleanup,
marks the remaining acts SKIPPED, and exits 130.

Evidence: <out-root>/all_<YYYYmmdd_HHMMSS>[_n]/ with summary.json, report.md and
per-act directories (stdout.log, stderr.log, parsed.json when JSON was parsed,
act_result.json).  Child acts write their own evidence directories under the
same <out-root>.  Exit code 0 iff all requested acts PASS.

--seed defaults to 20261226.  The pitr act only accepts this verified smoke
ledger seed; asking for pitr with another seed is rejected before anything runs.
This orchestrator only runs the six scripts above; it is not a benchmark.
"""

from __future__ import annotations

import argparse
import importlib.util
import json
import math
import os
import re
import shlex
import shutil
import signal
import subprocess
import sys
import threading
import time
import traceback
from datetime import datetime
from pathlib import Path

sys.dont_write_bytecode = True  # never create scripts/demo/__pycache__

SCRIPT_PATH = Path(__file__).resolve()
ROOT = SCRIPT_PATH.parents[2]
DEMO_DIR = SCRIPT_PATH.parent
SMOKE_PATH = DEMO_DIR / "ecommerce_startup_smoke.py"
DEFAULT_OUT_ROOT = ROOT / "artifacts" / "ecommerce-showcase"

SCHEMA = "ecommerce-showcase-all/1"
DEFAULT_SEED = 20261226
DEFAULT_TIMEOUT = 180.0
PITR_SEED = 20261226
PITR_TIMEOUT = 60.0
RUN_DIR_RE = re.compile(r"^(live|scale|fault|pitr|ingress|http)_\d{8}_\d{6}(?:_\d+)?$")

ACTS = [
    {
        "id": "live",
        "title": "实时看板",
        "script": "showcase_ecommerce_live.py",
        "prefix": "live",
        "reference": "约 15-25 秒",
        "description": "全新真实三节点集群 + 220 事件实时终端看板（--ci 时快速跑完并输出机器可读汇总）与最终 SQL 对账",
        "needs_seed": True,
        "needs_keep": True,
        "needs_timeout": True,
    },
    {
        "id": "scale",
        "title": "并发阶梯",
        "script": "showcase_ecommerce_scale.py",
        "prefix": "scale",
        "reference": "约 26 秒",
        "description": "8/32/64 线程并发阶梯，220 事件/档，写入、读者、服务端指标与数据库逐档对账",
        "needs_seed": True,
        "needs_keep": True,
        "needs_timeout": True,
    },
    {
        "id": "fault",
        "title": "并发故障与退款重放",
        "script": "showcase_ecommerce_fault.py",
        "prefix": "fault",
        "reference": "约 23 秒",
        "description": "64 线程并发（含 20 笔交错退款）中 kill -9 leader，验证重试、同请求重放去重、收敛与对账",
        "needs_seed": True,
        "needs_keep": True,
        "needs_timeout": True,
    },
    {
        "id": "pitr",
        "title": "日终对账与 PITR",
        "script": "showcase_ecommerce_pitr.py",
        "prefix": "pitr",
        "reference": "约 30-80 秒",
        "description": "错误批次注入 → 基于 160 事件前缀按目标 index 恢复 → 恢复节点对账；完整 220 事件恢复的已知行数限制见方案 03",
        "needs_seed": True,
        "needs_keep": True,
        "needs_timeout": False,
    },
    {
        "id": "ingress",
        "title": "128 并发与 SQL 入口对比",
        "script": "showcase_ecommerce_ingress.py",
        "prefix": "ingress",
        "reference": "约 40 秒",
        "description": "64/128 两档，主 SQL 入口 vs 可选 --sql-ingress-port 的事件驱动入口 A/B（单样本观察，非容量结论）",
        "needs_seed": True,
        "needs_keep": True,
        "needs_timeout": True,
    },
    {
        "id": "http",
        "title": "HTTP 监控并发与慢客户端隔离",
        "script": "showcase_http_isolation.py",
        "prefix": "http",
        "reference": "约 42 秒",
        "description": "独立 http-experiment-server harness：slow-probe / slow-reader 两类慢客户端下的 /healthz 隔离（不接 Raft）",
        "needs_seed": False,
        "needs_keep": False,
        "needs_timeout": False,
    },
]
ACTS_BY_ID = {act["id"]: act for act in ACTS}
ACTS_ALIASES = {"reconcile": "pitr"}


def _load_smoke_module():
    spec = importlib.util.spec_from_file_location("ecommerce_startup_smoke", SMOKE_PATH)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"cannot load helper module {SMOKE_PATH}")
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


try:
    s = _load_smoke_module()
except Exception as exc:  # pragma: no cover - only if the helper file is missing/broken
    s = None
    _SMOKE_IMPORT_ERROR = exc


# ── Small utilities ─────────────────────────────────────────────────────────
def now_iso():
    return datetime.now().astimezone().isoformat(timespec="milliseconds")


def fmt_secs(value):
    if isinstance(value, (int, float)) and not isinstance(value, bool):
        return f"{value:.2f}"
    return "n/a"


def emit_ci(text):
    print(text, file=sys.stderr, flush=True)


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
        name = f"all_{stamp}" + (f"_{suffix}" if suffix else "")
        candidate = out_root / name
        try:
            candidate.mkdir(parents=False, exist_ok=False)
            return candidate, stamp
        except FileExistsError:
            suffix += 1


def write_json(path, obj):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(obj, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")


def write_text(path, text):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


def load_json(path):
    try:
        return json.loads(Path(path).read_text(encoding="utf-8"))
    except Exception:
        return None


def discover_run_dirs(out_root):
    try:
        return {
            path.name
            for path in Path(out_root).iterdir()
            if path.is_dir() and RUN_DIR_RE.match(path.name)
        }
    except OSError:
        return set()


def parse_last_json_object(stdout_text):
    """Return (object, line_index) for the last non-empty line that is a JSON object."""
    lines = (stdout_text or "").splitlines()
    for idx in range(len(lines) - 1, -1, -1):
        stripped = lines[idx].strip()
        if not stripped:
            continue
        try:
            obj = json.loads(stripped)
        except Exception:
            continue
        if isinstance(obj, dict):
            return obj, idx
    return None, None


# ── Child command construction ──────────────────────────────────────────────
def build_act_command(act, opts, ci):
    script = DEMO_DIR / act["script"]
    cmd = [sys.executable, str(script)]
    out_root = str(opts["out_root"])
    keep = ["--keep"] if (opts["keep"] and act["needs_keep"]) else []
    ci_flag = ["--ci"] if ci else []
    timeout = opts["timeout"]
    if act["id"] == "live":
        cmd += ["--seed", str(opts["seed"]), "--out-root", out_root, "--timeout", f"{timeout:g}"]
        cmd += keep + ci_flag
    elif act["id"] == "scale":
        cmd += ["--tiers", "8,32,64", "--seed", str(opts["seed"]), "--out-root", out_root, "--timeout", f"{timeout:g}"]
        cmd += keep + ci_flag
    elif act["id"] == "fault":
        cmd += ["--seed", str(opts["seed"]), "--out-root", out_root, "--timeout", f"{timeout:g}"]
        cmd += keep + ci_flag
    elif act["id"] == "pitr":
        # PITR is pinned to the verified smoke ledger seed and to --timeout 60 (documented Act 4 runs).
        cmd += ["--seed", str(PITR_SEED), "--profile", "smoke", "--out-root", out_root, "--timeout", f"{PITR_TIMEOUT:g}"]
        cmd += keep + ci_flag
    elif act["id"] == "ingress":
        cmd += [
            "--tiers", "64,128", "--seed", str(opts["seed"]), "--out-root", out_root,
            "--timeout", f"{timeout:g}", "--op-delay-ms", "10",
        ]
        cmd += keep + ci_flag
    elif act["id"] == "http":
        cmd += ["--out-root", out_root]
        cmd += ci_flag
    else:  # pragma: no cover - defensive
        raise ValueError(f"unknown act {act['id']!r}")
    return cmd


def act_wall_timeout(act_id, workload_timeout):
    """Generous parent-side kill allowance per act (seconds)."""
    t = float(workload_timeout)
    return {
        "live": max(300.0, 2.0 * t + 120.0),
        "scale": max(600.0, 3.0 * t + 120.0),
        "fault": max(600.0, 2.0 * t + 180.0),
        "pitr": 480.0,
        "ingress": max(900.0, 4.0 * t + 120.0),
        "http": 600.0,
    }[act_id]


# ── Child process plumbing ──────────────────────────────────────────────────
class StreamPump(threading.Thread):
    """Copy one child pipe to its raw log file and optionally echo it line by line."""

    def __init__(self, pipe, log_path, echo_stream=None, echo_lock=None):
        super().__init__(daemon=True)
        self.pipe = pipe
        self.log_path = Path(log_path)
        self.echo_stream = echo_stream
        self.echo_lock = echo_lock or threading.Lock()

    def run(self):
        try:
            with open(self.log_path, "wb") as log_file:
                while True:
                    raw = self.pipe.readline()
                    if not raw:
                        break
                    log_file.write(raw)
                    log_file.flush()
                    if self.echo_stream is not None:
                        text = raw.decode("utf-8", errors="replace").rstrip("\r\n")
                        with self.echo_lock:
                            try:
                                print(text, file=self.echo_stream, flush=True)
                            except Exception:
                                pass
        except Exception:
            pass
        finally:
            try:
                self.pipe.close()
            except Exception:
                pass


def signal_group(proc, sig):
    try:
        if os.name == "posix":
            os.killpg(proc.pid, sig)
        else:  # pragma: no cover - the showcase scripts target Linux/WSL2
            proc.send_signal(sig)
    except (ProcessLookupError, PermissionError, OSError):
        pass


def stop_child(proc, sig, grace_seconds):
    if proc.poll() is not None:
        return
    signal_group(proc, sig)
    try:
        proc.wait(timeout=grace_seconds)
        return
    except subprocess.TimeoutExpired:
        pass
    signal_group(proc, signal.SIGKILL)
    try:
        proc.wait(timeout=5.0)
    except subprocess.TimeoutExpired:
        pass


def wait_for_child(proc, deadline):
    """Poll until exit or deadline; returns dict(rc, timed_out)."""
    while True:
        rc = proc.poll()
        if rc is not None:
            return {"rc": rc, "timed_out": False}
        if time.monotonic() >= deadline:
            stop_child(proc, signal.SIGTERM, 8.0)
            return {"rc": proc.poll(), "timed_out": True}
        time.sleep(0.05)


def resolve_child_run_dir(act, parsed, combined_text, out_root, new_dirs):
    """Best-effort identification of the child's own evidence directory."""
    candidates = []
    if isinstance(parsed, dict) and isinstance(parsed.get("run_dir"), str):
        raw = parsed["run_dir"]
        path = Path(raw)
        if not path.is_absolute():
            path = ROOT / raw
        candidates.append(path)
    for match in re.finditer(r"(/[^\s`'\"<>|]+/(?:live|scale|fault|pitr|ingress|http)_\d{8}_\d{6}(?:_\d+)?)", combined_text or ""):
        candidates.append(Path(match.group(1)))
    for match in re.finditer(r"artifacts/ecommerce-showcase/((?:live|scale|fault|pitr|ingress|http)_\d{8}_\d{6}(?:_\d+)?)", combined_text or ""):
        candidates.append(ROOT / "artifacts" / "ecommerce-showcase" / match.group(1))
    for candidate in candidates:
        try:
            resolved = candidate.resolve()
        except OSError:
            continue
        if resolved.is_dir() and RUN_DIR_RE.match(resolved.name):
            return str(resolved)
    prefixed = [name for name in new_dirs if name.startswith(act["prefix"] + "_")]
    if len(prefixed) == 1:
        return str(Path(out_root) / prefixed[0])
    if prefixed:
        newest = max((Path(out_root) / name for name in prefixed), key=lambda p: p.stat().st_mtime)
        return str(newest)
    return None


def explicit_pass(parsed):
    if not isinstance(parsed, dict):
        return None
    for key in ("pass", "passed"):
        if isinstance(parsed.get(key), bool):
            return parsed[key]
    status = parsed.get("status")
    if isinstance(status, str) and status.upper() in ("PASS", "FAIL", "PASSED", "FAILED"):
        return status.upper().startswith("PASS")
    overall = parsed.get("overall")
    if isinstance(overall, dict) and isinstance(overall.get("passed"), bool):
        return overall["passed"]
    return None


def _int_or_none(value):
    return value if isinstance(value, int) and not isinstance(value, bool) else None


def extract_checks(act_id, parsed, child_run_dir):
    """Normalize one act's native checks reporting into {passed, total, detail, source}.

    Source priority is act-specific:
      * live / pitr / http: prefer counters already in parsed stdout JSON; fall back
        to the act's summary JSON when those counters are missing.
      * scale / fault / ingress: prefer the act's summary JSON when it has the
        expected structure; otherwise fall back to parsed stdout JSON.

    Counts come from each child script's own accounting. scale sums per-tier
    counters plus top-level counters when present (the parsed-JSON fallback sums
    tiers only); ingress sums per-run counters plus top-level counters; fault uses
    summary totals (or the parsed final-attempt + top-level counters). aggregate()
    adds these per-act totals across acts without cross-act, cross-tier or
    cross-run de-duplication. Thus the six-act aggregate (785 in the current
    baseline) is an aggregate orchestration-check count, not 785 distinct unit
    tests. If no source yields integer counters, this returns None.
    """
    base = None
    if isinstance(child_run_dir, str):
        base = Path(child_run_dir)
    if act_id == "live":
        if isinstance(parsed, dict):
            passed, total = _int_or_none(parsed.get("checks_passed")), _int_or_none(parsed.get("checks_total"))
            if passed is not None and total is not None:
                return {"passed": passed, "total": total, "detail": f"{passed}/{total} checks", "source": "parsed-json"}
        full = load_json(base / "live_summary.json") if base else None
        if isinstance(full, dict):
            passed, total = _int_or_none(full.get("checks_passed")), _int_or_none(full.get("checks_total"))
            if passed is not None and total is not None:
                return {"passed": passed, "total": total, "detail": f"{passed}/{total} checks", "source": "live_summary.json"}
    elif act_id == "scale":
        full = load_json(base / "scale_summary.json") if base else None
        tiers = (full or {}).get("tiers") if isinstance(full, dict) else None
        if isinstance(tiers, list) and tiers:
            tp = sum(_int_or_none(t.get("checks_passed")) or 0 for t in tiers if isinstance(t, dict))
            tt = sum(_int_or_none(t.get("checks_total")) or 0 for t in tiers if isinstance(t, dict))
            top_p = _int_or_none((full or {}).get("checks_passed")) or 0
            top_t = _int_or_none((full or {}).get("checks_total")) or 0
            ok_tiers = sum(1 for t in tiers if isinstance(t, dict) and t.get("status") == "PASS")
            detail = (
                f"{ok_tiers}/{len(tiers)} tiers PASS ("
                + ", ".join(f"{(t or {}).get('threads')}T {t.get('checks_passed')}/{t.get('checks_total')}" for t in tiers if isinstance(t, dict))
                + f"); top-level {top_p}/{top_t}"
            )
            return {"passed": tp + top_p, "total": tt + top_t, "detail": detail, "source": "scale_summary.json"}
        if isinstance(parsed, dict) and isinstance(parsed.get("tiers"), list) and parsed["tiers"]:
            tp = sum(_int_or_none(t.get("checks_passed")) or 0 for t in parsed["tiers"] if isinstance(t, dict))
            tt = sum(_int_or_none(t.get("checks_total")) or 0 for t in parsed["tiers"] if isinstance(t, dict))
            return {"passed": tp, "total": tt, "detail": f"tiers only: {tp}/{tt} checks", "source": "parsed-json"}
    elif act_id == "fault":
        full = load_json(base / "fault_summary.json") if base else None
        totals = (full or {}).get("totals") if isinstance(full, dict) else None
        if isinstance(totals, dict):
            passed, total = _int_or_none(totals.get("checks_passed")), _int_or_none(totals.get("checks_total"))
            if passed is not None and total is not None:
                detail = (
                    f"{totals.get('attempts')} attempt(s); {passed}/{total} checks "
                    f"(top-level {totals.get('top_checks_passed')}/{totals.get('top_checks_total')})"
                )
                return {"passed": passed, "total": total, "detail": detail, "source": "fault_summary.json"}
        if isinstance(parsed, dict):
            p1 = _int_or_none(parsed.get("checks_passed"))
            t1 = _int_or_none(parsed.get("checks_total"))
            p2 = _int_or_none(parsed.get("top_checks_passed"))
            t2 = _int_or_none(parsed.get("top_checks_total"))
            if None not in (p1, t1, p2, t2):
                return {
                    "passed": p1 + p2,
                    "total": t1 + t2,
                    "detail": f"final attempt {p1}/{t1} + top-level {p2}/{t2}",
                    "source": "parsed-json",
                }
    elif act_id == "pitr":
        if isinstance(parsed, dict):
            passed, total = _int_or_none(parsed.get("checks_passed")), _int_or_none(parsed.get("checks_total"))
            if passed is not None and total is not None:
                return {"passed": passed, "total": total, "detail": f"{passed}/{total} checks", "source": "parsed-json"}
        full = load_json(base / "pitr_summary.json") if base else None
        if isinstance(full, dict):
            passed, total = _int_or_none(full.get("checks_passed")), _int_or_none(full.get("checks_total"))
            if passed is not None and total is not None:
                return {"passed": passed, "total": total, "detail": f"{passed}/{total} checks", "source": "pitr_summary.json"}
    elif act_id == "ingress":
        full = load_json(base / "ingress_summary.json") if base else None
        runs = (full or {}).get("runs") if isinstance(full, dict) else None
        if isinstance(runs, list) and runs:
            rp = sum(_int_or_none(r.get("checks_passed")) or 0 for r in runs if isinstance(r, dict))
            rt = sum(_int_or_none(r.get("checks_total")) or 0 for r in runs if isinstance(r, dict))
            top_p = _int_or_none((full or {}).get("checks_passed")) or 0
            top_t = _int_or_none((full or {}).get("checks_total")) or 0
            ok_runs = sum(1 for r in runs if isinstance(r, dict) and r.get("status") == "PASS")
            detail = (
                f"{ok_runs}/{len(runs)} arm x tier PASS ("
                + ", ".join(
                    f"{(r or {}).get('arm')}@{r.get('tier')} {r.get('checks_passed')}/{r.get('checks_total')}"
                    for r in runs
                    if isinstance(r, dict)
                )
                + f"); top-level {top_p}/{top_t}"
            )
            return {"passed": rp + top_p, "total": rt + top_t, "detail": detail, "source": "ingress_summary.json"}
        if isinstance(parsed, dict) and isinstance(parsed.get("runs"), list) and parsed["runs"]:
            rp = sum(_int_or_none(r.get("checks_passed")) or 0 for r in parsed["runs"] if isinstance(r, dict))
            rt = sum(_int_or_none(r.get("checks_total")) or 0 for r in parsed["runs"] if isinstance(r, dict))
            top_p = _int_or_none(parsed.get("checks_passed")) or 0
            top_t = _int_or_none(parsed.get("checks_total")) or 0
            return {
                "passed": rp + top_p,
                "total": rt + top_t,
                "detail": f"runs {rp}/{rt} + top-level {top_p}/{top_t}",
                "source": "parsed-json",
            }
    elif act_id == "http":
        if isinstance(parsed, dict):
            passed, total = _int_or_none(parsed.get("checks_passed")), _int_or_none(parsed.get("checks_total"))
            if passed is not None and total is not None:
                return {"passed": passed, "total": total, "detail": f"{passed}/{total} checks", "source": "parsed-json"}
        full = load_json(base / "isolation_summary.json") if base else None
        overall = (full or {}).get("overall") if isinstance(full, dict) else None
        if isinstance(overall, dict):
            passed, total = _int_or_none(overall.get("checks_passed")), _int_or_none(overall.get("checks_total"))
            if passed is not None and total is not None:
                return {"passed": passed, "total": total, "detail": f"{passed}/{total} checks", "source": "isolation_summary.json"}
    return None


def act_extra_summary(act_id, parsed):
    """A few short, act-specific facts for the human report (never used for pass/fail)."""
    if not isinstance(parsed, dict):
        return {}
    facts = {}
    if act_id == "live":
        writes = parsed.get("writes") or {}
        db = (parsed.get("database") or {}).get("totals") or {}
        facts = {
            "writes_ok": writes.get("ok"),
            "failed": writes.get("failed"),
            "unknown": writes.get("unknown"),
            "db_count": db.get("count"),
            "db_net_amount": db.get("net_amount"),
        }
    elif act_id == "scale":
        tiers = parsed.get("tiers") or []
        facts = {
            "tiers": ", ".join(
                f"{t.get('tier')}T {t.get('status')} {t.get('checks_passed')}/{t.get('checks_total')} "
                f"(wall {t.get('wall_ms')} ms)"
                for t in tiers
                if isinstance(t, dict)
            )
        }
    elif act_id == "fault":
        fault = parsed.get("fault") or {}
        db = parsed.get("database") or {}
        facts = {
            "fault_injected": fault.get("injected"),
            "old_leader": fault.get("old_leader"),
            "new_leader": fault.get("new_leader"),
            "accepted_at_kill": fault.get("accepted_at_kill"),
            "db_count": db.get("count"),
            "full_rows_match": db.get("full_rows_match"),
        }
    elif act_id == "pitr":
        facts = {
            "plan_row_count": parsed.get("plan_row_count"),
            "restore_event_count": parsed.get("restore_event_count"),
            "snapshot_prefix_events": parsed.get("snapshot_prefix_events"),
            "records_replayed": parsed.get("records_replayed"),
        }
    elif act_id == "ingress":
        runs = parsed.get("runs") or []
        facts = {
            "runs": ", ".join(
                f"{r.get('arm')}@{r.get('tier')} {r.get('status')} wall={r.get('wall_ms')}ms writes_ok={(r.get('writes') or {}).get('ok')}"
                for r in runs
                if isinstance(r, dict)
            )
        }
    elif act_id == "http":
        facts = {
            "slow_probe_passed": (parsed.get("slow_probe") or {}).get("passed"),
            "slow_reader_isolated": (parsed.get("slow_reader") or {}).get("isolated"),
            "checks": f"{parsed.get('checks_passed')}/{parsed.get('checks_total')}",
        }
    return facts


# ── One act ─────────────────────────────────────────────────────────────────
def run_one_act(order, act, opts, run_dir, ci, echo_lock):
    act_dir = run_dir / f"{order:02d}_{act['id']}"
    act_dir.mkdir(parents=True, exist_ok=True)
    stdout_log = act_dir / "stdout.log"
    stderr_log = act_dir / "stderr.log"
    cmd = build_act_command(act, opts, ci)
    before_dirs = discover_run_dirs(opts["out_root"])
    wall_timeout = act_wall_timeout(act["id"], opts["timeout"])
    result = {
        "order": order,
        "id": act["id"],
        "title": act["title"],
        "script": str(DEMO_DIR / act["script"]),
        "command": cmd,
        "command_line": shlex.join(cmd),
        "dir": str(act_dir),
        # --ci captures both streams into per-act logs; --pace inherits the terminal and writes none.
        "stdout_log": str(stdout_log) if ci else None,
        "stderr_log": str(stderr_log) if ci else None,
        "parsed_json": None,
        "parsed_ok": False,
        "exit_code": None,
        "timed_out": False,
        "interrupted": False,
        "duration_ms": None,
        "status": "FAIL",
        "checks": None,
        "evidence_dir": None,
        "explicit_pass": None,
        "warnings": [],
        "errors": [],
        "wall_timeout_seconds": wall_timeout,
        "parsed_facts": {},
    }
    proc = None
    pumps = []
    started_mono = time.monotonic()
    exit_code_hint = 1
    try:
        if ci:
            proc = subprocess.Popen(
                cmd,
                cwd=str(ROOT),
                stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                start_new_session=True,
                close_fds=True,
            )
            stdout_echo, stderr_echo = None, sys.stderr
            stdout_pump = StreamPump(proc.stdout, stdout_log, echo_stream=stdout_echo, echo_lock=echo_lock)
            stderr_pump = StreamPump(proc.stderr, stderr_log, echo_stream=stderr_echo, echo_lock=echo_lock)
            pumps = [stdout_pump, stderr_pump]
            for pump in pumps:
                pump.start()
        else:
            # --pace: children inherit the interactive terminal directly so terminal-aware
            # children (the live dashboard) see a real TTY on stdout. No PIPE capture, no pump
            # threads and no per-act stdout.log/stderr.log in this mode.
            proc = subprocess.Popen(
                cmd,
                cwd=str(ROOT),
                stdin=None,
                stdout=None,
                stderr=None,
                start_new_session=True,
                close_fds=True,
            )
        deadline = time.monotonic() + wall_timeout
        try:
            waited = wait_for_child(proc, deadline)
            result["exit_code"] = waited["rc"]
            result["timed_out"] = bool(waited["timed_out"])
        except KeyboardInterrupt:
            result["interrupted"] = True
            stop_child(proc, signal.SIGINT, 12.0)
            result["exit_code"] = proc.poll()
    except FileNotFoundError as exc:
        result["errors"].append(f"spawn failed: {exc}")
    except Exception as exc:
        result["errors"].append(f"{type(exc).__name__}: {exc}")
    finally:
        if proc is not None:
            try:
                if result["exit_code"] is None:
                    try:
                        result["exit_code"] = proc.wait(timeout=3.0)
                    except subprocess.TimeoutExpired:
                        stop_child(proc, signal.SIGKILL, 3.0)
                        result["exit_code"] = proc.poll()
            except Exception:
                pass
        for pump in pumps:
            pump.join(timeout=15.0)
        result["duration_ms"] = round((time.monotonic() - started_mono) * 1000, 2)
        # In case the process exited before pumps were created / joined, make sure CI logs exist.
        # --pace inherits the terminal instead and intentionally writes no child logs.
        if ci:
            for path in (stdout_log, stderr_log):
                if not path.exists():
                    try:
                        write_text(path, "")
                    except Exception:
                        pass
    # Ensure log handles are fully flushed before reading.
    stdout_text = stdout_log.read_text(encoding="utf-8", errors="replace") if stdout_log.exists() else ""
    stderr_text = stderr_log.read_text(encoding="utf-8", errors="replace") if stderr_log.exists() else ""
    after_dirs = discover_run_dirs(opts["out_root"])
    new_dirs = after_dirs - before_dirs

    parsed = None
    if ci and not result["interrupted"]:
        parsed, parsed_line = parse_last_json_object(stdout_text)
        if parsed is None:
            result["warnings"].append("no JSON object found on child stdout")
        else:
            result["parsed_ok"] = True
            json_path = act_dir / "parsed.json"
            write_json(json_path, parsed)
            result["parsed_json"] = str(json_path)
    elif ci and result["interrupted"]:
        parsed, _ = parse_last_json_object(stdout_text)
        if parsed is not None:
            result["parsed_ok"] = True
            json_path = act_dir / "parsed.json"
            write_json(json_path, parsed)
            result["parsed_json"] = str(json_path)

    combined_text = stdout_text + "\n" + stderr_text
    evidence = resolve_child_run_dir(act, parsed, combined_text, opts["out_root"], new_dirs)
    result["evidence_dir"] = evidence

    if ci:
        result["explicit_pass"] = explicit_pass(parsed)
        if parsed is not None and result["explicit_pass"] is None:
            result["warnings"].append("parsed JSON has no explicit pass/status/overall.passed field")
        result["parsed_facts"] = act_extra_summary(act["id"], parsed)
        result["checks"] = extract_checks(act["id"], parsed, evidence)
        if result["interrupted"]:
            result["status"] = "FAIL"
            result["errors"].append("interrupted by SIGINT")
        elif result["timed_out"]:
            result["status"] = "FAIL"
            result["errors"].append(f"parent wall timeout after {wall_timeout:.0f} s")
        elif result["exit_code"] != 0:
            result["status"] = "FAIL"
            if result["explicit_pass"] is True:
                result["warnings"].append("parsed JSON reported PASS but child exited nonzero")
            result["errors"].append(f"child exit code {result['exit_code']}")
        elif result["explicit_pass"] is False:
            result["status"] = "FAIL"
            result["errors"].append("parsed JSON reported failure")
        else:
            result["status"] = "PASS"
    else:
        # Human mode: no JSON contract.  Prefer the child's JSON if it happens to be present;
        # otherwise exit code is authoritative.
        parsed, _ = parse_last_json_object(stdout_text)
        result["explicit_pass"] = explicit_pass(parsed)
        if parsed is not None:
            result["parsed_ok"] = True
            write_json(act_dir / "parsed.json", parsed)
            result["parsed_json"] = str(act_dir / "parsed.json")
        result["parsed_facts"] = act_extra_summary(act["id"], parsed)
        result["checks"] = extract_checks(act["id"], parsed, evidence)
        if result["interrupted"]:
            result["status"] = "FAIL"
            result["errors"].append("interrupted by SIGINT")
        elif result["timed_out"]:
            result["status"] = "FAIL"
            result["errors"].append(f"parent wall timeout after {wall_timeout:.0f} s")
        elif result["exit_code"] == 0 and result["explicit_pass"] is not False:
            result["status"] = "PASS"
        else:
            result["status"] = "FAIL"
            result["errors"].append(f"child exit code {result['exit_code']}")
    write_json(act_dir / "act_result.json", result)
    return result


# ── Master summaries ────────────────────────────────────────────────────────
def skipped_act_record(order, act):
    return {
        "order": order,
        "id": act["id"],
        "title": act["title"],
        "script": str(DEMO_DIR / act["script"]),
        "command": [],
        "command_line": "",
        "dir": None,
        "stdout_log": None,
        "stderr_log": None,
        "parsed_json": None,
        "parsed_ok": False,
        "exit_code": None,
        "timed_out": False,
        "interrupted": False,
        "duration_ms": None,
        "status": "SKIPPED",
        "checks": None,
        "evidence_dir": None,
        "explicit_pass": None,
        "warnings": [],
        "errors": ["not run (session interrupted before this act)"],
        "wall_timeout_seconds": None,
        "parsed_facts": {},
    }


def aggregate(results, requested_ids):
    totals = {
        "requested": len(requested_ids),
        "ran": sum(1 for r in results if r["status"] != "SKIPPED"),
        "passed": sum(1 for r in results if r["status"] == "PASS"),
        "failed": sum(1 for r in results if r["status"] == "FAIL"),
        "skipped": sum(1 for r in results if r["status"] == "SKIPPED"),
        "checks_passed": 0,
        "checks_total": 0,
    }
    for result in results:
        checks = result.get("checks") or {}
        if isinstance(checks.get("passed"), int):
            totals["checks_passed"] += checks["passed"]
        if isinstance(checks.get("total"), int):
            totals["checks_total"] += checks["total"]
    overall_pass = bool(requested_ids) and all(r["status"] == "PASS" for r in results) and len(results) == len(requested_ids)
    return totals, overall_pass


def compact_summary(summary):
    return {
        "schema": summary.get("schema"),
        "status": summary.get("status"),
        "pass": bool(summary.get("pass")),
        "mode": summary.get("mode"),
        "run_dir": summary.get("run_dir"),
        "run_stamp": summary.get("run_stamp"),
        "started_at": summary.get("started_at"),
        "finished_at": summary.get("finished_at"),
        "duration_ms": summary.get("duration_ms"),
        "acts_requested": summary.get("acts_requested"),
        "totals": summary.get("totals"),
        "failed_acts": [r["id"] for r in summary.get("acts") or [] if r.get("status") != "PASS"],
        "acts": [
            {
                "id": r.get("id"),
                "title": r.get("title"),
                "status": r.get("status"),
                "exit_code": r.get("exit_code"),
                "duration_ms": r.get("duration_ms"),
                "checks_passed": (r.get("checks") or {}).get("passed"),
                "checks_total": (r.get("checks") or {}).get("total"),
                "checks_detail": (r.get("checks") or {}).get("detail"),
                "evidence_dir": r.get("evidence_dir"),
                "parsed_ok": r.get("parsed_ok"),
                "errors": r.get("errors") or [],
            }
            for r in summary.get("acts") or []
        ],
        "interrupted": summary.get("interrupted"),
        "summary_path": summary.get("summary_path"),
        "report_path": summary.get("report_path"),
    }


def build_report(summary):
    lines = []
    add = lines.append
    acts = summary.get("acts") or []
    totals = summary.get("totals") or {}
    mode = summary.get("mode")
    add(f"# 电商展示六幕总编排运行报告（`{summary.get('run_stamp')}`）")
    add("")
    add(f"- **总体结果：{summary.get('status')}** — 请求 {totals.get('requested')} 幕，通过 {totals.get('passed')}，失败 {totals.get('failed')}，跳过 {totals.get('skipped')}；总耗时 {summary.get('duration_ms')} ms。")
    add(f"- **模式：** `{mode}`；运行目录 `{summary.get('run_dir')}`")
    opts = summary.get("options") or {}
    add(f"- **选项：** acts `{','.join(summary.get('acts_requested') or [])}`、seed `{opts.get('seed')}`、timeout `{opts.get('timeout')}` s、keep `{opts.get('keep')}`、out-root `{opts.get('out_root')}`")
    add(f"- **起止时间：** {summary.get('started_at')} → {summary.get('finished_at')}")
    env = summary.get("environment") or {}
    add(f"- **仓库/环境：** branch `{env.get('git_branch')}`、HEAD `{env.get('git_head_short')}`、Python `{env.get('python_version')}`、{env.get('platform')}")
    add("- **说明：** 六个独立脚本依次运行，每个都自行创建并清理自己的三节点集群/临时目录。本编排只负责命令、证据归档与结果汇总；全部 PASS 才 PASS。单机 WSL2 短期演示，不是容量基准。")
    add("")
    add("## 1. 六幕结果总览")
    add("")
    add("| # | 幕 | 状态 | 退出码 | 耗时 (s) | 检查数（规范化） | 子运行证据目录 |")
    add("|---|---|---|---|---|---|---|")
    for r in acts:
        checks = r.get("checks") or {}
        check_txt = (
            f"{checks.get('passed')}/{checks.get('total')}"
            if checks.get("passed") is not None and checks.get("total") is not None
            else "n/a"
        )
        duration = (r.get("duration_ms") or 0) / 1000.0 if r.get("duration_ms") is not None else None
        evidence = r.get("evidence_dir") or "-"
        add(
            f"| {r.get('order')} | {r.get('title')} (`{r.get('id')}`) | {r.get('status')} | {r.get('exit_code')} | "
            f"{fmt_secs(duration)} | {check_txt} | `{evidence}` |"
        )
    add("")
    add(f"- 规范化检查合计（仅统计能解析到检查数的幕）：`{totals.get('checks_passed')}/{totals.get('checks_total')}`；不同脚本的原生检查口径不同，逐项说明见下表。")
    add("")
    add("## 2. 逐幕详情")
    add("")
    for r in acts:
        add(f"### {r.get('order')}. {r.get('title')}（`{r.get('id')}`）— {r.get('status')}")
        add("")
        checks = r.get("checks") or {}
        add(f"- 耗时：{fmt_secs((r.get('duration_ms') or 0) / 1000.0)} s；退出码：`{r.get('exit_code')}`；父进程墙钟上限：`{r.get('wall_timeout_seconds')}` s")
        if checks:
            add(f"- 检查数：**{checks.get('passed')}/{checks.get('total')}** — {checks.get('detail')}（来源 `{checks.get('source')}`）")
        else:
            add("- 检查数：n/a（未解析到结构化检查数）")
        if r.get("evidence_dir"):
            add(f"- 子运行证据目录：`{r.get('evidence_dir')}`")
        add(f"- 命令：`{r.get('command_line')}`")
        if r.get("stdout_log"):
            add(f"- 日志：`{r.get('stdout_log')}`；`{r.get('stderr_log')}`" + (f"；解析 JSON：`{r.get('parsed_json')}`" if r.get("parsed_json") else "；未解析到 JSON"))
        facts = r.get("parsed_facts") or {}
        for key, value in facts.items():
            if value not in (None, ""):
                add(f"- {key}: {value}")
        for warning in r.get("warnings") or []:
            add(f"- 警告：{warning}")
        for error in r.get("errors") or []:
            add(f"- 错误：{error}")
        add("")
    add("## 3. 口径、清理与限制")
    add("")
    add("- `--ci`：父进程不向 stdout 打印任何其他内容，最后输出恰好一行紧凑 JSON；所有子脚本以 `--ci` 运行，子 stdout 原始输出保存在各幕 `stdout.log` 并从最后一条可解析的 JSON 对象提取。若子进程没给出可解析 JSON，仍以退出码 + 证据目录兜底并记录警告。")
    add("- `--pace`：每一幕开始前显示标题、说明、精确命令与证据根目录，按 Enter 运行；子脚本不带 `--ci`，子进程直接继承父终端（stdin/stdout/stderr 不建 PIPE、不落子日志），终端型子脚本（如实时看板）因此检测到 TTY；人类可读输出直接显示在终端。结束或失败后同样汇总。")
    add("- 继续执行策略：除被信号中断外，即使某一幕失败也继续尝试后续各幕，最终状态为 FAIL（退出码 1）。输入 `q` 或会话中断时，未运行幕记为 `SKIPPED`，整体 FAIL（中断退出码 130）。")
    add("- pitr 固定使用已验证的 smoke 账本种子 20261226 与 `--timeout 60`；若请求中包含 pitr 而 `--seed` 不是 20261226，编排在运行前以退出码 2 拒绝。pitr 仅恢复 220 事件计划的前 160 条（BusTub 快照恢复约 186 行上限，完整 220 恢复失败证据与原因见方案 03）。")
    add("- ingress A/B 为单机单样本观察，结论是“两臂功能均正确、本次数值接近”，不构成容量或性能胜负结论（见方案 05）；http 幕使用独立 `http-experiment-server` harness，不接 Raft，只证明 HTTP I/O 层慢客户端隔离（见方案 06）。")
    add("- 各幕证据目录与原始日志/指标均由对应子脚本产生并清理其 `/tmp` 运行目录（`--keep` 时为各幕保留）；本编排目录新增 `summary.json`、`report.md` 与每幕 `act_result.json`；`--ci` 时另有每幕 `stdout.log`、`stderr.log` 与 `parsed.json`（`--pace` 子进程直接继承终端，不写这些子日志）。")
    add("")
    add("## 4. 复现命令")
    add("")
    add("```bash")
    add("# 交互式（终端内）：按 Enter 逐幕播放")
    add("python3 scripts/demo/showcase_ecommerce.py --pace")
    add("")
    add("# 非交互/CI：stdout 仅一行 JSON，进度在 stderr")
    add("python3 scripts/demo/showcase_ecommerce.py --ci")
    add("")
    add("# 只跑部分幕（别名 reconcile -> pitr）")
    add("python3 scripts/demo/showcase_ecommerce.py --ci --acts live,pitr")
    add("```")
    if summary.get("interrupted"):
        add("")
        add("- 本次运行被中断（Ctrl-C/SIGINT），剩余幕未执行。")
    if summary.get("fatal_error"):
        add(f"- 编排异常：`{summary.get('fatal_error')}`")
    return "\n".join(lines) + "\n"


def print_human_summary(summary):
    print("")
    print("=" * 92)
    print(f"E-commerce showcase orchestrator: {summary.get('status')}  ({summary.get('mode')} mode)")
    print(f"run dir: {summary.get('run_dir')}")
    print("-" * 92)
    print(f"{'#':>2}  {'act':<8} {'status':<8} {'exit':>4} {'time(s)':>8}  {'checks':<10} evidence")
    for r in summary.get("acts") or []:
        checks = r.get("checks") or {}
        check_txt = (
            f"{checks.get('passed')}/{checks.get('total')}"
            if checks.get("passed") is not None and checks.get("total") is not None
            else "n/a"
        )
        duration = (r.get("duration_ms") or 0) / 1000.0 if r.get("duration_ms") is not None else None
        print(
            f"{r.get('order'):>2}  {r.get('id'):<8} {r.get('status'):<8} {str(r.get('exit_code')):>4} "
            f"{fmt_secs(duration):>8}  {check_txt:<10} {r.get('evidence_dir') or '-'}"
        )
    totals = summary.get("totals") or {}
    print("-" * 92)
    print(
        f"acts: {totals.get('passed')}/{totals.get('requested')} PASS, {totals.get('failed')} FAIL, {totals.get('skipped')} SKIPPED | "
        f"checks (normalized): {totals.get('checks_passed')}/{totals.get('checks_total')} | total: {fmt_secs((summary.get('duration_ms') or 0) / 1000.0)} s"
    )
    for r in summary.get("acts") or []:
        for error in r.get("errors") or []:
            print(f"  ! {r.get('id')}: {error}")
    for r in summary.get("acts") or []:
        for warning in r.get("warnings") or []:
            print(f"  ~ {r.get('id')}: {warning}")
    print(f"summary: {summary.get('summary_path')}")
    print(f"report : {summary.get('report_path')}")
    if summary.get("interrupted"):
        print("interrupted: remaining acts were skipped")
    if summary.get("fatal_error"):
        print(f"fatal: {summary.get('fatal_error')}")


# ── CLI / main ──────────────────────────────────────────────────────────────
def build_parser():
    parser = argparse.ArgumentParser(
        description=(
            "One-command orchestrator for the six-act e-commerce showcase: live -> scale -> fault -> pitr -> ingress -> http. "
            "Runs each independent script with the current Python and collects per-act logs, parsed JSON and a master report."
        )
    )
    mode_group = parser.add_mutually_exclusive_group()
    mode_group.add_argument(
        "--pace",
        action="store_true",
        help="interactive presentation: heading + Enter before each act, children in human mode (requires a TTY)",
    )
    mode_group.add_argument(
        "--ci",
        action="store_true",
        help="non-interactive: no prompts, children get --ci, stdout is exactly one compact JSON line, progress on stderr",
    )
    parser.add_argument("--acts", default="all", help="all (default) or a comma-separated list from: live,scale,fault,pitr,ingress,http (alias: reconcile=pitr)")
    parser.add_argument("--list", action="store_true", help="print the six acts in canonical order and exit 0 without running anything")
    parser.add_argument("--seed", type=int, default=DEFAULT_SEED, help=f"order model seed passed to the acts that accept one (default: {DEFAULT_SEED})")
    parser.add_argument("--timeout", type=float, default=DEFAULT_TIMEOUT, help=f"workload timeout in seconds passed to live/scale/fault/ingress (default: {DEFAULT_TIMEOUT:g})")
    parser.add_argument("--keep", action="store_true", help="pass --keep to the acts that accept it (keep their /tmp runtime dirs)")
    parser.add_argument("--out-root", default=None, help="evidence root (default <repo>/artifacts/ecommerce-showcase); master dir is all_<timestamp>")
    return parser


def print_act_list():
    print("E-commerce showcase acts (canonical order for --acts all):")
    for idx, act in enumerate(ACTS, start=1):
        script = DEMO_DIR / act["script"]
        exists = "ok" if script.is_file() else "MISSING"
        print(f"  {idx}. {act['id']:<8} {act['title']}  [{act['reference']}]  script={act['script']} ({exists})")
        print(f"       {act['description']}")
    print("aliases: reconcile -> pitr")
    print("")
    print("usage:")
    print("  python3 scripts/demo/showcase_ecommerce.py --list")
    print("  python3 scripts/demo/showcase_ecommerce.py --pace [--acts all|live,scale,...] [--seed N] [--timeout S] [--keep] [--out-root DIR]")
    print("  python3 scripts/demo/showcase_ecommerce.py --ci   [--acts all|live,scale,...] [--seed N] [--timeout S] [--keep] [--out-root DIR]")
    print("")
    print("No mode flag defaults to --pace when stdin/stdout are a TTY; otherwise pass --ci (non-interactive) explicitly.")


def resolve_acts(raw, parser):
    text = (raw or "").strip()
    if not text:
        parser.error("--acts must not be empty; use 'all' or a comma-separated list of live,scale,fault,pitr,ingress,http")
    if text.lower() == "all":
        return [act["id"] for act in ACTS]
    selected = []
    for part in text.split(","):
        name = part.strip().lower()
        if not name:
            continue
        name = ACTS_ALIASES.get(name, name)
        if name == "all":
            parser.error("'all' must be the only value of --acts")
        if name not in ACTS_BY_ID:
            parser.error(
                f"unknown act {part.strip()!r}; valid acts: {', '.join(act['id'] for act in ACTS)} (alias: reconcile=pitr, or 'all')"
            )
        if name not in selected:
            selected.append(name)
    if not selected:
        parser.error("--acts did not name any act")
    return selected


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.list:
        print_act_list()
        return 0
    if s is None:
        print(f"showcase_ecommerce: cannot load helper {SMOKE_PATH}: {_SMOKE_IMPORT_ERROR}", file=sys.stderr)
        return 2
    try:
        if not (args.timeout > 0) or not math.isfinite(args.timeout):
            raise ValueError("--timeout must be a positive finite number of seconds")
    except ValueError as exc:
        parser.error(str(exc))
    requested_ids = resolve_acts(args.acts, parser)
    if "pitr" in requested_ids and args.seed != PITR_SEED:
        parser.error(
            f"--seed {args.seed}: the pitr act is pinned to the verified smoke ledger seed {PITR_SEED}; "
            f"use --seed {PITR_SEED} or exclude pitr from --acts"
        )

    if args.ci:
        mode = "ci"
    elif args.pace:
        if not (sys.stdin.isatty() and sys.stdout.isatty()):
            print(
                "showcase_ecommerce: --pace requires an interactive TTY on stdin and stdout; run it in a terminal "
                "(WSL) or use --ci for non-interactive runs.",
                file=sys.stderr,
            )
            return 2
        mode = "pace"
    else:
        if sys.stdin.isatty() and sys.stdout.isatty():
            mode = "pace"
        else:
            print(
                "showcase_ecommerce: no TTY detected. Use --ci for non-interactive runs (one JSON line on stdout), "
                "or run inside a terminal with --pace for the guided presentation.",
                file=sys.stderr,
            )
            return 2
    ci = mode == "ci"

    # Fail early with a clear message if any requested act's script is missing.
    missing = [act["script"] for act in ACTS if act["id"] in requested_ids and not (DEMO_DIR / act["script"]).is_file()]
    if missing:
        print(f"showcase_ecommerce: missing act script(s): {', '.join(missing)}", file=sys.stderr)
        return 2

    out_root = resolve_out_root(args.out_root)
    try:
        run_dir, run_stamp = make_run_dir(out_root)
    except Exception as exc:
        print(f"showcase_ecommerce: cannot create master run dir under {out_root}: {exc}", file=sys.stderr)
        return 2
    opts = {
        "seed": args.seed,
        "timeout": args.timeout,
        "keep": bool(args.keep),
        "out_root": str(out_root),
        "mode": mode,
    }
    started_at = now_iso()
    started_mono = time.monotonic()
    summary = {
        "schema": SCHEMA,
        "pass": False,
        "status": "FAIL",
        "mode": mode,
        "run_stamp": run_stamp,
        "run_dir": str(run_dir),
        "started_at": started_at,
        "finished_at": None,
        "duration_ms": None,
        "command": [sys.executable, str(SCRIPT_PATH)] + list(sys.argv[1:] if argv is None else argv),
        "acts_requested": list(requested_ids),
        "options": opts,
        "environment": s.collect_environment() if hasattr(s, "collect_environment") else {},
        "acts": [],
        "totals": None,
        "interrupted": False,
        "fatal_error": None,
        "traceback": None,
        "summary_path": str(run_dir / "summary.json"),
        "report_path": str(run_dir / "report.md"),
        "note": (
            "Master orchestrator for the six independent showcase scripts; runs all requested acts sequentially, "
            "continues after failures (except on SIGINT), and is PASS only if every requested act is PASS. "
            "Short single-host functional demonstration, not a capacity benchmark."
        ),
    }
    results = []
    interrupted = False
    total = len(requested_ids)
    echo_lock = threading.Lock()
    old_sigint = old_sigterm = None

    def _raise_interrupt(signum, frame):
        raise KeyboardInterrupt()

    try:
        old_sigint = signal.getsignal(signal.SIGINT)
        old_sigterm = signal.getsignal(signal.SIGTERM)
        signal.signal(signal.SIGINT, _raise_interrupt)
        signal.signal(signal.SIGTERM, _raise_interrupt)
    except (ValueError, OSError):
        old_sigint = old_sigterm = None

    def log(message):
        if ci:
            emit_ci(message)
        else:
            print(message, flush=True)

    try:
        if not ci:
            print("=" * 92)
            print("E-COMMERCE SHOWCASE  -  six-act guided run")
            print(f"acts: {', '.join(requested_ids)} | seed {args.seed} | timeout {args.timeout:g} s | keep {bool(args.keep)}")
            print(f"run dir: {run_dir}")
            print(f"evidence root: {out_root} (each act writes its own <prefix>_<timestamp>/ directory there)")
            print("=" * 92)
        else:
            emit_ci(f"[all] master run dir: {run_dir}")
            emit_ci(
                f"[all] acts: {','.join(requested_ids)} | mode=ci | seed={args.seed} | timeout={args.timeout:g}s | keep={bool(args.keep)} | out-root={out_root}"
            )
        for order, act_id in enumerate(requested_ids, start=1):
            act = ACTS_BY_ID[act_id]
            cmd = build_act_command(act, opts, ci)
            wall = act_wall_timeout(act_id, args.timeout)
            if ci:
                emit_ci(f"[all] [{order}/{total}] {act_id} ({act['title']}) starting | wall limit {wall:.0f}s")
                emit_ci(f"[all] [{order}/{total}] command: {shlex.join(cmd)}")
            else:
                proceed = False
                try:
                    print("")
                    print("=" * 92)
                    print(f"[{order}/{total}] {act['title']}  ({act_id})    参考耗时：{act['reference']}")
                    print(f"  {act['description']}")
                    print(f"  命令：{shlex.join(cmd)}")
                    print(f"  证据根目录：{out_root}  →  {act['prefix']}_<YYYYmmdd_HHMMSS>/ （本幕日志：{run_dir / f'{order:02d}_{act_id}'}）")
                    if order == 1:
                        print("  说明：实时看板会进入全屏终端界面；看板内按 Ctrl-C 可中止（自动停集群并恢复终端），正常跑完约 15-25 秒。")
                    print("  [Enter] 开始本幕    [q 后 Enter] 退出剩余幕    [Ctrl-C] 中断", flush=True)
                    line = sys.stdin.readline()
                    proceed = line != "" and line.strip().lower() not in ("q", "quit", "exit")
                    if line == "":
                        print("  (stdin 已关闭，退出剩余幕)")
                except KeyboardInterrupt:
                    interrupted = True
                    print("\n[all] interrupted at the prompt; remaining acts are skipped", flush=True)
                except EOFError:
                    proceed = False
                if not proceed:
                    if not interrupted:
                        interrupted = True  # user chose to quit: remaining acts are SKIPPED and overall FAIL
                    emit_ci(f"[all] [{order}/{total}] {act_id} skipped (session ended before this act)")
                    log(f"[all] [{order}/{total}] {act_id} SKIPPED")
                    for extra_order, extra_id in enumerate(requested_ids[order - 1 :], start=order):
                        results.append(skipped_act_record(extra_order, ACTS_BY_ID[extra_id]))
                    break
                print(f"[all] [{order}/{total}] {act_id} running ... (wall limit {wall:.0f} s)", flush=True)
            result = run_one_act(order, act, opts, run_dir, ci, echo_lock)
            results.append(result)
            checks = result.get("checks") or {}
            checks_txt = (
                f"{checks.get('passed')}/{checks.get('total')}"
                if checks.get("passed") is not None and checks.get("total") is not None
                else "n/a"
            )
            duration_s = (result.get("duration_ms") or 0) / 1000.0
            if ci:
                emit_ci(
                    f"[all] [{order}/{total}] {act_id}: {result['status']} exit={result.get('exit_code')} duration={duration_s:.2f}s "
                    f"checks={checks_txt} evidence={result.get('evidence_dir') or 'n/a'}"
                )
            else:
                print(
                    f">>> [{order}/{total}] {act_id}: {result['status']} | exit={result.get('exit_code')} | {duration_s:.2f}s | "
                    f"checks {checks_txt} | evidence: {result.get('evidence_dir') or 'n/a'}",
                    flush=True,
                )
            if result.get("interrupted"):
                interrupted = True
                emit_ci(f"[all] interrupted during {act_id}; remaining acts are skipped")
                for extra_order, extra_id in enumerate(requested_ids[order:], start=order + 1):
                    results.append(skipped_act_record(extra_order, ACTS_BY_ID[extra_id]))
                break
    except KeyboardInterrupt:
        interrupted = True
        # The signal arrived outside a child run (e.g. between acts); mark the rest as skipped.
        done = len(results)
        for extra_order, extra_id in enumerate(requested_ids[done:], start=done + 1):
            results.append(skipped_act_record(extra_order, ACTS_BY_ID[extra_id]))
        emit_ci("[all] interrupted; remaining acts are skipped")
    except Exception as exc:
        summary["fatal_error"] = f"{type(exc).__name__}: {exc}"
        summary["traceback"] = traceback.format_exc()
        emit_ci(f"[all] fatal error: {summary['fatal_error']}")
    finally:
        # Any requested act without a result is recorded as skipped.
        while len(results) < len(requested_ids):
            order = len(results) + 1
            results.append(skipped_act_record(order, ACTS_BY_ID[requested_ids[order - 1]]))
        for old_signal, handler in ((signal.SIGINT, old_sigint), (signal.SIGTERM, old_sigterm)):
            if handler is not None:
                try:
                    signal.signal(old_signal, handler)
                except (ValueError, OSError):
                    pass

    totals, overall_pass = aggregate(results, requested_ids)
    overall_pass = bool(overall_pass and summary["fatal_error"] is None and not interrupted)
    finished_mono = time.monotonic()
    summary["acts"] = results
    summary["totals"] = totals
    summary["interrupted"] = bool(interrupted)
    summary["pass"] = bool(overall_pass)
    summary["status"] = "PASS" if overall_pass else "FAIL"
    summary["finished_at"] = now_iso()
    summary["duration_ms"] = round((finished_mono - started_mono) * 1000, 2)
    write_json(run_dir / "summary.json", summary)
    try:
        write_text(run_dir / "report.md", build_report(summary))
    except Exception as exc:
        write_text(run_dir / "report.md", f"# report generation error\n\n{type(exc).__name__}: {exc}\n")

    if ci:
        print(json.dumps(compact_summary(summary), ensure_ascii=True, separators=(",", ":")))
        emit_ci(f"[all] overall: {summary['status']} | summary: {run_dir / 'summary.json'} | report: {run_dir / 'report.md'}")
    else:
        print_human_summary(summary)
    if overall_pass:
        return 0
    if interrupted:
        return 130
    return 1


if __name__ == "__main__":
    sys.exit(main())
