#!/usr/bin/env bash
# P1-S9：Windows（MinGW + Ninja，build/）全量构建 + 65 target 测试。
# 用法：bash s9_windows.sh build|test|all
# 证据目录：artifacts/rollback/P1_S8S9_20261202/_meta/evidence/windows/
set -u
ROOT="/c/Users/Administrator/Desktop/bustub-master"
ART="$ROOT/artifacts/rollback/P1_S8S9_20261202"
OUT="$ART/_meta/evidence/windows"
TEMP_WIN_BASE="C:/Users/Administrator/AppData/Local/Temp/p1_s8s9_win"
TEMP_MSYS_BASE="/c/Users/Administrator/AppData/Local/Temp/p1_s8s9_win"
TIMEOUT_S=300
MODE="${1:-all}"
mkdir -p "$OUT" "$TEMP_MSYS_BASE"
cd "$ROOT" || exit 1

# Windows 侧 cmake/ninja 来自 VS 2022 自带工具（MSYS bash 默认 PATH 里没有）
VS_CMAKE_DIR="/c/Program Files/Microsoft Visual Studio/2022/Community/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin"
VS_NINJA_DIR="/c/Program Files/Microsoft Visual Studio/2022/Community/Common7/IDE/CommonExtensions/Microsoft/CMake/Ninja"
export PATH="$VS_CMAKE_DIR:$VS_NINJA_DIR:$PATH"
echo "cmake: $(command -v cmake) ($(cmake --version | head -1))"
echo "ninja: $(command -v ninja)"

# 从 ci.sh 的 TARGETS 数组提取 65 个 target（与 Linux 全量同一口径）
TARGETS=$(sed -n '/^TARGETS=(/p' scripts/linux/ci.sh | sed 's/^TARGETS=(//; s/)$//')
echo "targets=$(printf '%s\n' $TARGETS | wc -w)"

if [ "$MODE" = "build" ] || [ "$MODE" = "all" ]; then
  echo "== 1) cmake --build build -j8（默认 target；触发 CMake reconfigure） =="
  cmake --build build -j8 >"$OUT/build_full.log" 2>&1
  rc=$?
  echo "build_rc=$rc"
  tail -6 "$OUT/build_full.log"
  printf 'ninja_steps=%s\n' "$(grep -cE "^\[[0-9]+/[0-9]+\]" "$OUT/build_full.log")"
  [ "$rc" -eq 0 ] || exit 1

  # test/*_test 是 EXCLUDE_FROM_ALL（见 test/CMakeLists.txt），默认 build 不构建它们；
  # 这里显式构建 ci.sh 的 65 个 target（与 Linux 全量口径一致）。
  echo "== 1b) 显式构建 65 个测试 target =="
  cmake --build build -j8 --target $TARGETS >"$OUT/build_tests.log" 2>&1
  rc=$?
  echo "build_tests_rc=$rc"
  printf 'test_link_steps=%s\n' "$(grep -cE "^\[[0-9]+/[0-9]+\]" "$OUT/build_tests.log")"
  tail -4 "$OUT/build_tests.log"
  [ "$rc" -eq 0 ] || exit 1
fi

if [ "$MODE" = "test" ] || [ "$MODE" = "all" ]; then
  echo "== 2) 跑 65 target（每进程独立 TEMP；XML 输出） =="
  rm -rf "$TEMP_MSYS_BASE"
  mkdir -p "$TEMP_MSYS_BASE"
  SUMMARY="$OUT/summary.tsv"
  printf 'target\trc\tsec\tran\tpassed\tfailed\tskipped\txml_tests\txml_failures\txml_skipped\n' >"$SUMMARY"
  : >"$OUT/console.log"
  : >"$OUT/skips_detail.txt"
  : >"$OUT/failures_detail.txt"
  : >"$OUT/zero_case_targets.txt"
  for t in $TARGETS; do
    exe="build/test/$t.exe"
    log="$OUT/$t.log"
    xml_win="C:/Users/Administrator/Desktop/bustub-master/artifacts/rollback/P1_S8S9_20261202/_meta/evidence/windows/$t.xml"
    if [ ! -f "$exe" ]; then
      printf '%s\tMISSING\t0\t0\t0\t0\t0\t0\t0\t0\n' "$t" >>"$SUMMARY"
      continue
    fi
    mkdir -p "$TEMP_MSYS_BASE/$t"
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
      "$t" "$rc" "$dur" "$ran" "$passed" "$failed" "$skipped" "$xt" "$xf" "$xs" >>"$SUMMARY"
    [ "$rc" -eq 0 ] || echo "[FAIL rc=$rc] $t" | tee -a "$OUT/console.log"
    [ "$ran" -eq 0 ] && echo "$t" >>"$OUT/zero_case_targets.txt"
    if [ "$skipped" -gt 0 ]; then
      { echo "== $t (skipped=$skipped)"; grep -E '^\[  SKIPPED \]' "$log" || true; } >>"$OUT/skips_detail.txt"
    fi
    if [ "$failed" -gt 0 ]; then
      { echo "== $t (failed=$failed)"; grep -E '^\[  FAILED  \]' "$log" || true; } >>"$OUT/failures_detail.txt"
    fi
  done
  echo "== 汇总 =="
  awk -F'\t' 'NR>1 {n++; ran+=$4; passed+=$5; failed+=$6; skipped+=$7;
      if ($2!="0" && $2!="MISSING") bad++; if ($2=="MISSING") miss++}
    END {printf "targets=%d ran=%d passed=%d failed=%d skipped=%d bad_rc=%d missing=%d\n", n, ran, passed, failed, skipped, bad, miss}' "$SUMMARY"
  echo "zero_case_targets=$(wc -l <"$OUT/zero_case_targets.txt")"
  echo "fail_lines=$(wc -l <"$OUT/failures_detail.txt")"
fi
echo "windows $MODE done: $(date '+%F %T')"
