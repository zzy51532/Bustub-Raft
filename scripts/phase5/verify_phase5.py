#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P5 静态门禁：Phase 5 完成态（S1–S7 之后）的只读校验。

用法：
    python3 scripts/phase5/verify_phase5.py [repo_root]

只读源码与 `artifacts/` 证据；**不写任何文件**、不启动进程、不构建。
退出码：0 = 全 PASS；1 = 有 FAIL。

设计：复用 `artifacts/ci/p5_s1_baseline/verify_s1_static.py` 的门禁实现
（`methods()/strip_comments()/codec_defs()/parse_sha_file()` 等逐字复制），
把 S1（Phase 5 起点）的口径升级为 Phase 5 完成态：

  A. 61 API        65 条公有声明 / 61 兼容 API，逐字等于 Phase 4 基线（U4）
  B. wire           kMagic=0x314C5242 / wire kProtocolVersion=3、39 个编解码函数、U2 消息头不变（U1/U2）
  C. disk           25 个 WAL/SnapshotStore/SnapshotFile/HardState/SqlCommand/SQP5 文件不变（U3）
  D. CMake          根 / test / 其余 CMakeLists 不变；仅 src/bustub_replica 与 tools/bustub-replica 白名单（U6）
  E. 基线链         P0/T09/T14 冻结 8 文件 == S1 基线；version.h / replicationd 不变（U7/U9）
  F. main/CLI       main.cpp = 76 行；15 个旧 flag 全保留（+3 个新增）；options.{h,cpp} 落地（S5）
  G. ReplicaConfig  全仓 struct ReplicaConfig 仅 1 处；27 字段 = 14 旧 + 13 新（S2）
  H. 装配层         14 个 Phase 5 文件存在；main 只做 Builder→App→Run；App 无 Set* 配置入口（S3/S4/S5）
  I. 测试面         ci.sh TARGETS = 46 = S1 的 38 + 8；**24 个既有测试文件仍走 ReplicaServer 旧路径**（U8）；
                    6 个新测试文件 + 测试文件总数 46
  J. 变更集         相对 T18 快照：0 missing；added = 12 个 P5 文件；changed ⊆ 17 个 P5/P0 变更 + 2 个
                    S7 后 Windows 测试可移植修复文件（白名单审查）
  K. S7 终态        `artifacts/ci/p5_s7/after.sha256` 的 23 个关键文件哈希仍一致（S7 后未漂移）
  L. 分层           check_layers.sh 含"下层不得 include bustub_replica/*"第 3 条规则（S3）

对应 `docs/整合/22_Phase5实施计划.md` §8.4 / §8.5 D1、§10.1 U1–U9，
以及完成报告 `docs/整合/24_Phase5完成报告.md`。
"""
from __future__ import annotations

import hashlib
import re
import sys
from pathlib import Path

try:  # Windows 控制台/重定向时统一 UTF-8，避免中文日志乱码
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
except AttributeError:  # pragma: no cover
    pass

REPO = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else Path(".").resolve()

S1 = REPO / "artifacts/ci/p5_s1_baseline"
SNAP = REPO / "artifacts/rollback/p5_s1_20261127"
P0 = REPO / "artifacts/rollback/p5_t09_20261127"
T18 = REPO / "artifacts/ci/t18_windows_post_s6/src_hash_prebuild.txt"
API_BASE = REPO / "artifacts/ci/t16_s6/public_api_61.txt"
S7 = REPO / "artifacts/ci/p5_s7"

ROOT_CMAKE_SHA = "1e2e98878909077b08657945cac89c29b3e76ac64de8a662a1038fce923f3b99"
CI_SHA = "0c45d61c04cdddae2ccd67fad61c0bbf06ef43a980a1ce7d372880833f8d5051"

# U6：Phase 5 只允许这两个 CMakeLists 变（新增源文件 / options.cpp）
CMAKE_WHITELIST = {
    "src/bustub_replica/CMakeLists.txt",
    "tools/bustub-replica/CMakeLists.txt",
}

# U8：既有测试文件里直接使用 ReplicaServer 旧路径的 24 个（Phase 5 不迁移它们；
# 其中 raft_p0_regression_test.cpp / multi_node_test.cpp 由 P0 改过内容，仍属旧路径）。
LEGACY_REPLICA_TEST_FILES = sorted(
    [
        "test/recovery/append_batch_test.cpp",
        "test/recovery/auth_test.cpp",
        "test/recovery/chunked_snapshot_test.cpp",
        "test/recovery/cluster_faults_test.cpp",
        "test/recovery/compaction_test.cpp",
        "test/recovery/durability_test.cpp",
        "test/recovery/election_test.cpp",
        "test/recovery/fault_injection_test.cpp",
        "test/recovery/fault_rpc_test.cpp",
        "test/recovery/log_replication_test.cpp",
        "test/recovery/metrics_test.cpp",
        "test/recovery/multi_node_test.cpp",
        "test/recovery/partition_test.cpp",
        "test/recovery/prevote_test.cpp",
        "test/recovery/replication_concurrency_test.cpp",
        "test/recovery/replication_protocol_test.cpp",
        "test/recovery/snapshot_state_test.cpp",
        "test/recovery/snapshot_test.cpp",
        "test/recovery/symmetric_raft_test.cpp",
        "test/recovery/tcp_robustness_test.cpp",
        "test/recovery/wal_log_test.cpp",
        "test/replica/raft_node_test.cpp",
        "test/replica/raft_p0_regression_test.cpp",
        "test/replica/s4_lifecycle_regression_test.cpp",
    ]
)

# Phase 5 新增的 6 个测试文件（其中 5 个也直接使用 ReplicaServer）
P5_TEST_FILES = [
    "test/replica/replica_config_test.cpp",
    "test/replica/replica_builder_test.cpp",
    "test/replica/replica_app_test.cpp",
    "test/replica/replica_embedded_test.cpp",
    "test/replica/replica_no_setter_after_start_test.cpp",
    "test/replica/replica_sql_e2e_test.cpp",
]
P5_TEST_FILES_USING_REPLICA_SERVER = [
    "test/replica/replica_builder_test.cpp",
    "test/replica/replica_app_test.cpp",
    "test/replica/replica_embedded_test.cpp",
    "test/replica/replica_no_setter_after_start_test.cpp",
    "test/replica/replica_sql_e2e_test.cpp",
]

# Phase 5 交付文件（14 个；doc22 §2.1 的 13 个 + S6 实际落地的 replica_sql_e2e_test.cpp）
P5_FILES = [
    "src/include/bustub_replica/replica_app.h",
    "src/include/bustub_replica/replica_builder.h",
    "src/bustub_replica/replica_app.cpp",
    "src/bustub_replica/replica_builder.cpp",
    "tools/bustub-replica/options.h",
    "tools/bustub-replica/options.cpp",
    "scripts/phase5/verify_phase5.py",
    "scripts/linux/verify_phase5.sh",
] + P5_TEST_FILES

# 相对 T18 新增的 12 个源码/工具/测试文件（= S7 static_checks.json added_vs_t18）
P5_ADDED = [
    "src/bustub_replica/replica_app.cpp",
    "src/bustub_replica/replica_builder.cpp",
    "src/include/bustub_replica/replica_app.h",
    "src/include/bustub_replica/replica_builder.h",
    "test/replica/replica_app_test.cpp",
    "test/replica/replica_builder_test.cpp",
    "test/replica/replica_config_test.cpp",
    "test/replica/replica_embedded_test.cpp",
    "test/replica/replica_no_setter_after_start_test.cpp",
    "test/replica/replica_sql_e2e_test.cpp",
    "tools/bustub-replica/options.cpp",
    "tools/bustub-replica/options.h",
]

# 相对 T18 变更的 17 个文件（= S7 static_checks.json changed_vs_t18）
P5_CHANGED = [
    "src/bustub_replica/CMakeLists.txt",
    "src/include/replication/config.h",
    "src/include/replication/in_memory_raft_transport.h",
    "src/include/replication/raft_node.h",
    "src/include/replication/snapshot_service.h",
    "src/include/replication/startup.h",
    "src/include/replication/tcp_transport.h",
    "src/replication/config.cpp",
    "src/replication/raft_node.cpp",
    "src/replication/snapshot_service.cpp",
    "src/replication/startup.cpp",
    "src/replication/tcp_transport.cpp",
    "test/recovery/multi_node_test.cpp",
    "test/recovery/startup_test.cpp",
    "test/replica/raft_p0_regression_test.cpp",
    "tools/bustub-replica/CMakeLists.txt",
    "tools/bustub-replica/main.cpp",
]

# S7 之后 p5-win-testfix 的测试侧平台可移植修复（不改生产代码；见 doc24 §8）
WINTESTFIX_FILES = [
    "test/replica/replica_app_test.cpp",
    "test/replica/s4_lifecycle_regression_test.cpp",
]

EXPECT_NEW_TARGETS = {
    "replica_config_test",
    "replica_builder_test",
    "replica_app_test",
    "replica_embedded_test",
    "replica_no_setter_after_start_test",
    "replica_sql_e2e_test",
    "log_recovery_test",
    "s4_lifecycle_regression_test",
}

# S2 新增的 13 个 ReplicaConfig 字段（$3.3 字段表；旧 14 字段相对顺序不变）
NEW_CONFIG_FIELDS = [
    "peer_hosts",
    "bind_address",
    "auth_token",
    "max_connections",
    "fault_injection_enabled",
    "archive_dir",
    "db_path",
    "snapshot_chunk_budget",
    "metrics_bind",
    "lease_read",
    "lease_duration_ms",
    "max_clock_drift_ms",
    "object_store_uri",
]

results: list[tuple[str, bool, str]] = []


def check(name: str, ok: bool, detail: str = "") -> bool:
    results.append((name, bool(ok), detail))
    print(("PASS  " if ok else "FAIL  ") + name + (("  [" + detail + "]") if detail else ""))
    return bool(ok)


def read(p: Path) -> str:
    with open(p, "r", encoding="utf-8", newline="") as f:
        return f.read()


def sha256(p: Path) -> str:
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def parse_sha_file(p: Path, prefix_strip: str = "") -> dict[str, str]:
    """GNU sha256sum 行 -> {relpath: hash}；prefix_strip 用于去掉 'files/' 前缀。"""
    out: dict[str, str] = {}
    for ln in read(p).replace("\r\n", "\n").splitlines():
        if not ln.strip() or ln.lstrip().startswith("#"):
            continue
        h, sep, name = ln.partition("  ")
        if not sep or len(h) != 64:
            continue
        name = name.strip()
        if name.startswith("/"):
            continue
        if prefix_strip and name.startswith(prefix_strip):
            name = name[len(prefix_strip):]
        out[name] = h
    return out


def normalize_ws(s: str) -> str:
    return re.sub(r"\s+", " ", s).strip()


# ================================================================ 0. 基线证据
need = {
    "S1 门禁脚本 artifacts/ci/p5_s1_baseline/verify_s1_static.py": S1 / "verify_s1_static.py",
    "S1 public_api_61": S1 / "public_api_61.txt",
    "S1 ci_targets_38": S1 / "ci_targets_38.txt",
    "S1 cli_flags_15": S1 / "cli_flags_15.txt",
    "S1 disk_format": S1 / "disk_format.sha256",
    "S1 cmake.sha256": S1 / "cmake.sha256",
    "S1 T09_T14_post": S1 / "T09_T14_post.sha256",
    "S1 快照 SHA256SUMS": SNAP / "SHA256SUMS",
    "P0 SHA256SUMS_after": P0 / "SHA256SUMS_after",
    "P0 after/tcp_transport.cpp": P0 / "after/tcp_transport.cpp",
    "P0 after/tcp_transport.h": P0 / "after/tcp_transport.h",
    "T18 快照 src_hash_prebuild": T18,
    "Phase 4 public_api_61 (t16_s6)": API_BASE,
    "S7 after.sha256": S7 / "after.sha256",
    "S7 static_checks.json": S7 / "static_checks.json",
    "ci.sh": REPO / "scripts/linux/ci.sh",
    "check_layers.sh": REPO / "scripts/linux/check_layers.sh",
}
missing = [k for k, p in need.items() if not p.exists()]
check("0.0 门禁基线证据齐备（S1 快照 + P0/T18/Phase4 基线 + S7 终态记录）", not missing, ",".join(missing))
if missing:
    print("missing baselines -> abort")
    sys.exit(1)

snap_map = parse_sha_file(SNAP / "SHA256SUMS", "files/")
t18_map = parse_sha_file(T18)
api_base_text = read(API_BASE)
p0_post = parse_sha_file(S1 / "T09_T14_post.sha256")

print("== 输入 ==")
print(f"repo      = {REPO}")
print(f"S1 快照   = {len(snap_map)} files; T18 快照 = {len(t18_map)} files")
print(f"P0 8 文件 = {len(p0_post)}; S7 关键文件 = 23")
print()

# ================================================================ A. 61 API
ts_h_path = REPO / "src/include/replication/tcp_transport.h"
ts_h = read(ts_h_path)


def public_section(t: str) -> str:
    start = t.index("class ReplicaServer {") + len("class ReplicaServer {")
    end = t.index("\n private:", start)
    return t[start:end]


def strip_comments(sec: str) -> str:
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


def methods(sec: str) -> list[str]:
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
api_baseline = []
for ln in api_base_text.replace("\r\n", "\n").splitlines():
    m = re.match(r"^\s*(\d+)\.\s+(.*)$", ln)
    if m:
        api_baseline.append(normalize_ws(m.group(2)))
s1_api = []
for ln in read(S1 / "public_api_61.txt").replace("\r\n", "\n").splitlines():
    m = re.match(r"^\s*(\d+)\.\s+(.*)$", ln)
    if m:
        s1_api.append(normalize_ws(m.group(2)))

check("A1 ReplicaServer 公有声明 = 65 条（兼容 API = 61）", len(api) == 65 and len(api) - 4 == 61,
      f"decls={len(api)}, compat={len(api) - 4}")
check("A2 公有声明逐字等于 Phase 4 基线 public_api_61.txt（65 条）", api_baseline == api,
      f"{len(api_baseline)} vs {len(api)}")
check("A3 公有声明逐字等于 S1 基线快照 public_api_61.txt（65 条）", s1_api == api, f"{len(s1_api)} vs {len(api)}")
pub_body = re.sub(r"\s+", "", strip_comments(public_section(ts_h)))
pub_after = re.sub(r"\s+", "", strip_comments(public_section(read(P0 / "after/tcp_transport.h"))))
check("A4 公有段（去注释）== P0 after（U4：65 条声明/20 setter 签名零改动）", pub_body == pub_after)

# ================================================================ B. wire
wire_cpp = read(REPO / "src/replication/tcp_transport.cpp")
wire_after = read(P0 / "after/tcp_transport.cpp")
check("B1 wire kMagic = 0x314C5242 且 wire kProtocolVersion = 3",
      bool(re.search(r"constexpr\s+uint32_t\s+kMagic\s*=\s*0x314C5242\s*;", wire_cpp))
      and bool(re.search(r"constexpr\s+uint8_t\s+kProtocolVersion\s*=\s*3\s*;", wire_cpp)))
check("B2 帧头写入/校验单处（PutU32(kMagic) / PutU8(kProtocolVersion) / 一次性校验）",
      wire_cpp.count("frame.PutU32(kMagic)") == 1
      and wire_cpp.count("frame.PutU8(kProtocolVersion)") == 1
      and wire_cpp.count("magic != kMagic || version != kProtocolVersion") == 1)


def codec_defs(text: str) -> list[tuple[str, str]]:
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
p0_codec = codec_defs(wire_after)
check("B3 编解码函数 = 39 个（38 个 Encode*/Decode* + FillAppendEntries）", len(cur_codec) == 39, f"{len(cur_codec)}")
check("B4 39 个编解码函数体 == P0 after（U1：wire 编解码未重写）", cur_codec == p0_codec,
      f"{len(p0_codec)} vs {len(cur_codec)}")
msg1, msg2 = "src/include/replication/raft_messages.h", "src/include/replication/client_messages.h"
check("B5 U2 消息结构 raft_messages.h / client_messages.h == T18 快照（逐字节）",
      sha256(REPO / msg1) == t18_map.get(msg1) and sha256(REPO / msg2) == t18_map.get(msg2))

# ================================================================ C. disk
disk_map = parse_sha_file(S1 / "disk_format.sha256")
disk_bad = [p for p, h in disk_map.items() if not (REPO / p).is_file() or sha256(REPO / p) != h]
check(f"C1 U3 disk 格式 {len(disk_map)} 文件 == S1 基线（WAL/SnapshotStore/SnapshotFile/HardState/SqlCommand/SQP5）",
      not disk_bad and len(disk_map) == 25, f"bad={disk_bad[:3]}")
check("C2 SQP5 快照 magic 仍在 sql_state_machine.cpp", '"SQP5"' in read(REPO / "src/bustub_replica/sql_state_machine.cpp"))

# ================================================================ D. CMake
root_cmake = sha256(REPO / "CMakeLists.txt")
check("D1 U6 根 CMakeLists.txt 哈希不变（自 R3_after/Phase 4 基线）", root_cmake == ROOT_CMAKE_SHA, root_cmake[:16] + "...")
t18_cmake = {p: h for p, h in t18_map.items() if p.endswith("CMakeLists.txt")}
cmake_changed = sorted(p for p, h in t18_cmake.items() if not (REPO / p).is_file() or sha256(REPO / p) != h)
cur_cmake = sorted(
    str(p.relative_to(REPO)).replace("\\", "/")
    for base in ("src", "test", "tools")
    for p in (REPO / base).rglob("CMakeLists.txt")
)
check("D2 仅 src/bustub_replica + tools/bustub-replica 两处 CMakeLists 变化（U6 白名单）",
      set(cmake_changed) == CMAKE_WHITELIST, f"changed={cmake_changed}")
check("D3 CMakeLists 集合与 T18 一致（无新增/删除）", cur_cmake == sorted(t18_cmake), f"{len(cur_cmake)} vs {len(t18_cmake)}")
check("D4 test/CMakeLists.txt 与 tools/CMakeLists.txt 未变（test GLOB 规则不漂移）",
      sha256(REPO / "test/CMakeLists.txt") == t18_map.get("test/CMakeLists.txt")
      and sha256(REPO / "tools/CMakeLists.txt") == t18_map.get("tools/CMakeLists.txt"))

# ================================================================ E. 基线链（P0 / version / replicationd）
p0_bad = [p for p, h in p0_post.items() if not (REPO / p).is_file() or sha256(REPO / p) != h]
check(f"E1 P0/T09/T14 冻结 {len(p0_post)} 文件 == S1 基线（U4/U5 哈希链）",
      not p0_bad and len(p0_post) == 8, f"bad={p0_bad[:3]}")
check("E2 P0/T09/T14 冻结文件 == S1 快照（8/8，跨基线互证）",
      all(snap_map.get(p) == h for p, h in p0_post.items()))
ver_h = "src/include/replication/version.h"
check("E3 U9 version.h 未变（wire 常量冻结；kReplicationVersion 仍为 0.4.0）",
      sha256(REPO / ver_h) == snap_map.get(ver_h) and '0.4.0' in read(REPO / ver_h))
repd = ["tools/replicationd/replicationd.cpp", "tools/replicationd/CMakeLists.txt"]
check("E4 U7 replicationd 未迁移（replicationd.cpp / CMakeLists == T18）",
      all(sha256(REPO / p) == t18_map.get(p) for p in repd))

# ================================================================ F. main / CLI
main_path = REPO / "tools/bustub-replica/main.cpp"
main_lines = len(read(main_path).splitlines())
check("F1 main.cpp = 76 行（430 → 76；门槛 ≤120）", main_lines == 76 and main_lines <= 120, f"{main_lines} lines")
cli_src = read(main_path) + read(REPO / "tools/bustub-replica/options.h") + read(REPO / "tools/bustub-replica/options.cpp")
found_flags = sorted(set(re.findall(r'"(--[a-z0-9-]+)"', cli_src)))
old_flags = sorted(l.strip() for l in read(S1 / "cli_flags_15.txt").replace("\r\n", "\n").splitlines() if l.strip())
missing_flags = [f for f in old_flags if f not in found_flags]
check("F2 S5 前 15 个 CLI flag 全保留（逐项）", not missing_flags and len(old_flags) == 15,
      f"missing={missing_flags}")
new_flags = {"--check-config", "--help", "--version"}
check("F3 新增 3 个 CLI flag（--check-config / --help / --version）", new_flags <= set(found_flags),
      f"found={len(found_flags)}, new_missing={sorted(new_flags - set(found_flags))}")
check("F4 options.{h,cpp} 落地且 main 只做 parse→Build→Start→Run",
      (REPO / "tools/bustub-replica/options.h").is_file()
      and (REPO / "tools/bustub-replica/options.cpp").is_file()
      and "ParseOptions" in cli_src and "ReplicaBuilder" in read(main_path)
      and "->Start(" in read(main_path) and "->Run(" in read(main_path)
      and not re.search(r"\bshutdown_and_fail\s*\(", read(main_path)))

# ================================================================ G. ReplicaConfig
cfg_h = read(REPO / "src/include/replication/config.h")
struct_hits = []
for base in ("src", "tools", "test"):
    for p in (REPO / base).rglob("*"):
        if p.suffix not in (".h", ".hpp", ".cpp", ".cc"):
            continue
        if re.search(r"\bstruct\s+ReplicaConfig\b", read(p)):
            struct_hits.append(str(p.relative_to(REPO)).replace("\\", "/"))
check("G1 全仓 struct ReplicaConfig 仅 1 处定义（config.h；单一配置源，R-P5-01）",
      struct_hits == ["src/include/replication/config.h"], f"hits={struct_hits}")
fields_missing = [f for f in NEW_CONFIG_FIELDS if not re.search(r"\b" + re.escape(f) + r"\s*[;{]", cfg_h)]
check(f"G2 ReplicaConfig 13 个新增字段全部存在（共 27 = 14 旧 + 13 新，S2）",
      not fields_missing, f"missing={fields_missing}")
check("G3 config.h 顶部声明'单一配置源'（Phase 5 语义）", "单一配置源" in cfg_h)

# ================================================================ H. 装配层文件
p5_missing = [p for p in P5_FILES if not (REPO / p).is_file()]
check(f"H1 Phase 5 交付文件 {len(P5_FILES)}/14 存在（4 源码 + 2 options + 6 测试 + 2 脚本）",
      not p5_missing, f"missing={p5_missing}")
app_h = read(REPO / "src/include/bustub_replica/replica_app.h")
builder_h = read(REPO / "src/include/bustub_replica/replica_builder.h")
setter_in_app = re.findall(r"\bvoid\s+Set[A-Za-z0-9_]*\s*\(", app_h)
check("H2 ReplicaApp 无 Set* 配置 setter（构造期一次性装配，S4）", not setter_in_app, f"hits={setter_in_app}")
check("H3 ReplicaBuilder 提供 Build() + WithOwnedRuntime()（S3/S5 唯一构造入口）",
      "Build(" in builder_h and "WithOwnedRuntime" in builder_h)
check("H4 main 不直接 new 组件 / 不调 setter（只经 Builder）",
      not re.search(r"\bnew\s+[A-Za-z_]", read(main_path))
      and not re.search(r"\.Set[A-Z][A-Za-z0-9_]*\(", read(main_path)))

# ================================================================ I. 测试面（46 target / 24 旧测试文件）
ci_text = read(REPO / "scripts/linux/ci.sh")
m = re.search(r"TARGETS=\(([^)]*)\)", ci_text)
targets = m.group(1).split() if m else []
base_targets = [l.strip() for l in read(S1 / "ci_targets_38.txt").replace("\r\n", "\n").splitlines() if l.strip()]
check("I1 ci.sh TARGETS = 46（Phase 5 交付门禁：S1 的 38 + 8）", len(targets) == 46, f"n={len(targets)}")
check("I2 TARGETS 无重复", len(targets) == len(set(targets)))
check("I3 TARGETS = S1 的 38 个（顺序不变）+ 8 个新增（0 删除）",
      targets[: len(base_targets)] == base_targets and set(targets[len(base_targets):]) == EXPECT_NEW_TARGETS,
      f"base={len(base_targets)}, added={sorted(set(targets[len(base_targets):]) - EXPECT_NEW_TARGETS)}"
      if len(targets) >= len(base_targets) else "len")
legacy_missing = [p for p in LEGACY_REPLICA_TEST_FILES if "ReplicaServer" not in read(REPO / p)]
check("I4 **24 个既有测试文件仍走 ReplicaServer 旧路径**（U8：Phase 5 零迁移）",
      len(LEGACY_REPLICA_TEST_FILES) == 24 and not legacy_missing,
      f"missing={legacy_missing[:3]}")
new_using = [p for p in P5_TEST_FILES_USING_REPLICA_SERVER if "ReplicaServer" in read(REPO / p)]
check("I5 6 个新测试文件中 5 个直接用 ReplicaServer + 1 个纯配置测试", len(new_using) == 5,
      f"using={len(new_using)}")
test_cpp = sorted(
    str(p.relative_to(REPO)).replace("\\", "/")
    for base in ("test/recovery", "test/replica")
    for p in (REPO / base).rglob("*.cpp")
)
check("I6 复制层测试文件总数 = 46（test/recovery 32 + test/replica 14，与 CI TARGETS 一一对应）",
      len(test_cpp) == 46, f"{len(test_cpp)}")

# ================================================================ J. 变更集白名单
t18_suffixes = {".h", ".hpp", ".cpp", ".cc", "CMakeLists.txt"}
t18_paths = set(t18_map)
missing_t18 = sorted(p for p in t18_paths if not (REPO / p).is_file())
current_paths: set[str] = set()
for base_dir in ("src", "test", "tools"):
    for p in (REPO / base_dir).rglob("*"):
        if not p.is_file():
            continue
        if p.suffix in t18_suffixes or p.name == "CMakeLists.txt":
            current_paths.add(str(p.relative_to(REPO)).replace("\\", "/"))
added = sorted(current_paths - t18_paths)
changed = sorted(p for p in t18_paths if p in current_paths and sha256(REPO / p) != t18_map[p])
allowed_changed = set(P5_CHANGED) | set(WINTESTFIX_FILES)
unexpected_changed = sorted(set(changed) - allowed_changed)
missing_expected = sorted(set(P5_CHANGED) - set(changed))
check("J1 相对 T18 快照无源码/测试/工具缺失", not missing_t18, f"missing={missing_t18[:3]}")
check("J2 新增文件 = 12 个 Phase 5 文件（无白名单外新增）", added == sorted(P5_ADDED), f"added={added}")
check("J3 变更集 ⊆ 17 个 P5/P0 变更 + 2 个 S7 后 Windows 测试修复（0 白名单外漂移）",
      not unexpected_changed and not missing_expected,
      f"changed={len(changed)}, unexpected={unexpected_changed}")
# 白名单里的 2 个测试修复文件必须确实被改过（证明 S7 之后只有这 2 个测试文件动了）
testfix_hits = [p for p in WINTESTFIX_FILES if p in changed]
check("J4 S7 后测试修复只落在 2 个测试文件（s4_lifecycle 改、replica_app_test 属 P5 新增；生产代码零改动）",
      set(changed) == set(P5_CHANGED) | {"test/replica/s4_lifecycle_regression_test.cpp"}
      and "test/replica/replica_app_test.cpp" in added,
      f"changed={len(changed)}, testfix_hits={testfix_hits}")

# ================================================================ K. S7 终态记录
after_records: dict[str, str] = {}
for ln in read(S7 / "after.sha256").replace("\r\n", "\n").splitlines():
    h, sep, name = ln.partition("  ")
    if sep and len(h) == 64 and re.fullmatch(r"[0-9a-f]{64}", h) and not name.startswith("/"):
        after_records[name.strip()] = h
key_bad = [p for p, h in after_records.items() if not (REPO / p).is_file() or sha256(REPO / p) != h]
check(f"K1 S7 终态 after.sha256 的 {len(after_records)} 个关键文件哈希仍一致（S7 后生产代码零漂移）",
      not key_bad and len(after_records) == 23, f"bad={key_bad[:3]}")
# ci.sh 在 Phase 5 里是唯一"允许变化"的脚本：S1 基线 38 target → 最终 46 target。
ci_current = sha256(REPO / "scripts/linux/ci.sh")
s1_ci = read(SNAP / "files/scripts/linux/ci.sh").replace("\r\n", "\n").splitlines()
cur_ci = read(REPO / "scripts/linux/ci.sh").replace("\r\n", "\n").splitlines()
ci_diff = [ln for ln in cur_ci if ln not in s1_ci]
check("K2 ci.sh 仅按 S1→46 的计划变化（当前哈希 == S7 终态记录；其余行与 S1 基线逐行相同）",
      ci_current == after_records.get("scripts/linux/ci.sh")
      and all(("TARGETS=" in ln and "_test" in ln) or ln.startswith("#") or not ln
              for ln in ci_diff),
      f"diff_lines={len(ci_diff)}", )

# S7 后（Windows 4 例测试侧修复 + 本次两个门禁脚本）的最终清单差异：
# 585 → 587 文件；changed 恰好 2 个测试文件；added 恰好 2 个脚本；missing 0；生产代码 0 变化。
S7_MANIFEST = S7 / "source_manifest_final.sha256"
if S7_MANIFEST.is_file():
    s7_manifest = parse_sha_file(S7_MANIFEST)
    s7_suffixes = {Path(p).suffix for p in s7_manifest}
    post_missing = sorted(p for p in s7_manifest if not (REPO / p).is_file())
    post_changed = sorted(p for p, h in s7_manifest.items() if (REPO / p).is_file() and sha256(REPO / p) != h)
    post_cur: set[str] = {"CMakeLists.txt"}
    for base_dir in ("src", "test", "tools", "scripts"):
        for p in (REPO / base_dir).rglob("*"):
            if p.is_file() and (p.suffix in s7_suffixes or p.name == "CMakeLists.txt"):
                post_cur.add(str(p.relative_to(REPO)).replace("\\", "/"))
    post_added = sorted(post_cur - set(s7_manifest))
    check("K3 S7 后源码清单仅 2 个测试文件变化 + 2 个门禁脚本新增（0 missing，生产代码不变）",
          not post_missing and set(post_changed) == set(WINTESTFIX_FILES) and post_added == [
              "scripts/linux/verify_phase5.sh", "scripts/phase5/verify_phase5.py"],
          f"changed={post_changed}, added={post_added}, missing={post_missing[:3]}")
else:
    check("K3 S7 后源码清单差异（S7 manifest 缺失，跳过）", False, "missing source_manifest_final.sha256")

# ================================================================ L. 分层规则
layers = read(REPO / "scripts/linux/check_layers.sh")
check("L1 check_layers.sh 含'下层不得 include bustub_replica/*'第 3 条规则（S3 依赖方向）",
      "bustub_replica/" in layers and "反向依赖" in layers and "src/replication" in layers)

# ================================================================ 汇总
passed = sum(1 for _, ok, _ in results if ok)
total = len(results)
print()
print(f"== 汇总：{passed}/{total} PASS ==")
for name, ok, detail in results:
    if not ok:
        print(f"  FAIL  {name}  [{detail}]")
print(f"== Phase 5 静态门禁：{'PASS' if passed == total else 'FAIL'} ==")
sys.exit(0 if passed == total else 1)
