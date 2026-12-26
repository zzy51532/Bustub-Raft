#!/usr/bin/env python3
"""Build the static showcase site data from real e-commerce run evidence.

Reads the primary run summaries from ``artifacts/ecommerce-showcase/`` (and,
optionally, a real PTY recording under ``recording_<timestamp>/``), validates
their PASS/FAIL statuses and a set of required invariants, curates a compact
dataset, then writes:

  demo-site/data/ecommerce-showcase.json   (machine-readable)
  demo-site/data/ecommerce-showcase.js     (``window.ECOMMERCE_SHOWCASE_DATA = ...``)

The JS form lets ``demo-site/ecommerce.html`` work when opened directly via
``file://`` without fetch/CORS.  Only the Python 3 standard library is used.
No evidence file is modified.  Exits non-zero when validation fails.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import sys
from datetime import datetime
from pathlib import Path

sys.dont_write_bytecode = True

SCRIPT_PATH = Path(__file__).resolve()
REPO_ROOT = SCRIPT_PATH.parents[2]
DEFAULT_EVIDENCE_ROOT = REPO_ROOT / "artifacts" / "ecommerce-showcase"
DEFAULT_OUT_DIR = REPO_ROOT / "demo-site" / "data"
SCHEMA = "ecommerce-showcase-site/1"

DEFAULT_RUNS = {
    "master": "all_20261226_130028",
    "live": "live_20261226_130034",
    "scale": "scale_20261226_130043",
    "fault": "fault_20261226_130059",
    "pitr": "pitr_20261226_130115",
    "ingress": "ingress_20261226_130136",
    "http": "http_20261226_130156",
}
DEFAULT_REPEAT_MASTER = "all_20261226_125701"
DEFAULT_EARLIER_INGRESS = "ingress_20261226_123035"
DEFAULT_PITR_FAILURES = ["pitr_20261226_114411", "pitr_20261226_115057"]

ACT_ORDER = ["live", "scale", "fault", "pitr", "ingress", "http"]
ACT_SUMMARY_FILES = {
    "live": "live_summary.json",
    "scale": "scale_summary.json",
    "fault": "fault_summary.json",
    "pitr": "pitr_summary.json",
    "ingress": "ingress_summary.json",
    "http": "isolation_summary.json",
}
ACT_REPORT_FILES = {
    "live": "live_report.md",
    "scale": "scale_report.md",
    "fault": "fault_report.md",
    "pitr": "pitr_report.md",
    "ingress": "ingress_report.md",
    "http": "isolation_report.md",  # not produced by the current HTTP harness; optional
}
DOC_FILES = [
    "00_预检与订单模型.md",
    "01_并发阶梯与服务端指标.md",
    "02_并发故障与退款重放.md",
    "03_日终对账与PITR.md",
    "04_实时看板与演示流程.md",
    "05_128并发与SQL入口对比.md",
    "06_HTTP监控并发与慢客户端隔离.md",
    "07_录屏脚本与讲稿.md",
]
KIND_LABELS = {"1": "普通销售", "2": "秒杀", "3": "预售", "4": "大宗", "5": "退款"}


class DataError(RuntimeError):
    """Raised when evidence is missing, malformed, or contradicts the page claims."""


def need(condition, message):
    if not condition:
        raise DataError(message)


def need_eq(actual, expected, label):
    need(actual == expected, f"{label}: expected {expected!r}, got {actual!r}")


def as_dict(value, label):
    need(isinstance(value, dict), f"{label}: expected object, got {type(value).__name__}")
    return value


def as_list(value, label):
    need(isinstance(value, list), f"{label}: expected array, got {type(value).__name__}")
    return value


def as_int(value, label):
    need(isinstance(value, int) and not isinstance(value, bool), f"{label}: expected integer, got {value!r}")
    return value


def as_num(value, label):
    need(
        isinstance(value, (int, float)) and not isinstance(value, bool),
        f"{label}: expected finite number, got {value!r}",
    )
    return value


def as_str(value, label):
    need(isinstance(value, str), f"{label}: expected string, got {value!r}")
    return value


def pick(obj, key, label, kind="any"):
    need(isinstance(obj, dict) and key in obj, f"{label}: missing required field {key!r}")
    value = obj[key]
    if kind == "int":
        return as_int(value, f"{label}.{key}")
    if kind == "num":
        return as_num(value, f"{label}.{key}")
    if kind == "str":
        return as_str(value, f"{label}.{key}")
    if kind == "list":
        return as_list(value, f"{label}.{key}")
    if kind == "dict":
        return as_dict(value, f"{label}.{key}")
    return value


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def load_json(path, label="evidence"):
    try:
        return json.loads(Path(path).read_text(encoding="utf-8"))
    except FileNotFoundError:
        raise DataError(f"{label} file not found: {path}") from None
    except json.JSONDecodeError as exc:
        raise DataError(f"{label} file is not valid JSON: {path}: {exc}") from None


def rel_path(path, repo_root):
    path = Path(path).resolve()
    try:
        return path.relative_to(repo_root).as_posix()
    except ValueError:
        return path.as_posix()


def resolve_run(value, evidence_root, repo_root):
    """Resolve a run directory name, evidence-relative path, or absolute path."""
    path = Path(value)
    if path.is_absolute():
        return path.resolve()
    evidence_candidate = (evidence_root / path).resolve()
    if evidence_candidate.exists():
        return evidence_candidate
    repo_candidate = (repo_root / path).resolve()
    if repo_candidate.exists():
        return repo_candidate
    return evidence_candidate


def resolve_recording(value, evidence_root, repo_root):
    if value == "none":
        return None
    if value != "auto":
        rec = resolve_run(value, evidence_root, repo_root)
        need(
            (rec / "recording_manifest.json").is_file() and (rec / "frames.json").is_file(),
            f"recording directory lacks recording_manifest.json/frames.json: {rec}",
        )
        return rec
    candidates = []
    for path in evidence_root.glob("recording_*"):
        if path.is_dir() and (path / "recording_manifest.json").is_file() and (path / "frames.json").is_file():
            try:
                manifest = load_json(path / "recording_manifest.json", "recording manifest")
            except DataError:
                continue
            if as_dict(manifest, str(path)).get("validation", {}).get("ok") is True:
                candidates.append((manifest.get("recordedAt") or "", path.name, path))
    if not candidates:
        return None
    candidates.sort(key=lambda item: (item[0], item[1]))
    return candidates[-1][2]


def iso_now():
    return datetime.now().astimezone().isoformat(timespec="seconds")


# ── Section builders ────────────────────────────────────────────────────────
def build_master(master_dir, run_dirs, repo_root, repeat_dir):
    summary_path = master_dir / "summary.json"
    data = load_json(summary_path, "master summary")
    need_eq(data.get("schema"), "ecommerce-showcase-all/1", "master.schema")
    need_eq(data.get("status"), "PASS", "master.status")
    need(data.get("pass") is True, "master.pass must be true")
    need_eq(data.get("mode"), "ci", "master.mode")
    totals = as_dict(pick(data, "totals", "master"), "master.totals")
    for key, expected in (("requested", 6), ("ran", 6), ("passed", 6), ("failed", 0), ("skipped", 0)):
        need_eq(pick(totals, key, "master.totals", "int"), expected, f"master.totals.{key}")
    checks_passed = pick(totals, "checks_passed", "master.totals", "int")
    checks_total = pick(totals, "checks_total", "master.totals", "int")
    need_eq(checks_passed, checks_total, "master checks passed == total")
    need(data.get("interrupted") is False, "master run must not be interrupted")
    need(data.get("fatal_error") in (None, ""), "master.fatal_error must be empty")

    acts_raw = as_list(pick(data, "acts", "master"), "master.acts")
    need_eq(len(acts_raw), 6, "master.acts length")
    acts = []
    seen = set()
    for raw in sorted(acts_raw, key=lambda item: pick(item, "order", "master.acts[]", "int")):
        act_id = pick(raw, "id", "master.acts[]", "str")
        need(act_id in ACT_ORDER, f"master.acts: unknown act id {act_id!r}")
        need(act_id not in seen, f"master.acts: duplicate act id {act_id!r}")
        seen.add(act_id)
        need_eq(pick(raw, "status", f"master.acts[{act_id}]", "str"), "PASS", f"act {act_id}.status")
        need_eq(pick(raw, "exit_code", f"master.acts[{act_id}]", "int"), 0, f"act {act_id}.exit_code")
        need(raw.get("timed_out") is False, f"act {act_id}.timed_out must be false")
        act_checks = as_dict(pick(raw, "checks", f"master.acts[{act_id}]", "dict"), f"act {act_id}.checks")
        passed = pick(act_checks, "passed", f"act {act_id}.checks", "int")
        total = pick(act_checks, "total", f"act {act_id}.checks", "int")
        need_eq(passed, total, f"act {act_id} checks passed == total")
        need(passed > 0, f"act {act_id} has no checks")
        child_dir = run_dirs[act_id]
        embedded_dir = Path(pick(raw, "evidence_dir", f"master.acts[{act_id}]", "str"))
        need_eq(embedded_dir.name, child_dir.name, f"master act {act_id} evidence dir vs supplied run")
        summary_path_child = child_dir / ACT_SUMMARY_FILES[act_id]
        need(summary_path_child.is_file(), f"missing act summary: {summary_path_child}")
        report_path = child_dir / ACT_REPORT_FILES[act_id]
        acts.append(
            {
                "id": act_id,
                "order": pick(raw, "order", f"master.acts[{act_id}]", "int"),
                "title": pick(raw, "title", f"master.acts[{act_id}]", "str"),
                "status": "PASS",
                "checksPassed": passed,
                "checksTotal": total,
                "durationMs": round(as_num(raw.get("duration_ms"), f"act {act_id}.duration_ms"), 2),
                "evidenceRunId": child_dir.name,
                "evidenceRelPath": rel_path(child_dir, repo_root),
                "summaryRelPath": rel_path(summary_path_child, repo_root),
                "reportRelPath": rel_path(report_path, repo_root) if report_path.is_file() else None,
            }
        )
    need_eq([act["id"] for act in acts], ACT_ORDER, "master acts order")

    master_env = data.get("environment") if isinstance(data.get("environment"), dict) else {}
    master_git_head = master_env.get("git_head_short") or (str(master_env.get("git_head") or "")[:7] or None)
    master = {
        "runId": master_dir.name,
        "schema": data["schema"],
        "mode": data["mode"],
        "status": "PASS",
        "gitBranch": master_env.get("git_branch"),
        "gitHeadShort": master_git_head,
        "startedAt": pick(data, "started_at", "master", "str"),
        "finishedAt": pick(data, "finished_at", "master", "str"),
        "durationMs": pick(data, "duration_ms", "master", "num"),
        "passed": totals["passed"],
        "requested": totals["requested"],
        "checksPassed": checks_passed,
        "checksTotal": checks_total,
        "seed": as_int(pick(as_dict(pick(data, "options", "master", "dict"), "master.options"), "seed", "master.options", "int"), "master.options.seed"),
        "timeoutSeconds": pick(as_dict(pick(data, "options", "master", "dict"), "master.options"), "timeout", "master.options", "num"),
        "acts": acts,
        "summaryRelPath": rel_path(summary_path, repo_root),
        "reportRelPath": rel_path(master_dir / "report.md", repo_root) if (master_dir / "report.md").is_file() else None,
    }

    repeat = None
    if repeat_dir is not None:
        repeat_path = repeat_dir / "summary.json"
        if repeat_path.is_file():
            repeat_raw = load_json(repeat_path, "repeat master summary")
            need_eq(repeat_raw.get("schema"), "ecommerce-showcase-all/1", "repeat.schema")
            need_eq(repeat_raw.get("status"), "PASS", "repeat.status")
            need(repeat_raw.get("pass") is True, "repeat.pass must be true")
            rtot = as_dict(pick(repeat_raw, "totals", "repeat", "dict"), "repeat.totals")
            for key, expected in (("passed", 6), ("requested", 6), ("failed", 0)):
                need_eq(pick(rtot, key, "repeat.totals", "int"), expected, f"repeat.totals.{key}")
            need_eq(rtot.get("checks_passed"), rtot.get("checks_total"), "repeat checks")
            repeat = {
                "runId": repeat_dir.name,
                "status": "PASS",
                "checksPassed": rtot["checks_passed"],
                "checksTotal": rtot["checks_total"],
                "durationMs": pick(repeat_raw, "duration_ms", "repeat", "num"),
                "startedAt": pick(repeat_raw, "started_at", "repeat", "str"),
                "finishedAt": pick(repeat_raw, "finished_at", "repeat", "str"),
                "summaryRelPath": rel_path(repeat_path, repo_root),
                "summarySha256": sha256_file(repeat_path),
            }
            master["repeat"] = repeat
    return master


def build_model(live):
    raw = as_dict(pick(live, "model", "live.summary", "dict"), "live.model")
    totals = as_dict(pick(raw, "totals", "live.model", "dict"), "live.model.totals")
    model = {
        "profile": pick(raw, "profile", "live.model", "str"),
        "seed": pick(raw, "seed", "live.model", "int"),
        "rowCount": pick(raw, "row_count", "live.model", "int"),
        "refundCount": pick(raw, "refund_count", "live.model", "int"),
        "planSha256": pick(raw, "plan_sha256", "live.model", "str"),
        "ledgerSha256": pick(raw, "ledger_sha256", "live.model", "str"),
        "totals": {
            "count": pick(totals, "count", "live.model.totals", "int"),
            "grossAmount": pick(totals, "gross_amount", "live.model.totals", "int"),
            "refundAmount": pick(totals, "refund_amount", "live.model.totals", "int"),
            "netAmount": pick(totals, "net_amount", "live.model.totals", "int"),
            "eventIdSum": pick(totals, "event_id_sum", "live.model.totals", "int"),
            "orderIdSum": pick(totals, "order_id_sum", "live.model.totals", "int"),
        },
    }
    need_eq(model["rowCount"], 220, "live.model.row_count")
    need_eq(model["refundCount"], 20, "live.model.refund_count")
    need_eq(model["totals"]["count"], 220, "live.model.totals.count")
    need_eq(model["totals"]["refundAmount"], -28447, "live.model.totals.refund_amount")
    need_eq(model["totals"]["grossAmount"] + model["totals"]["refundAmount"], model["totals"]["netAmount"], "gross + refund == net")
    need_eq(model["totals"]["netAmount"], 1473623, "live.model.totals.net_amount")

    kinds = []
    raw_kinds = as_dict(pick(raw, "by_kind", "live.model", "dict"), "live.model.by_kind")
    for kind in ("1", "2", "3", "4", "5"):
        entry = as_dict(pick(raw_kinds, kind, "live.model.by_kind", "dict"), f"live.model.by_kind[{kind}]")
        kinds.append(
            {
                "id": int(kind),
                "code": pick(entry, "name", f"live.model.by_kind[{kind}]", "str"),
                "label": KIND_LABELS[kind],
                "count": pick(entry, "count", f"live.model.by_kind[{kind}]", "int"),
                "amount": pick(entry, "amount", f"live.model.by_kind[{kind}]", "int"),
            }
        )
    model["byKind"] = kinds
    need_eq(sum(item["count"] for item in kinds), 220, "model byKind count total")
    need_eq(sum(item["amount"] for item in kinds), model["totals"]["netAmount"], "model byKind amount total")
    need_eq(sum(item["count"] for item in kinds if item["amount"] >= 0), 200, "model sales rows")
    need_eq(sum(item["count"] for item in kinds if item["amount"] < 0), 20, "model refund rows")
    need_eq(kinds[4]["count"], 20, "model refund kind count")

    channels = []
    raw_channels = as_dict(pick(raw, "by_channel", "live.model", "dict"), "live.model.by_channel")
    for channel in sorted(raw_channels, key=lambda key: int(key)):
        entry = as_dict(pick(raw_channels, channel, "live.model.by_channel", "dict"), f"live.model.by_channel[{channel}]")
        channels.append(
            {
                "id": int(channel),
                "name": pick(entry, "name", f"live.model.by_channel[{channel}]", "str"),
                "count": pick(entry, "count", f"live.model.by_channel[{channel}]", "int"),
                "amount": pick(entry, "amount", f"live.model.by_channel[{channel}]", "int"),
            }
        )
    model["byChannel"] = channels
    need_eq(sum(item["count"] for item in channels), 220, "model byChannel count total")
    need_eq(sum(item["amount"] for item in channels), model["totals"]["netAmount"], "model byChannel amount total")
    return model


def build_live(live_dir, repo_root):
    summary_path = live_dir / "live_summary.json"
    data = load_json(summary_path, "live summary")
    need_eq(data.get("schema"), "ecommerce-live-showcase/1", "live.schema")
    need_eq(data.get("status"), "PASS", "live.status")
    need(data.get("pass") is True, "live.pass must be true")
    need(data.get("aborted_reason") in (None, ""), "live.aborted_reason must be empty")
    need(data.get("timed_out") is False, "live.timed_out must be false")
    passed = pick(data, "checks_passed", "live", "int")
    total = pick(data, "checks_total", "live", "int")
    need_eq(passed, total, "live checks passed == total")
    need_eq(passed, 61, "live checks count")

    writes = as_dict(pick(data, "writes", "live", "dict"), "live.writes")
    write_total = pick(writes, "total", "live.writes", "int")
    write_ok = pick(writes, "ok", "live.writes", "int")
    write_failed = pick(writes, "failed", "live.writes", "int")
    write_unknown = pick(writes, "unknown", "live.writes", "int")
    need_eq(write_total, 220, "live.writes.total")
    need_eq(write_ok, 220, "live.writes.ok")
    need_eq(write_failed, 0, "live.writes.failed")
    need_eq(write_unknown, 0, "live.writes.unknown")
    need_eq(write_ok + write_failed + write_unknown, write_total, "live writes accounting")

    readers = as_dict(pick(data, "readers", "live", "dict"), "live.readers")
    reader_obs = pick(readers, "observations", "live.readers", "int")
    reader_ok = pick(readers, "ok", "live.readers", "int")
    need_eq(reader_obs, reader_ok, "live.readers observations == ok")
    need_eq(pick(readers, "failed", "live.readers", "int"), 0, "live.readers.failed")
    need(pick(readers, "count_non_decreasing_all", "live.readers") is True, "live readers COUNT must be non-decreasing")
    for key in ("count_min", "count_max", "sum_min", "sum_max"):
        pick(readers, key, "live.readers", "int")
    need_eq(pick(readers, "sum_monotonic_asserted", "live.readers"), False, "live.readers.sum_monotonic_asserted")
    per_reader = []
    for raw in as_list(pick(readers, "per_reader", "live.readers", "list"), "live.readers.per_reader"):
        per_reader.append(
            {
                "client": pick(raw, "client", "live.readers.per_reader[]", "int"),
                "reader": pick(raw, "reader", "live.readers.per_reader[]", "int"),
                "observations": pick(raw, "observations", "live.readers.per_reader[]", "int"),
                "ok": pick(raw, "ok", "live.readers.per_reader[]", "int"),
                "finalCount": pick(raw, "final_count", "live.readers.per_reader[]", "int"),
                "finalSum": pick(raw, "final_sum", "live.readers.per_reader[]", "int"),
                "countMin": pick(raw, "count_min", "live.readers.per_reader[]", "int"),
                "countMax": pick(raw, "count_max", "live.readers.per_reader[]", "int"),
            }
        )
    need(len(per_reader) >= 2, "live.readers.per_reader: expected at least two reader threads")

    database = as_dict(pick(data, "database", "live", "dict"), "live.database")
    need(pick(database, "all_queries_ok", "live.database") is True, "live.database.all_queries_ok")
    full_rows = as_dict(pick(database, "full_rows", "live.database", "dict"), "live.database.full_rows")
    need(pick(full_rows, "ok", "live.database.full_rows") is True, "live.database.full_rows.ok")
    need(pick(full_rows, "matches_plan", "live.database.full_rows") is True, "live.database.full_rows.matches_plan")
    need_eq(pick(full_rows, "returned", "live.database.full_rows", "int"), 220, "live.database.full_rows.returned")
    need_eq(pick(full_rows, "expected", "live.database.full_rows", "int"), 220, "live.database.full_rows.expected")
    db_totals = as_dict(pick(database, "totals", "live.database", "dict"), "live.database.totals")
    expected = {
        "count": 220,
        "netAmount": 1473623,
        "eventIdSum": 24310,
        "orderIdSum": 23104,
        "refundCount": 20,
        "refundAmount": -28447,
    }
    actual = {
        "count": pick(db_totals, "count", "live.database.totals", "int"),
        "netAmount": pick(db_totals, "net_amount", "live.database.totals", "int"),
        "eventIdSum": pick(db_totals, "event_id_sum", "live.database.totals", "int"),
        "orderIdSum": pick(db_totals, "order_id_sum", "live.database.totals", "int"),
        "refundCount": pick(db_totals, "refund_count", "live.database.totals", "int"),
        "refundAmount": pick(db_totals, "refund_amount", "live.database.totals", "int"),
    }
    for key, value in expected.items():
        need_eq(actual[key], value, f"live.database.totals.{key}")

    probe = as_dict(pick(data, "probe", "live", "dict"), "live.probe")
    timeline = as_dict(pick(data, "timeline", "live", "dict"), "live.timeline")
    cluster = as_dict(pick(data, "cluster", "live", "dict"), "live.cluster")
    final_state = as_dict(pick(cluster, "final", "live.cluster", "dict"), "live.cluster.final")
    need(pick(final_state, "ok", "live.cluster.final") is True, "live final cluster state ok")
    nodes = as_list(pick(final_state, "nodes", "live.cluster.final", "list"), "live.cluster.final.nodes")
    for node in nodes:
        need_eq(node.get("http_status"), 200, "live final node http status")
        need_eq(node.get("role"), "LEADER" if node.get("node") == final_state.get("leader_node") else "FOLLOWER", "live final node role")
        need_eq(node.get("commit_index"), 222, "live final node commit")
        need_eq(node.get("last_applied"), 222, "live final node applied")
        need_eq(node.get("apply_lag"), 0, "live final node lag")
    layout = as_dict(pick(data, "layout", "live", "dict"), "live.layout")
    workload = as_dict(pick(data, "workload", "live", "dict"), "live.workload")

    live = {
        "runId": live_dir.name,
        "status": "PASS",
        "checksPassed": passed,
        "checksTotal": total,
        "durationMs": pick(data, "duration_ms", "live", "num"),
        "startedAt": pick(data, "started_at", "live", "str"),
        "finishedAt": pick(data, "finished_at", "live", "str"),
        "workloadWallMs": pick(workload, "wall_ms", "live.workload", "num"),
        "layout": {
            "processes": pick(layout, "processes", "live.layout", "int"),
            "writersPerProcess": pick(layout, "writers_per_process", "live.layout", "int"),
            "readersPerProcess": pick(layout, "readers_per_process", "live.layout", "int"),
            "threads": pick(layout, "threads", "live.layout", "int"),
            "writersTotal": pick(layout, "writers_total", "live.layout", "int"),
            "readersTotal": pick(layout, "readers_total", "live.layout", "int"),
        },
        "writes": {
            "total": write_total,
            "ok": write_ok,
            "failed": write_failed,
            "unknown": write_unknown,
            "retries": pick(writes, "retries", "live.writes", "int"),
            "maxAttempts": pick(writes, "max_attempts", "live.writes", "int"),
        },
        "readers": {
            "observations": reader_obs,
            "ok": reader_ok,
            "failed": 0,
            "liveObservations": pick(readers, "live_observations", "live.readers", "int"),
            "finalObservations": pick(readers, "final_observations", "live.readers", "int"),
            "retries": pick(readers, "retries", "live.readers", "int"),
            "countMin": readers["count_min"],
            "countMax": readers["count_max"],
            "sumMin": readers["sum_min"],
            "sumMax": readers["sum_max"],
            "countNonDecreasing": True,
            "sumMonotonicAsserted": False,
            "perReader": per_reader,
        },
        "database": {
            "queriesTotal": pick(database, "numeric_queries", "live.database", "int"),
            "queriesOk": pick(database, "numeric_queries_ok", "live.database") is True,
            "allQueriesOk": True,
            "fullRowsMatched": True,
            "fullRowsReturned": 220,
            "fullRowsExpected": 220,
            "totals": actual,
        },
        "probe": {
            "attempts": pick(probe, "attempts", "live.probe", "int"),
            "ok": pick(probe, "ok", "live.probe", "int"),
            "failed": pick(probe, "failed", "live.probe", "int"),
            "displayOnly": True,
        },
        "timeline": {"samples": pick(timeline, "samples", "live.timeline", "int")},
        "final": {
            "leaderNode": pick(final_state, "leader_node", "live.cluster.final", "int"),
            "term": pick(final_state, "term", "live.cluster.final", "int"),
            "commit": 222,
            "applied": 222,
            "lag": 0,
            "nodes": [
                {
                    "node": node["node"],
                    "role": node["role"],
                    "commit": node["commit_index"],
                    "applied": node["last_applied"],
                    "lag": node["apply_lag"],
                }
                for node in nodes
            ],
        },
        "summaryRelPath": rel_path(summary_path, repo_root),
        "summarySha256": sha256_file(summary_path),
    }
    return live, data


def build_scale(scale_dir, repo_root):
    summary_path = scale_dir / "scale_summary.json"
    data = load_json(summary_path, "scale summary")
    need_eq(data.get("schema"), "ecommerce-scale-showcase/1", "scale.schema")
    need_eq(data.get("status", "PASS" if data.get("pass") else "FAIL"), "PASS", "scale.status")
    need(data.get("pass") is True, "scale.pass must be true")
    top_checks = as_list(pick(data, "checks", "scale", "list"), "scale.checks")
    need(all(item.get("ok") is True for item in top_checks), "scale top-level checks must all pass")
    top_checks_passed = pick(data, "checks_passed", "scale", "int")
    top_checks_total = pick(data, "checks_total", "scale", "int")
    need_eq(top_checks_passed, top_checks_total, "scale top-level checks passed == total")
    need_eq(top_checks_passed, len(top_checks), "scale top-level checks_passed vs checks array")
    tiers_raw = as_list(pick(data, "tiers", "scale", "list"), "scale.tiers")
    need_eq(len(tiers_raw), 3, "scale.tiers length")
    tiers = []
    tier_total_checks = 0
    for raw in tiers_raw:
        label = pick(raw, "label", "scale.tiers[]", "str")
        need_eq(pick(raw, "status", "scale.tiers[]", "str"), "PASS", f"scale.{label}.status")
        tier_checks = pick(raw, "checks_passed", f"scale.{label}", "int")
        need_eq(tier_checks, pick(raw, "checks_total", f"scale.{label}", "int"), f"scale.{label} checks")
        need_eq(tier_checks, 58, f"scale.{label} checks count")
        tier_total_checks += tier_checks
        workload = as_dict(pick(raw, "workload", f"scale.{label}", "dict"), f"scale.{label}.workload")
        writes = as_dict(pick(raw, "writes", f"scale.{label}", "dict"), f"scale.{label}.writes")
        readers = as_dict(pick(raw, "readers", f"scale.{label}", "dict"), f"scale.{label}.readers")
        database = as_dict(pick(raw, "database", f"scale.{label}", "dict"), f"scale.{label}.database")
        telemetry = as_dict(pick(raw, "telemetry", f"scale.{label}", "dict"), f"scale.{label}.telemetry")
        convergence = as_dict(pick(telemetry, "convergence", f"scale.{label}.telemetry", "dict"), f"scale.{label}.convergence")
        latency = as_dict(pick(writes, "latency_ms", f"scale.{label}.writes", "dict"), f"scale.{label}.writes.latency_ms")
        need_eq(pick(workload, "op_delay_ms", f"scale.{label}.workload", "int"), 10, f"scale.{label} op delay")
        need_eq(pick(writes, "total", f"scale.{label}.writes", "int"), 220, f"scale.{label} writes total")
        need_eq(pick(writes, "ok", f"scale.{label}.writes", "int"), 220, f"scale.{label} writes ok")
        need_eq(pick(writes, "failed", f"scale.{label}.writes", "int"), 0, f"scale.{label} writes failed")
        need_eq(pick(writes, "unknown", f"scale.{label}.writes", "int"), 0, f"scale.{label} writes unknown")
        need_eq(pick(readers, "observations", f"scale.{label}.readers", "int"), pick(readers, "ok", f"scale.{label}.readers", "int"), f"scale.{label} readers ok")
        need_eq(pick(readers, "failed", f"scale.{label}.readers", "int"), 0, f"scale.{label} readers failed")
        need(pick(readers, "count_non_decreasing_all", f"scale.{label}.readers") is True, f"scale.{label} readers count non-decreasing")
        need(pick(database, "all_queries_ok", f"scale.{label}.database") is True, f"scale.{label} database queries")
        need_eq(pick(convergence, "common_commit", f"scale.{label}.convergence", "int"), 222, f"scale.{label} common commit")
        need_eq(pick(convergence, "common_applied", f"scale.{label}.convergence", "int"), 222, f"scale.{label} common applied")
        need(pick(convergence, "apply_lag_zero_all_nodes", f"scale.{label}.convergence") is True, f"scale.{label} lag zero")
        need_eq(pick(latency, "sample_count", f"scale.{label}.writes.latency_ms", "int"), 220, f"scale.{label} latency sample count")
        tiers.append(
            {
                "label": label,
                "threads": pick(raw, "threads", f"scale.{label}", "int"),
                "processes": pick(raw, "processes", f"scale.{label}", "int"),
                "writersPerProcess": pick(raw, "writers_per_process", f"scale.{label}", "int"),
                "readersPerProcess": pick(raw, "readers_per_process", f"scale.{label}", "int"),
                "status": "PASS",
                "checksPassed": tier_checks,
                "checksTotal": tier_checks,
                "durationMs": pick(raw, "duration_ms", f"scale.{label}", "num"),
                "wallMs": pick(workload, "wall_ms", f"scale.{label}.workload", "num"),
                "throughputEventsPerSec": pick(workload, "throughput_events_per_s", f"scale.{label}.workload", "num"),
                "opDelayMs": 10,
                "writes": {
                    "total": 220,
                    "ok": 220,
                    "failed": 0,
                    "unknown": 0,
                    "retries": pick(writes, "retries", f"scale.{label}.writes", "int"),
                    "maxAttempts": pick(writes, "max_attempts", f"scale.{label}.writes", "int"),
                },
                "readers": {
                    "observations": pick(readers, "observations", f"scale.{label}.readers", "int"),
                    "ok": pick(readers, "ok", f"scale.{label}.readers", "int"),
                    "failed": 0,
                    "expectedThreads": pick(readers, "expected_reader_threads", f"scale.{label}.readers", "int"),
                    "actualThreads": pick(readers, "actual_reader_threads", f"scale.{label}.readers", "int"),
                    "countNonDecreasing": True,
                },
                "latencyMs": {
                    "p50": pick(latency, "p50_ms", f"scale.{label}.latency", "num"),
                    "p95": pick(latency, "p95_ms", f"scale.{label}.latency", "num"),
                    "p99": pick(latency, "p99_ms", f"scale.{label}.latency", "num"),
                    "min": pick(latency, "min_ms", f"scale.{label}.latency", "num"),
                    "max": pick(latency, "max_ms", f"scale.{label}.latency", "num"),
                    "mean": pick(latency, "mean_ms", f"scale.{label}.latency", "num"),
                    "sampleCount": 220,
                    "method": "nearest-rank",
                },
                "convergence": {"commit": 222, "applied": 222, "lag": 0},
                "databaseAllQueriesOk": True,
            }
        )
    need_eq([t["threads"] for t in tiers], [8, 32, 64], "scale tiers must be 8/32/64")
    need_eq(sum(t["checksTotal"] for t in tiers), 174, "scale tier checks total")
    # scale_summary.json stores top-level (4) checks in checks_passed/checks_total; the
    # master's normalized 178 = 3 tiers x 58 + 4 top-level checks.
    checks_passed = sum(t["checksPassed"] for t in tiers) + top_checks_passed
    checks_total = sum(t["checksTotal"] for t in tiers) + top_checks_total
    need_eq(checks_passed, checks_total, "scale normalized checks passed == total")
    need_eq(checks_passed, 178, "scale normalized checks count")
    scale = {
        "runId": scale_dir.name,
        "status": "PASS",
        "checksPassed": checks_passed,
        "checksTotal": checks_total,
        "durationMs": pick(data, "duration_ms", "scale", "num"),
        "startedAt": pick(data, "started_at", "scale", "str"),
        "finishedAt": pick(data, "finished_at", "scale", "str"),
        "topChecksPassed": top_checks_passed,
        "topChecksTotal": top_checks_total,
        "tiers": tiers,
        "summaryRelPath": rel_path(summary_path, repo_root),
        "summarySha256": sha256_file(summary_path),
    }
    return scale


def build_fault(fault_dir, repo_root):
    summary_path = fault_dir / "fault_summary.json"
    data = load_json(summary_path, "fault summary")
    need_eq(data.get("schema"), "ecommerce-fault-showcase/1", "fault.schema")
    need_eq(data.get("status"), "PASS", "fault.status")
    totals = as_dict(pick(data, "totals", "fault", "dict"), "fault.totals")
    passed = pick(totals, "checks_passed", "fault.totals", "int")
    total = pick(totals, "checks_total", "fault.totals", "int")
    need_eq(passed, total, "fault checks passed == total")
    need_eq(passed, 60, "fault checks count")
    need_eq(pick(totals, "top_checks_passed", "fault.totals", "int"), pick(totals, "top_checks_total", "fault.totals", "int"), "fault top checks")
    attempts = as_list(pick(data, "attempts", "fault", "list"), "fault.attempts")
    need(len(attempts) >= 1, "fault.attempts is empty")
    attempt = as_dict(attempts[-1], "fault.attempts[-1]")
    need_eq(pick(attempt, "status", "fault attempt", "str"), "PASS", "fault attempt status")
    attempt_checks = pick(attempt, "checks_passed", "fault attempt", "int")
    attempt_total = pick(attempt, "checks_total", "fault attempt", "int")
    need_eq(attempt_checks, attempt_total, "fault attempt checks")
    need_eq(attempt_checks, 56, "fault attempt checks count")
    need_eq(attempt_checks + len(pick(data, "top_checks", "fault", "list")), passed, "fault normalized checks total")

    fault = as_dict(pick(attempt, "fault", "fault attempt", "dict"), "fault.attempt.fault")
    need(pick(fault, "injected", "fault.fault") is True, "fault must be injected")
    need(pick(fault, "sigkill_confirmed", "fault.fault") is True, "SIGKILL must be confirmed")
    old_leader = pick(fault, "old_leader", "fault.fault", "int")
    old_term = pick(fault, "old_leader_term_before", "fault.fault", "int")
    kill_offset_ms = pick(fault, "kill_offset_ms", "fault.fault", "num")
    accepted_at_kill = pick(fault, "accepted_at_kill", "fault.fault", "int")
    trigger = pick(fault, "trigger_accepted_writes", "fault.fault", "int")
    need_eq(pick(fault, "kill_signal", "fault.fault", "str"), "SIGKILL (kill -9)", "fault kill_signal")

    election = as_dict(pick(attempt, "election", "fault attempt", "dict"), "fault.attempt.election")
    new_leader = pick(election, "new_leader", "fault.election", "int")
    new_term = pick(election, "new_term", "fault.election", "int")
    detected_ms = pick(election, "detected_offset_from_kill_ms", "fault.election", "num")
    need(pick(election, "detected", "fault.election") is True, "fault new leader election must be detected")
    need(new_leader != old_leader, "fault new leader must differ from old leader")
    need(new_term > old_term, "fault new term must exceed old term")

    writes = as_dict(pick(attempt, "writes", "fault attempt", "dict"), "fault.attempt.writes")
    need_eq(pick(writes, "plan_rows", "fault.writes", "int"), 220, "fault writes plan rows")
    need_eq(pick(writes, "history_records", "fault.writes", "int"), 220, "fault writes history records")
    write_ok = pick(writes, "ok", "fault.writes", "int")
    need_eq(write_ok, 220, "fault writes ok")
    need_eq(pick(writes, "failed", "fault.writes", "int"), 0, "fault writes failed")
    need_eq(pick(writes, "unknown", "fault.writes", "int"), 0, "fault writes unknown")
    need_eq(pick(writes, "history_records", "fault.writes", "int"), 220, "fault history records")
    need(pick(writes, "all_processes_accounted", "fault.writes") is True, "fault processes accounted")
    terms = as_dict(pick(writes, "terms_of_ok_writes", "fault.writes", "dict"), "fault.writes.terms_of_ok_writes")
    need_eq(sum(int(v) for v in terms.values()), 220, "fault terms ok writes total")

    replay = as_dict(pick(attempt, "replay", "fault attempt", "dict"), "fault.attempt.replay")
    replay_requested = pick(replay, "requested", "fault.replay", "int")
    need_eq(pick(replay, "successes", "fault.replay", "int"), replay_requested, "fault replay successes == requested")
    need_eq(replay_requested, 160, "fault replay requested")
    need_eq(pick(replay, "unique_request_ids", "fault.replay", "int"), 160, "fault replay unique request ids")
    need(pick(replay, "request_ids_in_plan", "fault.replay") is True, "fault replay ids in plan")
    need(pick(replay, "db_unchanged", "fault.replay") is True, "fault replay db_unchanged must be true")

    readers = as_dict(pick(attempt, "readers", "fault attempt", "dict"), "fault.attempt.readers")
    reader_obs = pick(readers, "observations", "fault.readers", "int")
    reader_ok = pick(readers, "ok", "fault.readers", "int")
    need_eq(reader_obs, reader_ok, "fault readers observations == ok")
    need_eq(pick(readers, "failed", "fault.readers", "int"), 0, "fault readers failed")
    need(pick(readers, "count_monotonic_ok", "fault.readers") is True, "fault readers count monotonic")
    reader_processes = as_list(pick(readers, "per_process", "fault.readers", "list"), "fault.readers.per_process")
    reader_threads = sum(pick(item, "observations", "fault.readers.per_process[]", "int") > 0 for item in reader_processes)
    need(reader_threads > 0, "fault.readers.per_process: no process has reader observations")

    database = as_dict(pick(attempt, "database", "fault attempt", "dict"), "fault.attempt.database")
    need(pick(database, "all_queries_ok", "fault.database") is True, "fault database all queries ok")
    need(pick(database, "numeric_queries_ok", "fault.database") is True, "fault numeric queries ok")
    full_rows = as_dict(pick(database, "full_rows", "fault.database", "dict"), "fault.database.full_rows")
    need(pick(full_rows, "matches_plan", "fault.database.full_rows") is True, "fault full rows match plan")
    need_eq(pick(full_rows, "returned", "fault.database.full_rows", "int"), 220, "fault full rows returned")
    need_eq(pick(full_rows, "expected", "fault.database.full_rows", "int"), 220, "fault full rows expected")
    db_totals = as_dict(pick(database, "totals", "fault.database", "dict"), "fault.database.totals")
    db_view = {
        "count": pick(db_totals, "count", "fault.database.totals", "int"),
        "netAmount": pick(db_totals, "net_amount", "fault.database.totals", "int"),
        "eventIdSum": pick(db_totals, "event_id_sum", "fault.database.totals", "int"),
        "orderIdSum": pick(db_totals, "order_id_sum", "fault.database.totals", "int"),
    }
    for key, expected in (("count", 220), ("netAmount", 1473623), ("eventIdSum", 24310), ("orderIdSum", 23104)):
        need_eq(db_view[key], expected, f"fault.database.totals.{key}")

    convergence = as_dict(pick(attempt, "convergence", "fault attempt", "dict"), "fault.attempt.convergence")
    need(pick(convergence, "ok", "fault.convergence") is True, "fault convergence ok")
    need_eq(pick(convergence, "leader", "fault.convergence", "int"), new_leader, "fault convergence leader")
    need_eq(pick(convergence, "term", "fault.convergence", "int"), new_term, "fault convergence term")
    commit = pick(convergence, "common_commit_index", "fault.convergence", "int")
    applied = pick(convergence, "common_applied_index", "fault.convergence", "int")
    need_eq(commit, applied, "fault convergence commit == applied")
    for node in as_list(pick(convergence, "nodes", "fault.convergence", "list"), "fault.convergence.nodes"):
        need_eq(node.get("commit_index"), commit, "fault final node commit")
        need_eq(node.get("last_applied"), applied, "fault final node applied")
        need_eq(node.get("apply_lag"), 0, "fault final node lag")
        expected_role = "LEADER" if node.get("node") == new_leader else "FOLLOWER"
        need_eq(node.get("role"), expected_role, "fault final node role")
    log_accounting = as_dict(pick(convergence, "log_accounting", "fault.convergence", "dict"), "fault.convergence.log_accounting")
    accounting = {
        "baselineAfterDdl": pick(log_accounting, "baseline_commit_after_ddl", "fault.log_accounting", "int"),
        "logicalEvents": pick(log_accounting, "logical_events", "fault.log_accounting", "int"),
        "noopEntries": pick(log_accounting, "post_fault_leader_noop_entries", "fault.log_accounting", "int"),
        "commitWithoutDuplicates": pick(log_accounting, "commit_without_duplicate_proposals", "fault.log_accounting", "int"),
        "replayRequests": pick(log_accounting, "replay_requests", "fault.log_accounting", "int"),
        "extraEntries": pick(log_accounting, "extra_log_entries_beyond_one_copy_each", "fault.log_accounting", "int"),
        "finalCommit": pick(log_accounting, "final_common_commit", "fault.log_accounting", "int"),
    }
    need_eq(accounting["baselineAfterDdl"] + accounting["logicalEvents"] + accounting["noopEntries"], accounting["commitWithoutDuplicates"], "fault log accounting base")
    need_eq(accounting["finalCommit"], commit, "fault log accounting final commit")
    need_eq(accounting["commitWithoutDuplicates"] + accounting["extraEntries"], commit, "fault log accounting extra")
    need(accounting["extraEntries"] >= accounting["replayRequests"], "fault log accounting replay entries")

    restart = as_dict(pick(attempt, "restart", "fault attempt", "dict"), "fault.attempt.restart")
    need(pick(restart, "converged", "fault.restart") is True, "fault old leader restart must converge")
    need_eq(pick(convergence, "old_leader_role_after_restart", "fault.convergence", "str"), "FOLLOWER", "fault old leader role after restart")
    timings = as_dict(pick(attempt, "timings", "fault attempt", "dict"), "fault.attempt.timings")
    attempt_config = as_dict(pick(attempt, "config", "fault attempt", "dict"), "fault.attempt.config")
    fault_processes = pick(attempt_config, "processes", "fault.attempt.config", "int")
    fault_writers = pick(attempt_config, "writers", "fault.attempt.config", "int")
    fault_readers = pick(attempt_config, "readers", "fault.attempt.config", "int")
    fault_threads = pick(attempt_config, "threads_total", "fault.attempt.config", "int")
    need_eq(fault_processes * (fault_writers + fault_readers), fault_threads, "fault attempt threads accounting")
    retried_ops = []
    for item in as_list(pick(writes, "retried_ops", "fault.writes", "list"), "fault.writes.retried_ops"):
        retried_ops.append(
            {
                "client": pick(item, "client", "fault.writes.retried_ops[]", "int"),
                "requestId": pick(item, "request_id", "fault.writes.retried_ops[]", "int"),
                "attempts": pick(item, "attempts", "fault.writes.retried_ops[]", "int"),
                "status": pick(item, "status", "fault.writes.retried_ops[]", "str"),
                "node": pick(item, "node", "fault.writes.retried_ops[]", "int"),
                "term": pick(item, "term", "fault.writes.retried_ops[]", "int"),
                "durationMs": pick(item, "duration_ms", "fault.writes.retried_ops[]", "num"),
            }
        )

    fault_data = {
        "runId": fault_dir.name,
        "status": "PASS",
        "checksPassed": passed,
        "checksTotal": total,
        "attemptChecksPassed": attempt_checks,
        "attemptChecksTotal": attempt_total,
        "topChecksPassed": pick(totals, "top_checks_passed", "fault.totals", "int"),
        "topChecksTotal": pick(totals, "top_checks_total", "fault.totals", "int"),
        "attempts": pick(totals, "attempts", "fault.totals", "int"),
        "durationMs": pick(data, "duration_ms", "fault", "num"),
        "startedAt": pick(data, "started_at", "fault", "str"),
        "finishedAt": pick(data, "finished_at", "fault", "str"),
        "attemptDurationMs": pick(attempt, "duration_ms", "fault attempt", "num"),
        "workloadWallMs": pick(as_dict(pick(attempt, "workload", "fault attempt", "dict"), "fault.attempt.workload"), "wall_ms", "fault.workload", "num"),
        "layout": {
            "processes": fault_processes,
            "writersPerProcess": fault_writers,
            "readersPerProcess": fault_readers,
            "threadsTotal": fault_threads,
            "opDelayMs": pick(attempt_config, "op_delay_ms", "fault.attempt.config", "int"),
            "sqlReplayPerProcess": pick(attempt_config, "sql_replay", "fault.attempt.config", "int"),
        },
        "fault": {
            "triggerAcceptedWrites": trigger,
            "totalEvents": pick(fault, "total_events", "fault.fault", "int"),
            "acceptedAtKill": accepted_at_kill,
            "oldLeader": old_leader,
            "oldLeaderTermBefore": old_term,
            "killOffsetMs": kill_offset_ms,
            "killSignal": "SIGKILL (kill -9)",
            "killAt": pick(fault, "kill_at", "fault.fault", "str"),
        },
        "election": {
            "newLeader": new_leader,
            "newTerm": new_term,
            "detectedAfterKillMs": detected_ms,
            "probes": pick(election, "probes", "fault.election", "int"),
            "detected": True,
        },
        "writes": {
            "planRows": 220,
            "historyRecords": 220,
            "total": 220,
            "ok": 220,
            "failed": 0,
            "unknown": 0,
            "retries": pick(writes, "retries", "fault.writes", "int"),
            "opsWithRetries": pick(writes, "ops_with_retries", "fault.writes", "int"),
            "maxAttempts": pick(writes, "max_attempts", "fault.writes", "int"),
            "termsOfOkWrites": {str(k): int(v) for k, v in terms.items()},
            "retriedOps": retried_ops,
        },
        "replay": {
            "perProcess": pick(replay, "requested_per_process", "fault.replay", "int"),
            "processes": pick(replay, "processes", "fault.replay", "int"),
            "requested": replay_requested,
            "successes": replay_requested,
            "uniqueRequestIds": 160,
            "requestIdsInPlan": True,
            "dbUnchanged": True,
        },
        "readers": {
            "observations": reader_obs,
            "ok": reader_ok,
            "failed": 0,
            "liveOk": pick(readers, "live_ok", "fault.readers", "int"),
            "finalOk": pick(readers, "final_ok", "fault.readers", "int"),
            "retries": pick(readers, "retries", "fault.readers", "int"),
            "maxAttempts": pick(readers, "max_attempts", "fault.readers", "int"),
            "readerProcessesWithObservations": reader_threads,
            "countNonDecreasing": True,
            "countMin": pick(readers, "count_min", "fault.readers", "int"),
            "countMax": pick(readers, "count_max", "fault.readers", "int"),
            "sumMin": pick(readers, "sum_min", "fault.readers", "int"),
            "sumMax": pick(readers, "sum_max", "fault.readers", "int"),
            "sumMonotonicAsserted": False,
        },
        "database": {
            "allQueriesOk": True,
            "numericQueries": pick(database, "numeric_queries", "fault.database", "int"),
            "numericQueriesOk": True,
            "fullRowsMatched": True,
            "fullRowsReturned": 220,
            "fullRowsExpected": 220,
            "totals": db_view,
        },
        "convergence": {
            "ok": True,
            "leader": new_leader,
            "term": new_term,
            "commit": commit,
            "applied": applied,
            "lag": 0,
            "oldLeaderRoleAfterRestart": "FOLLOWER",
            "nodes": [
                {
                    "node": node["node"],
                    "role": node["role"],
                    "commit": node["commit_index"],
                    "applied": node["last_applied"],
                    "lag": node["apply_lag"],
                }
                for node in convergence["nodes"]
            ],
        },
        "logAccounting": accounting,
        "restart": {
            "converged": True,
            "convergedMs": pick(timings, "old_leader_restart_to_converged_ms", "fault.timings", "num"),
            "offsetFromClientsExitMs": pick(timings, "restart_offset_from_clients_exit_ms", "fault.timings", "num"),
            "role": "FOLLOWER",
        },
        "timings": {
            "killToConvergedMs": pick(timings, "kill_to_converged_ms", "fault.timings", "num"),
            "launchToLastExitMs": pick(timings, "launch_to_last_exit_ms", "fault.timings", "num"),
        },
        "summaryRelPath": rel_path(summary_path, repo_root),
        "summarySha256": sha256_file(summary_path),
    }
    return fault_data


def _phase_values(block, label):
    expected = as_dict(pick(block, "expected", label, "dict"), f"{label}.expected")
    observed = as_dict(pick(block, "observed", label, "dict"), f"{label}.observed")
    count = pick(observed, "count", f"{label}.observed", "int")
    net = pick(observed, "net_amount", f"{label}.observed", "int")
    need_eq(count, pick(expected, "count", f"{label}.expected", "int"), f"{label} observed/expected count")
    need_eq(net, pick(expected, "net_amount", f"{label}.expected", "int"), f"{label} observed/expected net")
    passed = pick(block, "queries_passed", label, "int")
    total = pick(block, "queries_total", label, "int")
    need_eq(passed, total, f"{label} queries passed == total")
    need(pick(block, "queries_all_ok", label) is True, f"{label} queries must all be ok")
    need(pick(block, "rows_match", label) is True, f"{label} rows must match")
    return {
        "count": count,
        "netAmount": net,
        "refundCount": pick(observed, "refund_count", f"{label}.observed", "int"),
        "refundAmount": pick(observed, "refund_amount", f"{label}.observed", "int"),
        "eventIdSum": pick(observed, "event_id_sum", f"{label}.observed", "int"),
        "orderIdSum": pick(observed, "order_id_sum", f"{label}.observed", "int"),
        "queriesPassed": passed,
        "queriesTotal": total,
        "rowsMatch": True,
        "rowsSha256": pick(block, "rows_sha256", label, "str"),
    }


def build_pitr(pitr_dir, repo_root, failure_dirs):
    summary_path = pitr_dir / "pitr_summary.json"
    data = load_json(summary_path, "pitr summary")
    need_eq(data.get("schema"), "ecommerce-pitr-showcase/1", "pitr.schema")
    need_eq(data.get("status"), "PASS", "pitr.status")
    need_eq(data.get("fatal_error"), None, "pitr.fatal_error")
    passed = pick(data, "checks_passed", "pitr", "int")
    total = pick(data, "checks_total", "pitr", "int")
    need_eq(passed, total, "pitr checks passed == total")
    need_eq(passed, 203, "pitr checks count")
    need_eq(len(as_list(pick(data, "failed_checks", "pitr", "list"), "pitr.failed_checks")), 0, "pitr failed_checks")
    checks = as_list(pick(data, "checks", "pitr", "list"), "pitr.checks")
    need_eq(len(checks), 203, "pitr checks array length")
    need(all(item.get("ok") is True for item in checks), "pitr checks must all be ok")

    design = as_dict(pick(data, "design", "pitr", "dict"), "pitr.design")
    plan_rows = pick(design, "plan_row_count", "pitr.design", "int")
    subset_rows = pick(design, "restore_event_count", "pitr.design", "int")
    snapshot_prefix = pick(design, "snapshot_prefix_events", "pitr.design", "int")
    tail_events = pick(design, "tail_events", "pitr.design", "int")
    need_eq(plan_rows, 220, "pitr plan_row_count")
    need_eq(subset_rows, 160, "pitr restore_event_count")
    need_eq(snapshot_prefix, 155, "pitr snapshot_prefix_events")
    need_eq(tail_events, 5, "pitr tail_events")
    need_eq(snapshot_prefix + tail_events, subset_rows, "pitr snapshot rows + WAL tail == subset rows")

    indices = as_dict(pick(data, "indices", "pitr", "dict"), "pitr.indices")
    snapshot_index = pick(indices, "snapshot_index", "pitr.indices", "int")
    baseline_index = pick(indices, "baseline_index", "pitr.indices", "int")
    wrong_index = pick(indices, "wrong_index", "pitr.indices", "int")
    need_eq(snapshot_index, 157, "pitr snapshot_index")
    need_eq(baseline_index, 162, "pitr baseline_index")
    need_eq(wrong_index, 167, "pitr wrong_index")
    need(baseline_index > snapshot_index, "pitr target index must be > snapshot index")
    need(wrong_index > baseline_index, "pitr wrong index must be > baseline index")

    snapshot = as_dict(pick(data, "snapshot", "pitr", "dict"), "pitr.snapshot")
    meta = as_dict(pick(snapshot, "archive_meta", "pitr.snapshot", "dict"), "pitr.snapshot.archive_meta")
    need_eq(str(meta.get("index")), str(snapshot_index), "pitr archive meta snapshot index")
    need_eq(str(meta.get("term")), str(pick(snapshot, "term", "pitr.snapshot", "int")), "pitr archive meta snapshot term")
    snapshot_view = {
        "index": snapshot_index,
        "term": pick(snapshot, "term", "pitr.snapshot", "int"),
        "bytes": pick(snapshot, "bytes", "pitr.snapshot", "int"),
        "crc32": pick(meta, "crc32", "pitr.snapshot.archive_meta", "str"),
        "archiveWaitMs": pick(snapshot, "archive_wait_ms", "pitr.snapshot", "num"),
    }

    baseline = as_dict(pick(data, "baseline", "pitr", "dict"), "pitr.baseline")
    wrong = as_dict(pick(data, "wrong_batch", "pitr", "dict"), "pitr.wrong_batch")
    restored = as_dict(pick(data, "restored", "pitr", "dict"), "pitr.restored")
    original = as_dict(pick(data, "original_after_restore", "pitr", "dict"), "pitr.original_after_restore")
    baseline_view = _phase_values(baseline, "pitr.baseline")
    wrong_view = _phase_values(wrong, "pitr.wrong_batch")
    restored_view = _phase_values(restored, "pitr.restored")
    original_view = _phase_values(original, "pitr.original_after_restore")

    need_eq(baseline_view["count"], 160, "pitr baseline count")
    need_eq(baseline_view["netAmount"], 982345, "pitr baseline net")
    need_eq(wrong_view["count"], 165, "pitr wrong count")
    need_eq(wrong_view["netAmount"], 1160121, "pitr wrong net")
    need_eq(restored_view["count"], 160, "pitr restored count")
    need_eq(restored_view["netAmount"], 982345, "pitr restored net")
    need_eq(original_view["count"], 165, "pitr original-after-restore count")
    need_eq(original_view["netAmount"], 1160121, "pitr original-after-restore net")
    need_eq(wrong_view["count"] - baseline_view["count"], 5, "pitr wrong batch delta count")
    need_eq(wrong_view["netAmount"] - baseline_view["netAmount"], 177776, "pitr wrong batch delta net")
    need_eq(restored_view["rowsSha256"], baseline_view["rowsSha256"], "pitr restored row hash equals baseline")
    need_eq(original_view["rowsSha256"], wrong_view["rowsSha256"], "pitr original row hash equals wrong")
    need(restored.get("rows_sha256_matches_baseline") is True, "pitr restored rows hash flag")
    need_eq(restored.get("log_fence_hits"), 0, "pitr restored node fence hits")
    need_eq(pick(restored, "observed", "pitr.restored", "dict").get("count"), 160, "pitr restored observed count")
    need(original.get("rollback_observed") is False, "pitr original cluster must not be rolled back")

    absent = as_dict(pick(restored, "wrong_ids_absent", "pitr.restored", "dict"), "pitr.restored.wrong_ids_absent")
    need(len(absent) >= 1, "pitr restored wrong_ids_absent probes are empty")
    for name, probe in absent.items():
        need_eq(probe.get("actual"), 0, f"pitr restored wrong-id probe {name}")
        need_eq(probe.get("expected"), 0, f"pitr restored wrong-id probe {name}")
        need(probe.get("ok") is True, f"pitr restored wrong-id probe {name} must be ok")
    wrong_ids_present = as_list(pick(wrong, "ids_present_probes", "pitr.wrong_batch", "list"), "pitr.wrong_batch.ids_present_probes")
    need(len(wrong_ids_present) >= 1, "pitr wrong-state id probes are empty")
    original_ids_present = as_list(pick(original, "ids_present_probes", "pitr.original_after_restore", "list"), "pitr.original_after_restore.ids_present_probes")
    need(len(original_ids_present) >= 1, "pitr original-after-restore id probes are empty")

    pitr_block = as_dict(pick(data, "pitr", "pitr", "dict"), "pitr.pitr")
    need_eq(pick(pitr_block, "returncode", "pitr.pitr", "int"), 0, "pitr restore returncode")
    info = as_dict(pick(pitr_block, "info", "pitr.pitr", "dict"), "pitr.pitr.info")
    need_eq(str(pick(info, "restore_mode", "pitr.info", "str")), "snapshot+truncated_wal", "pitr restore_mode")
    need_eq(str(pick(info, "snapshot_index", "pitr.info", "str")), "157", "pitr info snapshot index")
    need_eq(str(pick(info, "target_index", "pitr.info", "str")), "162", "pitr info target index")
    need_eq(str(pick(info, "records_replayed", "pitr.info", "str")), "5", "pitr info records replayed")
    need_eq(str(pick(info, "segments_emitted", "pitr.info", "str")), "1", "pitr info segments emitted")
    restored_metrics = as_dict(pick(restored, "metrics", "pitr.restored", "dict"), "pitr.restored.metrics")
    need_eq(restored_metrics.get("raft_snapshot_index"), snapshot_index, "pitr restored node snapshot index")
    need_eq(restored_metrics.get("raft_apply_lag"), 0, "pitr restored node apply lag")

    failures = []
    for failure_dir in failure_dirs:
        fpath = Path(failure_dir) / "pitr_summary.json"
        fdata = load_json(fpath, "pitr failure summary")
        need_eq(fdata.get("schema"), "ecommerce-pitr-showcase/1", f"{Path(failure_dir).name}.schema")
        need_eq(fdata.get("status"), "FAIL", f"{Path(failure_dir).name}.status")
        f_passed = pick(fdata, "checks_passed", f"{Path(failure_dir).name}", "int")
        f_total = pick(fdata, "checks_total", f"{Path(failure_dir).name}", "int")
        need_eq(f_passed, 98, f"{Path(failure_dir).name}.checks_passed")
        need_eq(f_total, 99, f"{Path(failure_dir).name}.checks_total")
        failed = as_list(pick(fdata, "failed_checks", f"{Path(failure_dir).name}", "list"), f"{failure_dir}.failed_checks")
        need(len(failed) >= 1, f"{Path(failure_dir).name}: no failed_checks recorded")
        need(any(item.get("name") == "wal.archive_now_rc0" for item in failed), f"{Path(failure_dir).name}: expected wal.archive_now_rc0 failure")
        failures.append(
            {
                "runId": Path(failure_dir).name,
                "status": "FAIL",
                "checksPassed": f_passed,
                "checksTotal": f_total,
                "startedAt": fdata.get("started_at"),
                "finishedAt": fdata.get("finished_at"),
                "failedChecks": [
                    {"name": item.get("name"), "detail": item.get("detail", "")} for item in failed
                ],
                "summaryRelPath": rel_path(fpath, repo_root),
                "summarySha256": sha256_file(fpath),
            }
        )

    pitr = {
        "runId": pitr_dir.name,
        "status": "PASS",
        "checksPassed": passed,
        "checksTotal": total,
        "durationMs": pick(data, "duration_ms", "pitr", "num"),
        "startedAt": pick(data, "started_at", "pitr", "str"),
        "finishedAt": pick(data, "finished_at", "pitr", "str"),
        "design": {
            "planRows": plan_rows,
            "restoreEvents": subset_rows,
            "snapshotPrefixEvents": snapshot_prefix,
            "tailEvents": tail_events,
            "targetIndex": baseline_index,
            "wrongBatchIndex": wrong_index,
            "subsetReason": pick(design, "subset_reason", "pitr.design", "str"),
            "snapshotSplitReason": pick(design, "snapshot_split_reason", "pitr.design", "str"),
        },
        "indices": {
            "snapshot": snapshot_index,
            "baseline": baseline_index,
            "wrong": wrong_index,
        },
        "snapshot": snapshot_view,
        "restore": {
            "returncode": 0,
            "restoreMode": "snapshot+truncated_wal",
            "snapshotIndex": 157,
            "targetIndex": 162,
            "recordsReplayed": 5,
            "segmentsEmitted": 1,
            "restoredNodeSnapshotIndex": restored_metrics["raft_snapshot_index"],
            "restoredNodeApplyLag": restored_metrics["raft_apply_lag"],
        },
        "baseline": baseline_view,
        "wrong": {
            **wrong_view,
            "deltaCount": wrong_view["count"] - baseline_view["count"],
            "deltaNet": wrong_view["netAmount"] - baseline_view["netAmount"],
            "insertsOk": pick(wrong, "inserts_ok", "pitr.wrong_batch", "int"),
            "idsPresentProbes": len(wrong_ids_present),
        },
        "restored": {
            **restored_view,
            "wrongIdsAbsent": True,
            "wrongIdProbes": len(absent),
            "fenceHits": 0,
            "observedCount": restored["observed"]["count"],
        },
        "originalAfterRestore": {
            **original_view,
            "rollbackObserved": False,
            "idsPresentProbes": len(original_ids_present),
        },
        "hardLimit": {
            "fullPlanEvents": 220,
            "restoreEvents": 160,
            "summary": "本构建无法对完整 220 事件计划做 PITR 恢复：两次独立全量尝试都在归档阶段因 Tuple ID out of range 失败（98/99）；PITR 幕只演示前 160 个事件（快照 155 行 + 5 条 WAL），不是 220 事件恢复成功。",
            "approximateRowCeiling": 186,
            "failsAtOrAboveRows": 188,
            "requiresCoreChange": True,
            "failures": failures,
        },
        "summaryRelPath": rel_path(summary_path, repo_root),
        "summarySha256": sha256_file(summary_path),
    }
    return pitr


def _ingress_arm(run, label):
    need_eq(pick(run, "status", label, "str"), "PASS", f"{label}.status")
    workload = as_dict(pick(run, "workload", label, "dict"), f"{label}.workload")
    writes = as_dict(pick(run, "writes", label, "dict"), f"{label}.writes")
    readers = as_dict(pick(run, "readers", label, "dict"), f"{label}.readers")
    database = as_dict(pick(run, "database", label, "dict"), f"{label}.database")
    endpoint = as_dict(pick(run, "endpoint_evidence", label, "dict"), f"{label}.endpoint_evidence")
    checks_passed = pick(run, "checks_passed", label, "int")
    checks_total = pick(run, "checks_total", label, "int")
    need_eq(checks_passed, checks_total, f"{label} checks passed == total")
    need_eq(pick(writes, "total", f"{label}.writes", "int"), 220, f"{label} writes total")
    need_eq(pick(writes, "ok", f"{label}.writes", "int"), 220, f"{label} writes ok")
    need_eq(pick(writes, "failed", f"{label}.writes", "int"), 0, f"{label} writes failed")
    need_eq(pick(readers, "observations", f"{label}.readers", "int"), pick(readers, "ok", f"{label}.readers", "int"), f"{label} readers all ok")
    need_eq(pick(readers, "failed", f"{label}.readers", "int"), 0, f"{label} readers failed")
    need(pick(database, "all_queries_ok", f"{label}.database") is True, f"{label} database queries must all be ok")
    full_rows = database.get("full_rows")
    if isinstance(full_rows, dict) and "matches_plan" in full_rows:
        need(full_rows["matches_plan"] is True, f"{label} full rows must match plan")
    need(pick(endpoint, "all_sql_used_expected_endpoint", f"{label}.endpoint_evidence") is True, f"{label} SQL must use the expected endpoint")
    need_eq(len(pick(endpoint, "violations", f"{label}.endpoint_evidence", "list")), 0, f"{label} endpoint violations")
    checked_records = pick(endpoint, "checked_ok_records", f"{label}.endpoint_evidence", "int")
    checked_writes = pick(endpoint, "checked_ok_write_records", f"{label}.endpoint_evidence", "int")
    checked_reads = pick(endpoint, "checked_ok_read_records", f"{label}.endpoint_evidence", "int")
    need_eq(checked_writes + checked_reads, checked_records, f"{label} endpoint checked records accounting")
    need_eq(checked_writes, 220, f"{label} endpoint checked writes")
    convergence = as_dict(
        pick(as_dict(pick(run, "telemetry", f"{label}", "dict"), f"{label}.telemetry"), "convergence", f"{label}.telemetry", "dict"),
        f"{label}.telemetry.convergence",
    )
    need_eq(convergence.get("common_commit"), 222, f"{label} common commit")
    need_eq(convergence.get("common_applied"), 222, f"{label} common applied")
    need(convergence.get("apply_lag_zero_all_nodes") is True, f"{label} lag zero")
    return {
        "label": label,
        "tier": pick(run, "tier", label, "int"),
        "arm": pick(run, "arm", label, "str"),
        "status": "PASS",
        "checksPassed": checks_passed,
        "checksTotal": checks_total,
        "durationMs": pick(run, "duration_ms", label, "num"),
        "wallMs": pick(workload, "wall_ms", f"{label}.workload", "num"),
        "throughputEventsPerSec": pick(workload, "throughput_events_per_s", f"{label}.workload", "num"),
        "writes": {"total": 220, "ok": 220, "failed": 0, "retries": pick(writes, "retries", f"{label}.writes", "int"), "maxAttempts": pick(writes, "max_attempts", f"{label}.writes", "int")},
        "readers": {
            "observations": pick(readers, "observations", f"{label}.readers", "int"),
            "ok": pick(readers, "ok", f"{label}.readers", "int"),
            "failed": 0,
            "expectedThreads": pick(readers, "expected_reader_threads", f"{label}.readers", "int"),
            "actualThreads": pick(readers, "actual_reader_threads", f"{label}.readers", "int"),
            "countNonDecreasing": pick(readers, "count_non_decreasing_all", f"{label}.readers") is True,
        },
        "convergence": {"commit": 222, "applied": 222, "lag": 0},
        "databaseAllQueriesOk": True,
        "endpoint": {
            "checkedOkRecords": checked_records,
            "checkedWrites": checked_writes,
            "checkedReads": checked_reads,
            "allOnExpectedEndpoint": True,
            "expectedPortCount": len(pick(endpoint, "expected_sql_endpoint_ports", f"{label}.endpoint_evidence", "list")),
        },
    }


def _ingress_arms(runs, label):
    by_key = {}
    for run in runs:
        key = (pick(run, "tier", label, "int"), pick(run, "arm", label, "str"))
        need(key[1] in ("main", "ingress"), f"{label}: unexpected arm {key[1]!r}")
        need(key not in by_key, f"{label}: duplicate run {key}")
        by_key[key] = run
    tiers = sorted({key[0] for key in by_key})
    need_eq(tiers, [64, 128], f"{label}.tiers")
    arms = []
    for tier in tiers:
        need((tier, "main") in by_key and (tier, "ingress") in by_key, f"{label}: missing main/ingress for tier {tier}")
        arms.append(
            {
                "tier": tier,
                "main": _ingress_arm(by_key[(tier, "main")], f"{label}@{tier}/main"),
                "ingress": _ingress_arm(by_key[(tier, "ingress")], f"{label}@{tier}/ingress"),
            }
        )
    return arms


def build_ingress(ingress_dir, repo_root, earlier_dir):
    summary_path = ingress_dir / "ingress_summary.json"
    data = load_json(summary_path, "ingress summary")
    need_eq(data.get("schema"), "ecommerce-ingress-showcase/1", "ingress.schema")
    need_eq(data.get("status", "PASS" if data.get("pass") else "FAIL"), "PASS", "ingress.status")
    need(data.get("pass") is True, "ingress.pass must be true")
    top_checks_passed = pick(data, "checks_passed", "ingress", "int")
    top_checks_total = pick(data, "checks_total", "ingress", "int")
    need_eq(top_checks_passed, top_checks_total, "ingress top-level checks passed == total")
    top_checks = as_list(pick(data, "checks", "ingress", "list"), "ingress.checks")
    need_eq(top_checks_passed, len(top_checks), "ingress top-level checks_passed vs checks array")
    need(all(item.get("ok") is True for item in top_checks), "ingress top checks must all be ok")
    runs = as_list(pick(data, "runs", "ingress", "list"), "ingress.runs")
    need_eq(len(runs), 4, "ingress.runs length")
    arms = _ingress_arms(runs, "ingress")
    # ingress_summary.json stores top-level (7) checks in checks_passed/checks_total; the
    # master's normalized 273 = 4 arm runs (66+67+66+67) + 7 top-level checks.
    run_checks_passed = sum(arm["main"]["checksPassed"] + arm["ingress"]["checksPassed"] for arm in arms)
    run_checks_total = sum(arm["main"]["checksTotal"] + arm["ingress"]["checksTotal"] for arm in arms)
    passed = run_checks_passed + top_checks_passed
    total = run_checks_total + top_checks_total
    need_eq(passed, total, "ingress normalized checks passed == total")
    need_eq(passed, 273, "ingress normalized checks count")
    options = as_dict(pick(data, "options", "ingress", "dict"), "ingress.options")
    ingress_workers = pick(options, "ingress_workers", "ingress.options", "int")
    need_eq(pick(options, "op_delay_ms", "ingress.options", "int"), 10, "ingress op delay")
    need_eq(ingress_workers, 4, "ingress workers")

    earlier_path = earlier_dir / "ingress_summary.json" if earlier_dir is not None else None
    earlier = None
    if earlier_path is not None and earlier_path.is_file():
        earlier_raw = load_json(earlier_path, "earlier ingress summary")
        need_eq(earlier_raw.get("schema"), "ecommerce-ingress-showcase/1", "earlierIngress.schema")
        need(earlier_raw.get("pass") is True, "earlier ingress run must be PASS")
        earlier_runs = as_list(pick(earlier_raw, "runs", "earlierIngress", "list"), "earlierIngress.runs")
        need_eq(len(earlier_runs), 4, "earlierIngress.runs length")
        earlier_arms = _ingress_arms(earlier_runs, "earlierIngress")
        earlier_top = as_list(pick(earlier_raw, "checks", "earlierIngress", "list"), "earlierIngress.checks")
        need(all(item.get("ok") is True for item in earlier_top), "earlierIngress top checks must all pass")
        earlier = {
            "runId": earlier_dir.name,
            "status": "PASS",
            "checksPassed": sum(arm["main"]["checksPassed"] + arm["ingress"]["checksPassed"] for arm in earlier_arms) + len(earlier_top),
            "checksTotal": sum(arm["main"]["checksTotal"] + arm["ingress"]["checksTotal"] for arm in earlier_arms) + len(earlier_top),
            "durationMs": pick(earlier_raw, "duration_ms", "earlierIngress", "num"),
            "startedAt": pick(earlier_raw, "started_at", "earlierIngress", "str"),
            "finishedAt": pick(earlier_raw, "finished_at", "earlierIngress", "str"),
            "arms": earlier_arms,
            "summaryRelPath": rel_path(earlier_path, repo_root),
            "summarySha256": sha256_file(earlier_path),
        }
        need_eq(earlier["checksPassed"], earlier["checksTotal"], "earlierIngress checks")
        need(earlier["arms"][0]["main"]["wallMs"] > earlier["arms"][0]["ingress"]["wallMs"], "earlier ingress@64 should be faster than main")
        need(earlier["arms"][1]["main"]["wallMs"] > earlier["arms"][1]["ingress"]["wallMs"], "earlier ingress@128 should be faster than main")

    # Derive direction statements from the data so the page never hardcodes a "winner".
    directions = []
    for arm in arms:
        main_ms = arm["main"]["wallMs"]
        ingress_ms = arm["ingress"]["wallMs"]
        directions.append(
            {
                "tier": arm["tier"],
                "deltaMs": round(ingress_ms - main_ms, 2),
                "faster": "main" if main_ms < ingress_ms else ("ingress" if ingress_ms < main_ms else "tie"),
            }
        )
    primary_dir_set = {item["faster"] for item in directions if item["faster"] != "tie"}
    earlier_dir_set = set()
    if earlier is not None:
        for arm in earlier["arms"]:
            if arm["main"]["wallMs"] < arm["ingress"]["wallMs"]:
                earlier_dir_set.add("main")
            elif arm["ingress"]["wallMs"] < arm["main"]["wallMs"]:
                earlier_dir_set.add("ingress")
    direction_unstable = earlier is not None and len(primary_dir_set | earlier_dir_set) > 1

    ingress = {
        "runId": ingress_dir.name,
        "status": "PASS",
        "checksPassed": passed,
        "checksTotal": total,
        "topChecksPassed": top_checks_passed,
        "topChecksTotal": top_checks_total,
        "durationMs": pick(data, "duration_ms", "ingress", "num"),
        "startedAt": pick(data, "started_at", "ingress", "str"),
        "finishedAt": pick(data, "finished_at", "ingress", "str"),
        "opDelayMs": 10,
        "ingressWorkers": ingress_workers,
        "arms": arms,
        "directions": directions,
        "directionStable": not direction_unstable,
        "earlier": earlier,
        "earlierDirections": (
            [
                {
                    "tier": arm["tier"],
                    "deltaMs": round(arm["ingress"]["wallMs"] - arm["main"]["wallMs"], 2),
                    "faster": "main" if arm["main"]["wallMs"] < arm["ingress"]["wallMs"] else "ingress",
                }
                for arm in earlier["arms"]
            ]
            if earlier is not None
            else []
        ),
        "summaryRelPath": rel_path(summary_path, repo_root),
        "summarySha256": sha256_file(summary_path),
    }
    return ingress


def build_http(http_dir, repo_root):
    summary_path = http_dir / "isolation_summary.json"
    data = load_json(summary_path, "http isolation summary")
    overall = as_dict(pick(data, "overall", "http", "dict"), "http.overall")
    need(pick(overall, "passed", "http.overall") is True, "http.overall.passed")
    need_eq(pick(overall, "exit_code", "http.overall", "int"), 0, "http.overall.exit_code")
    passed = pick(overall, "checks_passed", "http.overall", "int")
    total = pick(overall, "checks_total", "http.overall", "int")
    need_eq(passed, total, "http checks passed == total")
    need_eq(passed, 10, "http checks count")
    checks = as_list(pick(data, "checks", "http", "list"), "http.checks")
    need_eq(len(checks), 10, "http.checks length")
    need(all(item.get("ok") is True for item in checks), "http checks must all be ok")
    scenarios = as_dict(pick(data, "scenarios", "http", "dict"), "http.scenarios")
    slow_probe = as_dict(pick(scenarios, "slow-probe", "http.scenarios", "dict"), "http.scenarios.slow-probe")
    slow_reader = as_dict(pick(scenarios, "slow-reader", "http.scenarios", "dict"), "http.scenarios.slow-reader")
    need(pick(slow_probe, "passed", "http.slow-probe") is True, "http slow-probe passed")
    need(pick(slow_reader, "passed", "http.slow-reader") is True, "http slow-reader passed")
    need_eq(pick(slow_probe, "exit_code", "http.slow-probe", "int"), 0, "http slow-probe exit code")
    need_eq(pick(slow_reader, "exit_code", "http.slow-reader", "int"), 0, "http slow-reader exit code")
    probe_backends = as_dict(pick(slow_probe, "by_backend", "http.slow-probe", "dict"), "http.slow-probe.by_backend")
    need_eq(sorted(probe_backends.keys()), ["blocking", "epoll"], "http slow-probe backends")
    reader_backends = as_dict(pick(slow_reader, "by_backend", "http.slow-reader", "dict"), "http.slow-reader.by_backend")
    need_eq(list(reader_backends.keys()), ["epoll"], "http slow-reader backends")

    def backend_view(block, label, with_readers=False):
        hold = as_dict(pick(block, "hold", label, "dict"), f"{label}.hold")
        recovery = as_dict(pick(block, "recovery", label, "dict"), f"{label}.recovery")
        view = {
            "trialsValid": pick(block, "trials_valid", label, "int"),
            "holdTotal": pick(hold, "total", f"{label}.hold", "int"),
            "holdOk": pick(hold, "ok", f"{label}.hold", "int"),
            "holdFailed": pick(hold, "failed", f"{label}.hold", "int"),
            "recoveryTotal": pick(recovery, "total", f"{label}.recovery", "int"),
            "recoveryOk": pick(recovery, "ok", f"{label}.recovery", "int"),
            "recoveryFailed": pick(recovery, "failed", f"{label}.recovery", "int"),
        }
        if with_readers:
            readers = as_dict(pick(block, "readers", label, "dict"), f"{label}.readers")
            resources = as_dict(pick(block, "resources", label, "dict"), f"{label}.resources")
            view["trialsPassed"] = pick(block, "trials_passed", label, "int")
            view["readers"] = {
                "attempted": pick(readers, "attempted", f"{label}.readers", "int"),
                "sent": pick(readers, "sent", f"{label}.readers", "int"),
                "closedByPeer": pick(readers, "closed_by_peer", f"{label}.readers", "int"),
                "releasedAfterTimeout": pick(readers, "released_after_timeout", f"{label}.readers", "int"),
                "truncated": pick(readers, "truncated", f"{label}.readers", "int"),
                "blobBodyComplete": pick(readers, "blob_body_complete", f"{label}.readers", "int"),
            }
            fd = {}
            for phase in ("idle", "during", "after"):
                phase_data = as_dict(pick(resources, phase, f"{label}.resources", "dict"), f"{label}.resources.{phase}")
                fd[phase] = pick(as_dict(pick(phase_data, "fd_count", f"{label}.resources.{phase}", "dict"), f"{label}.resources.{phase}.fd_count"), "median", f"{label}.resources.{phase}.fd_count", "num")
            view["fdMedian"] = fd
        return view

    blocking = backend_view(probe_backends["blocking"], "http.slow-probe.blocking")
    epoll = backend_view(probe_backends["epoll"], "http.slow-probe.epoll")
    reader = backend_view(reader_backends["epoll"], "http.slow-reader.epoll", with_readers=True)
    need_eq(blocking["holdTotal"], 30, "http blocking hold probes")
    need_eq(blocking["holdOk"], 0, "http blocking hold ok probes")
    need_eq(blocking["recoveryOk"], 9, "http blocking recovery ok")
    need_eq(blocking["recoveryTotal"], 9, "http blocking recovery total")
    need_eq(epoll["holdTotal"], 30, "http epoll hold probes")
    need_eq(epoll["holdOk"], 30, "http epoll hold ok probes")
    need_eq(epoll["recoveryOk"], 9, "http epoll recovery ok")
    need_eq(reader["holdTotal"], 60, "http slow-reader hold probes")
    need_eq(reader["holdOk"], 60, "http slow-reader hold ok probes")
    need_eq(reader["recoveryOk"], 9, "http slow-reader recovery ok")
    need_eq(reader["readers"]["attempted"], 48, "http slow-reader attempted")
    need_eq(reader["readers"]["closedByPeer"], 48, "http slow-reader closed by peer")
    need_eq(reader["readers"]["releasedAfterTimeout"], 48, "http slow-reader released")
    need_eq(reader["readers"]["truncated"], 48, "http slow-reader truncated")
    need_eq(reader["readers"]["blobBodyComplete"], 0, "http slow-reader complete blobs")
    need_eq(reader["fdMedian"], {"idle": 6, "during": 22, "after": 6}, "http slow-reader fd medians")
    observations = as_dict(pick(data, "observations", "http", "dict"), "http.observations")
    need_eq(len(pick(observations, "leftover_http_experiment_server_pids", "http.observations", "list")), 0, "http leftover pids")
    need_eq(len(pick(observations, "trial_ports_still_open", "http.observations", "list")), 0, "http ports still open")
    config = as_dict(pick(data, "config", "http", "dict"), "http.config")
    tool = as_dict(pick(data, "tool", "http", "dict"), "http.tool")
    caveats = pick(data, "caveats", "http", "list")
    duration_seconds = pick(tool, "duration_s", "http.tool", "num")
    finished_at = pick(tool, "generated_at_utc", "http.tool", "str")
    return {
        "runId": http_dir.name,
        "status": "PASS",
        "checksPassed": passed,
        "checksTotal": total,
        # The isolated harness records duration + generated_at_utc, not a separate start timestamp.
        "durationMs": round(duration_seconds * 1000, 2),
        "startedAt": None,
        "finishedAt": finished_at,
        "durationSeconds": duration_seconds,
        "generatedAtUtc": finished_at,
        "config": {
            "trials": pick(config, "trials", "http.config", "int"),
            "probesPerTrial": pick(config, "probes", "http.config", "int"),
            "recoveryProbesPerTrial": pick(config, "recovery_probes", "http.config", "int"),
            "probeTimeoutSeconds": pick(config, "timeout_s", "http.config", "num"),
            "readerProbesPerTrial": pick(config, "reader_probes", "http.config", "int"),
            "readerTimeoutSeconds": pick(config, "reader_timeout_s", "http.config", "num"),
            "slowReadersPerTrial": pick(config, "slow_readers", "http.config", "int"),
            "slowReaderBytes": pick(config, "slow_reader_bytes", "http.config", "int"),
            "writeTimeoutMs": pick(config, "write_timeout_ms", "http.config", "int"),
        },
        "slowProbe": {"blocking": blocking, "epoll": epoll},
        "slowReader": {"epoll": reader},
        "trialPortsChecked": len(pick(observations, "trial_ports_checked", "http.observations", "list")),
        "leftoverProcesses": 0,
        "portsStillOpen": 0,
        "harness": "http-experiment-server（独立 harness，不接 Raft / WAL / S3）",
        "caveats": caveats,
        "summaryRelPath": rel_path(summary_path, repo_root),
        "summarySha256": sha256_file(summary_path),
    }


def build_recording(rec_dir, repo_root, max_frames):
    manifest_path = rec_dir / "recording_manifest.json"
    frames_path = rec_dir / "frames.json"
    raw_path = rec_dir / "terminal_raw.ansi"
    text_path = rec_dir / "terminal_text.txt"
    manifest = load_json(manifest_path, "recording manifest")
    frames_doc = load_json(frames_path, "recording frames")
    need_eq(pick(manifest, "schema", "recording manifest", "str"), "ecommerce-terminal-recording/1", "recording.schema")
    need_eq(pick(frames_doc, "schema", "frames.json", "str"), "ecommerce-terminal-frames/1", "frames.schema")
    need_eq(pick(manifest, "validation", "recording manifest", "dict").get("ok"), True, "recording.validation.ok")
    need_eq(pick(manifest, "exitCode", "recording manifest", "int"), 0, "recording.exitCode")
    live_run = as_dict(pick(manifest, "liveRun", "recording manifest", "dict"), "recording.liveRun")
    need_eq(live_run.get("status"), "PASS", "recording.liveRun.status")
    need_eq(live_run.get("pass"), True, "recording.liveRun.pass")
    need_eq(live_run.get("checksPassed"), live_run.get("checksTotal"), "recording live checks passed == total")
    need_eq(live_run.get("failedChecks", []), [], "recording live failed checks")
    live_run_id = pick(live_run, "runId", "recording.liveRun", "str")
    live_run_dir = pick(live_run, "runDir", "recording.liveRun", "str")
    need_eq(live_run_id, pick(frames_doc, "liveRunId", "frames.json", "str"), "frames liveRunId == manifest liveRun.runId")
    need_eq(pick(manifest, "recordingId", "recording manifest", "str"), pick(frames_doc, "recordingId", "frames.json", "str"), "manifest/frames recordingId")

    raw_audit = as_dict(pick(manifest, "ansiAudit", "recording manifest", "dict"), "recording.ansiAudit")
    for key in ("alternateScreenEntered", "cursorHidden", "alternateScreenLeft", "cursorShown", "sgrResetSeen", "screenClearSeen"):
        need(raw_audit.get(key) is True, f"recording.ansiAudit.{key} must be true")
    need(raw_path.is_file(), f"recording raw ANSI missing: {raw_path}")
    raw_bytes = raw_path.read_bytes()
    need_eq(len(raw_bytes), pick(raw_audit, "rawBytes", "recording.ansiAudit", "int"), "recording raw bytes")
    need_eq(sha256_file(raw_path), pick(raw_audit, "rawSha256", "recording.ansiAudit", "str"), "recording raw ANSI hash")
    for marker in (b"\x1b[?1049h", b"\x1b[?1049l", b"\x1b[?25l", b"\x1b[?25h"):
        need(marker in raw_bytes, f"recording raw ANSI missing marker {marker!r}")
    need(raw_bytes.index(b"\x1b[?1049h") < raw_bytes.rindex(b"\x1b[?1049l"), "recording raw ANSI: alternate-screen leave must follow enter")

    frames_raw = as_list(pick(frames_doc, "frames", "frames.json", "list"), "frames.json.frames")
    need(len(frames_raw) >= 2, "frames.json must contain at least two frames")
    manifest_frames = as_dict(pick(manifest, "frames", "recording manifest", "dict"), "recording.frames")
    distinct_total = pick(manifest_frames, "distinct", "recording.frames", "int")
    need_eq(pick(frames_doc, "totalDistinctFrames", "frames.json", "int"), distinct_total, "frames.json totalDistinctFrames vs manifest")
    need_eq(pick(frames_doc, "selectedFrames", "frames.json", "int"), len(frames_raw), "frames.json selectedFrames vs frames length")
    need(distinct_total >= len(frames_raw) >= 2, "recording distinct frame count is inconsistent")
    frames = []
    last_progress = None
    phases = set()
    for index, raw in enumerate(frames_raw):
        label = f"frames[{index}]"
        text = pick(raw, "text", label, "str")
        need(text.strip() != "", f"{label}.text is empty")
        need("\x1b" not in text and "\x00" not in text, f"{label}.text still contains escape/NUL control bytes")
        need(not any(ord(ch) < 32 and ch not in "\n\t" for ch in text), f"{label}.text contains raw control characters")
        phase = pick(raw, "phase", label, "str")
        need(phase in ("running", "verifying", "pass", "fail", "aborted", "unknown"), f"{label}.phase invalid: {phase!r}")
        phases.add(phase)
        progress = raw.get("progress")
        if progress is not None:
            progress = as_dict(progress, f"{label}.progress")
            ok = pick(progress, "ok", f"{label}.progress", "int")
            total = pick(progress, "total", f"{label}.progress", "int")
            need_eq(total, 220, f"{label}.progress.total")
            need(0 <= ok <= total, f"{label}.progress.ok out of range: {ok}")
            if last_progress is not None:
                need(ok >= last_progress, f"{label}: progress went backwards ({last_progress} -> {ok})")
            last_progress = ok
            progress = {"ok": ok, "total": total}
        frames.append(
            {
                "seq": pick(raw, "seq", label, "int"),
                "sourceIndex": pick(raw, "sourceIndex", label, "int"),
                "phase": phase,
                "progress": progress,
                "workloadTSec": raw.get("workloadTSec"),
                "capturedMs": raw.get("capturedMs"),
                "text": text,
            }
        )
    need_eq(frames[-1]["phase"], "pass", "last recorded frame phase must be pass")
    need(frames[-1]["progress"] is not None and frames[-1]["progress"]["ok"] == 220, "last recorded frame must show 220/220")
    need("running" in phases, "recording must include running frames")
    progresses = [f["progress"]["ok"] for f in frames if f["progress"] is not None]
    need(len(set(progresses)) >= 2, "recording frames show no progress change")
    need(frames[0]["progress"]["ok"] < 220, "first recording frame must not already be complete")

    count = len(frames)
    if max_frames > 0 and count > max_frames:
        if max_frames == 1:
            indices = [count - 1]
        else:
            indices = sorted({round(k * (count - 1) / (max_frames - 1)) for k in range(max_frames)})
            if indices[0] != 0:
                indices.insert(0, 0)
            if indices[-1] != count - 1:
                indices.append(count - 1)
    else:
        indices = list(range(count))
    selected = []
    for seq, index in enumerate(indices, start=1):
        item = dict(frames[index])
        item["seq"] = seq
        item["sourceIndex"] = index
        selected.append(item)
    need_eq(selected[-1]["sourceIndex"], count - 1, "selected frames must include final PASS frame")
    need(selected[-1]["progress"]["ok"] == 220, "selected final frame must be 220/220")

    terminal = as_dict(pick(manifest, "terminal", "recording manifest", "dict"), "recording.terminal")
    command_display = pick(manifest, "commandDisplay", "recording manifest", "str")
    live_summary_path = rec_dir.parent / live_run_id / "live_summary.json"
    live_summary_rel = rel_path(live_summary_path, repo_root) if live_summary_path.is_file() else None
    return {
        "recordingId": pick(manifest, "recordingId", "recording manifest", "str"),
        "recordedAt": pick(manifest, "recordedAt", "recording manifest", "str"),
        "startedAt": pick(manifest, "startedAt", "recording manifest", "str"),
        "finishedAt": pick(manifest, "finishedAt", "recording manifest", "str"),
        "durationSeconds": pick(manifest, "durationSeconds", "recording manifest", "num"),
        "exitCode": 0,
        "recorder": "PTY capture of scripts/demo/showcase_ecommerce_live.py (interactive ASCII dashboard)",
        "opDelayMs": pick(manifest, "opDelayMs", "recording manifest", "int"),
        "commandDisplay": command_display,
        "terminal": {
            "cols": pick(terminal, "cols", "recording.terminal", "int"),
            "rows": pick(terminal, "rows", "recording.terminal", "int"),
            "term": terminal.get("term"),
        },
        "mode": pick(manifest, "recordingMode", "recording manifest", "str"),
        "liveRunId": live_run_id,
        "liveRunDirRelPath": live_run_dir,
        "liveWorkloadWallMs": live_run.get("workloadWallMs"),
        "liveChecksPassed": live_run.get("checksPassed"),
        "liveChecksTotal": live_run.get("checksTotal"),
        "liveSummaryRelPath": live_summary_rel,
        "totalDistinctFrames": distinct_total,
        "savedFrameCount": count,
        "embeddedFrameCount": len(selected),
        "phases": sorted(phases),
        "progress": {"first": progresses[0], "last": progresses[-1], "total": 220},
        "frames": selected,
        "rawBytes": len(raw_bytes),
        "rawSha256": raw_audit["rawSha256"],
        "ansiAudit": raw_audit,
        "artifacts": {
            "manifestRelPath": rel_path(manifest_path, repo_root),
            "manifestSha256": sha256_file(manifest_path),
            "framesRelPath": rel_path(frames_path, repo_root),
            "framesSha256": sha256_file(frames_path),
            "rawAnsiRelPath": rel_path(raw_path, repo_root),
            "terminalTextRelPath": rel_path(text_path, repo_root) if text_path.is_file() else None,
            "manifestLocalPath": str(manifest_path),
            "rawAnsiLocalPath": str(raw_path),
            "terminalTextLocalPath": str(text_path) if text_path.is_file() else None,
            "liveSummaryLocalPath": str(live_summary_path) if live_summary_path.is_file() else None,
        },
        "notes": manifest.get("notes", []),
    }


def add_primary_source(sources, act_id, run_dir, summary_path, checks_passed, checks_total, status, started_at, finished_at, duration_ms):
    sources["primary"][act_id] = {
        "runId": run_dir.name,
        "summaryRelPath": rel_path(summary_path, REPO_ROOT),
        "summarySha256": sha256_file(summary_path),
        "status": status,
        "checksPassed": checks_passed,
        "checksTotal": checks_total,
        "startedAt": started_at,
        "finishedAt": finished_at,
        "durationMs": duration_ms,
    }


def build_data(args):
    repo_root = Path(args.repo_root).resolve() if args.repo_root else REPO_ROOT
    evidence_root = (
        Path(args.evidence_root).resolve() if args.evidence_root else repo_root / "artifacts" / "ecommerce-showcase"
    )
    run_dirs = {}
    for act_id in ["master"] + ACT_ORDER:
        supplied = getattr(args, f"{act_id}_run") or DEFAULT_RUNS[act_id]
        run_dirs[act_id] = resolve_run(supplied, evidence_root, repo_root)
        need(run_dirs[act_id].is_dir(), f"{act_id} run directory not found: {run_dirs[act_id]}")
    repeat_dir = resolve_run(args.repeat_master_run, evidence_root, repo_root) if args.repeat_master_run else None
    earlier_dir = resolve_run(args.earlier_ingress_run, evidence_root, repo_root) if args.earlier_ingress_run else None
    failure_dirs = []
    for value in args.failure_run or DEFAULT_PITR_FAILURES:
        directory = resolve_run(value, evidence_root, repo_root)
        need(directory.is_dir(), f"PITR failure run directory not found: {directory}")
        failure_dirs.append(directory)

    sources = {
        "artifactsRoot": rel_path(evidence_root, repo_root),
        "primary": {},
        "repeatMaster": None,
        "earlierIngress": None,
        "pitrFailures": [],
        "recording": None,
        "docs": [],
    }

    master = build_master(run_dirs["master"], run_dirs, repo_root, repeat_dir)
    add_primary_source(sources, "master", run_dirs["master"], run_dirs["master"] / "summary.json", master["checksPassed"], master["checksTotal"], "PASS", master["startedAt"], master["finishedAt"], master["durationMs"])
    if master.get("repeat"):
        repeat = master["repeat"]
        sources["repeatMaster"] = {
            "runId": repeat["runId"],
            "summaryRelPath": repeat["summaryRelPath"],
            "summarySha256": repeat["summarySha256"],
            "status": "PASS",
            "checksPassed": repeat["checksPassed"],
            "checksTotal": repeat["checksTotal"],
            "startedAt": repeat["startedAt"],
            "finishedAt": repeat["finishedAt"],
            "durationMs": repeat["durationMs"],
        }

    live, live_raw = build_live(run_dirs["live"], repo_root)
    model = build_model(live_raw)
    add_primary_source(sources, "live", run_dirs["live"], run_dirs["live"] / "live_summary.json", live["checksPassed"], live["checksTotal"], "PASS", live["startedAt"], live["finishedAt"], live["durationMs"])
    scale = build_scale(run_dirs["scale"], repo_root)
    add_primary_source(sources, "scale", run_dirs["scale"], run_dirs["scale"] / "scale_summary.json", scale["checksPassed"], scale["checksTotal"], "PASS", scale["startedAt"], scale["finishedAt"], scale["durationMs"])
    fault = build_fault(run_dirs["fault"], repo_root)
    add_primary_source(sources, "fault", run_dirs["fault"], run_dirs["fault"] / "fault_summary.json", fault["checksPassed"], fault["checksTotal"], "PASS", fault["startedAt"], fault["finishedAt"], fault["durationMs"])
    pitr = build_pitr(run_dirs["pitr"], repo_root, failure_dirs)
    add_primary_source(sources, "pitr", run_dirs["pitr"], run_dirs["pitr"] / "pitr_summary.json", pitr["checksPassed"], pitr["checksTotal"], "PASS", pitr["startedAt"], pitr["finishedAt"], pitr["durationMs"])
    ingress = build_ingress(run_dirs["ingress"], repo_root, earlier_dir)
    add_primary_source(sources, "ingress", run_dirs["ingress"], run_dirs["ingress"] / "ingress_summary.json", ingress["checksPassed"], ingress["checksTotal"], "PASS", ingress["startedAt"], ingress["finishedAt"], ingress["durationMs"])
    http = build_http(run_dirs["http"], repo_root)
    add_primary_source(sources, "http", run_dirs["http"], run_dirs["http"] / "isolation_summary.json", http["checksPassed"], http["checksTotal"], "PASS", http["startedAt"], http["finishedAt"], http["durationMs"])

    # Cross-run provenance: all runs that carry the model hashes must use the same 220-event plan + ledger.
    for label, summary in (
        ("live", live_raw),
        ("scale", load_json(run_dirs["scale"] / "scale_summary.json")),
        ("fault", load_json(run_dirs["fault"] / "fault_summary.json")),
        ("pitr", load_json(run_dirs["pitr"] / "pitr_summary.json")),
        ("ingress", load_json(run_dirs["ingress"] / "ingress_summary.json")),
    ):
        raw_model = summary.get("model") if isinstance(summary.get("model"), dict) else {}
        if not raw_model and label == "fault":
            raw_model = load_json(run_dirs["fault"] / "fault_summary.json").get("model") or {}
        if raw_model.get("plan_sha256"):
            need_eq(raw_model["plan_sha256"], model["planSha256"], f"{label} plan sha256 matches live model")
        if raw_model.get("ledger_sha256"):
            need_eq(raw_model["ledger_sha256"], model["ledgerSha256"], f"{label} ledger sha256 matches live model")

    for failure in pitr["hardLimit"]["failures"]:
        sources["pitrFailures"].append(
            {
                "runId": failure["runId"],
                "summaryRelPath": failure["summaryRelPath"],
                "summarySha256": failure["summarySha256"],
                "status": "FAIL",
                "checksPassed": failure["checksPassed"],
                "checksTotal": failure["checksTotal"],
            }
        )
    if ingress.get("earlier"):
        earlier = ingress["earlier"]
        sources["earlierIngress"] = {
            "runId": earlier["runId"],
            "summaryRelPath": earlier["summaryRelPath"],
            "summarySha256": earlier["summarySha256"],
            "status": "PASS",
            "checksPassed": earlier["checksPassed"],
            "checksTotal": earlier["checksTotal"],
            "startedAt": earlier["startedAt"],
            "finishedAt": earlier["finishedAt"],
            "durationMs": earlier["durationMs"],
        }

    rec_dir = resolve_recording(args.recording, evidence_root, repo_root)
    if args.require_recording and rec_dir is None:
        raise DataError("--require-recording was given but no valid recording_* directory was found")
    recording = build_recording(rec_dir, repo_root, args.max_frames) if rec_dir is not None else None
    if recording is not None:
        # The replay is recorded from its own fresh interactive live run (a different run ID from
        # the primary CI live act).  Cross-check it against that run's on-disk summary.
        recording_live_dir = rec_dir.parent / recording["liveRunId"]
        recording_live_path = recording_live_dir / "live_summary.json"
        need(recording_live_path.is_file(), f"recording live summary missing: {recording_live_path}")
        live_recording_summary = load_json(recording_live_path, "recording live summary")
        need_eq(live_recording_summary.get("status"), "PASS", "recording live summary status")
        need(live_recording_summary.get("pass") is True, "recording live summary pass must be true")
        need_eq(live_recording_summary.get("checks_passed"), recording["liveChecksPassed"], "recording live checks vs live_summary.json")
        need_eq(live_recording_summary.get("checks_total"), recording["liveChecksTotal"], "recording live checks total vs live_summary.json")
        need_eq(live_recording_summary.get("failed_checks") or [], [], "recording live failed checks")
        rec_model = live_recording_summary.get("model") or {}
        if rec_model.get("plan_sha256"):
            need_eq(rec_model["plan_sha256"], model["planSha256"], "recording live plan sha256 matches primary model")
        sources["recording"] = {
            "recordingId": recording["recordingId"],
            "recordedAt": recording["recordedAt"],
            "liveRunId": recording["liveRunId"],
            "liveSummaryRelPath": rel_path(recording_live_path, repo_root),
            "liveSummarySha256": sha256_file(recording_live_path),
            "manifestRelPath": recording["artifacts"]["manifestRelPath"],
            "manifestSha256": recording["artifacts"]["manifestSha256"],
            "framesRelPath": recording["artifacts"]["framesRelPath"],
            "framesSha256": recording["artifacts"]["framesSha256"],
            "rawAnsiRelPath": recording["artifacts"]["rawAnsiRelPath"],
            "rawAnsiSha256": recording["rawSha256"],
        }

    for name in DOC_FILES:
        doc_path = repo_root / "docs" / "展示方案" / name
        if doc_path.is_file():
            sources["docs"].append(rel_path(doc_path, repo_root))
    for required_doc in DOC_FILES[:7]:
        need((repo_root / "docs" / "展示方案" / required_doc).is_file(), f"required showcase doc missing: docs/展示方案/{required_doc}")

    generated_at = args.generated_at
    if not generated_at:
        generated_at = master["finishedAt"] if args.deterministic else iso_now()
    need(isinstance(generated_at, str) and generated_at.strip(), "generatedAt must be a non-empty string")

    data = {
        "schema": SCHEMA,
        "generatedAt": generated_at,
        "deterministic": bool(args.deterministic),
        "title": "电商订单事件：从 220 条并发写入到故障、对账与 PITR",
        "master": master,
        "model": model,
        "acts": master["acts"],
        "live": live,
        "recording": recording,
        "scale": scale,
        "fault": fault,
        "pitr": pitr,
        "ingress": ingress,
        "http": http,
        "sources": sources,
    }
    return data


def write_outputs(data, out_dir):
    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    json_path = out_dir / "ecommerce-showcase.json"
    js_path = out_dir / "ecommerce-showcase.js"
    json_text = json.dumps(data, ensure_ascii=False, indent=2) + "\n"
    # Round-trip check before publishing either file.
    parsed = json.loads(json_text)
    need(parsed["schema"] == SCHEMA, "serialized JSON failed round-trip")
    need("</script" not in json_text.lower(), "data unexpectedly contains a closing script tag")
    js_text = (
        "/* Generated by scripts/demo/build_ecommerce_site_data.py from real evidence. Do not edit by hand. */\n"
        "window.ECOMMERCE_SHOWCASE_DATA = "
        + json_text.rstrip("\n")
        + ";\n"
    )
    json_path.write_text(json_text, encoding="utf-8", newline="\n")
    js_path.write_text(js_text, encoding="utf-8", newline="\n")
    return json_path, js_path, len(json_text.encode("utf-8")), len(js_text.encode("utf-8"))


def build_parser():
    parser = argparse.ArgumentParser(
        description=(
            "Validate real e-commerce showcase runs and write demo-site/data/ecommerce-showcase.{json,js}. "
            "All inputs are local evidence; timestamps in the output are copied, never invented."
        )
    )
    parser.add_argument("--repo-root", default=None, help="repository root (default: inferred from this script)")
    parser.add_argument("--evidence-root", default=None, help="evidence root (default: <repo>/artifacts/ecommerce-showcase)")
    parser.add_argument("--out-dir", default=None, help="output directory (default: <repo>/demo-site/data)")
    for act_id in ["master"] + ACT_ORDER:
        parser.add_argument(
            f"--{act_id}-run",
            default=None,
            help=f"run directory name/path for {act_id} (default: {DEFAULT_RUNS[act_id]})",
        )
    parser.add_argument("--repeat-master-run", default=DEFAULT_REPEAT_MASTER, help="independent repeat of the full master run (or 'none')")
    parser.add_argument("--earlier-ingress-run", default=DEFAULT_EARLIER_INGRESS, help="earlier standalone ingress A/B run (or 'none')")
    parser.add_argument("--failure-run", action="append", default=None, help="PITR failure run directory; repeat for each (default: two preserved failed runs)")
    parser.add_argument("--recording", default="auto", help="'auto' (newest valid recording_*), 'none', a directory name, or a path")
    parser.add_argument("--require-recording", action="store_true", help="fail if no valid recording is found")
    parser.add_argument("--max-frames", type=int, default=14, help="max clean frames embedded in site data (default: 14; raw ANSI/frames.json keep more)")
    parser.add_argument("--generated-at", default=None, help="explicit generatedAt timestamp (for reproducible output)")
    parser.add_argument("--deterministic", action="store_true", help="use the master finishedAt as generatedAt")
    return parser


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        if args.max_frames < 2:
            raise DataError("--max-frames must be >= 2")
        data = build_data(args)
        repo_root = Path(args.repo_root).resolve() if args.repo_root else REPO_ROOT
        out_dir = Path(args.out_dir).resolve() if args.out_dir else repo_root / "demo-site" / "data"
        json_path, js_path, json_bytes, js_bytes = write_outputs(data, out_dir)
    except DataError as exc:
        print(f"[ecommerce-site-data] VALIDATION FAILED: {exc}", file=sys.stderr)
        return 1
    rec = data.get("recording")
    print(f"[ecommerce-site-data] schema={data['schema']} generatedAt={data['generatedAt']}")
    print(
        "[ecommerce-site-data] primary: "
        + f"master {data['master']['runId']} {data['master']['checksPassed']}/{data['master']['checksTotal']} PASS "
        + f"({data['master']['durationMs'] / 1000:.2f} s); 6/6 acts PASS"
    )
    print(
        "[ecommerce-site-data] numbers: "
        + f"live {data['live']['checksPassed']}/{data['live']['checksTotal']} walls {[t['wallMs'] for t in data['scale']['tiers']]} ms; "
        + f"fault {data['fault']['checksPassed']}/{data['fault']['checksTotal']} commit={data['fault']['convergence']['commit']}; "
        + f"pitr {data['pitr']['checksPassed']}/{data['pitr']['checksTotal']} restore={data['pitr']['restored']['count']} rows; "
        + f"ingress {data['ingress']['checksPassed']}/{data['ingress']['checksTotal']} directionStable={data['ingress']['directionStable']}; "
        + f"http {data['http']['checksPassed']}/{data['http']['checksTotal']}"
    )
    if rec is None:
        print("[ecommerce-site-data] recording: none embedded (replay falls back to a placeholder)")
    else:
        print(
            f"[ecommerce-site-data] recording: {rec['recordingId']} live={rec['liveRunId']} "
            f"frames embedded={rec['embeddedFrameCount']} saved={rec['savedFrameCount']} distinct={rec['totalDistinctFrames']} "
            f"duration={rec['durationSeconds']:.2f} s progress={rec['progress']['first']}..{rec['progress']['last']}"
        )
    print(f"[ecommerce-site-data] wrote {json_path} ({json_bytes} bytes)")
    print(f"[ecommerce-site-data] wrote {js_path} ({js_bytes} bytes)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
