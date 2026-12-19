#!/usr/bin/env bash
# =============================================================================
# scripts/demo/showcase_full.sh — 全功能模拟（一条命令跑三套）
#
#   第一套：showcase_system.sh（5 幕，静态 SQL 基线 P0–P4，默认关闭动态成员）
#     启动 / SQL 写 / kill follower+leader / 快照+file://归档+PITR / 指标+FENCE
#   第二套：sql_raft_checks.sh（3 幕，SQL 事务/Raft 专项）
#     事务 BEGIN/COMMIT/ABORT / read-your-writes / follower read /
#     三节点 apply lag / 故障切换 / 无残留
#   第三套：showcase_membership.sh（6 幕，动态成员 SQL 演示）
#     空盘 learner join + CONFIG 快照/日志尾追平 / promote joint→C_new /
#     kill -9 leader 故障切换 + 盘上重启 / remove 5→3 / replace leader → retired
#
# 三套都只启动真实二进制（bustub-replica / bustub-sql-client / raftctl / bustub-pitr）。
#
# --extended 再追加四套专项验证（不全部是独立进程 e2e）：
#   showcase_btree.sh：B+ 树并发 gtest + 短基准（进程内测试）
#   showcase_crash.sh：28 个既有崩溃注入点 + WAL 崩溃矩阵/冒烟
#   showcase_chaos.sh：非 root 用户态代理级网络混沌（healthy / kill-leader / partition-follower）
#   showcase_membership_boundaries.sh：capability gate / 缺 CONFIG 快照 FENCE / pending 串行 / ID 重用边界
# 用法:
#   bash scripts/demo/showcase_full.sh --ci
#   bash scripts/demo/showcase_full.sh --ci --out artifacts/demo_full/run1
#   bash scripts/demo/showcase_full.sh --keep --base-port 27300
#   bash scripts/demo/showcase_full.sh --no-membership --ci    # 只跑原两套（--legacy 等效）
#   bash scripts/demo/showcase_full.sh --extended --ci --out /var/tmp/demo_full_extended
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
INCLUDE_MEMBERSHIP=1
EXTENDED=0
FULL_START_MS=0

_now_ms() { date +%s%3N; }

usage() {
  cat <<'EOF'
用法: bash scripts/demo/showcase_full.sh [选项]

一条命令依次跑三套真实集成检查：
  1) showcase_system.sh：静态 SQL 基线（5 幕，84 断言；固定 --peers、默认关闭动态成员）
  2) sql_raft_checks.sh：SQL/Raft 专项（3 幕，27 断言；事务/ABORT/follower 读/apply lag/故障切换）
  3) showcase_membership.sh：动态成员 SQL 演示（6 幕；learner join 快照追平 / promote /
     故障切换 / remove 5→3 / replace leader + retired）
  4) --extended 追加：
     - showcase_btree.sh：B+ 树并发专项（in-process gtest + benchmark）
     - showcase_crash.sh：崩溃矩阵（28 个既有崩溃点 + WAL 矩阵/冒烟）
     - showcase_chaos.sh：网络混沌（非 root 用户态代理：healthy/kill-leader/partition-follower）
     - showcase_membership_boundaries.sh：动态成员边界（能力门禁/快照 FENCE/pending/ID 边界）

选项:
  --ci                 无颜色；stdout 只输出一行汇总 JSON（schema=bustub-demo/full/2）
  --keep               成功也保留现场
  --base-port <P>      固定端口（三套依次复用；成员演示占用 P..P+5 与 P+100..P+105）
  --out <dir>          输出目录（默认 artifacts/demo_full/<时间戳>）
  --deadline <秒>      每套总时长上限（默认 300；分别传给三套）
  --pace <秒>          每幕停顿（默认 0.2；--ci 强制 0）
  --timeout <秒>       单步等待超时（默认 15；分别传给三套）
  --no-membership      不跑第三套（只跑原两套，便于兼容；summary 里 membership.skipped=true）
  --legacy             --no-membership 的别名
  --extended           在三套之外追加四套专项验证（B+ 树并发 / 崩溃矩阵 / 网络混沌 / 成员边界）
  -h, --help

产物（--out 目录）:
  base.json / base.log / base/{demo.json,summary.md}
  sql.json / sql.log / sql/{demo.json,summary.md}
  membership.json / membership.log / membership/{demo.json,summary.md}   （未跳过时）
  --extended 追加：btree.json / crash.json / chaos.json / membership_boundaries.json 及对应 .log/子目录
  summary.json（schema=bustub-demo/full/3；未加 --extended 时为 full/2）/ SUMMARY.md
EOF
}

parse_args() {
  while [[ $# -gt 0 ]]; do
    case "$1" in
      --ci) CI=1; PACE=0; shift ;;
      --keep) KEEP=1; shift ;;
      --no-membership | --legacy) INCLUDE_MEMBERSHIP=0; shift ;;
      --extended | --all) EXTENDED=1; shift ;;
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

run_one() { # <script> <out-subdir> <json-file> <log-file>：stdout 仅回显 rc
  local script="$1" sub="$2" json="$3" log="$4"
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
  FULL_START_MS=$(_now_ms)
  local base_json="$OUT_DIR/base.json" sql_json="$OUT_DIR/sql.json" mem_json="$OUT_DIR/membership.json"
  local base_log="$OUT_DIR/base.log" sql_log="$OUT_DIR/sql.log" mem_log="$OUT_DIR/membership.log"
  local base_rc sql_rc mem_rc=0 dur_ms
  local btree_rc=0 crash_rc=0 chaos_rc=0 mb_rc=0
  base_rc="$(run_one showcase_system.sh base "$base_json" "$base_log")"
  sql_rc="$(run_one sql_raft_checks.sh sql "$sql_json" "$sql_log")"
  rm -f "$mem_json" "$mem_log"
  if [[ "$INCLUDE_MEMBERSHIP" -eq 1 ]]; then
    mem_rc="$(run_one showcase_membership.sh membership "$mem_json" "$mem_log")"
  fi
  if [[ "$EXTENDED" -eq 1 ]]; then
    rm -f "$OUT_DIR/btree.json" "$OUT_DIR/btree.log" "$OUT_DIR/crash.json" "$OUT_DIR/crash.log" \
          "$OUT_DIR/chaos.json" "$OUT_DIR/chaos.log" "$OUT_DIR/membership_boundaries.json" "$OUT_DIR/membership_boundaries.log"
    btree_rc="$(run_one showcase_btree.sh btree "$OUT_DIR/btree.json" "$OUT_DIR/btree.log")"
    crash_rc="$(run_one showcase_crash.sh crash "$OUT_DIR/crash.json" "$OUT_DIR/crash.log")"
    chaos_rc="$(run_one showcase_chaos.sh chaos "$OUT_DIR/chaos.json" "$OUT_DIR/chaos.log")"
    mb_rc="$(run_one showcase_membership_boundaries.sh membership_boundaries "$OUT_DIR/membership_boundaries.json" "$OUT_DIR/membership_boundaries.log")"
  fi
  dur_ms=$(( $(_now_ms) - FULL_START_MS ))

  python3 - "$OUT_DIR" "$base_rc" "$sql_rc" "$mem_rc" "$CI" "$INCLUDE_MEMBERSHIP" "$dur_ms" "$EXTENDED" "$btree_rc" "$crash_rc" "$chaos_rc" "$mb_rc" <<'PY'
import json
import os
import sys

out_dir = sys.argv[1]
base_rc, sql_rc, mem_rc = int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4])
ci = sys.argv[5] == "1"
include_mem = sys.argv[6] == "1"
dur_ms = int(sys.argv[7])
extended = sys.argv[8] == "1"
btree_rc, crash_rc, chaos_rc, mb_rc = (int(sys.argv[9]), int(sys.argv[10]), int(sys.argv[11]), int(sys.argv[12]))


def load(name):
    try:
        with open(os.path.join(out_dir, name), encoding="utf-8") as fh:
            return json.load(fh)
    except Exception:
        return None


def entry(name, rc, skipped=False):
    path = os.path.join(out_dir, name + ".json")
    doc = None if skipped else load(name + ".json")
    ok = True if skipped else (rc == 0 and doc is not None and doc.get("result") == "PASS")
    passed = doc.get("assertions_passed") if isinstance(doc, dict) else None
    total = doc.get("assertions_total") if isinstance(doc, dict) else None
    passed = passed if isinstance(passed, int) else None
    total = total if isinstance(total, int) else None
    result = "SKIPPED" if skipped else (doc.get("result") if isinstance(doc, dict) else ("MISSING" if rc == 0 else "FAIL"))
    return {
        "skipped": skipped,
        "ok": ok,
        "rc": rc,
        "result": result,
        "assertions": f"{passed}/{total}" if passed is not None and total is not None else None,
        "assertions_passed": passed,
        "assertions_total": total,
        "schema": doc.get("schema") if isinstance(doc, dict) else None,
        "duration_ms": doc.get("duration_ms") if isinstance(doc, dict) else None,
        "json": None if skipped else path,
        "log": None if skipped else os.path.join(out_dir, name + ".log"),
    }


base = entry("base", base_rc)
sql = entry("sql", sql_rc)
membership = entry("membership", mem_rc, skipped=not include_mem)
btree = crash = chaos = membership_boundaries = None
if extended:
    btree = entry("btree", btree_rc)
    crash = entry("crash", crash_rc)
    chaos = entry("chaos", chaos_rc)
    membership_boundaries = entry("membership_boundaries", mb_rc)
extras = [btree, crash, chaos, membership_boundaries] if extended else []
all_suites = [base, sql, membership] + extras
ran = [s for s in all_suites if not s["skipped"]]
ok = all(s["ok"] for s in all_suites)
total_passed = sum(s["assertions_passed"] or 0 for s in ran)
total_all = sum(s["assertions_total"] or 0 for s in ran)
summary = {
    "schema": "bustub-demo/full/3" if extended else "bustub-demo/full/2",
    "result": "PASS" if ok else "FAIL",
    "base": base,
    "sql": sql,
    "membership": membership,
    **({"btree": btree, "crash": crash, "chaos": chaos, "membership_boundaries": membership_boundaries} if extended else {}),
    "totals": {
        "suites": len(ran),
        "suites_skipped": len(all_suites) - len(ran),
        "suites_passed": sum(1 for s in ran if s["ok"]),
        "assertions": f"{total_passed}/{total_all}",
        "assertions_passed": total_passed,
        "assertions_total": total_all,
    },
    "duration_ms": dur_ms,
    "out_dir": out_dir,
}
with open(os.path.join(out_dir, "summary.json"), "w", encoding="utf-8") as fh:
    json.dump(summary, fh, ensure_ascii=False, indent=2)
    fh.write("\n")

lines = [
    ("# 全功能模拟汇总（三套 + 扩展四套）" if extended else ("# 全功能模拟汇总（三套）" if include_mem else "# 全功能模拟汇总（原两套；未包含动态成员）")),
    "",
    f"- 总结果: **{summary['result']}**",
    f"- 第一套（静态 SQL 基线，5 幕）: {base['result']}，断言 {base['assertions']}，rc={base_rc}",
    f"- 第二套（SQL/Raft 专项，3 幕）: {sql['result']}，断言 {sql['assertions']}，rc={sql_rc}",
]
if include_mem:
    lines.append(f"- 第三套（动态成员 SQL 演示，6 幕）: {membership['result']}，断言 {membership['assertions']}，rc={mem_rc}")
else:
    lines.append("- 第三套（动态成员 SQL 演示，6 幕）: SKIPPED（--no-membership/--legacy）")
if extended:
    lines.append(f"- 扩展：B+ 树并发专项（in-process gtest + benchmark）: {btree['result']}，断言 {btree['assertions']}，rc={btree_rc}")
    lines.append(f"- 扩展：崩溃矩阵（28 个既有崩溃点 + WAL 矩阵/冒烟）: {crash['result']}，断言 {crash['assertions']}，rc={crash_rc}")
    lines.append(f"- 扩展：网络混沌（非 root 代理：healthy/kill-leader/partition-follower）: {chaos['result']}，断言 {chaos['assertions']}，rc={chaos_rc}")
    lines.append(f"- 扩展：动态成员边界（gtest 边界 + ID 复用真实进程负例）: {membership_boundaries['result']}，断言 {membership_boundaries['assertions']}，rc={mb_rc}")
lines.append(f"- 实际运行套数: {summary['totals']['suites']}；合计断言: {summary['totals']['assertions']}")
lines.append(f"- 总耗时: {dur_ms / 1000.0:.2f} s")
lines.append(f"- 输出目录: `{out_dir}`")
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
