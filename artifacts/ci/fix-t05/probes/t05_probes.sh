#!/usr/bin/env bash
# T05: compile and run the two standalone probes (repo untouched; sources live in Windows TEMP).
set -u
REPO=/home/administrator/bustub
TMP=/mnt/c/Users/ADMINI~1/AppData/Local/Temp
CXX=g++
INC="-I${REPO}/src/include"

echo "===== probe A: WalWriter Submit/Stop race ====="
$CXX -std=c++17 -O1 -g $INC "${TMP}/t05_probe_wal.cpp" "${REPO}/src/replication/wal_writer.cpp" \
  -o /tmp/t05_probe_wal -lpthread 2>/tmp/t05_probe_wal_build.log
rc=$?
if [ $rc -ne 0 ]; then echo "COMPILE_FAIL rc=$rc"; tail -20 /tmp/t05_probe_wal_build.log; exit 1; fi
timeout 30 /tmp/t05_probe_wal; echo "PROBE_A_RC=$?"

echo "===== probe B: ReplicaServer lifecycle ====="
$CXX -std=c++17 -O1 -g $INC "${TMP}/t05_probe_lifecycle.cpp" \
  "${REPO}/build-linux/lib/libbustub.a" "${REPO}/build-linux/lib/libfmt.a" \
  -o /tmp/t05_probe_lifecycle -lpthread 2>/tmp/t05_probe_life_build.log
rc=$?
if [ $rc -ne 0 ]; then echo "COMPILE_FAIL rc=$rc"; tail -30 /tmp/t05_probe_life_build.log; exit 1; fi
timeout 60 /tmp/t05_probe_lifecycle; echo "PROBE_B_RC=$?"
