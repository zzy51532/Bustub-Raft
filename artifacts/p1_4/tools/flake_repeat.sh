#!/usr/bin/env bash
# P1-4 flake 复现：对指定 target 做 N 次串行重复，每次用**独立 TMPDIR**（唯一 TEMP），
# 记录每次 rc/耗时/失败日志。只读 build-linux 下已构建的测试二进制，不触发构建。
#
# 用法：flake_repeat.sh <runs> <outdir> <target> [<target> ...]
# 输出：<outdir>/<target>.runs.tsv（run,rc,seconds,log）
#       <outdir>/<target>.summary.txt（runs/pass/fail/fail_rate/耗时统计 + 失败 run 列表）
set -uo pipefail

ROOT=${ROOT:-/mnt/c/Users/Administrator/Desktop/bustub-master}
RUNS=${1:?runs}
OUT=${2:?outdir}
shift 2
TARGETS=("$@")
BASE_TMP=${BASE_TMP:-/tmp/p1_flake}

cd "$ROOT" || exit 1
mkdir -p "$OUT" "$BASE_TMP"

overall_rc=0
for target in "${TARGETS[@]}"; do
  bin="./build-linux/test/$target"
  tsv="$OUT/$target.runs.tsv"
  : >"$tsv"
  printf 'run\trc\tseconds\tlog\n' >>"$tsv"
  pass=0
  fail=0
  fail_runs=()
  total_ms=0
  max_ms=0
  echo "== [$target] start $(date -Is) runs=$RUNS bin=$(ls -l --time-style=+%F_%T "$bin" 2>/dev/null | awk '{print $6}')"
  for i in $(seq 1 "$RUNS"); do
    # 唯一 TEMP：libstdc++ 的 std::filesystem::temp_directory_path() 读取 TMPDIR。
    tmp=$(mktemp -d "$BASE_TMP/${target}.run${i}.XXXXXX")
    log="$OUT/$target.run$(printf '%03d' "$i").log"
    start=$(date +%s%N)
    TMPDIR="$tmp" timeout 180 "$bin" --gtest_brief=1 >"$log" 2>&1
    rc=$?
    end=$(date +%s%N)
    ms=$(((end - start) / 1000000))
    total_ms=$((total_ms + ms))
    [ "$ms" -gt "$max_ms" ] && max_ms=$ms
    if [ "$rc" -eq 0 ]; then
      pass=$((pass + 1))
      printf '%s\t0\t%s\t%s\n' "$i" "$(awk -v m="$ms" 'BEGIN{printf "%.2f", m/1000}')" "$(basename "$log")" >>"$tsv"
    else
      fail=$((fail + 1))
      fail_runs+=("$i")
      overall_rc=1
      printf '%s\t%s\t%s\t%s\n' "$i" "$rc" "$(awk -v m="$ms" 'BEGIN{printf "%.2f", m/1000}')" "$(basename "$log")" >>"$tsv"
      echo "  FAIL run=$i rc=$rc ($(awk -v m="$ms" 'BEGIN{printf "%.2f", m/1000}')s) log=$log"
    fi
    rm -rf "$tmp"
  done
  {
    echo "target=$target"
    echo "runs=$RUNS"
    echo "pass=$pass"
    echo "fail=$fail"
    echo "fail_rate=$(awk -v f="$fail" -v r="$RUNS" 'BEGIN{printf "%.2f%%", (r == 0 ? 0 : 100.0 * f / r)}')"
    echo "avg_seconds=$(awk -v m="$total_ms" -v r="$RUNS" 'BEGIN{printf "%.2f", (r == 0 ? 0 : m / 1000.0 / r)}')"
    echo "max_seconds=$(awk -v m="$max_ms" 'BEGIN{printf "%.2f", m/1000.0}')"
    echo "failed_runs=${fail_runs[*]:-none}"
  } | tee "$OUT/$target.summary.txt"
  echo "== [$target] done $(date -Is) pass=$pass fail=$fail"
done
exit "$overall_rc"
