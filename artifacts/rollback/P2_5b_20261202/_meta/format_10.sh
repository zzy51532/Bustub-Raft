#!/usr/bin/env bash
# P2-5b：用固定 clang-format 19.1.5 纯格式化 10 个文件；幂等性（第二遍 0 diff）；--files 10/10 PASS。
# 前置：extend_backup.sh 已完成（files/ 下有改前副本）。
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
cd "$ROOT" || exit 1
B="$ROOT/artifacts/rollback/P2_5b_20261202"
EV="$B/_meta/evidence"
CF="$HOME/.local/opt/clang-format-19.1.5/bin/clang-format"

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

"$CF" --version | tee "$EV/clang_format_version.txt"

# 1) 第一遍：-i 格式化
"$CF" -i "${FILES10[@]}" || { echo "[format_10] clang-format -i FAILED"; exit 1; }
sha256sum "${FILES10[@]}" > "$EV/after_format_pass1_10.sha256"

# 2) 第二遍：再 -i，比较哈希 → 幂等（0 diff）
"$CF" -i "${FILES10[@]}" || { echo "[format_10] clang-format -i pass2 FAILED"; exit 1; }
sha256sum "${FILES10[@]}" > "$EV/after_format_pass2_10.sha256"
if diff -u "$EV/after_format_pass1_10.sha256" "$EV/after_format_pass2_10.sha256" > "$EV/idempotency_10.diff"; then
  echo "[format_10] 幂等 PASS：第二遍 clang-format -i 后 10/10 sha256 与第一遍完全相同（0 diff）" | tee "$EV/idempotency_10.txt"
else
  echo "[format_10] 幂等 FAILED：第二遍产生 diff" | tee "$EV/idempotency_10.txt"
  cat "$EV/idempotency_10.diff"
  exit 1
fi

# 3) --files 10 个必须 PASS
set +e
bash scripts/linux/format_check.sh --files "${FILES10[@]}" > "$EV/format_check_files_10_after.log" 2>&1
rc=$?
echo "[after] format_check.sh --files(10) rc=$rc" | tee -a "$EV/format_check_files_10_after.log"
set -e

# 4) 逐文件 diff（before 副本 vs 当前），存证
mkdir -p "$EV/diffs"
for f in "${FILES10[@]}"; do
  out="$EV/diffs/$(echo "$f" | tr '/' '_').diff"
  if diff -u "$B/files/$f" "$f" > "$out"; then
    rm -f "$out"
  fi
done

# 5) 行数/字节变化摘要
: > "$EV/summary_10files.tsv"
printf 'path\tlines_before\tlines_after\tbytes_before\tbytes_after\n' >> "$EV/summary_10files.tsv"
for f in "${FILES10[@]}"; do
  lb=$(wc -l < "$B/files/$f"); la=$(wc -l < "$f")
  bb=$(wc -c < "$B/files/$f"); ba=$(wc -c < "$f")
  printf '%s\t%s\t%s\t%s\t%s\n' "$f" "$lb" "$la" "$bb" "$ba" >> "$EV/summary_10files.tsv"
done

echo
echo "== --files 10 结果 =="
cat "$EV/format_check_files_10_after.log"
echo
echo "== 行数/字节变化 =="
cat "$EV/summary_10files.tsv"
echo
echo "[format_10] DONE"
