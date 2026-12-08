#!/usr/bin/env bash
# T17-F 跨进程共享 %TEMP% 的 A/B（只跑 SnapshotStoreTest.*，避免测试自身固定端口探测的并发竞争）：
#   旧二进制（frozen build，固定 %TEMP%/bustub_snapshot_state_test）应红；
#   新二进制（每进程唯一目录 + store 发布重试）应全绿。
# 每个子进程加 timeout，避免旧二进制的历史性挂起把驱动拖死。
set -u
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
NEW_EXE="$ROOT/build/test/snapshot_state_test.exe"
OLD_EXE="/c/Users/Administrator/AppData/Local/Temp/t17_frozen_build/test/snapshot_state_test.exe"
OUT="$ROOT/artifacts/ci/t17f/concurrent_ab"
mkdir -p "$OUT"
FILTER='--gtest_filter=SnapshotStoreTest.*'
: >"$OUT/summary.txt"

run_round() { # tag exe ntasks shared_win round
  local tag=$1 exe=$2 n=$3 shared=$4 r=$5
  local pids=() rc=0 k ok=0
  for k in $(seq 1 "$n"); do
    ( cd "$ROOT" && TEMP="$shared" TMP="$shared" timeout 30 "$exe" --gtest_brief=1 "$FILTER" \
        >"$OUT/${tag}_r${r}_p${k}.log" 2>&1 ) &
    pids+=($!)
  done
  for p in "${pids[@]}"; do wait "$p" || rc=1; done
  for k in $(seq 1 "$n"); do
    grep -qE '^\[  PASSED  \] 6 tests' "$OUT/${tag}_r${r}_p${k}.log" && ok=$((ok+1))
  done
  printf '%-4s round=%-2s tasks=%s green_tasks=%s/%s\n' "$tag" "$r" "$n" "$ok" "$n" >>"$OUT/summary.txt"
  return $rc
}

echo "== A. OLD binary (fixed shared path), 2 concurrent x 2 rounds =="
for r in 1 2; do
  rm -rf /c/Users/Administrator/AppData/Local/Temp/t17f_old_shared
  mkdir -p /c/Users/Administrator/AppData/Local/Temp/t17f_old_shared
  run_round old "$OLD_EXE" 2 'C:\Users\Administrator\AppData\Local\Temp\t17f_old_shared' "$r" || true
done

echo "== B. NEW binary (per-process dir + retry), 3 concurrent x 10 rounds =="
for r in $(seq 1 10); do
  rm -rf /c/Users/Administrator/AppData/Local/Temp/t17f_shared_ab
  mkdir -p /c/Users/Administrator/AppData/Local/Temp/t17f_shared_ab
  run_round new "$NEW_EXE" 3 'C:\Users\Administrator\AppData\Local\Temp\t17f_shared_ab' "$r" || true
done

echo "== summary =="
cat "$OUT/summary.txt"
echo "== retry log lines (new binary only, operation counts) =="
grep -h "\[snapshot_store\]" "$OUT"/new_*.log 2>/dev/null | sed -E 's/ path=.*//' | sort | uniq -c | head -20
echo "== done $(date '+%F %T') =="
