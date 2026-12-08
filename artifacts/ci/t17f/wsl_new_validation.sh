#!/usr/bin/env bash
# T17-F WSL 回归验证：新代码（Linux 分支行为不变）下
#   1) 10 次顺序运行 snapshot_state_test，每次独立干净 TMPDIR；
#   2) 10 轮 x 3 进程并发共享 TMPDIR（只跑 SnapshotStoreTest.*）应全绿（旧代码在同一场景 1/15 绿）。
set -u
REPO=/mnt/c/Users/Administrator/Desktop/bustub-master
EXE=/home/administrator/t17-build/test/snapshot_state_test
OUT="$REPO/artifacts/ci/t17f/wsl_new"
ISO_ROOT=/home/administrator/t17f_linux_runs
SHARED=/home/administrator/t17f_shared_new
mkdir -p "$OUT" "$ISO_ROOT" "$SHARED"
: >"$OUT/summary.txt"
echo "binary: $(stat -c '%y' "$EXE")" | tee -a "$OUT/summary.txt"

echo "== A. 10x sequential, independent fresh TMPDIR ==" | tee -a "$OUT/summary.txt"
for i in $(seq 1 10); do
  iso="$ISO_ROOT/temp_run$i"
  rm -rf "$iso"; mkdir -p "$iso"
  ( cd "$REPO" && TMPDIR="$iso" timeout 120 "$EXE" --gtest_brief=1 >"$OUT/iso_run$i.log" 2>&1 )
  rc=$?
  passed=$(grep -oE '^\[  PASSED  \] [0-9]+ tests?' "$OUT/iso_run$i.log" | grep -oE '[0-9]+' | tail -1)
  failed=$(grep -cE '^\[  FAILED  \]' "$OUT/iso_run$i.log")
  retries=$(grep -c '\[snapshot_store\]' "$OUT/iso_run$i.log")
  printf 'iso_run%-2s rc=%s passed=%s failed_lines=%s retry_logs=%s\n' "$i" "$rc" "${passed:-0}" "$failed" "$retries" | tee -a "$OUT/summary.txt"
done

echo "== B. 10 rounds x 3 concurrent, shared TMPDIR, SnapshotStoreTest.* ==" | tee -a "$OUT/summary.txt"
for r in $(seq 1 10); do
  rm -rf "$SHARED"; mkdir -p "$SHARED"
  pids=()
  for k in 1 2 3; do
    ( cd "$REPO" && TMPDIR="$SHARED" timeout 60 "$EXE" --gtest_brief=1 '--gtest_filter=SnapshotStoreTest.*' \
        >"$OUT/conc_r${r}_p${k}.log" 2>&1 ) &
    pids+=($!)
  done
  for p in "${pids[@]}"; do wait "$p" || true; done
  ok=0
  for k in 1 2 3; do grep -qE '^\[  PASSED  \] 6 tests' "$OUT/conc_r${r}_p${k}.log" && ok=$((ok+1)); done
  echo "conc round=$r tasks=3 green_tasks=$ok/3" | tee -a "$OUT/summary.txt"
done

echo "== Linux branch must not emit Windows-only retry logs ==" | tee -a "$OUT/summary.txt"
if grep -rq '\[snapshot_store\]' "$OUT"; then
  echo "UNEXPECTED retry logs present" | tee -a "$OUT/summary.txt"
else
  echo "ok: no [snapshot_store] retry log in any Linux run" | tee -a "$OUT/summary.txt"
fi
echo "== done $(date '+%F %T') ==" | tee -a "$OUT/summary.txt"
