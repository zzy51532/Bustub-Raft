#!/usr/bin/env bash
# Post-CI evidence collection for P4c final numbers.
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
cd "$ROOT" || exit 1
OUT=artifacts/ci/p7_p4c

for f in ci_cov.info ci_cov_repl.info ci_cov_replica.info ci_cov_combined.info ci_cov_new.info; do
  if [ -f "/tmp/$f" ]; then
    cp "/tmp/$f" "$OUT/final_${f#ci_}"
    echo "copied final_${f#ci_}"
  fi
done

{
  echo "== coverage stage excerpt =="
  grep -nE "coverage gate|coverage detail|^coverage " "$OUT/linux_full_ci.log" || true
  echo
  echo "== final summaries =="
  for f in final_cov_repl.info final_cov_replica.info final_cov_combined.info final_cov_new.info; do
    if [ -f "$OUT/$f" ]; then
      echo "---- $f"
      lcov --summary "$OUT/$f" --rc branch_coverage=1 \
        --ignore-errors inconsistent,corrupt,missing,unused,source,mismatch,negative,gcov,format,deprecated 2>/dev/null |
        grep -E "lines|functions|branches"
    fi
  done
} >"$OUT/final_coverage_summary.txt"
cat "$OUT/final_coverage_summary.txt"

# 54 target 用例总数
total=0
for t in $(sed -n 's/^TARGETS=(\(.*\))$/\1/p' scripts/linux/ci.sh); do
  n=$(./build-linux/test/"$t" --gtest_list_tests 2>/dev/null | grep -cE "^  ")
  total=$((total + n))
done
echo "TOTAL_CASES=$total" | tee "$OUT/final_case_count.txt"
