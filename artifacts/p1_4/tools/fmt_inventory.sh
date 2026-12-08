#!/usr/bin/env bash
# 用固定 clang-format 对 maintained 范围逐文件判定，输出 clean/dirty 清单。
# 用法：fmt_inventory.sh <clang-format-bin> <outdir>
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
cd "$ROOT" || exit 1
CF=${1:?cf}
OUT=${2:?outdir}
mkdir -p "$OUT"
shopt -s nullglob globstar

scope=(
  src/replication/**/*.cpp
  src/include/replication/**/*.h
  src/bustub_replica/**/*.cpp
  src/include/bustub_replica/**/*.h
  test/replica/**/*.cpp
  test/recovery/**/*.cpp
  test/support/**/*.cpp
  test/support/**/*.h
)
# 去重排序
mapfile -t files < <(printf '%s\n' "${scope[@]}" | sort -u)
printf '%s\n' "${files[@]}" >"$OUT/scope_files.txt"

clean="$OUT/clean_files.txt"
dirty="$OUT/dirty_files.txt"
: >"$clean"
: >"$dirty"
clean_n=0
dirty_n=0
for f in "${files[@]}"; do
  if "$CF" --dry-run --Werror "$f" >/dev/null 2>&1; then
    echo "$f" >>"$clean"
    clean_n=$((clean_n + 1))
  else
    echo "$f" >>"$dirty"
    dirty_n=$((dirty_n + 1))
  fi
done
echo "version=$("$CF" --version)"
echo "scope_files=${#files[@]} clean=$clean_n dirty=$dirty_n"
echo "clean list: $clean"
echo "dirty list: $dirty"
