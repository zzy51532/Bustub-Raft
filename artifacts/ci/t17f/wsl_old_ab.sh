#!/usr/bin/env bash
# T17-F WSL A/B：旧 Linux 二进制（固定 TMPDIR/bustub_snapshot_state_test）并发共享 TMPDIR 应红。
set -u
REPO=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT="$REPO/artifacts/ci/t17f/wsl_old_ab"
EXE=/home/administrator/t17-build/test/snapshot_state_test
SHARED=/home/administrator/t17f_shared_old
mkdir -p "$OUT" "$SHARED"
: >"$OUT/summary.txt"
echo "binary: $(stat -c '%y' "$EXE")" >>"$OUT/summary.txt"
for r in 1 2 3 4 5; do
  rm -rf "$SHARED"; mkdir -p "$SHARED"
  pids=()
  for k in 1 2 3; do
    ( cd "$REPO" && TMPDIR="$SHARED" timeout 30 "$EXE" --gtest_brief=1 '--gtest_filter=SnapshotStoreTest.*' \
        >"$OUT/old_r${r}_p${k}.log" 2>&1 ) &
    pids+=($!)
  done
  for p in "${pids[@]}"; do wait "$p" || true; done
  ok=0
  for k in 1 2 3; do grep -qE '^\[  PASSED  \] 6 tests' "$OUT/old_r${r}_p${k}.log" && ok=$((ok+1)); done
  echo "old round=$r tasks=3 green_tasks=$ok/3" >>"$OUT/summary.txt"
done
cat "$OUT/summary.txt"
echo "== failure samples =="
grep -h -m2 -E "Failure|FAILED" "$OUT"/old_*.log | head -12
