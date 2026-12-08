#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""S7 静态只读检查（不改任何源码）：
A. ReplicaServer 公有 API 65 条 == S1/T16 基线；B. P0 冻结 6 文件哈希 == S1 基线；
C. U3 disk 26 文件哈希 == S1 基线；D. U6 CMakeLists 哈希（白名单外不得变）；
E. wire / version 常量；F. main.cpp 行数与 15 CLI flag；G. ReplicaConfig 单一定义；
H. ci.sh 46 target = 38 + 8；I. 相对 T18(Phase4 末) 快照的变更集审计（白名单）。
输出：artifacts/ci/p5_s7/static_checks.log / static_checks.json
"""
import hashlib
import json
import re
import sys
from pathlib import Path

ROOT = Path(sys.argv[1] if len(sys.argv) > 1 else "/mnt/c/Users/Administrator/Desktop/bustub-master").resolve()
OUT = ROOT / "artifacts/ci/p5_s7"
BASE = ROOT / "artifacts/ci/p5_s1_baseline"
T16 = ROOT / "artifacts/ci/t16_s6"
T18 = ROOT / "artifacts/ci/t18_windows_post_s6"
results = []


def check(name, ok, detail=""):
    results.append({"name": name, "pass": bool(ok), "detail": detail})
    print(("PASS  " if ok else "FAIL  ") + name + ("  [" + detail + "]" if detail else ""))


def sha(p):
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def read(p):
    with open(p, "r", encoding="utf-8", newline="") as f:
        return f.read()


def parse_hashfile(p):
    rows = {}
    for line in read(p).splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split(None, 1)
        if len(parts) == 2:
            rows[parts[1].strip()] = parts[0].strip()
    return rows


# ---------------- A. 61 public API ----------------
def public_section(t):
    start = t.index("class ReplicaServer {") + len("class ReplicaServer {")
    end = t.index("\n private:", start)
    return t[start:end]


def strip_comments(sec):
    out, i = [], 0
    while i < len(sec):
        if sec.startswith("//", i):
            j = sec.find("\n", i)
            i = len(sec) if j < 0 else j
        elif sec.startswith("/*", i):
            j = sec.find("*/", i + 2)
            i = len(sec) if j < 0 else j + 2
        else:
            out.append(sec[i])
            i += 1
    return "".join(out)


def methods(sec):
    sec = strip_comments(sec)
    stmts, cur, depth = [], [], 0
    for ch in sec:
        cur.append(ch)
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                stmts.append("".join(cur))
                cur = []
        elif ch == ";" and depth == 0:
            stmts.append("".join(cur))
            cur = []
    out = []
    for s in stmts:
        s = re.sub(r"\s+", " ", s).strip()
        if s.startswith("public:"):
            s = s[len("public:"):].strip()
        if not s or s.startswith("using ") or s.startswith("enum "):
            continue
        if "(" in s:
            out.append(s)
    return out


cur_pub = methods(public_section(read(ROOT / "src/include/replication/tcp_transport.h")))
base_pub = []
for line in read(T16 / "public_api_61.txt").splitlines():
    m = re.match(r"^\s*\d+\.\s+(.*)$", line)
    if m:
        base_pub.append(re.sub(r"\s+", " ", m.group(1)).strip())
check("A1 ReplicaServer 公有声明 = 65 条", len(cur_pub) == 65, f"cur={len(cur_pub)}")
check("A2 公有声明逐字等于 T16/S1 基线", cur_pub == base_pub, f"{len(base_pub)} vs {len(cur_pub)}")
check("A3 兼容 API = 61（65-4）", len(cur_pub) - 4 == 61)

# ---------------- B. P0 冻结 ----------------
p0 = parse_hashfile(BASE / "T09_T14_post.sha256")
bad = [f for f, h in p0.items() if not (ROOT / f).exists() or sha(ROOT / f) != h]
check("B1 P0/T09/T14 冻结 6 文件哈希不变", not bad, ",".join(bad))

# ---------------- C. U3 disk ----------------
disk = parse_hashfile(BASE / "disk_format.sha256")
bad = [f for f, h in disk.items() if not (ROOT / f).exists() or sha(ROOT / f) != h]
check("C1 U3 disk 格式 26 文件哈希不变", not bad, f"{len(disk)} files; bad={','.join(bad)}")

# ---------------- D. U6 CMake ----------------
cmake = parse_hashfile(BASE / "cmake.sha256")
changed = [f for f, h in cmake.items() if not (ROOT / f).exists() or sha(ROOT / f) != h]
allowed_cmake = {"src/bustub_replica/CMakeLists.txt", "tools/bustub-replica/CMakeLists.txt"}
bad = [f for f in changed if f not in allowed_cmake]
check("D1 U6 根/其它 CMakeLists 不变（仅 replica 两处允许新增源文件）", not bad,
      f"changed={','.join(changed)}")
check("D2 根 CMakeLists.txt 未变", "CMakeLists.txt" not in changed)
check("D3 test/CMakeLists.txt 未变", "test/CMakeLists.txt" not in changed)

# ---------------- E. wire / version ----------------
tt = read(ROOT / "src/replication/tcp_transport.cpp")
ver = read(ROOT / "src/include/replication/version.h")
checks = [
    ("constexpr uint32_t kMagic = 0x314C5242;", "kMagic"),
    ("constexpr uint8_t kProtocolVersion = 3;", "wire kProtocolVersion=3"),
    ("frame.PutU32(kMagic);", "PutU32(kMagic)"),
    ("frame.PutU8(kProtocolVersion);", "PutU8(kProtocolVersion)"),
    ("if (magic != kMagic || version != kProtocolVersion) {", "frame header validation"),
]
bad = [name for needle, name in checks if needle not in tt]
check("E1 wire 常量/帧头 5 处逐字存在", not bad, "missing=" + ",".join(bad))
m = re.search(r'kReplicationVersion = "([^"]+)"', ver)
check("E2 kReplicationVersion 记录（D5 决策项）", m is not None, m.group(1) if m else "missing")
check("E3 version.h kProtocolVersion = 4（快照分块协议，非 wire）",
      re.search(r"inline constexpr int kProtocolVersion = 4;", ver) is not None)

# ---------------- F. main.cpp / CLI ----------------
main_len = len(read(ROOT / "tools/bustub-replica/main.cpp").splitlines())
check("F1 main.cpp <= 120 行", main_len <= 120, f"{main_len} lines")
opts = read(ROOT / "tools/bustub-replica/options.cpp") + read(ROOT / "tools/bustub-replica/options.h")
expected_flags = [l.strip() for l in read(BASE / "cli_flags_15.txt").splitlines() if l.strip()]
missing = [f for f in expected_flags if f'"{f}"' not in opts]
check("F2 S5 前 15 个 CLI flag 全部保留", not missing, f"missing={','.join(missing)}")

# ---------------- G. ReplicaConfig 单一定义 ----------------
defs = []
for p in (ROOT / "src").rglob("*"):
    if p.is_file() and p.suffix in (".h", ".hpp", ".cpp", ".cc"):
        try:
            if "struct ReplicaConfig" in read(p):
                defs.append(str(p.relative_to(ROOT)))
        except UnicodeDecodeError:
            pass
check("G1 全仓 struct ReplicaConfig 仅 1 处定义", len(defs) == 1, ",".join(defs))

# ---------------- H. ci targets ----------------
ci = read(ROOT / "scripts/linux/ci.sh")
m = re.search(r"^TARGETS=\((.*)\)\s*$", ci, re.M)
targets = m.group(1).split() if m else []
check("H1 ci.sh TARGETS = 46", len(targets) == 46, f"n={len(targets)}")
check("H2 ci.sh TARGETS 无重复", len(targets) == len(set(targets)))
old = [l.strip() for l in read(BASE / "ci_targets_38.txt").splitlines() if l.strip()]
added = [t for t in targets if t not in old]
removed = [t for t in old if t not in targets]
expect_added = {"replica_config_test", "replica_builder_test", "replica_app_test", "replica_embedded_test",
                "replica_no_setter_after_start_test", "replica_sql_e2e_test", "log_recovery_test",
                "s4_lifecycle_regression_test"}
check("H3 TARGETS = S1 的 38 + 8 个 P5 新增", set(added) == expect_added and not removed,
      f"added={sorted(added)} removed={removed}")

# ---------------- I. 相对 T18(Phase4 末) 的变更集白名单 ----------------
snap = parse_hashfile(T18 / "src_hash_prebuild.txt")
cur = {}
for base_dir in ("src", "test", "tools"):
    for p in (ROOT / base_dir).rglob("*"):
        if p.suffix in (".cpp", ".h", ".hpp", ".c") or p.name == "CMakeLists.txt":
            if p.is_file():
                cur[str(p.relative_to(ROOT)).replace("\\", "/")] = sha(p)
changed = sorted(f for f in snap if f in cur and cur[f] != snap[f])
missing = sorted(f for f in snap if f not in cur)
added = sorted(f for f in cur if f not in snap)
whitelist = {
    # P0 (T09/T14)
    "src/include/replication/raft_node.h", "src/replication/raft_node.cpp",
    "src/include/replication/tcp_transport.h", "src/replication/tcp_transport.cpp",
    "src/include/replication/snapshot_service.h", "src/replication/snapshot_service.cpp",
    "test/recovery/multi_node_test.cpp", "test/replica/raft_p0_regression_test.cpp",
    # t17-flake-fix (test 替身，20:19 之后)
    "src/include/replication/in_memory_raft_transport.h",
    # S2 config/startup
    "src/include/replication/config.h", "src/replication/config.cpp",
    "src/include/replication/startup.h", "src/replication/startup.cpp",
    "test/recovery/startup_test.cpp",
    # S3/S4/S5/S6
    "src/include/bustub_replica/replica_builder.h", "src/bustub_replica/replica_builder.cpp",
    "src/include/bustub_replica/replica_app.h", "src/bustub_replica/replica_app.cpp",
    "src/bustub_replica/CMakeLists.txt",
    "tools/bustub-replica/main.cpp", "tools/bustub-replica/CMakeLists.txt",
    "test/replica/replica_config_test.cpp", "test/replica/replica_builder_test.cpp",
    "test/replica/replica_app_test.cpp", "test/replica/replica_no_setter_after_start_test.cpp",
    "test/replica/replica_embedded_test.cpp", "test/replica/replica_sql_e2e_test.cpp",
    "test/recovery/log_recovery_test.cpp", "test/replica/s4_lifecycle_regression_test.cpp",
}
allowed_added = whitelist | {
    "tools/bustub-replica/options.h", "tools/bustub-replica/options.cpp",
}
unexpected_changed = [f for f in changed if f not in whitelist]
unexpected_added = [f for f in added if f not in allowed_added]
check("I1 相对 T18 快照无源码缺失", not missing, ",".join(missing))
check("I2 变更集 ⊆ Phase5+P0 白名单（U8 diff 审查）", not unexpected_changed,
      f"changed={len(changed)} unexpected={','.join(unexpected_changed)}")
check("I3 新增文件 ⊆ 白名单（含 options.*）", not unexpected_added,
      f"added={len(added)} unexpected={','.join(unexpected_added)}")

# ---------------- 汇总 ----------------
passed = sum(1 for r in results if r["pass"])
total = len(results)
print(f"\nSTATIC_RESULT: {passed}/{total} PASS")
(OUT / "static_checks.json").write_text(
    json.dumps({"passed": passed, "total": total, "changed_vs_t18": changed, "added_vs_t18": added,
                "missing_vs_t18": missing, "checks": results}, ensure_ascii=False, indent=2),
    encoding="utf-8")
sys.exit(0 if passed == total else 1)
