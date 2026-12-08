#!/usr/bin/env bash
# S7 final tree check: no source drift during S7, build dirs intact, no leftover processes, final hash record.
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT=$ROOT/artifacts/ci/p5_s7
cd "$ROOT" || exit 1

echo "== 1. final source manifest (compare with 05_precheck initial) =="
find src test tools scripts CMakeLists.txt -type f \( -name '*.cpp' -o -name '*.h' -o -name '*.hpp' -o -name '*.c' -o -name '*.sh' -o -name '*.py' -o -name 'CMakeLists.txt' \) -print0 |
  LC_ALL=C sort -z | xargs -0 sha256sum >"$OUT/source_manifest_final.sha256"
echo "final_files=$(wc -l <"$OUT/source_manifest_final.sha256")"
echo "initial_manifest_sha=$(sha256sum "$OUT/source_manifest_wsl.sha256" | cut -d' ' -f1)"
echo "final_manifest_sha=$(sha256sum "$OUT/source_manifest_final.sha256" | cut -d' ' -f1)"
if diff -q "$OUT/source_manifest_wsl.sha256" "$OUT/source_manifest_final.sha256" >/dev/null; then
  echo "SOURCE_DRIFT_DURING_S7=NONE"
else
  echo "SOURCE_DRIFT_DURING_S7=DETECTED"
  diff "$OUT/source_manifest_wsl.sha256" "$OUT/source_manifest_final.sha256" | head -20
fi

echo
echo "== 2. final hash record (protected + phase5 files) =="
{
  echo "# S7 final tree hashes (2026-11-28 Asia/Shanghai)"
  echo "# source manifest sha256:"
  sha256sum "$OUT/source_manifest_final.sha256"
  echo
  sha256sum tools/bustub-replica/main.cpp tools/bustub-replica/options.h tools/bustub-replica/options.cpp \
    src/bustub_replica/replica_app.cpp src/bustub_replica/replica_builder.cpp \
    src/include/bustub_replica/replica_app.h src/include/bustub_replica/replica_builder.h \
    src/include/replication/config.h src/replication/config.cpp \
    src/include/replication/startup.h src/replication/startup.cpp \
    src/include/replication/tcp_transport.h src/replication/tcp_transport.cpp \
    src/include/replication/raft_node.h src/replication/raft_node.cpp \
    src/include/replication/snapshot_service.h src/replication/snapshot_service.cpp \
    src/include/replication/raft_messages.h src/include/replication/client_messages.h \
    CMakeLists.txt test/CMakeLists.txt tools/CMakeLists.txt scripts/linux/ci.sh
} >"$OUT/after.sha256"
cat "$OUT/after.sha256"

echo
echo "== 3. build dirs intact =="
for d in build build-linux build-asan build-tsan build-ubsan build-cov; do
  if [ -d "$d" ]; then
    printf '%-14s exists last_artifact=%s\n' "$d" "$(ls -t "$d"/test/*.exe "$d"/test/*test 2>/dev/null | head -1)"
  else
    echo "$d MISSING"
  fi
done
echo "windows_build_cache=$(grep -E '^CMAKE_BUILD_TYPE:' build/CMakeCache.txt)"

echo
echo "== 4. leftover processes / listening ports =="
ps -eo pid,args | grep -E "[b]ustub-replica|[r]eplicationd|[r]aftctl" | head -10 || true
ss -lnt 2>/dev/null | grep -E ':(2[0-9]{4}|3[0-9]{4})\b' | head -20 || true
echo "leftover_check_done"

echo
echo "== 5. git presence =="
ls -d .git 2>/dev/null || echo "no git repo (workspace is snapshot-based)"
