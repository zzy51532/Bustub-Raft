#!/usr/bin/env bash
# P4c: build coverage targets (50 CI TARGETS + P7 test targets) in build-cov.
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
cd "$ROOT" || exit 1
TARGETS=$(sed -n 's/^TARGETS=(\(.*\))$/\1/p' scripts/linux/ci.sh)
EXTRA="archive_coordinator_test wal_timeline_test s3_internal_test s3_sigv4_test s3_object_store_e2e_test bustub-pitr-test"
echo "TARGETS: $(echo "$TARGETS" | wc -w) + extras: $(echo "$EXTRA" | wc -w)"
ninja -C build-cov -j"$(nproc)" $TARGETS $EXTRA "$@"
