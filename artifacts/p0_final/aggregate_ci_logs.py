#!/usr/bin/env python3
"""P0 最终验证：从 ci.sh 的 /tmp 逐 target gtest 日志聚合数字（WSL 全量 CI 证据）。"""
from __future__ import annotations

import glob
import json
import os
import re
import sys

ART = os.path.dirname(os.path.abspath(__file__))
TMP = os.path.join(ART, "logs", "tmp_ci")
OUT = os.path.join(ART, "logs", "ci_aggregate.json")

PASS_RE = re.compile(r"^\[  PASSED  \] (\d+) tests?", re.M)
FAIL_RE = re.compile(r"^\[  FAILED  \] (\d+) tests?", re.M)
SKIP_RE = re.compile(r"^\[  SKIPPED \] (\d+) tests?", re.M)
RAN_RE = re.compile(r"^\[==========\] (\d+) tests? from", re.M)
FAILED_CASE_RE = re.compile(r"^\[  FAILED  \] [A-Za-z0-9_]+\.[A-Za-z0-9_]+", re.M)
FLAKY_RE = re.compile(r"FLAKY-RETRY", re.M)


def parse(path: str) -> dict:
    with open(path, "rb") as fh:
        text = fh.read().decode("utf-8", "replace")
    def last(regex):
        vals = regex.findall(text)
        return int(vals[-1]) if vals else 0
    return {
        "ran": last(RAN_RE),
        "passed": last(PASS_RE),
        "failed": last(FAIL_RE),
        "skipped": last(SKIP_RE),
        "failed_cases": FAILED_CASE_RE.findall(text),
        "flaky_retry": bool(FLAKY_RE.search(text)),
    }


def collect(prefix: str, pattern: str) -> dict:
    rows = {}
    for path in sorted(glob.glob(os.path.join(TMP, pattern))):
        target = os.path.basename(path)
        rows[target] = parse(path)
    totals = {
        "targets": len(rows),
        "ran": sum(r["ran"] for r in rows.values()),
        "passed": sum(r["passed"] for r in rows.values()),
        "failed": sum(r["failed"] for r in rows.values()),
        "skipped": sum(r["skipped"] for r in rows.values()),
    }
    return {"totals": totals, "targets": rows}


def main() -> int:
    data = {
        "base": collect("base", "ci_base_*.log"),
        "asan": collect("asan", "ci_asan_*.log"),
        "tsan": collect("tsan", "ci_tsan_*.log"),
        "ubsan": collect("ubsan", "ci_ubsan_*.log"),
        "cov": collect("cov", "ci_cov_*.log"),
    }
    extra = {}
    for name in ("ci_pitr_unit.log", "ci_pitr.log", "ci_backup.log", "ci_stress.log",
                 "ci_valgrind.log", "ci_valgrind_run.log", "ci_p6_static.log",
                 "ci_dir1_static.log"):
        p = os.path.join(TMP, name)
        if os.path.exists(p):
            with open(p, "rb") as fh:
                txt = fh.read().decode("utf-8", "replace")
            extra[name] = {
                "has_ERROR": bool(re.search(r"ERROR|FAIL|Assertion", txt)),
                "tail": txt.strip().splitlines()[-3:],
            }
    data["extra"] = extra

    # 明确失败用例（跨阶段）
    failures = []
    for stage in ("base", "cov", "asan", "tsan", "ubsan"):
        for target, row in data[stage]["targets"].items():
            if row["failed"] or row["failed_cases"]:
                failures.append({"stage": stage, "target": target, **row})
    data["failures"] = failures

    with open(OUT, "w", encoding="utf-8") as fh:
        json.dump(data, fh, ensure_ascii=False, indent=2)
    print(f"wrote {OUT}")
    for stage in ("base", "asan", "tsan", "ubsan", "cov"):
        t = data[stage]["totals"]
        print(f"{stage:6s} targets={t['targets']:2d} ran={t['ran']:4d} passed={t['passed']:4d} "
              f"failed={t['failed']} skipped={t['skipped']}")
    print(f"failures: {len(failures)}")
    for f in failures:
        print(" ", f["stage"], f["target"], f["failed_cases"][:3])
    return 0


if __name__ == "__main__":
    sys.exit(main())
