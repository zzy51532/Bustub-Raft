#!/usr/bin/env bash
# 汇总 P1-4 证据：flake 次数、format 计数、改动文件 sha256（原始备份 vs 最终）。
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
cd "$ROOT" || exit 1
OUT=artifacts/p1_4
mkdir -p "$OUT/format" "$OUT/summary"

# 1) 缺失工具证据（应 rc=2，不是 skip）
( cd "$OUT/format" && env HOME=/tmp/fakehome PATH=/usr/bin:/bin \
    bash "$ROOT/scripts/linux/format_check.sh" >missing_tool.log 2>&1; echo "rc=$?" >>missing_tool.log )
# 2) 干净 HOME 自动安装证据
( env HOME=/tmp/fakehome3 bash "$ROOT/scripts/linux/install_clang_format.sh" >"$OUT/format/install_clean_home.log" 2>&1; echo "rc=$?" >>"$OUT/format/install_clean_home.log" )
# 3) 最终 ratchet / all 证据
( cd "$OUT/format" && bash "$ROOT/scripts/linux/format_check.sh" >ratchet.log 2>&1; echo "rc=$?" >>ratchet.log )
( cd "$OUT/format" && bash "$ROOT/scripts/linux/format_check.sh" --all >all_strict.log 2>&1; echo "rc=$?" >>all_strict.log )

# 4) flake 汇总（把各轮 summary 拼成一个表）
flake_summary="$OUT/summary/flake_matrix.tsv"
printf 'phase\ttarget\truns\tpass\tfail\tfail_rate\tavg_s\tmax_s\tfailed_runs\n' >"$flake_summary"
add_phase() {
  local phase="$1" dir="$2"
  [ -d "$dir" ] || return 0
  for f in "$dir"/*.summary.txt; do
    [ -f "$f" ] || continue
    local target runs pass fail rate avg max failed
    target=$(sed -n 's/^target=//p' "$f")
    runs=$(sed -n 's/^runs=//p' "$f")
    pass=$(sed -n 's/^pass=//p' "$f")
    fail=$(sed -n 's/^fail=//p' "$f")
    rate=$(sed -n 's/^fail_rate=//p' "$f")
    avg=$(sed -n 's/^avg_seconds=//p' "$f")
    max=$(sed -n 's/^max_seconds=//p' "$f")
    failed=$(sed -n 's/^failed_runs=//p' "$f")
    printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
      "$phase" "$target" "$runs" "$pass" "$fail" "$rate" "$avg" "$max" "$failed" >>"$flake_summary"
  done
}
add_phase "pre_fix_idle" "$OUT/flake/baseline_idle"
add_phase "pre_fix_idle_extra" "$OUT/flake/replica_extra_idle"
add_phase "post_fix_idle" "$OUT/flake/postfix_idle"
add_phase "post_fix_loaded" "$OUT/flake/postfix_loaded"
cat "$flake_summary"

# 5) 改动/新增文件 sha256（最终）+ 原始备份 sha256
manifest="$OUT/summary/changed_files.sha256"
{
  echo "# P1-4 改动/新增文件（最终工作区）sha256"
  for f in \
    scripts/linux/ci.sh \
    scripts/linux/format_check.sh \
    scripts/linux/install_clang_format.sh \
    scripts/linux/format_baseline.txt \
    test/recovery/chunked_snapshot_test.cpp \
    test/recovery/cluster_faults_test.cpp; do
    [ -f "$f" ] && sha256sum "$f"
  done
} >"$manifest"
orig="$OUT/summary/original_backup.sha256"
WIN_TEMP=/mnt/c/Users/Administrator/AppData/Local/Temp
{
  echo "# 改动前的原始文件备份（%TEMP%\\p1_ci_backup）sha256"
  for f in "$WIN_TEMP"/p1_ci_backup/ci.sh "$WIN_TEMP"/p1_ci_backup/format_check.sh \
    "$WIN_TEMP"/p1_ci_backup/tests/chunked_snapshot_test.cpp \
    "$WIN_TEMP"/p1_ci_backup/tests/cluster_faults_test.cpp; do
    [ -f "$f" ] && sha256sum "$f"
  done
} >"$orig"

# 6) build/ 未触碰 + build-linux 构建产物时间（证据）
{
  echo "== build/ 目录（不应被本任务触碰）"
  ls -ld --time-style=+%F_%T build build-linux 2>/dev/null
  echo "== 本任务重建的 target 产物"
  ls -l --time-style=+%F_%T build-linux/test/replica_no_setter_after_start_test \
    build-linux/test/chunked_snapshot_test build-linux/test/cluster_faults_test \
    build-linux/test/archive_metrics_test 2>/dev/null
  echo "== clang-format 版本"
  "$HOME/.local/opt/clang-format-19.1.5/bin/clang-format" --version
} >"$OUT/summary/build_and_tool.txt" 2>&1

echo "evidence written: $OUT/summary"
