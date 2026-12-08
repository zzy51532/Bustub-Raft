#!/usr/bin/env bash
#
# Phase 6 S6 验收（POSIX）：静态门禁 + 新单测 + PITR 本地 e2e。
#
# 静态门禁（--static-only 只跑这些；不构建、不启动进程）：
#   1) Phase 6 文件存在：ObjectStore / LocalObjectStore / SnapshotArchiver / WalArchive /
#      ReplicaArchiveService / 可选 S3 Adapter / PITR 脚本与 4 个新测试文件；
#   2) 不变量 disk 25：WAL / SnapshotStore / SnapshotFile / HardState / SqlCommand / SQP5
#      共 25 个文件 sha256 逐字节等于 artifacts/ci/p5_s1_baseline/disk_format.sha256；
#   3) 不变量 61 API：ReplicaServer 公有声明 65 条（兼容 API 61 条）逐字等于
#      artifacts/ci/t16_s6/public_api_61.txt；
#   4) S3 可选适配静态契约：BUSTUB_ENABLE_S3 默认 OFF、MakeS3ObjectStore 明确 unsupported、
#      未引入 AWS/curl/openssl SDK 依赖；
#   5) CI 接线：ci.sh TARGETS 含 4 个新测试，且接入了本脚本静态门禁与 PITR e2e。
#
# 动态验收：
#   6) object_store_test / snapshot_archiver_test / wal_archive_test /
#      replica_archive_service_test 全绿；
#   7) scripts/linux/pitr_test.py 本地 e2e（真实 WLS1 WAL 段 + snap-<N>/ 快照归档；
#      默认夹具 artifacts/backup-verify，缺失时脚本自行生成 3 节点夹具）。
#
# 用法：
#   scripts/linux/verify_phase6.sh [--static-only] [--no-static] [--no-pitr]
#                                  [--build-dir DIR] [--keep]
#   BUILD_DIR=build-linux scripts/linux/verify_phase6.sh
#
# 环境变量：BUILD_DIR（默认 <root>/build-linux）。
# 依赖：bash / python3（静态门禁 + PITR e2e）；test 运行需要 build-linux 已构建。
# 退出码：0 = 全 PASS；1 = 有 FAIL；2 = 参数错误。
#
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT" || exit 1

BUILD_DIR="${BUILD_DIR:-$ROOT/build-linux}"
STATIC=1
ONLY_STATIC=0
RUN_PITR=1
KEEP=0

usage() {
  sed -n '2,32p' "$0" | sed 's/^# \{0,1\}//'
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --static-only) ONLY_STATIC=1; shift ;;
    --no-static) STATIC=0; shift ;;
    --no-pitr) RUN_PITR=0; shift ;;
    --keep) KEEP=1; shift ;;
    --build-dir) BUILD_DIR="${2:-}"; shift 2 ;;
    --build-dir=*) BUILD_DIR="${1#*=}"; shift ;;
    -h | --help) usage; exit 0 ;;
    *) echo "[p6] unknown argument: $1" >&2; usage >&2; exit 2 ;;
  esac
done

FAILED=0
PASSED=0
log() { printf '[p6] %s\n' "$*"; }
pass() { PASSED=$((PASSED + 1)); printf '[p6] PASS  %s\n' "$*"; }
fail() {
  FAILED=$((FAILED + 1))
  printf '[p6] FAIL  %s\n' "$*"
}

WORK="$(mktemp -d "${TMPDIR:-/tmp}/verify-phase6.XXXXXX")"
cleanup() {
  if [[ "$KEEP" == "1" ]]; then
    log "keep work dir: $WORK"
  else
    rm -rf "$WORK"
  fi
}
trap cleanup EXIT

# ───────────────────────────── 静态门禁 ─────────────────────────────

static_files=(
  "src/include/replication/object_store.h"
  "src/replication/object_store.cpp"
  "src/include/replication/local_object_store.h"
  "src/replication/local_object_store.cpp"
  "src/include/replication/snapshot_archiver.h"
  "src/replication/snapshot_archiver.cpp"
  "src/include/replication/wal_archive.h"
  "src/replication/wal_archive.cpp"
  "src/include/replication/s3_object_store.h"
  "src/replication/s3_object_store.cpp"
  "src/include/bustub_replica/replica_archive_service.h"
  "src/bustub_replica/replica_archive_service.cpp"
  "scripts/linux/pitr_restore.sh"
  "scripts/linux/pitr_truncate_wal.py"
  "scripts/linux/pitr_test.py"
  "test/replica/object_store_test.cpp"
  "test/replica/snapshot_archiver_test.cpp"
  "test/replica/wal_archive_test.cpp"
  "test/replica/replica_archive_service_test.cpp"
  "docs/整合/27_Phase6_S6_S3可选适配.md"
)

static_gate_files() {
  local missing=() file
  for file in "${static_files[@]}"; do
    [[ -f "$ROOT/$file" ]] || missing+=("$file")
  done
  if [[ ${#missing[@]} -eq 0 ]]; then
    pass "S1 Phase 6 文件存在（${#static_files[@]} 个）"
  else
    fail "S1 Phase 6 文件缺失: ${missing[*]}"
  fi
}

static_gate_s3_contract() {
  local header="src/include/replication/s3_object_store.h"
  local source="src/replication/s3_object_store.cpp"
  local cmake="src/replication/CMakeLists.txt"
  local ok=1
  grep -q "MakeS3ObjectStore" "$ROOT/$header" || { ok=0; fail "S4a s3_object_store.h 未声明 MakeS3ObjectStore"; }
  grep -q "BUSTUB_ENABLE_S3" "$ROOT/$source" || { ok=0; fail "S4b s3_object_store.cpp 未使用 BUSTUB_ENABLE_S3 编译开关"; }
  grep -q "unsupported" "$ROOT/$source" || { ok=0; fail "S4c s3_object_store.cpp 未显式返回 unsupported"; }
  grep -q "option(BUSTUB_ENABLE_S3" "$ROOT/$cmake" || { ok=0; fail "S4d CMake 缺少 option(BUSTUB_ENABLE_S3)"; }
  grep -qE "option\(BUSTUB_ENABLE_S3 .*OFF\)" "$ROOT/$cmake" || { ok=0; fail "S4e BUSTUB_ENABLE_S3 默认不是 OFF"; }
  # 不引入 SDK 依赖：CMake 里不允许出现 SDK 的 find_package/link 依赖（注释/文案不算）。
  if grep -rqiE "find_package\(\s*(aws|aws-cpp-sdk-s3)|aws-cpp-sdk|target_link_libraries\([^)]*\baws" \
    "$ROOT/$cmake"; then
    ok=0
    fail "S4f src/replication/CMakeLists.txt 引入了 AWS SDK 依赖（本仓不允许）"
  fi
  if grep -q "s3 object store is not available in this build" "$ROOT/$source"; then :; else
    ok=0
    fail "S4g s3_object_store.cpp 缺少默认 unsupported 文案（external SDK 提示）"
  fi
  grep -q "external AWS SDK" "$ROOT/$source" || { ok=0; fail "S4h 缺少 external AWS SDK 明确提示"; }
  [[ "$ok" == "1" ]] && pass "S4 S3 可选适配静态契约（默认 OFF / 明确 unsupported / 无 SDK 依赖）"
}

static_gate_ci() {
  local ci="$ROOT/scripts/linux/ci.sh"
  local ok=1 target
  for target in object_store_test snapshot_archiver_test wal_archive_test replica_archive_service_test; do
    if ! grep -qE "(^|[ (])${target}([ )]|$)" "$ci"; then
      ok=0
      fail "S5a ci.sh TARGETS 缺少 ${target}"
    fi
  done
  grep -q "verify_phase6.sh" "$ci" || { ok=0; fail "S5b ci.sh 未接入 verify_phase6.sh 静态门禁"; }
  grep -q "pitr_test.py" "$ci" || { ok=0; fail "S5c ci.sh 未接入 pitr_test.py PITR e2e"; }
  [[ "$ok" == "1" ]] && pass "S5 CI 接线（4 个新测试 + p6 静态门禁 + PITR e2e）"
}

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
    print(("[p6] PASS  " if passed else "[p6] FAIL  ") + name + (("  [" + detail + "]") if detail else ""))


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


# C. disk 25（Phase 5 冻结的 WAL / SnapshotStore / SnapshotFile / HardState / SqlCommand / SQP5）
disk_sha = root / "artifacts/ci/p5_s1_baseline/disk_format.sha256"
if not disk_sha.is_file():
    report("C1 基线 artifacts/ci/p5_s1_baseline/disk_format.sha256 存在", False)
else:
    disk_map = parse_sha_file(disk_sha)
    bad = [p for p, h in disk_map.items() if not (root / p).is_file() or sha256(root / p) != h]
    report(
        f"C1 disk 25 不变（{len(disk_map)} 个 WAL/Snapshot/HardState/SqlCommand/SQP5 文件 sha256）",
        len(disk_map) == 25 and not bad,
        f"bad={bad[:3]}" if bad else f"files={len(disk_map)}",
    )

# A. 61 API（ReplicaServer 公有声明，逐字等于 Phase 4 冻结基线）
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
            statement = statement[len("public:") :].strip()
        if not statement or statement.startswith("using ") or statement.startswith("enum "):
            continue
        if "(" in statement:
            out.append(statement)
    return out


if not api_base_path.is_file() or not transport_h.is_file():
    report("A1 61 API 基线/源码存在", False)
else:
    baseline = []
    for line in read_text(api_base_path).replace("\r\n", "\n").splitlines():
        match = re.match(r"^\s*(\d+)\.\s+(.*)$", line)
        if match:
            baseline.append(re.sub(r"\s+", " ", match.group(2)).strip())

    # Phase 7 P4a：20 个 legacy setter 被标记 [[deprecated("use ReplicaBuilder/ReplicaApp")]]。
    # `[[deprecated]]` 是属性（attribute），不是函数签名/兼容 API 的一部分；A2 仍强制
    # "65 条公有声明 / 61 条兼容 API" 不变，这里只忽略该属性的文本差异，签名逐字比较不变。
    def strip_deprecated_attribute(declaration):
        return re.sub(r"\[\[deprecated\([^]]*\)\]\]\s*", "", declaration).strip()

    current = [strip_deprecated_attribute(item) for item in declarations(public_section(read_text(transport_h)))]
    report(
        "A2 ReplicaServer 公有声明 = 65 条（兼容 API = 61）",
        len(current) == 65 and len(current) - 4 == 61,
        f"decls={len(current)}, compat={len(current) - 4}",
    )
    differences = [f"base[{i}]={b!r} != current[{i}]={c!r}"
                   for i, (b, c) in enumerate(zip(baseline, current)) if b != c]
    report(
        "A3 公有声明逐字等于 public_api_61.txt 基线（U3：不新增/不删/不改签名；忽略 [[deprecated]] 属性）",
        len(baseline) == len(current) and not differences,
        (differences[0] if differences else f"{len(baseline)} vs {len(current)}"),
    )

sys.exit(0 if ok else 1)
PY
  local rc=$?
  if [[ "$rc" -eq 0 ]]; then
    pass "S2 disk 25 + 61 API 不变量"
  else
    fail "S2 disk 25 / 61 API 不变量"
  fi
}

if [[ "$STATIC" == "1" ]]; then
  echo "== 0. static gate（文件 / disk 25 / 61 API / S3 契约 / CI 接线） =="
  static_gate_files
  static_gate_invariants
  static_gate_s3_contract
  static_gate_ci
  if [[ "$FAILED" -ne 0 ]]; then
    echo "[p6] static RESULT: FAIL"
    exit 1
  fi
  log "static gate PASS"
else
  log "static gate skipped (--no-static)"
fi

if [[ "$ONLY_STATIC" == "1" ]]; then
  echo "[p6] PASS (static only; ${PASSED} checks)"
  exit 0
fi

# ───────────────────────────── 动态验收 ─────────────────────────────

NEW_TESTS=(
  object_store_test
  snapshot_archiver_test
  wal_archive_test
  replica_archive_service_test
)

echo "== 1. preflight =="
if [[ ! -d "$BUILD_DIR/test" ]]; then
  fail "missing build dir: $BUILD_DIR（先构建：cmake --build $BUILD_DIR --target ${NEW_TESTS[*]}）"
  echo "[p6] RESULT: FAIL"
  exit 1
fi

echo "== 2. Phase 6 新单测 =="
for target in "${NEW_TESTS[@]}"; do
  binary="$BUILD_DIR/test/$target"
  if [[ ! -x "$binary" ]]; then
    fail "missing $binary（先构建：cmake --build $BUILD_DIR --target $target）"
    continue
  fi
  if "$binary" --gtest_brief=1 >"$WORK/$target.log" 2>&1; then
    pass "$target"
  else
    fail "$target"
    tail -20 "$WORK/$target.log" | sed 's/^/    /'
  fi
done

echo "== 3. PITR 本地 e2e（真实 WalLog 段 + snap-<N> 快照归档） =="
if [[ "$RUN_PITR" == "1" ]]; then
  if ! command -v python3 >/dev/null 2>&1; then
    fail "python3 not found（PITR e2e 需要；--no-pitr 可跳过）"
  else
    pitr_args=(--build-dir "$BUILD_DIR")
    [[ "$KEEP" == "1" ]] && pitr_args+=(--keep-work)
    if python3 "$ROOT/scripts/linux/pitr_test.py" "${pitr_args[@]}" >"$WORK/pitr_test.log" 2>&1; then
      pass "pitr_test.py 本地 e2e"
      grep -E "^PITR TEST PASSED" "$WORK/pitr_test.log" | tail -1 | sed 's/^/    /'
    else
      fail "pitr_test.py 本地 e2e"
      tail -40 "$WORK/pitr_test.log" | sed 's/^/    /'
    fi
  fi
else
  log "PITR e2e skipped (--no-pitr)"
fi

# ───────────────────────────── 汇总 ─────────────────────────────

printf '\n[p6] checks: PASS=%d FAIL=%d\n' "$PASSED" "$FAILED"
if [[ "$FAILED" -ne 0 ]]; then
  echo "[p6] RESULT: FAIL"
  exit 1
fi
echo "[p6] RESULT: PASS"
