#!/usr/bin/env bash
# =============================================================================
# scripts/demo/showcase_full.sh — 全功能模拟（一条命令跑两套）
#
#   第一套：showcase_system.sh（5 幕）
#     启动 / SQL 写 / kill follower+leader / 快照+file://归档+PITR / 指标+FENCE
#   第二套：sql_raft_checks.sh（3 幕）
#     事务 BEGIN/COMMIT/ABORT / read-your-writes / follower read /
#     三节点 apply lag / 故障切换 / 无残留
#
# 两套都只启动真实二进制（bustub-replica / bustub-sql-client / raftctl / bustub-pitr）。
# 用法:
#   bash scripts/demo/showcase_full.sh --ci
#   bash scripts/demo/showcase_full.sh --ci --out artifacts/demo_full/run1
#   bash scripts/demo/showcase_full.sh --keep --base-port 27300
# =============================================================================
set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
OUT_DIR=""
CI=0
KEEP=0
BASE_PORT=0
DEADLINE=300
PACE=0.2
TIMEOUT=15

usage() {
  cat <<'EOF'
用法: bash scripts/demo/showcase_full.sh [选项]

一条命令跑两套真实集成检查：
  1) showcase_system.sh：启动/SQL写/故障切换/快照+PITR/指标+FENCE（5 幕）
  2) sql_raft_checks.sh：事务/ABORT/read-your-writes/follower读/apply lag/故障切换（3 幕）

选项:
  --ci                 无颜色；stdout 只输出一行汇总 JSON
  --keep               成功也保留现场
  --base-port <P>      固定端口（两套依次复用）
  --out <dir>          输出目录（默认 artifacts/demo_full/<时间戳>）
  --deadline <秒>      每套总时长上限（默认 300）
  --pace <秒>          每幕停顿（默认 0.2；--ci 强制 0）
  --timeout <秒>       单步等待超时（默认 15）
  -h, --help
EOF
}

parse_args() {
  while [[ $# -gt 0 ]]; do
    case "$1" in
      --ci) CI=1; PACE=0; shift ;;
      --keep) KEEP=1; shift ;;
      --base-port) BASE_PORT="${2:-}"; shift 2 ;;
      --base-port=*) BASE_PORT="${1#*=}"; shift ;;
      --out) OUT_DIR="${2:-}"; shift 2 ;;
      --out=*) OUT_DIR="${1#*=}"; shift ;;
      --deadline) DEADLINE="${2:-}"; shift 2 ;;
      --deadline=*) DEADLINE="${1#*=}"; shift ;;
      --pace) PACE="${2:-}"; shift 2 ;;
      --pace=*) PACE="${1#*=}"; shift ;;
      --timeout) TIMEOUT="${2:-}"; shift 2 ;;
      --timeout=*) TIMEOUT="${1#*=}"; shift ;;
      -h | --help) usage; exit 0 ;;
      *) echo "showcase_full: 未知参数: $1" >&2; usage >&2; exit 2 ;;
    esac
  done
  if [[ -z "$OUT_DIR" ]]; then
    OUT_DIR="$ROOT/artifacts/demo_full/$(date +%Y%m%d-%H%M%S)"
  elif [[ "$OUT_DIR" != /* ]]; then
    OUT_DIR="$ROOT/$OUT_DIR"
  fi
  mkdir -p "$OUT_DIR"
  return 0
}

run_one() { # <name> <script> <out-subdir> <json-file> <log-file>
  local name="$1" script="$2" sub="$3" json="$4" log="$5"
  local args=(--ci --out "$OUT_DIR/$sub")
  [[ "$KEEP" -eq 1 ]] && args+=(--keep)
  [[ "$BASE_PORT" -gt 0 ]] && args+=(--base-port "$BASE_PORT")
  args+=(--deadline "$DEADLINE" --pace "$PACE" --timeout "$TIMEOUT")
  bash "$SCRIPT_DIR/$script" "${args[@]}" >"$json" 2>"$log"
  local rc=$?
  echo "$rc"
}

main() {
  parse_args "$@"
  local base_rc sql_rc base_json="$OUT_DIR/base.json" sql_json="$OUT_DIR/sql.json"
  base_rc="$(run_one base showcase_system.sh base "$base_json" "$OUT_DIR/base.log")"
  sql_rc="$(run_one sql sql_raft_checks.sh sql "$sql_json" "$OUT_DIR/sql.log")"

  python3 - "$OUT_DIR" "$base_rc" "$sql_rc" "$CI" <<'PY'
import json, os, sys

out_dir, base_rc, sql_rc, ci = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), sys.argv[4] == "1"

def load(path):
    try:
        with open(path, encoding="utf-8") as fh:
            return json.load(fh)
    except Exception:
        return None

base = load(os.path.join(out_dir, "base.json"))
sql = load(os.path.join(out_dir, "sql.json"))
ok = base_rc == 0 and sql_rc == 0 and base is not None and sql is not None
summary = {
    "schema": "bustub-demo/full/1",
    "result": "PASS" if ok else "FAIL",
    "base": {
        "rc": base_rc,
        "result": base.get("result") if base else None,
        "assertions": f"{base.get('assertions_passed')}/{base.get('assertions_total')}" if base else None,
        "json": os.path.join(out_dir, "base.json"),
    },
    "sql": {
        "rc": sql_rc,
        "result": sql.get("result") if sql else None,
        "assertions": f"{sql.get('assertions_passed')}/{sql.get('assertions_total')}" if sql else None,
        "json": os.path.join(out_dir, "sql.json"),
    },
    "out_dir": out_dir,
}
with open(os.path.join(out_dir, "summary.json"), "w", encoding="utf-8") as fh:
    json.dump(summary, fh, ensure_ascii=False, indent=2)
    fh.write("\n")

lines = [
    "# 全功能模拟汇总",
    "",
    f"- 总结果: **{summary['result']}**",
    f"- 第一套（5 幕）: {summary['base']['result']}，断言 {summary['base']['assertions']}，rc={base_rc}",
    f"- 第二套（SQL/Raft 专项）: {summary['sql']['result']}，断言 {summary['sql']['assertions']}，rc={sql_rc}",
    f"- 输出目录: `{out_dir}`",
]
with open(os.path.join(out_dir, "SUMMARY.md"), "w", encoding="utf-8") as fh:
    fh.write("\n".join(lines) + "\n")

if ci:
    print(json.dumps(summary, ensure_ascii=False))
else:
    print("\n".join(lines))
sys.exit(0 if ok else 1)
PY
  local rc=$?
  return "$rc"
}

if [[ "${BASH_SOURCE[0]}" == "$0" ]]; then
  main "$@"
  exit $?
fi
