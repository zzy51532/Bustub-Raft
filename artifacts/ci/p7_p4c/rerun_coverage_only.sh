#!/usr/bin/env bash
# Re-run exactly the ci.sh coverage stage (same flags/commands) and keep the lcov info
# files under artifacts/ci/p7_p4c/final_* (needed because WSL /tmp was cleared after the
# long full-CI session). Numbers are compared against the full-CI gate line.
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
cd "$ROOT" || exit 1
OUT="$ROOT/artifacts/ci/p7_p4c"
TARGETS=$(sed -n 's/^TARGETS=(\(.*\))$/\1/p' scripts/linux/ci.sh)
NEW_FILES=(src/replication/object_store.cpp src/replication/local_object_store.cpp src/replication/s3_object_store.cpp src/replication/snapshot_archiver.cpp src/replication/wal_archive.cpp src/replication/wal_timeline.cpp src/bustub_replica/archive_coordinator.cpp src/bustub_replica/replica_archive_service.cpp)
IGN="inconsistent,corrupt,missing,unused,source,mismatch,negative,gcov,format,deprecated"

cov_rc=0
cmake -S . -B build-cov -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBUSTUB_SANITIZER= \
  -DCMAKE_CXX_FLAGS="--coverage -fprofile-update=atomic" -DCMAKE_EXE_LINKER_FLAGS="--coverage" >/dev/null 2>&1 || cov_rc=1
cmake --build build-cov -j"$(nproc)" --target $TARGETS >/tmp/p4c_final_build_cov.log 2>&1 || cov_rc=1
find build-cov -name '*.gcda' -delete
( cd build-cov && for target in $TARGETS; do "./test/$target" --gtest_brief=1 >/dev/null 2>&1; done ) || cov_rc=1
lcov --capture --directory build-cov --output-file /tmp/ci_cov.info --rc branch_coverage=1 \
  --ignore-errors "$IGN" >/dev/null 2>&1 || cov_rc=1
lcov --extract /tmp/ci_cov.info "$ROOT/src/replication/*" --output-file /tmp/ci_cov_repl.info \
  --rc branch_coverage=1 --ignore-errors "$IGN" >/dev/null 2>&1 || cov_rc=1
lcov --extract /tmp/ci_cov.info "$ROOT/src/bustub_replica/*" --output-file /tmp/ci_cov_replica.info \
  --rc branch_coverage=1 --ignore-errors "$IGN" >/dev/null 2>&1 || cov_rc=1
lcov -a /tmp/ci_cov_repl.info -a /tmp/ci_cov_replica.info -o /tmp/ci_cov_combined.info \
  --rc branch_coverage=1 --ignore-errors "$IGN" >/dev/null 2>&1 || cov_rc=1
new_extract_args=()
for new_file in "${NEW_FILES[@]}"; do new_extract_args+=("$ROOT/$new_file"); done
lcov --extract /tmp/ci_cov_combined.info "${new_extract_args[@]}" --output-file /tmp/ci_cov_new.info \
  --rc branch_coverage=1 --ignore-errors "$IGN" >/dev/null 2>&1 || cov_rc=1

for f in ci_cov.info ci_cov_repl.info ci_cov_replica.info ci_cov_combined.info ci_cov_new.info; do
  cp "/tmp/$f" "$OUT/final_${f#ci_}" 2>/dev/null || true
done
{
  echo "COV_RC=$cov_rc"
  for f in final_cov_repl.info final_cov_replica.info final_cov_combined.info final_cov_new.info; do
    echo "---- $f"
    lcov --summary "$OUT/$f" --rc branch_coverage=1 --ignore-errors "$IGN" 2>/dev/null |
      grep -E "lines|functions|branches"
  done
} | tee "$OUT/final_coverage_summary.txt"
