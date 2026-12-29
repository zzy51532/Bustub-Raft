#!/usr/bin/env bash
#
# demo.sh — chaos 快速演示 / 校准。
#
# 1. 反向校准：向 lincheck 喂入已知错误 / 已知不确定的历史记录
#    以便直接检查校验器的退出码与提示信息：
#      * W a 0 10 / R ~ 11 20            -> 已提交写入之后的过期读：退出码 1
#      * W a 0 10 unknown / R ~ 11 20    -> 未知写入可能未生效：退出码 0（跳过该分支）
#      * W a 0 10 unknown / R b 11 20    -> 两个分支下都不可能：退出码 1
# 2. 实际运行：`run_chaos.py --scenario isolate-leader --seed 7`（proxy 后端，
#    默认 ops=100），打印 RTO/lincheck 摘要与报告路径。
#
# Usage:
#   bash scripts/chaos/demo.sh [--out-root DIR] [--build-dir build-linux] [--seed 7] [--skip-run]
#
# 所有产物均写入 --out-root（默认新建 /var/tmp/chaos-demo.XXXXXX）；
# 不会写入仓库的 artifacts/ 目录。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT" || exit 1

OUT_ROOT=""
BUILD_DIR="build-linux"
SEED=7
SKIP_RUN=0

while [ "$#" -gt 0 ]; do
  case "$1" in
    --out-root) [ "$#" -ge 2 ] || { echo "demo: --out-root needs a value" >&2; exit 2; }; OUT_ROOT="$2"; shift 2 ;;
    --out-root=*) OUT_ROOT="${1#*=}"; shift ;;
    --build-dir) [ "$#" -ge 2 ] || { echo "demo: --build-dir needs a value" >&2; exit 2; }; BUILD_DIR="$2"; shift 2 ;;
    --build-dir=*) BUILD_DIR="${1#*=}"; shift ;;
    --seed) [ "$#" -ge 2 ] || { echo "demo: --seed needs a value" >&2; exit 2; }; SEED="$2"; shift 2 ;;
    --seed=*) SEED="${1#*=}"; shift ;;
    --skip-run) SKIP_RUN=1; shift ;;
    -h|--help) sed -n '3,19p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "demo: unknown argument: $1" >&2; exit 2 ;;
  esac
done

if ! [[ "$SEED" =~ ^[0-9]+$ ]]; then
  echo "demo: --seed must be a non-negative integer, got '$SEED'" >&2
  exit 2
fi
if [ -z "$OUT_ROOT" ]; then
  OUT_ROOT="$(mktemp -d /var/tmp/chaos-demo.XXXXXX)" || exit 1
fi
mkdir -p "$OUT_ROOT" || exit 1
OUT_ROOT="$(cd "$OUT_ROOT" && pwd)" || exit 1
WORK_ROOT="${TMPDIR:-/var/tmp}"
[ -d "$WORK_ROOT" ] || WORK_ROOT=/tmp

LINCHECK="$BUILD_DIR/bin/lincheck"
if [ ! -x "$LINCHECK" ]; then
  echo "demo: missing $LINCHECK (build first or pass --build-dir)" >&2
  exit 2
fi

failures=0
echo "=== lincheck negative calibration (checker: $LINCHECK)"
calib() {
  local name="$1" expected_rc="$2" expected_text="$3" content="$4"
  local hist="$OUT_ROOT/lincheck-$name.txt" out rc
  printf '%s\n' "$content" >"$hist"
  out="$("$LINCHECK" --file "$hist" --initial "" 2>&1)"
  rc=$?
  echo "--- $name: exit=$rc (expected $expected_rc)"
  echo "    history: $(printf '%s' "$content" | tr '\n' ';')"
  echo "    output:  $out"
  if [ "$rc" -ne "$expected_rc" ]; then
    echo "demo: calibration '$name' exit code mismatch" >&2
    failures=$((failures + 1))
  fi
  if ! printf '%s' "$out" | grep -q "$expected_text"; then
    echo "demo: calibration '$name' missing expected text '$expected_text'" >&2
    failures=$((failures + 1))
  fi
}
calib "stale-read" 1 "linearizable=0" $'W a 0 10\nR ~ 11 20'
calib "unknown-write-skip" 0 "linearizable=1" $'W a 0 10 unknown\nR ~ 11 20'
calib "unknown-write-violation" 1 "linearizable=0" $'W a 0 10 unknown\nR b 11 20'

if [ "$SKIP_RUN" -eq 1 ]; then
  echo "=== skipped isolate-leader run (--skip-run)"
else
  echo "=== isolate-leader real run (seed=$SEED)"
  run_out="$OUT_ROOT/isolate-leader-s$SEED"
  mkdir -p "$run_out" || exit 1
  python3 "$ROOT/scripts/chaos/run_chaos.py" --scenario isolate-leader --seed "$SEED" \
    --build-dir "$BUILD_DIR" --work-root "$WORK_ROOT" --out "$run_out" >"$run_out/run.log" 2>&1
  rc=$?
  tail -n 6 "$run_out/run.log" | sed 's/^/  /'
  if [ "$rc" -ne 0 ]; then
    echo "demo: isolate-leader run failed (rc=$rc); log=$run_out/run.log" >&2
    failures=$((failures + 1))
  fi
  if [ -f "$run_out/report.json" ]; then
    python3 - "$run_out/report.json" <<'PY' || failures=$((failures + 1))
import json, sys
r = json.load(open(sys.argv[1], encoding="utf-8"))
f = r.get("fault") or {}
print(f"  report: result={r.get('result')} lincheck={(r.get('lincheck') or {}).get('verdict')} "
      f"minority_was_leader={f.get('minority_was_leader')} majority_leader={f.get('majority_leader')} "
      f"rto_ms={f.get('rto_ms')} ops_ok={(r.get('operations') or {}).get('ok')}/"
      f"{(r.get('operations') or {}).get('total')}")
if r.get("result") != "PASS":
    sys.exit(1)
PY
  fi
fi

if [ "$failures" -ne 0 ]; then
  echo "DEMO: FAIL (failures=$failures, out=$OUT_ROOT)"
  exit 1
fi
echo "DEMO: PASS (out=$OUT_ROOT)"
exit 0
