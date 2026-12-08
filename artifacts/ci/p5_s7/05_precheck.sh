#!/usr/bin/env bash
# S7 precheck: WSL source sync evidence + build-linux reconfigure + build all 46 CI targets.
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT=$ROOT/artifacts/ci/p5_s7
cd "$ROOT" || exit 1
mkdir -p "$OUT"

exec > >(tee "$OUT/05_precheck.log") 2>&1

echo "===== 0. WSL / source sync ====="
date '+%F %T %Z'
uname -a
echo "workspace=$(pwd)"
findmnt -no SOURCE,TARGET,FSTYPE -T "$ROOT"
echo "stale_copy_home=~/bustub (NOT used by CI; main.cpp mtime: $(stat -c %y ~/bustub/tools/bustub-replica/main.cpp 2>/dev/null))"

echo
echo "===== 1. toolchain ====="
g++ --version | head -1
cmake --version | head -1
ninja --version
lcov --version 2>/dev/null | head -1
valgrind --version
nproc

echo
echo "===== 2. source manifest (WSL view of /mnt/c) ====="
find src test tools scripts CMakeLists.txt -type f \( -name '*.cpp' -o -name '*.h' -o -name '*.hpp' -o -name '*.c' -o -name '*.sh' -o -name '*.py' -o -name 'CMakeLists.txt' \) -print0 |
  LC_ALL=C sort -z | xargs -0 sha256sum >"$OUT/source_manifest_wsl.sha256"
echo "manifest files=$(wc -l <"$OUT/source_manifest_wsl.sha256") manifest_sha256=$(sha256sum "$OUT/source_manifest_wsl.sha256" | cut -d' ' -f1)"

echo
echo "===== 3. key source hashes (also recorded on Windows side) ====="
sha256sum tools/bustub-replica/main.cpp tools/bustub-replica/options.cpp \
  src/bustub_replica/replica_app.cpp src/bustub_replica/replica_builder.cpp \
  src/include/replication/config.h src/replication/config.cpp \
  scripts/linux/ci.sh test/replica/replica_config_test.cpp \
  test/replica/replica_builder_test.cpp test/replica/replica_app_test.cpp \
  test/replica/replica_no_setter_after_start_test.cpp test/replica/replica_embedded_test.cpp \
  test/replica/replica_sql_e2e_test.cpp test/recovery/log_recovery_test.cpp \
  test/replica/s4_lifecycle_regression_test.cpp

echo
echo "===== 4. reconfigure build-linux (GLOB refresh; no source change) ====="
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
echo "configure_rc=$?"

TARGETS=$(sed -n '/^TARGETS=(/p' scripts/linux/ci.sh | sed 's/^TARGETS=(//; s/)$//')
read -r -a TARGET_ARR <<<"$TARGETS"
echo "ci_targets=$(printf '%s\n' "${TARGET_ARR[@]}" | wc -l)"
printf '%s\n' "${TARGET_ARR[@]}" >"$OUT/ci_targets_46.txt"

echo
echo "===== 5. build all CI targets (incremental) ====="
start=$(date +%s)
cmake --build build-linux -j"$(nproc)" --target "${TARGET_ARR[@]}" >"$OUT/05_build.log" 2>&1
rc=$?
end=$(date +%s)
echo "build_rc=$rc build_seconds=$((end - start))"
tail -5 "$OUT/05_build.log"

echo
echo "===== 6. verification of build outputs ====="
missing=0
for t in "${TARGET_ARR[@]}"; do
  if [ -x "build-linux/test/$t" ]; then :; else echo "MISSING: build-linux/test/$t"; missing=$((missing + 1)); fi
done
echo "missing_test_binaries=$missing"
for b in build-linux/bin/bustub-replica build-linux/bin/replicationd; do ls -l "$b"; done

echo
echo "===== 7. ninja no-op check ====="
cmake --build build-linux -j"$(nproc)" --target "${TARGET_ARR[@]}" 2>&1 | tail -3

echo
echo "PRECHECK_DONE rc=$rc missing=$missing"
