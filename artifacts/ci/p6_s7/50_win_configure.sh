#!/usr/bin/env bash
# P6 S7: Windows reconfigure build/ in place (Ninja + MinGW g++ 13.2, RelWithDebInfo). build/ is NOT deleted.
set -uo pipefail
ROOT="/c/Users/Administrator/Desktop/bustub-master"
ART="$ROOT/artifacts/ci/p6_s7"
CMAKE="/c/Program Files/Microsoft Visual Studio/2022/Community/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe"
NINJA_DIR="/c/Program Files/Microsoft Visual Studio/2022/Community/Common7/IDE/CommonExtensions/Microsoft/CMake/Ninja"
export PATH="$NINJA_DIR:$PATH"
cd "$ROOT" || exit 1
mkdir -p "$ART"

{
  echo "== pre-reconfigure build/ state =="
  date '+%F %T'
  du -sh build 2>/dev/null
  ls build/test/*.exe 2>/dev/null | wc -l
  grep -E "CMAKE_BUILD_TYPE:|CMAKE_CXX_COMPILER:|CMAKE_GENERATOR:|CMAKE_MAKE_PROGRAM:" build/CMakeCache.txt 2>/dev/null

  echo
  echo "== reconfigure =="
  start=$(date +%s)
  "$CMAKE" -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
  rc=$?
  end=$(date +%s)
  echo "configure_rc=$rc configure_seconds=$((end - start))"
  echo
  echo "== post-reconfigure CMakeCache (key entries) =="
  grep -E "CMAKE_BUILD_TYPE:|CMAKE_CXX_COMPILER:|CMAKE_GENERATOR:|CMAKE_MAKE_PROGRAM:" build/CMakeCache.txt
  echo "build.ninja mtime: $(stat -c %y build/build.ninja 2>/dev/null)"
  echo "test exe targets now: $(ls build/test/*.exe 2>/dev/null | wc -l)"
  echo "build size after: $(du -sh build 2>/dev/null | cut -f1)"
  echo "WINDOWS_CONFIGURE_DONE rc=$rc"
} 2>&1 | tee "$ART/50_win_configure.log"
