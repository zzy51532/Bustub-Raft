#!/usr/bin/env bash
# P6 S7 precheck: WSL source-sync evidence + reconfigure build-linux + build all 50 CI targets.
# Read-only w.r.t. sources; only writes under artifacts/ci/p6_s7/ and build dirs.
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT=$ROOT/artifacts/ci/p6_s7
cd "$ROOT" || exit 1
mkdir -p "$OUT"

exec > >(tee "$OUT/05_precheck.log") 2>&1

echo "===== 0. WSL / source sync ====="
date '+%F %T %Z'
uname -a
echo "workspace=$(pwd)"
findmnt -no SOURCE,TARGET,FSTYPE -T "$ROOT"
echo "stale_copy_home=~/bustub (NOT used by CI): $(ls -d ~/bustub 2>/dev/null || echo none)"
echo "stale_main_mtime=$(stat -c %y ~/bustub/tools/bustub-replica/main.cpp 2>/dev/null || echo none)"

echo
echo "===== 1. toolchain ====="
g++ --version | head -1
cmake --version | head -1
ninja --version
lcov --version 2>/dev/null | head -1
valgrind --version 2>/dev/null
nproc
df -h /tmp | tail -1

echo
echo "===== 2. source manifest (WSL view of /mnt/c) ====="
find src test tools scripts CMakeLists.txt -type f \( -name '*.cpp' -o -name '*.h' -o -name '*.hpp' -o -name '*.c' -o -name '*.sh' -o -name '*.py' -o -name 'CMakeLists.txt' \) -print0 |
  LC_ALL=C sort -z | xargs -0 sha256sum >"$OUT/source_manifest_wsl.sha256"
echo "manifest files=$(wc -l <"$OUT/source_manifest_wsl.sha256") manifest_sha256=$(sha256sum "$OUT/source_manifest_wsl.sha256" | cut -d' ' -f1)"

echo
echo "===== 3. reconfigure build-linux (GLOB refresh; no source change) ====="
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
echo "configure_rc=$?"

TARGETS=$(sed -n '/^TARGETS=(/p' scripts/linux/ci.sh | sed 's/^TARGETS=(//; s/)$//')
read -r -a TARGET_ARR <<<"$TARGETS"
echo "ci_targets=$(printf '%s\n' "${TARGET_ARR[@]}" | wc -l)"
printf '%s\n' "${TARGET_ARR[@]}" >"$OUT/ci_targets_50.txt"

echo
echo "===== 4. build all 50 CI targets + tools ====="
start=$(date +%s)
cmake --build build-linux -j"$(nproc)" --target "${TARGET_ARR[@]}" bustub-replica replicationd raftctl bustub-sql-client >"$OUT/05_build.log" 2>&1
rc=$?
end=$(date +%s)
echo "build_rc=$rc build_seconds=$((end - start))"
tail -5 "$OUT/05_build.log"

echo
echo "===== 5. verification of build outputs ====="
missing=0
for t in "${TARGET_ARR[@]}"; do
  if [ -x "build-linux/test/$t" ]; then :; else echo "MISSING: build-linux/test/$t"; missing=$((missing + 1)); fi
done
echo "missing_test_binaries=$missing"
for b in build-linux/bin/bustub-replica build-linux/bin/replicationd build-linux/bin/raftctl build-linux/bin/bustub-sql-client; do
  ls -l "$b" 2>/dev/null || echo "MISSING TOOL $b"
done

echo
echo "===== 6. ninja no-op check ====="
cmake --build build-linux -j"$(nproc)" --target "${TARGET_ARR[@]}" 2>&1 | tail -3

echo
echo "PRECHECK_DONE rc=$rc missing=$missing"
