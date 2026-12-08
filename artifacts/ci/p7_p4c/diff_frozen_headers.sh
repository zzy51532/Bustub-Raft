#!/usr/bin/env bash
# Compare frozen baseline copies (artifacts/rollback/R3_after_20261127) with current
# wal_*.h headers that break the Phase-6 C1 disk-hash gate.
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
BASE="$ROOT/artifacts/rollback/R3_after_20261127/files"
for f in src/include/replication/wal_log.h src/include/replication/wal_storage.h src/include/replication/wal_writer.h src/replication/wal_writer.cpp; do
  echo "===== $f"
  if [ -f "$BASE/$f" ]; then
    diff -u "$BASE/$f" "$ROOT/$f" | head -80 || true
    echo "--- current sha256: $(sha256sum "$ROOT/$f" | cut -d' ' -f1)"
    echo "--- frozen  sha256: $(sha256sum "$BASE/$f" | cut -d' ' -f1)"
  else
    echo "baseline copy missing"
  fi
done
