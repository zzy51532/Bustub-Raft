#!/usr/bin/env bash
set -uo pipefail
cd /mnt/c/Users/Administrator/Desktop/bustub-master || exit 1
for t in object_store_test snapshot_archiver_test wal_archive_test wal_timeline_test archive_coordinator_test replica_archive_service_test; do
  n=$(./build-cov/test/"$t" --gtest_list_tests 2>/dev/null | grep -cE "^  ")
  echo "$t: $n cases"
done
./build-cov/bin/bustub-pitr-test >/tmp/pitr_count.log 2>&1 || true
tail -1 /tmp/pitr_count.log
