#!/usr/bin/env python3
"""Generate tables + summary.json for T18 Windows post-S6 rebuild (39 targets, 3 rounds)."""
import json
import os
import statistics

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
ART = os.path.join(ROOT, "artifacts", "ci", "t18_windows_post_s6")
POST_T06 = os.path.join(ROOT, "artifacts", "ci", "t02w_post_t06")
PRE_T06 = os.path.join(ROOT, "artifacts", "ci", "t02w_rebuild")

RUNS = ["run1", "run2", "run3"]


def read_tsv(path):
    rows = {}
    with open(path, encoding="utf-8") as fh:
        fh.readline()
        for line in fh:
            parts = line.rstrip("\n").split("\t")
            if len(parts) < 10:
                continue
            rows[parts[0]] = parts
    return rows


def xml_totals(run):
    """Recount from the 39 gtest XML files: tests suitename attr, failures, skipped tags."""
    d = os.path.join(ART, "tests", run)
    files = sorted(f for f in os.listdir(d) if f.endswith(".xml"))
    tests = failures = skipped = 0
    for f in files:
        txt = open(os.path.join(d, f), encoding="utf-8", errors="replace").read()
        # <testsuites tests="N" failures="M" ...> (first line)
        head = txt[:400]
        for key, var in (("tests", "t"), ("failures", "f")):
            i = head.find(f'{key}="')
            if i >= 0:
                val = int(head[i + len(key) + 2:].split('"')[0])
                if key == "tests":
                    tests += val
                else:
                    failures += val
        skipped += txt.count("<skipped")
    return {"files": len(files), "tests": tests, "failures": failures, "testcase_skipped": skipped}


def main():
    targets = [t.strip() for t in open(os.path.join(ART, "targets39.txt"), encoding="utf-8") if t.strip()]
    base = read_tsv(os.path.join(POST_T06, "tests", "run1", "summary.tsv"))

    linux_ref = {}
    for line in open(os.path.join(PRE_T06, "linux_ref.tsv"), encoding="utf-8"):
        p = line.rstrip("\n").split("\t")
        if len(p) == 2:
            linux_ref[p[0]] = int(p[1])

    posix = {}
    winonly = {}
    for line in open(os.path.join(ART, "posix_only_inventory.tsv"), encoding="utf-8"):
        p = line.rstrip("\n").split("\t")
        if len(p) == 4 and p[3] == "posix_only":
            posix[p[0]] = posix.get(p[0], 0) + 1
        if len(p) == 4 and p[3] == "win_only_stub":
            winonly[p[0]] = winonly.get(p[0], 0) + 1

    runs = {r: read_tsv(os.path.join(ART, "tests", r, "summary.tsv")) for r in RUNS}
    totals = {}
    for r in RUNS:
        row = runs[r]
        t = {
            "targets": len(row),
            "executed": sum(int(x[3]) for x in row.values()),
            "passed": sum(int(x[4]) for x in row.values()),
            "failed": sum(int(x[5]) for x in row.values()),
            "skipped": sum(int(x[6]) for x in row.values()),
            "nonzero_rc": sum(1 for x in row.values() if x[1] != "0"),
            "missing": sum(1 for x in row.values() if x[1] == "MISSING"),
        }
        t["xml"] = xml_totals(r)
        totals[r] = t

    # baseline totals
    base_tot = {
        "executed": sum(int(x[3]) for x in base.values()),
        "passed": sum(int(x[4]) for x in base.values()),
        "failed": sum(int(x[5]) for x in base.values()),
        "skipped": sum(int(x[6]) for x in base.values()),
    }

    # per-target identical to post-T06 (ran/pass/fail/skip)
    per_target_same = {r: sum(1 for t in targets if runs[r][t][3:7] == base[t][3:7]) for r in RUNS}

    # exe sha changed vs post-T06
    def read_sha(path):
        out = {}
        for line in open(path, encoding="utf-8"):
            parts = line.split()
            if len(parts) == 2 and parts[1].startswith("build/test/"):
                out[os.path.basename(parts[1])[:-4]] = parts[0]
        return out

    sha_base = read_sha(os.path.join(POST_T06, "tests", "run1", "exe_sha256.txt"))
    sha_now = read_sha(os.path.join(ART, "tests", "run1", "exe_sha256.txt"))
    sha_changed = sum(1 for t in targets if sha_base.get(t) != sha_now.get(t))
    sha_round_stable = all(
        read_sha(os.path.join(ART, "tests", r, "exe_sha256.txt")) == sha_now for r in ("run2", "run3"))

    # flake repeat stats
    flake = []
    flake_rows = []
    with open(os.path.join(ART, "tests", "flake_logreplication", "repeat10", "repeat.tsv"), encoding="utf-8") as fh:
        fh.readline()
        for line in fh:
            p = line.rstrip("\n").split("\t")
            flake_rows.append(p)
            try:
                flake.append((float(p[2]), float(p[3]), p[7]))
            except ValueError:
                pass
    flake_pass = sum(1 for x in flake if x[2] == "PASS")
    flake_fail = sum(1 for x in flake if x[2] == "FAIL")
    ok_async = [x[0] for x in flake if x[2] == "PASS"]
    bad_async = [x[0] for x in flake if x[2] == "FAIL"]
    flake_stats = {
        "repeat": len(flake),
        "pass": flake_pass,
        "fail": flake_fail,
        "async_ms_pass_median": round(statistics.median(ok_async), 3) if ok_async else None,
        "async_ms_pass_range": [round(min(ok_async), 3), round(max(ok_async), 3)] if ok_async else None,
        "async_ms_fail": bad_async,
        "assertion": "EXPECT_LT(async_ms, sync_ms*2.0)",
    }

    # ---------- per-target markdown table ----------
    lines = []
    lines.append("| target | Linux ref cases | Win executed | Win pass | Win fail(R1/R2/R3) | Win skip | POSIX-only compiled out | post-T06 (ran/pass/fail/skip) | T18 R1 | T18 R2 | T18 R3 |")
    lines.append("|---|---|---|---|---|---|---|---|---|---|---|")
    tot = {"linux": 0, "ran": 0, "pass": 0, "fail": 0, "skip": 0, "posix": 0, "winonly": 0}
    for t in targets:
        a, b, c = runs["run1"][t], runs["run2"][t], runs["run3"][t]
        p = base[t]
        lin = linux_ref.get(t, 0)
        pc = posix.get(t, 0)
        tot["linux"] += lin
        tot["ran"] += int(a[3])
        tot["pass"] += int(a[4])
        tot["fail"] += int(a[5])
        tot["skip"] += int(a[6])
        tot["posix"] += pc
        tot["winonly"] += winonly.get(t, 0)
        fails = "/".join([a[5], b[5], c[5]])
        lines.append(
            f"| {t} | {lin} | {a[3]} | {a[4]} | {fails} | {a[6]} | {pc} | "
            f"{p[3]}/{p[4]}/{p[5]}/{p[6]} | {a[3]}/{a[4]}/{a[5]}/{a[6]} | "
            f"{b[3]}/{b[4]}/{b[5]}/{b[6]} | {c[3]}/{c[4]}/{c[5]}/{c[6]} |"
        )
    lines.append(
        f"| **合计 (39)** | **{tot['linux']}** | **{tot['ran']}** | **{tot['pass']}** | "
        f"**{totals['run1']['failed']}/{totals['run2']['failed']}/{totals['run3']['failed']}** | **{tot['skip']}** | **{tot['posix']}** | "
        f"**181/177/0/4** | **{totals['run1']['executed']}/{totals['run1']['passed']}/{totals['run1']['failed']}/{totals['run1']['skipped']}** | "
        f"**{totals['run2']['executed']}/{totals['run2']['passed']}/{totals['run2']['failed']}/{totals['run2']['skipped']}** | "
        f"**{totals['run3']['executed']}/{totals['run3']['passed']}/{totals['run3']['failed']}/{totals['run3']['skipped']}** |")
    lines.append("")
    lines.append(
        f"恒等式：Linux {tot['linux']} = (Win executed {tot['ran']} − Windows-only stub {tot['winonly']}) + "
        f"POSIX-only {tot['posix']} = {tot['ran'] - tot['winonly']} + {tot['posix']}。")
    table = "\n".join(lines) + "\n"
    with open(os.path.join(ART, "table_per_target.md"), "w", encoding="utf-8", newline="\n") as fh:
        fh.write(table)
    print(table)

    # ---------- summary.json ----------
    summary = {
        "task": "t18-windows-post-s6",
        "role": "T18 final auditor — Windows build/test re-verification on post-S6 tree",
        "platform": {
            "os": "Windows 10.0.26200 (MSYS_NT-10.0-26200)",
            "compiler": "MinGW g++ 13.2.0",
            "cmake": "3.31.6-msvc6",
            "ninja": "1.12.1",
        },
        "build_dir": "build/ (reused; not deleted; not reconfigured; RelWithDebInfo + Ninja)",
        "snapshot": {
            "files": 540,
            "note": "src/test/tools *.cpp *.h *.hpp *.c CMakeLists.txt; 540 = post-T06 539 + test/replica/s4_lifecycle_regression_test.cpp (not registered in the reused build.ninja)",
            "manifest_sha256_postbuild": "74d66274e6398ecb3486f6b31b960e30f39d699e2a7e6eb262393daec63abc8b",
            "manifest_sha256_posttests": "74d66274e6398ecb3486f6b31b960e30f39d699e2a7e6eb262393daec63abc8b",
            "source_drift_during_build_or_tests": False,
            "contents": "S4/S5/S6 (raft_node.h/.cpp, tcp_transport.h/.cpp @ 19:27) + t17-flake-fix (test double + test only @ 20:19) on top of post-T06 tree",
            "s4_s5_s6_files": [
                "src/include/replication/raft_node.h",
                "src/include/replication/tcp_transport.h",
                "src/replication/raft_node.cpp",
                "src/replication/tcp_transport.cpp",
            ],
            "t17_flake_fix_files": [
                "src/include/replication/in_memory_raft_transport.h (test double: counters -> std::atomic)",
                "test/replica/raft_p0_regression_test.cpp (wait-style assertions)",
            ],
            "unregistered_new_test": "test/replica/s4_lifecycle_regression_test.cpp (S4-B0-1; header says disabled/expected-red, not a gate; reused build.ninja was configured before it appeared, so it is not a target of build/)",
        },
        "build": {
            "all": {"steps": "22/22", "exit": 0, "errors": 0, "warnings": 0, "elapsed_sec": 20,
                    "note": "8 compile units + link libbustub.a + 13 bin tools"},
            "tests39": {"steps": "63/63", "exit": 0, "errors": 0, "warnings": 0, "elapsed_sec": 46,
                        "compile_units": 24, "exes_relinked": 39},
            "build_tests_all82": {"steps": "44/44", "exit": 0, "errors": 0, "warnings": 0, "elapsed_sec": 53,
                                  "exes_relinked": 43, "ctest_registered": 398,
                                  "note": "brings the remaining 43 test targets up to date => all 82 test exes + 13 bin tools rebuilt from current tree"},
            "final_uptodate_check": {"all": "no work to do", "tests39": "no work to do",
                                     "build-tests": "no work to do", "exit": 0,
                                     "note": "re-run at 20:31:48 against frozen source: proves every binary corresponds to the frozen snapshot"},
            "test_exes_fresh": 82,
            "bin_tools_fresh": 13,
            "errors_total": 0,
            "warnings_total": 0,
        },
        "runs": [
            {"run": r, "targets": totals[r]["targets"], "executed": totals[r]["executed"],
             "passed": totals[r]["passed"], "failed": totals[r]["failed"],
             "skipped": totals[r]["skipped"], "nonzero_rc": totals[r]["nonzero_rc"],
             "xml": totals[r]["xml"]} for r in RUNS
        ],
        "post_t06_baseline": {"executed": base_tot["executed"], "passed": base_tot["passed"],
                              "failed": base_tot["failed"], "skipped": base_tot["skipped"]},
        "comparison_vs_post_t06": {
            "run1": "identical 181/177/0/4",
            "run2": "181/176/1/4 — only LogReplicationTest.TcpAsyncBatchingBeatsSync wall-clock FAIL",
            "run3": "identical 181/177/0/4",
            "per_target_identical_counts": per_target_same,
            "exe_sha_changed_vs_post_t06": sha_changed,
            "exe_sha_stable_across_rounds": sha_round_stable,
        },
        "flake_analysis": {
            "test": "LogReplicationTest.TcpAsyncBatchingBeatsSync",
            "where": "test/recovery/log_replication_test.cpp:471",
            "assertion": "EXPECT_LT(async_ms, sync_ms*2.0) (soft wall-clock bound; source itself documents scheduling noise)",
            "deterministic_assertion_passes": "EXPECT_LT(async_sends, sync_sends/2) passed in every run (2 vs 800 round-trips)",
            "test_source_changed_since_post_t06": False,
            "isolated_repeat": flake_stats,
            "full_round_failures": {"run1": 0, "run2": 1, "run3": 0},
        },
        "posix_only": {"compiled_out_cases": tot["posix"], "runtime_skips": 4, "windows_only_stub": 1,
                       "linux_ref_cases": tot["linux"], "inventory_identical_to_post_t06": True},
        "untouched": {
            "source": "no src/ test/ tools/ file written by this task; hash prebuild->postbuild->posttests only changed by concurrent t17-flake-fix (2 test/test-double files, before test build)",
            "cmake": "CMakeLists.txt / test/CMakeLists.txt / src/replication/CMakeLists.txt hashes unchanged",
            "build_ninja": "build/build.ninja (11-27 09:50:34) and build/CMakeCache.txt (11-26 16:29:56) mtime/hash unchanged -> not reconfigured",
            "build_dir": "build/ reused, not deleted",
        },
    }
    with open(os.path.join(ART, "summary.json"), "w", encoding="utf-8", newline="\n") as fh:
        json.dump(summary, fh, ensure_ascii=False, indent=2)
        fh.write("\n")
    print("summary.json written")
    print("totals:", json.dumps({r: {k: totals[r][k] for k in ('executed', 'passed', 'failed', 'skipped')} for r in RUNS}))


if __name__ == "__main__":
    main()
