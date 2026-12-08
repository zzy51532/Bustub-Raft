#!/usr/bin/env bash
# 负载放大版 flake 重复：先起 N 个 CPU burner，再串行重复跑 target（每次独立 TMPDIR），
# 用于复现"重负载 CI 窗口"才出现的时序 flake（docs/整合/33 R-D1-03 现象）。
# 用法：flake_repeat_loaded.sh <runs> <outdir> <burners> <target>...
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
RUNS=${1:?runs}
OUT=${2:?outdir}
BURNERS=${3:?burners}
shift 3
cd "$ROOT" || exit 1
BASE_TMP=${BASE_TMP:-/tmp/p1_flake_loaded}
mkdir -p "$BASE_TMP"

burner_pids=()
for _ in $(seq 1 "$BURNERS"); do
  (while :; do :; done) &
  burner_pids+=("$!")
done
cleanup() {
  for pid in "${burner_pids[@]}"; do kill "$pid" 2>/dev/null || true; done
}
trap cleanup EXIT

echo "burners=$BURNERS runs=$RUNS targets=$* load=$(cut -d' ' -f1-3 /proc/loadavg)"
ROOT="$ROOT" BASE_TMP="$BASE_TMP" bash "$ROOT/artifacts/p1_4/tools/flake_repeat.sh" "$RUNS" "$OUT" "$@"
rc=$?
echo "loaded_rc=$rc load_after=$(cut -d' ' -f1-3 /proc/loadavg)"
exit "$rc"
