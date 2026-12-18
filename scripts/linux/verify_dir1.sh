#!/usr/bin/env bash
#
# 方向一 P0-5（docs/整合/37 §2 P0-5）：`verify_dir1.sh` 静态门禁。
#
# 只读、秒级（不构建、不启动进程）。检查项（每组一个 PASS/FAIL，失败打印明细）：
#   S1 P0 交付/证据文件存在：P0-5 的可执行/源码文件 + docs/整合/37 + P0-1/P0-3、P0-2 的证据；
#   S2 28+M6 崩溃点登记：crash_points_test.cpp 的 kPointStatus 表恰好 28 行、编号唯一、
#      P/F/S/I/A 五类计数 = 6/6/5/7/4、等价覆盖 3 个（P-4/P-5/F-5）、doc34 逐类行数够、
#      crash_points_test 用例 >= 28；M5 追加 membership_crash_points_test.cpp 的
#      kMembershipPointStatus 表恰好 6 行（M-1..M-6 唯一）、doc34 M 类 >= 6 行；
#      CI TARGETS 含崩溃矩阵 8 个 target（新增 membership_crash_points_test）；
#   S3 61 兼容 API 不变：ReplicaServer 公有声明 65 条 / 兼容 API 61 条，逐字等于
#      artifacts/ci/t16_s6/public_api_61.txt（忽略 [[deprecated]] 属性）；
#   S4 disk 25 字节格式不变：artifacts/ci/p5_s1_baseline/disk_format.sha256 的 25 个
#      WAL/Snapshot/HardState/SqlCommand/SQP5 文件 sha256 逐字节不变；
#   S5 wire 常量不变：kMagic=0x314C5242、帧头 kProtocolVersion=3、帧头写入单处且顺序
#      不变、version.h 的 kReplicationVersion=0.4.0 与 kProtocolVersion=4；
#   S6 /readyz 统一：两个入口（ReplicaBuilder owned-runtime 与 tools/replicationd）都
#      调用同一个 InstallReadinessRoute；判定输入含 进程存活/未 FENCE/Raft 已启动/有 leader
#      四项；旧的手写 /readyz 路由已全部移除；replica_app_test 含正常/FENCE/未选主用例；
#   S7 CI 接线：ci.sh TARGETS 含 recovery_e2e_test 及 readyz/恢复相关 target；
#      ci.sh 接入本脚本（`dir1 static gate` 阶段）、崩溃矩阵门禁、P6 静态门禁；
#      单测阶段前构建 `bustub-pitr` 并通过 BUSTUB_PITR_BIN 供 recovery_e2e_test 的 PITR
#      进程级子用例使用。
#
# 用法：
#   bash scripts/linux/verify_dir1.sh [--static-only]
#   - `--static-only`：显式声明只跑静态门禁（本脚本当前没有动态部分，等价默认行为）。
#   - `-h/--help`：打印本说明。
#
# 退出码：0 = 全 PASS；1 = 有 FAIL；2 = 参数错误。
#
# 说明：本脚本不写任何文件；它只读取工作区（含 artifacts 基线）并做文本/哈希比较。
# 回滚：删除本文件 + 还原 ci.sh（备份见 %TEMP%\p0_verify_backup\scripts\linux\ci.sh）。
#
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT" || exit 1

for arg in "$@"; do
  case "$arg" in
    --static-only) ;;
    -h | --help) sed -n '2,33p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "[dir1] unknown argument: $arg" >&2; exit 2 ;;
  esac
done

PASSED=0
FAILED=0
pass() { PASSED=$((PASSED + 1)); printf '[dir1] PASS  %s\n' "$*"; }
fail() {
  FAILED=$((FAILED + 1))
  printf '[dir1] FAIL  %s\n' "$*"
}

# ───────────────────────────── S1 P0 文件存在 ─────────────────────────────

p0_files=(
  "docs/整合/37_未完成项优先级与执行计划.md"
  "scripts/linux/verify_dir1.sh"
  "test/recovery/recovery_e2e_test.cpp"
  "src/include/replication/readiness.h"
  "src/replication/readiness.cpp"
  "src/include/bustub_replica/replica_readiness.h"
  "src/bustub_replica/replica_readiness.cpp"
  "artifacts/p0_1_p0_3/REPORT.md"
  "artifacts/p0_2_timeline/README.md"
)

static_gate_p0_files() {
  local missing=() file
  for file in "${p0_files[@]}"; do
    [[ -f "$ROOT/$file" ]] || missing+=("$file")
  done
  if [[ ${#missing[@]} -eq 0 ]]; then
    pass "S1 P0 交付/证据文件存在（${#p0_files[@]} 个：P0-5 源码/测试/门禁 + P0-1/P0-2 证据 + 计划）"
  else
    fail "S1 P0 文件缺失: ${missing[*]}"
  fi
}

# ───────────────────────────── S2 28 崩溃点登记 ─────────────────────────────

static_gate_crash_points() {
  python3 - "$ROOT" <<'PY'
import re
import sys
from pathlib import Path

root = Path(sys.argv[1]).resolve()
ok = True


def report(name, passed, detail=""):
    global ok
    ok = ok and passed
    print(("[dir1] PASS  " if passed else "[dir1] FAIL  ") + name + (("  [" + detail + "]") if detail else ""))


crash_src = root / "test/recovery/crash_points_test.cpp"
m_src = root / "test/recovery/membership_crash_points_test.cpp"
doc34 = root / "docs/整合/34_崩溃矩阵与恢复语义.md"
ci = root / "scripts/linux/ci.sh"
if not crash_src.is_file():
    report("S2 crash_points_test.cpp 存在", False)
    sys.exit(1)
text = crash_src.read_text(encoding="utf-8", errors="replace")
rows = re.findall(r"^\s*\{CrashPointId::k([PFSIA])(\d+),", text, re.MULTILINE)
ids = [f"{c}-{n}" for c, n in rows]
unique = len(set(ids)) == len(ids)
report(f"S2a kPointStatus 登记 28 行且编号唯一", len(rows) == 28 and unique,
       f"rows={len(rows)}, unique={len(set(ids))}" + ("" if unique else ", duplicates exist"))

counts = {}
for c, _ in rows:
    counts[c] = counts.get(c, 0) + 1
expected = {"P": 6, "F": 6, "S": 5, "I": 7, "A": 4}
counts_ok = counts == expected
report("S2b P/F/S/I/A 五类计数 = 6/6/5/7/4", counts_ok,
       f"actual={counts}" if not counts_ok else f"actual={counts}")

equiv = re.findall(r"^\s*\{CrashPointId::k[PFSIA]\d+, .*, false,", text, re.MULTILINE)
report("S2c 无法真崩的等价覆盖点恰好 3 个（P-4/P-5/F-5 显式写明）", len(equiv) == 3,
       f"equiv_rows={len(equiv)}")

cases = re.findall(r"^TEST\(CrashPointsTest,", text, re.MULTILINE)
report("S2d crash_points_test 崩溃点用例 >= 28", len(cases) >= 28, f"cases={len(cases)}")

m_text = m_src.read_text(encoding="utf-8", errors="replace") if m_src.is_file() else ""
m_rows = re.findall(r"^\s*\{CrashPointId::kM(\d+),", m_text, re.MULTILINE)
m_ids = [f"M-{n}" for n in m_rows]
m_unique = len(set(m_ids)) == len(m_ids) and set(m_ids) == {f"M-{i}" for i in range(1, 7)}
report("S2h membership kMembershipPointStatus 登记 M-1..M-6 恰好 6 行且唯一",
       len(m_rows) == 6 and m_unique, f"m_rows={len(m_rows)}, unique={len(set(m_ids))}")
m_cases = re.findall(r"^TEST\(MembershipCrashPointsTest,", m_text, re.MULTILINE)
report("S2i membership_crash_points_test 用例 >= 6", len(m_cases) >= 6, f"cases={len(m_cases)}")

if doc34.is_file():
    doc34_text = doc34.read_text(encoding="utf-8", errors="replace")
    doc_counts = {c: len(re.findall(r"\| " + c + r"-\d+ \|", doc34_text)) for c in expected}
    doc_m = len(re.findall(r"\| M-\d+ \|", doc34_text))
    doc_ok = all(doc_counts[c] >= expected[c] for c in expected) and doc_m >= 6
    report("S2e doc34 按 P/F/S/I/A/M 逐点登记（行数 >= 6/6/5/7/4/6）", doc_ok,
           f"doc34={doc_counts}, M={doc_m}")
else:
    report("S2e docs/整合/34 存在", False)

if ci.is_file():
    ci_text = ci.read_text(encoding="utf-8", errors="replace")
    matrix_targets = ["crash_points_test", "crash_matrix_test", "crash_matrix_smoke_test",
                      "wal_ack_durability_test", "snapshot_atomicity_test", "install_atomicity_test",
                      "recovery_determinism_test", "membership_crash_points_test"]
    missing = [t for t in matrix_targets if not re.search(r"(^|[ (])" + re.escape(t) + r"([ )]|$)", ci_text)]
    report("S2f 崩溃矩阵 8 个 target 都在 ci.sh TARGETS", not missing, f"missing={missing}" if missing else "")
    report("S2g ci.sh 有 crash matrix gate 且断言 28 个崩溃点", "crash matrix gate" in ci_text and "28 个崩溃点" in ci_text)
else:
    report("S2g scripts/linux/ci.sh 存在", False)

sys.exit(0 if ok else 1)
PY
  local rc=$?
  if [[ "$rc" -eq 0 ]]; then
    pass "S2 28+M6 崩溃点登记完整（28+6 行 / 唯一 / 五类+M / 3 等价 / doc34 / CI）"
  else
    fail "S2 28+M6 崩溃点登记不完整（见上面 FAIL 明细）"
  fi
}

# ───────────────────────────── S3 61 API + S4 disk 25 ─────────────────────────────

static_gate_invariants() {
  python3 - "$ROOT" <<'PY'
import hashlib
import re
import sys
from pathlib import Path

root = Path(sys.argv[1]).resolve()
ok = True


def report(name, passed, detail=""):
    global ok
    ok = ok and passed
    print(("[dir1] PASS  " if passed else "[dir1] FAIL  ") + name + (("  [" + detail + "]") if detail else ""))


def read_text(path):
    return path.read_text(encoding="utf-8", newline="")


def sha256(path):
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def parse_sha_file(path):
    entries = {}
    for line in read_text(path).replace("\r\n", "\n").splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        digest, sep, name = line.partition("  ")
        if not sep or len(digest) != 64:
            continue
        entries[name.strip()] = digest
    return entries


# ── S3：disk 25（Phase 5 冻结的 WAL / SnapshotStore / SnapshotFile / HardState /
#         SqlCommand / SQP5 文件 sha256；P0-2/P7 的 rebaseline 已在基线文件头登记）──
disk_sha = root / "artifacts/ci/p5_s1_baseline/disk_format.sha256"
if not disk_sha.is_file():
    report("S3a disk 25 基线 artifacts/ci/p5_s1_baseline/disk_format.sha256 存在", False)
else:
    disk_map = parse_sha_file(disk_sha)
    bad = [p for p, h in disk_map.items() if not (root / p).is_file() or sha256(root / p) != h]
    report(f"S3b disk 25 字节格式不变（{len(disk_map)} 个文件 sha256）", len(disk_map) == 25 and not bad,
           f"bad={bad[:3]}" if bad else f"files={len(disk_map)}")

# ── S4：61 兼容 API（ReplicaServer 公有声明 65 条 = 61 兼容 + ctor/dtor/copy-ctor/copy-assign）──
api_base_path = root / "artifacts/ci/t16_s6/public_api_61.txt"
transport_h = root / "src/include/replication/tcp_transport.h"


def public_section(text):
    start = text.index("class ReplicaServer {") + len("class ReplicaServer {")
    end = text.index("\n private:", start)
    return text[start:end]


def strip_comments(section):
    out, i = [], 0
    while i < len(section):
        if section.startswith("//", i):
            j = section.find("\n", i)
            i = len(section) if j < 0 else j
        elif section.startswith("/*", i):
            j = section.find("*/", i + 2)
            i = len(section) if j < 0 else j + 2
        else:
            out.append(section[i])
            i += 1
    return "".join(out)


def declarations(section):
    section = strip_comments(section)
    statements, current, depth = [], [], 0
    for ch in section:
        current.append(ch)
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                statements.append("".join(current))
                current = []
        elif ch == ";" and depth == 0:
            statements.append("".join(current))
            current = []
    out = []
    for statement in statements:
        statement = re.sub(r"\s+", " ", statement).strip()
        if statement.startswith("public:"):
            statement = statement[len("public:"):].strip()
        if not statement or statement.startswith("using ") or statement.startswith("enum "):
            continue
        if "(" in statement:
            out.append(statement)
    return out


if not api_base_path.is_file() or not transport_h.is_file():
    report("S4a 61 API 基线/源码头文件存在", False)
else:
    baseline = []
    for line in read_text(api_base_path).replace("\r\n", "\n").splitlines():
        match = re.match(r"^\s*(\d+)\.\s+(.*)$", line)
        if match:
            baseline.append(re.sub(r"\s+", " ", match.group(2)).strip())

    def strip_deprecated_attribute(declaration):
        return re.sub(r"\[\[deprecated\([^]]*\)\]\]\s*", "", declaration).strip()

    current = [strip_deprecated_attribute(item) for item in declarations(public_section(read_text(transport_h)))]
    report("S4b ReplicaServer 公有声明 = 65 条（兼容 API = 61）",
           len(current) == 65 and len(current) - 4 == 61,
           f"decls={len(current)}, compat={len(current) - 4}")
    differences = [f"base[{i}]={b!r} != current[{i}]={c!r}"
                   for i, (b, c) in enumerate(zip(baseline, current)) if b != c]
    report("S4c 公有声明逐字等于 public_api_61.txt 基线（忽略 [[deprecated]] 属性）",
           len(baseline) == len(current) and not differences,
           (differences[0] if differences else f"{len(baseline)} vs {len(current)}"))

sys.exit(0 if ok else 1)
PY
  local rc=$?
  if [[ "$rc" -eq 0 ]]; then
    pass "S3+S4 disk 25 / 61 API 不变量（逐字节/逐字）"
  else
    fail "S3/S4 disk 25 或 61 API 不变量被破坏（见上面 FAIL 明细）"
  fi
}

# ───────────────────────────── S5 wire 常量 ─────────────────────────────

static_gate_wire() {
  # P1-S2（49b §3.4）：wire 编解码已搬到 wire_codec.cpp；本组断言条件不变，只重指读取路径。
  local transport="src/replication/wire_codec.cpp"
  local version="src/include/replication/version.h"
  local baseline="artifacts/ci/p5_s1_baseline/wire_constants.txt"
  local ok=1
  [[ -f "$ROOT/$baseline" ]] || { ok=0; fail "S5a wire 基线缺失: $baseline"; }
  grep -qF 'constexpr uint32_t kMagic = 0x314C5242;' "$ROOT/$transport" ||
    { ok=0; fail "S5b wire_codec.cpp 的 kMagic 不等于 0x314C5242"; }
  grep -qF 'constexpr uint8_t kProtocolVersion = 3;' "$ROOT/$transport" ||
    { ok=0; fail "S5c wire_codec.cpp 的 wire kProtocolVersion 不等于 3"; }
  grep -qF 'frame.PutU32(kMagic);' "$ROOT/$transport" ||
    { ok=0; fail "S5d 帧头没有写 kMagic"; }
  grep -qF 'frame.PutU8(kProtocolVersion);' "$ROOT/$transport" ||
    { ok=0; fail "S5e 帧头没有写 kProtocolVersion"; }
  grep -qF 'if (magic != kMagic || version != kProtocolVersion) {' "$ROOT/$transport" ||
    { ok=0; fail "S5f 帧头 magic/version 校验缺失或被改写"; }
  # 帧头只能在一处写：多写一处就会产生第二条 wire 编码路径。
  local magic_writes
  magic_writes=$(grep -RcF 'frame.PutU32(kMagic);' "$ROOT/src/replication"/*.cpp 2>/dev/null | awk -F: '{s+=$2} END{print s+0}')
  [[ "${magic_writes:-0}" -eq 1 ]] || { ok=0; fail "S5g 帧头 kMagic 写入点应恰好 1 处（实际 ${magic_writes:-0}）"; }
  # 写入顺序：magic 先于 version（帧头字节布局不变）。
  local magic_line version_line
  magic_line=$(grep -nF 'frame.PutU32(kMagic);' "$ROOT/$transport" | head -1 | cut -d: -f1)
  version_line=$(grep -nF 'frame.PutU8(kProtocolVersion);' "$ROOT/$transport" | head -1 | cut -d: -f1)
  [[ -n "$magic_line" && -n "$version_line" && "$magic_line" -lt "$version_line" ]] ||
    { ok=0; fail "S5h 帧头顺序不是 magic→version（$magic_line vs $version_line）"; }
  grep -qF 'kReplicationVersion = "0.4.0";' "$ROOT/$version" ||
    { ok=0; fail "S5i version.h 的 kReplicationVersion 不等于 0.4.0"; }
  grep -qF 'inline constexpr int kProtocolVersion = 4;' "$ROOT/$version" ||
    { ok=0; fail "S5j version.h 的快照/语义协议 kProtocolVersion 不等于 4"; }
  [[ "$ok" == "1" ]] && pass "S5 wire 常量不变（kMagic/kProtocolVersion=3/帧头单处+顺序/版本 0.4.0+4）"
}

# ───────────────────────────── S6 /readyz 统一 ─────────────────────────────

static_gate_readyz() {
  local ok=1
  local readiness="src/include/replication/readiness.h"
  local app_readiness="src/include/bustub_replica/replica_readiness.h"
  local builder="src/bustub_replica/replica_builder.cpp"
  local replicationd="tools/replicationd/replicationd.cpp"
  local app_test="test/replica/replica_app_test.cpp"

  for field in "bool process_alive" "bool fenced" "bool raft_started" "bool has_leader"; do
    grep -qF "$field" "$ROOT/$readiness" || { ok=0; fail "S6a readiness 输入缺少 '$field'"; }
  done
  grep -qF "auto EvaluateReadiness(const ReadinessInputs &inputs) -> Readiness;" "$ROOT/$readiness" ||
    { ok=0; fail "S6b 缺少唯一判定函数 EvaluateReadiness"; }
  grep -qF "EvaluateReadiness(ReplicaApp &app" "$ROOT/$app_readiness" ||
    { ok=0; fail "S6c ReplicaApp 级 EvaluateReadiness 适配缺失"; }
  # 两个入口必须调用同一个路由安装函数（不允许各自手写 /readyz 判定）。
  grep -qF "InstallReadinessRoute" "$ROOT/$builder" ||
    { ok=0; fail "S6d ReplicaBuilder 未调用统一 InstallReadinessRoute"; }
  grep -qF "InstallReadinessRoute" "$ROOT/$replicationd" ||
    { ok=0; fail "S6e tools/replicationd 未调用统一 InstallReadinessRoute"; }
  if grep -qF 'Route("/readyz"' "$ROOT/$builder" || grep -qF 'Route("/readyz"' "$ROOT/$replicationd"; then
    ok=0
    fail "S6f 入口里仍有手写 /readyz 路由（必须走 InstallReadinessRoute）"
  fi
  # 修复前的两种不一致判定：Builder 只看 Fenced()，replicationd 只看 LeaderId()>=0。
  if grep -qE 'sql_state_machine_ptr->Fenced\(\)' "$ROOT/$builder" &&
    grep -qE '"/readyz"' "$ROOT/$builder"; then
    ok=0
    fail "S6g Builder 仍手写 Fenced() 判定"
  fi
  if grep -qF 'server->LeaderId() >= 0' "$ROOT/$replicationd"; then
    ok=0
    fail "S6h replicationd 仍手写 LeaderId() >= 0 判定"
  fi
  # 测试覆盖：正常 / FENCE / 未选主（+ Raft 未启动矩阵）。
  grep -qF "ReadyzProductionRouteReportsReadyFencedNoLeaderAndNotStarted" "$ROOT/$app_test" ||
    { ok=0; fail "S6i replica_app_test 缺少正常/FENCE/未选主 readyz 用例"; }
  grep -qF "ReadinessMatrixCoversAllFourConditions" "$ROOT/$app_test" ||
    { ok=0; fail "S6j replica_app_test 缺少 readyz 四条件矩阵用例"; }
  [[ "$ok" == "1" ]] && pass "S6 /readyz 统一（同一判定/两入口接线/旧判定已删/三种状态有测试）"
}

# ───────────────────────────── S7 CI 接线 ─────────────────────────────

static_gate_ci() {
  local ci="$ROOT/scripts/linux/ci.sh"
  local ok=1 target
  for target in recovery_e2e_test replica_app_test startup_test crash_points_test metrics_test \
    install_atomicity_test recovery_determinism_test wal_log_test; do
    if ! grep -qE "(^|[ (])${target}([ )]|$)" "$ci"; then
      ok=0
      fail "S7a ci.sh TARGETS 缺少 ${target}"
    fi
  done
  grep -qF "verify_dir1.sh" "$ci" || { ok=0; fail "S7b ci.sh 未接入 verify_dir1.sh"; }
  grep -qF "dir1 static gate" "$ci" || { ok=0; fail "S7c ci.sh 缺少 dir1 static gate 阶段记录"; }
  grep -qF 'step "crash matrix gate"' "$ci" || { ok=0; fail "S7d ci.sh 缺少崩溃矩阵门禁阶段"; }
  grep -qF 'verify_phase6.sh" --static-only' "$ci" || grep -qF "verify_phase6.sh --static-only" "$ci" ||
    { ok=0; fail "S7e ci.sh 缺少 P6 静态门禁阶段"; }
  grep -qF "BUSTUB_PITR_BIN" "$ci" || { ok=0; fail "S7f ci.sh 未给 recovery_e2e_test 提供 bustub-pitr（BUSTUB_PITR_BIN）"; }
  grep -qF -- "--target bustub-pitr" "$ci" || { ok=0; fail "S7g ci.sh 单测阶段前未构建 bustub-pitr"; }
  [[ "$ok" == "1" ]] && pass "S7 CI 接线（recovery_e2e + readyz 测试 + dir1 门禁 + 崩溃矩阵 + P6 + PITR CLI）"
}

echo "== dir1 static gate（P0 文件 / 28 崩溃点 / 61 API / disk 25 / wire / readyz / CI） =="
static_gate_p0_files
static_gate_crash_points
static_gate_invariants
static_gate_wire
static_gate_readyz
static_gate_ci

printf '\n[dir1] checks: PASS=%d FAIL=%d\n' "$PASSED" "$FAILED"
if [[ "$FAILED" -ne 0 ]]; then
  echo "[dir1] RESULT: FAIL"
  exit 1
fi
echo "[dir1] RESULT: PASS"
