#!/usr/bin/env bash
# 用法：build_targets.sh <build-dir> [target...]
# 构建被测目标（默认 raft_p0_regression_test / replication_concurrency_test / transport_port_test）。
# 日志写到 artifacts/ci/t17_tsan_flake/logs/build_<dir>.log。
set -uo pipefail

ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT="$ROOT/artifacts/ci/t17_tsan_flake/logs"
cd "$ROOT" || exit 1
mkdir -p "$OUT"

dir="${1:?need build dir}"
shift || true
targets=("$@")
if [ "${#targets[@]}" -eq 0 ]; then
  targets=(raft_p0_regression_test replication_concurrency_test transport_port_test)
fi

log="$OUT/build_${dir//\//_}.log"
{
  echo "started_at=$(date -Ins)"
  echo "loadavg=$(cat /proc/loadavg)"
  echo "build_dir=$dir"
  echo "targets=${targets[*]}"
} >"$log"

cmake --build "$dir" -j"$(nproc)" --target "${targets[@]}" >>"$log" 2>&1
rc=$?
echo "finished_at=$(date -Ins) rc=$rc" >>"$log"

echo "=== build $dir rc=$rc (log: $log) ==="
tail -12 "$log"
exit "$rc"
