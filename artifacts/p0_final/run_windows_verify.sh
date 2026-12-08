#!/usr/bin/env bash
# P0 最终验证：Windows（MinGW build/）configure + 构建 64 个 CI target + 跑非 POSIX 用例。
# 每个测试进程独立 TEMP/TMP，避免 %TEMP% 残留互相污染。只写 artifacts/p0_final/。
set -u
ROOT="/c/Users/Administrator/Desktop/bustub-master"
ART="$ROOT/artifacts/p0_final"
LOG="$ART/logs"
OUT="$ART/win_tests"
TARGETS_FILE="$ART/targets64.txt"
CMAKE="/c/Program Files/Microsoft Visual Studio/2022/Community/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe"
CMAKE_BIN_DIR="/c/Program Files/Microsoft Visual Studio/2022/Community/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin"
NINJA_BIN="/c/Program Files/Microsoft Visual Studio/2022/Community/Common7/IDE/CommonExtensions/Microsoft/CMake/Ninja"
export PATH="$CMAKE_BIN_DIR:$NINJA_BIN:$PATH"
TEMP_WIN_BASE="C:/Users/Administrator/AppData/Local/Temp/p0_final_win"
TEMP_MSYS_BASE="/c/Users/Administrator/AppData/Local/Temp/p0_final_win"
TIMEOUT_S=300

mkdir -p "$LOG" "$OUT"
cd "$ROOT" || exit 1

{
  echo "== start: $(date '+%F %T %z')"
  echo "== windows: $(cmd.exe /c ver 2>/dev/null | tr -d '\r' | tail -1)"
  echo "== cwd: $ROOT"
  echo "== cmake exe: $CMAKE"
  echo "== cmake version: $("$CMAKE" --version | head -1)"
  echo "== ninja: $("$NINJA_BIN/ninja.exe" --version 2>/dev/null || ninja --version)"
  echo "== g++: $(g++ --version 2>/dev/null | head -1)"
  echo "== python: $(python --version 2>&1)"
  echo "== targets: $(wc -l < "$TARGETS_FILE")"
} >"$LOG/win_env.txt" 2>&1

# ---------------------------------------------------------------- 1. configure
echo "== [1/4] cmake configure build/ =="
start=$(date +%s)
"$CMAKE" -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo >"$LOG/win_configure.log" 2>&1
cfg_rc=$?
cfg_dur=$(( $(date +%s) - start ))
printf 'configure_rc=%s\nduration_seconds=%s\n' "$cfg_rc" "$cfg_dur" >"$LOG/win_configure.rc.txt"
if [ "$cfg_rc" -ne 0 ]; then
  echo "CONFIGURE FAILED rc=$cfg_rc"
  tail -30 "$LOG/win_configure.log"
  exit 1
fi
echo "configure ok (${cfg_dur}s)"

# ---------------------------------------------------------------- 2. build 64 targets
echo "== [2/4] build 64 targets =="
mapfile -t TARGETS <"$TARGETS_FILE"
start=$(date +%s)
"$CMAKE" --build build -j 8 --target "${TARGETS[@]}" >"$LOG/win_build64.log" 2>&1
build_rc=$?
build_dur=$(( $(date +%s) - start ))
printf 'build_rc=%s\nduration_seconds=%s\ntargets=%s\n' "$build_rc" "$build_dur" "${#TARGETS[@]}" >"$LOG/win_build64.rc.txt"
echo "build rc=$build_rc (${build_dur}s)"
if [ "$build_rc" -ne 0 ]; then
  echo "BUILD FAILED; tail:"
  tail -40 "$LOG/win_build64.log"
fi
# 记录 exe 清单 / sha256
: >"$OUT/exe_sha256.txt"
missing=0
for t in "${TARGETS[@]}"; do
  exe="build/test/$t.exe"
  if [ -f "$exe" ]; then
    sha256sum "$exe" >>"$OUT/exe_sha256.txt"
  else
    echo "MISSING $exe" >>"$OUT/exe_sha256.txt"
    missing=$((missing + 1))
  fi
done
printf 'exe_missing=%s\nexe_present=%s\n' "$missing" "$(( ${#TARGETS[@]} - missing ))" >>"$LOG/win_build64.rc.txt"

# ---------------------------------------------------------------- 3. run tests
echo "== [3/4] run 64 targets (independent TEMP per process) =="
rm -rf "$TEMP_MSYS_BASE"
mkdir -p "$TEMP_MSYS_BASE"
SUMMARY="$OUT/summary.tsv"
printf 'target\trc\tsec\tran\tpassed\tfailed\tskipped\txml_tests\txml_failures\txml_skipped\n' >"$SUMMARY"
: >"$OUT/console.log"
: >"$OUT/skips_detail.txt"
: >"$OUT/failures_detail.txt"
: >"$OUT/zero_case_targets.txt"
{
  echo "== run start=$(date '+%F %T')"
  echo "== TEMP base(win)=$TEMP_WIN_BASE"
  echo "== gtest args: --gtest_brief=1 --gtest_output=xml:<OUT>/<target>.xml"
  echo "== timeout=${TIMEOUT_S}s"
} | tee "$OUT/run_meta.txt"
for t in "${TARGETS[@]}"; do
  exe="build/test/$t.exe"
  log="$OUT/$t.log"
  xml="$OUT/$t.xml"
  xml_win="$OUT/$t.xml"
  if [ ! -f "$exe" ]; then
    printf '%s\tMISSING\t0\t0\t0\t0\t0\t0\t0\t0\n' "$t" >>"$SUMMARY"
    echo "[MISSING] $t" | tee -a "$OUT/console.log"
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
  xt=$(grep -oE 'tests="[0-9]+"' "$xml" 2>/dev/null | head -1 | grep -oE '[0-9]+'); xt=${xt:-0}
  xf=$(grep -oE 'failures="[0-9]+"' "$xml" 2>/dev/null | head -1 | grep -oE '[0-9]+'); xf=${xf:-0}
  xs=$(grep -oE 'skipped="[0-9]+"' "$xml" 2>/dev/null | head -1 | grep -oE '[0-9]+'); xs=${xs:-0}
  printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
    "$t" "$rc" "$dur" "$ran" "$passed" "$failed" "$skipped" "$xt" "$xf" "$xs" >>"$SUMMARY"
  [ "$rc" -eq 0 ] || echo "[FAIL rc=$rc] $t" | tee -a "$OUT/console.log"
  [ "$ran" -eq 0 ] && echo "$t" >>"$OUT/zero_case_targets.txt"
  if [ "$skipped" -gt 0 ]; then
    echo "== $t (skipped=$skipped)" >>"$OUT/skips_detail.txt"
    grep -E '^\[  SKIPPED \]' "$log" >>"$OUT/skips_detail.txt" || true
  fi
  if [ "$failed" -gt 0 ]; then
    echo "== $t (failed=$failed)" >>"$OUT/failures_detail.txt"
    grep -E '^\[  FAILED  \]' "$log" >>"$OUT/failures_detail.txt" || true
  fi
done
echo "== [4/4] summary =="
cat "$OUT/summary.tsv"
echo "win runner done"
