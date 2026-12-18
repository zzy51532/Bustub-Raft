#!/usr/bin/env bash
#
# M5: run the real-process membership-reconfig chaos scenario over one or more seeds.
#
# Usage:
#   bash scripts/chaos/verify_membership_reconfig.sh [--seeds 7,11,23] \
#       [--build-dir build-linux] [--work-root /var/tmp] [--out DIR] \
#       [--ops 900] [--op-delay-ms 150] [--keep-work]
#
# Each seed runs `scripts/chaos/run_chaos.py --scenario membership-reconfig` in its
# own output directory (<out>/membership-reconfig-s<seed>/{report.md,report.json,
# history.jsonl,logs/}).  No retries are attempted: a seed either passes all checks
# or fails.  Exit codes: 0 all PASS, 1 any FAIL/ERROR, 2 usage error.
#
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT" || exit 1

SEEDS="7,11,23"
BUILD_DIR="build-linux"
WORK_ROOT="/var/tmp"
OUT_ROOT=""
OPS="900"
OP_DELAY_MS="150"
KEEP_WORK=0

usage() {
  sed -n '3,15p' "$0" | sed 's/^# \{0,1\}//'
}

while [ "$#" -gt 0 ]; do
  case "$1" in
    --seeds) [ "$#" -ge 2 ] || { echo "verify_membership_reconfig: --seeds needs a value" >&2; exit 2; }; SEEDS="$2"; shift 2 ;;
    --seeds=*) SEEDS="${1#*=}"; shift ;;
    --build-dir) [ "$#" -ge 2 ] || { echo "verify_membership_reconfig: --build-dir needs a value" >&2; exit 2; }; BUILD_DIR="$2"; shift 2 ;;
    --build-dir=*) BUILD_DIR="${1#*=}"; shift ;;
    --work-root) [ "$#" -ge 2 ] || { echo "verify_membership_reconfig: --work-root needs a value" >&2; exit 2; }; WORK_ROOT="$2"; shift 2 ;;
    --work-root=*) WORK_ROOT="${1#*=}"; shift ;;
    --out) [ "$#" -ge 2 ] || { echo "verify_membership_reconfig: --out needs a value" >&2; exit 2; }; OUT_ROOT="$2"; shift 2 ;;
    --out=*) OUT_ROOT="${1#*=}"; shift ;;
    --ops) [ "$#" -ge 2 ] || { echo "verify_membership_reconfig: --ops needs a value" >&2; exit 2; }; OPS="$2"; shift 2 ;;
    --ops=*) OPS="${1#*=}"; shift ;;
    --op-delay-ms) [ "$#" -ge 2 ] || { echo "verify_membership_reconfig: --op-delay-ms needs a value" >&2; exit 2; }; OP_DELAY_MS="$2"; shift 2 ;;
    --op-delay-ms=*) OP_DELAY_MS="${1#*=}"; shift ;;
    --keep-work) KEEP_WORK=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "verify_membership_reconfig: unknown argument: $1" >&2; usage >&2; exit 2 ;;
  esac
done

if [ ! -d "$WORK_ROOT" ]; then
  echo "verify_membership_reconfig: --work-root is not a directory: $WORK_ROOT" >&2
  exit 2
fi
if [ -z "$OUT_ROOT" ]; then
  OUT_ROOT="$(mktemp -d /var/tmp/membership-reconfig-verify.XXXXXX)" || exit 1
fi
mkdir -p "$OUT_ROOT" || exit 1
OUT_ROOT="$(cd "$OUT_ROOT" && pwd)" || exit 1

IFS=',' read -r -a seed_list <<<"$SEEDS"
if [ "${#seed_list[@]}" -eq 0 ] || { [ "${#seed_list[@]}" -eq 1 ] && [ -z "${seed_list[0]}" ]; }; then
  echo "verify_membership_reconfig: --seeds must not be empty" >&2
  exit 2
fi
for seed in "${seed_list[@]}"; do
  if ! [[ "$seed" =~ ^[0-9]+$ ]]; then
    echo "verify_membership_reconfig: --seeds must be comma-separated non-negative integers, got '$seed'" >&2
    exit 2
  fi
done

echo "verify_membership_reconfig: seeds=$SEEDS build_dir=$BUILD_DIR work_root=$WORK_ROOT out=$OUT_ROOT"
echo "verify_membership_reconfig: scenario=membership-reconfig ops=$OPS op_delay_ms=$OP_DELAY_MS"

failures=0
runs=0
declare -a rows=()
for seed in "${seed_list[@]}"; do
  runs=$((runs + 1))
  run_out="$OUT_ROOT/membership-reconfig-s$seed"
  mkdir -p "$run_out" || exit 1
  run_log="$run_out/run.log"
  cmd=(python3 "$ROOT/scripts/chaos/run_chaos.py" --scenario membership-reconfig --seed "$seed"
       --backend kv --network proxy --build-dir "$BUILD_DIR" --work-root "$WORK_ROOT" --out "$run_out"
       --ops "$OPS" --op-delay-ms "$OP_DELAY_MS")
  [ "$KEEP_WORK" -eq 1 ] && cmd+=(--keep-work)
  started=$(date +%s%N)
  "${cmd[@]}" >"$run_log" 2>&1
  rc=$?
  ended=$(date +%s%N)
  elapsed_ms=$(( (ended - started) / 1000000 ))
  verdict="UNKNOWN"
  if grep -q '^RESULT: PASS' "$run_log" && [ "$rc" -eq 0 ]; then
    verdict="PASS"
  elif grep -q '^RESULT: FAIL' "$run_log" && [ "$rc" -eq 1 ]; then
    verdict="FAIL"
  else
    verdict="ERROR(rc=$rc)"
  fi
  rows+=("$(printf 'membership-reconfig seed=%-3s %-12s %8s ms  report=%s' "$seed" "$verdict" "$elapsed_ms" "$run_out/report.md")")
  echo "verify_membership_reconfig: seed=$seed => $verdict (${elapsed_ms} ms, rc=$rc)"
  if [ "$verdict" != "PASS" ]; then
    failures=$((failures + 1))
    echo "  ---- last 30 lines of $run_log ----"
    tail -n 30 "$run_log" | sed 's/^/  /'
    echo "  ---- end of log tail ----"
  fi
done

printf '\n===== membership-reconfig summary =====\n'
for row in "${rows[@]}"; do
  printf '%s\n' "$row"
done
printf 'runs=%d passed=%d failed=%d\n' "$runs" "$((runs - failures))" "$failures"
if [ "$failures" -ne 0 ]; then
  printf 'RESULT: FAIL\n'
  exit 1
fi
printf 'RESULT: PASS\n'
exit 0
