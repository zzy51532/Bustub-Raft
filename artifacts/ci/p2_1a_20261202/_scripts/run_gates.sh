#!/usr/bin/env bash
#
# P2-1a：改动后静态门禁 + format 门禁（全部落日志到 artifacts/ci/p2_1a_20261202/after/）。
#
#   - verify_dir1.sh --static-only
#   - verify_phase6.sh --static-only
#   - format_check.sh --files <本批 4 个 C/C++ 文件>   （必须 PASS）
#   - format_check.sh（ratchet 全 scope；记录既有红，不强行修）
#
# 用法（WSL）：bash artifacts/ci/p2_1a_20261202/_scripts/run_gates.sh
#
set -uo pipefail
ROOT="/mnt/c/Users/Administrator/Desktop/bustub-master"
cd "$ROOT" || exit 1
OUT="$ROOT/artifacts/ci/p2_1a_20261202/after"
mkdir -p "$OUT"
SUMMARY="$OUT/gates_summary.txt"
: >"$SUMMARY"
fail=0

run_gate() {
  local name="$1"
  local log="$OUT/$2"
  shift 2
  echo "[gate] $name ..."
  "$@" >"$log" 2>&1
  local rc=$?
  local passed failed
  passed=$(grep -c 'PASS' "$log" || true)
  failed=$(grep -c 'FAIL' "$log" || true)
  printf '%-28s rc=%-3s PASS_lines=%-4s FAIL_lines=%s\n' "$name" "$rc" "$passed" "$failed" >>"$SUMMARY"
  return "$rc"
}

run_gate "dir1 static" "dir1_static.log" bash scripts/linux/verify_dir1.sh --static-only || fail=1
run_gate "phase6 static" "phase6_static.log" bash scripts/linux/verify_phase6.sh --static-only || fail=1

echo "[gate] format files (本批 4 文件) ..."
bash scripts/linux/format_check.sh --files \
  src/include/replication/raft_test_hooks.h \
  src/include/replication/raft_node.h \
  src/replication/raft_node.cpp \
  test/replica/term_vote_lease_safety_test.cpp >"$OUT/format_files_4.log" 2>&1
rc=$?
printf '%-28s rc=%-3s %s\n' "format files(4)" "$rc" "$(tail -1 "$OUT/format_files_4.log")" >>"$SUMMARY"
[[ "$rc" -ne 0 ]] && fail=1
tail -1 "$OUT/format_files_4.log"

echo "[gate] format ratchet 全 scope（既有红照实记录）..."
bash scripts/linux/format_check.sh >"$OUT/format_full.log" 2>&1
rc=$?
red_count=$(grep -cE '^  ' "$OUT/format_full.log" || true)
printf '%-28s rc=%-3s red_files_lines=%s\n' "format full (ratchet)" "$rc" "$red_count" >>"$SUMMARY"
grep -E '^  ' "$OUT/format_full.log" >"$OUT/format_full_redlist.txt" || true
tail -4 "$OUT/format_full.log" | sed 's/^/  /'

echo "---- summary ----"
cat "$SUMMARY"
exit "$fail"
