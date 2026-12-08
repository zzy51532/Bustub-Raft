#!/usr/bin/env bash
# S4-B0-1（T05T）Linux 验证脚本：在 WSL 的 /home/administrator/bustub 上构建并运行指定目标。
# 只读仓库源码、只写 build-linux 与证据目录；不触碰 Windows 工作区的 build/。
# 用法：bash run_linux_checks.sh [evidence_dir]
set -uo pipefail

ROOT=/home/administrator/bustub
BUILD="$ROOT/build-linux"
EVIDENCE="${1:-/mnt/c/Users/Administrator/Desktop/bustub-master/artifacts/ci/fix-t05t/linux}"
TARGETS=(election_test multi_node_test fault_injection_test startup_test s4_lifecycle_regression_test)

mkdir -p "$EVIDENCE"
cd "$ROOT" || exit 1

echo "== build ($(date -Is)) =="
start=$(date +%s)
timeout 540 ninja -C "$BUILD" "${TARGETS[@]}" >"$EVIDENCE/build.log" 2>&1
build_rc=$?
end=$(date +%s)
echo "build rc=$build_rc elapsed=$((end - start))s"
tail -3 "$EVIDENCE/build.log" || true

overall=0
for t in "${TARGETS[@]}"; do
  start=$(date +%s)
  timeout 180 "$BUILD/test/$t" --gtest_brief=1 >"$EVIDENCE/$t.log" 2>&1
  rc=$?
  end=$(date +%s)
  echo "$t rc=$rc elapsed=$((end - start))s"
  if [ "$rc" -ne 0 ]; then
    overall=1
  fi
done

# 汇总：每个日志的 gtest 结果行 + 退出码
{
  echo "S4-B0-1 T05T Linux test summary ($(date -Is))"
  echo "host: $(uname -srm) / g++ $(g++ --version | head -1 | sed 's/.*) //')"
  echo
  for t in "${TARGETS[@]}"; do
    echo "-- $t"
    grep -E "\[  PASSED  \]|\[  FAILED  \]|\[  SKIPPED \]|FAILED TEST" "$EVIDENCE/$t.log" | tail -3 || true
    echo
  done
} >"$EVIDENCE/summary.txt"

echo "overall rc=$overall"
exit "$overall"
