#!/usr/bin/env bash
# 方向一 C5（term / vote / lease 安全）必跑目标与回归证据（WSL 侧执行）。
#
# 用法： bash artifacts/ci/dir1_c5_term_lease/run_c5_term_lease.sh
# 输出： 每个 target 一份 <target>.log + summary.txt
#
# 说明：本脚本只跑已构建二进制，不做构建；构建命令见同目录 README.md。
set -u

ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
BUILD="${BUILD_DIR:-$ROOT/build-linux}"
OUT="$(cd "$(dirname "$0")" && pwd)"

targets=(
  term_vote_lease_safety_test
  election_test
  prevote_test
  multi_node_test
  partition_test
  crash_matrix_smoke_test
  raft_p0_regression_test
  raft_state_test
  query_read_index_test
)

fail=0
summary="$OUT/summary.txt"
: >"$summary"
for target in "${targets[@]}"; do
  log="$OUT/${target}.log"
  if timeout 600 "$BUILD/test/$target" --gtest_brief=1 >"$log" 2>&1; then
    line="$(grep -E '^\[==========\].*tests from' "$log" | tail -1)"
    echo "PASS ${target}  ${line}" | tee -a "$summary"
  else
    echo "FAIL ${target}" | tee -a "$summary"
    tail -20 "$log"
    fail=1
  fi
done
echo "SUMMARY fail=$fail" | tee -a "$summary"
exit "$fail"
