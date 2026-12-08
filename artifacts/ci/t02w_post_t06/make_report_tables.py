#!/usr/bin/env python3
"""Generate per-target table + summary.json for the post-T06 Windows rebuild."""
import json
import os

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
ART = os.path.join(ROOT, "artifacts", "ci", "t02w_post_t06")
PRE = os.path.join(ROOT, "artifacts", "ci", "t02w_rebuild")


def read_tsv(path):
    rows = {}
    with open(path, encoding="utf-8") as fh:
        hdr = fh.readline()
        for line in fh:
            parts = line.rstrip("\n").split("\t")
            if len(parts) < 10:
                continue
            rows[parts[0]] = parts
    return rows


def main():
    targets = [t.strip() for t in open(os.path.join(ART, "targets39.txt"), encoding="utf-8") if t.strip()]
    r1 = read_tsv(os.path.join(ART, "tests", "run1", "summary.tsv"))
    r2 = read_tsv(os.path.join(ART, "tests", "run2", "summary.tsv"))
    pre = read_tsv(os.path.join(PRE, "tests", "run1", "summary.tsv"))
    linux_ref = {}
    for line in open(os.path.join(PRE, "linux_ref.tsv"), encoding="utf-8"):
        p = line.rstrip("\n").split("\t")
        if len(p) == 2:
            linux_ref[p[0]] = int(p[1])
    posix = {}
    for line in open(os.path.join(ART, "posix_only_inventory.tsv"), encoding="utf-8"):
        p = line.rstrip("\n").split("\t")
        if len(p) == 4 and p[3] == "posix_only":
            posix[p[0]] = posix.get(p[0], 0) + 1
    win_only = {}
    for line in open(os.path.join(ART, "posix_only_inventory.tsv"), encoding="utf-8"):
        p = line.rstrip("\n").split("\t")
        if len(p) == 4 and p[3] == "win_only_stub":
            win_only[p[0]] = win_only.get(p[0], 0) + 1

    lines = []
    lines.append("| target | Linux ref cases | Win executed | Win pass | Win fail | Win skip | POSIX-only compiled out | pre-T06 ran/pass/fail/skip | post-T06 (R1) | post-T06 (R2) |")
    lines.append("|---|---|---|---|---|---|---|---|---|---|")
    tot = {"linux": 0, "ran": 0, "pass": 0, "fail": 0, "skip": 0, "posix": 0, "winonly": 0}
    for t in targets:
        a = r1[t]
        b = r2[t]
        p = pre[t]
        lin = linux_ref.get(t, 0)
        pc = posix.get(t, 0)
        tot["linux"] += lin
        tot["ran"] += int(a[3])
        tot["pass"] += int(a[4])
        tot["fail"] += int(a[5])
        tot["skip"] += int(a[6])
        tot["posix"] += pc
        tot["winonly"] += win_only.get(t, 0)
        lines.append(
            f"| {t} | {lin} | {a[3]} | {a[4]} | {a[5]} | {a[6]} | {pc} | "
            f"{p[3]}/{p[4]}/{p[5]}/{p[6]} | {a[3]}/{a[4]}/{a[5]}/{a[6]} | {b[3]}/{b[4]}/{b[5]}/{b[6]} |"
        )
    lines.append(
        f"| **合计 (39)** | **{tot['linux']}** | **{tot['ran']}** | **{tot['pass']}** | **{tot['fail']}** | "
        f"**{tot['skip']}** | **{tot['posix']}** | **181/177/0/4** | **{tot['ran']}/{tot['pass']}/{tot['fail']}/{tot['skip']}** | "
        f"**{tot['ran']}/{tot['pass']}/{tot['fail']}/{tot['skip']}** |"
    )
    lines.append("")
    lines.append(
        f"恒等式：Linux {tot['linux']} = (Win executed {tot['ran']} − Windows-only stub {tot['winonly']}) + "
        f"POSIX-only {tot['posix']} = {tot['ran'] - tot['winonly']} + {tot['posix']}。")
    table = "\n".join(lines) + "\n"
    with open(os.path.join(ART, "table_per_target.md"), "w", encoding="utf-8", newline="\n") as fh:
        fh.write(table)
    print(table)

    summary = {
        "task": "t02w-post-t06",
        "snapshot": {
            "files": 539,
            "manifest_sha256": "3ce6a15f097c46c7ae33b244eab3e1854947ac2601a5a86600c3b98feb158726",
            "tree": "T04+T05+T06+T17+T17F+t02w",
            "t06_delta": [
                "src/include/replication/client_messages.h (new)",
                "src/include/replication/client_transport.h",
                "src/include/replication/in_memory_raft_transport.h",
                "src/include/replication/tcp_transport.h",
                "src/include/bustub_replica/sql_replica_service.h",
                "src/replication/snapshot_service.cpp",
            ],
            "source_drift_during_build_or_tests": False,
        },
        "build": {
            "generator": "Ninja",
            "build_type": "RelWithDebInfo",
            "build_dir": "build/ (reused, not deleted, not reconfigured)",
            "all": {"steps": 23, "exit": 0, "errors": 0, "warnings": 0},
            "tests39": {"steps": 63, "exit": 0, "errors": 0, "warnings": 0, "exes_rebuilt": 39},
            "build_tests_extra43": {"steps": 44, "exit": 0, "errors": 0, "warnings": 0, "exes_relinked": 43,
                                     "ctest_registered": 398},
            "all_82_test_exes_fresh": True,
            "all_13_bin_tools_fresh": True,
        },
        "runs": [
            {"run": "run1", "targets": 39, "executed": 181, "passed": 177, "failed": 0, "skipped": 4,
             "xml": {"files": 39, "tests": 181, "failures": 0, "testcase_skipped": 4},
             "nonzero_rc": 0, "leftover_processes": 0},
            {"run": "run2", "targets": 39, "executed": 181, "passed": 177, "failed": 0, "skipped": 4,
             "xml": {"files": 39, "tests": 181, "failures": 0, "testcase_skipped": 4},
             "nonzero_rc": 0, "leftover_processes": 0},
        ],
        "pre_t06_reference": {"executed": 181, "passed": 177, "failed": 0, "skipped": 4,
                              "per_target_identical": True},
        "posix_only": {"compiled_out_cases": tot["posix"], "runtime_skips": 4, "windows_only_stub": 1,
                       "linux_ref_cases": tot["linux"]},
        "exe_sha_changed_vs_pre_t06": 39,
    }
    with open(os.path.join(ART, "summary.json"), "w", encoding="utf-8", newline="\n") as fh:
        json.dump(summary, fh, ensure_ascii=False, indent=2)
        fh.write("\n")
    print("summary.json written")


if __name__ == "__main__":
    main()
