#!/usr/bin/env python3
"""E-commerce showcase Act 4/6: daily reconciliation + "wrong batch -> PITR restore".

Python 3 standard library only.  The orchestrator drives the real binaries in
``build-linux/bin`` (bustub-replica, bustub-sql-client, raftctl, bustub-pitr)
and reuses the verified helper functions of ``ecommerce_startup_smoke.py`` and
the verified PITR workflow of ``scripts/demo/showcase_system.sh`` act 4 /
``scripts/linux/verify_pitr.sh`` (snapshot -> file:// archive -> WAL archive
seed + --archive-now -> bustub-pitr restore --target-index -> restored node).

Scenario (seed 20261226, profile smoke; deterministic 160-event prefix of the
220-event plan -- see "Why a 160-event prefix" below):

  1. Generate plan.csv / expected_ledger.json (220 events, net 1,473,623) and
     derive the PITR subset: the first 160 planned events by event_id
     (event_id 1..160; net 982,345; refunds 14 / -10,326).
  2. Start a fresh local 3-node cluster with archive enabled; CREATE TABLE once.
  3. Load the first 155 subset events; wait until all nodes converge.
  4. ``raftctl --snapshot`` (snapshot index = CREATE index + 155); wait for the
     ArchiveCoordinator to upload that generation to the file:// object store
     and cross-check MANIFEST / ARCHIVE_META / state.bin.
  5. Load the remaining 5 subset events -> baseline 160 events; reconcile
     COUNT / SUM(amount) / SUM(event_id) / SUM(order_id) / refunds plus
     per-kind and per-channel aggregates and the full ordered row set against
     the recomputed subset ledger.
  6. Insert 5 erroneous events (ids 9001..9005, outside the plan, unique PKs)
     after the snapshot -> DB now holds 165 events (wrong totals recorded).
  7. Stop the cluster; seed the leader's real WAL segments + timeline into its
     archive-dir and run ``--archive-now`` to upload them to file://.
  8. ``bustub-pitr restore --target-index <snapshot + 5>``: the snapshot holds
     155 events, WAL is replayed to 160 (the 5 legitimate tail events), and
     the 5 wrong-batch records are truncated.  Start the restored directory as
     a standalone node with its own data dir/ports and query it with the real
     SQL client: 160 events, exact subset ledger totals and row set, wrong ids
     absent.
  9. Restart the original cluster from its own data dirs: it still holds 165
     events (PITR did not roll the original cluster back in place).
 10. Stop everything, verify no processes/ports/temp dirs remain (unless
     --keep), and write pitr_summary.json / pitr_report.md + raw evidence.

Design note 1 -- why the snapshot is taken before the end of the baseline:
``bustub-pitr restore --target-index N`` selects the newest archived snapshot
with index <= N and requires N > snapshot index (otherwise exit 4
``target<=snapshot``; restoring exactly to a snapshot is the separate
``--snapshot-index`` snapshot-only mode).  Taking the snapshot at the very end
of the baseline would therefore not allow a WAL-replaying restore to the
baseline.  Loading 155 events, snapshotting, then loading the last 5
legitimate events makes the target index a genuine ``snapshot+truncated_wal``
restore: 5 legitimate WAL records are replayed and the 5 wrong-batch records
after the target are truncated.

Design note 2 -- why a 160-event prefix instead of the full 220-event plan:
the full-plan attempt was executed first (evidence kept under
``artifacts/ecommerce-showcase/pitr_20261226_114411`` and ``pitr_20261226_115057``):
all live-cluster checks passed (98/99, 220-event baseline at index 222, wrong
batch at index 227, 27/27 queries per phase), but ``bustub-replica
--archive-now`` aborted with ``bustub::Exception: Tuple ID out of range``
while reopening the 215-row snapshot.  A standalone probe showed the same
build's SQL snapshot restore / WAL tail apply works up to ~184-186 rows in
``order_events`` and fails at ~188+ rows (one BusTub table-heap page), so a
restored database with all 220 rows cannot start without core changes.  This
script therefore runs the PITR act on the deterministic 160-row prefix
(snapshot 155 rows; wrong state 165 rows), well inside the verified restore
boundary.  The full 220-event plan and ledger are still generated and checked.

This is a small functional recovery demonstration on one WSL2 host, not a
benchmark.  Exit code 0 iff every check passes.
"""

from __future__ import annotations

import argparse
import csv
import hashlib
import importlib.util
import json
import os
import platform
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zlib
from datetime import datetime
from pathlib import Path

sys.dont_write_bytecode = True  # importing the smoke helper must not dirty scripts/demo

SCRIPT_PATH = Path(__file__).resolve()
ROOT = SCRIPT_PATH.parents[2]
SMOKE_PATH = SCRIPT_PATH.with_name("ecommerce_startup_smoke.py")
DEFAULT_OUT_ROOT = ROOT / "artifacts" / "ecommerce-showcase"
RAFTCTL_BIN = ROOT / "build-linux" / "bin" / "raftctl"
PITR_BIN = ROOT / "build-linux" / "bin" / "bustub-pitr"

SCHEMA = "ecommerce-pitr-showcase/1"
PROFILE = "smoke"
DEFAULT_SEED = 20261226
DEFAULT_TIMEOUT_SECONDS = 180.0
ARCHIVE_PREFIX = "ecommerce-pitr"
TAIL_EVENTS = 5  # legitimate events loaded AFTER the snapshot, replayed from WAL
RESTORE_EVENT_COUNT = 160  # deterministic prefix of the 220-event plan used for the PITR act
SNAPSHOT_PREFIX_EVENTS = RESTORE_EVENT_COUNT - TAIL_EVENTS  # 155 rows in the snapshot

# Verified smoke-profile ledger for seed 20261226 (checked against model output).
VERIFIED_ROW_COUNT = 220
VERIFIED_REFUND_COUNT = 20
VERIFIED_TOTALS = {
    "count": 220,
    "gross_amount": 1502070,
    "refund_amount": -28447,
    "net_amount": 1473623,
    "event_id_sum": 24310,
    "order_id_sum": 23104,
}

# Verified expected aggregates for the first 160 plan rows (seed 20261226),
# recomputed from plan.csv by expected_from_rows() and checked at startup.
VERIFIED_SUBSET = {
    "count": 160,
    "gross_amount": 992671,
    "refund_amount": -10326,
    "net_amount": 982345,
    "event_id_sum": 12880,
    "order_id_sum": 12154,
    "refund_count": 14,
    "by_kind": {
        "1": {"count": 14, "amount": 71744},
        "2": {"count": 119, "amount": 327254},
        "3": {"count": 7, "amount": 172495},
        "4": {"count": 6, "amount": 421178},
        "5": {"count": 14, "amount": -10326},
    },
    "by_channel": {
        "1": {"count": 68, "amount": 262736},
        "2": {"count": 47, "amount": 242522},
        "3": {"count": 32, "amount": 172518},
        "4": {"count": 13, "amount": 304569},
    },
}

# Erroneous batch: unique event_ids/order_ids outside the plan, valid integer
# columns, one negative refund-like row.  Deliberately violates the model's
# referential rule (refunds must point at an earlier order) -- the DB table has
# no foreign keys, so SQL accepts it and the damage is only visible against the
# expected ledger.  PKs are unique, so no duplicate-PK fence is triggered.
WRONG_EVENTS = (
    (9001, 9101, 1, 1, 99999),
    (9002, 9102, 1, 2, 88888),
    (9003, 9103, 5, 3, -77777),
    (9004, 9104, 2, 4, 12345),
    (9005, 9105, 1, 1, 54321),
)

LIMITATIONS = (
    "Row-capacity limit of this build (no core changes made): the PITR act uses the deterministic first 160 events of the 220-event smoke plan (event_id 1..160), not all 220. The full-plan attempt (artifacts/ecommerce-showcase/pitr_20261226_114411, pitr_20261226_115057) passed all live-cluster checks (98/99: baseline 220 events, wrong batch 225 events, 27/27 queries per phase) but `bustub-replica --archive-now` aborted with `bustub::Exception: Tuple ID out of range` when reopening the 215-row snapshot. Standalone probes showed SQL snapshot restore / WAL tail apply works up to ~186 rows and fails at ~188+ rows in order_events (one BusTub table-heap page); restoring a 220-row database is therefore not possible through the verified flow without changing core source. The 160-row subset (snapshot 155 rows, wrong state 165 rows) stays well inside that boundary.",
    "PITR produces a restored node/database from the archived snapshot + WAL at the target index; it is not an in-place rollback of the original cluster. The original cluster was restarted from its own data dirs and still held the wrong batch (165 events).",
    "The snapshot is taken after 155 subset events; the target index is 5 logical records later (the last 5 legitimate subset events replayed from WAL, wrong-state index = target + 5). This split is required because `--target-index` must be greater than the snapshot index (exit 4 otherwise; snapshot-only restore uses `--snapshot-index`).",
    "Small WAL never reaches the 64 MiB rotation threshold, so the verified workflow copies the stopped leader's real WAL segments + timeline into its archive-dir (GC semantics) and then runs the production `--archive-now` upload path. The archived objects are real, not mocked; runtime WAL auto-archival is not exercised.",
    "Single-host WSL2, three local replica processes, one Raft cluster, no concurrent writers while snapshotting/archiving/restoring, no fault injection, 160 planned subset events + 5 wrong events. Each write and each check query is one sequential bustub-sql-client process (no duplicate-PK writes, no write retries). Timings describe this run only and are not performance claims.",
    "SQL subset is the verified demo subset (single- and multi-column INSERT, COUNT/SUM/WHERE/GROUP BY/ORDER BY); no generic transactions or foreign keys. A duplicate PRIMARY KEY INSERT with a new request fences a node, so inserts are strictly sequential, never retried, and the wrong batch uses unique IDs.",
    "PITR_INFO `state_machine=kv` is tool metadata only (bustub-pitr accepts kv|log); the restored bytes were produced by the SQL state machine and the restored node is started with `bustub-replica`, like the verified scripts.",
    "PITR restores to a Raft index, not a business timestamp; no `--target-time` resolution is exercised.",
)


def _load_smoke_module():
    spec = importlib.util.spec_from_file_location("ecommerce_startup_smoke", SMOKE_PATH)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"cannot load helper module {SMOKE_PATH}")
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


s = _load_smoke_module()


class ScenarioAbort(RuntimeError):
    """Raised when a critical step fails; evidence is still written."""


# ── Small utilities ─────────────────────────────────────────────────────────
def now_iso():
    return datetime.now().astimezone().isoformat(timespec="seconds")


def emit(args, text=""):
    print(text, file=sys.stderr if args.ci else sys.stdout, flush=True)


def sha256_hex(text_or_bytes):
    data = text_or_bytes.encode("utf-8") if isinstance(text_or_bytes, str) else text_or_bytes
    return hashlib.sha256(data).hexdigest()


def append_jsonl(path, records):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, "a", encoding="utf-8", newline="\n") as fh:
        for rec in records:
            fh.write(json.dumps(rec, ensure_ascii=False) + "\n")


def parse_kv(path):
    fields = {}
    path = Path(path)
    if not path.is_file():
        return fields
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        if "=" in line:
            key, value = line.split("=", 1)
            fields[key.strip()] = value.strip()
    return fields


def parse_raw_gauge(text, name):
    """Read a single Prometheus gauge from raw /metrics text (smoke helper covers only its METRIC_NAMES)."""
    match = re.search(r"^" + re.escape(name) + r"(?:\{[^}]*\})?\s+(\S+)\s*$", text or "", re.MULTILINE)
    if not match:
        return None
    try:
        number = float(match.group(1))
    except ValueError:
        return None
    return int(number) if number.is_integer() else number


def add_check(checks, name, ok, detail="", expected=None, actual=None):
    return s.add_check(checks, name, ok, detail=detail, expected=expected, actual=actual)


def ensure(checks, name, ok, detail="", expected=None, actual=None):
    add_check(checks, name, ok, detail=detail, expected=expected, actual=actual)
    if not ok:
        raise ScenarioAbort(f"{name} failed: {detail}")
    return True


def record_phase(timings, name, started_at, t0, **extra):
    entry = {
        "phase": name,
        "started_at": started_at,
        "finished_at": now_iso(),
        "duration_ms": round((time.monotonic() - t0) * 1000, 1),
    }
    entry.update(extra)
    timings.append(entry)
    return entry


def make_run_dir(out_root):
    out_root.mkdir(parents=True, exist_ok=True)
    for _ in range(20):
        stamp = datetime.now().astimezone().strftime("%Y%m%d_%H%M%S")
        run_dir = out_root / f"pitr_{stamp}"
        try:
            run_dir.mkdir(parents=True, exist_ok=False)
            return run_dir, stamp
        except FileExistsError:
            time.sleep(1.0)
    raise RuntimeError(f"could not allocate a unique pitr_<timestamp> directory under {out_root}")


# ── Process / SQL helpers ───────────────────────────────────────────────────
def run_sql_raw(ports, sql, timeout):
    """Run one statement through the real bustub-sql-client; never retried."""
    cmd = [
        str(s.SQL_CLIENT_BIN),
        "--ports",
        ",".join(str(p) for p in ports),
        "--sql",
        sql,
    ]
    t0 = time.monotonic()
    timed_out = False
    try:
        cp = subprocess.run(
            cmd,
            cwd=str(ROOT),
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=float(timeout),
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        returncode, stdout, stderr = cp.returncode, cp.stdout or "", cp.stderr or ""
    except subprocess.TimeoutExpired as exc:
        timed_out = True
        returncode = None
        stdout = exc.stdout or ""
        stderr = exc.stderr or ""
        if isinstance(stdout, bytes):
            stdout = stdout.decode("utf-8", errors="replace")
        if isinstance(stderr, bytes):
            stderr = stderr.decode("utf-8", errors="replace")
    return {
        "command": cmd,
        "returncode": returncode,
        "timed_out": timed_out,
        "duration_ms": round((time.monotonic() - t0) * 1000, 1),
        "stdout": stdout,
        "stderr": stderr,
    }


def run_tool(cmd, out_dir, slug, timeout):
    """Run a tool, log stdout/stderr to files, and write a JSON record."""
    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    rec = s.run_logged_command(
        [str(part) for part in cmd],
        out_dir / f"{slug}.stdout",
        out_dir / f"{slug}.stderr",
        timeout=float(timeout),
    )
    rec["label"] = slug
    s.write_json(out_dir / f"{slug}.json", rec)
    return rec


def parse_int_rows(rec, ncols):
    if not s.sql_output_ok(rec):
        return None, (
            f"sql client not ok: rc={rec.get('returncode')} timed_out={rec.get('timed_out')} "
            f"stdout={s.clip(rec.get('stdout', ''), 160)!r}"
        )
    lines = [line.strip() for line in (rec.get("stdout") or "").splitlines() if line.strip()]
    payload = lines[:-1]
    rows = []
    for idx, line in enumerate(payload, start=1):
        parts = line.split()
        if len(parts) != ncols:
            return None, f"row {idx}: expected {ncols} columns, got {len(parts)}: {line!r}"
        try:
            rows.append(tuple(int(part) for part in parts))
        except ValueError:
            return None, f"row {idx}: non-integer token: {line!r}"
    return rows, ""


def insert_rows(raft_ports, rows, timeout, phase, start_ordinal):
    """Sequential INSERTs through the real SQL client; stop at first failure."""
    records = []
    failure = None
    for offset, row in enumerate(rows):
        event_id, order_id, order_kind, channel, amount = row
        sql = f"INSERT INTO order_events VALUES ({event_id}, {order_id}, {order_kind}, {channel}, {amount});"
        rec = run_sql_raw(raft_ports, sql, timeout)
        ok = bool(s.sql_output_ok(rec) and not rec["timed_out"] and rec.get("returncode") == 0)
        record = {
            "phase": phase,
            "ordinal": start_ordinal + offset,
            "event_id": event_id,
            "row": [event_id, order_id, order_kind, channel, amount],
            "sql": sql,
            "returncode": rec["returncode"],
            "timed_out": rec["timed_out"],
            "duration_ms": rec["duration_ms"],
            "stdout": rec["stdout"],
            "stderr": rec["stderr"],
            "ok": ok,
        }
        if not ok:
            record["failure"] = (
                f"rc={rec['returncode']} timed_out={rec['timed_out']} "
                f"stdout={s.clip(rec['stdout'], 200)!r} stderr={s.clip(rec['stderr'], 200)!r}"
            )
        records.append(record)
        if not ok:
            failure = record
            break  # never retry a write whose outcome is unknown / failed
    return records, failure


def wrong_batch_sql(rows):
    lines = [
        "-- Erroneous batch inserted AFTER the snapshot and AFTER the planned baseline.",
        "-- event_ids 9001..9005 are outside plan.csv; PKs are unique so the table accepts them.",
        "-- They inflate COUNT / net amount / sums and must be absent from the restored target.",
    ]
    for event_id, order_id, order_kind, channel, amount in rows:
        lines.append(
            f"INSERT INTO order_events VALUES ({event_id}, {order_id}, {order_kind}, {channel}, {amount});"
        )
    return "\n".join(lines) + "\n"


# ── Expected ledger helpers ─────────────────────────────────────────────────
def expected_from_rows(rows):
    """Recompute the reconciliation ledger for an ordered list of plan rows."""
    expected = {
        "count": len(rows),
        "net_amount": 0,
        "event_id_sum": 0,
        "order_id_sum": 0,
        "refund_count": 0,
        "refund_amount": 0,
        "by_kind": {},
        "by_channel": {},
    }
    for event_id, order_id, order_kind, channel, amount in rows:
        expected["net_amount"] += amount
        expected["event_id_sum"] += event_id
        expected["order_id_sum"] += order_id
        if order_kind == 5:
            expected["refund_count"] += 1
            expected["refund_amount"] += amount
        for group, key in (("by_kind", str(order_kind)), ("by_channel", str(channel))):
            entry = expected[group].setdefault(key, {"count": 0, "amount": 0})
            entry["count"] += 1
            entry["amount"] += amount
    expected["by_kind"] = {key: expected["by_kind"][key] for key in sorted(expected["by_kind"], key=int)}
    expected["by_channel"] = {
        key: expected["by_channel"][key] for key in sorted(expected["by_channel"], key=int)
    }
    return expected


def gross_amount(rows):
    return sum(row[4] for row in rows if row[4] > 0)


def expected_with_wrong(base, wrong_rows):
    expected = json.loads(json.dumps(base))
    for event_id, order_id, order_kind, channel, amount in wrong_rows:
        expected["count"] += 1
        expected["net_amount"] += amount
        expected["event_id_sum"] += event_id
        expected["order_id_sum"] += order_id
        if order_kind == 5:
            expected["refund_count"] += 1
            expected["refund_amount"] += amount
        kind_key = str(order_kind)
        channel_key = str(channel)
        expected["by_kind"].setdefault(kind_key, {"count": 0, "amount": 0})
        expected["by_kind"][kind_key]["count"] += 1
        expected["by_kind"][kind_key]["amount"] += amount
        expected["by_channel"].setdefault(channel_key, {"count": 0, "amount": 0})
        expected["by_channel"][channel_key]["count"] += 1
        expected["by_channel"][channel_key]["amount"] += amount
    return expected


# ── Query suites / probes ───────────────────────────────────────────────────
def _setter(observed, *path):
    def apply(value):
        target = observed
        for key in path[:-1]:
            target = target[key]
        target[path[-1]] = value

    return apply


def run_query_suite(phase, ports, sql_root, query_root, expected, checks, timeout, expected_rows):
    """Reconcile the DB reached through ``ports`` against ``expected``.

    Scalar totals/refunds + per-kind/per-channel COUNT & SUM via WHERE, the same
    aggregates via GROUP BY, and the full ordered five-column row set.
    """
    suite_dir = Path(sql_root) / phase
    suite_dir.mkdir(parents=True, exist_ok=True)
    query_root = Path(query_root)
    records = []

    observed = {
        "count": None,
        "net_amount": None,
        "event_id_sum": None,
        "order_id_sum": None,
        "refund_count": None,
        "refund_amount": None,
        "by_kind": {},
        "by_channel": {},
    }

    scalar_specs = [
        ("count", "SELECT COUNT(*) FROM order_events;", expected["count"], _setter(observed, "count")),
        ("sum_amount", "SELECT SUM(amount) FROM order_events;", expected["net_amount"], _setter(observed, "net_amount")),
        ("sum_event_id", "SELECT SUM(event_id) FROM order_events;", expected["event_id_sum"], _setter(observed, "event_id_sum")),
        ("sum_order_id", "SELECT SUM(order_id) FROM order_events;", expected["order_id_sum"], _setter(observed, "order_id_sum")),
        ("refund_count", "SELECT COUNT(*) FROM order_events WHERE order_kind=5;", expected["refund_count"], _setter(observed, "refund_count")),
        ("refund_amount", "SELECT SUM(amount) FROM order_events WHERE order_kind=5;", expected["refund_amount"], _setter(observed, "refund_amount")),
    ]
    for kind in sorted(expected["by_kind"], key=lambda key: int(key)):
        out_kind = int(kind)
        entry = expected["by_kind"][kind]
        scalar_specs.append(
            (
                f"kind_{kind}_count",
                f"SELECT COUNT(*) FROM order_events WHERE order_kind={out_kind};",
                entry["count"],
                _setter(observed, "by_kind", kind, "count"),
            )
        )
        scalar_specs.append(
            (
                f"kind_{kind}_amount",
                f"SELECT SUM(amount) FROM order_events WHERE order_kind={out_kind};",
                entry["amount"],
                _setter(observed, "by_kind", kind, "amount"),
            )
        )
        observed["by_kind"].setdefault(kind, {"count": None, "amount": None})
    for channel in sorted(expected["by_channel"], key=lambda key: int(key)):
        out_channel = int(channel)
        entry = expected["by_channel"][channel]
        scalar_specs.append(
            (
                f"channel_{channel}_count",
                f"SELECT COUNT(*) FROM order_events WHERE channel={out_channel};",
                entry["count"],
                _setter(observed, "by_channel", channel, "count"),
            )
        )
        scalar_specs.append(
            (
                f"channel_{channel}_amount",
                f"SELECT SUM(amount) FROM order_events WHERE channel={out_channel};",
                entry["amount"],
                _setter(observed, "by_channel", channel, "amount"),
            )
        )
        observed["by_channel"].setdefault(channel, {"count": None, "amount": None})

    def save_query(label, sql, rec, expected_value, actual, ok, reason, extra=None):
        record = {
            "label": label,
            "phase": phase,
            "sql": sql,
            "returncode": rec["returncode"],
            "rc": rec["returncode"],
            "timed_out": rec["timed_out"],
            "duration_ms": rec["duration_ms"],
            "stdout": rec["stdout"],
            "stderr": rec["stderr"],
            "stdout_path": str(suite_dir / f"{label}.stdout"),
            "stderr_path": str(suite_dir / f"{label}.stderr"),
            "meta_path": str(suite_dir / f"{label}.json"),
            "expected": expected_value,
            "actual": actual,
            "parse_reason": reason,
            "ok": bool(ok),
        }
        if extra:
            record.update(extra)
        s.write_text(suite_dir / f"{label}.stdout", rec["stdout"])
        s.write_text(suite_dir / f"{label}.stderr", rec["stderr"])
        s.write_json(suite_dir / f"{label}.json", record)
        records.append(record)
        return record

    qnum = 0
    passed = 0
    failed = []
    for slug, sql, expected_value, setter in scalar_specs:
        qnum += 1
        label = f"{qnum:02d}_{slug}"
        rec = run_sql_raw(ports, sql, timeout)
        valid, parsed, reason = s.sql_numeric_result(rec)
        ok = bool(valid and parsed == expected_value and s.sql_output_ok(rec))
        setter(parsed if valid else None)
        save_query(
            label,
            sql,
            rec,
            expected_value,
            parsed if valid else None,
            ok,
            reason,
            {"parsed_value": parsed, "parse_valid": valid},
        )
        add_check(
            checks,
            f"{phase}.{slug}",
            ok,
            detail=(
                f"sql={sql!r} rc={rec['returncode']} timed_out={rec['timed_out']} "
                f"stdout={s.clip(rec['stdout'], 200)!r} parsed={parsed!r} {reason}"
            ),
            expected=expected_value,
            actual=parsed if valid else None,
        )
        if ok:
            passed += 1
        else:
            failed.append(f"{phase}.{slug}")

    # GROUP BY checks (output order is not guaranteed; compare as maps).
    for group_key, column, check_slug in (
        ("by_kind", "order_kind", "group_by_kind"),
        ("by_channel", "channel", "group_by_channel"),
    ):
        qnum += 1
        slug = check_slug
        label = f"{qnum:02d}_{slug}"
        sql = f"SELECT {column}, COUNT(*), SUM(amount) FROM order_events GROUP BY {column};"
        rec = run_sql_raw(ports, sql, timeout)
        rows_parsed, reason = parse_int_rows(rec, 3)
        expected_group = {
            str(key): {"count": entry["count"], "amount": entry["amount"]}
            for key, entry in expected[group_key].items()
        }
        parsed = None
        ok = False
        if rows_parsed is not None:
            parsed = {}
            reason = ""
            for row in rows_parsed:
                key = str(row[0])
                if key in parsed:
                    reason = f"duplicate group key {key}"
                    break
                parsed[key] = {"count": row[1], "amount": row[2]}
            else:
                ok = parsed == expected_group
                if not ok:
                    reason = f"group mismatch: parsed={parsed} expected={expected_group}"
        if ok:
            observed[group_key] = parsed
        elif parsed is not None:
            observed[group_key] = parsed
        save_query(
            label,
            sql,
            rec,
            expected_group,
            parsed,
            ok,
            reason,
            {"parsed_value": parsed, "parse_valid": rows_parsed is not None},
        )
        add_check(
            checks,
            f"{phase}.{slug}",
            ok,
            detail=f"sql={sql!r} rc={rec['returncode']} parsed={parsed!r} {reason}",
            expected=expected_group,
            actual=parsed,
        )
        if ok:
            passed += 1
        else:
            failed.append(f"{phase}.{slug}")

    # Full ordered row-set comparison.
    qnum += 1
    slug = "rows_exact_match"
    label = f"{qnum:02d}_select_all_rows"
    sql = "SELECT event_id, order_id, order_kind, channel, amount FROM order_events ORDER BY event_id;"
    rec = run_sql_raw(ports, sql, timeout)
    rows_parsed, reason = parse_int_rows(rec, 5)
    expected_list = [list(row) for row in expected_rows]
    rows_observed = [list(row) for row in rows_parsed] if rows_parsed is not None else None
    ok = bool(rows_parsed is not None and rows_observed == expected_list)
    if rows_parsed is not None and not ok:
        reason = f"row set differs: observed {len(rows_observed)} rows, expected {len(expected_list)} rows"
    save_query(
        label,
        sql,
        rec,
        f"{len(expected_list)} rows (exact ordered row set)",
        {"rows": len(rows_observed)} if rows_parsed is not None else None,
        ok,
        reason,
        {"rows_sha256": sha256_hex(json.dumps(rows_observed, separators=(",", ":"))) if rows_observed is not None else None},
    )
    add_check(
        checks,
        f"{phase}.{slug}",
        ok,
        detail=(
            f"sql={sql!r} rc={rec['returncode']} observed_rows="
            f"{len(rows_observed) if rows_observed is not None else None} expected_rows={len(expected_list)} {reason}"
        ),
        expected=f"{len(expected_list)} rows exact",
        actual=f"{len(rows_observed) if rows_observed is not None else None} rows",
    )
    if ok:
        passed += 1
    else:
        failed.append(f"{phase}.{slug}")

    suite = {
        "phase": phase,
        "ports": list(ports),
        "expected": expected,
        "observed": observed,
        "queries": records,
        "queries_passed": passed,
        "queries_total": len(records),
        "all_ok": passed == len(records),
        "failed": failed,
        "rows_match": ok,
        "rows_observed": rows_observed,
        "rows_expected": expected_list,
        "rows_sha256": sha256_hex(json.dumps(rows_observed, separators=(",", ":"))) if rows_observed is not None else None,
        "rows_expected_sha256": sha256_hex(json.dumps(expected_list, separators=(",", ":"))),
        "rows_file": str(suite_dir / f"{label}.stdout"),
    }
    s.write_json(query_root / f"{phase}.json", suite)
    return suite


def run_scalar_probes(tag, ports, probes, sql_root, query_root, checks, timeout, check_prefix):
    """Run single-integer SELECT probes; ``probes`` = [(slug, sql, expected)]."""
    out_dir = Path(sql_root) / tag
    out_dir.mkdir(parents=True, exist_ok=True)
    records = []
    for idx, (slug, sql, expected_value) in enumerate(probes, start=1):
        label = f"{idx:02d}_{slug}"
        rec = run_sql_raw(ports, sql, timeout)
        valid, parsed, reason = s.sql_numeric_result(rec)
        ok = bool(valid and parsed == expected_value and s.sql_output_ok(rec))
        record = {
            "label": label,
            "tag": tag,
            "sql": sql,
            "returncode": rec["returncode"],
            "rc": rec["returncode"],
            "timed_out": rec["timed_out"],
            "duration_ms": rec["duration_ms"],
            "stdout": rec["stdout"],
            "stderr": rec["stderr"],
            "stdout_path": str(out_dir / f"{label}.stdout"),
            "stderr_path": str(out_dir / f"{label}.stderr"),
            "meta_path": str(out_dir / f"{label}.json"),
            "expected": expected_value,
            "actual": parsed if valid else None,
            "parsed_value": parsed,
            "parse_valid": valid,
            "parse_reason": reason,
            "ok": ok,
        }
        s.write_text(out_dir / f"{label}.stdout", rec["stdout"])
        s.write_text(out_dir / f"{label}.stderr", rec["stderr"])
        s.write_json(out_dir / f"{label}.json", record)
        records.append(record)
        add_check(
            checks,
            f"{check_prefix}.{slug}",
            ok,
            detail=(
                f"sql={sql!r} rc={rec['returncode']} timed_out={rec['timed_out']} "
                f"stdout={s.clip(rec['stdout'], 200)!r} parsed={parsed!r} {reason}"
            ),
            expected=expected_value,
            actual=parsed if valid else None,
        )
    s.write_json(
        Path(query_root) / f"{tag}.json",
        {"tag": tag, "ports": list(ports), "probes": records, "all_ok": all(r["ok"] for r in records)},
    )
    return records


# ── Cluster / node lifecycle ────────────────────────────────────────────────
def start_archive_cluster(run_dir, runtime_dir, raft_ports, metrics_ports, store_uri, prefix, state, log_prefix="node_"):
    """Start 3 archive-enabled nodes; modeled on smoke.start_cluster + lib_demo.start_node."""
    entries = []
    handles = []
    errors = []
    peers = ",".join(str(p) for p in raft_ports)
    nodes_dir = Path(run_dir) / "nodes"
    nodes_dir.mkdir(parents=True, exist_ok=True)
    for node_id in range(3):
        node_dir = Path(runtime_dir) / f"node_{node_id}"
        log_path = nodes_dir / f"{log_prefix}{node_id}.log"
        try:
            node_dir.mkdir(parents=True, exist_ok=True)
            (node_dir / "wal-archive").mkdir(parents=True, exist_ok=True)
            log_handle = open(log_path, "wb")
        except Exception as exc:
            errors.append({"node": node_id, "error": f"{type(exc).__name__}: {exc}"})
            continue
        handles.append(log_handle)
        cmd = [
            str(s.REPLICA_BIN),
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
            "--archive-dir",
            str(node_dir / "wal-archive"),
            "--object-store-uri",
            store_uri,
            "--archive-prefix",
            prefix,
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
        entry = {
            "node": node_id,
            "pid": proc.pid,
            "proc": proc,
            "command": cmd,
            "log_path": str(log_path),
            "term_sent": False,
            "kill_sent": False,
            "returncode": None,
        }
        entries.append(entry)
        state["entries"].append(entry)
    state["handles"].extend(handles)
    return entries, handles, errors


def start_restored_node(run_dir, restore_dir, port, metrics_port, state):
    """Start the PITR output directory as a standalone bustub-replica (SQL)."""
    restore_dir = Path(restore_dir)
    (restore_dir / "db").mkdir(parents=True, exist_ok=True)
    log_path = Path(run_dir) / "nodes" / "restored_node.log"
    log_handle = open(log_path, "wb")
    cmd = [
        str(s.REPLICA_BIN),
        "--id",
        "0",
        "--port",
        str(port),
        "--peers",
        str(port),
        "--metrics-port",
        str(metrics_port),
        "--db",
        str(restore_dir / "db" / "bustub.db"),
        "--raft-data",
        str(restore_dir / "raft"),
        "--snapshot-dir",
        str(restore_dir / "snap"),
        "--hard-state",
        str(restore_dir / "hard_state.bin"),
        "--wait-ms",
        "15000",
        "--serve",
    ]
    proc = subprocess.Popen(
        cmd,
        cwd=str(ROOT),
        stdin=subprocess.DEVNULL,
        stdout=log_handle,
        stderr=subprocess.STDOUT,
        close_fds=True,
    )
    entry = {
        "node": "restored",
        "pid": proc.pid,
        "proc": proc,
        "command": cmd,
        "log_path": str(log_path),
        "term_sent": False,
        "kill_sent": False,
        "returncode": None,
    }
    state["entries"].append(entry)
    state["handles"].append(log_handle)
    return entry


def wait_for_ready(metrics_port, timeout, proc=None):
    deadline = time.monotonic() + float(timeout)
    last = {"status": None, "body": "", "error": "not polled"}
    while time.monotonic() < deadline:
        if proc is not None and proc.poll() is not None:
            return last, proc.poll()
        resp = s.http_get(f"http://127.0.0.1:{metrics_port}/readyz", timeout=1.0)
        last = resp
        if resp["status"] == 200 and (resp["body"] or "").strip() == "ready":
            return resp, None
        time.sleep(0.15)
    return last, proc.poll() if proc is not None else None


def stop_and_verify(entries, handles, ports, runtime_dir, label, timeout=5.0):
    """Stop node entries, close logs, and verify processes/ports are gone."""
    s.stop_process_set(entries, s.SHUTDOWN_GRACE_SECONDS)
    for handle in handles:
        try:
            handle.close()
        except Exception:
            pass
    leftover = s.find_own_replica_pids(str(runtime_dir))
    open_ports = s.wait_for_ports_closed(list(ports), timeout)
    stopped = all(entry["proc"].poll() is not None for entry in entries)
    return {
        "label": label,
        "nodes_stopped": stopped,
        "returncodes": [entry["proc"].poll() for entry in entries],
        "leftover_processes": leftover,
        "open_ports": open_ports,
        "ports_closed": len(open_ports) == 0,
        "ok": bool(stopped and not leftover and not open_ports),
    }


# ── Snapshot / archive helpers (ported from lib_demo.sh) ────────────────────
def read_hst1(path):
    data = Path(path).read_bytes()
    if len(data) != 20:
        raise ValueError(f"bad HST1 size {len(data)} != 20")
    magic, version = struct.unpack_from("<IB", data, 0)
    term, voted_for, crc = struct.unpack_from("<III", data, 8)
    if magic != 0x31545348 or version != 1:
        raise ValueError(f"bad HST1 magic/version: magic=0x{magic:08x} version={version}")
    if (zlib.crc32(data[:16]) & 0xFFFFFFFF) != crc:
        raise ValueError("bad HST1 crc")
    return {
        "bytes": len(data),
        "term": term,
        "voted_for": voted_for,
        "voted_for_signed": -1 if voted_for == 0xFFFFFFFF else voted_for,
    }


def wait_archived_snapshot(gen_dir, timeout_s):
    t0 = time.monotonic()
    gen_dir = Path(gen_dir)
    while time.monotonic() - t0 < timeout_s:
        if all((gen_dir / name).is_file() for name in ("MANIFEST", "state.bin", "ARCHIVE_META")):
            return True, round((time.monotonic() - t0) * 1000, 1)
        time.sleep(0.1)
    return False, round((time.monotonic() - t0) * 1000, 1)


def verify_archive_meta(gen_dir):
    gen_dir = Path(gen_dir)
    errors = []
    manifest = parse_kv(gen_dir / "MANIFEST")
    archive = parse_kv(gen_dir / "ARCHIVE_META")
    state = (gen_dir / "state.bin").read_bytes()
    if manifest.get("last_index") != archive.get("index"):
        errors.append(f"index mismatch manifest={manifest.get('last_index')!r} archive={archive.get('index')!r}")
    if manifest.get("last_term") != archive.get("term"):
        errors.append(f"term mismatch manifest={manifest.get('last_term')!r} archive={archive.get('term')!r}")
    try:
        bytes_ok = int(manifest.get("state_bytes", -1)) == len(state) == int(archive.get("bytes", -2))
    except ValueError:
        bytes_ok = False
    if not bytes_ok:
        errors.append(
            f"state bytes mismatch manifest={manifest.get('state_bytes')!r} file={len(state)} archive={archive.get('bytes')!r}"
        )
    crc = f"{zlib.crc32(state) & 0xFFFFFFFF:08x}"
    if not (crc == manifest.get("state_crc") == archive.get("state_crc")):
        errors.append(
            f"state crc mismatch computed={crc} manifest={manifest.get('state_crc')!r} archive={archive.get('state_crc')!r}"
        )
    meta = {
        "index": manifest.get("last_index"),
        "term": manifest.get("last_term"),
        "bytes": len(state),
        "crc32": crc,
    }
    return not errors, errors, meta


def kv_int_check(checks, bucket, name, info, key, expected=None, min_value=None):
    raw = info.get(key)
    try:
        value = int(raw)
    except (TypeError, ValueError):
        value = None
    if expected is not None:
        ok = value == expected
        want = expected
    else:
        ok = value is not None and value >= min_value
        want = f">= {min_value}"
    add_check(checks, name, ok, detail=f"{name.rsplit('.', 1)[-1]}: {key}={raw!r} in {info.get('_path', 'metadata')}", expected=want, actual=value)
    bucket.append(ok)
    return value


# ── Main scenario ───────────────────────────────────────────────────────────
def run_scenario(args, run_dir, runtime_dir, checks, result, state):
    run_dir = Path(run_dir)
    runtime_dir = Path(runtime_dir)
    timings = result["timings"]

    # ---- 0) Environment ----------------------------------------------------
    emit(args, f"[pitr] run dir: {run_dir}")
    emit(args, f"[pitr] runtime dir: {runtime_dir}")
    started_at, t0 = now_iso(), time.monotonic()
    env = s.collect_environment()
    result["environment"] = env
    s.write_json(run_dir / "environment.json", env)
    binaries = {
        "bustub-replica": s.REPLICA_BIN,
        "bustub-sql-client": s.SQL_CLIENT_BIN,
        "raftctl": RAFTCTL_BIN,
        "bustub-pitr": PITR_BIN,
    }
    missing = [name for name, path in binaries.items() if not (path.is_file() and os.access(path, os.X_OK))]
    ensure(
        checks,
        "env.binaries_executable",
        not missing,
        detail=f"missing={missing}; binaries={ {k: str(v) for k, v in binaries.items()} }",
        expected="all four binaries executable",
        actual=missing or "all present",
    )
    ensure(
        checks,
        "env.platform_linux",
        platform.system() == "Linux",
        detail=f"platform={platform.system()} kernel={platform.release()}",
        expected="Linux (WSL2)",
        actual=platform.system(),
    )
    record_phase(timings, "setup", started_at, t0)

    # ---- 1) Model / plan ---------------------------------------------------
    started_at, t0 = now_iso(), time.monotonic()
    model = s.prepare_model(args, run_dir, checks)
    if model is None:
        raise ScenarioAbort("model preparation failed")
    ledger = model["expected"]
    plan_rows_map = model["plan_rows"]
    plan_rows = [list(plan_rows_map[event_id]) for event_id in sorted(plan_rows_map)]
    row_count = len(plan_rows)
    ensure(
        checks,
        "model.profile_and_row_count",
        model["profile"] == PROFILE and row_count == VERIFIED_ROW_COUNT and ledger["row_count"] == VERIFIED_ROW_COUNT,
        detail=f"profile={model['profile']} plan_rows={row_count} ledger.row_count={ledger.get('row_count')}",
        expected=f"smoke / {VERIFIED_ROW_COUNT} rows",
        actual=f"{model['profile']} / {row_count} rows",
    )
    ensure(
        checks,
        "model.totals_match_verified_ledger",
        ledger["totals"] == VERIFIED_TOTALS and ledger.get("refund_count") == VERIFIED_REFUND_COUNT and args.seed == DEFAULT_SEED,
        detail=(
            f"seed={args.seed} totals={ledger.get('totals')} refund_count={ledger.get('refund_count')} "
            f"(expected seed {DEFAULT_SEED}, totals {VERIFIED_TOTALS}, refund_count {VERIFIED_REFUND_COUNT})"
        ),
        expected={"seed": DEFAULT_SEED, "totals": VERIFIED_TOTALS, "refund_count": VERIFIED_REFUND_COUNT},
        actual={"seed": args.seed, "totals": ledger.get("totals"), "refund_count": ledger.get("refund_count")},
    )
    ensure(
        checks,
        "model.event_ids_unique_sequential",
        sorted(plan_rows_map) == list(range(1, row_count + 1)),
        detail=f"event_id range={min(plan_rows_map)}..{max(plan_rows_map)} unique={len(set(plan_rows_map))}",
        expected=f"1..{row_count} exactly once",
        actual=len(set(plan_rows_map)),
    )
    full_row_count = row_count
    ensure(
        checks,
        "model.restore_prefix_subset",
        full_row_count >= RESTORE_EVENT_COUNT
        and [row[0] for row in plan_rows[:RESTORE_EVENT_COUNT]] == list(range(1, RESTORE_EVENT_COUNT + 1)),
        detail=(
            f"PITR act uses the first {RESTORE_EVENT_COUNT} plan rows by event_id; "
            f"plan rows={full_row_count}"
        ),
        expected=f"event_id 1..{RESTORE_EVENT_COUNT} present in plan.csv order",
        actual=f"{plan_rows[0][0]}..{plan_rows[RESTORE_EVENT_COUNT - 1][0]}",
    )
    plan_rows = plan_rows[:RESTORE_EVENT_COUNT]
    row_count = len(plan_rows)
    subset_expected = expected_from_rows(plan_rows)
    subset_summary = {
        "count": subset_expected["count"],
        "gross_amount": gross_amount(plan_rows),
        "refund_amount": subset_expected["refund_amount"],
        "net_amount": subset_expected["net_amount"],
        "event_id_sum": subset_expected["event_id_sum"],
        "order_id_sum": subset_expected["order_id_sum"],
        "refund_count": subset_expected["refund_count"],
        "by_kind": subset_expected["by_kind"],
        "by_channel": subset_expected["by_channel"],
    }
    ensure(
        checks,
        "model.subset_ledger_matches_verified",
        subset_summary == VERIFIED_SUBSET and args.seed == DEFAULT_SEED,
        detail=(
            f"seed={args.seed}; recomputed subset ledger for plan rows 1..{RESTORE_EVENT_COUNT}: {subset_summary}"
        ),
        expected={"seed": DEFAULT_SEED, **VERIFIED_SUBSET},
        actual=subset_summary,
    )
    prefix_rows = plan_rows[:SNAPSHOT_PREFIX_EVENTS]
    tail_rows = plan_rows[SNAPSHOT_PREFIX_EVENTS:]
    wrong_rows = [list(row) for row in WRONG_EVENTS]
    baseline_expected = subset_expected
    wrong_expected = expected_with_wrong(baseline_expected, wrong_rows)
    wrong_index_delta = {
        "count": len(wrong_rows),
        "net_amount": sum(row[4] for row in wrong_rows),
        "event_id_sum": sum(row[0] for row in wrong_rows),
        "order_id_sum": sum(row[1] for row in wrong_rows),
        "refund_count": sum(1 for row in wrong_rows if row[2] == 5),
        "refund_amount": sum(row[4] for row in wrong_rows if row[2] == 5),
    }
    subset_csv_path = Path(model["plan_path"]).parent / "restore_subset_plan.csv"
    with open(subset_csv_path, "w", encoding="utf-8", newline="\n") as fh:
        writer = csv.writer(fh, lineterminator="\n")
        writer.writerow(s.PLAN_HEADER)
        writer.writerows(plan_rows)
    subset_ledger_path = Path(model["plan_path"]).parent / "restore_subset_ledger.json"
    subset_ledger_doc = {
        "profile": model["profile"],
        "seed": model["seed"],
        "source": "model/plan.csv",
        "definition": (
            f"first {RESTORE_EVENT_COUNT} rows of plan.csv ordered by event_id "
            f"(event_id 1..{RESTORE_EVENT_COUNT})"
        ),
        "event_id_range": [1, RESTORE_EVENT_COUNT],
        "row_count": row_count,
        "snapshot_prefix_events": len(prefix_rows),
        "tail_events": len(tail_rows),
        "expected": baseline_expected,
        "summary": subset_summary,
        "rows_sha256": sha256_hex(json.dumps(plan_rows, separators=(",", ":"))),
        "note": (
            "The full 220-event plan and ledger remain in model/plan.csv and model/expected_ledger.json. "
            "The PITR act uses this deterministic 160-event prefix because this build's BusTub SQL snapshot "
            "restore / WAL tail apply fails above ~186 rows in order_events (one table-heap page)."
        ),
    }
    s.write_json(subset_ledger_path, subset_ledger_doc)
    result["model"] = {
        "profile": model["profile"],
        "seed": model["seed"],
        "row_count": full_row_count,
        "plan_row_count": full_row_count,
        "restore_event_count": row_count,
        "snapshot_prefix_events": len(prefix_rows),
        "tail_events": len(tail_rows),
        "plan_path": model["plan_path"],
        "ledger_path": model["ledger_path"],
        "plan_sha256": model["plan_sha256"],
        "ledger_sha256": model["ledger_sha256"],
        "generation": model["generation"],
        "expected_totals": ledger["totals"],
        "expected_by_kind": ledger["by_kind"],
        "expected_by_channel": ledger["by_channel"],
        "full_expected_totals": ledger["totals"],
        "subset": {
            "definition": subset_ledger_doc["definition"],
            "event_id_range": [1, RESTORE_EVENT_COUNT],
            "plan_path": str(subset_csv_path),
            "ledger_path": str(subset_ledger_path),
            "summary": subset_summary,
            "expected": baseline_expected,
            "rows_sha256": subset_ledger_doc["rows_sha256"],
            "rows_sha256_note": "sha256 of compact JSON of [event_id, order_id, order_kind, channel, amount] rows",
        },
        "expected_totals_note": "expected_totals is the full 220-event ledger; PITR reconciliation uses subset.expected",
    }
    result["design"] = {
        "plan_row_count": full_row_count,
        "restore_event_count": row_count,
        "snapshot_prefix_events": len(prefix_rows),
        "tail_events": len(tail_rows),
        "wrong_events": wrong_rows,
        "wrong_expected_delta": wrong_index_delta,
        "subset_reason": (
            f"The PITR act uses the deterministic first {RESTORE_EVENT_COUNT} events of the 220-event smoke plan "
            "(event_id 1..160). This build's BusTub SQL snapshot restore / WAL tail apply throws 'Tuple ID out of "
            "range' or fences at ~188+ rows in order_events (one table-heap page); the full-plan attempt is kept "
            "under artifacts/ecommerce-showcase/pitr_20261226_114411 (98/99 checks, failing only at --archive-now "
            "on the 215-row snapshot). No core source was changed."
        ),
        "snapshot_split_reason": (
            "bustub-pitr --target-index must be > snapshot index (exit 4 otherwise). The snapshot is taken after "
            f"{len(prefix_rows)} subset events; the last {len(tail_rows)} legitimate events are replayed from WAL "
            "to reach the target index, and the wrong batch after the target is truncated."
        ),
    }
    emit(
        args,
        f"[pitr] model: profile={model['profile']} seed={model['seed']} plan_rows={full_row_count} "
        f"(full net={ledger['totals']['net_amount']}); PITR subset={row_count} events "
        f"(event_id 1..{row_count}, net={subset_expected['net_amount']}); "
        f"snapshot after {len(prefix_rows)} events, tail {len(tail_rows)}",
    )
    record_phase(timings, "model", started_at, t0)

    # ---- 2) Ports + cluster with archive enabled ---------------------------
    store_dir = runtime_dir / "objects"
    store_dir.mkdir(parents=True, exist_ok=True)
    store_uri = f"file://{store_dir}"
    result["archive"] = {
        "prefix": ARCHIVE_PREFIX,
        "object_store_uri": store_uri,
        "store_dir": str(store_dir),
        "runtime_root": str(runtime_dir),
    }
    sql_root = run_dir / "sql"
    query_root = run_dir / "queries"
    metrics_root = run_dir / "metrics"
    for directory in (sql_root, query_root, metrics_root, run_dir / "nodes", run_dir / "snapshot", run_dir / "archive", run_dir / "pitr"):
        directory.mkdir(parents=True, exist_ok=True)

    started_at, t0 = now_iso(), time.monotonic()
    ports = s.allocate_free_ports(8)
    ports_ok = len(ports) == 8 and len(set(ports)) == 8
    ensure(
        checks,
        "ports.allocated_unique",
        ports_ok,
        detail=f"ports={ports}",
        expected=8,
        actual=len(set(ports)),
    )
    raft_ports, metrics_ports = ports[:3], ports[3:6]
    extra_port, extra_mport = ports[6], ports[7]
    state["ports"] = list(ports)
    state["raft_ports"] = list(raft_ports) + [extra_port]
    state["metrics_ports"] = list(metrics_ports) + [extra_mport]
    result["ports"] = {
        "cluster_raft": raft_ports,
        "cluster_metrics": metrics_ports,
        "restored_raft": extra_port,
        "restored_metrics": extra_mport,
        "all": list(ports),
    }
    entries, handles, launch_errors = start_archive_cluster(
        run_dir, runtime_dir, raft_ports, metrics_ports, store_uri, ARCHIVE_PREFIX, state
    )
    ensure(
        checks,
        "cluster.nodes_started",
        len(entries) == 3 and not launch_errors,
        detail=(
            f"started={len(entries)}/3 launch_errors="
            f"{s.clip(json.dumps(launch_errors, ensure_ascii=False), 400)}"
        ),
        expected=3,
        actual=len(entries),
    )
    ready_ok, startup_snaps, startup_state, ready_info = s.wait_for_cluster_state(
        metrics_ports, args.timeout, min_common_commit=1, procs=entries, require_readyz=True
    )
    s.save_metric_snapshots(startup_snaps, metrics_root, "startup")
    result["cluster"] = {
        "node_logs": [entry["log_path"] for entry in entries],
        "node_commands": [entry["command"] for entry in entries],
        "readyz": ready_info,
        "startup": startup_state,
    }
    ensure(
        checks,
        "cluster.startup_converged",
        ready_ok,
        detail=(
            f"leader_node={startup_state.get('leader_node')} term={startup_state.get('term')} "
            f"commit={startup_state.get('common_commit_index')} applied={startup_state.get('common_applied_index')}; "
            f"reason={s.clip(startup_state.get('reason', ''), 400)}"
        ),
    )
    startup_commit = startup_state["common_commit_index"]
    result["indices"] = {"startup_commit": startup_commit}
    result["cluster"]["startup_commit"] = startup_commit
    emit(
        args,
        f"[pitr] cluster ready: ports raft={raft_ports} metrics={metrics_ports} "
        f"leader=node{startup_state.get('leader_node')} term={startup_state.get('term')} commit={startup_commit}",
    )
    record_phase(timings, "cluster_start", started_at, t0)

    # ---- 3) CREATE TABLE once ---------------------------------------------
    started_at, t0 = now_iso(), time.monotonic()
    ddl_rec = s.execute_sql(raft_ports, s.DDL, "00_create_table", sql_root / "ddl")
    result["ddl"] = ddl_rec
    ddl_ok = bool(
        ddl_rec["returncode"] == 0
        and not ddl_rec["timed_out"]
        and s.sql_output_ok(ddl_rec)
        and "Table created" in (ddl_rec.get("stdout") or "")
    )
    ensure(
        checks,
        "ddl.create_table_ok",
        ddl_ok,
        detail=(
            f"rc={ddl_rec['returncode']} timed_out={ddl_rec['timed_out']} "
            f"stdout={s.clip(ddl_rec.get('stdout', ''), 300)!r} stderr={s.clip(ddl_rec.get('stderr', ''), 200)!r}"
        ),
        expected="Table created + OK",
        actual=s.clip(ddl_rec.get("stdout", ""), 300),
    )
    ddl_commit = startup_commit + 1
    conv_ok, conv_snaps, conv_state, _ = s.wait_for_cluster_state(
        metrics_ports, args.timeout, ddl_commit, procs=entries, require_readyz=False
    )
    s.save_metric_snapshots(conv_snaps, metrics_root, "post_ddl")
    result["cluster"]["post_ddl"] = conv_state
    ensure(
        checks,
        "cluster.post_ddl_converged",
        conv_ok and conv_state.get("common_commit_index") == ddl_commit,
        detail=(
            f"commit={conv_state.get('common_commit_index')} applied={conv_state.get('common_applied_index')} "
            f"leader_node={conv_state.get('leader_node')} reason={s.clip(conv_state.get('reason', ''), 300)}"
        ),
        expected=ddl_commit,
        actual=conv_state.get("common_commit_index"),
    )
    result["indices"]["ddl_commit"] = ddl_commit
    emit(args, f"[pitr] CREATE TABLE ok (commit={ddl_commit})")
    record_phase(timings, "ddl", started_at, t0)

    # ---- 4) Load prefix of subset events (155) ----------------------------
    started_at, t0 = now_iso(), time.monotonic()
    inserts_log = sql_root / "baseline_inserts.jsonl"
    prefix_records, prefix_failure = insert_rows(
        raft_ports, prefix_rows, args.timeout, "prefix", start_ordinal=1
    )
    append_jsonl(inserts_log, prefix_records)
    prefix_ok = sum(1 for rec in prefix_records if rec["ok"])
    prefix_ms = round((time.monotonic() - t0) * 1000, 1)
    ensure(
        checks,
        "baseline.prefix_inserts_all_ok",
        prefix_failure is None and prefix_ok == len(prefix_rows),
        detail=(
            f"ok={prefix_ok}/{len(prefix_rows)} failure="
            f"{s.clip(prefix_failure.get('failure', '') if prefix_failure else '', 300)}"
        ),
        expected=len(prefix_rows),
        actual=prefix_ok,
    )
    record_phase(timings, "load_prefix", started_at, t0)
    emit(
        args,
        f"[pitr] loaded prefix {prefix_ok}/{len(prefix_rows)} planned events via real SQL client in {prefix_ms} ms; waiting for convergence",
    )

    started_at, t0 = now_iso(), time.monotonic()
    snapshot_expected_index = ddl_commit + len(prefix_rows)
    conv_ok, conv_snaps, conv_state, _ = s.wait_for_cluster_state(
        metrics_ports, args.timeout, snapshot_expected_index, procs=entries, require_readyz=False
    )
    s.save_metric_snapshots(conv_snaps, metrics_root, "pre_snapshot")
    result["cluster"]["pre_snapshot"] = conv_state
    ensure(
        checks,
        "cluster.prefix_load_converged",
        conv_ok and conv_state.get("common_commit_index") == snapshot_expected_index,
        detail=(
            f"commit={conv_state.get('common_commit_index')} applied={conv_state.get('common_applied_index')} "
            f"leader_node={conv_state.get('leader_node')} reason={s.clip(conv_state.get('reason', ''), 300)}"
        ),
        expected=snapshot_expected_index,
        actual=conv_state.get("common_commit_index"),
    )
    leader_node = conv_state["leader_node"]
    leader_term = conv_state["term"]
    result["cluster"]["snapshot_leader_node"] = leader_node
    record_phase(timings, "prefix_converge", started_at, t0)

    # ---- 5) Snapshot + wait for archive upload ----------------------------
    started_at, t0 = now_iso(), time.monotonic()
    snap_cmd = [str(RAFTCTL_BIN)]
    for port in raft_ports:
        snap_cmd += ["--port", str(port)]
    snap_cmd += ["--snapshot"]
    snap_rec = run_tool(snap_cmd, run_dir / "snapshot", "raftctl_snapshot", args.timeout)
    snap_text = (snap_rec.get("stdout") or "") + (snap_rec.get("stderr") or "")
    snap_match = re.search(r"snapshot index=(\d+)\s+bytes=(\d+)", snap_text)
    ensure(
        checks,
        "snapshot.raftctl_ok",
        bool(snap_rec["returncode"] == 0 and not snap_rec["timed_out"] and snap_match),
        detail=f"rc={snap_rec['returncode']} output={s.clip(snap_text.strip(), 300)!r}",
        expected="rc=0 and 'snapshot index=<N> bytes=<B>'",
        actual=s.clip(snap_text.strip(), 300),
    )
    snap_index = int(snap_match.group(1))
    snap_reported_bytes = int(snap_match.group(2))
    ensure(
        checks,
        "snapshot.index_matches_prefix_state",
        snap_index == snapshot_expected_index,
        detail=f"snapshot index={snap_index} expected={snapshot_expected_index} ({snap_rec['duration_ms']} ms)",
        expected=snapshot_expected_index,
        actual=snap_index,
    )
    leader_dir = runtime_dir / f"node_{leader_node}"
    local_gen = leader_dir / "snap" / f"snap-{snap_index}"
    manifest_path = local_gen / "MANIFEST"
    local_state_path = local_gen / "state.bin"
    ensure(
        checks,
        "snapshot.local_generation_exists",
        manifest_path.is_file() and local_state_path.is_file(),
        detail=f"generation dir={local_gen} manifest={manifest_path.is_file()} state={local_state_path.is_file()}",
        expected="MANIFEST + state.bin",
        actual=f"manifest={manifest_path.is_file()} state={local_state_path.is_file()}",
    )
    manifest = parse_kv(manifest_path)
    snapshot_term = int(manifest.get("last_term", "0") or 0)
    snapshot_bytes = int(manifest.get("state_bytes", "0") or 0)
    snapshot_crc = manifest.get("state_crc")
    ensure(
        checks,
        "snapshot.manifest_last_index",
        int(manifest.get("last_index", "-1") or -1) == snap_index,
        detail=f"MANIFEST={manifest}",
        expected=snap_index,
        actual=manifest.get("last_index"),
    )
    ensure(
        checks,
        "snapshot.manifest_term_positive_and_matches_leader",
        snapshot_term >= 1 and snapshot_term == leader_term,
        detail=f"manifest last_term={snapshot_term} leader term={leader_term} (leader=node{leader_node})",
        expected=leader_term,
        actual=snapshot_term,
    )
    shutil.copy2(manifest_path, run_dir / "snapshot" / "snapshot_MANIFEST.txt")
    result["snapshot"] = {
        "index": snap_index,
        "term": snapshot_term,
        "bytes": snapshot_bytes,
        "state_crc": snapshot_crc,
        "reported_bytes": snap_reported_bytes,
        "leader_node": leader_node,
        "local_generation": str(local_gen),
        "local_manifest": str(manifest_path),
        "raftctl": {
            "command": snap_cmd,
            "returncode": snap_rec["returncode"],
            "duration_ms": snap_rec["duration_ms"],
            "stdout_path": snap_rec.get("stdout_path"),
            "stderr_path": snap_rec.get("stderr_path"),
            "log_path": str(run_dir / "snapshot" / "raftctl_snapshot.json"),
        },
    }
    result["indices"]["snapshot_index"] = snap_index
    result["indices"]["snapshot_term"] = snapshot_term
    record_phase(timings, "snapshot", started_at, t0, snapshot_index=snap_index)
    emit(
        args,
        f"[pitr] snapshot index={snap_index} term={snapshot_term} bytes={snapshot_bytes} in {snap_rec['duration_ms']} ms",
    )

    started_at, t0 = now_iso(), time.monotonic()
    archive_gen_dir = store_dir / ARCHIVE_PREFIX / "snapshots" / f"snap-{snap_index}"
    archived_ok, archive_wait_ms = wait_archived_snapshot(archive_gen_dir, max(10.0, args.timeout))
    ensure(
        checks,
        "snapshot.archived_object_generation",
        archived_ok,
        detail=f"object dir={archive_gen_dir} wait_ms={archive_wait_ms}",
        expected="MANIFEST + state.bin + ARCHIVE_META in object store",
        actual=archived_ok,
    )
    meta_ok, meta_errors, meta = verify_archive_meta(archive_gen_dir)
    check_txt = (
        f"index={meta['index']} term={meta['term']} bytes={meta['bytes']} crc={meta['crc32']}\n"
        if meta_ok
        else "FAIL\n" + "\n".join(meta_errors) + "\n"
    )
    s.write_text(run_dir / "snapshot" / "archive_meta_check.txt", check_txt)
    ensure(
        checks,
        "snapshot.archive_meta_consistent",
        meta_ok,
        detail=(
            "; ".join(meta_errors)
            or f"index={meta.get('index')} term={meta.get('term')} bytes={meta.get('bytes')} crc={meta.get('crc32')}"
        ),
        expected="MANIFEST / ARCHIVE_META / state.bin agree (index, term, bytes, crc32)",
        actual=meta_ok,
    )
    shutil.copy2(archive_gen_dir / "ARCHIVE_META", run_dir / "snapshot" / "ARCHIVE_META.txt")
    shutil.copy2(archive_gen_dir / "MANIFEST", run_dir / "snapshot" / "archived_MANIFEST.txt")
    result["snapshot"].update(
        {
            "archive_wait_ms": archive_wait_ms,
            "archive_meta": meta,
            "archive_object_dir": str(archive_gen_dir),
            "archive_meta_check_path": str(run_dir / "snapshot" / "archive_meta_check.txt"),
            "archive_meta_check_text": check_txt.strip(),
        }
    )
    record_phase(timings, "snapshot_archive_wait", started_at, t0, wait_ms=archive_wait_ms)
    emit(
        args,
        f"[pitr] archived snapshot verified: snap-{snap_index} archived after {archive_wait_ms} ms; "
        f"manifest/archive_meta/state.bin consistent (bytes={meta['bytes']} crc={meta['crc32']})",
    )

    # ---- 6) Load the remaining subset events -> baseline (160) ------------
    started_at, t0 = now_iso(), time.monotonic()
    tail_records, tail_failure = insert_rows(
        raft_ports, tail_rows, args.timeout, "tail", start_ordinal=len(prefix_rows) + 1
    )
    append_jsonl(inserts_log, tail_records)
    tail_ok = sum(1 for rec in tail_records if rec["ok"])
    tail_ms = round((time.monotonic() - t0) * 1000, 1)
    ensure(
        checks,
        "baseline.tail_inserts_all_ok",
        tail_failure is None and tail_ok == len(tail_rows),
        detail=(
            f"ok={tail_ok}/{len(tail_rows)} failure="
            f"{s.clip(tail_failure.get('failure', '') if tail_failure else '', 300)}"
        ),
        expected=len(tail_rows),
        actual=tail_ok,
    )
    record_phase(timings, "load_tail", started_at, t0)
    baseline_expected_index = snapshot_expected_index + len(tail_rows)
    emit(args, f"[pitr] loaded tail {tail_ok}/{len(tail_rows)} planned events in {tail_ms} ms")

    started_at, t0 = now_iso(), time.monotonic()
    conv_ok, conv_snaps, conv_state, _ = s.wait_for_cluster_state(
        metrics_ports, args.timeout, baseline_expected_index, procs=entries, require_readyz=False
    )
    s.save_metric_snapshots(conv_snaps, metrics_root, "baseline")
    ensure(
        checks,
        "cluster.baseline_converged",
        conv_ok and conv_state.get("common_commit_index") == baseline_expected_index,
        detail=(
            f"commit={conv_state.get('common_commit_index')} applied={conv_state.get('common_applied_index')} "
            f"leader_node={conv_state.get('leader_node')} reason={s.clip(conv_state.get('reason', ''), 300)}"
        ),
        expected=baseline_expected_index,
        actual=conv_state.get("common_commit_index"),
    )
    baseline_index = conv_state["common_commit_index"]
    result["indices"]["baseline_index"] = baseline_index
    result["baseline"] = {
        "load": {
            "total_inserts": len(prefix_rows) + len(tail_rows),
            "inserts_ok": prefix_ok + tail_ok,
            "prefix_loaded": prefix_ok,
            "tail_loaded": tail_ok,
            "prefix_ms": prefix_ms,
            "tail_ms": tail_ms,
            "log": str(inserts_log),
            "inserts_log": str(inserts_log),
        },
        "converged": conv_state,
        "expected": baseline_expected,
    }
    record_phase(timings, "baseline_converge", started_at, t0)
    emit(
        args,
        f"[pitr] baseline {row_count} events loaded and converged at index {baseline_index} "
        f"(snapshot {snap_index} + {baseline_index - snap_index} WAL records)",
    )

    started_at, t0 = now_iso(), time.monotonic()
    baseline_suite = run_query_suite(
        "baseline",
        raft_ports,
        sql_root,
        query_root,
        baseline_expected,
        checks,
        args.timeout,
        plan_rows,
    )
    result["baseline"].update(
        {
            "observed": baseline_suite["observed"],
            "queries_all_ok": baseline_suite["all_ok"],
            "queries_passed": baseline_suite["queries_passed"],
            "queries_total": baseline_suite["queries_total"],
            "queries_file": str(query_root / "baseline.json"),
            "rows_match": baseline_suite["rows_match"],
            "rows_sha256": baseline_suite["rows_sha256"],
        }
    )
    ensure(
        checks,
        "baseline.all_queries_match_ledger",
        baseline_suite["all_ok"],
        detail=(
            f"passed {baseline_suite['queries_passed']}/{baseline_suite['queries_total']}; "
            f"failed={baseline_suite['failed']}; observed={baseline_suite['observed']}"
        ),
    )
    record_phase(timings, "baseline_queries", started_at, t0)
    obs = baseline_suite["observed"]
    emit(
        args,
        f"[pitr] baseline reconciliation: COUNT={obs['count']} SUM(amount)={obs['net_amount']} "
        f"SUM(event_id)={obs['event_id_sum']} SUM(order_id)={obs['order_id_sum']} "
        f"refund_count={obs['refund_count']} refund_amount={obs['refund_amount']} "
        f"({baseline_suite['queries_passed']}/{baseline_suite['queries_total']} query checks)",
    )

    # ---- 7) Erroneous batch after snapshot --------------------------------
    started_at, t0 = now_iso(), time.monotonic()
    s.write_text(run_dir / "wrong_batch.sql", wrong_batch_sql(wrong_rows))
    wrong_insert_log = sql_root / "wrong_inserts.jsonl"
    wrong_records, wrong_failure = insert_rows(
        raft_ports, wrong_rows, args.timeout, "wrong", start_ordinal=row_count + 1
    )
    append_jsonl(wrong_insert_log, wrong_records)
    wrong_ok = sum(1 for rec in wrong_records if rec["ok"])
    wrong_ms = round((time.monotonic() - t0) * 1000, 1)
    ensure(
        checks,
        "wrong.inserts_all_ok",
        wrong_failure is None and wrong_ok == len(wrong_rows),
        detail=(
            f"ok={wrong_ok}/{len(wrong_rows)} failure="
            f"{s.clip(wrong_failure.get('failure', '') if wrong_failure else '', 300)}"
        ),
        expected=len(wrong_rows),
        actual=wrong_ok,
    )
    record_phase(timings, "wrong_batch", started_at, t0)
    wrong_expected_index = baseline_index + len(wrong_rows)
    emit(
        args,
        f"[pitr] wrong batch inserted: {wrong_ok}/{len(wrong_rows)} rows (event_ids {wrong_rows[0][0]}..{wrong_rows[-1][0]}) in {wrong_ms} ms",
    )

    started_at, t0 = now_iso(), time.monotonic()
    conv_ok, conv_snaps, conv_state, _ = s.wait_for_cluster_state(
        metrics_ports, args.timeout, wrong_expected_index, procs=entries, require_readyz=False
    )
    s.save_metric_snapshots(conv_snaps, metrics_root, "wrong")
    ensure(
        checks,
        "cluster.wrong_batch_converged",
        conv_ok and conv_state.get("common_commit_index") == wrong_expected_index,
        detail=(
            f"commit={conv_state.get('common_commit_index')} applied={conv_state.get('common_applied_index')} "
            f"leader_node={conv_state.get('leader_node')} reason={s.clip(conv_state.get('reason', ''), 300)}"
        ),
        expected=wrong_expected_index,
        actual=conv_state.get("common_commit_index"),
    )
    wrong_index = conv_state["common_commit_index"]
    result["indices"]["wrong_index"] = wrong_index
    result["wrong_batch"] = {
        "events": wrong_rows,
        "expected_delta": wrong_index_delta,
        "expected": wrong_expected,
        "inserts": [
            {
                "event_id": rec["event_id"],
                "row": rec["row"],
                "sql": rec["sql"],
                "returncode": rec["returncode"],
                "duration_ms": rec["duration_ms"],
                "ok": rec["ok"],
            }
            for rec in wrong_records
        ],
        "inserts_ok": wrong_ok,
        "inserts_log": str(wrong_insert_log),
        "sql_file": str(run_dir / "wrong_batch.sql"),
        "duration_ms": wrong_ms,
        "converged": conv_state,
    }
    record_phase(timings, "wrong_batch_converge", started_at, t0)
    emit(args, f"[pitr] wrong batch converged at index {wrong_index}")

    started_at, t0 = now_iso(), time.monotonic()
    wrong_plan_rows = plan_rows + wrong_rows  # both sorted by event_id (1..row_count, 9001..9005)
    wrong_suite = run_query_suite(
        "wrong",
        raft_ports,
        sql_root,
        query_root,
        wrong_expected,
        checks,
        args.timeout,
        wrong_plan_rows,
    )
    wrong_probes = [
        (f"present_{row[0]}", f"SELECT COUNT(*) FROM order_events WHERE event_id={row[0]};", 1) for row in wrong_rows
    ]
    wrong_probes += [
        ("present_id_ge_9001", "SELECT COUNT(*) FROM order_events WHERE event_id>=9001;", len(wrong_rows)),
        (
            "present_id_ge_9001_sum_amount",
            "SELECT SUM(amount) FROM order_events WHERE event_id>=9001;",
            wrong_index_delta["net_amount"],
        ),
    ]
    wrong_probe_records = run_scalar_probes(
        "wrong_presence", raft_ports, wrong_probes, sql_root, query_root, checks, args.timeout, "wrong"
    )
    ensure(
        checks,
        "wrong.wrong_deltas_visible_vs_ledger",
        wrong_suite["observed"]["count"] == baseline_expected["count"] + len(wrong_rows)
        and wrong_suite["observed"]["net_amount"] == baseline_expected["net_amount"] + wrong_index_delta["net_amount"]
        and wrong_suite["observed"]["net_amount"] != baseline_expected["net_amount"],
        detail=(
            f"ledger net={baseline_expected['net_amount']} vs wrong net={wrong_suite['observed']['net_amount']} "
            f"(delta=+{wrong_suite['observed']['net_amount'] - baseline_expected['net_amount']}); "
            f"ledger count={baseline_expected['count']} vs wrong count={wrong_suite['observed']['count']}"
        ),
        expected={
            "count": baseline_expected["count"] + len(wrong_rows),
            "net_amount": baseline_expected["net_amount"] + wrong_index_delta["net_amount"],
        },
        actual={"count": wrong_suite["observed"]["count"], "net_amount": wrong_suite["observed"]["net_amount"]},
    )
    result["wrong_batch"].update(
        {
            "observed": wrong_suite["observed"],
            "queries_all_ok": wrong_suite["all_ok"],
            "queries_passed": wrong_suite["queries_passed"],
            "queries_total": wrong_suite["queries_total"],
            "queries_file": str(query_root / "wrong.json"),
            "rows_match": wrong_suite["rows_match"],
            "rows_sha256": wrong_suite["rows_sha256"],
            "ids_present_probes": [
                {"slug": rec["label"], "sql": rec["sql"], "expected": rec["expected"], "actual": rec["actual"], "ok": rec["ok"]}
                for rec in wrong_probe_records
            ],
            "probes_file": str(query_root / "wrong_presence.json"),
        }
    )
    ensure(
        checks,
        "wrong.all_queries_match_expected_wrong_state",
        wrong_suite["all_ok"] and all(rec["ok"] for rec in wrong_probe_records),
        detail=(
            f"suite passed {wrong_suite['queries_passed']}/{wrong_suite['queries_total']}; "
            f"failed={wrong_suite['failed']}; probes_ok={all(rec['ok'] for rec in wrong_probe_records)}"
        ),
    )
    record_phase(timings, "wrong_queries", started_at, t0)
    wob = wrong_suite["observed"]
    emit(
        args,
        f"[pitr] wrong-state reconciliation: COUNT={wob['count']} SUM(amount)={wob['net_amount']} "
        f"SUM(event_id)={wob['event_id_sum']} SUM(order_id)={wob['order_id_sum']} "
        f"refund_count={wob['refund_count']} refund_amount={wob['refund_amount']} "
        f"({wrong_suite['queries_passed']}/{wrong_suite['queries_total']} query checks; wrong ids present)",
    )

    # ---- 8) Stop writes + stop cluster ------------------------------------
    started_at, t0 = now_iso(), time.monotonic()
    stop_result = stop_and_verify(entries, handles, raft_ports + metrics_ports, runtime_dir, "original_before_archive")
    result["cluster"]["stop_before_archive"] = stop_result
    ensure(
        checks,
        "cluster.stopped_before_archive",
        stop_result["ok"],
        detail=(
            f"nodes_stopped={stop_result['nodes_stopped']} returncodes={stop_result['returncodes']} "
            f"leftover={stop_result['leftover_processes']} open_ports={stop_result['open_ports']}"
        ),
        expected="all 3 nodes stopped, no marker processes, 6 ports closed",
        actual={"stopped": stop_result["nodes_stopped"], "open_ports": stop_result["open_ports"], "leftover": stop_result["leftover_processes"]},
    )
    record_phase(timings, "stop_cluster", started_at, t0)
    emit(args, "[pitr] original 3-node cluster stopped; no marker processes or open ports")

    # ---- 9) WAL seed + --archive-now --------------------------------------
    started_at, t0 = now_iso(), time.monotonic()
    leader_dir = runtime_dir / f"node_{leader_node}"
    raft_dir = leader_dir / "raft"
    wal_archive_dir = leader_dir / "wal-archive"
    wal_archive_dir.mkdir(parents=True, exist_ok=True)
    ensure(
        checks,
        "wal.leader_current_exists",
        (raft_dir / "CURRENT").is_file(),
        detail=f"CURRENT path={raft_dir / 'CURRENT'} exists={(raft_dir / 'CURRENT').is_file()}",
        expected=True,
        actual=(raft_dir / "CURRENT").is_file(),
    )
    seeded_segments = []
    for segment in sorted(raft_dir.glob("wal-*.log")):
        destination = wal_archive_dir / segment.name
        shutil.copy2(segment, destination)
        seeded_segments.append(
            {"name": segment.name, "bytes": destination.stat().st_size, "sha256": s.sha256_file(destination)}
        )
    ensure(
        checks,
        "wal.leader_segments_seeded",
        len(seeded_segments) >= 1,
        detail=f"seeded={[(item['name'], item['bytes']) for item in seeded_segments]} from {raft_dir}",
        expected=">= 1 WAL segment copied to archive-dir",
        actual=len(seeded_segments),
    )
    timeline_src = raft_dir / "wal_timeline.jsonl"
    timeline_present = timeline_src.is_file()
    if timeline_present:
        shutil.copy2(timeline_src, wal_archive_dir / timeline_src.name)
    ensure(
        checks,
        "wal.timeline_seeded",
        timeline_present,
        detail=f"source={timeline_src} exists={timeline_present}",
        expected=True,
        actual=timeline_present,
    )
    archive_cmd = [
        str(s.REPLICA_BIN),
        "--id",
        "0",
        "--port",
        str(raft_ports[0]),
        "--peers",
        str(raft_ports[0]),
        "--db",
        str(leader_dir / "bustub.db"),
        "--raft-data",
        str(raft_dir),
        "--snapshot-dir",
        str(leader_dir / "snap"),
        "--hard-state",
        str(leader_dir / "hs.bin"),
        "--archive-dir",
        str(wal_archive_dir),
        "--object-store-uri",
        store_uri,
        "--archive-prefix",
        ARCHIVE_PREFIX,
        "--archive-now",
    ]
    archive_rec = run_tool(archive_cmd, run_dir / "archive", "archive_now", args.timeout)
    ensure(
        checks,
        "wal.archive_now_rc0",
        archive_rec["returncode"] == 0 and not archive_rec["timed_out"],
        detail=(
            f"rc={archive_rec['returncode']} timed_out={archive_rec['timed_out']} "
            f"stdout={s.clip(archive_rec.get('stdout', ''), 200)!r} stderr={s.clip(archive_rec.get('stderr', ''), 240)!r}"
        ),
        expected=0,
        actual=archive_rec["returncode"],
    )
    wal_obj_dir = store_dir / ARCHIVE_PREFIX / "wal"
    wal_manifest_path = wal_obj_dir / "wal_archive.manifest"
    wal_timeline_path = wal_obj_dir / "wal_timeline.jsonl"
    ensure(
        checks,
        "wal.object_manifest_exists",
        wal_manifest_path.is_file(),
        detail=f"path={wal_manifest_path}",
        expected=True,
        actual=wal_manifest_path.is_file(),
    )
    ensure(
        checks,
        "wal.object_timeline_exists",
        wal_timeline_path.is_file(),
        detail=f"path={wal_timeline_path}",
        expected=True,
        actual=wal_timeline_path.is_file(),
    )
    wal_segments = sorted(wal_obj_dir.glob("wal-*.log"))
    ensure(
        checks,
        "wal.object_segments_present",
        len(wal_segments) >= 1,
        detail=f"segments={[p.name for p in wal_segments]}",
        expected=">= 1 archived WAL segment",
        actual=len(wal_segments),
    )
    wal_manifest = parse_kv(wal_manifest_path)
    try:
        wal_first = int(wal_manifest.get("first_index", "-1"))
        wal_last = int(wal_manifest.get("last_index", "-1"))
    except ValueError:
        wal_first, wal_last = -1, -1
    ensure(
        checks,
        "wal.manifest_covers_wrong_batch",
        wal_last >= wrong_index,
        detail=f"wal manifest last_index={wal_last} wrong_index={wrong_index} manifest={wal_manifest}",
        expected=f">= {wrong_index}",
        actual=wal_last,
    )
    ensure(
        checks,
        "wal.manifest_starts_at_or_before_snapshot_plus_one",
        wal_first <= snap_index + 1,
        detail=f"wal manifest first_index={wal_first} snapshot_index+1={snap_index + 1}",
        expected=f"<= {snap_index + 1}",
        actual=wal_first,
    )
    shutil.copy2(wal_manifest_path, run_dir / "archive" / "wal_archive.manifest.txt")
    shutil.copy2(wal_timeline_path, run_dir / "archive" / "wal_timeline.jsonl")
    archived_objects = {
        "manifest": wal_manifest,
        "manifest_path": str(wal_manifest_path),
        "timeline_path": str(wal_timeline_path),
        "timeline_bytes": wal_timeline_path.stat().st_size,
        "timeline_sha256": s.sha256_file(wal_timeline_path),
        "segments": [
            {"name": path.name, "bytes": path.stat().st_size, "sha256": s.sha256_file(path)}
            for path in wal_segments
        ],
    }
    result["wal_archive"] = {
        "leader_node": leader_node,
        "leader_dir": str(leader_dir),
        "seeded_segments": seeded_segments,
        "timeline_seeded": timeline_present,
        "archive_now": {
            "command": archive_cmd,
            "returncode": archive_rec["returncode"],
            "duration_ms": archive_rec["duration_ms"],
            "stdout": archive_rec.get("stdout", ""),
            "stderr": archive_rec.get("stderr", ""),
            "stdout_path": archive_rec.get("stdout_path"),
            "stderr_path": archive_rec.get("stderr_path"),
            "log_path": str(run_dir / "archive" / "archive_now.json"),
        },
        "manifest": wal_manifest,
        "first_index": wal_first,
        "last_index": wal_last,
        "objects": archived_objects,
        "manifest_copy": str(run_dir / "archive" / "wal_archive.manifest.txt"),
        "timeline_copy": str(run_dir / "archive" / "wal_timeline.jsonl"),
    }
    record_phase(timings, "wal_archive", started_at, t0)
    emit(
        args,
        f"[pitr] WAL archived to file://: {len(wal_segments)} segment(s) {[p.name for p in wal_segments]}, "
        f"manifest first_index={wal_first} last_index={wal_last} (target {baseline_index}, wrong batch ends {wrong_index})",
    )

    # ---- 10) bustub-pitr restore --target-index baseline_index ------------
    started_at, t0 = now_iso(), time.monotonic()
    restore_dir = runtime_dir / "restore_index"
    pitr_cmd = [
        str(PITR_BIN),
        "restore",
        "--object-store-uri",
        store_uri,
        "--archive-prefix",
        ARCHIVE_PREFIX,
        "--target-index",
        str(baseline_index),
        "--out",
        str(restore_dir),
    ]
    pitr_rec = run_tool(pitr_cmd, run_dir / "pitr", "pitr_restore", args.timeout)
    pitr_ms = round((time.monotonic() - t0) * 1000, 1)
    ensure(
        checks,
        "pitr.rc_zero",
        pitr_rec["returncode"] == 0 and not pitr_rec["timed_out"],
        detail=(
            f"rc={pitr_rec['returncode']} timed_out={pitr_rec['timed_out']} "
            f"stdout={s.clip(pitr_rec.get('stdout', ''), 300)!r} stderr={s.clip(pitr_rec.get('stderr', ''), 300)!r}"
        ),
        expected=0,
        actual=pitr_rec["returncode"],
    )
    info_path = restore_dir / "PITR_INFO"
    ensure(
        checks,
        "pitr.info_present",
        info_path.is_file(),
        detail=f"path={info_path}",
        expected=True,
        actual=info_path.is_file(),
    )
    info = parse_kv(info_path)
    shutil.copy2(info_path, run_dir / "pitr" / "PITR_INFO.txt")
    if (restore_dir / "PITR_WAL_META").is_file():
        shutil.copy2(restore_dir / "PITR_WAL_META", run_dir / "pitr" / "PITR_WAL_META.txt")

    info_ok = []
    kv_int_check(checks, info_ok, "pitr.snapshot_index", info, "snapshot_index", expected=snap_index)
    kv_int_check(checks, info_ok, "pitr.target_index", info, "target_index", expected=baseline_index)
    kv_int_check(checks, info_ok, "pitr.last_wal_index", info, "last_wal_index", expected=baseline_index)
    kv_int_check(checks, info_ok, "pitr.records_replayed", info, "records_replayed", expected=baseline_index - snap_index)
    kv_int_check(checks, info_ok, "pitr.segments_emitted", info, "segments_emitted", min_value=1)
    hst_floor = kv_int_check(checks, info_ok, "pitr.hard_state_term_floor", info, "hard_state_term", min_value=snapshot_term)
    add_check(
        checks,
        "pitr.restore_mode",
        info.get("restore_mode") == "snapshot+truncated_wal",
        detail=f"restore_mode={info.get('restore_mode')!r}",
        expected="snapshot+truncated_wal",
        actual=info.get("restore_mode"),
    )
    info_ok.append(info.get("restore_mode") == "snapshot+truncated_wal")
    add_check(
        checks,
        "pitr.voted_for_minus_one",
        info.get("voted_for") == "-1",
        detail=f"voted_for={info.get('voted_for')!r}",
        expected="-1",
        actual=info.get("voted_for"),
    )
    info_ok.append(info.get("voted_for") == "-1")
    add_check(
        checks,
        "pitr.target_before_wrong_batch",
        baseline_index < wrong_index and baseline_index == snap_index + len(tail_rows),
        detail=(
            f"snapshot={snap_index} target={baseline_index} wrong_index={wrong_index} "
            f"target-snapshot={baseline_index - snap_index} tail_events={len(tail_rows)}"
        ),
        expected=f"{snap_index} < {baseline_index} < {wrong_index} and target = snapshot + {len(tail_rows)}",
        actual={"snapshot": snap_index, "target": baseline_index, "wrong_index": wrong_index},
    )
    info_ok.append(baseline_index < wrong_index and baseline_index == snap_index + len(tail_rows))
    if not all(info_ok):
        raise ScenarioAbort("PITR_INFO checks failed")

    # Layout sanity of the restored directory.
    restored_gen = restore_dir / "snap" / f"snap-{snap_index}"
    layout = {
        "snapshot_manifest": (restored_gen / "MANIFEST").is_file(),
        "snapshot_state": (restored_gen / "state.bin").is_file(),
        "raft_current": (restore_dir / "raft" / "CURRENT").is_file(),
        "raft_wal_segments": len(list((restore_dir / "raft").glob("wal-*.log"))),
        "hard_state_root": (restore_dir / "hard_state.bin").is_file(),
        "hard_state_raft": (restore_dir / "raft" / "hard_state.bin").is_file(),
        "pitr_wal_meta": (restore_dir / "PITR_WAL_META").is_file(),
    }
    ensure(
        checks,
        "pitr.output_layout_complete",
        all(
            [
                layout["snapshot_manifest"],
                layout["snapshot_state"],
                layout["raft_current"],
                layout["raft_wal_segments"] >= 1,
                layout["hard_state_root"],
                layout["hard_state_raft"],
            ]
        ),
        detail=f"layout={layout}",
        expected="snap/snap-N/{MANIFEST,state.bin}, raft/CURRENT + wal-*.log, hard_state.bin (root + raft)",
        actual=layout,
    )

    # Pre-start HST1 audit (copy before the restored node starts and rewrites it).
    hst_audit = {}
    hst_ok = []
    for rel, src in (
        ("hard_state.root.restore.bin", restore_dir / "hard_state.bin"),
        ("hard_state.raft.restore.bin", restore_dir / "raft" / "hard_state.bin"),
    ):
        key = rel.replace("hard_state.", "").replace(".restore.bin", "")
        if not src.is_file():
            add_check(checks, f"pitr.hst_{key}_exists", False, detail=f"missing {src}", expected=True, actual=False)
            hst_ok.append(False)
            hst_audit[key] = {"exists": False}
            continue
        try:
            hst = read_hst1(src)
            hst["exists"] = True
        except Exception as exc:
            add_check(checks, f"pitr.hst_{key}_valid", False, detail=f"{type(exc).__name__}: {exc}", expected="valid HST1", actual=str(exc))
            hst_ok.append(False)
            hst_audit[key] = {"exists": True, "valid": False, "error": f"{type(exc).__name__}: {exc}"}
            continue
        shutil.copy2(src, run_dir / "pitr" / rel)
        term_ok = hst["term"] >= snapshot_term
        vote_ok = hst["voted_for"] == 4294967295
        add_check(
            checks,
            f"pitr.hst_{key}_valid_term_vote",
            term_ok and vote_ok,
            detail=(
                f"{src}: term={hst['term']} (snapshot_term={snapshot_term}) "
                f"voted_for={hst['voted_for']} (signed {hst['voted_for_signed']})"
            ),
            expected={"term": f">= {snapshot_term}", "voted_for": -1},
            actual={"term": hst["term"], "voted_for": hst["voted_for_signed"]},
        )
        hst_ok.append(term_ok and vote_ok)
        hst["valid"] = True
        hst["copy"] = str(run_dir / "pitr" / rel)
        hst_audit[key] = hst
    s.write_json(run_dir / "pitr" / "hst_prestart.json", hst_audit)
    if not all(hst_ok):
        raise ScenarioAbort("restored hard-state (HST1) checks failed")

    result["pitr"] = {
        "command": pitr_cmd,
        "returncode": pitr_rec["returncode"],
        "duration_ms": pitr_ms,
        "stdout": pitr_rec.get("stdout", ""),
        "stderr": pitr_rec.get("stderr", ""),
        "log_path": str(run_dir / "pitr" / "pitr_restore.json"),
        "stdout_path": pitr_rec.get("stdout_path"),
        "stderr_path": pitr_rec.get("stderr_path"),
        "info": info,
        "info_copy": str(run_dir / "pitr" / "PITR_INFO.txt"),
        "layout": layout,
        "hst_prestart": hst_audit,
        "restore_dir": str(restore_dir),
    }
    record_phase(timings, "pitr_restore", started_at, t0)
    emit(
        args,
        f"[pitr] bustub-pitr restore rc=0 in {pitr_ms} ms: snapshot={info.get('snapshot_index')} "
        f"target={info.get('target_index')} last_wal_index={info.get('last_wal_index')} "
        f"records_replayed={info.get('records_replayed')} mode={info.get('restore_mode')} "
        f"hard_state_term={info.get('hard_state_term')} voted_for={info.get('voted_for')}",
    )

    # ---- 11) Start restored node and query with real SQL client -----------
    started_at, t0 = now_iso(), time.monotonic()
    restored_entry = start_restored_node(run_dir, restore_dir, extra_port, extra_mport, state)
    ready_resp, early_rc = wait_for_ready(extra_mport, args.timeout, restored_entry["proc"])
    ready_body = (ready_resp.get("body") or "").strip()
    ready_ok = bool(ready_resp.get("status") == 200 and ready_body == "ready")
    if not ready_ok:
        try:
            tail_log = Path(restored_entry["log_path"]).read_text(encoding="utf-8", errors="replace").splitlines()[-15:]
        except OSError:
            tail_log = []
        ensure(
            checks,
            "restored.readyz_ready",
            False,
            detail=(
                f"status={ready_resp.get('status')} body={ready_body!r} error={ready_resp.get('error')} "
                f"process_rc={early_rc if early_rc is not None else restored_entry['proc'].poll()} "
                f"log_tail={tail_log}"
            ),
            expected="HTTP 200 'ready'",
            actual=f"{ready_resp.get('status')} {ready_body!r}",
        )
    add_check(
        checks,
        "restored.readyz_ready",
        True,
        detail=f"GET /readyz -> HTTP {ready_resp.get('status')} body={ready_body!r}",
        expected="HTTP 200 'ready'",
        actual=f"{ready_resp.get('status')} {ready_body!r}",
    )
    health = s.http_get(f"http://127.0.0.1:{extra_mport}/healthz", timeout=2.0)
    add_check(
        checks,
        "restored.healthz_ok",
        health["status"] == 200 and (health["body"] or "").strip() == "ok",
        detail=f"GET /healthz -> HTTP {health.get('status')} body={(health.get('body') or '').strip()!r}",
        expected="HTTP 200 'ok'",
        actual=f"{health.get('status')} {(health.get('body') or '').strip()!r}",
    )
    restored_log = Path(restored_entry["log_path"]).read_text(encoding="utf-8", errors="replace")
    fence_hits = len(re.findall(r"recovery_fence|term_fence", restored_log))
    add_check(
        checks,
        "restored.no_fence_in_node_log",
        fence_hits == 0,
        detail=f"log={restored_entry['log_path']} fence_pattern_hits={fence_hits}",
        expected=0,
        actual=fence_hits,
    )
    metrics_snap = s.fetch_node_metrics(0, extra_mport)
    s.write_text(metrics_root / "restored_node.txt", metrics_snap.get("raw") or "")
    raw_metrics_text = metrics_snap.get("raw") or ""
    restored_metrics = {
        key: metrics_snap.get(key)
        for key in (
            "http_status",
            "raft_role",
            "raft_leader_id",
            "raft_term",
            "raft_log_last_index",
            "raft_commit_index",
            "raft_last_applied",
            "raft_apply_lag",
        )
    }
    # raft_snapshot_index / raft_snapshot_bytes are not in smoke.METRIC_NAMES, so read them from the raw text.
    restored_metrics["raft_snapshot_index"] = parse_raw_gauge(raw_metrics_text, "raft_snapshot_index")
    restored_metrics["raft_snapshot_bytes"] = parse_raw_gauge(raw_metrics_text, "raft_snapshot_bytes")
    metrics_snap_ok = metrics_snap.get("http_status") == 200 and metrics_snap.get("raft_term") is not None
    add_check(
        checks,
        "restored.metrics_available",
        metrics_snap_ok,
        detail=f"metrics={restored_metrics}",
        expected="HTTP 200 with raft metrics",
        actual=metrics_snap.get("http_status"),
    )
    term_ok = restored_metrics.get("raft_term") is not None and restored_metrics["raft_term"] >= hst_floor
    add_check(
        checks,
        "restored.raft_term_no_regression",
        term_ok,
        detail=f"restored raft_term={restored_metrics.get('raft_term')} hard_state_term floor={hst_floor}",
        expected=f">= {hst_floor}",
        actual=restored_metrics.get("raft_term"),
    )
    add_check(
        checks,
        "restored.raft_snapshot_index",
        restored_metrics.get("raft_snapshot_index") == snap_index,
        detail=f"restored raft_snapshot_index={restored_metrics.get('raft_snapshot_index')} expected={snap_index}",
        expected=snap_index,
        actual=restored_metrics.get("raft_snapshot_index"),
    )
    add_check(
        checks,
        "restored.apply_lag_zero",
        restored_metrics.get("raft_apply_lag") == 0,
        detail=f"restored raft_apply_lag={restored_metrics.get('raft_apply_lag')}",
        expected=0,
        actual=restored_metrics.get("raft_apply_lag"),
    )
    result["restored"] = {
        "readyz": {"status": ready_resp.get("status"), "body": ready_body, "error": ready_resp.get("error")},
        "healthz": {"status": health.get("status"), "body": (health.get("body") or "").strip(), "error": health.get("error")},
        "log": restored_entry["log_path"],
        "log_fence_hits": fence_hits,
        "metrics": restored_metrics,
        "metrics_file": str(metrics_root / "restored_node.txt"),
        "pid": restored_entry["pid"],
        "port": extra_port,
        "metrics_port": extra_mport,
        "expected": baseline_expected,
        "expected_rows_source": "plan.csv",
    }
    record_phase(timings, "restored_node_start", started_at, t0)
    emit(
        args,
        f"[pitr] restored node ready: /readyz={ready_body} /healthz={(health.get('body') or '').strip()} "
        f"raft_term={restored_metrics.get('raft_term')} raft_snapshot_index={restored_metrics.get('raft_snapshot_index')} "
        f"apply_lag={restored_metrics.get('raft_apply_lag')} ports={extra_port}/{extra_mport}",
    )

    started_at, t0 = now_iso(), time.monotonic()
    restored_suite = run_query_suite(
        "restored",
        [extra_port],
        sql_root,
        query_root,
        baseline_expected,
        checks,
        args.timeout,
        plan_rows,
    )
    absent_probes = [
        (f"absent_{row[0]}", f"SELECT COUNT(*) FROM order_events WHERE event_id={row[0]};", 0) for row in wrong_rows
    ]
    absent_probes += [("absent_id_ge_9001", "SELECT COUNT(*) FROM order_events WHERE event_id>=9001;", 0)]
    absent_records = run_scalar_probes(
        "restored_absent", [extra_port], absent_probes, sql_root, query_root, checks, args.timeout, "restored"
    )
    totals_equal_baseline = restored_suite["observed"] == baseline_suite["observed"]
    add_check(
        checks,
        "restored.totals_equal_baseline",
        totals_equal_baseline,
        detail=f"restored={restored_suite['observed']} baseline={baseline_suite['observed']}",
        expected="identical to baseline observed aggregates",
        actual="identical" if totals_equal_baseline else "differs",
    )
    add_check(
        checks,
        "restored.wrong_ids_absent",
        all(rec["ok"] for rec in absent_records),
        detail="; ".join(
            f"{rec['label']}: {rec['sql']} -> {rec['stdout'].splitlines()[0] if rec['stdout'].splitlines() else ''!r}"
            for rec in absent_records
        ),
        expected="all wrong-id counts = 0",
        actual={rec["label"]: rec["actual"] for rec in absent_records},
    )
    result["restored"].update(
        {
            "observed": restored_suite["observed"],
            "queries_all_ok": restored_suite["all_ok"],
            "queries_passed": restored_suite["queries_passed"],
            "queries_total": restored_suite["queries_total"],
            "queries_file": str(query_root / "restored.json"),
            "rows_match": restored_suite["rows_match"],
            "rows_sha256": restored_suite["rows_sha256"],
            "rows_sha256_matches_baseline": restored_suite["rows_sha256"] == baseline_suite["rows_sha256"],
            "wrong_ids_absent": {
                rec["label"]: {"sql": rec["sql"], "expected": rec["expected"], "actual": rec["actual"], "ok": rec["ok"]}
                for rec in absent_records
            },
            "probes_file": str(query_root / "restored_absent.json"),
            "rows_file": restored_suite["rows_file"],
        }
    )
    ensure(
        checks,
        "restored.all_queries_match_ledger",
        restored_suite["all_ok"] and all(rec["ok"] for rec in absent_records) and totals_equal_baseline,
        detail=(
            f"suite passed {restored_suite['queries_passed']}/{restored_suite['queries_total']}; "
            f"failed={restored_suite['failed']}; wrong_ids_absent={all(rec['ok'] for rec in absent_records)}; "
            f"totals_equal_baseline={totals_equal_baseline}"
        ),
    )
    record_phase(timings, "restored_queries", started_at, t0)
    rob = restored_suite["observed"]
    emit(
        args,
        f"[pitr] restored node reconciliation: COUNT={rob['count']} SUM(amount)={rob['net_amount']} "
        f"SUM(event_id)={rob['event_id_sum']} SUM(order_id)={rob['order_id_sum']} "
        f"refund_count={rob['refund_count']} refund_amount={rob['refund_amount']} "
        f"({restored_suite['queries_passed']}/{restored_suite['queries_total']} query checks; wrong ids absent)",
    )

    # ---- 12) Stop restored node; restart ORIGINAL cluster to show no rollback
    started_at, t0 = now_iso(), time.monotonic()
    restored_stop = stop_and_verify(
        [restored_entry],
        [state["handles"][-1]],
        [extra_port, extra_mport],
        runtime_dir,
        "restored",
    )
    result["restored"]["stop"] = restored_stop
    ensure(
        checks,
        "restored.stopped_cleanly",
        restored_stop["ok"],
        detail=(
            f"nodes_stopped={restored_stop['nodes_stopped']} rc={restored_stop['returncodes']} "
            f"leftover={restored_stop['leftover_processes']} open_ports={restored_stop['open_ports']}"
        ),
        expected="restored node stopped, no marker processes, its 2 ports closed",
        actual={"stopped": restored_stop["nodes_stopped"], "open_ports": restored_stop["open_ports"]},
    )
    record_phase(timings, "stop_restored_node", started_at, t0)

    started_at, t0 = now_iso(), time.monotonic()
    restart_entries, restart_handles, restart_errors = start_archive_cluster(
        run_dir, runtime_dir, raft_ports, metrics_ports, store_uri, ARCHIVE_PREFIX, state, log_prefix="original_restarted_node_"
    )
    ensure(
        checks,
        "original.nodes_started",
        len(restart_entries) == 3 and not restart_errors,
        detail=f"started={len(restart_entries)}/3 launch_errors={s.clip(json.dumps(restart_errors, ensure_ascii=False), 300)}",
        expected=3,
        actual=len(restart_entries),
    )
    restart_ok, restart_snaps, restart_state, _ = s.wait_for_cluster_state(
        metrics_ports, args.timeout, wrong_index, procs=restart_entries, require_readyz=True
    )
    s.save_metric_snapshots(restart_snaps, metrics_root, "original_after")
    restart_commit = restart_state.get("common_commit_index")
    ensure(
        checks,
        "original.restarted_and_converged",
        restart_ok and restart_commit is not None and restart_commit >= wrong_index,
        detail=(
            f"leader_node={restart_state.get('leader_node')} term={restart_state.get('term')} "
            f"commit={restart_commit} applied={restart_state.get('common_applied_index')} "
            f"required_min={wrong_index}; reason={s.clip(restart_state.get('reason', ''), 300)}"
        ),
        expected=f">= {wrong_index}",
        actual=restart_commit,
    )
    record_phase(timings, "original_restart", started_at, t0)
    emit(
        args,
        f"[pitr] original cluster restarted from its own data dirs: leader=node{restart_state.get('leader_node')} "
        f"commit={restart_commit} (>= wrong index {wrong_index})",
    )

    started_at, t0 = now_iso(), time.monotonic()
    original_suite = run_query_suite(
        "original",
        raft_ports,
        sql_root,
        query_root,
        wrong_expected,
        checks,
        args.timeout,
        wrong_plan_rows,
    )
    original_probes = [
        (f"present_{row[0]}", f"SELECT COUNT(*) FROM order_events WHERE event_id={row[0]};", 1) for row in wrong_rows
    ]
    original_probes += [
        ("present_id_ge_9001", "SELECT COUNT(*) FROM order_events WHERE event_id>=9001;", len(wrong_rows)),
        (
            "present_id_ge_9001_sum_amount",
            "SELECT SUM(amount) FROM order_events WHERE event_id>=9001;",
            wrong_index_delta["net_amount"],
        ),
    ]
    original_probe_records = run_scalar_probes(
        "original_presence", raft_ports, original_probes, sql_root, query_root, checks, args.timeout, "original"
    )
    original_not_rolled_back = (
        original_suite["observed"]["count"] == baseline_expected["count"] + len(wrong_rows)
        and original_suite["observed"]["net_amount"] == baseline_expected["net_amount"] + wrong_index_delta["net_amount"]
        and original_suite["observed"]["net_amount"] != restored_suite["observed"]["net_amount"]
    )
    add_check(
        checks,
        "original.not_rolled_back_by_pitr",
        original_not_rolled_back,
        detail=(
            f"original COUNT={original_suite['observed']['count']} SUM(amount)={original_suite['observed']['net_amount']} "
            f"vs restored COUNT={restored_suite['observed']['count']} SUM(amount)={restored_suite['observed']['net_amount']}; "
            f"wrong-id probes ok={all(rec['ok'] for rec in original_probe_records)}"
        ),
        expected={
            "count": baseline_expected["count"] + len(wrong_rows),
            "net_amount": baseline_expected["net_amount"] + wrong_index_delta["net_amount"],
        },
        actual={"count": original_suite["observed"]["count"], "net_amount": original_suite["observed"]["net_amount"]},
    )
    result["original_after_restore"] = {
        "converged": restart_state,
        "observed": original_suite["observed"],
        "expected": wrong_expected,
        "queries_all_ok": original_suite["all_ok"],
        "queries_passed": original_suite["queries_passed"],
        "queries_total": original_suite["queries_total"],
        "queries_file": str(query_root / "original.json"),
        "rows_match": original_suite["rows_match"],
        "rows_sha256": original_suite["rows_sha256"],
        "ids_present_probes": [
            {"slug": rec["label"], "sql": rec["sql"], "expected": rec["expected"], "actual": rec["actual"], "ok": rec["ok"]}
            for rec in original_probe_records
        ],
        "probes_file": str(query_root / "original_presence.json"),
        "log_files": [entry["log_path"] for entry in restart_entries],
        "rollback_observed": not original_not_rolled_back,
    }
    ensure(
        checks,
        "original.all_queries_match_wrong_state",
        original_suite["all_ok"] and all(rec["ok"] for rec in original_probe_records) and original_not_rolled_back,
        detail=(
            f"suite passed {original_suite['queries_passed']}/{original_suite['queries_total']}; "
            f"failed={original_suite['failed']}; probes_ok={all(rec['ok'] for rec in original_probe_records)}; "
            f"not_rolled_back={original_not_rolled_back}"
        ),
    )
    record_phase(timings, "original_queries", started_at, t0)
    oob = original_suite["observed"]
    emit(
        args,
        f"[pitr] original cluster after PITR still holds wrong batch: COUNT={oob['count']} SUM(amount)={oob['net_amount']} "
        f"(restored node remains {rob['count']}/{rob['net_amount']})",
    )

    started_at, t0 = now_iso(), time.monotonic()
    restart_stop = stop_and_verify(
        restart_entries, restart_handles, raft_ports + metrics_ports, runtime_dir, "original_restarted"
    )
    result["original_after_restore"]["stop"] = restart_stop
    ensure(
        checks,
        "original.stopped_again",
        restart_stop["ok"],
        detail=(
            f"nodes_stopped={restart_stop['nodes_stopped']} rc={restart_stop['returncodes']} "
            f"leftover={restart_stop['leftover_processes']} open_ports={restart_stop['open_ports']}"
        ),
        expected="all 3 restarted nodes stopped, no marker processes, 6 ports closed",
        actual={"stopped": restart_stop["nodes_stopped"], "open_ports": restart_stop["open_ports"]},
    )
    record_phase(timings, "stop_original_restarted", started_at, t0)


# ── Cleanup ─────────────────────────────────────────────────────────────────
def finalize_cleanup(state, checks, runtime_dir, keep):
    entries = state.get("entries", [])
    handles = state.get("handles", [])
    raft_ports = state.get("raft_ports", [])
    metrics_ports = state.get("metrics_ports", [])
    # Defensive stop in case the scenario aborted while some process was alive.
    try:
        s.stop_process_set(entries, s.SHUTDOWN_GRACE_SECONDS)
    except Exception:
        pass
    cleanup_tier = s.cleanup_tier(entries, handles, list(raft_ports), list(metrics_ports), Path(runtime_dir), keep)
    cleanup_temp = s.cleanup_temp_root(Path(runtime_dir), keep)
    add_check(
        checks,
        "cleanup.nodes_stopped",
        cleanup_tier.get("nodes_stopped"),
        detail=f"stop_records={cleanup_tier.get('nodes')} leftover={cleanup_tier.get('leftover_processes')} killed={cleanup_tier.get('leftover_killed_pids')}",
        expected="all node processes stopped",
        actual=cleanup_tier.get("nodes_stopped"),
    )
    add_check(
        checks,
        "cleanup.ports_closed",
        cleanup_tier.get("ports_closed"),
        detail=f"ports={cleanup_tier.get('ports')} open_ports_after={cleanup_tier.get('open_ports_after')}",
        expected="no open ports",
        actual=cleanup_tier.get("open_ports_after"),
    )
    add_check(
        checks,
        "cleanup.no_leftover_processes",
        not cleanup_tier.get("leftover_processes"),
        detail=f"leftover_processes={cleanup_tier.get('leftover_processes')} killed={cleanup_tier.get('leftover_killed_pids')}",
        expected="[]",
        actual=cleanup_tier.get("leftover_processes"),
    )
    add_check(
        checks,
        "cleanup.runtime_dir_ok",
        cleanup_tier.get("runtime_ok"),
        detail=(
            f"runtime_dir={cleanup_tier.get('runtime_dir')} keep={keep} "
            f"runtime_removed={cleanup_tier.get('runtime_removed')} exists_after={cleanup_tier.get('runtime_exists_after')} "
            f"error={cleanup_tier.get('error')}"
        ),
        expected="kept (--keep) or removed",
        actual=f"exists_after={cleanup_tier.get('runtime_exists_after')}",
    )
    add_check(
        checks,
        "cleanup.temp_root_ok",
        cleanup_temp.get("ok"),
        detail=f"temp_root={cleanup_temp.get('temp_root')} removed={cleanup_temp.get('temp_root_removed')} exists_after={cleanup_temp.get('temp_root_exists_after')} leftover={cleanup_temp.get('leftover_processes')} error={cleanup_temp.get('error')}",
        expected="no marker processes; temp root removed unless --keep",
        actual=cleanup_temp.get("ok"),
    )
    return {"runtime_dir": str(runtime_dir), "keep": bool(keep), "cleanup_tier": cleanup_tier, "cleanup_temp_root": cleanup_temp}


# ── Report writing ──────────────────────────────────────────────────────────
def _fmt(value):
    if value is None:
        return "n/a"
    if isinstance(value, bool):
        return "yes" if value else "no"
    return str(value)


def _md_table(headers, rows):
    lines = ["| " + " | ".join(str(h) for h in headers) + " |", "|" + "|".join("---" for _ in headers) + "|"]
    for row in rows:
        lines.append("| " + " | ".join(_fmt(cell).replace("|", "\\|") for cell in row) + " |")
    return "\n".join(lines)


def build_report(result):
    opts = result.get("options", {})
    indices = result.get("indices", {})
    env = result.get("environment", {}) or {}
    model = result.get("model", {}) or {}
    snap = result.get("snapshot", {}) or {}
    pitr = result.get("pitr", {}) or {}
    info = pitr.get("info", {}) or {}
    cluster = result.get("cluster", {}) or {}
    baseline = result.get("baseline", {}) or {}
    wrong = result.get("wrong_batch", {}) or {}
    restored = result.get("restored", {}) or {}
    original = result.get("original_after_restore", {}) or {}
    wal = result.get("wal_archive", {}) or {}
    cleanup = result.get("cleanup", {}) or {}
    tier_cleanup = cleanup.get("cleanup_tier", {}) or {}
    temp_cleanup = cleanup.get("cleanup_temp_root", {}) or {}
    b_obs = baseline.get("observed") or {}
    w_obs = wrong.get("observed") or {}
    r_obs = restored.get("observed") or {}
    o_obs = original.get("observed") or {}
    b_exp = baseline.get("expected") or {}
    w_exp = wrong.get("expected") or {}
    b_index = indices.get("baseline_index")
    w_index = indices.get("wrong_index")
    s_index = indices.get("snapshot_index")
    failed = result.get("failed_checks", [])
    design = result.get("design", {}) or {}
    plan_count = design.get("plan_row_count", model.get("row_count"))
    subset_count = design.get("restore_event_count", model.get("restore_event_count", b_exp.get("count")))
    prefix_count = design.get("snapshot_prefix_events")
    tail_count = design.get("tail_events", (b_index - s_index) if isinstance(b_index, int) and isinstance(s_index, int) else 5)

    lines = []
    lines.append("# E-commerce Daily Reconciliation and PITR Showcase (Act 4/6)")
    lines.append("")
    lines.append(f"- **Run directory:** `{result.get('run_dir')}`")
    lines.append(
        f"- **Run stamp:** `{result.get('run_stamp')}`; started `{result.get('started_at')}`, "
        f"finished `{result.get('finished_at')}`, duration {_fmt(result.get('duration_ms'))} ms"
    )
    lines.append(
        f"- **Environment:** Linux kernel `{env.get('kernel')}` (WSL={_fmt(env.get('wsl'))}), "
        f"Python `{env.get('python_version')}`, git branch `{env.get('git_branch')}`, HEAD `{env.get('git_head')}`"
    )
    lines.append(
        f"- **Model:** profile `{opts.get('profile', model.get('profile'))}`, seed `{opts.get('seed', model.get('seed'))}`, "
        f"plan rows `{plan_count}`; PITR subset = first `{subset_count}` plan rows (event_id 1..{subset_count})"
    )
    lines.append(f"- **Command:** `{result.get('command_line', '')}`")
    lines.append(
        f"- **Overall result: {result.get('status')}** — {result.get('checks_passed')}/{result.get('checks_total')} checks passed"
    )
    lines.append("")
    lines.append(
        f"> **Scope / do-not-overclaim:** this is a small functional recovery demonstration ({subset_count} planned subset "
        f"order events + {len(wrong.get('events', []))} erroneous events out of a {plan_count}-event plan, one WSL2 host, one "
        "local 3-node cluster). PITR produces a **restored node/database** at the target Raft index from archived snapshot + "
        "WAL; it is **not** an automatic in-place rollback of the original cluster. Timings are single-run observations, "
        "not performance claims."
    )
    lines.append("")

    lines.append("## 1. Baseline -> wrong batch -> restored target")
    lines.append("")
    lines.append(
        f"The PITR act uses the deterministic first {subset_count} events of the {plan_count}-event smoke plan "
        f"(event_id 1..{subset_count}), selected by event_id order. Snapshot `snap-{s_index}` was taken after the first "
        f"{prefix_count} subset events; the remaining {tail_count} legitimate events were replayed from WAL to target "
        f"index `{b_index}`. "
        f"The wrong batch occupies indices `{(b_index + 1) if isinstance(b_index, int) else 'n/a'}..{w_index}`."
    )
    lines.append("")
    lines.append(
        f"> **Why a {subset_count}-event subset?** The full {plan_count}-event attempt passed all live-cluster checks "
        "(98/99: 220-event baseline, wrong batch to 225 events, 27/27 queries per phase) but `bustub-replica --archive-now` "
        "aborted with `bustub::Exception: Tuple ID out of range` while reopening the 215-row snapshot. Standalone probes "
        "showed this build's SQL snapshot restore / WAL tail apply works up to ~186 rows and fails at ~188+ rows "
        "(one BusTub table-heap page); restoring all 220 rows would require core changes, which were out of scope. "
        "The failed full-plan evidence is kept under `artifacts/ecommerce-showcase/pitr_20261226_114411/` and "
        "`pitr_20261226_115057/`. The subset ledger is recomputed from `plan.csv` and checked against pinned constants."
    )
    lines.append("")
    rows = [
        ("COUNT(*)", b_exp.get("count"), b_obs.get("count"), w_obs.get("count"), r_obs.get("count"), o_obs.get("count")),
        ("SUM(amount) net", b_exp.get("net_amount"), b_obs.get("net_amount"), w_obs.get("net_amount"), r_obs.get("net_amount"), o_obs.get("net_amount")),
        ("SUM(event_id)", b_exp.get("event_id_sum"), b_obs.get("event_id_sum"), w_obs.get("event_id_sum"), r_obs.get("event_id_sum"), o_obs.get("event_id_sum")),
        ("SUM(order_id)", b_exp.get("order_id_sum"), b_obs.get("order_id_sum"), w_obs.get("order_id_sum"), r_obs.get("order_id_sum"), o_obs.get("order_id_sum")),
        ("Refund count (kind=5)", b_exp.get("refund_count"), b_obs.get("refund_count"), w_obs.get("refund_count"), r_obs.get("refund_count"), o_obs.get("refund_count")),
        ("Refund amount (kind=5)", b_exp.get("refund_amount"), b_obs.get("refund_amount"), w_obs.get("refund_amount"), r_obs.get("refund_amount"), o_obs.get("refund_amount")),
    ]
    lines.append(
        _md_table(
            [
                "Metric",
                f"Expected at target (subset ledger, event_id 1..{subset_count})",
                f"Baseline DB (index {b_index})",
                f"Wrong-batch DB (index {w_index})",
                f"Restored node (target {b_index})",
                f"Original cluster after PITR (restarted, index {original.get('converged', {}).get('common_commit_index')})",
            ],
            rows,
        )
    )
    lines.append("")
    lines.append(
        f"Target vs wrong-batch deltas: count +{len(wrong.get('events', []))}, "
        f"net {wrong.get('expected_delta', {}).get('net_amount')}, "
        f"event_id sum +{wrong.get('expected_delta', {}).get('event_id_sum')}, "
        f"order_id sum +{wrong.get('expected_delta', {}).get('order_id_sum')}, "
        f"refund count +{wrong.get('expected_delta', {}).get('refund_count')}, "
        f"refund amount {wrong.get('expected_delta', {}).get('refund_amount')}."
    )
    lines.append("")
    wrong_events = wrong.get("events", [])
    if wrong_events:
        lines.append(
            _md_table(
                ["event_id", "order_id", "order_kind", "channel", "amount"],
                [tuple(row) for row in wrong_events],
            )
        )
        lines.append("")
    lines.append(
        f"- Baseline query checks: {_fmt(baseline.get('queries_passed'))}/{_fmt(baseline.get('queries_total'))} ok; "
        f"row set matches subset plan rows 1..{subset_count}: {_fmt(baseline.get('rows_match'))}; sha256 `{baseline.get('rows_sha256')}`"
    )
    lines.append(
        f"- Wrong-state query checks: {_fmt(wrong.get('queries_passed'))}/{_fmt(wrong.get('queries_total'))} ok; "
        f"row set matches subset plan + wrong rows: {_fmt(wrong.get('rows_match'))}; sha256 `{wrong.get('rows_sha256')}`"
    )
    lines.append(
        f"- Restored-node query checks: {_fmt(restored.get('queries_passed'))}/{_fmt(restored.get('queries_total'))} ok; "
        f"row set matches the subset plan exactly: {_fmt(restored.get('rows_match'))}; sha256 `{restored.get('rows_sha256')}` "
        f"(equals baseline: {_fmt(restored.get('rows_sha256_matches_baseline'))}); wrong ids absent: "
        f"{_fmt(all(v.get('ok') for v in (restored.get('wrong_ids_absent') or {}).values()))}"
    )
    lines.append(
        f"- Original-cluster-after-PITR query checks: {_fmt(original.get('queries_passed'))}/{_fmt(original.get('queries_total'))} ok; "
        f"row set matches subset plan + wrong rows: {_fmt(original.get('rows_match'))}; rollback_observed: {_fmt(original.get('rollback_observed'))}"
    )
    lines.append("")

    lines.append("## 2. Raft indices, archive and PITR metadata")
    lines.append("")
    idx_rows = [
        ("startup common commit", indices.get("startup_commit"), "initial elected-cluster entry"),
        ("after CREATE TABLE", indices.get("ddl_commit"), "Table created once, never retried"),
        ("after prefix load = snapshot index", s_index, f"{prefix_count} planned subset INSERTs"),
        ("after tail load = PITR target", b_index, f"last {tail_count} planned subset INSERTs replayed from WAL"),
        ("after wrong batch", w_index, f"{len(wrong_events)} erroneous INSERTs (outside plan.csv)"),
    ]
    lines.append(_md_table(["Raft log position", "index", "what happens there"], idx_rows))
    lines.append("")
    meta_rows = [
        ("snapshot", f"snap-{s_index} / term {snap.get('term')} / {snap.get('bytes')} bytes / crc32 {snap.get('state_crc')}"),
        ("snapshot archive wait", f"{_fmt(snap.get('archive_wait_ms'))} ms; {_fmt(snap.get('archive_meta_check_text'))}"),
        ("snapshot leader", f"node{snap.get('leader_node')}; local generation `{snap.get('local_generation')}`"),
        ("WAL archive", f"{len(wal.get('seeded_segments', []))} seeded segment(s) -> {len((wal.get('objects') or {}).get('segments', []))} object(s); manifest first_index={wal.get('first_index')} last_index={wal.get('last_index')}"),
        ("archive-now", f"rc={_fmt((wal.get('archive_now') or {}).get('returncode'))}, {_fmt((wal.get('archive_now') or {}).get('duration_ms'))} ms"),
        ("bustub-pitr restore", f"rc={_fmt(pitr.get('returncode'))}, {_fmt(pitr.get('duration_ms'))} ms, mode `{info.get('restore_mode')}`"),
        ("PITR_INFO", f"snapshot_index={info.get('snapshot_index')} snapshot_term={info.get('snapshot_term')} target_index={info.get('target_index')} target_term={info.get('target_term')} last_wal_index={info.get('last_wal_index')} records_replayed={info.get('records_replayed')} segments_emitted={info.get('segments_emitted')} hard_state_term={info.get('hard_state_term')} voted_for={info.get('voted_for')} state_machine={info.get('state_machine')} (metadata only)"),
        ("restored node", f"/readyz={restored.get('readyz', {}).get('body')} /healthz={restored.get('healthz', {}).get('body')} raft_term={restored.get('metrics', {}).get('raft_term')} raft_snapshot_index={restored.get('metrics', {}).get('raft_snapshot_index')} raft_apply_lag={restored.get('metrics', {}).get('raft_apply_lag')} apply_index={restored.get('metrics', {}).get('raft_last_applied')}"),
    ]
    lines.append(_md_table(["Item", "observed"], meta_rows))
    lines.append("")

    lines.append("## 3. Per-kind and per-channel reconciliation")
    lines.append("")
    group_rows = []
    for group_key, label in (("by_kind", "order_kind"), ("by_channel", "channel")):
        names = {}
        for key, entry in (model.get("expected_by_kind" if group_key == "by_kind" else "expected_by_channel") or {}).items():
            names[str(key)] = entry.get("name", "")
        for key in sorted(b_exp.get(group_key, {}), key=lambda value: int(value)):
            exp = b_exp[group_key][key]
            def cell(obs):
                entry = (obs.get(group_key) or {}).get(key)
                return f"{entry['count']} / {entry['amount']}" if entry else "n/a"
            group_rows.append(
                (
                    label,
                    f"{key} ({names.get(key, '')})",
                    f"{exp['count']} / {exp['amount']}",
                    cell(b_obs),
                    cell(w_obs),
                    cell(r_obs),
                    cell(o_obs),
                )
            )
    lines.append(
        _md_table(
            ["Group", "Key", "Ledger (expected at target)", "Baseline", "Wrong batch", "Restored node", "Original after PITR"],
            group_rows,
        )
    )
    lines.append("")
    lines.append("Each cell is `COUNT / SUM(amount)`. Per-group values are taken from the sql-client query records.")

    lines.append("")
    lines.append("## 4. Phase timings (this run only)")
    lines.append("")
    lines.append(
        _md_table(
            ["Phase", "Duration (ms)", "Started"],
            [(entry.get("phase"), entry.get("duration_ms"), entry.get("started_at")) for entry in result.get("timings", [])],
        )
    )
    lines.append("")

    lines.append("## 5. Checks")
    lines.append("")
    lines.append(f"- Passed **{result.get('checks_passed')}/{result.get('checks_total')}**; failed **{len(failed)}**.")
    if result.get("fatal_error"):
        lines.append(f"- Fatal error: `{result.get('fatal_error')}`")
    if failed:
        lines.append("")
        lines.append(_md_table(["Failed check", "Detail"], [(item.get("name"), s.clip(item.get("detail", ""), 400)) for item in failed]))
    else:
        lines.append("- No failed checks.")
    lines.append("")

    lines.append("## 6. Cleanup")
    lines.append("")
    cleanup_rows = [
        ("runtime / temp root", cleanup.get("runtime_dir")),
        ("--keep", cleanup.get("keep")),
        ("node processes stopped", tier_cleanup.get("nodes_stopped")),
        ("node exit codes", tier_cleanup.get("nodes")),
        ("leftover marker processes after cleanup", tier_cleanup.get("leftover_processes")),
        ("ports used", tier_cleanup.get("ports")),
        ("ports still open", tier_cleanup.get("open_ports_after")),
        ("runtime dir removed", tier_cleanup.get("runtime_removed")),
        ("runtime dir exists after", tier_cleanup.get("runtime_exists_after")),
        ("temp root ok", temp_cleanup.get("ok")),
    ]
    lines.append(_md_table(["Item", "observed"], [(a, s.clip(json.dumps(b, ensure_ascii=False) if isinstance(b, (list, dict)) else str(b), 500)) for a, b in cleanup_rows]))
    lines.append("")

    lines.append("## 7. Limitations and boundaries")
    lines.append("")
    for item in result.get("limitations", []):
        lines.append(f"- {item}")
    lines.append("")

    lines.append("## 8. Evidence index (relative to this report)")
    lines.append("")
    evidence = [
        ("pitr_summary.json", "full machine-readable summary (options, environment, indices, observed/expected, checks, cleanup)"),
        ("model/plan.csv", "220-row deterministic smoke order plan (event_id, order_id, order_kind, channel, amount)"),
        ("model/expected_ledger.json", "expected ledger of the full 220-event plan (totals, by_kind, by_channel)"),
        ("model/restore_subset_plan.csv", f"{subset_count}-row subset actually loaded (first {subset_count} plan rows, event_id 1..{subset_count})"),
        ("model/restore_subset_ledger.json", "recomputed subset ledger + hashes used for PITR reconciliation"),
        ("wrong_batch.sql", "the 5 erroneous INSERT statements applied after the snapshot"),
        ("sql/baseline_inserts.jsonl", f"per-INSERT raw results for the {subset_count} planned writes (prefix + tail)"),
        ("sql/wrong_inserts.jsonl", "per-INSERT raw results for the 5 wrong writes"),
        ("sql/ddl/00_create_table.*", "CREATE TABLE command, stdout/stderr and metadata"),
        ("queries/baseline.json", "baseline reconciliation queries, parsed values and expected ledger"),
        ("queries/wrong.json", "wrong-state reconciliation queries and expected wrong totals"),
        ("queries/wrong_presence.json", "wrong-id presence probes on the live cluster"),
        ("queries/restored.json", "restored-node reconciliation queries, parsed values and expected ledger"),
        ("queries/restored_absent.json", "wrong-id absence probes on the restored node"),
        ("queries/original.json", "original-cluster-after-PITR reconciliation queries (still wrong state)"),
        ("queries/original_presence.json", "wrong-id presence probes on the restarted original cluster"),
        ("sql/<phase>/*.stdout", "raw SQL client output for every reconciliation query (baseline, wrong, restored, original)"),
        ("sql/restored_absent/*.stdout, sql/wrong_presence/*.stdout, sql/original_presence/*.stdout", "raw SQL client output for probes"),
        ("snapshot/raftctl_snapshot.json", "raftctl --snapshot command/output; snapshot/raftctl_snapshot.stdout/.stderr"),
        ("snapshot/snapshot_MANIFEST.txt, snapshot/ARCHIVE_META.txt, snapshot/archived_MANIFEST.txt", "snapshot manifest + archive metadata copies"),
        ("snapshot/archive_meta_check.txt", "MANIFEST / ARCHIVE_META / state.bin index, term, bytes, crc32 cross-check"),
        ("archive/archive_now.json", "bustub-replica --archive-now command/output; archive/archive_now.stdout/.stderr"),
        ("archive/wal_archive.manifest.txt, archive/wal_timeline.jsonl", "archived WAL manifest + timeline copies"),
        ("pitr/pitr_restore.json", "bustub-pitr restore command/output; pitr/pitr_restore.stdout/.stderr"),
        ("pitr/PITR_INFO.txt, pitr/PITR_WAL_META.txt", "PITR metadata (snapshot/target index, mode, replayed records, terms, vote)"),
        ("pitr/hard_state.root.restore.bin, pitr/hard_state.raft.restore.bin, pitr/hst_prestart.json", "pre-start HST1 copies + parsed audit"),
        ("nodes/node_*.log, nodes/restored_node.log, nodes/original_restarted_node_*.log", "raw replica stdout/stderr for every process started"),
        ("metrics/*.txt", "raw /metrics snapshots at startup, post-DDL, pre-snapshot, baseline, wrong, restored node, original restarted cluster"),
        ("cleanup.json, environment.json", "cleanup audit and environment / binary hashes"),
    ]
    lines.append(_md_table(["Evidence", "Contents"], evidence))
    lines.append("")

    lines.append("## 9. Rerun")
    lines.append("")
    lines.append("```bash")
    lines.append(result.get("rerun_command", "python3 scripts/demo/showcase_ecommerce_pitr.py"))
    lines.append("```")
    lines.append("")
    return "\n".join(lines) + "\n"


def compact_summary(result):
    indices = result.get("indices", {}) or {}
    pitr = result.get("pitr", {}) or {}
    cleanup = result.get("cleanup", {}) or {}
    tier = cleanup.get("cleanup_tier", {}) or {}
    temp = cleanup.get("cleanup_temp_root", {}) or {}
    return {
        "schema": SCHEMA,
        "status": result.get("status"),
        "run_dir": result.get("run_dir"),
        "checks_passed": result.get("checks_passed"),
        "checks_total": result.get("checks_total"),
        "seed": (result.get("options") or {}).get("seed"),
        "profile": (result.get("options") or {}).get("profile"),
        "plan_row_count": (result.get("design") or {}).get("plan_row_count"),
        "restore_event_count": (result.get("design") or {}).get("restore_event_count"),
        "snapshot_prefix_events": (result.get("design") or {}).get("snapshot_prefix_events"),
        "tail_events": (result.get("design") or {}).get("tail_events"),
        "snapshot_index": indices.get("snapshot_index"),
        "target_index": indices.get("baseline_index"),
        "wrong_index": indices.get("wrong_index"),
        "records_replayed": (pitr.get("info") or {}).get("records_replayed"),
        "restore_mode": (pitr.get("info") or {}).get("restore_mode"),
        "baseline": (result.get("baseline") or {}).get("observed"),
        "wrong": (result.get("wrong_batch") or {}).get("observed"),
        "restored": (result.get("restored") or {}).get("observed"),
        "original_after_restore": (result.get("original_after_restore") or {}).get("observed"),
        "cleanup_ok": bool(tier.get("runtime_ok") and tier.get("nodes_stopped") and tier.get("ports_closed") and temp.get("ok")),
        "duration_ms": result.get("duration_ms"),
        "fatal_error": result.get("fatal_error"),
    }


def print_human_summary(result, args):
    emit(args, "")
    emit(args, "=== e-commerce daily reconciliation + PITR showcase ===")
    emit(
        args,
        f"status: {result.get('status')}  checks: {result.get('checks_passed')}/{result.get('checks_total')}  "
        f"duration: {_fmt(result.get('duration_ms'))} ms",
    )
    indices = result.get("indices", {}) or {}
    emit(
        args,
        f"indices: snapshot={indices.get('snapshot_index')} target={indices.get('baseline_index')} "
        f"wrong_batch_end={indices.get('wrong_index')} records_replayed={(result.get('pitr') or {}).get('info', {}).get('records_replayed')}",
    )
    for label, key in (
        ("baseline", "baseline"),
        ("wrong batch", "wrong_batch"),
        ("restored node", "restored"),
        ("original after PITR", "original_after_restore"),
    ):
        obs = (result.get(key) or {}).get("observed") or {}
        if obs:
            emit(
                args,
                f"{label}: COUNT={obs.get('count')} SUM(amount)={obs.get('net_amount')} "
                f"SUM(event_id)={obs.get('event_id_sum')} SUM(order_id)={obs.get('order_id_sum')} "
                f"refund_count={obs.get('refund_count')} refund_amount={obs.get('refund_amount')}",
            )
    failed = result.get("failed_checks", [])
    if failed:
        emit(args, f"failed checks ({len(failed)}):")
        for item in failed:
            emit(args, f"  - {item.get('name')}: {s.clip(item.get('detail', ''), 300)}")
    if result.get("fatal_error"):
        emit(args, f"fatal error: {result.get('fatal_error')}")
    cleanup = (result.get("cleanup") or {}).get("cleanup_tier", {}) or {}
    emit(
        args,
        f"cleanup: nodes_stopped={cleanup.get('nodes_stopped')} ports_closed={cleanup.get('ports_closed')} "
        f"leftover={cleanup.get('leftover_processes')} runtime_removed={cleanup.get('runtime_removed')} "
        f"runtime_kept={cleanup.get('runtime_dir_kept')}",
    )
    emit(args, f"summary: {Path(result.get('run_dir')) / 'pitr_summary.json'}")
    emit(args, f"report : {Path(result.get('run_dir')) / 'pitr_report.md'}")


def build_parser():
    parser = argparse.ArgumentParser(
        description=(
            "E-commerce showcase Act 4/6: wrong batch -> PITR restore with real order_events data "
            "(snapshot + file:// WAL archive -> bustub-pitr restore --target-index -> restored node). "
            "Small functional recovery demonstration, not a benchmark."
        )
    )
    parser.add_argument("--seed", type=int, default=DEFAULT_SEED, help=f"order model seed (default {DEFAULT_SEED}; only the verified smoke ledger is accepted)")
    parser.add_argument(
        "--out-root",
        default=None,
        help="evidence root directory (default: <repo>/artifacts/ecommerce-showcase)",
    )
    parser.add_argument("--keep", action="store_true", help="keep the /tmp runtime directory (node data, object store, restored dir) after the run")
    parser.add_argument(
        "--timeout",
        type=float,
        default=DEFAULT_TIMEOUT_SECONDS,
        help="per-step timeout in seconds for SQL/tool calls and convergence waits (default 180)",
    )
    parser.add_argument("--profile", default=PROFILE, help="order model profile (only 'smoke' is defined)")
    parser.add_argument(
        "--ci",
        action="store_true",
        help="print exactly one compact JSON summary object on stdout (human progress goes to stderr and files)",
    )
    return parser


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.profile != PROFILE:
        parser.error(f"--profile only supports {PROFILE!r} (the only profile defined by ecommerce_order_model.py)")
    if args.seed != DEFAULT_SEED:
        parser.error(
            f"--seed {args.seed} is not the verified smoke ledger seed; this Act 4/6 scenario is pinned to {DEFAULT_SEED} "
            "so the documented totals/checksums remain valid"
        )
    if not (args.timeout > 0):
        parser.error("--timeout must be positive")

    out_root = s.resolve_out_root(args.out_root if args.out_root is not None else str(DEFAULT_OUT_ROOT))
    try:
        run_dir, stamp = make_run_dir(out_root)
        runtime_dir = Path(tempfile.mkdtemp(prefix="ecommerce-showcase-pitr-"))
    except Exception as exc:
        print(f"showcase_ecommerce_pitr: cannot prepare run/runtime directories: {type(exc).__name__}: {exc}", file=sys.stderr)
        return 2

    checks = []
    timings = []
    state = {"entries": [], "handles": [], "ports": []}
    started_at = now_iso()
    started_mono = time.monotonic()
    rerun_parts = ["python3", "scripts/demo/showcase_ecommerce_pitr.py", "--seed", str(args.seed), "--profile", args.profile, "--timeout", _fmt(args.timeout)]
    if args.out_root is not None:
        rerun_parts += ["--out-root", str(args.out_root)]
    if args.keep:
        rerun_parts.append("--keep")
    if args.ci:
        rerun_parts.append("--ci")
    result = {
        "schema": SCHEMA,
        "status": "FAIL",
        "run_dir": str(run_dir),
        "run_stamp": stamp,
        "started_at": started_at,
        "finished_at": None,
        "duration_ms": None,
        "options": {
            "seed": args.seed,
            "profile": args.profile,
            "timeout": args.timeout,
            "keep": bool(args.keep),
            "ci": bool(args.ci),
            "out_root": str(out_root),
        },
        "command": [sys.executable] + sys.argv if argv is None else [sys.executable, str(SCRIPT_PATH)] + list(argv),
        "command_line": " ".join(rerun_parts),
        "rerun_command": " ".join(rerun_parts),
        "environment": {},
        "design": {},
        "timings": timings,
        "indices": {},
        "checks": checks,
        "limitations": list(LIMITATIONS),
    }
    error = None
    try:
        run_scenario(args, run_dir, runtime_dir, checks, result, state)
    except ScenarioAbort as exc:
        error = str(exc)
    except Exception as exc:  # unexpected: keep traceback in evidence, still clean up
        import traceback

        error = f"{type(exc).__name__}: {exc}"
        s.write_text(run_dir / "fatal_traceback.txt", traceback.format_exc())
    finally:
        cleanup = finalize_cleanup(state, checks, runtime_dir, args.keep)
        result["cleanup"] = cleanup
        s.write_json(run_dir / "cleanup.json", cleanup)

    result["finished_at"] = now_iso()
    result["duration_ms"] = round((time.monotonic() - started_mono) * 1000, 1)
    result["fatal_error"] = error
    result["checks_passed"] = sum(1 for item in checks if item.get("ok"))
    result["checks_total"] = len(checks)
    result["failed_checks"] = [
        {"name": item.get("name"), "detail": item.get("detail", "")} for item in checks if not item.get("ok")
    ]
    result["status"] = "PASS" if (not result["failed_checks"] and error is None) else "FAIL"

    s.write_json(run_dir / "pitr_summary.json", result)
    try:
        report_text = build_report(result)
    except Exception as exc:  # report generation must never hide the actual result
        import traceback

        report_text = (
            "# E-commerce Daily Reconciliation and PITR Showcase (Act 4/6)\n\n"
            f"- **Overall result: {result['status']}** — {result['checks_passed']}/{result['checks_total']} checks passed\n"
            f"- **Run directory:** `{run_dir}`\n"
            f"- **Report generation error:** `{type(exc).__name__}: {exc}`\n\n"
            "```text\n" + traceback.format_exc() + "\n```\n\n"
            + "\n".join(f"- {item.get('name')}: {item.get('detail', '')}" for item in result["failed_checks"])
        )
        s.write_text(run_dir / "report_generation_error.txt", traceback.format_exc())
    s.write_text(run_dir / "pitr_report.md", report_text)

    if args.ci:
        print(json.dumps(compact_summary(result), ensure_ascii=False, separators=(",", ":")))
    else:
        print_human_summary(result, args)
    return 0 if result["status"] == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
