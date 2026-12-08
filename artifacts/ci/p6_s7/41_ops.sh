#!/usr/bin/env bash
# P6 S7 ops scripts: verify_phase6 (static-only + full), verify_phase5, verify_p4, verify_p5, verify_backup.
# Run on Linux/WSL with build-linux. Ports chosen to match ci.sh drill defaults (run this AFTER ci.sh).
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
ART=$ROOT/artifacts/ci/p6_s7
OUT=$ART/ops
BUILD_DIR=$ROOT/build-linux
cd "$ROOT" || exit 1
rm -rf "$OUT"; mkdir -p "$OUT"
LOG="$OUT/ops.log"
: >"$LOG"
declare -a RESULTS=()
FAILED=0

run() { # name cmd...
  local name=$1; shift
  printf '\n===== %s =====\n' "$name" | tee -a "$LOG"
  local start=$(date +%s)
  "$@" >>"$LOG" 2>&1
  local rc=$?
  local sec=$(( $(date +%s) - start ))
  printf '%s rc=%d sec=%ds\n' "$name" "$rc" "$sec" | tee -a "$LOG"
  RESULTS+=("$(printf '%-24s rc=%d sec=%ds' "$name" "$rc" "$sec")")
  [ "$rc" -ne 0 ] && FAILED=1
  return 0
}

echo "== build tools (incremental) ==" >>"$LOG"
cmake --build "$BUILD_DIR" -j"$(nproc)" --target replicationd raftctl bustub-replica bustub-sql-client bustub-replica >"$OUT/tools_build.log" 2>&1
echo "tools_build_rc=$?" | tee -a "$LOG"

run "verify_phase6 --static-only" bash "$ROOT/scripts/linux/verify_phase6.sh" --static-only
run "verify_phase6 full" env BUILD_DIR="$BUILD_DIR" bash "$ROOT/scripts/linux/verify_phase6.sh"
run "verify_phase5" env BUILD_DIR="$BUILD_DIR" BASE_PORT=31200 bash "$ROOT/scripts/linux/verify_phase5.sh"
run "verify_p4" env BUILD_DIR="$BUILD_DIR" bash "$ROOT/scripts/linux/verify_p4.sh" 23000
run "verify_p5" env BUILD_DIR="$BUILD_DIR" SOAK_SECONDS=20 bash "$ROOT/scripts/linux/verify_p5.sh" 24200
run "verify_backup" env BUILD_DIR="$BUILD_DIR" bash "$ROOT/scripts/linux/verify_backup.sh"
run "verify_pitr(local)" python3 "$ROOT/scripts/linux/pitr_test.py" --build-dir "$BUILD_DIR"

{
  echo
  echo "===== ops summary ====="
  printf '%s\n' "${RESULTS[@]}"
  if [ "$FAILED" -ne 0 ]; then echo "OPS_RESULT=FAIL"; else echo "OPS_RESULT=PASS"; fi
} | tee -a "$LOG"

[ "$FAILED" -eq 0 ]
