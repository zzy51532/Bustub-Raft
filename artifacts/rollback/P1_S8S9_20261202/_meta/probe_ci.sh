#!/usr/bin/env bash
# 只读探针：检查 CI 各阶段已产出的 /tmp 日志里的失败标记（不写仓库）。
set -uo pipefail
date
for stage in asan tsan ubsan cov; do
  files=(/tmp/ci_${stage}_*.log)
  n=${#files[@]}
  if [ -e "${files[0]}" ]; then
    failed=$(grep -lE '^\[  FAILED  \]' /tmp/ci_${stage}_*.log 2>/dev/null | wc -l)
    markers=$(grep -lE 'ERROR: (Address|Leak|Thread)Sanitizer|runtime error:' /tmp/ci_${stage}_*.log 2>/dev/null | wc -l)
    echo "${stage}: logs=${n} failed_files=${failed} sanitizer_markers=${markers}"
  else
    echo "${stage}: logs=0"
  fi
done
echo "--- build logs ---"
for b in build-linux build-asan build-tsan build-ubsan build-cov; do
  f="/tmp/ci_build_${b}.log"
  [ -f "$f" ] && echo "$b: $(wc -l <"$f") lines, last=$(tail -1 "$f" | cut -c1-80)"
done
echo "--- ci.sh 进程 ---"
ps aux | grep -E "ci\.sh|ninja|/test/[a-z_]+_test" | grep -v grep | wc -l
