#!/usr/bin/env bash
# P2 最终验证：Windows 侧默认 OFF 构建 + 关键 target 测试 + （时间允许时）58 target 全量测试。
# 口径：MinGW-w64 g++ 13.2.0 + Ninja（VS2022 自带）+ cmake（VS2022 自带）；BUSTUB_ENABLE_LEGACY_REPLICATION=OFF。
# 证据：artifacts/rollback/P2_final_20261202/_meta/evidence/windows/
set -u
ROOT="/c/Users/Administrator/Desktop/bustub-master"
ART="$ROOT/artifacts/rollback/P2_final_20261202"
OUT="$ART/_meta/evidence/windows"
TEMP_WIN_BASE="C:/Users/Administrator/AppData/Local/Temp/p2_final_win"
TEMP_MSYS_BASE="/c/Users/Administrator/AppData/Local/Temp/p2_final_win"
TIMEOUT_S=300
MODE="${1:-all}"
mkdir -p "$OUT" "$TEMP_MSYS_BASE"
cd "$ROOT" || exit 2

# Windows 侧 cmake/ninja 来自 VS 2022 自带工具（MSYS bash 默认 PATH 里没有）
VS_CMAKE_DIR="/c/Program Files/Microsoft Visual Studio/2022/Community/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin"
VS_NINJA_DIR="/c/Program Files/Microsoft Visual Studio/2022/Community/Common7/IDE/CommonExtensions/Microsoft/CMake/Ninja"
export PATH="$VS_CMAKE_DIR:$VS_NINJA_DIR:$PATH"

TARGETS=$(sed -n '/^TARGETS=(/p' scripts/linux/ci.sh | sed 's/^TARGETS=(//; s/)$//')
TARGET_COUNT=$(printf '%s\n' $TARGETS | wc -w)

{
  echo "time=$(date '+%F %T %z')"
  echo "host=Windows $(cmd //c ver 2>/dev/null | tr -d '\r' | grep -oE '[0-9]+\.[0-9]+\.[0-9]+(\.[0-9]+)?' | head -1)"
  echo "shell=MSYS bash (dsh-ops niubash)"
  echo "cmake=$(command -v cmake) / $(cmake --version | head -1)"
  echo "ninja=$(command -v ninja) / $(ninja --version)"
  echo "g++=$(/c/mingw/mingw-w64-gcc-13.2-stable-r40/bin/g++.exe --version 2>&1 | head -1)"
  echo "编译器口径=MinGW-w64 GCC 13.2.0（非 MSVC；不使用 Windows SDK 工具链）"
  echo "BUSTUB_ENABLE_LEGACY_REPLICATION=$(grep -E '^BUSTUB_ENABLE_LEGACY_REPLICATION:BOOL' build/CMakeCache.txt 2>/dev/null | cut -d= -f2)"
  echo "CMAKE_BUILD_TYPE=$(grep -E '^CMAKE_BUILD_TYPE:STRING' build/CMakeCache.txt 2>/dev/null | cut -d= -f2)"
  echo "CMAKE_GENERATOR=$(grep -E '^CMAKE_GENERATOR:INTERNAL' build/CMakeCache.txt 2>/dev/null | cut -d= -f2)"
  echo "CMAKE_CXX_COMPILER=$(grep -E '^CMAKE_CXX_COMPILER:' build/CMakeCache.txt 2>/dev/null | head -1 | cut -d= -f2)"
  echo "ci.sh TARGETS count=$TARGET_COUNT（默认 OFF，不含 LEGACY_TARGETS 8 个）"
  echo "Windows 不跑 sanitizer / Valgrind / coverage / p4/p5/pitr 进程级演练（与 P1 口径一致）"
} >"$OUT/env.txt" 2>&1

if [ "$MODE" = "build" ] || [ "$MODE" = "all" ]; then
  echo "== 1) cmake --build build -j8（默认 target，含 reconfigure） =="
  start=$(date +%s)
  cmake --build build -j8 >"$OUT/build_full.log" 2>&1
  rc=$?
  dur=$(( $(date +%s) - start ))
  echo "build_rc=$rc duration=${dur}s"
  tail -6 "$OUT/build_full.log"
  printf 'ninja_steps=%s\n' "$(grep -cE '^\[[0-9]+/[0-9]+\]' "$OUT/build_full.log")" | tee -a "$OUT/build_full.log"
  [ "$rc" -eq 0 ] || { echo "BUILD FAILED"; exit 1; }

  echo "== 1b) 显式构建 ci.sh 的 $TARGET_COUNT 个测试 target（EXCLUDE_FROM_ALL） =="
  start=$(date +%s)
  # shellcheck disable=SC2086
  cmake --build build -j8 --target $TARGETS >"$OUT/build_tests.log" 2>&1
  rc=$?
  dur=$(( $(date +%s) - start ))
  echo "build_tests_rc=$rc duration=${dur}s"
  printf 'test_link_steps=%s\n' "$(grep -cE '^\[[0-9]+/[0-9]+\]' "$OUT/build_tests.log")"
  tail -4 "$OUT/build_tests.log"
  [ "$rc" -eq 0 ] || { echo "TEST BUILD FAILED"; exit 1; }

  # 产物口径：58 个 target 是否全部产出
  missing=0
  : >"$OUT/missing_targets.txt"
  for t in $TARGETS; do
    [ -f "build/test/$t.exe" ] || { echo "$t" >>"$OUT/missing_targets.txt"; missing=$((missing + 1)); }
  done
  echo "targets_built=$((TARGET_COUNT - missing))/$TARGET_COUNT missing=$missing" | tee "$OUT/build_census.txt"
fi

run_one() {
  local t="$1" log="$2" xml_win="$3"
  local exe="build/test/$t.exe"
  if [ ! -f "$exe" ]; then
    printf '%s\tMISSING\t0\t0\t0\t0\t0\t0\t0\t0\n' "$t"
    return 1
  fi
  mkdir -p "$TEMP_MSYS_BASE/$t"
  local start dur rc ran passed failed skipped xt xf xs
  start=$(date +%s)
  TEMP="$TEMP_WIN_BASE/$t" TMP="$TEMP_WIN_BASE/$t" TMPDIR="" \
    timeout "$TIMEOUT_S" "$exe" --gtest_brief=1 --gtest_output="xml:$xml_win" >"$log" 2>&1 </dev/null
  rc=$?
  dur=$(( $(date +%s) - start ))
  ran=$(grep -oE '^\[==========\] [0-9]+ tests? from' "$log" | grep -oE '[0-9]+' | tail -1); ran=${ran:-0}
  passed=$(grep -oE '^\[  PASSED  \] [0-9]+ tests?' "$log" | grep -oE '[0-9]+' | tail -1); passed=${passed:-0}
  failed=$(grep -oE '^\[  FAILED  \] [0-9]+ tests?' "$log" | grep -oE '[0-9]+' | tail -1); failed=${failed:-0}
  skipped=$(grep -oE '^\[  SKIPPED \] [0-9]+ tests?' "$log" | grep -oE '[0-9]+' | tail -1); skipped=${skipped:-0}
  xt=$(grep -oE 'tests="[0-9]+"' "$xml_win" 2>/dev/null | head -1 | grep -oE '[0-9]+'); xt=${xt:-0}
  xf=$(grep -oE 'failures="[0-9]+"' "$xml_win" 2>/dev/null | head -1 | grep -oE '[0-9]+'); xf=${xf:-0}
  xs=$(grep -oE 'skipped="[0-9]+"' "$xml_win" 2>/dev/null | head -1 | grep -oE '[0-9]+'); xs=${xs:-0}
  printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
    "$t" "$rc" "$dur" "$ran" "$passed" "$failed" "$skipped" "$xt" "$xf" "$xs"
  return "$rc"
}

if [ "$MODE" = "test" ] || [ "$MODE" = "all" ]; then
  echo "== 2a) 关键 target 先跑：startup_test / replication_protocol_test =="
  : >"$OUT/key_targets.log"
  : >"$OUT/key_targets.tsv"
  for t in startup_test replication_protocol_test; do
    line=$(run_one "$t" "$OUT/$t.log" "C:/Users/Administrator/Desktop/bustub-master/artifacts/rollback/P2_final_20261202/_meta/evidence/windows/$t.xml")
    rc=$?
    echo "$line" >>"$OUT/key_targets.tsv"
    grep -E '^\[==========\]|^\[  PASSED  \]|^\[  FAILED  \]|^\[  SKIPPED \]' "$OUT/$t.log" | tail -4 | sed "s/^/$t: /" >>"$OUT/key_targets.log"
    echo "key $t rc=$rc"
  done

  echo "== 2b) 跑 $TARGET_COUNT target（每进程独立 TEMP；XML 输出） =="
  rm -rf "$TEMP_MSYS_BASE"
  mkdir -p "$TEMP_MSYS_BASE"
  SUMMARY="$OUT/summary.tsv"
  printf 'target\trc\tsec\tran\tpassed\tfailed\tskipped\txml_tests\txml_failures\txml_skipped\n' >"$SUMMARY"
  : >"$OUT/console.log"
  : >"$OUT/skips_detail.txt"
  : >"$OUT/failures_detail.txt"
  : >"$OUT/zero_case_targets.txt"
  for t in $TARGETS; do
    # 关键 target 已跑过：复用日志与结果，不重复跑
    if [ "$t" = "startup_test" ] || [ "$t" = "replication_protocol_test" ]; then
      grep -E "^$t	" "$OUT/key_targets.tsv" >>"$SUMMARY"
      continue
    fi
    mkdir -p "$TEMP_MSYS_BASE/$t"
    line=$(run_one "$t" "$OUT/$t.log" "C:/Users/Administrator/Desktop/bustub-master/artifacts/rollback/P2_final_20261202/_meta/evidence/windows/$t.xml")
    rc=$?
    printf '%s\n' "$line" >>"$SUMMARY"
    if [ "$rc" -ne 0 ]; then
      echo "[FAIL rc=$rc] $t" >>"$OUT/console.log"
      echo "[FAIL rc=$rc] $t"
    fi
    ran=$(awk -F'\t' -v x="$t" '$1==x{print $4; exit}' "$SUMMARY")
    [ "${ran:-0}" -eq 0 ] && echo "$t" >>"$OUT/zero_case_targets.txt"
    skipped=$(awk -F'\t' -v x="$t" '$1==x{print $7; exit}' "$SUMMARY")
    if [ "${skipped:-0}" -gt 0 ]; then
      { echo "== $t (skipped=$skipped)"; grep -E '^\[  SKIPPED \]' "$OUT/$t.log" || true; } >>"$OUT/skips_detail.txt"
    fi
    failed=$(awk -F'\t' -v x="$t" '$1==x{print $6; exit}' "$SUMMARY")
    if [ "${failed:-0}" -gt 0 ]; then
      { echo "== $t (failed=$failed)"; grep -E '^\[  FAILED  \]' "$OUT/$t.log" || true; } >>"$OUT/failures_detail.txt"
    fi
  done
  echo "== 汇总 =="
  awk -F'\t' 'NR>1 {n++; ran+=$4; passed+=$5; failed+=$6; skipped+=$7;
      if ($2!="0" && $2!="MISSING") bad++; if ($2=="MISSING") miss++}
    END {printf "targets=%d ran=%d passed=%d failed=%d skipped=%d bad_rc=%d missing=%d\n", n, ran, passed, failed, skipped, bad, miss}' "$SUMMARY" | tee "$OUT/summary_total.txt"
  echo "zero_case_targets=$(wc -l <"$OUT/zero_case_targets.txt")"
  echo "fail_targets=$(wc -l <"$OUT/console.log")"
fi
echo "windows $MODE done: $(date '+%F %T')"
