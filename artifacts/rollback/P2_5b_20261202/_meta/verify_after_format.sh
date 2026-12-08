#!/usr/bin/env bash
# P2-5b：格式化后自证（纯格式 token 证明 + code_shape ratchet 预检 + 关键字符串锚点）。
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
cd "$ROOT" || exit 1
B="$ROOT/artifacts/rollback/P2_5b_20261202"
EV="$B/_meta/evidence"

FILES10=(
  src/include/bustub_replica/archive_coordinator.h
  src/include/bustub_replica/replica_app.h
  src/include/bustub_replica/replica_archive_service.h
  src/include/bustub_replica/replica_builder.h
  src/include/bustub_replica/replica_readiness.h
  src/include/replication/filesystem_retry.h
  src/include/replication/snapshot_archiver.h
  src/include/replication/wal_archive.h
  src/include/replication/wal_log.h
  src/replication/wal_log.cpp
)

echo "== 1) 纯格式自证（token/注释/include 等价） =="
set +e
python3 "$B/_meta/check_pure_format.py" \
  --before "$B/files" --after . --files "${FILES10[@]}" \
  --json-out "$EV/pure_format_proof.json" > "$EV/pure_format_proof.txt" 2>&1
rc_pure=$?
set -e
echo "[pure_format] rc=$rc_pure"
tail -3 "$EV/pure_format_proof.txt"

echo
echo "== 2) code_shape ratchet 预检（P2-5a 门禁，格式化后 sha 变化会触发复核） =="
set +e
bash scripts/readability/code_shape_check.sh --check > "$EV/code_shape_after_format.log" 2>&1
rc_shape=$?
set -e
echo "[code_shape] rc=$rc_shape"
tail -6 "$EV/code_shape_after_format.log"

echo
echo "== 3) 关键字符串锚点（verify_dir1 S6c / phase6 依赖） =="
for pat in "EvaluateReadiness(ReplicaApp &app" "InstallReadinessRoute"; do
  printf 'grep -F %s: ' "$pat"
  if grep -qF "$pat" src/include/bustub_replica/replica_readiness.h; then echo OK; else echo MISSING; fi
done
grep -n "EvaluateReadiness(ReplicaApp &app" src/include/bustub_replica/replica_readiness.h | tee "$EV/readiness_anchor.txt"

echo
echo "== 4) diff 汇总（hunks/± 行） =="
for f in "${FILES10[@]}"; do
  d="$EV/diffs/$(echo "$f" | tr '/' '_').diff"
  if [ -f "$d" ]; then
    printf '%-70s %s\n' "$f" "$(grep -c '^@@' "$d") hunks, +$(grep -c '^+' "$d")/-$(grep -c '^-' "$d") lines(含头)"
  else
    printf '%-70s ZERO-DIFF\n' "$f"
  fi
done

echo
echo "[verify_after_format] DONE"
