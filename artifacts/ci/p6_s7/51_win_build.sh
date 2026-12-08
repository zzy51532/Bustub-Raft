#!/usr/bin/env bash
# P6 S7: build bustub-replica + all 50 CI test targets on Windows (build/ already reconfigured by 50_win_configure.sh).
set -uo pipefail
ROOT="/c/Users/Administrator/Desktop/bustub-master"
ART="$ROOT/artifacts/ci/p6_s7"
CMAKE="/c/Program Files/Microsoft Visual Studio/2022/Community/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe"
NINJA_DIR="/c/Program Files/Microsoft Visual Studio/2022/Community/Common7/IDE/CommonExtensions/Microsoft/CMake/Ninja"
export PATH="$NINJA_DIR:$PATH"
cd "$ROOT" || exit 1
mkdir -p "$ART"

mapfile -t TARGETS < "$ART/ci_targets_50.txt"
TARGETS=("${TARGETS[@]//$'\r'/}")
echo "windows_build_targets=${#TARGETS[@]}"
log="$ART/51_win_build.log"
start=$(date +%s)
"$CMAKE" --build build -j 16 --target bustub-replica "${TARGETS[@]}" >"$log" 2>&1
rc=$?
end=$(date +%s)
steps=$(grep -oE '^\[[0-9]+/[0-9]+\]' "$log" | tail -1)
errors=$(grep -cE '(^|: )(error|Error|ERROR):' "$log" || true)
warnings=$(grep -ciE 'warning:' "$log" || true)
{
  echo "windows_build_rc=$rc"
  echo "windows_build_seconds=$((end - start))"
  echo "windows_build_last_step=${steps:-none}"
  echo "windows_build_error_lines=$errors"
  echo "windows_build_warning_lines=$warnings"
} | tee "$ART/51_win_build_summary.txt"

echo "--- tail ---"
tail -8 "$log"

echo "--- artifact check ---"
missing=0
for t in "${TARGETS[@]}"; do
  if [ -f "build/test/$t.exe" ]; then :; else echo "MISSING build/test/$t.exe"; missing=$((missing + 1)); fi
done
if [ -f build/bin/bustub-replica.exe ]; then ls -l build/bin/bustub-replica.exe; else echo "MISSING bustub-replica.exe"; missing=$((missing + 1)); fi
echo "windows_missing_binaries=$missing" | tee -a "$ART/51_win_build_summary.txt"

echo "--- ninja no-op ---"
"$CMAKE" --build build -j 16 --target bustub-replica "${TARGETS[@]}" 2>&1 | tail -2

exit "$rc"
