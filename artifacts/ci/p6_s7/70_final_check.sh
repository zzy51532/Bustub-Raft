#!/usr/bin/env bash
# P6 S7 final check: source drift, build dirs preserved, no leftover processes/ports.
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
ART=$ROOT/artifacts/ci/p6_s7
cd "$ROOT" || exit 1
LOG=$ART/final_check.log
exec > >(tee "$LOG") 2>&1

echo "===== 1. source manifest final (WSL) ====="
find src test tools scripts CMakeLists.txt -type f \( -name '*.cpp' -o -name '*.h' -o -name '*.hpp' -o -name '*.c' -o -name '*.sh' -o -name '*.py' -o -name 'CMakeLists.txt' \) -print0 |
  LC_ALL=C sort -z | xargs -0 sha256sum >"$ART/source_manifest_final.sha256"
echo "final_manifest_sha256=$(sha256sum "$ART/source_manifest_final.sha256" | cut -d' ' -f1)"
echo "initial_manifest_sha256=$(sha256sum "$ART/source_manifest_wsl.sha256" | cut -d' ' -f1)"
if diff -q "$ART/source_manifest_wsl.sha256" "$ART/source_manifest_final.sha256" >/dev/null; then
  echo "SOURCE_DRIFT_DURING_S7=NONE"
else
  echo "SOURCE_DRIFT_DURING_S7=DETECTED"
  diff "$ART/source_manifest_wsl.sha256" "$ART/source_manifest_final.sha256" | head -20
fi
if diff -q "$ART/source_manifest_windows.sha256" "$ART/source_manifest_final.sha256" >/dev/null; then
  echo "WINDOWS_VS_WSL_MANIFEST=IDENTICAL"
else
  echo "WINDOWS_VS_WSL_MANIFEST=DIFF"
  diff "$ART/source_manifest_windows.sha256" "$ART/source_manifest_final.sha256" | head -20
fi

echo
echo "===== 2. protected evidence + key hashes ====="
{
  echo "== artifacts/ci/p5_* dirs (read-only evidence) =="
  ls -d artifacts/ci/p5_* 2>/dev/null
  echo "== key file hashes =="
  sha256sum tools/bustub-replica/main.cpp src/bustub_replica/replica_app.cpp src/replication/wal_log.cpp \
    src/replication/snapshot_store.cpp src/include/replication/object_store.h src/replication/local_object_store.cpp \
    src/replication/wal_archive.cpp src/replication/snapshot_archiver.cpp src/bustub_replica/replica_archive_service.cpp \
    scripts/linux/ci.sh scripts/linux/verify_phase6.sh scripts/linux/verify_phase5.sh \
    scripts/linux/pitr_restore.sh scripts/linux/pitr_truncate_wal.py scripts/linux/pitr_test.py 2>/dev/null
} >"$ART/after.sha256"
cat "$ART/after.sha256" | head -30

echo
echo "===== 3. build dirs preserved ====="
for d in build build-linux build-asan build-tsan build-ubsan build-cov; do
  if [ -d "$d" ]; then echo "$d: $(du -sh "$d" 2>/dev/null | cut -f1), test_exes=$(ls "$d"/test/* 2>/dev/null | grep -cE '(_test|_test\.exe)$')"; else echo "$d: MISSING"; fi
done
echo "windows build test exes: $(ls build/test/*.exe 2>/dev/null | wc -l)"
echo "linux build-linux test binaries: $(ls build-linux/test/*_test 2>/dev/null | wc -l)"

echo
echo "===== 4. leftover processes / ports ====="
echo "-- pgrep --"
pgrep -af 'bustub-replica|replicationd|raftctl|bustub-sql-client' | grep -v pgrep || echo "none"
echo "-- listening ports in drill ranges --"
ss -ltnp 2>/dev/null | grep -E ':(2[3-4][0-9]{3}|3[0-2][0-9]{3})\b' || echo "none"
echo "-- /tmp fixtures left --"
ls -d /tmp/p6_s7_* /tmp/pitr-e2e-* 2>/dev/null || echo "none"

echo
echo "FINAL_CHECK_DONE"
