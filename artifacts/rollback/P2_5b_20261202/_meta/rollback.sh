#!/usr/bin/env bash
# P2-5b 一键回滚：还原 10 个源文件 + format 基线 + ci.sh + disk_format 冻结基线。
# 用法（在仓库任意目录）：
#   bash artifacts/rollback/P2_5b_20261202/_meta/rollback.sh --yes
# 不带 --yes 只做校验/预演，不写文件。
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
cd "$ROOT" || exit 1
B="$ROOT/artifacts/rollback/P2_5b_20261202"
EV="$B/_meta/evidence"

FILES=(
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
  scripts/linux/format_baseline.txt
  scripts/linux/ci.sh
  artifacts/ci/p5_s1_baseline/disk_format.sha256
)

APPLY=0
[ "${1:-}" = "--yes" ] && APPLY=1

echo "== 回滚点完整性校验（SHA256SUMS） =="
if ! ( cd "$B" && sha256sum -c SHA256SUMS ); then
  echo "[rollback] FAILED：备份不完整，中止" >&2
  exit 1
fi

echo
echo "== 将被还原的文件（当前 sha256 前 12 位，预期 = 备份值） =="
for f in "${FILES[@]}"; do
  cur=$( [ -f "$ROOT/$f" ] && sha256sum "$ROOT/$f" | cut -c1-12 || echo MISSING )
  bak=$(sha256sum "$B/files/$f" | cut -c1-12)
  printf '  %-12s %s  %s\n' "$cur" "$bak" "$f"
done

if [ "$APPLY" -ne 1 ]; then
  echo
  echo "[rollback] 预演模式：未写文件。确认执行请加 --yes"
  exit 0
fi

echo
echo "== 还原 =="
for f in "${FILES[@]}"; do
  cp -p "$B/files/$f" "$ROOT/$f"
done

echo
echo "== 还原后核验（应等于改前 10 文件哈希） =="
set +e
sha256sum -c "$EV/before_format_10.sha256"
rc=$?
set -e
echo
echo "== ci.sh / format 基线 / disk 基线 还原核对 =="
( cd "$B" && sha256sum -c SHA256SUMS )
echo
if [ "$rc" -eq 0 ]; then
  echo "[rollback] PASS：10 源文件 + 基线 + ci.sh + disk_format 已恢复为 P2-5b 前状态"
else
  echo "[rollback] FAILED：源文件哈希与改前不一致" >&2
fi
exit "$rc"
