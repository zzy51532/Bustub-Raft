#!/usr/bin/env bash
# T17-F WSL A/B：chunked_snapshot_test 集群用例（t17-src 为未含 T04 修复的基线树，该用例本身可能偶发）
# 对比 store 旧/新代码各 30 次，确认 Linux 行为无回归。
set -u
AB=/home/administrator/t17f_wsl_ab
REPO=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT="$REPO/artifacts/ci/t17f/wsl_ab_chunked"
TMPBASE=/home/administrator/t17f_linux_ab
mkdir -p "$OUT" "$TMPBASE"
: >"$OUT/summary.txt"
orig_fails=0
new_fails=0
for i in $(seq 1 30); do
  for variant in orig new; do
    T=$(mktemp -d "$TMPBASE/${variant}.XXXX")
    ( cd "$REPO" && TMPDIR="$T" timeout 120 "$AB/chunked_$variant" --gtest_brief=1 \
        '--gtest_filter=ChunkedSnapshotClusterTest.*' >"$OUT/${variant}_run$i.log" 2>&1 )
    rc=$?
    if [ "$variant" = orig ] && [ "$rc" -ne 0 ]; then orig_fails=$((orig_fails+1)); fi
    if [ "$variant" = new ] && [ "$rc" -ne 0 ]; then new_fails=$((new_fails+1)); fi
    rm -rf "$T"
  done
  printf 'i=%-2s orig_rc=%s new_rc=%s (cum orig_fails=%s/30 new_fails=%s/30)\n' "$i" "$(grep -q FAILED "$OUT/orig_run$i.log" && echo 1 || echo 0)" "$(grep -q FAILED "$OUT/new_run$i.log" && echo 1 || echo 0)" "$orig_fails" "$new_fails" >>"$OUT/summary.txt"
done
echo "RESULT: orig_store_fails=$orig_fails/30 new_store_fails=$new_fails/30" >>"$OUT/summary.txt"
tail -5 "$OUT/summary.txt"
