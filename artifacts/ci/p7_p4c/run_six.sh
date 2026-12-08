#!/usr/bin/env bash
set -uo pipefail
cd /mnt/c/Users/Administrator/Desktop/bustub-master || exit 1
for t in object_store_test wal_archive_test snapshot_archiver_test wal_timeline_test archive_coordinator_test replica_archive_service_test; do
  if ./build-cov/test/"$t" --gtest_brief=1 >/tmp/p4c_all_"$t".log 2>&1; then
    echo "OK $t"
  else
    echo "FAIL $t"
    tail -5 /tmp/p4c_all_"$t".log
  fi
done
