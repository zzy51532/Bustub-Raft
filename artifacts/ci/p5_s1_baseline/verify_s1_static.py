#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P5-S1 静态门禁：Phase 5 起点（P0/T09+T14 之后）的只读校验。

用法：python verify_s1_static.py <repo_root>
只读源码；仅写本目录下的证据文件（public_api_61.txt / cli_flags_15.txt /
ci_targets_38.txt / T09_T14_post.sha256 / gates.json）与日志。

门禁项（对应 docs/整合/22_Phase5实施计划.md §2.3 / §9 S1 / §10.1 U1–U7）：
  G0  基线快照完整性：115 文件 SHA256 自校验 + 与工作区逐文件一致（无漂移）
  G1  61 API：ReplicaServer 65 条公有声明 / 兼容 API 61 条，逐字等于 Phase 4 基线
  G2  wire：kMagic=0x314C5242 / kProtocolVersion=3，39 个编解码函数体不变；
      U2 消息结构（raft_messages.h / client_messages.h）不变
  G3  disk：WAL / SnapshotStore / SnapshotFile / HardState / SqlCommand / SQP5 不变
  G4  CMake：根 / test / src / tools 全部 CMakeLists 不变
  G5  ci.sh：哈希不变；TARGETS=38 且与 S1 基线一致；main.cpp 430 行 / 15 flag
  G6  Phase 5 起点态：仅 P0 8 文件 + T17 测试层 1 文件与 R6_after(t18 快照) 不同；
      Phase 5 新文件均不存在
  G7  T09/T14 后哈希链：R6_after 4 文件 → P0 before → P0 after → S1 快照逐环一致

退出码：0 = 全 PASS；1 = 有 FAIL。
"""
import hashlib
import json
import re
import sys
from pathlib import Path

REPO = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else Path(".").resolve()
OUT = Path(__file__).resolve().parent
LOGS = OUT / "logs"
LOGS.mkdir(exist_ok=True)

SNAP_REL = "artifacts/rollback/p5_s1_20261127"
SNAP = REPO / SNAP_REL
B_API = REPO / "artifacts/ci/t16_s6/public_api_61.txt"
B_P0 = REPO / "artifacts/rollback/p5_t09_20261127"
B_S6 = REPO / "artifacts/ci/t18_windows_post_s6/src_hash_prebuild.txt"
B_EARLY = REPO / "artifacts/ci/20261127_baseline/audit/source_sha256_audit_start.txt"
B_R3 = REPO / "artifacts/rollback/R3_after_20261127/SHA256SUMS"
B_T17 = REPO / "artifacts/ci/t17_tsan_flake/after.sha256"

results = []


def check(name, ok, detail=""):
    results.append((name, bool(ok), detail))
    print(("PASS  " if ok else "FAIL  ") + name + (("  [" + detail + "]") if detail else ""))
    return ok


def read(p):
    with open(p, "r", encoding="utf-8", newline="") as f:
        return f.read()


def sha256(p):
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def parse_sha_file(p, prefix_strip=""):
    """GNU sha256sum 行 -> {relpath: hash}；prefix_strip 用于去掉 'files/' 前缀。"""
    out = {}
    for ln in read(p).replace("\r\n", "\n").splitlines():
        if not ln.strip():
            continue
        h, _, name = ln.partition("  ")
        name = name.strip()
        if prefix_strip and name.startswith(prefix_strip):
            name = name[len(prefix_strip):]
        out[name] = h
    return out


def normalize_ws(s):
    return re.sub(r"\s+", " ", s).strip()


# ---------------------------------------------------------------- 基线加载
need = {
    "snapshot SHA256SUMS": SNAP / "SHA256SUMS",
    "public_api_61 (t16_s6)": B_API,
    "P0 before (t09)": B_P0 / "before",
    "P0 after (t09)": B_P0 / "after",
    "P0 SHA256SUMS_after": B_P0 / "SHA256SUMS_after",
    "P0 SHA256SUMS_before": B_P0 / "SHA256SUMS_before",
    "t18 R6_after 快照清单": B_S6,
    "早期基线 source_sha256_audit_start": B_EARLY,
    "R3_after 整树哈希": B_R3,
    "T17 测试层 flake 修复 after": B_T17,
}
missing = [k for k, p in need.items() if not p.exists()]
check("G0.0 基线证据文件齐备（快照 + Phase 4/P0 证据链）", not missing, ",".join(missing))
if missing:
    print("missing baselines -> abort")
    sys.exit(1)

snap_map = parse_sha_file(SNAP / "SHA256SUMS", "files/")
p0_after = parse_sha_file(B_P0 / "SHA256SUMS_after")
p0_before = parse_sha_file(B_P0 / "SHA256SUMS_before")
s6 = parse_sha_file(B_S6)
early = parse_sha_file(B_EARLY)
r3 = parse_sha_file(B_R3, "files/")
t17 = parse_sha_file(B_T17)

# P0 8 文件：basename -> 仓库相对路径
P0_MAP = {
    "raft_node.h": "src/include/replication/raft_node.h",
    "raft_node.cpp": "src/replication/raft_node.cpp",
    "snapshot_service.h": "src/include/replication/snapshot_service.h",
    "snapshot_service.cpp": "src/replication/snapshot_service.cpp",
    "tcp_transport.h": "src/include/replication/tcp_transport.h",
    "tcp_transport.cpp": "src/replication/tcp_transport.cpp",
    "raft_p0_regression_test.cpp": "test/replica/raft_p0_regression_test.cpp",
    "multi_node_test.cpp": "test/recovery/multi_node_test.cpp",
}

print("== 输入 ==")
print(f"repo          = {REPO}")
print(f"snapshot      = {SNAP}  ({len(snap_map)} files)")
print(f"P0 after      = {len(p0_after)} files; P0 before = {len(p0_before)} files")
print(f"R6_after(t18) = {len(s6)} files; early = {len(early)}; R3_after = {len(r3)}")
print()

# ---------------------------------------------------------------- G0 快照完整性
snap_bad = []
for rel, want in snap_map.items():
    f = SNAP / "files" / rel
    if not f.is_file() or sha256(f) != want:
        snap_bad.append(rel)
check("G0.1 快照自校验：SHA256SUMS 115/115 与 files/ 一致", not snap_bad,
      f"{len(snap_map) - len(snap_bad)}/{len(snap_map)} OK" + ("" if not snap_bad else f", bad={snap_bad[:5]}"))

drift = []
for rel, want in snap_map.items():
    f = REPO / rel
    if not f.is_file() or sha256(f) != want:
        drift.append(rel)
check("G0.2 快照 == 工作区（冻结后零漂移）", not drift,
      f"drift={len(drift)}/{len(snap_map)}" + ("" if not drift else f", first={drift[:5]}"))

check("G0.3 快照文件数 = 115", len(snap_map) == 115, str(len(snap_map)))

# ---------------------------------------------------------------- G1 61 API
ts_h = read(REPO / "src/include/replication/tcp_transport.h")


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
        s = normalize_ws(s)
        if s.startswith("public:"):
            s = s[len("public:"):].strip()
        if not s or s.startswith("using ") or s.startswith("enum "):
            continue
        if "(" in s:
            out.append(s)
    return out


api = methods(public_section(ts_h))
check("G1.1 ReplicaServer 公有声明 = 65 条（兼容 API = 61）",
      len(api) == 65 and len(api) - 4 == 61, f"decls={len(api)}, compat={len(api) - 4}")

api_baseline = []
for ln in read(B_API).replace("\r\n", "\n").splitlines():
    m = re.match(r"^\s*(\d+)\.\s+(.*)$", ln)
    if m:
        api_baseline.append(normalize_ws(m.group(2)))
check("G1.2 公有声明逐字等于 Phase 4 基线 public_api_61.txt（65 条）",
      api_baseline == api, f"{len(api_baseline)} vs {len(api)}")
if api_baseline != api:
    for a, b in zip(api_baseline, api):
        if a != b:
            print(f"  DIFF\n    base: {a}\n    cur : {b}")
    print(f"  len base={len(api_baseline)} cur={len(api)}")

pub_body = re.sub(r"\s+", "", strip_comments(public_section(ts_h)))
pub_body_before = re.sub(r"\s+", "", strip_comments(public_section(read(B_P0 / "before/tcp_transport.h"))))
pub_body_after = re.sub(r"\s+", "", strip_comments(public_section(read(B_P0 / "after/tcp_transport.h"))))
check("G1.3 公有段（去注释）P0 before == after == 当前",
      pub_body_before == pub_body_after == pub_body)

# 生成/比对 public_api_61.txt（编号格式与 t16_s6 相同）
gen_api = "\n".join(f"{i + 1:2d}. {m}" for i, m in enumerate(api)) + "\n"
(OUT / "public_api_61.txt").write_text(gen_api, encoding="utf-8", newline="\n")
check("G1.4 61 API 快照已生成 artifacts/ci/p5_s1_baseline/public_api_61.txt",
      (OUT / "public_api_61.txt").is_file(), f"{len(api)} lines")

# ---------------------------------------------------------------- G2 wire
wire_cpp = read(REPO / "src/replication/tcp_transport.cpp")
check("G2.1 wire kMagic = 0x314C5242", bool(re.search(r"constexpr\s+uint32_t\s+kMagic\s*=\s*0x314C5242\s*;", wire_cpp)))
check("G2.2 wire kProtocolVersion = 3", bool(re.search(r"constexpr\s+uint8_t\s+kProtocolVersion\s*=\s*3\s*;", wire_cpp)))
check("G2.3 帧头写入 kMagic / kProtocolVersion（单处 encode + 单处校验）",
      wire_cpp.count("frame.PutU32(kMagic)") == 1 and wire_cpp.count("frame.PutU8(kProtocolVersion)") == 1
      and wire_cpp.count("magic != kMagic || version != kProtocolVersion") == 1)


def codec_defs(text):
    """提取 Encode*/Decode*/FillAppendEntries 定义（签名 + 函数体）、归一化文本。"""
    lines = text.replace("\r\n", "\n").split("\n")
    defs = []
    i = 0
    while i < len(lines):
        m = re.match(r"^(?:auto|static\s+auto|void)\s+((?:Encode|Decode)[A-Za-z0-9_]*|FillAppendEntries)\s*\(", lines[i])
        if m:
            j = i
            depth = 0
            started = False
            while j < len(lines):
                depth += lines[j].count("{") - lines[j].count("}")
                if "{" in lines[j]:
                    started = True
                if started and depth == 0:
                    break
                j += 1
            body = "\n".join(lines[i:j + 1])
            defs.append((m.group(1), normalize_ws(body)))
            i = j + 1
        else:
            i += 1
    return defs


cur_codec = codec_defs(wire_cpp)
p0b_codec = codec_defs(read(B_P0 / "before/tcp_transport.cpp"))
p0a_codec = codec_defs(read(B_P0 / "after/tcp_transport.cpp"))
check("G2.4 编解码函数 = 39 个（38 个 Encode*/Decode* + FillAppendEntries）",
      len(cur_codec) == 39, f"{len(cur_codec)}")
check("G2.5 39 个编解码函数体 P0 before == after == 当前（wire 段未改）",
      cur_codec == p0a_codec == p0b_codec,
      f"{len(p0b_codec)}/{len(p0a_codec)}/{len(cur_codec)}")
check("G2.6 tcp_transport.cpp 仅 P0 允许 hunk：当前哈希 == P0 after",
      sha256(REPO / "src/replication/tcp_transport.cpp") == p0_after.get("tcp_transport.cpp"))

# tcp_transport.cpp 的 P0 diff hunk 范围（仅诊断输出，作为白名单证据）
import difflib


def diff_hunks(a, b):
    al = a.replace("\r\n", "\n").splitlines()
    bl = b.replace("\r\n", "\n").splitlines()
    sm = difflib.SequenceMatcher(None, al, bl, autojunk=False)
    hunks = []
    for tag, i1, i2, j1, j2 in sm.get_opcodes():
        if tag != "equal":
            hunks.append((i1 + 1, i2, j1 + 1, j2))
    return hunks


p0_hunks = diff_hunks(read(B_P0 / "before/tcp_transport.cpp"), wire_cpp)
print(f"G2.7 P0 tcp_transport.cpp diff hunks（诊断）: {len(p0_hunks)} 个 -> {p0_hunks[:5]}")
check("G2.7 P0 对 tcp_transport.cpp 的改动仅构造期接线（单 hunk、位于前 1300 行构造区）",
      len(p0_hunks) == 1 and p0_hunks[0][0] >= 1000, f"hunks={p0_hunks}")

msg1, msg2 = "src/include/replication/raft_messages.h", "src/include/replication/client_messages.h"
check("G2.8 U2 消息结构 raft_messages.h / client_messages.h 与 R6_after 逐字节一致",
      sha256(REPO / msg1) == s6.get(msg1) and sha256(REPO / msg2) == s6.get(msg2))

# wire 常量证据文件
ver_text = read(REPO / "src/include/replication/version.h")
wire_ev = ["# wire 帧常量（src/replication/tcp_transport.cpp）"]
wire_ev += [ln for ln in wire_cpp.splitlines() if "kMagic" in ln or "kProtocolVersion" in ln][:6]
wire_ev += ["", "# 语义化/快照协议版本（src/include/replication/version.h；kProtocolVersion=4 是快照分块协议，不是 wire 帧版本）"]
wire_ev += [ln.strip() for ln in ver_text.splitlines() if "kReplicationVersion" in ln or "kProtocolVersion" in ln]
(OUT / "wire_constants.txt").write_text("\n".join(wire_ev) + "\n", encoding="utf-8", newline="\n")

# ---------------------------------------------------------------- G3 disk
DISK = [
    # WAL segment / record
    "src/include/replication/wal_entry.h", "src/include/replication/wal_file.h",
    "src/include/replication/wal_log.h", "src/include/replication/wal_record.h",
    "src/include/replication/wal_storage.h", "src/include/replication/wal_writer.h",
    "src/replication/wal_file.cpp", "src/replication/wal_log.cpp",
    "src/replication/wal_record.cpp", "src/replication/wal_writer.cpp",
    # log / log store（WAL 记录的用户面）
    "src/include/replication/log.h", "src/include/replication/log_store.h", "src/replication/log.cpp",
    # SnapshotStore MANIFEST v2 / SnapshotFile v1
    "src/include/replication/snapshot_store.h", "src/replication/snapshot_store.cpp",
    "src/include/replication/snapshot_file.h", "src/replication/snapshot_file.cpp",
    # HardState magic
    "src/include/replication/hard_state.h", "src/replication/hard_state.cpp",
    # StateMachineHost（快照/apply 边界）
    "src/include/replication/state_machine_host.h", "src/replication/state_machine_host.cpp",
    # SqlCommand v2/v3 + SQP5 快照格式
    "src/include/bustub_replica/sql_command.h", "src/bustub_replica/sql_command.cpp",
    "src/include/bustub_replica/sql_state_machine.h", "src/bustub_replica/sql_state_machine.cpp",
]
disk_bad = [p for p in DISK if sha256(REPO / p) != s6.get(p)]
check(f"G3.1 disk 格式 {len(DISK)} 文件（WAL/SnapshotStore/SnapshotFile/HardState/SqlCommand/SQP5）不变",
      not disk_bad, f"diff={len(disk_bad)}" + ("" if not disk_bad else f", {disk_bad}"))

# disk 格式的 magic / 版本证据（只记录，不参与 PASS 判据的语义解释）
disk_magic = []
for p in DISK:
    t = read(REPO / p)
    for m in re.finditer(r'"(SQP5|DAT1|WAL[0-9A-Z]*|BR[LW]?[0-9A-Z]*)"|constexpr[^\n]*[Mm]agic[^\n]*=[^\n]*;', t):
        disk_magic.append(f"{p}: {m.group(0)[:80]}")
(OUT / "logs/disk_magic.txt").write_text(
    "\n".join(disk_magic) + "\n", encoding="utf-8", newline="\n")
check("G3.2 disk magic/version 证据已采集 artifacts/ci/p5_s1_baseline/logs/disk_magic.txt",
      len(disk_magic) > 0, f"{len(disk_magic)} markers")
check("G3.3 SQP5 快照 magic 仍存在（sql_state_machine.cpp）",
      '"SQP5"' in read(REPO / "src/bustub_replica/sql_state_machine.cpp"))
(OUT / "disk_format.sha256").write_text(
    "\n".join(f"{sha256(REPO / p)}  {p}" for p in DISK) + "\n", encoding="utf-8", newline="\n")

# ---------------------------------------------------------------- G4 CMake
s6_cmake = {p: h for p, h in s6.items() if p.endswith("CMakeLists.txt")}
cmake_bad = [p for p in s6_cmake if sha256(REPO / p) != s6_cmake[p]]
cur_cmake = sorted(str(p.relative_to(REPO)).replace("\\", "/")
                   for base in ("src", "test", "tools")
                   for p in (REPO / base).rglob("CMakeLists.txt"))
check(f"G4.1 子目录 CMakeLists 不变：{len(s6_cmake)} 个均等于 R6_after 快照",
      not cmake_bad, f"diff={len(cmake_bad)}" + ("" if not cmake_bad else f", {cmake_bad}"))
check("G4.2 src/test/tools 下 CMakeLists 集合与 R6_after 一致（无新增/删除）",
      cur_cmake == sorted(s6_cmake), f"{len(cur_cmake)} vs {len(s6_cmake)}")

root_cmake = sha256(REPO / "CMakeLists.txt")
check("G4.3 根 CMakeLists.txt 哈希不变（早期基线 + R3_after 时代口径）",
      root_cmake == early.get("CMakeLists.txt") == "1e2e98878909077b08657945cac89c29b3e76ac64de8a662a1038fce923f3b99",
      root_cmake[:16] + "...")
check("G4.4 src/replication/CMakeLists.txt、src/bustub_replica/CMakeLists.txt 在 S1 快照中且等于 R6_after",
      sha256(REPO / "src/replication/CMakeLists.txt") == sha256(SNAP / "files/src/replication/CMakeLists.txt") and
      sha256(REPO / "src/replication/CMakeLists.txt") == s6["src/replication/CMakeLists.txt"] and
      sha256(REPO / "src/bustub_replica/CMakeLists.txt") == s6["src/bustub_replica/CMakeLists.txt"])
cmake_ev = ["# root CMakeLists.txt（不改变项 U6）", f"{root_cmake}  CMakeLists.txt", ""]
cmake_ev += [f"{sha256(REPO / p)}  {p}" for p in sorted(s6_cmake)]
(OUT / "cmake.sha256").write_text("\n".join(cmake_ev) + "\n", encoding="utf-8", newline="\n")

# ---------------------------------------------------------------- G5 ci.sh / main.cpp
ci_rel = "scripts/linux/ci.sh"
ci_text = read(REPO / ci_rel)
ci_sha = sha256(REPO / ci_rel)
EXPECT_CI_SHA = "0c45d61c04cdddae2ccd67fad61c0bbf06ef43a980a1ce7d372880833f8d5051"
check("G5.1 ci.sh 哈希不变（== 早期基线 == R3_after == S1 快照）",
      ci_sha == EXPECT_CI_SHA == early.get(ci_rel) == r3.get(ci_rel) == snap_map.get(ci_rel), ci_sha[:16] + "...")

m = re.search(r"TARGETS=\(([^)]*)\)", ci_text)
targets = m.group(1).split() if m else []
EXPECT_TARGETS = [
    "log_replication_test", "tcp_robustness_test", "replication_concurrency_test",
    "replication_protocol_test", "wal_file_test", "durability_test", "idempotency_test",
    "election_test", "snapshot_test", "snapshot_state_test", "chunked_snapshot_test",
    "partition_test", "log_store_test", "compaction_test", "symmetric_raft_test",
    "metrics_test", "startup_test", "fault_injection_test", "file_util_test",
    "wal_record_test", "log_test", "auth_test", "multi_node_test", "crash_matrix_test",
    "append_batch_test", "prevote_test", "fault_rpc_test", "linearizability_test",
    "cluster_faults_test", "dst_test", "wal_log_test", "sql_command_test",
    "sql_state_machine_test", "raft_state_test", "raft_node_test",
    "raft_p0_regression_test", "transport_port_test", "sql_replica_service_test",
]
check("G5.2 ci.sh TARGETS = 38 且逐项等于 S1 基线", targets == EXPECT_TARGETS, f"{len(targets)} targets")
check("G5.3 ci.sh 未含 S1 之后才补的 target（log_recovery_test / s4_lifecycle_regression_test）",
      "log_recovery_test" not in targets and "s4_lifecycle_regression_test" not in targets)
(OUT / "ci_targets_38.txt").write_text("\n".join(targets) + "\n", encoding="utf-8", newline="\n")

main_text = read(REPO / "tools/bustub-replica/main.cpp")
main_lines = len(main_text.splitlines())
flags = sorted(set(re.findall(r'"(--[a-z0-9-]+)"', main_text)))
EXPECT_FLAGS = sorted(["--archive-dir", "--auth-token", "--db", "--hard-state", "--id",
                       "--interactive", "--metrics-port", "--peers", "--pid-file", "--port",
                       "--raft-data", "--serve", "--snapshot-dir", "--sql", "--wait-ms"])
check("G5.4 main.cpp 仍为 430 行（S5 收缩前）", main_lines == 430, f"{main_lines} lines")
check("G5.5 main.cpp CLI flag = 15 个且集合等于 S1 基线", flags == EXPECT_FLAGS, f"{len(flags)} flags")
(OUT / "cli_flags_15.txt").write_text("\n".join(flags) + "\n", encoding="utf-8", newline="\n")

# ---------------------------------------------------------------- G6 Phase 5 起点态
PHASE5_FILES = [
    "src/include/bustub_replica/replica_app.h", "src/bustub_replica/replica_app.cpp",
    "src/include/bustub_replica/replica_builder.h", "src/bustub_replica/replica_builder.cpp",
    "tools/bustub-replica/options.h", "tools/bustub-replica/options.cpp",
    "test/replica/replica_config_test.cpp", "test/replica/replica_builder_test.cpp",
    "test/replica/replica_app_test.cpp", "test/replica/replica_app_no_setter_after_start_test.cpp",
    "test/replica/replica_app_embedded_test.cpp", "scripts/phase5/verify_phase5.py",
    "scripts/linux/verify_phase5.sh",
]
present = [p for p in PHASE5_FILES if (REPO / p).exists()]
check("G6.1 Phase 5 新文件（13 个）均尚不存在（Phase 5 未开工）", not present, ",".join(present))

s6_missing = [p for p in s6 if not (REPO / p).is_file()]
s6_changed = sorted(p for p in s6 if (REPO / p).is_file() and sha256(REPO / p) != s6[p])
# t18 快照（20:18）之后、P0 之前还有 T17 测试层 flake 修复（in_memory_raft_transport.h @20:19）；
# 因此相对 t18 快照的合法变化 = P0 的 8 个 + T17 的 1 个头文件（doc20 §7.1、doc21 §2.2 已登记）。
T17_ONLY = ["src/include/replication/in_memory_raft_transport.h"]
EXPECT_CHANGED = sorted(list(P0_MAP.values()) + T17_ONLY)
check("G6.2 相对 R6_after(t18) 仅 P0 8 文件 + T17 1 测试层文件不同、无缺失",
      s6_changed == EXPECT_CHANGED and not s6_missing,
      f"changed={len(s6_changed)}, missing={len(s6_missing)}")
extra = sorted(set(s6_changed) - set(EXPECT_CHANGED))
check("G6.3 无 P0/T17 白名单之外的源码/测试漂移", not extra, ",".join(extra))
in_mem = "src/include/replication/in_memory_raft_transport.h"
check("G6.4 in_memory_raft_transport.h == T17 修复后哈希（测试层，非 P0 对 61 API 的改动）",
      sha256(REPO / in_mem) == t17.get(in_mem) == "7b9fc289501e31f0ca57e9335c3751a2ef10496eb7acd958f011193c12d8e9ed",
      sha256(REPO / in_mem)[:16] + "...")

# ---------------------------------------------------------------- G7 T09/T14 哈希链
R6_EXPECT = {
    "src/include/replication/raft_node.h": "d84264e8db8fd63380e91f3e0bc7d0f158e97dfb2ae768762d71a10b16b19a86",
    "src/replication/raft_node.cpp": "d757cc5dac94b0dc6f2493eb12fa047950834d2a2f775776c08f428189a28eca",
    "src/include/replication/tcp_transport.h": "193826625e5ce3f2d6740d478fc4e1d4ba52a884e582dd5eb97caa9c3e0ff126",
    "src/replication/tcp_transport.cpp": "01f49201ff732e5541a3bb61a6ada8da61970b2437f39e7dbd6c1de6f34603d7",
}
r6_ok = all(p0_before.get(Path(p).name) == h for p, h in R6_EXPECT.items())
check("G7.1 R6_after 4 文件哈希 == P0 before（doc20 §7.2，链起点）", r6_ok)

chain_bad = []
for base, repo_rel in P0_MAP.items():
    if p0_after.get(base) != snap_map.get(repo_rel):
        chain_bad.append(f"{repo_rel}: p0_after={p0_after.get(base)} snap={snap_map.get(repo_rel)}")
check("G7.2 P0 after 哈希 == S1 快照哈希（8/8，T09/T14 后冻结）", not chain_bad, f"bad={len(chain_bad)}")

post_lines = [f"{snap_map[rel]}  {rel}" for rel in sorted(P0_MAP.values())]
(OUT / "T09_T14_post.sha256").write_text("\n".join(post_lines) + "\n", encoding="utf-8", newline="\n")
check("G7.3 T09/T14 后哈希清单已写 artifacts/ci/p5_s1_baseline/T09_T14_post.sha256",
      (OUT / "T09_T14_post.sha256").is_file(), f"{len(post_lines)} files")

P0_CORE4 = ["src/include/replication/raft_node.h", "src/replication/raft_node.cpp",
            "src/include/replication/tcp_transport.h", "src/replication/tcp_transport.cpp"]
CONFIG_STARTUP = ["src/include/replication/config.h", "src/replication/config.cpp",
                  "src/include/replication/startup.h", "src/replication/startup.cpp"]
(OUT / "p0_core_config.sha256").write_text(
    "\n".join(f"{sha256(REPO / p)}  {p}" for p in P0_CORE4 + CONFIG_STARTUP) + "\n",
    encoding="utf-8", newline="\n")
check("G7.5 P0 后 4 核心文件 + config/startup 哈希清单已写 p0_core_config.sha256",
      (OUT / "p0_core_config.sha256").is_file(), f"{len(P0_CORE4 + CONFIG_STARTUP)} files")

# P0 之后未再改动：P0 8 文件当前哈希 == P0 after（同时说明快照时点 = T09/T14 之后）
check("G7.4 当前工作区 == P0 after（T09/T14 之后无源码改动）",
      all(sha256(REPO / rel) == p0_after[base] for base, rel in P0_MAP.items()))

# ---------------------------------------------------------------- 汇总
passed = sum(1 for _, ok, _ in results if ok)
total = len(results)
print()
print(f"== 汇总：{passed}/{total} PASS ==")
gate = {
    "repo": str(REPO),
    "snapshot": SNAP_REL,
    "snapshot_files": len(snap_map),
    "passed": passed,
    "total": total,
    "checks": [{"name": n, "pass": ok, "detail": d} for n, ok, d in results],
}
(OUT / "gates.json").write_text(json.dumps(gate, ensure_ascii=False, indent=2) + "\n",
                                encoding="utf-8", newline="\n")
sys.exit(0 if passed == total else 1)
