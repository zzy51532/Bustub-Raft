#!/usr/bin/env bash
#
# verify_chaos.sh — run chaos scenarios over one or more seeds.
#
# Usage:
#   bash scripts/linux/verify_chaos.sh \
#       [--scenarios healthy,kill-follower,kill-leader,partition-follower,isolate-leader,split-brain-1-vs-2,delay-jitter,loss-reorder-dup,dedup] \
#       [--seeds 1,2,3] [--build-dir build-linux] [--out DIR] [--work-root DIR] \
#       [--backend kv|sql] [--network proxy|netns] [--ops N] [--keep-work] [--fail-fast]
#
# Each (scenario, seed) runs scripts/chaos/run_chaos.py once -- no retries -- with
# its own output dir <out>/<scenario>-s<seed> (report.md, report.json, history.*,
# logs/ and run.log). The script prints a per-run summary table and exits:
#   0  all runs PASS
#   1  at least one run FAIL/ERROR
#   3  no failures but at least one run SKIP (environment unsupported, e.g. no
#      root for --network netns) -- SKIP is never counted as PASS
#   2  usage/argument errors
#
# Backends / networks:
#   --backend kv (default)   three replicationd (KV state machine) processes
#   --backend sql            three bustub-replica (SQL) processes; proxy network only
#   --network proxy (default) per-directed-link net_proxy.py TCP fault proxies
#   --network netns          kernel network namespaces + tc netem (root required; KV only)
#
# Scenario sets:
#   kv/proxy  (default): the seven baseline scenarios
#   kv/proxy optional: membership-reconfig (defaults --ops 900 --op-delay-ms 150;
#                        not part of the default seven-scenario matrix)
#   kv/netns  (default): healthy,delay-jitter,loss-reorder-dup,isolate-leader
#                        (+ kill-leader,kill-follower,partition-follower,split-brain-1-vs-2 allowed)
#   sql/proxy (default): healthy,kill-leader,isolate-leader,dedup (+ kill-follower,delay-jitter allowed)
#
# Nothing is written under the repository artifacts/ directory; the default --out
# is a fresh directory under /var/tmp.
#
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT" || exit 1

KV_PROXY_SCENARIOS="healthy,kill-follower,kill-leader,partition-follower,isolate-leader,split-brain-1-vs-2,delay-jitter"
KV_PROXY_OPTIONAL_SCENARIOS="membership-reconfig"
NETNS_SCENARIOS="healthy,kill-follower,kill-leader,partition-follower,isolate-leader,split-brain-1-vs-2,delay-jitter,loss-reorder-dup"
SQL_SCENARIOS="healthy,kill-leader,kill-follower,isolate-leader,delay-jitter,dedup"
ALL_SCENARIOS="healthy,kill-follower,kill-leader,partition-follower,isolate-leader,split-brain-1-vs-2,delay-jitter,loss-reorder-dup,dedup"
SCENARIOS=""
SEEDS="1"
BUILD_DIR="build-linux"
OUT_ROOT=""
WORK_ROOT="/var/tmp"
BACKEND="kv"
NETWORK="proxy"
OPS=""
KEEP_WORK=0
FAIL_FAST=0

usage() {
  sed -n '3,30p' "$0" | sed 's/^# \{0,1\}//'
}

while [ "$#" -gt 0 ]; do
  case "$1" in
    --scenarios) [ "$#" -ge 2 ] || { echo "verify_chaos: --scenarios needs a value" >&2; exit 2; }; SCENARIOS="$2"; shift 2 ;;
    --scenarios=*) SCENARIOS="${1#*=}"; shift ;;
    --seeds) [ "$#" -ge 2 ] || { echo "verify_chaos: --seeds needs a value" >&2; exit 2; }; SEEDS="$2"; shift 2 ;;
    --seeds=*) SEEDS="${1#*=}"; shift ;;
    --build-dir) [ "$#" -ge 2 ] || { echo "verify_chaos: --build-dir needs a value" >&2; exit 2; }; BUILD_DIR="$2"; shift 2 ;;
    --build-dir=*) BUILD_DIR="${1#*=}"; shift ;;
    --out) [ "$#" -ge 2 ] || { echo "verify_chaos: --out needs a value" >&2; exit 2; }; OUT_ROOT="$2"; shift 2 ;;
    --out=*) OUT_ROOT="${1#*=}"; shift ;;
    --work-root) [ "$#" -ge 2 ] || { echo "verify_chaos: --work-root needs a value" >&2; exit 2; }; WORK_ROOT="$2"; shift 2 ;;
    --work-root=*) WORK_ROOT="${1#*=}"; shift ;;
    --backend) [ "$#" -ge 2 ] || { echo "verify_chaos: --backend needs a value" >&2; exit 2; }; BACKEND="$2"; shift 2 ;;
    --backend=*) BACKEND="${1#*=}"; shift ;;
    --network) [ "$#" -ge 2 ] || { echo "verify_chaos: --network needs a value" >&2; exit 2; }; NETWORK="$2"; shift 2 ;;
    --network=*) NETWORK="${1#*=}"; shift ;;
    --ops) [ "$#" -ge 2 ] || { echo "verify_chaos: --ops needs a value" >&2; exit 2; }; OPS="$2"; shift 2 ;;
    --ops=*) OPS="${1#*=}"; shift ;;
    --keep-work) KEEP_WORK=1; shift ;;
    --fail-fast) FAIL_FAST=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "verify_chaos: unknown argument: $1" >&2; usage >&2; exit 2 ;;
  esac
done

if [ "$BACKEND" != "kv" ] && [ "$BACKEND" != "sql" ]; then
  echo "verify_chaos: unsupported --backend '$BACKEND' (kv|sql)" >&2
  exit 2
fi
if [ "$NETWORK" != "proxy" ] && [ "$NETWORK" != "netns" ]; then
  echo "verify_chaos: unsupported --network '$NETWORK' (proxy|netns)" >&2
  exit 2
fi
if [ "$BACKEND" = "sql" ] && [ "$NETWORK" = "netns" ]; then
  echo "verify_chaos: --backend sql is supported only with --network proxy (bustub-replica peers dial 127.0.0.1)" >&2
  exit 2
fi
if [ "$BACKEND" = "sql" ]; then
  ALLOWED="$SQL_SCENARIOS"; DEFAULT_SCENARIOS="healthy,kill-leader,isolate-leader,dedup"
elif [ "$NETWORK" = "netns" ]; then
  ALLOWED="$NETNS_SCENARIOS"; DEFAULT_SCENARIOS="healthy,delay-jitter,loss-reorder-dup,isolate-leader"
else
  ALLOWED="$KV_PROXY_SCENARIOS,$KV_PROXY_OPTIONAL_SCENARIOS"; DEFAULT_SCENARIOS="$KV_PROXY_SCENARIOS"
fi
if [ -z "$SCENARIOS" ]; then
  SCENARIOS="$DEFAULT_SCENARIOS"
fi
if [ ! -d "$WORK_ROOT" ]; then
  echo "verify_chaos: --work-root is not a directory: $WORK_ROOT" >&2
  exit 2
fi

IFS=',' read -r -a scenario_list <<<"$SCENARIOS"
IFS=',' read -r -a seed_list <<<"$SEEDS"
if [ "${#scenario_list[@]}" -eq 0 ] || { [ "${#scenario_list[@]}" -eq 1 ] && [ -z "${scenario_list[0]}" ]; }; then
  echo "verify_chaos: --scenarios must not be empty" >&2
  exit 2
fi
if [ "${#seed_list[@]}" -eq 0 ] || { [ "${#seed_list[@]}" -eq 1 ] && [ -z "${seed_list[0]}" ]; }; then
  echo "verify_chaos: --seeds must not be empty" >&2
  exit 2
fi

for scenario in "${scenario_list[@]}"; do
  if [[ ",$ALL_SCENARIOS," != *",$scenario,"* ]]; then
    echo "verify_chaos: unknown scenario '$scenario' (known: $ALL_SCENARIOS)" >&2
    exit 2
  fi
  if [[ ",$ALLOWED," != *",$scenario,"* ]]; then
    echo "verify_chaos: scenario '$scenario' is not supported with backend=$BACKEND network=$NETWORK (allowed: $ALLOWED)" >&2
    exit 2
  fi
done
for seed in "${seed_list[@]}"; do
  if ! [[ "$seed" =~ ^[0-9]+$ ]]; then
    echo "verify_chaos: --seeds must be comma-separated non-negative integers, got '$seed'" >&2
    exit 2
  fi
done
if [ -n "$OPS" ] && ! [[ "$OPS" =~ ^[0-9]+$ ]]; then
  echo "verify_chaos: --ops must be a positive integer, got '$OPS'" >&2
  exit 2
fi

if [ -z "$OUT_ROOT" ]; then
  OUT_ROOT="$(mktemp -d /var/tmp/chaos-verify.XXXXXX)" || exit 1
fi
mkdir -p "$OUT_ROOT" || exit 1
OUT_ROOT="$(cd "$OUT_ROOT" && pwd)" || exit 1

echo "verify_chaos: backend=$BACKEND network=$NETWORK build_dir=$BUILD_DIR work_root=$WORK_ROOT out=$OUT_ROOT"
echo "verify_chaos: scenarios=$SCENARIOS seeds=$SEEDS"

declare -a rows=()
failures=0
skipped=0
runs=0

for scenario in "${scenario_list[@]}"; do
  for seed in "${seed_list[@]}"; do
    runs=$((runs + 1))
    run_out="$OUT_ROOT/$scenario-s$seed"
    mkdir -p "$run_out" || exit 1
    run_log="$run_out/run.log"
    cmd=(python3 "$ROOT/scripts/chaos/run_chaos.py" --scenario "$scenario" --seed "$seed"
         --backend "$BACKEND" --network "$NETWORK"
         --build-dir "$BUILD_DIR" --work-root "$WORK_ROOT" --out "$run_out")
    if [ "$scenario" = "membership-reconfig" ]; then
      # membership-reconfig optional scenario: needs a longer concurrent workload (defaults 900 ops / 150 ms).
      cmd+=(--ops "${OPS:-900}" --op-delay-ms 150)
    else
      [ -n "$OPS" ] && cmd+=(--ops "$OPS")
    fi
    [ "$KEEP_WORK" -eq 1 ] && cmd+=(--keep-work)
    started=$(date +%s%N)
    echo "verify_chaos: running $scenario seed=$seed -> $run_out"
    "${cmd[@]}" >"$run_log" 2>&1
    rc=$?
    ended=$(date +%s%N)
    elapsed_ms=$(( (ended - started) / 1000000 ))
    verdict="UNKNOWN"
    if grep -q '^RESULT: PASS' "$run_log" && [ "$rc" -eq 0 ]; then
      verdict="PASS"
    elif grep -q '^RESULT: SKIP' "$run_log" && [ "$rc" -eq 3 ]; then
      verdict="SKIP"
      skipped=$((skipped + 1))
    elif grep -q '^RESULT: FAIL' "$run_log" && [ "$rc" -eq 1 ]; then
      verdict="FAIL"
    else
      verdict="ERROR(rc=$rc)"
    fi
    report="$run_out/report.md"
    rows+=("$(printf '%-22s seed=%-3s %-12s %8s ms  report=%s' "$scenario" "$seed" "$verdict" "$elapsed_ms" "$report")")
    echo "verify_chaos: $scenario seed=$seed => $verdict (${elapsed_ms} ms, rc=$rc)"
    if [ "$verdict" = "SKIP" ]; then
      echo "  SKIPPED: $scenario seed=$seed (not executed: $(grep -m1 '^SKIP:' "$run_log" || true))"
    fi
    if [ "$verdict" != "PASS" ] && [ "$verdict" != "SKIP" ]; then
      failures=$((failures + 1))
      echo "  FAILED: $scenario seed=$seed (rc=$rc, out=$run_out)"
      echo "  ---- last 25 lines of $run_log ----"
      tail -n 25 "$run_log" | sed 's/^/  /'
      echo "  ---- end of log tail ----"
      if [ "$FAIL_FAST" -eq 1 ]; then
        break 2
      fi
    fi
  done
done

printf '\n===== verify_chaos summary =====\n'
printf 'backend=%s network=%s build_dir=%s work_root=%s\n' "$BACKEND" "$NETWORK" "$BUILD_DIR" "$WORK_ROOT"
for row in "${rows[@]}"; do
  printf '%s\n' "$row"
done
printf 'runs=%d passed=%d failed=%d skipped=%d\n' "$runs" "$((runs - failures - skipped))" "$failures" "$skipped"
if [ "$failures" -ne 0 ]; then
  printf 'RESULT: FAIL\n'
  exit 1
fi
if [ "$skipped" -ne 0 ]; then
  printf 'RESULT: SKIP (%d/%d runs skipped; not passed)\n' "$skipped" "$runs"
  exit 3
fi
printf 'RESULT: PASS\n'
exit 0
